---
description: 'Profile events and current metrics specific to the Antalya build.'
keywords: ['antalya', 'profile events', 'metrics', 'system.events', 'system.metrics']
sidebar_label: 'Profile Events and Metrics'
sidebar_position: 50
slug: /antalya/metrics-and-events
title: 'Antalya Profile Events and Metrics'
doc_type: 'reference'
---

# Antalya profile events and metrics {#antalya-profile-events-and-metrics}

This page lists profile events and current metrics specific to this Antalya build.
Each row is the name and the `description` the server returns from
[`system.events`](/operations/system-tables/events) or
[`system.metrics`](/operations/system-tables/metrics). The text is the documentation string in
`src/Common/ProfileEvents.cpp` or `src/Common/CurrentMetrics.cpp`.

Profile events are cumulative counters. A counter that has never incremented is absent from
`system.events` unless the query sets `system_events_show_zero_values = 1`. A server restart resets
them. Per-query increments are in `system.query_log` (`ProfileEvents`), and the server-wide history
is in [`system.metric_log`](/operations/system-tables/metric_log) (`ProfileEvent_*` columns).

The type says how to read the counter: `Number` is a count, `Bytes` is a size, and `Microseconds`
or `Milliseconds` is accumulated time.

```sql
SELECT event, value, description
FROM system.events
WHERE event LIKE 'CAS%'
    OR event = 'DiskS3ConditionalDeleteObjects'
ORDER BY event
SETTINGS system_events_show_zero_values = 1
```

Current metrics are gauges. `system.metrics` always returns the current value, including zero.
History is in `system.metric_log` (`CurrentMetric_*` columns).

```sql
SELECT metric, value, description
FROM system.metrics
WHERE metric LIKE 'CAS%'
    OR metric IN (
        'Export',
        'IsSwarmModeEnabled',
        'PuffinFilesCacheBytes',
        'PuffinFilesCacheFiles')
ORDER BY metric
```

## Profile events {#profile-events}

### Content-addressed storage {#cas}

Counters for [content-addressed storage](/antalya/cas). For which of them to watch first, see
[CAS monitoring](/antalya/cas/operations/monitoring).

#### Lifecycle {#cas-lifecycle}

Pool lifecycle and teardown. A non-zero value here is an incident signal.

| Event | Type | Description |
| --- | --- | --- |
| `CASDetachedWorkDrainTimeouts` | `Number` | Counts CAS storage teardowns whose bounded wait for detached background work expired with work still in flight. The teardown proceeds, but for that teardown it could not be established that no tracked task still holds the pool. Expected to stay at zero. |
| `CASDisksIdentityLost` | `Number` | Counts CAS pools that entered the IdentityLost lifecycle state: the pool sentinels (_pool_meta and the owner anchor) were observed authoritatively absent (both KeyAbsent), or a self-remount found the owner foreign, retired or at another life (also the admin pool of a SYSTEM CAS DROP POOL MEMBER run whose own claim was lost; its log line names the run). IdentityLost is a fail-loud TERMINAL state -- store-class access fails loud from this point and this pool's background threads (remount + GC) self-exit; there is no observer. Recover by SYSTEM CAS FORGET or a restart; a restart is refused while the owner is another server's or the sentinels are gone over existing data, and a matching-sentinel restore does not auto-revive. |
| `CASDisksVanished` | `Number` | Counts CAS pools that entered a terminal Vanished lifecycle state (replaced / forgotten): the pool's data root was proven foreign (pool_id mismatch) or was decommissioned by SYSTEM CAS FORGET. The disk stays registered but store-class access fails loud with a typed error naming the sub-state; restart re-registers the name. |
| `CASGCLogEarlyLimitReached` | `Number` | Set to 1 the first time the early limit of `system.cas_gc_log` refuses a row, so the value 1 means at least one row is missing. Until the log starts, at most 256 rows are kept for all disks together; if the log never starts, they are never written. The value 0 is not a delivery guarantee: rows kept by a log that never starts, and rows lost to a full queue or a failed flush, are not counted. |
| `CASLogEarlyLimitReached` | `Number` | Set to 1 the first time the early limit of `system.cas_log` refuses a producer's check or a row. A refused check normally precedes a row that is then not emitted, so the value 1 means rows are probably missing. Until the log starts, at most 256 rows are kept for all disks together; if the log never starts, they are never written. The value 0 is not a delivery guarantee: rows kept by a log that never starts, and rows lost to a full queue or a failed flush, are not counted. |

#### Objects written, reused and deleted {#cas-objects}

What part writes and GC did to blobs and manifests, in objects and payload bytes.

| Event | Type | Description |
| --- | --- | --- |
| `CASBlobsDeleted` | `Number` | Number of CAS blob body deletes GC sent that the store answered as removed or already absent. A body already gone before the delete step, or replaced by a writer, is not counted. |
| `CASBlobsDeletedBytes` | `Bytes` | Payload bytes, without the blob header, of the bodies counted by `CASBlobsDeleted`, from the size GC recorded when it condemned each one. |
| `CASBlobsReused` | `Number` | Number of times a part write needed a CAS blob and used a body already present instead of uploading it: found by `HEAD`, or trusted through a published manifest. Counted per use, not per distinct blob. |
| `CASBlobsReusedBytes` | `Bytes` | Payload bytes of the blobs counted by `CASBlobsReused`. |
| `CASBlobsWritten` | `Number` | Number of CAS blob bodies a part write published and received a success answer for, including uploads over a body with a deletion intent and server-side copies. A publication whose answer was lost and whose body the next attempt finds present counts in `CASBlobsReused` instead. |
| `CASBlobsWrittenBytes` | `Bytes` | Payload bytes, without the blob header, of the bodies counted by `CASBlobsWritten`. |
| `CASBlobsWrittenOverIntent` | `Number` | Number of CAS blob writes that found the body's incarnation under a deletion intent and published the body again instead of adopting it. Also counted in `CASBlobsWritten`. |
| `CASInlineFilesWrittenBytes` | `Bytes` | Payload bytes of the files stored inside the manifests counted by `CASManifestsWritten`. |
| `CASManifestsDeleted` | `Number` | Number of CAS manifest keys in successful GC delete calls, including keys those calls report already absent. |
| `CASManifestsWritten` | `Number` | Number of CAS part manifests a part write wrote, counted when the store confirms the write. A manifest of a part write that fails later still counts. |

#### Blob requests {#cas-blob-requests}

