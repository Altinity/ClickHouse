---
description: 'System table with one row per start, phase and end of each garbage-collection round of a CAS disk.'
sidebar_label: 'cas_gc_log'
sidebar_position: 30
slug: /operations/system-tables/cas_gc_log
title: 'system.cas_gc_log'
doc_type: 'reference'
---

## Description {#description}

`system.cas_gc_log` has the garbage-collection (GC) rounds of [CAS](/antalya/cas/how-it-works#glossary) disks, one attempt at a time. An attempt writes a `RoundStart` row, one `PhaseFinish` row per phase it reached, and a `RoundFinish` row. All rows of one attempt share a `gc_round_attempt_id`. Reading the table is a plain read of a log table: it sends no request to the store.

| `trigger` | Round started by |
|---|---|
| `Scheduled` | The background GC scheduler. |
| `Manual` | [`SYSTEM CAS GC RUN`](/antalya/cas/reference/statements#sql-gc-run). |
| `Rebuild` | The baseline rebuild that `SYSTEM CAS GC REBUILD` queues. |

The round in flight is in [`system.cas_gc`](/operations/system-tables/cas_gc).

- The table exists when the server config has a `cas_gc_log` section ([config sections](/antalya/cas/operations/monitoring#enable-logs)). The shipped `config.xml` has it.
- Rows of a round that runs before the log starts are queued and written at the next flush.
- The queue holds at most `max_size_rows` rows. Rows above that are dropped.
- `clickhouse-disks` and `clickhouse-local` keep no rows emitted before their logs start.

`NULL` means the value is not available for this row. Zero counts and false flags are measured values.

| I want to know | Go to |
|---|---|
| Which rounds ran, and how they ended | [Examples](#examples), [Statuses](#statuses) |
| Which phase is slow | [Phases](#phases), [Examples](#examples) |
| Why a round failed | [Reading a failed round](#failed-round) |
| What a key of `phase_metrics` counts | [Phase metrics](#phase-metrics) |

## Columns {#columns}

| Column | Type | Meaning |
|---|---|---|
| `hostname` | `LowCardinality(String)` | Host name of the server that ran the round. |
| `event_date` | `Date` | Event date. |
| `event_time` | `DateTime` | Event time. |
| `event_time_microseconds` | `DateTime64(6)` | Event time with microseconds. |
| `query_id` | `String` | The `SYSTEM CAS GC RUN` query of a manual round. Empty for a scheduled round. |
| `thread_id` | `UInt64` | OS thread that made the row. |
| `thread_name` | `String` | Name of that thread. |
| `event_type` | `LowCardinality(String)` | `RoundStart`, `PhaseFinish` (one per phase reached) or `RoundFinish`. |
| `phase_number` | `UInt8` | Position of the phase in the phase list of the round kind, from `1`. See [Phases](#phases). `0` on round rows. Phases a round did not run have no row, so numbers can skip. |
| `phase` | `LowCardinality(String)` | The phase a `PhaseFinish` row describes. Empty on round rows. |
| `status` | `LowCardinality(String)` | How the round or phase ended. See [Statuses](#statuses). |
| `error_code` | `Int32` | Exception code of a `Failed` or `Cancelled` round. `0` on other rows, on phase rows, and for a refusal that did not throw. Monitor this column, not `error`. |
| `error` | `String` | Why the round failed or was refused: the exception message, or the refusal of a rebuild. A rebuild `NotLeader` row says another GC leader holds the lease. Empty on phase rows. |
| `duration_microseconds` | `UInt64` | Duration of the phase or the round. Phase durations do not sum to the round: the round also does untimed work between phases. |
| `disk_name` | `LowCardinality(String)` | The CAS disk. |
| `server_root_id` | `LowCardinality(String)` | Server id of the server whose scheduler ran the round. Two pools can use the same id: join with [`system.cas_pool_members`](/operations/system-tables/cas_pool_members) on `disk_name` and `server_root_id`. |
| `gc_id` | `String` | Id of the GC scheduler that ran the round. |
| `gc_round_attempt_id` | `String` | Id of the attempt. Every row of the attempt carries it, and so do its rows in [`system.cas_log`](/operations/system-tables/cas_log). It exists also for an attempt that never led or never committed. |
| `gc_round_number` | `UInt64` | The GC round the attempt works toward. `0` until the attempt knows it: a folding round when it holds the GC lease, a rebuild during `ReplayOwners`. Attempts that did not commit can share a number. A `TooFewChanges` round has the number of the round it would have committed. |
| `gc_generation` | `Nullable(UInt64)` | On a `RoundFinish` row: the generation the attempt wrote with the GC state. `NULL` when no state write was confirmed. After an unresolved write (the error says `unresolved`) the state may have changed: read `system.cas_gc` or run another round. A `Failed` or `Cancelled` row can have a value: the exception came after the commit. |
| `trigger` | `LowCardinality(String)` | `Scheduled`, `Manual` or `Rebuild`. |
| `blobs_newly_condemned` | `UInt64` | Blobs the attempt marked for deletion. |
| `blobs_scheduled_for_deletion` | `UInt64` | Condemned blobs whose deletion intent the attempt confirmed. A later round deletes their bodies. |
| `blobs_deleted` | `UInt64` | Blob deletes the store answered as removed or already absent, as `CASBlobsDeleted` counts. |
| `blobs_already_absent` | `UInt64` | The part of `blobs_deleted` answered as already absent. |
| `blobs_replaced` | `UInt64` | Blob deletes refused because the body has a newer version. |
| `blobs_spared` | `UInt64` | Condemned blobs referenced again and left alone. |
| `blob_delete_failures` | `UInt64` | Pending rows whose `HEAD` before the delete failed, or without a recorded answer to their delete. A refused worker enqueue adds nothing by itself: see `phase_metrics['delete_chunk_job_schedule_failures']`. If the pool refuses the first worker of a shard, no delete is sent and all its rows count here. A failure fails the round. Its rows stay `pending` and the next round retries them. |
| `blob_deletes_answered` | `UInt64` | Blob deletes that got any answer: removed, already gone or replaced. |
| `manifests_deleted` | `UInt64` | Manifests of removed parts whose delete request returned. A batch delete does not tell removed from already absent. |
| `mounts_fenced` | `UInt64` | Mounts with an expired lease that the attempt fenced. |
| `anomalies` | `UInt64` | Fold anomalies the attempt recorded. The round survives them. A steady non-zero value needs a look at the server log. |
| `is_deletion_suppressed` | `UInt8` | `1` when the fold closed the gate on deleting blobs and objects: an anomaly, a held table, an incomplete reference frontier, an unconfirmed parent, or a stop request seen during the intake. |
| `namespaces_held` | `UInt64` | Tables the fold holds: their ref changes are not folded until the hold clears. |
| `namespaces_in_frontier` | `UInt64` | Tables the fold had to read to the end of their ref changes. |
| `namespaces_proven` | `UInt64` | Tables of the frontier the fold read to the end. Fewer than `namespaces_in_frontier` closes the deletion gate. |
| `blobs_pending_delete` | `UInt64` | Blobs with a confirmed deletion intent in the GC state the fold wrote. Durable only when `gc_generation` is set. |
| `phase_metrics` | `Map(LowCardinality(String), UInt64)` | Counts of the phase on a `PhaseFinish` row. See [Phase metrics](#phase-metrics). |
| `ProfileEvents` | `Map(LowCardinality(String), UInt64)` | Counters of the attempt (`RoundFinish`) or the phase (`PhaseFinish`), requests of the GC I/O workers included. A manual round counts its query's threads. Phase rows do not sum to the round row. |

## Statuses {#statuses}

| `event_type` | `status` | Meaning |
|---|---|---|
| `RoundStart` | `Ok` | The attempt started. |
| `PhaseFinish` | `Ok` | The phase returned. It may have done nothing. |
| `PhaseFinish` | `Failed` | An exception left the phase. The `RoundFinish` row has the error. |
| `RoundFinish` | `Ok` | The round led, folded and committed, or a rebuild rebuilt `gc/state`. |
| `RoundFinish` | `NotLeader` | Another server holds the GC lease. Normal on followers. |
| `RoundFinish` | `TooFewChanges` | The round led but did not fold: too few tables changed and no row decision was due. |
| `RoundFinish` | `Failed` | An exception ended the round, or a rebuild refused. `error` says why. A refusal that throws has its code in `error_code`. Any other refusal has `0`. |
| `RoundFinish` | `Cancelled` | A stop ended the round: `SYSTEM CAS GC STOP`, a killed or timed-out manual query, or the disk's shutdown. A stopped round that ends with a non-transient error, such as `READONLY`, is `Failed`. |

- A round that folds with deletion suppressed ends `Ok`. A deferred round also deletes nothing, and ends `TooFewChanges`. Read `status` and `is_deletion_suppressed` together.
- The next scheduled round retries a failed fold. A refused rebuild is not retried: its request is consumed.
- A rebuild that found another server holding the GC lease is `NotLeader`. A rebuild refused for any other reason, such as `gc/state` readable again without `FORCE` or changed under the rebuild, is `Failed` with the refusal in `error`.
- These codes can clear without intervention: `S3_ERROR`, `NETWORK_ERROR`, `TIMEOUT_EXCEEDED`, `SOCKET_TIMEOUT` (the store refused or timed out), `ABORTED` (another GC leader moved the GC state), and `MEMORY_LIMIT_EXCEEDED` (a manual round hit the query's memory limit). One that repeats needs a look, for example `S3_ERROR` for a denied request. So does any other code.

A round that failed before its commit adopted nothing, and the next round redoes its work. A round that failed after its commit has `gc_generation` set. Later rounds redo most of the cleanup it skipped, but not a generation `ReclaimUnusedGenerations` did not finish: nothing deletes what is left of it. See [post-commit failures](/antalya/cas/architecture/garbage-collection#post-commit-failures).

On a `Cancelled` row, `error` is the message of the exception that ended the round, such as `CAS GC round stopped by its scheduler` after `SYSTEM CAS GC STOP`. The code is usually `ABORTED` for `SYSTEM CAS GC STOP`, and `QUERY_WAS_CANCELLED` or `TIMEOUT_EXCEEDED` for a manual query. Any transient code can appear, such as `NETWORK_ERROR` when the stop came after a write whose outcome is unknown. After a shutdown, the row names the request the shutdown refused.

## Phases {#phases}

A folding round runs these phases in this order. A round writes a row only for the phases it reached. A deferred round stops after `PlanFold` and `DeleteRemovedNamespaceObjects`. A round that does not lead stops after `AcquireLease`.

| `phase` | What it does |
|---|---|
| `AcquireLease` | Acquires, renews or observes the GC lease. The only phase of a round that does not lead. |
| `ReconcileNamespaceCatalog` | Erases catalog rows whose removal finished. Cancels `Creating` rows whose creator cannot finish. |
| `CheckMountLeases` | Classifies every mount lease and fences the expired ones. |
| `PlanFold` | Lists the ref prefix once and decides whether the round folds or defers. A deferred round still runs `DeleteRemovedNamespaceObjects`, but deletes nothing. Its `RoundFinish` row has `is_deletion_suppressed = 0`. |
| `LoadParentRuns` | Reads the runs of the parent fold seal for `ReclaimUnusedGenerations`. |
| `GroupRefObjects` | Groups the listed ref objects by table. |
| `LoadFoldState` | Reads the adopted fold seal and takes the parent fold state of each table from it. |
| `ReadRefChanges` | Reads and folds every new ref log and the manifests its edges name. |
| `ListDeletionIntents` | Lists one page of `blob-intents/` to find deletion intents without a row. Absent from a round whose deletion is suppressed. |
| `ReduceBlobReferences` | Merges the reference changes per GC shard: condemns blobs, creates deletion intents, spares blobs, decides deletes. |
| `WriteFoldSeal` | Writes the new fold seal. |
| `WritePoolStatistics` | Writes the pool statistics next to the new fold seal. A failure leaves the statistics unknown and does not fail the round. |
| `DeleteScheduledBlobs` | Deletes the bodies of blobs whose rows were `pending` in the parent state, removes eligible deletion intents in concurrent batches, including intents of spared blobs, and writes the outcome log. |
| `CommitRound` | Prunes old generations and replaces `gc/state`: the commit of the round. |
| `ReclaimUnusedGenerations` | Deletes generations a moved run left below the retention cursor. |
| `DeleteRemovedPartManifests` | Deletes manifests of removed parts after the commit adopted their removal. |
| `DeleteOrphanManifests` | Deletes the orphan manifests the fold nominated and the commit adopted. |
| `DeleteRemovedNamespaceObjects` | Deletes the objects of removed tables, under a 20-second budget. |
| `DeleteFoldedRefObjects` | Deletes ref logs that a durable fold cursor and a snapshot both cover, and superseded snapshots. |

A rebuild round runs `AcquireLease`, `ReconcileNamespaceCatalog`, `ReplayOwners`, `CheckMountLeases`, `WriteFoldSeal`, `WritePoolStatistics` and `CommitRound`, in this order. It deletes nothing. A rebuild of an absent or undecodable `gc/state` that holds no lease skips `AcquireLease`.

| `phase` | What it does |
|---|---|
| `ReplayOwners` | Reads the refs, snapshots and manifests of every table and counts their blob references into a new baseline. |

## Phase metrics {#phase-metrics}

The `phase_metrics` map of a `PhaseFinish` row has the keys below for its phase. Exceptions:

- A phase that throws lacks the keys it had not recorded yet.
- `adopted_seal_generation` is absent when the rebuild adopted no fold seal.
- A rebuild that refuses or throws inside `ReplayOwners` writes only `is_forced`, `is_baseline_absent` and `adopted_seal_generation`.

Keys ending in `_microseconds` are durations. Keys starting with `is_` are `0` or `1`. Request counts are in the `ProfileEvents` column of the same row. `AcquireLease`, `LoadParentRuns`, `GroupRefObjects`, `LoadFoldState` and `CommitRound` have no keys.

| `phase` | Key | Meaning |
|---|---|---|
| `ReconcileNamespaceCatalog` | `removing_rows_erased` | Catalog rows in state `Removing` erased because their removal finished. Set also when the phase throws. |
| `ReconcileNamespaceCatalog` | `creating_rows_cancelled` | Catalog rows in state `Creating` cancelled because the creator's mount lease shows it cannot finish. |
| `CheckMountLeases` | `mounts_live` | Mount leases that renewed or are still inside the observation window, so they cannot be fenced yet. |
| `CheckMountLeases` | `mounts_released` | Mount leases their server released cleanly. |
| `CheckMountLeases` | `mounts_already_fenced` | Mount leases fenced by an earlier round. Those this round fenced are in the `mounts_fenced` column. |
| `PlanFold` | `namespaces_changed` | Tables whose listed ref-log tail is above their folded cursor. The round defers when there are too few and no row decision is due. |
| `PlanFold` | `ref_log_keys_listed` | Ref logs the listing of the ref prefix returned. |
| `PlanFold` | `ref_keys_listed` | Keys that listing returned: ref logs and snapshots. |
| `ReadRefChanges` | `ref_logs_applied` | Ref logs folded whole. |
| `ReadRefChanges` | `namespaces_with_folded_logs` | Tables with at least one ref log folded. |
| `ReadRefChanges` | `namespaces_newly_held` | Tables a hold was placed on this round. All held tables are in the `namespaces_held` column. |
| `ReadRefChanges` | `namespace_removals_folded` | Table removals folded whole. |
| `ReadRefChanges` | `checkpoint_reads_ahead`, `ref_log_reads_ahead`, `manifest_reads_ahead` | Reads of that kind started ahead of the fold, through `cas_gc_io_concurrency`. |
| `ReadRefChanges` | `checkpoint_reads_ahead_used`, `ref_log_reads_ahead_used`, `manifest_reads_ahead_used` | Of them, results the fold used. The rest the fold passed without needing them. |
| `ReadRefChanges` | `checkpoint_reads_inline`, `ref_log_reads_inline`, `manifest_reads_inline` | Reads the fold made itself because none was started ahead. |
| `ReadRefChanges` | `checkpoint_wait_microseconds`, `ref_log_wait_microseconds`, `manifest_wait_microseconds` | Time the GC thread waited for results of that kind, inline reads included. |
| `ListDeletionIntents` | `intent_keys_listed` | Keys the one listing page of `blob-intents/` returned. |
| `ListDeletionIntents` | `blobs_nominated` | Blobs whose deletion intent may have no row. The fold checks them. |
| `ListDeletionIntents` | `intent_keys_unparsed` | Listed keys that are not deletion intents. |
| `ReduceBlobReferences` | `blob_deletes_decided` | Blob deletes the fold decided, also when deletion is suppressed. |
| `ReduceBlobReferences` | `intents_adopted` | Deletion intents without a row that the fold adopted. |
| `ReduceBlobReferences` | `blobs_spared_by_merge` | Rows dropped because their blob is referenced again. |
| `ReduceBlobReferences` | `is_frontier_complete` | `0` when the round could not prove its reference frontier complete. This suppresses deletion. |
| `ReduceBlobReferences` | `is_parent_unconfirmed` | `1` when the `HEAD` of `gc/state` after the intake did not show the leased version, so the round deleted nothing. |
| `ReduceBlobReferences` | `candidate_head_takes` | Answers the fold consumed for the `HEAD` of each blob that reached zero references in this round and has no row yet. |
| `ReduceBlobReferences` | `pending_head_reads_issued` | `HEAD`s sent before the body delete of a `pending` row, inline or ahead. Above `pending_head_takes` when a request was started ahead for a row the merge did not settle with it. |
| `ReduceBlobReferences` | `pending_head_takes` | Answers the fold consumed for those `HEAD`s. |
| `ReduceBlobReferences` | `pending_head_hinted_at_settle`, `spare_head_hinted_at_settle` | Rows whose `HEAD` started only when the fold reached the row, because the look-ahead had not offered it. `0` at `cas_gc_io_concurrency` 1. |
| `ReduceBlobReferences` | `spare_head_reads_ahead` | `HEAD`s of spared rows started on the GC I/O pool, including those started when the fold reached the row. |
| `ReduceBlobReferences` | `spare_head_reads_ahead_used` | Of them, answers the fold used. |
| `ReduceBlobReferences` | `spare_head_reads_inline` | `HEAD`s of spared rows the fold made itself. All of them at `cas_gc_io_concurrency` 1. |
| `ReduceBlobReferences` | `reduce_wait_microseconds` | Time the GC thread waited for answers from the GC I/O pool. It explains a slow round. It is not a throughput figure. |
| `ReduceBlobReferences` | `retirements_matched` | Edges the orphan-manifest sweep retired that were still present. A nonzero value makes the manifest figures of the pool statistics unknown until `SYSTEM CAS GC REBUILD FORCE`. |
| `WriteFoldSeal` | `seal_bytes` | Size of the new fold seal. |
| `WritePoolStatistics` | `statistics_bytes` | Size of the statistics object. `0` when it could not be built. |
| `WritePoolStatistics` | `is_statistics_written` | `1` when the object is at its key after this phase. |
| `WritePoolStatistics` | `gc_shards_without_counts` | GC shards whose referenced-blob counts are unknown. |
| `WritePoolStatistics` | `is_blob_sums_known` | `1` when the four blob figures of the fold seal are known. |
| `WritePoolStatistics` | `is_manifest_sums_known` | `1` when the four manifest figures of the fold seal are known. |
| `DeleteScheduledBlobs` | `blob_delete_jobs_scheduled` | Blob-delete workers enqueued on the I/O pool. One more worker runs on the round thread, so a shard that needs one worker enqueues none. |
| `DeleteScheduledBlobs` | `blob_delete_errors` | Rows without a recorded answer to their body delete at the end of this phase: a request failed for good, or the shard's deletes ended early or never started. The store may have deleted some of them. |
| `DeleteScheduledBlobs` | `delete_chunks` | Conditional blob-delete requests GC sent, including failed ones and those whose unanswered keys went back to the queue. |
| `DeleteScheduledBlobs` | `delete_chunk_jobs_failed` | Requests that failed for good. A request whose unanswered keys went back to the queue does not count. |
| `DeleteScheduledBlobs` | `delete_chunk_job_schedule_failures` | Refusals to enqueue a worker. |
| `DeleteScheduledBlobs` | `delete_blob_attempts_no_response` | Delete attempts that returned the AWS SDK error `NETWORK_CONNECTION`: a refused connection, or an attempt that timed out in the client. An S3 `RequestTimeout` response counts zero. |
| `DeleteScheduledBlobs` | `delete_blob_keys_resent` | Keys sent again: keys a failed request put back to the queue, plus the keys of each retry of a one-key request. |
| `DeleteScheduledBlobs` | `delete_blob_keys_per_chunk` | Keys of a regular conditional blob-delete request at the end of the phase. `0` when GC planned no blob deletes. See [blob-delete request size](/antalya/cas/configuration#gc-blob-delete-request-size). |
| `DeleteScheduledBlobs` | `delete_blob_keys_ceiling` | The largest request size used or tried while a hold lasts. `0` when there is no ceiling. See [blob-delete request size](/antalya/cas/configuration#gc-blob-delete-request-size). |
| `DeleteScheduledBlobs` | `delete_blob_throttle_answers` | Delete attempts the store answered with `SlowDown`, `ServiceUnavailable` (HTTP 503), HTTP 429 or `Throttling`, for the whole request or at least one key. |
| `DeleteScheduledBlobs` | `delete_blob_wave_microseconds` | Wall time of the conditional blob deletes, summed over the shards. `0` when GC planned no blob deletes. |
| `DeleteScheduledBlobs` | `delete_intent_requests` | Logical requests to delete intents. Includes failed requests, requests refused before reaching the backend and each single-key fallback request. |
| `DeleteScheduledBlobs` | `delete_intent_attempts` | Calls to the storage backend, including retries and failed attempts. A backend can reject a batch without sending an HTTP request. |
| `DeleteScheduledBlobs` | `delete_intent_keys_confirmed` | Input positions acknowledged by the backend, counted once per position. Parallel requests can confirm positions out of order. An already absent key also counts. |
| `DeleteScheduledBlobs` | `delete_intent_keys_per_chunk` | Regular request size in keys at the end of intent cleanup. A short final batch can contain fewer keys. |
| `DeleteScheduledBlobs` | `delete_intent_keys_ceiling` | Temporary upper bound on the request size at the end of intent cleanup. Zero when no such bound applies. |
| `DeleteScheduledBlobs` | `delete_intent_size_reductions` | Decreases in the regular request size caused by slow responses or retryable failures. A short tail or a lower backend limit does not count. |
| `DeleteScheduledBlobs` | `delete_intent_microseconds` | Elapsed time for the entire intent group, including retry waits, single-key fallback and waiting for workers to finish. |
| `DeleteScheduledBlobs` | `outcome_rows_dropped` | Delete outcomes not written to the outcome log because of its size limits. |
| `ReclaimUnusedGenerations` | `generations_reclaim_attempted` | Generations the phase started to reclaim, also one the work budget then stopped. |
| `ReclaimUnusedGenerations` | `objects_delete_attempted` | Objects of those generations the phase tried to delete, already-absent ones included. |
| `DeleteRemovedPartManifests` | `manifest_deletes_attempted` | Manifests of removed parts the phase tried to delete. `0` when deletion is suppressed. |
| `DeleteOrphanManifests` | `manifest_keys_listed` | Manifest keys on the listed page. |
| `DeleteOrphanManifests` | `orphan_manifests_deleted` | Orphan manifests deleted. |
| `DeleteOrphanManifests` | `manifests_undecodable` | Manifests the sweep could not decode and kept. |
| `DeleteOrphanManifests` | `orphan_manifests_retained` | Listed manifests the deletion premise kept: their table has no fold coverage, is held or is being removed, the seal of their writer epoch is not folded yet, or the work budget ran out. |
| `DeleteRemovedNamespaceObjects` | `namespaces_with_cleanup_evidence` | Tables of the new fold seal that carry cleanup evidence. |
| `DeleteRemovedNamespaceObjects` | `removed_namespace_pages` | Listing pages of removed tables the phase read. |
| `DeleteRemovedNamespaceObjects` | `removed_namespace_objects_listed` | Objects those pages listed. |
| `DeleteRemovedNamespaceObjects` | `removed_namespace_objects_deleted` | Objects of removed tables deleted. |
| `DeleteRemovedNamespaceObjects` | `removed_namespace_objects_leaked` | Objects whose delete failed or was not sent. A later round retries them. |
| `DeleteRemovedNamespaceObjects` | `is_time_budget_exhausted` | `1` when the 20-second budget stopped the phase with pages left. |
| `DeleteFoldedRefObjects` | `ref_objects_planned` | Ref logs and snapshots the phase planned to delete. Keys left are planned again next round. |
| `DeleteFoldedRefObjects` | `ref_objects_deleted` | Of them, keys whose delete request returned: deleted or already absent. |
| `DeleteFoldedRefObjects` | `namespaces_skipped` | Tables skipped because their catalog row or ref life changed. |
| `DeleteFoldedRefObjects` | `is_stopped_by_lease_move` | `1` when the GC lease moved and the phase stopped. |
| `DeleteFoldedRefObjects` | `is_stopped_by_unverified_authority` | `1` when the phase could not confirm it still leads, and stopped. |
| `ReplayOwners` | `namespaces_read` | Tables whose ref chain the rebuild replayed. |
| `ReplayOwners` | `gc_shards` | GC shards of the pool. |
| `ReplayOwners` | `refs_committed` | Committed parts counted. |
| `ReplayOwners` | `precommits_live` | Unfinished parts counted. |
| `ReplayOwners` | `blob_references` | References from those parts to blobs. |
| `ReplayOwners` | `adopted_seal_generation` | Generation of the fold seal the rebuild read holds from. Absent when it read none. |
| `ReplayOwners` | `is_forced` | `1` when the rebuild ran with `FORCE`: the `SYSTEM CAS GC REBUILD` command had it, or a request it joined had. |
| `ReplayOwners` | `is_baseline_absent` | `1` when the rebuild found no earlier fold seal and carried no hold forward. |

Notes on the keys:

- The `*_reads_ahead`, `*_reads_inline` and `*_wait_microseconds` keys depend on `cas_gc_io_concurrency`: at `1` the fold reads ahead nothing. The `*_reads_ahead_used` and `*_reads_inline` keys of one family sum to the reads the fold used. `pending_head_reads_issued`, the `spare_head_*` keys and `reduce_wait_microseconds` depend on it too.
- Per round and per family, the events `CASGCReadAheadHits`, `CASGCReadAheadMisses` and `CASGCReadAheadWasted` add `reads_ahead_used`, `reads_inline` and `reads_ahead - reads_ahead_used`.
- The counters of `DeleteScheduledBlobs` are recorded even when the phase throws. The failure rate among sent requests is `delete_chunk_jobs_failed / delete_chunks`.
- GC logs each change of the blob-delete request size and each end of a hold at debug level. Per shard it logs one warning with the number of requests whose unanswered keys went back to the queue, one warning when bad answers lowered the ceiling (naming the first), and one warning for the requests that failed for good (naming the first).
- The `delete_intent_*` metrics are zero when GC skips intent cleanup or has no intents to delete. If cleanup fails, the metrics include the work done up to the failure. A lost reply can leave more intents absent from storage than `delete_intent_keys_confirmed` reports. See [deletion intent request size](/antalya/cas/configuration#gc-intent-delete-request-size).
- `DiskS3DeleteObjects` on the `DeleteScheduledBlobs` row counts S3 requests for blob deletes and intent cleanup, retries included. `DiskS3ConditionalDeleteObjects` counts each signed conditional multi-key `DeleteObjects` attempt, also one that S3 answers with an error. A retry with one blob left uses `DeleteObject` and leaves it unchanged.

## Reading a failed round {#failed-round}

- The `PhaseFinish` row with `status = 'Failed'` names the phase the exception left. The `RoundFinish` row after it has `error_code` and `error`.
- A failed phase row carries only the keys the phase set before the exception. Most phases set their keys at the end, so a failed row often has none. Check with `mapContains` before reading a key as `0`.
- `ProfileEvents` of the failed phase row counts the requests the phase made up to the exception. The counters of the `RoundFinish` row count the work of the whole attempt, also after the commit.
- `blobs_scheduled_for_deletion`, `blobs_pending_delete` and the columns of what the fold found describe the GC state the attempt wrote. That state is durable only when `gc_generation` is set.
- A read-ahead request can finish after its phase ended. It then counts in the `ProfileEvents` of a later phase. The `RoundFinish` row counts it.

## Examples {#examples}

### One finished round {#sample-row}

```sql
SELECT event_time, event_type, status, disk_name, server_root_id, gc_round_number, gc_generation,
       trigger, duration_microseconds, blobs_deleted, manifests_deleted, anomalies, is_deletion_suppressed
FROM system.cas_gc_log
WHERE event_type = 'RoundFinish' AND disk_name = 'cas'
ORDER BY event_time_microseconds DESC
LIMIT 1
FORMAT Vertical
```

```text
Row 1:
──────
event_time:             2026-12-22 03:55:49
event_type:             RoundFinish
status:                 Ok
disk_name:              cas
server_root_id:         server-1
gc_round_number:        10
gc_generation:          10
trigger:                Scheduled
duration_microseconds:  1979565
blobs_deleted:          34
manifests_deleted:      1
anomalies:              0
is_deletion_suppressed: 0
```

### The last rounds of a disk {#last-rounds}

```sql
SELECT event_time, gc_round_number, status, gc_generation, error_code,
       duration_microseconds, blobs_newly_condemned, blobs_deleted, manifests_deleted, is_deletion_suppressed
FROM system.cas_gc_log
WHERE event_type = 'RoundFinish' AND disk_name = 'cas'
ORDER BY event_time_microseconds DESC
LIMIT 10
```

### Rounds that failed {#failed-rounds}

```sql
SELECT event_time, disk_name, gc_round_number, status, error_code, error
FROM system.cas_gc_log
WHERE event_type = 'RoundFinish' AND status IN ('Failed', 'Cancelled')
ORDER BY event_time_microseconds DESC
LIMIT 20
```

### Which phase dominates the rounds {#which-phase-dominates}

```sql
SELECT phase,
       count() AS rows,
       quantile(0.5)(duration_microseconds) AS p50_microseconds,
       quantile(0.99)(duration_microseconds) AS p99_microseconds,
       sum(duration_microseconds) AS total_microseconds
FROM system.cas_gc_log
WHERE event_type = 'PhaseFinish' AND disk_name = 'cas'
GROUP BY phase
ORDER BY total_microseconds DESC
```

### Which phase spends the `LIST` budget {#which-phase-lists}

```sql
SELECT phase, sum(ProfileEvents['S3ListObjects']) AS lists
FROM system.cas_gc_log
WHERE event_type = 'PhaseFinish' AND disk_name = 'cas'
GROUP BY phase
ORDER BY lists DESC
```

### Where the ref intake waits {#where-the-intake-waits}

```sql
SELECT gc_round_attempt_id, duration_microseconds,
       phase_metrics['checkpoint_wait_microseconds'] AS checkpoint_wait,
       phase_metrics['ref_log_wait_microseconds'] AS ref_log_wait,
       phase_metrics['manifest_wait_microseconds'] AS manifest_wait
FROM system.cas_gc_log
WHERE event_type = 'PhaseFinish' AND phase = 'ReadRefChanges' AND status = 'Ok' AND disk_name = 'cas'
ORDER BY event_time_microseconds DESC
LIMIT 20
```

### One round attempt, in order {#one-attempt}

Replace `...` with a `gc_round_attempt_id`.

```sql
SELECT event_type, phase_number, phase, status, duration_microseconds, phase_metrics
FROM system.cas_gc_log
WHERE gc_round_attempt_id = '...'
ORDER BY event_time_microseconds
```

## See also {#see-also}

- [`SYSTEM CAS GC RUN`](/antalya/cas/reference/statements#sql-gc-run): run one GC round synchronously.
- [`system.cas_gc`](/operations/system-tables/cas_gc): the round in flight.
- [`system.cas_log`](/operations/system-tables/cas_log): per-decision events of GC and writers.
- [`system.cas_pool_members`](/operations/system-tables/cas_pool_members): mount leases of the pool, one row per server id.
