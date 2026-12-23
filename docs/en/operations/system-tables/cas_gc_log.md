---
description: 'System table containing the rounds and phases of the content-addressed (CAS) MergeTree garbage collector.'
sidebar_label: 'cas_gc_log'
sidebar_position: 30
slug: /operations/system-tables/cas_gc_log
title: 'system.cas_gc_log'
doc_type: 'reference'
---

## Description {#description}

The `system.cas_gc_log` table has the garbage-collection rounds of content-addressed (CAS) disks. Every round
attempt writes a `RoundStart` row, one `PhaseFinish` row per phase it reached, and a `RoundFinish` row. All rows of
one attempt share a `gc_round_attempt_id`.

Rounds come from the background GC scheduler (`trigger = 'Scheduled'`), from
[`SYSTEM CAS GC RUN`](/sql-reference/statements/system#system-cas-gc-run) (`trigger = 'Manual'`), and from the
baseline rebuild that `SYSTEM CAS GC REBUILD` queues (`trigger = 'Rebuild'`). The round in
flight is in [`system.cas_gc`](/operations/system-tables/cas_gc).

The table exists when the `cas_gc_log` server setting is set; the shipped `config.xml` sets it. A server whose table
has an older structure renames that table to `cas_gc_log_N` and creates a new one.

Zero counts and false flags are valid measured values. NULL means no value is available for this row, including unmeasured, unknown, or inapplicable values. Non-nullable coordinates may use documented zero or empty sentinels. Partial-scan counts may be lower bounds.

Rows of a round that runs before the log starts wait in the log's queue. When the log starts, they enter its
normal flush cycle and are written at the next flush: after `flush_interval_milliseconds`, at the size threshold, or
on `SYSTEM FLUSH LOGS`. The queue takes its settings from the `cas_gc_log` section as read when it is first created,
and keeps them until restart. The first GC scheduler of a CAS disk creates it, or the log itself if none did. It holds at most `max_size_rows` rows. Rows above that are dropped.
The number of dropped rows is written to the server log when the queue is next drained, so not at all if the log
never starts. A server whose system logs never start keeps the rows in memory until it exits and never writes
them. `clickhouse-disks` and `clickhouse-local` keep no rows emitted before their logs start. Rows emitted after
the log has shut down, while the server stops, are dropped and not counted.

## Columns {#columns}

- `hostname` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — Host name of the server that ran the round.
- `event_date` ([Date](/sql-reference/data-types/date)) — Event date.
- `event_time` ([DateTime](/sql-reference/data-types/datetime)) — Event time.
- `event_time_microseconds` ([DateTime64(6)](/sql-reference/data-types/datetime64)) — Event time with microseconds.
- `query_id` ([String](/sql-reference/data-types/string)) — The `SYSTEM CAS GC RUN` query of a manual round; empty for a scheduled round.
- `thread_id` ([UInt64](/sql-reference/data-types/int-uint)) — OS thread that made the row.
- `thread_name` ([String](/sql-reference/data-types/string)) — Name of the thread that made the row.
- `event_type` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — `RoundStart`, `PhaseFinish` (one per phase the attempt reached) or `RoundFinish`.
- `phase_number` ([UInt8](/sql-reference/data-types/int-uint)) — Position of the phase in the phase list of the round kind, from `1`: the folding round or the rebuild, see [Phases](#phases). `0` on round rows. Phases the round did not run have no row, so numbers can skip.
- `phase` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — The phase a `PhaseFinish` row describes; empty on round rows. See [Phases](#phases).
- `status` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — How the round or phase ended: `Ok`, `NotLeader`, `TooFewChanges`, `Failed` or `Cancelled`. See [Statuses](#statuses).
- `error_code` ([Int32](/sql-reference/data-types/int-uint)) — Exception code of a `Failed` or `Cancelled` round; `0` on other rows, on phase rows, and on a refusal that did not throw. Monitor this column rather than `error`.
- `error` ([String](/sql-reference/data-types/string)) — Why the round failed or was refused: the exception message, or the refusal of a rebuild. A rebuild `NotLeader` row says that another GC leader holds the lease. Empty on phase rows.
- `duration_microseconds` ([UInt64](/sql-reference/data-types/int-uint)) — Duration of the phase or of the round. Phase durations do not sum to the round: the round also does untimed work between phases.
- `disk_name` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — Content-addressed disk the round ran on.
- `server_root_id` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — Server root of the server whose GC scheduler ran the round. Two pools can use the same root id: join with [`system.cas_pool_members`](/operations/system-tables/cas_pool_members) on `disk_name` and `server_root_id`.
- `gc_id` ([String](/sql-reference/data-types/string)) — Id of the GC scheduler that ran the round.
- `gc_round_attempt_id` ([String](/sql-reference/data-types/string)) — Id of the round attempt. Every row of one attempt carries it, and so do its rows in [`system.cas_log`](/operations/system-tables/cas_log). It exists also for an attempt that never led and for one that never committed.
- `gc_round_number` ([UInt64](/sql-reference/data-types/int-uint)) — The GC round the attempt works toward; `0` until the attempt knows it. A folding round knows it once it holds the GC lease; a rebuild, during its `ReplayOwners` phase, after reading the owners. Attempts that did not commit can share a number. A `TooFewChanges` round has the number of the round it would have committed.
- `gc_generation` ([Nullable(UInt64)](/sql-reference/data-types/nullable)) — On a `RoundFinish` row, the generation the attempt wrote with the GC state; `NULL` when no state write was confirmed. After an unresolved write (the error says `unresolved`) the state may have changed: read [`system.cas_gc`](/operations/system-tables/cas_gc) or run another round. A `Failed` or `Cancelled` row can have it: the exception came after the commit.
- `trigger` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — `Scheduled` (background tick), `Manual` (`SYSTEM CAS GC RUN`) or `Rebuild` (`SYSTEM CAS GC REBUILD`).
- `blobs_newly_condemned` ([UInt64](/sql-reference/data-types/int-uint)) — Blobs the attempt marked for deletion.
- `blobs_scheduled_for_deletion` ([UInt64](/sql-reference/data-types/int-uint)) — Condemned blobs whose deletion intent the attempt confirmed. A later round deletes their bodies.
- `blobs_deleted` ([UInt64](/sql-reference/data-types/int-uint)) — Blob deletes the store answered as removed or already absent, as `CASBlobsDeleted` counts.
- `blobs_already_absent` ([UInt64](/sql-reference/data-types/int-uint)) — The part of `blobs_deleted` the store answered as already absent.
- `blobs_replaced` ([UInt64](/sql-reference/data-types/int-uint)) — Blob deletes refused because the body has a newer version.
- `blobs_spared` ([UInt64](/sql-reference/data-types/int-uint)) — Condemned blobs referenced again and left alone.
- `blob_delete_failures` ([UInt64](/sql-reference/data-types/int-uint)) — Pending rows with a failed `HEAD` or blob delete job, plus one per refused job enqueue. A failure fails the round; its rows stay `pending` and the next round retries them.
- `blob_deletes_answered` ([UInt64](/sql-reference/data-types/int-uint)) — Blob deletes that got any answer: removed, already gone or replaced.
- `manifests_deleted` ([UInt64](/sql-reference/data-types/int-uint)) — Manifests of removed parts whose delete request returned. A batch delete does not tell removed from already absent.
- `mounts_fenced` ([UInt64](/sql-reference/data-types/int-uint)) — Mounts with an expired lease that the attempt fenced.
- `anomalies` ([UInt64](/sql-reference/data-types/int-uint)) — Fold anomalies the attempt recorded; the round survives them. A steady non-zero value needs a look at the server log.
- `is_deletion_suppressed` ([UInt8](/sql-reference/data-types/int-uint)) — `1` when the fold closed the gate on deleting blobs and objects: an anomaly, a held namespace, an incomplete reference frontier, an unconfirmed parent, or a stop request seen during the intake.
- `namespaces_held` ([UInt64](/sql-reference/data-types/int-uint)) — Namespaces the fold holds: their ref changes are not folded until the hold clears.
- `namespaces_in_frontier` ([UInt64](/sql-reference/data-types/int-uint)) — Namespaces the fold had to read to the end of their ref changes.
- `namespaces_proven` ([UInt64](/sql-reference/data-types/int-uint)) — Namespaces of the frontier the fold read to the end. Fewer than `namespaces_in_frontier` closes the deletion gate.
- `blobs_pending_delete` ([UInt64](/sql-reference/data-types/int-uint)) — Blobs with a confirmed deletion intent in the GC state the fold wrote; durable only when `gc_generation` is set.
- `phase_metrics` ([Map(LowCardinality(String), UInt64)](/sql-reference/data-types/map)) — Counts of the phase on a `PhaseFinish` row. See [Phase metrics](#phase-metrics).
- `ProfileEvents` ([Map(LowCardinality(String), UInt64)](/sql-reference/data-types/map)) — Counters of the attempt (`RoundFinish`) or of the phase (`PhaseFinish`), requests of the GC I/O workers included. A manual round counts its query's threads. Phase rows do not sum to the round row.

## Statuses {#statuses}

| `event_type` | `status` | Meaning |
|---|---|---|
| `RoundStart` | `Ok` | The attempt started. |
| `PhaseFinish` | `Ok` | The phase returned. It may have done nothing. |
| `PhaseFinish` | `Failed` | An exception left the phase. The `RoundFinish` row has the error. |
| `RoundFinish` | `Ok` | The round led, folded and committed, or a rebuild rebuilt `gc/state`. |
| `RoundFinish` | `NotLeader` | Another server holds the GC lease. |
| `RoundFinish` | `TooFewChanges` | The round led but did not fold: too few namespaces changed and no row decision was due. |
| `RoundFinish` | `Failed` | An exception ended the round, or a rebuild refused. `error` always says why. A refusal that throws, such as one over an unreadable fold seal, has its code in `error_code`; any other refusal has `0`. The next scheduled round retries a failed fold. A refused rebuild is not retried: its request is consumed. These codes clear without intervention: `S3_ERROR`, `NETWORK_ERROR`, `TIMEOUT_EXCEEDED` and `SOCKET_TIMEOUT` (the object storage refused or timed out), `ABORTED` (another GC leader moved the GC state) and `MEMORY_LIMIT_EXCEEDED` (a manual round hit the query's memory limit). Any other code needs a look. |
| `RoundFinish` | `Cancelled` | A stop ended the round: `SYSTEM CAS GC STOP`, a killed or timed-out manual query, or the disk's shutdown. |

A round with deletion suppressed is still `Ok`; see `is_deletion_suppressed`. A rebuild round that found another
server holding the GC lease is `NotLeader`. A rebuild round that refused for any other reason, for example because
`gc/state` was readable again without `FORCE` or changed under the rebuild, is `Failed` with the refusal in `error`.

A round that failed before its commit adopted nothing, and the next round redoes its work. A round that failed after
its commit has `gc_generation` set. Later rounds redo most of the cleanup it skipped, but not a generation
`ReclaimUnusedGenerations` did not finish: that is left to `cas-fsck`. See
[post-commit failures](/antalya/cas/architecture/garbage-collection#post-commit-failures).

On a `Cancelled` row, `error` is the message of the exception that ended the round, for example
`CAS GC round stopped by its scheduler` after `SYSTEM CAS GC STOP`. The code is usually `ABORTED` for
`SYSTEM CAS GC STOP` and `QUERY_WAS_CANCELLED` or `TIMEOUT_EXCEEDED` for a manual query, but any transient code can
appear, such as `NETWORK_ERROR` when the stop came after a write whose outcome is unknown. After a shutdown, the row
names the request the shutdown refused.

## Phases {#phases}

A folding round runs these phases in this order. A round writes a row only for the phases it reached: a deferred
round stops after `PlanFold` and `DeleteRemovedNamespaceObjects`, and a round that does not lead stops after
`AcquireLease`.

| `phase` | What it does | Main requests |
|---|---|---|
| `AcquireLease` | Acquire, renew or observe the GC lease. The only phase of a round that does not lead. | `gc/state` `GET` and compare-and-swap |
| `ReconcileNamespaceCatalog` | Erase catalog rows whose removal finished and cancel `Creating` rows whose creator cannot finish. | catalog `GET` and compare-and-swap; one mount-slot `GET` per creator |
| `CheckMountLeases` | Classify every mount slot and fence the expired ones. | `LIST` of the mount prefix, one `GET` per mount, one `PUT` per fence |
| `PlanFold` | List the ref prefix once and decide whether the round folds or defers. A deferred round runs `DeleteRemovedNamespaceObjects` next and ends. | one `LIST` of the ref prefix, two fold-seal `GET`s |
| `LoadParentRuns` | Read the runs of the parent fold seal for `ReclaimUnusedGenerations`. | one fold-seal `GET` |
| `GroupRefObjects` | Group the listed ref objects by namespace. | none |
| `LoadFoldState` | Read the adopted fold seal and take the parent fold state of each namespace from it. | two fold-seal `GET`s |
| `ReadRefChanges` | Read and fold every new ref log and the manifests its edges name. | one `GET` per new ref log and per manifest |
| `ListDeletionIntents` | List one page of `blob-intents/` to find deletion intents without a row. Absent from a round whose deletion is suppressed. | one `LIST` page |
| `ReduceBlobReferences` | Merge the reference changes per GC shard: condemn blobs, create deletion intents, spare blobs, decide deletes. | run `GET`s and `PUT`s, one `HEAD` per blob to decide, one `PUT` per intent created |
| `WriteFoldSeal` | Write the new fold seal. | one `PUT` |
| `WritePoolStatistics` | Write the pool statistics object next to the new fold seal. A failure leaves the statistics unknown and does not fail the round. | one `PUT` |
| `DeleteScheduledBlobs` | Delete the bodies of blobs whose rows were `pending` in the parent state, remove eligible deletion intents including those of spared blobs, and write the outcome log. | conditional deletes of blob bodies, sequential batches of deletion intents, one outcome-log `PUT` per shard |
| `CommitRound` | Prune old generations and replace `gc/state`: the round's commit. | prune `LIST`s and deletes, one compare-and-swap |
| `ReclaimUnusedGenerations` | Delete generations a moved run left below the retention cursor. | prefix `LIST`s and deletes |
| `DeleteRemovedPartManifests` | Delete manifests of removed parts after the commit adopted their removal. | batch `DELETE`s of up to `cas_gc_bulk_delete_chunk_keys` keys |
| `DeleteOrphanManifests` | Delete the orphan manifests the fold nominated and the commit adopted. | one `HEAD` and one exact-token `DELETE` per nomination |
| `DeleteRemovedNamespaceObjects` | Delete the objects of removed namespaces, under a 20-second budget. | per page: one `LIST`, a catalog read, batch and exact-token deletes |
| `DeleteFoldedRefObjects` | Delete ref logs that a durable fold cursor and a snapshot both cover, and superseded snapshots. | validation `GET`s per namespace; per chunk, one batch `DELETE` |

A rebuild round runs `AcquireLease`, `ReconcileNamespaceCatalog`, `ReplayOwners`, `CheckMountLeases`,
`WriteFoldSeal`, `WritePoolStatistics` and `CommitRound`, in this order. It deletes nothing. A rebuild of an absent
or undecodable `gc/state` that holds no lease skips `AcquireLease`.

| `phase` | What it does | Main requests |
|---|---|---|
| `ReplayOwners` | Read the refs, snapshots and manifests of every namespace and count their blob references into a new baseline. | one `LIST` of the ref prefix; `GET`s of snapshots, ref logs and manifests; run `PUT`s |

## Phase metrics {#phase-metrics}

A phase row carries every key of its phase in the table below, with these exceptions. A phase that throws lacks the
keys it had not recorded yet. `adopted_seal_generation` is absent when the rebuild adopted no fold seal. A rebuild
that refuses or throws inside `ReplayOwners` writes only `is_forced`, `is_baseline_absent` and
`adopted_seal_generation`. Keys ending in `_microseconds` are durations; keys starting with `is_` are `0` or `1`.
Request counts are in the `ProfileEvents` column of the same row.

`AcquireLease`, `LoadParentRuns`, `GroupRefObjects`, `LoadFoldState` and `CommitRound` have no keys.

| `phase` | Key | Meaning |
|---|---|---|
| `ReconcileNamespaceCatalog` | `removing_rows_erased` | Catalog rows in state `Removing` erased because their removal finished. Set also when the phase throws. |
| `ReconcileNamespaceCatalog` | `creating_rows_cancelled` | Catalog rows in state `Creating` cancelled because the creator's mount slot shows it cannot finish. |
| `CheckMountLeases` | `mounts_live` | Mount slots that renewed their lease or are still inside the observation window, so they cannot be fenced yet. |
| `CheckMountLeases` | `mounts_released` | Mount slots whose server released them cleanly. |
| `CheckMountLeases` | `mounts_already_fenced` | Mount slots fenced by an earlier round. Mounts this round fenced are in the `mounts_fenced` column. |
| `PlanFold` | `namespaces_changed` | Namespaces whose listed ref-log tail is above their folded cursor. The round defers when there are too few of them and no row decision is due. |
| `PlanFold` | `ref_log_keys_listed` | Ref logs the listing of the ref prefix returned. |
| `PlanFold` | `ref_keys_listed` | Keys the listing of the ref prefix returned: ref logs, snapshots and checkpoints. |
| `ReadRefChanges` | `ref_logs_applied` | Ref logs folded whole. |
| `ReadRefChanges` | `namespaces_with_folded_logs` | Namespaces with at least one ref log folded. |
| `ReadRefChanges` | `namespaces_newly_held` | Namespaces a hold was placed on this round. All held namespaces are in the `namespaces_held` column. |
| `ReadRefChanges` | `namespace_removals_folded` | Namespace removals folded whole. |
| `ReadRefChanges` | `checkpoint_reads_ahead` | Namespace checkpoint reads started ahead of the fold, through `cas_gc_io_concurrency`. |
| `ReadRefChanges` | `checkpoint_reads_ahead_used` | Of them, results the fold used. The rest the fold passed without needing them. |
| `ReadRefChanges` | `checkpoint_reads_inline` | Namespace checkpoint reads the fold made itself because none was started ahead. |
| `ReadRefChanges` | `checkpoint_wait_microseconds` | Time the GC thread waited for namespace checkpoint results, inline reads included. |
| `ReadRefChanges` | `ref_log_reads_ahead` | Ref log reads started ahead of the fold, through `cas_gc_io_concurrency`. |
| `ReadRefChanges` | `ref_log_reads_ahead_used` | Of them, results the fold used. The rest the fold passed without needing them. |
| `ReadRefChanges` | `ref_log_reads_inline` | Ref log reads the fold made itself because none was started ahead. |
| `ReadRefChanges` | `ref_log_wait_microseconds` | Time the GC thread waited for ref log results, inline reads included. |
| `ReadRefChanges` | `manifest_reads_ahead` | Manifest reads started ahead of the fold, through `cas_gc_io_concurrency`. |
| `ReadRefChanges` | `manifest_reads_ahead_used` | Of them, results the fold used. The rest the fold passed without needing them. |
| `ReadRefChanges` | `manifest_reads_inline` | Manifest reads the fold made itself because none was started ahead. |
| `ReadRefChanges` | `manifest_wait_microseconds` | Time the GC thread waited for manifest results, inline reads included. |
| `ListDeletionIntents` | `intent_keys_listed` | Keys the one listing page of `blob-intents/` returned. |
| `ListDeletionIntents` | `blobs_nominated` | Blobs whose deletion intent may have no row; the fold checks them. |
| `ListDeletionIntents` | `intent_keys_unparsed` | Listed keys that are not deletion intents. |
| `ReduceBlobReferences` | `blob_deletes_decided` | Blob deletes the fold decided, also when deletion is suppressed. |
| `ReduceBlobReferences` | `intents_adopted` | Deletion intents without a row that the fold adopted. |
| `ReduceBlobReferences` | `blobs_spared_by_merge` | Rows dropped because their blob is referenced again. |
| `ReduceBlobReferences` | `is_frontier_complete` | 0 when the round could not prove its reference frontier complete, which suppresses deletion. |
| `ReduceBlobReferences` | `is_parent_unconfirmed` | 1 when the `HEAD` of `gc/state` after the intake did not show the leased version, so the round deleted nothing. |
| `ReduceBlobReferences` | `candidate_head_takes` | Answers the fold consumed for the `HEAD` of each blob that reached zero in this round and has no row yet. The `HEAD` runs in the same job as the blob's intent create. |
| `ReduceBlobReferences` | `pending_head_reads_issued` | `HEAD`s sent before the body delete of a `pending` row, inline or ahead. Equal to `pending_head_takes` at `cas_gc_io_concurrency` 1, and above it when a request was started ahead for a row the merge did not settle with it. |
| `ReduceBlobReferences` | `pending_head_takes` | Answers the fold consumed for those `HEAD`s. |
| `ReduceBlobReferences` | `pending_head_hinted_at_settle` | Rows whose `HEAD` was started only when the fold reached the row, because the look-ahead had not offered it. 0 at `cas_gc_io_concurrency` 1. |
| `ReduceBlobReferences` | `spare_head_reads_ahead` | `HEAD`s of spared rows started on the GC I/O pool, through `cas_gc_io_concurrency`, including those started when the fold reached the row. |
| `ReduceBlobReferences` | `spare_head_reads_ahead_used` | Of them, answers the fold used. The rest the fold passed without needing them. |
| `ReduceBlobReferences` | `spare_head_reads_inline` | `HEAD`s of spared rows the fold made itself because none was started. All of them at `cas_gc_io_concurrency` 1. |
| `ReduceBlobReferences` | `spare_head_hinted_at_settle` | Spared rows whose `HEAD` was started only when the fold reached the row, because the look-ahead had not offered it. 0 at `cas_gc_io_concurrency` 1. |
| `ReduceBlobReferences` | `reduce_wait_microseconds` | Microseconds the GC thread spent waiting for answers from the GC I/O pool: for the create jobs and for the `pending` and spared row `HEAD`s, including requests that ran inline at `cas_gc_io_concurrency` 1, and for dropping hinted `pending` and spared row `HEAD`s that were not needed. It explains a slow round and is not a throughput figure. |
| `ReduceBlobReferences` | `retirements_matched` | Edges the orphan-manifest sweep retired that were still present. A nonzero value makes the manifest figures of the pool statistics unknown until `SYSTEM CAS GC REBUILD FORCE`. |
| `WriteFoldSeal` | `seal_bytes` | Size of the new fold seal. |
| `WritePoolStatistics` | `statistics_bytes` | Size of the statistics object. 0 when it could not be built. |
| `WritePoolStatistics` | `is_statistics_written` | 1 when the object is at its key after this phase. |
| `WritePoolStatistics` | `gc_shards_without_counts` | GC shards whose referenced-blob counts are unknown. |
| `WritePoolStatistics` | `is_blob_sums_known` | 1 when the four blob figures of the fold seal are known. |
| `WritePoolStatistics` | `is_manifest_sums_known` | 1 when the four manifest figures of the fold seal are known. |
| `DeleteScheduledBlobs` | `blob_delete_jobs_scheduled` | Blob-delete workers enqueued on the I/O pool. One more worker runs on the round thread, so a shard that needs one worker enqueues none. |
| `DeleteScheduledBlobs` | `blob_delete_errors` | Rows whose body delete failed in this phase: the rows a request that failed for good left unanswered, and the rows not sent because a delete marker, an internal error, a stop or a refused admission ended the shard's deletes, a worker failed, or the pool refused every worker. A request that got no reply counts all its rows, even those the store deleted. |
| `DeleteScheduledBlobs` | `delete_chunks` | Conditional blob-delete requests GC sent in this phase, including those that failed and those whose unanswered keys went back to the queue. A retry of a one-key request belongs to the same request. |
| `DeleteScheduledBlobs` | `delete_chunk_jobs_failed` | One per request that failed for good. A request whose unanswered keys went back to the queue does not count. |
| `DeleteScheduledBlobs` | `delete_chunk_job_schedule_failures` | One per refusal to enqueue a worker. |
| `DeleteScheduledBlobs` | `delete_blob_attempts_no_response` | Conditional blob delete attempts that returned the AWS SDK error `NETWORK_CONNECTION`: a refused connection or an attempt that timed out in the client, including the last failed attempt. An S3 `RequestTimeout` response contributes zero. |
| `DeleteScheduledBlobs` | `delete_blob_keys_resent` | Keys sent again: every key a failed request put back to the queue, counted when it is sent again, plus the keys of each retry of a one-key request. |
| `DeleteScheduledBlobs` | `delete_blob_keys_per_chunk` | Keys of a regular conditional blob-delete request at the end of the phase. It starts at `cas_gc_blob_delete_initial_chunk_keys`, moves to a tried size that wins a trial round, and drops to the ceiling after a bad answer; see [blob-delete request size](/antalya/cas/configuration#gc-blob-delete-request-size). Zero when GC planned no blob deletes. |
| `DeleteScheduledBlobs` | `delete_blob_keys_ceiling` | The largest conditional blob-delete request size used or tried while a hold lasts, at the end of the phase. A request sent after the last change of the size or the ceiling sets or lowers it when it is slow, partly answered with retryable errors, or failed with a retryable error, a one-key request after its retries included; it goes away when its hold of answered requests ends; see [blob-delete request size](/antalya/cas/configuration#gc-blob-delete-request-size). Zero when there is no ceiling. |
| `DeleteScheduledBlobs` | `delete_blob_throttle_answers` | Conditional blob delete attempts the store answered with `SlowDown`, `ServiceUnavailable` (HTTP 503), HTTP 429 or `Throttling`, for the whole request or for at least one key. |
| `DeleteScheduledBlobs` | `delete_blob_wave_microseconds` | Wall time of the conditional blob deletes, summed over the shards: from the start of a shard's workers to the end of its last one. Zero when GC planned no blob deletes. |
| `DeleteScheduledBlobs` | `delete_intent_requests` | Logical requests to delete intents. Includes failed requests, requests refused before reaching the backend and each single-key fallback request. |
| `DeleteScheduledBlobs` | `delete_intent_attempts` | Calls to the storage backend, including retries and failed attempts. A backend can reject a batch without sending an HTTP request. |
| `DeleteScheduledBlobs` | `delete_intent_keys_confirmed` | Positions in the ordered list of intent keys that the backend acknowledged, counted once per position. An already absent key also counts. |
| `DeleteScheduledBlobs` | `delete_intent_keys_per_chunk` | Regular request size in keys at the end of intent cleanup. A short final batch can contain fewer keys. |
| `DeleteScheduledBlobs` | `delete_intent_keys_ceiling` | Temporary upper bound on the request size at the end of intent cleanup. Zero when no such bound applies. |
| `DeleteScheduledBlobs` | `delete_intent_size_reductions` | Decreases in the regular request size caused by slow responses or retryable failures. A short tail or a lower backend limit does not count. |
| `DeleteScheduledBlobs` | `delete_intent_microseconds` | Wall time spent sending deletion intent requests, including retry waits and single-key fallback. |
| `DeleteScheduledBlobs` | `outcome_rows_dropped` | Delete outcomes not written to the outcome log because of its size limits. |
| `ReclaimUnusedGenerations` | `generations_reclaim_attempted` | Generations the phase started to reclaim, also one the work budget then stopped. |
| `ReclaimUnusedGenerations` | `objects_delete_attempted` | Objects of those generations the phase tried to delete, already-absent ones included. |
| `DeleteRemovedPartManifests` | `manifest_deletes_attempted` | Manifests of removed parts the phase tried to delete. 0 when deletion is suppressed. |
| `DeleteOrphanManifests` | `manifest_keys_listed` | Manifest keys on the listed page. |
| `DeleteOrphanManifests` | `orphan_manifests_deleted` | Orphan manifests deleted. |
| `DeleteOrphanManifests` | `manifests_undecodable` | Manifests the sweep could not decode and kept. |
| `DeleteOrphanManifests` | `orphan_manifests_retained` | Listed manifests the deletion premise kept: their namespace has no fold coverage, is held or is being removed, the seal of their writer epoch is not folded yet, or the round's budget of the sweep ran out. |
| `DeleteRemovedNamespaceObjects` | `namespaces_with_cleanup_evidence` | Namespaces of the new fold seal that carry cleanup evidence. |
| `DeleteRemovedNamespaceObjects` | `removed_namespace_pages` | Listing pages of removed namespaces the phase read. |
| `DeleteRemovedNamespaceObjects` | `removed_namespace_objects_listed` | Objects those pages listed. |
| `DeleteRemovedNamespaceObjects` | `removed_namespace_objects_deleted` | Objects of removed namespaces deleted. |
| `DeleteRemovedNamespaceObjects` | `removed_namespace_objects_leaked` | Objects whose delete failed or was not sent; a later round retries them. |
| `DeleteRemovedNamespaceObjects` | `is_time_budget_exhausted` | 1 when the 20-second time budget stopped the phase with pages left. |
| `DeleteFoldedRefObjects` | `ref_objects_planned` | Ref logs and snapshots the phase planned to delete. Keys left are planned again next round. |
| `DeleteFoldedRefObjects` | `ref_objects_deleted` | Of them, keys whose delete request returned: deleted or already absent. |
| `DeleteFoldedRefObjects` | `namespaces_skipped` | Namespaces skipped because their catalog row or ref life changed. |
| `DeleteFoldedRefObjects` | `is_stopped_by_lease_move` | 1 when the GC lease moved and the phase stopped. |
| `DeleteFoldedRefObjects` | `is_stopped_by_unverified_authority` | 1 when the phase could not confirm it still leads, and stopped. |
| `ReplayOwners` | `namespaces_read` | Tables whose ref chain the rebuild replayed. |
| `ReplayOwners` | `gc_shards` | GC shards of the pool. |
| `ReplayOwners` | `refs_committed` | Committed parts counted. |
| `ReplayOwners` | `precommits_live` | Unfinished parts counted. |
| `ReplayOwners` | `blob_references` | References from those parts to blobs. |
| `ReplayOwners` | `adopted_seal_generation` | Generation of the fold seal the rebuild read holds from. Absent when it read none. |
| `ReplayOwners` | `is_forced` | 1 when the rebuild ran with `FORCE`: the `SYSTEM CAS GC REBUILD` command had it, or a request it joined had. |
| `ReplayOwners` | `is_baseline_absent` | 1 when the rebuild found no earlier fold seal and carried no hold forward. |

The `*_reads_ahead`, `*_reads_inline` and `*_wait_microseconds` keys depend on `cas_gc_io_concurrency`: at `1` the
fold reads ahead nothing. The `*_reads_ahead_used` and `*_reads_inline` keys of one family sum to the reads the fold
used. `pending_head_reads_issued`, `pending_head_hinted_at_settle`, the `spare_head_*` keys and `reduce_wait_microseconds` depend
on it too; the takes do not.

Per round and per family, the events `CASGCReadAheadHits`, `CASGCReadAheadMisses` and `CASGCReadAheadWasted` add
`reads_ahead_used`, `reads_inline` and `reads_ahead - reads_ahead_used` of the same family.

The scheduling and failure counters of `DeleteScheduledBlobs` are recorded even when the phase throws. For the
failure rate among sent requests, divide `delete_chunk_jobs_failed` by `delete_chunks`. A request whose keys went
back to the queue counts in `delete_chunks` only; a refusal to enqueue a worker counts in neither.

The `delete_intent_*` metrics are zero when GC skips intent cleanup or has no intents to delete. If cleanup fails,
the metrics include the work done up to the failure. A lost reply can leave more intents absent from storage than
`delete_intent_keys_confirmed` reports. See [deletion intent request size](/antalya/cas/configuration#gc-intent-delete-request-size).

The `DeleteScheduledBlobs` row's `DiskS3DeleteObjects` includes S3 requests for both blob deletes and intent cleanup,
including retries. `DiskS3ConditionalDeleteObjects` counts each signed conditional multi-key `DeleteObjects`
attempt, even when S3 returns an error. If a retry has only one blob left, GC uses `DeleteObject` and the counter
stays unchanged. The server-wide value also includes conditional `DeleteObjects` attempts made by capability
probes.

## Reading a failed round {#failed-round}

- The `PhaseFinish` row with `status = 'Failed'` names the phase the exception left. The `RoundFinish` row after it
  has `error_code` and `error`.
- A failed phase row carries only the keys the phase set before the exception. Most phases set their keys at the end,
  so a failed row often has none. Check with `mapContains` before reading a key as `0`.
- `ProfileEvents` of the failed phase row counts the requests the phase made up to the exception.
- The counters of the `RoundFinish` row count the work the attempt did before the exception, also after the commit.
- `blobs_scheduled_for_deletion`, `blobs_pending_delete` and the columns of what the fold found describe the GC state
  the attempt wrote. That state is confirmed durable only when `gc_generation` is set.
- A request that the fold read-ahead started can finish after its phase ended. It then counts in the `ProfileEvents`
  of a later phase. The `RoundFinish` row counts it.

## Examples {#examples}

The last rounds of a disk:

```sql
SELECT event_time, gc_round_number, status, gc_generation, error_code,
       duration_microseconds, blobs_newly_condemned, blobs_deleted, manifests_deleted, is_deletion_suppressed
FROM system.cas_gc_log
WHERE event_type = 'RoundFinish' AND disk_name = 'ca'
ORDER BY event_time_microseconds DESC
LIMIT 10;
```

Which phase dominates the rounds:

```sql
SELECT phase,
       count() AS rows,
       quantile(0.5)(duration_microseconds) AS p50_microseconds,
       quantile(0.99)(duration_microseconds) AS p99_microseconds,
       sum(duration_microseconds) AS total_microseconds
FROM system.cas_gc_log
WHERE event_type = 'PhaseFinish' AND disk_name = 'ca'
GROUP BY phase
ORDER BY total_microseconds DESC;
```

Which phase spends the `LIST` budget:

```sql
SELECT phase, sum(ProfileEvents['S3ListObjects']) AS lists
FROM system.cas_gc_log
WHERE event_type = 'PhaseFinish' AND disk_name = 'ca'
GROUP BY phase
ORDER BY lists DESC;
```

Where the ref intake waits, per source:

```sql
SELECT gc_round_attempt_id, duration_microseconds,
       phase_metrics['checkpoint_wait_microseconds'] AS checkpoint_wait,
       phase_metrics['ref_log_wait_microseconds'] AS ref_log_wait,
       phase_metrics['manifest_wait_microseconds'] AS manifest_wait
FROM system.cas_gc_log
WHERE event_type = 'PhaseFinish' AND phase = 'ReadRefChanges' AND status = 'Ok' AND disk_name = 'ca'
ORDER BY event_time_microseconds DESC
LIMIT 20;
```

One round attempt, in order:

```sql
SELECT event_type, phase_number, phase, status, duration_microseconds, phase_metrics
FROM system.cas_gc_log
WHERE gc_round_attempt_id = '...'
ORDER BY event_time_microseconds;
```

## See Also {#see-also}

- [`SYSTEM CAS GC RUN`](/sql-reference/statements/system#system-cas-gc-run) — run one GC round synchronously.
- [`system.cas_gc`](/operations/system-tables/cas_gc) — the round in flight.
- [`system.cas_log`](/operations/system-tables/cas_log) — per-decision events of the GC and the writers.
- [`system.cas_pool_members`](/operations/system-tables/cas_pool_members) — mount slots of the pool, one row per `server_root_id`.