These counters cover blob publication attempts of every caller. The requests of every key family by
outcome are in [`cas_requests_total`](#cas-requests-total); the requests of one query are described
under [requests of one query](#cas-requests-of-one-query).

| Event | Type | Description |
| --- | --- | --- |
| `CASBlobPublishAttemptFailed` | `Number` | Number of CAS blob publication attempts that failed with an ambiguous or retryable error. The writer observes the blob again and publishes a fresh envelope, up to the attempt limit. |
| `CASBlobPublishGaveUp` | `Number` | Number of CAS blob publications that ended with an exception after at least one failed attempt, for example at the attempt limit or the deadline. |

#### Conditional batch delete {#cas-bulk-delete}

CAS uses conditional batch deletion for blobs on S3 disks.

| Event | Type | Description |
| --- | --- | --- |
| `DiskS3ConditionalDeleteObjects` | `Number` | Number of signed multi-key S3 disk DeleteObjects attempts with per-key ETags, including retries and capability probes. |

#### Garbage collection {#cas-gc}

These counters cover GC rounds and retirement.
Day-to-day interpretation is on the [monitoring](/antalya/cas/operations/monitoring) page.

| Event | Type | Description |
| --- | --- | --- |
| `CASGCFoldsSuppressed` | `Number` | Number of CAS GC folds with blob-body and deletion-intent deletion disabled because of an anomaly, an incomplete reference frontier, a held namespace, an unconfirmed parent, or a stop request seen during intake. In system.cas_gc_log, the RoundFinish row reports is_deletion_suppressed and namespaces_held, and the ReduceBlobReferences phase reports is_frontier_complete and is_parent_unconfirmed when reduction completes; after an intake abort the namespaces_held tally can differ from the holds the seal carries. If the fold seal was written, inspect ref_lives in cas-inspect output for coverage.hold.reason. The suppression log reports when the round was asked to stop. |
| `CASGCNamespaceCleanupLeaks` | `Number` | Number of dead-life namespace objects whose reclamation the perpetual janitor could not confirm because HEAD, exact-delete or a batch delete failed. Each occurrence is logged with the key, or the first key of the batch, and remains leak-only: it neither suppresses destructive GC nor blocks catalog lifecycle progress. |
| `CASGCRetiredBodyDeleteFailed` | `Number` | Counts each CAS GC pending row with a failed `HEAD` or body-delete job, plus one per refused job enqueue. A failure leaves the round uncommitted. |
| `CASInlineWriteMemoryBudgetSpills` | `Number` | Number of CAS inline-candidate files spilled to local staging because their transaction could not reserve more payload memory. |
| `CASGCStuckRemovals` | `Number` | Number of times GC planning observed a `Removing` namespace that had been removing for at least `gc_stuck_removal_rounds` rounds (default 10) without terminal cleanup evidence. Counted once per namespace per planning pass; diagnostic only, with no effect on folding, suppression, appends, or deletion. |
| `CASGCReadAheadHits` | `Number` | Number of CAS GC reads whose request was started ahead of the fold reaching it. Counted once per read family per round, over checkpoints, ref logs, manifests, and the `HEAD`s of `pending` and spared rows. Compare with `CASGCReadAheadMisses` and `CASGCReadAheadWasted`. |
| `CASGCReadAheadMisses` | `Number` | Number of CAS GC reads the fold made inline because nothing had started them ahead. All reads at `cas_gc_io_concurrency` 1. Counted once per read family per round. |
| `CASGCReadAheadWasted` | `Number` | Number of CAS GC reads started ahead and never taken by the fold, for example the ref logs read ahead of a walk that stops at a hold or at the end of its time slice. Counted once per read family per round. |
| `CASGCRoundsFailed` | `Number` | Number of CAS GC round attempts on this server that ended `Failed`: an exception that no stop caused, or a queued rebuild that refuses for any reason other than another leader holding the lease, including a rebuild without `FORCE` on a healthy pool that is refused before it takes the lease. Healthy value: zero or rare. A rebuild request refused before any round is queued, such as a rebuild without `FORCE` on a healthy pool, raises `BAD_ARGUMENTS` and is not counted. A failed ordinary round is retried at a later tick, so an isolated failure is not damage. |
| `CASFsckRunsFailed` | `Number` | Number of `SYSTEM CAS FSCK` runs on this server that ended with an exception, for example a store error during the scan. The `CASFsck*` metrics still show the previous run, so a failed run is visible only here. A run refused before the scan starts, such as on a disk that is not live, is not counted. Healthy value: zero. |
| `CASGCRoundsCancelled` | `Number` | Number of CAS GC round attempts on this server that ended `Cancelled`: `SYSTEM CAS GC STOP`, a killed manual query, or the disk teardown stopped them. Expected after a stop and at shutdown. |
| `CASGCUnappliedFoldedTransactions` | `Number` | Number of ref transactions a GC round folded and merged but whose blob deltas never reached a shard reducer. Always 0 on a healthy round; a nonzero value fails the round closed, because the round would otherwise advance its fold cursor past a transaction it never applied. |
| `CASGCUndecodableBlobBody` | `Number` | Number of blob bodies a CAS GC round met that are shorter than the pool's blob envelope. `GC` records no row for such a body, carries an existing row unchanged and deletes nothing. See [a body `GC` cannot decode](/antalya/cas/architecture/garbage-collection#undecodable-body). |
| `CASGCUnmatchedRemoveDeltas` | `Number` | Number of CAS GC in-degree removal deltas that matched no existing source edge. The in-degree model is a set, not a counter, so this is a per-key no-op by design and never causes a false deletion — but a persistent nonzero rate means removal deltas are reaching the reducer without their matching activation, which is a correctness signal. |
| `CASMountsFencedByGC` | `Number` | Number of expired CAS mount slots newly fenced by GC on this server, counted once per slot fenced. A non-zero value indicates stale mounts or heartbeat delays. |

#### References {#cas-references}

These counters cover ref-log appends, recovery, snapshots, and reachability edges.

| Event | Type | Description |
| --- | --- | --- |
| `CASRefAppendOccupantUnreadable` | `Number` | Number of CAS ref-log appends that met a DIFFERENT object at the id they derived and could not read it to tell a successor's tombstone from a breach of mount write-exclusivity. The decision is deferred to the next attempt, which re-derives the same id. Sustained growth means a real breach may be going unreported: the loud interference path is only reached once the occupant can be read. |
| `CASRefAppendTombstoneWritten` | `Number` | Number of CAS ref tombstones an append lane wrote before the first record of its epoch. After an unclean predecessor, recovery writes the tombstone instead (`CASRefRecoveryEpochSealed`). |
| `CASRefAppendUnwedged` | `Number` | Number of CAS ref-log append lanes recovered after an uncertain PUT was later observed durable. A non-zero value indicates transient write uncertainty. |
| `CASRefAppendWedged` | `Number` | Number of CAS ref-log append lanes that exhausted retries after an uncertain PUT. A non-zero value indicates ref-log progress may be stalled. |
| `CASRefBatchFlushes` | `Number` | Number of committed CAS ref-log batch flushes. Compare with CASRefBatchedMutations to assess batching efficiency. |
| `CASRefBatchedMutations` | `Number` | Number of CAS ref mutations committed through the per-namespace batching queue. Growth indicates reference-write activity. |
| `CASRefCatalogConflictPause` | `Number` | Number of pauses of positive length the reference catalog update loop took after losing a race to another writer, with no transport fault settled by the loss. The first clean loss of a run incurs no pause if retried and is not counted. |
| `CASRefCheckpointNotAdvanced` | `Number` | Number of CAS ref-table snapshot publications whose `_ckpt` checkpoint could not be advanced (fenced out, refused, contended, or failed). The snapshot body is durable but is not yet cleanup-authoritative; a non-zero value means recovery keeps replaying from an older base. |
| `CASRefCleanupStoppedAuthorityUnverified` | `Number` | Number of ref cleanup passes stopped because the catalog or `gc/state` could not be read, `gc/state` was absent, or the catalog was ambiguous. A non-zero value means cleanup could not verify its authority; the warning log line names the cause. |
| `CASRefNeedsRecovery` | `Number` | Number of CAS ref append lanes moved to `NeedsRecovery` because a known-durable transaction could not be installed. Such a lane refuses writes, snapshots, and confirmation until durable replay completes. |
| `CASRefQueueWaitMicroseconds` | `Microseconds` | Total time CAS ref writers spent from enqueue to the completion of their batch, in microseconds. Compare its rate with `CASRefBatchedMutations` and store latency before blaming contention. |
| `CASRefRecoveryEpochSealed` | `Number` | Number of CAS ref tombstones written by recovery. Recovery writes one only when the epoch its chain ends in may have ended uncleanly, so growth follows unclean restarts; after a clean farewell the append lane writes the tombstone (`CASRefAppendTombstoneWritten`). |
| `CASRefRecoveryRetries` | `Number` | Number of CAS ref-table recovery attempts retried after a transient object-store error before the table's load fails. A non-zero value indicates transient object-store disruption during table startup. |
| `CASRefRecoveryStreamHole` | `Number` | Number of times ref-table recovery found a missing record below a same-epoch seal. Recovery restarts while its budget lasts, because a racing cleanup also looks like this; a fresh increase together with a recovery failure naming the hole means corruption. A historical increment survives a successful recovery. |
| `CASRefRollbackBestEffortDropFailed` | `Number` | Number of rollback cleanup drops that hit a backend failure. A non-zero value means refs may remain live and GC may be delayed. |
| `CASRefSnapshotPublishDispatched` | `Number` | Number of background CAS ref-table snapshot publications started. High values indicate frequent threshold or read-triggered publishing. |
| `CASRefSnapshotPutBytes` | `Bytes` | Total bytes written to CAS ref-table snapshots. A high value indicates frequent or large snapshot publication. |
| `CASRefSnapshotPublishBackoffs` | `Number` | Number of CAS ref-table snapshot publications put into backoff after a non-committed result. A non-zero value indicates write failure or uncertainty. |
| `CASRefTableEvictions` | `Number` | Number of CAS ref-cache table evictions caused by the memory budget. Growing values indicate a small cache and more recovery I/O. |

#### Deletion intents {#cas-deletion-intents}

These counters cover the deletion intents `GC` writes before it deletes a blob body, and the writer
decisions that read them.

| Event | Type | Description |
| --- | --- | --- |
| `CASBlobPublishDigestMismatch` | `Number` | Number of streamed CAS blob publications refused because the payload did not hash to the blob's key. Any non-zero value means a corrupted or changed source. |
| `CASBlobReuseTokenRejected` | `Number` | Number of CAS blob writes that found a body whose token names no incarnation and published the body again instead of adopting it. |
| `CASGCIntentCreatesUnconfirmed` | `Number` | Number of CAS deletion-intent creates the GC could not confirm; the blob stays a candidate and is retried in a later round. Sustained growth indicates object storage errors or foreign bytes at an intent key. |
| `CASGCIntentStandingAnomaly` | `Number` | Number of CAS GC `standing` rows whose decision `HEAD` showed their own token again after their body delete was answered. The row is carried and nothing is deleted. |
| `CASGCIntentTokenRejected` | `Number` | Number of CAS GC blob observations whose token names no incarnation, so no deletion intent can be keyed by it. Such a body is never deleted by the GC. |

#### Mounts {#cas-mounts}

These counters cover mount-lease renewal. They are process-global, so read the change over a
window.

| Event | Type | Description |
| --- | --- | --- |
| `CASMountExclusivityViolation` | `Number` | Counts CAS mount releases where a runtime that still BELIEVED IT OWNED the mount (no deposition ever observed) found a FOREIGN occupant in the slot. This is the single-writer guarantee being broken, not a failover: the release refuses, the slot is left untouched, and the write fence is latched so the runtime stops trusting itself. This must always be zero. |
| `CASMountLeasesLost` | `Number` | Counts exactly once per operational CAS mount-lease Live-to-TransientNotLive loss/recovery generation. The initiating external loss or the first ordinary terminal renewal consumer owns the increment; parked/classification/shutdown paths do not duplicate it. |
| `CASMountWritePauses` | `Number` | Number of pauses of CAS writes on this server because the mount lease had too little time left for a write, counted once per lease deadline under which writes were seen paused. A pause is seen at a renewal attempt, at an asynchronous metrics update or at a read of `system.cas_disks`, so one that ends before any of them is not counted. A renewal that commits a deadline still inside the closing window continues the pause under a new deadline and counts again. A pause after the lease was lost is counted in `CASMountLeasesLost` instead. The asynchronous metric `CASDiskIsLive` is the alert signal; this counter shows how often it happened. |
| `CASMountRenewalRetries` | `Number` | Number of physical conditional renewal PUTs sent after the first attempt of one logical CAS mount-lease renewal. |
| `CASAdmissionRefusedReads` | `Number` | Number of reads of CAS table refs (listing parts, opening the files of a part, checking that a table exists) refused at the admission check of the read because the mount lease had too little time left or was lost, or the table's runtime was detached. The query fails with code 210 and, for a short lease, a retry after the next confirmed renewal helps. One query can count several times if it retries or reads several tables. A rate that stays above zero means the lease is not renewed in time: see `CASMountWritePauses` and the state of the disk in `system.cas_disks`. A read of a table that is not loaded yet, which the request engine refuses on its own request, fails with that refusal's message and is not counted. |
| `CASAdmissionRefusedWrites` | `Number` | Number of write-path admissions of CAS table refs (publishing, committing or removing parts and tables, and the recovery of a table's refs) refused because the mount lease had too little time left or was lost, or the table's runtime was detached. The query fails with code 210. One insert can count more than once if it passes several admission points before it fails. A rate that stays above zero means writes are paused or the disk lost its lease: check `CASDiskIsLive` and `system.cas_disks`. A refusal met inside a read that recovers a table is counted here, not in `CASAdmissionRefusedReads`. An `INSERT` refused earlier, at the upload of the part manifest (`was not sent: the mount lease has too little time left`), is not counted here: see `CASRequestGaveUp` and `CASRetryLater`. |
| `CASMountRenewalDeadlineExceeded` | `Number` | Number of bounded CAS mount-lease renewals (the startup and remount re-anchors, and the background renewal of a pool opened for decommission) stopped by the external lease-safety deadline. Growth means the last confirmed lease no longer had enough safe time for another physical attempt. |

#### Remount {#cas-remount}

These counters cover whole-chain remount attempts after a mount leaves `Live`.

| Event | Type | Description |
| --- | --- | --- |
| `CASMountRemountsFailed` | `Number` | Number of CAS whole-chain remount attempts that returned without restoring Live, including caught step exceptions. |
| `CASRemountHeldTransient` | `Number` | Counts CAS remount attempts that could not decide the pool's identity and were held transient: the `_pool_meta` probe was inconclusive or its body could not be decoded (a partially written object, an unreadable store, or a pool whose format this build no longer reads). The mount stays fenced closed and the remount loop retries; a value that keeps growing means the pool will never remount without operator action -- read the accompanying warning for the probe's own reason. |

#### Request contract {#cas-request-contract}

These counters cover the shared CAS request engine: attempts, reissues, refusals, and unresolved writes.

| Event | Type | Description |
| --- | --- | --- |
| `CASRequestConnectFailureHint` | `Number` | Number of CAS write attempts whose transport error named a failed connection (no free local port, refused or unreachable peer, connect timeout). Under a reissuing policy the engine reissues them after a flat pause without a settle read, when the deadline and the fence admit it. Growth means the server cannot open connections to the object store. |
| `CASRequestGaveUp` | `Number` | Number of CAS writes that ended without a proven outcome, at a deadline, on a lost mount fence, at the attempt cap, or unresolved. A non-zero value means callers are being asked to retry later. |
| `CASRequestRefused` | `Number` | Number of CAS writes the store itself refused, proving they never applied: a malformed request, an entity too large, or an access or credential denial that no credential refresh was performed for, either because the disk has no refresh mechanism or because this write had already spent its one refresh. |
| `CASRequestReissue` | `Number` | Counts CAS retries when the request engine admits them. This includes immediate reissues and retries that begin with a pause. A counted retry can end before another request is sent. |
| `CASRetryLater` | `Number` | Number of invocations of the retry-later helper of the CAS layer, which creates the error: calls that ended with `NETWORK_ERROR` and a message ending in `retrying later`, for writes, reads and other requests. One error shared by several waiting callers counts once. The count is taken on entry to the helper, where the error is created, not where a caller sees it. A failure that the engine counted in `CASRequestGaveUp` is counted here again when it becomes this error. |

#### Hot-key lane {#cas-hot-key}

These counters cover serialization of writers that share one key and the cache that seeds it.

| Event | Type | Description |
| --- | --- | --- |
| `CASHotKeyQueueWaitMicroseconds` | `Microseconds` | Total time CAS writers of a shared key waited for the hot-key lane until they held it or left, in microseconds. The holder may be waiting on the store. |
| `CASHotKeyCacheStarts` | `Number` | Number of hot-key lane holds that started from the pool's last known object instead of a read. |
| `CASHotKeyReadStarts` | `Number` | Number of hot-key lane holds that started from a read of the key. |
| `CASHotKeyCacheVerdictsReread` | `Number` | Number of verdicts (a refusal or a decline) a hot-key lane decide rendered on a cached object and that were re-rendered on a fresh read instead of delivered. |

#### Part-folder views {#cas-part-folder}

These counters cover the caches on the read path: the part-folder view cache and the manifest decode cache.

| Event | Type | Description |
| --- | --- | --- |
| `CASPartFolderManifestGets` | `Number` | Number of part-manifest bodies read from the store to build or validate folder views, counted when the body was found. Equals `CASManifestDecodeCacheMisses` while the decode cache is enabled and no read fails. |
| `CASManifestDecodeCacheHits` | `Number` | Number of manifest reads served from the manifest decode cache without a request. |
| `CASManifestDecodeCacheMisses` | `Number` | Number of manifest reads that found no cached decode while the cache was enabled, counted before any request. Readers that miss at the same time each count one. Counted before the request, so a read that then fails still counts; `CASPartFolderManifestGets` counts the reads that found the body. |
| `CASManifestDecodeCacheEvictions` | `Number` | Number of decoded manifests the cache dropped to stay within its byte or entry limit. |
| `CASPartFolderCacheHits` | `Number` | Number of validated hits in the CAS part-folder view cache. Compare with `CASPartFolderCacheMisses` over the same period. |
| `CASPartFolderCacheMisses` | `Number` | Number of CAS part-folder view builds with no retained entry. Growing values indicate low cache reuse or folder churn. |
| `CASPartFolderCacheOversizedBypasses` | `Number` | Number of CAS part-folder views not retained because they exceeded the entry size limit. A non-zero value indicates large folders reduce cache effectiveness. |
| `CASPartFolderCacheInvalidations` | `Number` | Number of CAS part-folder view cache erases after writes, ref drops, or namespace drops. Growth indicates metadata changes. |
| `CASPartFolderCacheValidationMismatches` | `Number` | Number of CAS part-folder view lookups that found a retained view of another manifest and rebuilt it. Counted in addition to `CASPartFolderCacheMisses`. A non-zero value indicates concurrent manifest changes or stale views. |

#### Missing blob bodies {#cas-blob-read}

These counters cover reads of a part file whose blob body the store answered as absent. See [`system.cas_log`](/operations/system-tables/cas_log#missing-blob-bodies).

| Event | Type | Description |
| --- | --- | --- |
| `CASBlobReadAbsent` | `Number` | Number of reads of a CAS blob body, named by a part manifest, that the object store answered as absent. Counted for every failed read, with or without a `system.cas_log` row. |
| `CASBlobReadAbsentRowsSuppressed` | `Number` | Number of `BlobRead` rows not written because the mounted pool had already written 16 such rows in the current fixed 60-second window. |

#### Relink confirmation {#cas-relink}

These counters cover fetch-by-relink confirms that this server answered `Unknown`.

| Event | Type | Description |
| --- | --- | --- |
| `CASRelinkConfirmRefusedLaneBroken` | `Number` | Number of CAS fetch-by-relink confirms answered Unknown because the namespace's ref lane is in NeedsRecovery, Closed or Faulted state, or is Writing with nothing carved. A growing value outside induced faults is a lane defect, not load. |
| `CASRelinkConfirmRefusedLaneWedged` | `Number` | Number of CAS fetch-by-relink confirms answered Unknown because the namespace's ref lane holds an unresolved append (a wedge). Lasts until the next flush or a remount resolves it. |
| `CASRelinkConfirmRefusedMountCannotSpeak` | `Number` | Number of CAS fetch-by-relink confirms answered Unknown because this mount cannot speak for the namespace: its ref table is unrecovered or mid-recovery, its catalog life was invalidated, its runtime was superseded by a remount, or its mount fence is no longer held. Neither a lane defect nor write load. A growing value means this writer is losing, or has already lost, its claim to the namespace. |
| `CASRelinkConfirmRefusedRefMutationInFlight` | `Number` | Number of CAS fetch-by-relink confirms this server answered Unknown because a queued or in-flight ref-lane mutation names the asked-about ref or the whole namespace. Expected under write load; the receiver retries the fetch. |
| `CASRelinkConfirmRefusedSlotMoved` | `Number` | Number of CAS fetch-by-relink confirms that the ref ledger answered Yes but that answered Unknown because this mount could not show that it still owns its lease slot: the slot was absent, held by another writer, fenced by GC or released, a renewal committed between the read and the check, a remount replaced the renewer during the confirm, or no renewer exists (a read-only mount). A takeover, a remount or a read-only mount explains a sustained rise; an isolated increment on a healthy mount is a renewal that committed during the confirm. |
| `CASRelinkConfirmRefusedSlotUnreadable` | `Number` | Number of CAS fetch-by-relink confirms that the ref ledger answered Yes but that answered Unknown because the read of this mount's lease slot failed: a request error, an admission refused because the mount fence was lost or the lease budget ran out, or an undecodable slot body. Expected during an object-store outage; otherwise check the mount slot. |
| `CASRelinkConfirmRefusedStateLockBusy` | `Number` | Number of CAS fetch-by-relink confirms answered Unknown because the ref table's state lock was held. Under write load the usual holder is the table's own append leader, arming or installing a chunk; otherwise a recovery, a listing or a snapshot publish. The confirm never waits for it. |

### Data lakes {#data-lakes}

These counters cover catalog calls and Iceberg metadata parsing.

#### Glue catalog {#glue-catalog}

These counters cover requests to an Iceberg Glue catalog.

| Event | Type | Description |
| --- | --- | --- |
| `DataLakeGlueCatalogCreateDatabase` | `Number` | Number of 'create database' requests to Iceberg Glue catalog. |
| `DataLakeGlueCatalogCreateDatabaseMicroseconds` | `Microseconds` | Total time of 'create database' requests to Iceberg Glue catalog. |
| `DataLakeGlueCatalogCreateTable` | `Number` | Number of 'create table' requests to Iceberg Glue catalog. |
| `DataLakeGlueCatalogCreateTableMicroseconds` | `Microseconds` | Total time of 'create table' requests to Iceberg Glue catalog. |
| `DataLakeGlueCatalogDropTable` | `Number` | Number of 'drop table' requests to Iceberg Glue catalog. |
| `DataLakeGlueCatalogDropTableMicroseconds` | `Microseconds` | Total time of 'drop table' requests to Iceberg Glue catalog. |
| `DataLakeGlueCatalogGetDatabases` | `Number` | Number of 'get databases' requests to Iceberg Glue catalog. |
| `DataLakeGlueCatalogGetDatabasesMicroseconds` | `Microseconds` | Total time of 'get databases' requests to Iceberg Glue catalog. |
| `DataLakeGlueCatalogGetTable` | `Number` | Number of 'get table' requests to Iceberg Glue catalog. |
| `DataLakeGlueCatalogGetTableMicroseconds` | `Microseconds` | Total time of 'get table' requests to Iceberg Glue catalog. |
| `DataLakeGlueCatalogGetTables` | `Number` | Number of 'get tables' requests to Iceberg Glue catalog. |
| `DataLakeGlueCatalogGetTablesMicroseconds` | `Microseconds` | Total time of 'get tables' requests to Iceberg Glue catalog. |
| `DataLakeGlueCatalogUpdateTable` | `Number` | Number of 'update table' requests to Iceberg Glue catalog. |
| `DataLakeGlueCatalogUpdateTableMicroseconds` | `Microseconds` | Total time of 'update table' requests to Iceberg Glue catalog. |

#### REST catalog {#rest-catalog}

These counters cover requests to an Iceberg REST catalog, including access-token handling.

| Event | Type | Description |
| --- | --- | --- |
| `DataLakeRestCatalogAuthTokenCachedValid` | `Number` | Number of requests to Iceberg REST catalog that reused a cached access token and did not fetch a new one. |
| `DataLakeRestCatalogAuthTokenRefreshedMicroseconds` | `Microseconds` | Total time spent fetching access tokens for Iceberg REST catalog. |
| `DataLakeRestCatalogAuthTokenRetrieve` | `Number` | Number of new access tokens fetched for Iceberg REST catalog (OAuth client-credentials or GCP metadata/ADC). |
| `DataLakeRestCatalogCreateNamespace` | `Number` | Number of 'create namespace' requests to Iceberg REST catalog. |
| `DataLakeRestCatalogCreateNamespaceMicroseconds` | `Microseconds` | Total time of 'create namespace' requests to Iceberg REST catalog. |
| `DataLakeRestCatalogCreateTable` | `Number` | Number of 'create table' requests to Iceberg REST catalog. |
| `DataLakeRestCatalogCreateTableMicroseconds` | `Microseconds` | Total time of 'create table' requests to Iceberg REST catalog. |
| `DataLakeRestCatalogCredentialsCacheHits` | `Number` | Number of table metadata requests to REST catalog reusing cached storage credentials. |
| `DataLakeRestCatalogCredentialsVended` | `Number` | Number of table metadata requests to REST catalog asking to vend storage credentials. |
| `DataLakeRestCatalogDropTable` | `Number` | Number of 'drop table' requests to Iceberg REST catalog. |
| `DataLakeRestCatalogDropTableMicroseconds` | `Microseconds` | Total time of 'drop table' requests to Iceberg REST catalog. |
| `DataLakeRestCatalogGetCredentials` | `Number` | Number of 'get credentials' requests to Iceberg REST catalog. |
| `DataLakeRestCatalogGetCredentialsMicroseconds` | `Microseconds` | Total time of 'get credentials' requests to Iceberg REST catalog. |
| `DataLakeRestCatalogGetNamespaces` | `Number` | Number of 'get namespaces' requests to Iceberg REST catalog. |
| `DataLakeRestCatalogGetNamespacesMicroseconds` | `Microseconds` | Total time of 'get namespaces' requests to Iceberg REST catalog. |
| `DataLakeRestCatalogGetTableMetadata` | `Number` | Number of 'get table metadata' requests to Iceberg REST catalog. |
| `DataLakeRestCatalogGetTableMetadataMicroseconds` | `Microseconds` | Total time of 'get table metadata' requests to Iceberg REST catalog. |
| `DataLakeRestCatalogGetTables` | `Number` | Number of 'get tables' requests to Iceberg REST catalog. |
| `DataLakeRestCatalogGetTablesMicroseconds` | `Microseconds` | Total time of 'get tables' requests to Iceberg REST catalog. |
| `DataLakeRestCatalogLoadConfig` | `Number` | Number of 'load config' requests to Iceberg REST catalog. |
| `DataLakeRestCatalogLoadConfigMicroseconds` | `Microseconds` | Total time of 'load config' requests to Iceberg REST catalog. |
| `DataLakeRestCatalogUnauthorized` | `Number` | Number of Iceberg REST catalog HTTP requests retried with a new access token after HTTP 401 or 403. |
| `DataLakeRestCatalogUpdateTable` | `Number` | Number of 'update table' requests to Iceberg REST catalog. |
| `DataLakeRestCatalogUpdateTableMicroseconds` | `Microseconds` | Total time of 'update table' requests to Iceberg REST catalog. |

#### Unity catalog {#unity-catalog}

These counters cover requests to an Iceberg Unity catalog.

| Event | Type | Description |
| --- | --- | --- |
| `DataLakeUnityCatalogGetCredentials` | `Number` | Number of 'get credentials' requests to Iceberg Unity catalog. |
| `DataLakeUnityCatalogGetCredentialsMicroseconds` | `Microseconds` | Total time of 'get credentials' requests to Iceberg Unity catalog. |
| `DataLakeUnityCatalogGetSchemas` | `Number` | Number of 'get schemas' requests to Iceberg Unity catalog. |
| `DataLakeUnityCatalogGetSchemasMicroseconds` | `Microseconds` | Total time of 'get schemas' requests to Iceberg Unity catalog. |
| `DataLakeUnityCatalogGetTable` | `Number` | Number of 'get table' requests to Iceberg Unity catalog. |
| `DataLakeUnityCatalogGetTableMetadata` | `Number` | Number of 'get table metadata' requests to Iceberg Unity catalog. |
| `DataLakeUnityCatalogGetTableMetadataMicroseconds` | `Microseconds` | Total time of 'get table metadata' requests to Iceberg Unity catalog. |
| `DataLakeUnityCatalogGetTableMicroseconds` | `Microseconds` | Total time of 'get table' requests to Iceberg Unity catalog. |
| `DataLakeUnityCatalogGetTables` | `Number` | Number of 'get tables' requests to Iceberg Unity catalog. |
| `DataLakeUnityCatalogGetTablesMicroseconds` | `Microseconds` | Total time of 'get tables' requests to Iceberg Unity catalog. |

#### Metadata file parsing {#iceberg-parsing}

These counters record how many Iceberg metadata files were parsed and how long parsing took.

| Event | Type | Description |
| --- | --- | --- |
| `IcebergAvroFileParsing` | `Number` | Number of times avro metadata files have been parsed. |
| `IcebergAvroFileParsingMicroseconds` | `Microseconds` | Time spent for parsing avro metadata files for Iceberg tables. |
| `IcebergJsonFileParsing` | `Number` | Number of times json metadata files have been parsed. |
| `IcebergJsonFileParsingMicroseconds` | `Microseconds` | Time spent for parsing json metadata files for Iceberg tables. |

### Export {#export}

These counters cover part and partition export.

#### Part export {#part-export}

These counters cover background [`EXPORT PART`](/antalya/part_export) tasks. The number of exports
running right now is the [`Export`](#export-metrics) metric.

| Event | Type | Description |
| --- | --- | --- |
| `ExportPartsRejectedByMemoryLimit` | `Number` | Number of background export part tasks rejected due to background memory limit. |
| `ExportsThrottlerBytes` | `Bytes` | Bytes passed through 'max_exports_bandwidth_for_server' throttler. |
| `ExportsThrottlerSleepMicroseconds` | `Microseconds` | Total time a query was sleeping to conform 'max_exports_bandwidth_for_server' throttling. |
| `PartsExportDuplicated` | `Number` | Number of part exports that failed because target already exists. |
| `PartsExportFailures` | `Number` | Number of failed part exports. |
| `PartsExportTotalMilliseconds` | `Milliseconds` | Total time spent on part export operations. |
| `PartsExports` | `Number` | Number of successful part exports. |

#### Partition export {#partition-export}

These counters cover ZooKeeper requests made by [`EXPORT PARTITION`](/antalya/partition_export).

| Event | Type | Description |
| --- | --- | --- |
| `ExportPartitionZooKeeperCreate` | `Number` | Number of 'create' requests to ZooKeeper made by the export partition feature. |
| `ExportPartitionZooKeeperExists` | `Number` | Number of 'exists' requests to ZooKeeper made by the export partition feature. |
| `ExportPartitionZooKeeperGet` | `Number` | Number of 'get' requests to ZooKeeper made by the export partition feature. |
| `ExportPartitionZooKeeperGetChildren` | `Number` | Number of 'getChildren' requests to ZooKeeper made by the export partition feature. |
| `ExportPartitionZooKeeperGetChildrenWatch` | `Number` | Number of 'getChildrenWatch' requests to ZooKeeper made by the export partition feature. |
| `ExportPartitionZooKeeperGetWatch` | `Number` | Number of 'getWatch' requests to ZooKeeper made by the export partition feature. |
| `ExportPartitionZooKeeperMulti` | `Number` | Number of 'multi' requests to ZooKeeper made by the export partition feature. |
| `ExportPartitionZooKeeperRemove` | `Number` | Number of 'remove' requests to ZooKeeper made by the export partition feature. |
| `ExportPartitionZooKeeperRemoveRecursive` | `Number` | Number of 'removeRecursive' requests to ZooKeeper made by the export partition feature. |
| `ExportPartitionZooKeeperRequests` | `Number` | Total number of ZooKeeper requests made by the export partition feature. |
| `ExportPartitionZooKeeperSet` | `Number` | Number of 'set' requests to ZooKeeper made by the export partition feature. |

### Object storage {#object-storage}

These counters cover cluster dispatch, the list cache, and per-call object-store timings.

#### Object storage cluster {#object-storage-cluster}

These counters cover task dispatch for `object_storage_cluster` and the cluster table functions.
See [Swarm](/antalya/swarm).

| Event | Type | Description |
| --- | --- | --- |
| `ObjectStorageClusterProcessedTasks` | `Number` | Number of processed tasks in ObjectStorageCluster request. |
| `ObjectStorageClusterSentToMatchedReplica` | `Number` | Number of tasks in ObjectStorageCluster request sent to matched replica. |
| `ObjectStorageClusterSentToNonMatchedReplica` | `Number` | Number of tasks in ObjectStorageCluster request sent to non-matched replica. |
| `ObjectStorageClusterWaitingMicroseconds` | `Microseconds` | Time of waiting for tasks in ObjectStorageCluster request. |

#### List-objects cache {#list-objects-cache}

These counters cover hits and misses of the object-storage list cache.

| Event | Type | Description |
| --- | --- | --- |
| `ObjectStorageListObjectsCacheExactMatchHits` | `Number` | Number of times object storage list objects operation hit the cache with an exact match. |
| `ObjectStorageListObjectsCacheHits` | `Number` | Number of times object storage list objects operation hit the cache. |
| `ObjectStorageListObjectsCacheMisses` | `Number` | Number of times object storage list objects operation miss the cache. |
| `ObjectStorageListObjectsCachePrefixMatchHits` | `Number` | Number of times object storage list objects operation hit the cache using prefix matching. |

#### S3 and Azure request timing {#s3-azure-timing}

These counters cover client-side time of individual S3 and Azure list and head calls, plus refused transparent retries.

| Event | Type | Description |
| --- | --- | --- |
| `AzureListObjectsMicroseconds` | `Microseconds` | Time of Azure blob storage API ListObjects execution. |
| `S3HeadObjectMicroseconds` | `Microseconds` | Time of S3 API HeadObject execution. |
| `S3ListObjectsMicroseconds` | `Microseconds` | Time of S3 API ListObjects execution. |
| `S3SingleAttemptRetryConsultations` | `Number` | Number of times the AWS SDK asked a single-attempt S3 client whether to retry a failed request and was told no. The clients are the single-attempt retry profile and the clone that sends object-creating requests of a write that forbids a resend. The SDK asks after every failed answer, expected ones such as a 404 to a probe or a 412 to a conditional write included, so a non-zero value is normal on a CAS disk; for real failures read `S3ReadRequestsErrors` and `S3WriteRequestsErrors`. |

### Other profile events {#other-profile-events}

The remaining counters cover Puffin files, the Keeper changelog, the Naive Bayes classifier, the
polygon pool, and the reader executor.

#### Puffin files {#puffin-events}

These counters cover reads and cache traffic for Puffin files (deletion vectors and memoized
footers). Cache size is under [Puffin files cache](#puffin-metrics).

| Event | Type | Description |
| --- | --- | --- |
| `PuffinFileReadMicroseconds` | `Microseconds` | Total time spent reading Puffin files. |
| `PuffinFilesCacheHits` | `Number` | Number of times parsed Puffin file content has been found in the cache. |
| `PuffinFilesCacheMisses` | `Number` | Number of times parsed Puffin file content has not been found in the cache and had to be read from disk. |
| `PuffinFilesCacheWeightLost` | `Number` | Approximate number of bytes evicted from the Puffin files cache. |
| `PuffinFilesRead` | `Number` | Number of Puffin files read (footer or deletion vector blob). |

#### Keeper changelog {#keeper-changelog}

These counters cover Keeper log entries served from the commit cache or prefetched from the changelog.

| Event | Type | Description |
| --- | --- | --- |
| `KeeperLogsEntryReadFromCommitReadAhead` | `Number` | Number of log entries served to the commit thread from the commit read-ahead reader's decoded window (fast-path pop or first-of-window drain pop) |
| `KeeperLogsReadAheadFillDecodedEntries` | `Number` | Number of log entries decoded by the Keeper read-ahead fill task |

#### Naive Bayes classifier {#naive-bayes}

These counters cover models loaded for the Naive Bayes classifier.

| Event | Type | Description |
| --- | --- | --- |

#### Polygon pool {#polygon-pool}

These counters cover polygons cached for `pointInPolygon`.

| Event | Type | Description |
| --- | --- | --- |

#### Reader executor {#reader-executor}

This counter is the number of bytes the reader executor delivered to read requests.

| Event | Type | Description |
| --- | --- | --- |
| `ReaderExecutorDeliveredBytes` | `Bytes` | Useful bytes ReaderExecutor delivered to read requests (the requested window payload, excluding over-read and cache write-back). Denominator for the modeled cost-per-byte KPI (ReaderExecutorModeledCostMicroseconds / ReaderExecutorDeliveredBytes). |

## Metrics {#metrics}

### Content-addressed storage {#cas-metrics}

These gauges are the thread-pool occupancy and cache sizes for
[content-addressed storage](/antalya/cas).

| Metric | Description |
| --- | --- |
| `CASBlobUploadPoolThreads` | Number of threads in the CAS blob upload thread pool. |
| `CASBlobUploadPoolThreadsActive` | Number of threads in the CAS blob upload thread pool running a task. |
| `CASBlobUploadPoolThreadsScheduled` | Number of queued or active jobs in the CAS blob upload thread pool. |
| `CASHotKeyCacheBytes` | Bytes retained by the CAS hot-key lane's cache of last known objects |
| `CASHotKeyCacheEntries` | Entries retained by the CAS hot-key lane's cache of last known objects |
| `CASManifestDecodeCacheBytes` | Bytes retained by the CAS manifest decode cache |
| `CASManifestDecodeCacheEntries` | Entries retained by the CAS manifest decode cache |
| `CASPartFolderCacheBytes` | Estimated bytes retained by the CAS part-folder view cache |
| `CASPartFolderCacheEntries` | Entries retained by the CAS part-folder view cache |

#### Requests by object, request and outcome {#cas-requests-total}

`cas_requests_total` is a counter in `system.dimensional_metrics`, and
`ClickHouseDimensionalMetrics_cas_requests_total` on the Prometheus endpoint. It counts the calls CAS
makes to its object store, per server process, from start.

```sql
SELECT labels['object'] AS object, labels['request'] AS request, labels['outcome'] AS outcome, value
FROM system.dimensional_metrics
WHERE metric = 'cas_requests_total' AND value > 0
ORDER BY object, request, outcome
```

- One call is one storage operation, not one HTTP request. Retries inside the storage client are not seen.
- Not counted: reads of part data, staging uploads, reads and cleanup, capability checks and sentinel reads. The requests of a mount's capability probe are counted, under objects `other` and `intent`.
- Throttling is counted in `S3ReadRequestsThrottling` and `S3WriteRequestsThrottling`.
- A row appears at its first count. Combinations a call cannot end in never appear, for example `head` with `exists`.
- The family appears when the first CAS disk is opened.

| Label | Values |
| --- | --- |
| `object` | `blob`, `manifest`, `ref`, `intent`, `server_root`, `gc_state`, `other` |
| `request` | `put` (create, and blob body upload), `compare_and_swap` (replace one version), `head`, `get` (read and stream), `delete` (one key, conditional), `delete_batch` (one request with many keys), `list` (one page) |
| `outcome` | `ok`, `exists`, `conflict`, `miss`, `error` |

| The call ended with | `outcome` | Requests |
| --- | --- | --- |
| a value: the object, its metadata, a stream, a page, the new version, a delete answered as done | `ok` | all |
| the key already present on a create | `exists` | `put` |
| another version on a replace or a conditional delete | `conflict` | `compare_and_swap`, `delete` |
| no object | `miss` | `head`, `get`, `delete` |
| an exception | `error` | all |

A batch delete counts once. Its `object` is the object of its keys when they are all of one kind, else
`other`. A conditional batch delete of blobs (the `DeleteObjects` call with per-key `ETag`s) counts as one `delete_batch` request. `DiskS3ConditionalDeleteObjects` counts signed multi-key S3 disk `DeleteObjects` attempts with per-key `ETag`s, including retries and capability probes.

The object of a key is decided by the path after the pool prefix:

| `object` | Keys |
| --- | --- |
| `blob` | `blobs/`, including legacy `.meta` siblings |
| `manifest` | `cas/manifests/` |
| `ref` | `cas/ns/`: `stream/` (logs and snapshots), `state/` (checkpoints and files), and a listing of `cas/ns/` itself; `roots/` |
| `intent` | `blob-intents/` |
| `server_root` | `gc/server-roots/` (owner, epoch, mount) |
| `gc_state` | the rest of `gc/`: state, heartbeat, maintenance cursor, generation seals, runs and outcomes |
| `other` | `cas/ref_catalog`, `_pool_meta`, `_probe/`, `staging/`, any other key |

#### Requests of one query {#cas-requests-of-one-query}

`cas_requests_total` is server-wide and has no per-query split. For one `INSERT`, the object events in
`system.query_log` say what happened to each blob, and so what it cost without failed attempts:

- A new blob, in `CASBlobsWritten`: a `HEAD` and a `PUT`.
- A blob in `CASBlobsReused`: found by `HEAD` (then a `GET` of its deletion intent), or trusted through a published manifest (no request). Counts are logical work; use `S3HeadObject` and `S3GetObject` for traffic.
- A blob written over a body that has a deletion intent, in `CASBlobsWritten`: a `HEAD`, the `GET` of
  the intent and a `PUT`.

On an S3 disk, `S3HeadObject`, `S3PutObject` and `S3GetObject` count the requests of the query,
including its requests for other objects, such as the manifest and ref-log writes.

```sql
SELECT
    query_id,
    ProfileEvents['CASBlobsWritten'] AS blobs_written,
    ProfileEvents['CASBlobsReused'] AS blobs_reused,
    ProfileEvents['S3HeadObject'] AS s3_head,
    ProfileEvents['S3PutObject'] AS s3_put,
    ProfileEvents['S3GetObject'] AS s3_get
FROM system.query_log
WHERE type = 'QueryFinish' AND query_kind = 'Insert'
ORDER BY event_time_microseconds DESC
LIMIT 10
```

### Export {#export-metrics}

This gauge is the number of exports currently running. Completed, failed, and duplicated exports
are [profile events](#part-export).

| Metric | Description |
| --- | --- |
| `Export` | Number of currently executing exports |

### Swarm {#swarm-metrics}

This gauge reports whether [swarm mode](/antalya/swarm) is enabled on this server. `0` means
disabled and `1` means enabled.

| Metric | Description |
| --- | --- |
| `IsSwarmModeEnabled` | Indicates if the swarm mode enabled or not: 0 = disabled, 1 = enabled |

### Puffin files cache {#puffin-metrics}

Size of the Puffin files cache. Read and hit counters are [profile events](#puffin-events).

| Metric | Description |
| --- | --- |
| `PuffinFilesCacheBytes` | Size of the Puffin files cache in bytes (deletion vectors plus memoized footers) |
| `PuffinFilesCacheFiles` | Number of cached entries in the Puffin files cache (deletion vectors plus memoized footers) |
