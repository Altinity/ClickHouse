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
`src/Common/ProfileEvents.cpp` or `src/Common/CurrentMetrics.cpp`. The content-addressed storage
rows are the exception: their descriptions are shortened, and the server returns the full text.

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
[CAS monitoring](/antalya/cas/operations/monitoring#key-metrics). The descriptions below are
shortened. `system.events` returns the full text of each.

#### Lifecycle {#cas-lifecycle}

Pool lifecycle and teardown. A non-zero value here is an incident signal.

| Event | Type | Description |
| --- | --- | --- |
| `CASDetachedWorkDrainTimeouts` | `Number` | Teardowns of a CAS disk whose wait for detached background work ran out with work still in flight. The teardown goes on. Expected to stay at zero. |
| `CASDisksIdentityLost` | `Number` | Pools that entered the terminal `IdentityLost` state: the pool identity objects were absent, or the owner is another server's. Access fails and the background threads of the pool exit. Recover with `SYSTEM CAS FORGET` or a restart. See [`state`](/operations/system-tables/cas_disks#states). |
| `CASDisksVanished` | `Number` | Pools that entered a terminal `PoolReplaced` or `PoolForgotten` state: the pool prefix holds another pool, or `SYSTEM CAS FORGET` removed the disk. Access fails. A restart registers the name again. |

#### Objects written, reused and deleted {#cas-objects}

What part writes and GC did to blobs and manifests, in objects and payload bytes.

| Event | Type | Description |
| --- | --- | --- |
| `CASBlobsDeleted` | `Number` | Blob body deletes that GC sent and the store answered as removed or already absent. |
| `CASBlobsDeletedBytes` | `Bytes` | Payload bytes (header excluded) of the bodies counted by `CASBlobsDeleted`, from the size GC recorded when it condemned them. |
| `CASBlobsReused` | `Number` | Times a part write needed a blob and used a body already in the pool instead of uploading it. Counted per use, not per distinct blob. |
| `CASBlobsReusedBytes` | `Bytes` | Payload bytes of the blobs counted by `CASBlobsReused`. |
| `CASBlobsWritten` | `Number` | Blob bodies a part write published and got a success answer for, including uploads over a body with a deletion intent and server-side copies. |
| `CASBlobsWrittenBytes` | `Bytes` | Payload bytes (header excluded) of the bodies counted by `CASBlobsWritten`. |
| `CASBlobsWrittenOverIntent` | `Number` | Blob writes that found the body under a deletion intent and published it again instead of adopting it. Also counted in `CASBlobsWritten`. |
| `CASInlineFilesWrittenBytes` | `Bytes` | Payload bytes of the small files stored inside the manifests counted by `CASManifestsWritten`. |
| `CASManifestsDeleted` | `Number` | Manifest keys in successful GC delete calls, including keys the call reports as already absent. |
| `CASManifestsWritten` | `Number` | Part manifests a part write wrote, counted when the store confirms the write. A manifest of a write that fails later still counts. |

#### Blob requests {#cas-blob-requests}

These counters cover blob publication attempts of every caller. The requests of every key family by
outcome are in [`cas_requests_total`](#cas-requests-total); the requests of one query are described
under [requests of one query](#cas-requests-of-one-query).

| Event | Type | Description |
| --- | --- | --- |
| `CASBlobPublishAttemptFailed` | `Number` | Blob publication attempts that failed with an ambiguous or retryable error. The writer observes the blob again and publishes anew, up to the attempt limit. |
| `CASBlobPublishGaveUp` | `Number` | Blob publications that ended with an exception after at least one failed attempt (attempt limit or deadline). `CASRequestGaveUp` does not count it, and it does not say how the parent `INSERT`, merge or mutation ended: first check the exception in `system.query_log`. A query stopped after a failed attempt also counts. |

#### Conditional batch delete {#cas-bulk-delete}

CAS uses conditional batch deletion for blobs on S3 disks.

| Event | Type | Description |
| --- | --- | --- |
| `DiskS3ConditionalDeleteObjects` | `Number` | Number of signed multi-key S3 disk DeleteObjects attempts with per-key ETags, including retries and capability probes. |

#### Inline write memory budget {#cas-manifest-inline-budget}

`CASInlineWriteMemoryBudgetSpills` counts files that spill because of the disk transaction's memory
budget. Crossing the 1 MiB per-file limit alone does not increment it. A spilled file can still
be stored inline at commit.

| Event | Type | Description |
| --- | --- | --- |
| `CASInlineWriteMemoryBudgetSpills` | `Number` | Files that could be stored inline but went to local staging because their transaction could not reserve more payload memory. |

#### Garbage collection {#cas-gc}

These counters cover GC rounds and retirement.
Day-to-day interpretation is on the [monitoring](/antalya/cas/operations/monitoring) page.

| Event | Type | Description |
| --- | --- | --- |
| `CASGCFoldsSuppressed` | `Number` | GC folds that ran with blob and deletion-intent deletion switched off: an anomaly, an incomplete reference frontier, a held table, an unconfirmed parent, or a stop request during the intake. See `is_deletion_suppressed` in [`system.cas_gc_log`](/operations/system-tables/cas_gc_log#columns). |
| `CASGCNamespaceCleanupLeaks` | `Number` | Dropped tables whose objects the GC janitor could not confirm as reclaimed, because `HEAD` or a delete failed. Each is logged. It only leaves objects behind: it does not stop GC. |
| `CASGCRetiredBodyDeleteFailed` | `Number` | `pending` rows with a failed `HEAD` or body-delete job, plus one per refused job enqueue. A failure leaves the round uncommitted. |
| `CASGCStuckRemovals` | `Number` | Times GC planning saw a `Removing` table that had been removing for at least 10 rounds (built in, not a setting) without cleanup evidence. Diagnostic only. |
| `CASGCReadAheadHits` | `Number` | GC reads started ahead of the fold. Counted once per read family per round. Compare with `CASGCReadAheadMisses` and `CASGCReadAheadWasted`. |
| `CASGCReadAheadMisses` | `Number` | GC reads the fold made inline because nothing had started them ahead. All reads at `cas_gc_io_concurrency` 1. |
| `CASGCReadAheadWasted` | `Number` | GC reads started ahead and never taken by the fold, for example reads past a hold or past the end of the time slice. |
| `CASGCRoundsFailed` | `Number` | GC round attempts on this server that ended `Failed`: an exception that no stop caused, or a queued rebuild that refused. A refusal because another leader holds the lease, or because `gc/state` is readable and the request has no `FORCE`, is not counted. A failed scheduled round is retried at a later tick. Healthy value: zero or rare. A steady rate means GC makes no progress: see `last_error` in `system.cas_gc`. |
| `CASFsckRunsFailed` | `Number` | `SYSTEM CAS FSCK` runs on this server that ended with an exception. The `CASFsck*` metrics still show the previous run. A run refused before the scan starts is not counted. Healthy value: zero. A run stopped by `KILL QUERY` or `max_execution_time` is not counted. |
| `CASGCRoundsCancelled` | `Number` | GC round attempts on this server that ended `Cancelled` by `SYSTEM CAS GC STOP`, a killed manual query or a disk teardown. Expected after a stop and at shutdown. A stop later in a round lets the round finish and is not counted. A rate without a stop, a killed query or a teardown is a finding. |
| `CASGCUnappliedFoldedTransactions` | `Number` | Ref transactions a GC round folded and merged but whose blob deltas never reached a shard reducer. A nonzero value fails the round. |
| `CASGCUndecodableBlobBody` | `Number` | Blob bodies a GC round met that are shorter than the blob header. GC records no row for such a body and deletes nothing. See [a body GC cannot decode](/antalya/cas/architecture/garbage-collection#undecodable-body). The key is in the log and in a `BlobHeaderValidate` row of `system.cas_log`. |
| `CASGCUnmatchedRemoveDeltas` | `Number` | GC removal deltas that matched no existing source edge. Harmless as a single event. A persistent nonzero rate means removals reach the reducer without their activation: a correctness signal. |
| `CASMountsFencedByGC` | `Number` | Expired mount leases that GC on this server newly fenced. A nonzero value means stale mounts or heartbeat delays. Check `system.cas_pool_members` (`state != 'Live'`) for a member that should have unmounted cleanly. |

#### References {#cas-references}

These counters cover ref-log appends, recovery, snapshots, and reachability edges.

| Event | Type | Description |
| --- | --- | --- |
| `CASRefAppendOccupantUnreadable` | `Number` | Ref-log appends that met a different object at the id they derived and could not read it. The next attempt decides. Sustained growth means a breach of mount exclusivity may go unreported. |
| `CASRefAppendTombstoneWritten` | `Number` | Ref tombstones an append lane wrote before the first record of its epoch. After an unclean predecessor, recovery writes it instead (`CASRefRecoveryEpochSealed`). |
| `CASRefAppendUnwedged` | `Number` | Ref-log append lanes that recovered after an uncertain `PUT` was later observed durable. A nonzero value means transient write uncertainty. |
| `CASRefAppendWedged` | `Number` | Ref-log append lanes that used up their retries after an uncertain `PUT`. A nonzero value means ref-log progress may be stalled. |
| `CASRefBatchFlushes` | `Number` | Committed ref-log batch flushes. Compare with `CASRefBatchedMutations` to see batching efficiency. |
| `CASRefBatchedMutations` | `Number` | Ref mutations committed through the per-table batching queue. Growth means ref-write activity. |
| `CASRefCatalogConflictPause` | `Number` | Pauses of the ref catalog update loop after it lost a race to another writer with no transport fault. The first clean loss of a run has no pause and is not counted. |
| `CASRefCheckpointNotAdvanced` | `Number` | Ref-table snapshot publications whose `_ckpt` checkpoint could not be advanced (fenced out, refused, contended or failed). The snapshot is durable but not yet used for cleanup. Recovery replays from an older base. |
| `CASRefCleanupStoppedAuthorityUnverified` | `Number` | Ref cleanup passes stopped because the catalog or `gc/state` could not be read, `gc/state` was absent, or the catalog was ambiguous. The warning in the log names the cause. |
| `CASRefNeedsRecovery` | `Number` | Ref append lanes moved to `NeedsRecovery` because a durable transaction could not be installed. Such a lane refuses writes, snapshots and confirmation until durable replay completes. Recovery can already be complete: check the log for recovery warnings. `namespaces_wedged` in `system.cas_disks` counts unresolved appends only and can be `0` while recovery is required. |
| `CASRefQueueWaitMicroseconds` | `Microseconds` | Total time ref writers spent from enqueue to the completion of their batch. Compare its rate with `CASRefBatchedMutations` and store latency before blaming contention. |
| `CASRefRecoveryEpochSealed` | `Number` | Ref tombstones written by recovery, only when the epoch a chain ends in may have ended uncleanly. Growth follows unclean restarts. |
| `CASRefRecoveryRetries` | `Number` | Ref-table recovery attempts retried after a transient store error. A nonzero value means transient store trouble during table startup. |
| `CASRefRecoveryStreamHole` | `Number` | Times ref-table recovery found a missing record below a same-epoch seal. Recovery restarts while its budget lasts, because a racing cleanup looks the same. An increase together with a recovery failure naming the hole means corruption. |
| `CASRefRollbackBestEffortDropFailed` | `Number` | Rollback cleanup drops that hit a backend failure. A nonzero value means refs may stay live and GC may be delayed. |
| `CASRefSnapshotPublishDispatched` | `Number` | Background ref-table snapshot publications started. High values mean frequent threshold or read-triggered publishing. |
| `CASRefSnapshotPutBytes` | `Bytes` | Total bytes written to ref-table snapshots. A high value means frequent or large snapshot publication. |
| `CASRefSnapshotPublishBackoffs` | `Number` | Snapshot publications put into backoff after a non-committed result. A nonzero value means write failure or uncertainty. |
| `CASRefTableEvictions` | `Number` | Ref-cache table evictions caused by the memory budget. Growth means a small cache and more recovery I/O. |

#### Deletion intents {#cas-deletion-intents}

These counters cover the deletion intents `GC` writes before it deletes a blob body, and the writer
decisions that read them.

| Event | Type | Description |
| --- | --- | --- |
| `CASBlobPublishDigestMismatch` | `Number` | Streamed blob publications refused because the payload did not hash to the blob key. Any nonzero value means a corrupted or changed source. |
| `CASBlobReuseTokenRejected` | `Number` | Blob writes that found a body whose token names no incarnation and published the body again instead of adopting it. |
| `CASGCIntentCreatesUnconfirmed` | `Number` | Deletion-intent creates GC could not confirm. The blob stays a candidate and a later round retries. Sustained growth means store errors, or foreign bytes at an intent key. A refused create fails the round and is not counted. |
| `CASGCIntentStandingAnomaly` | `Number` | `standing` rows whose decision `HEAD` showed their own token again after the body delete was answered. GC carries the row and deletes nothing. |
| `CASGCIntentTokenRejected` | `Number` | Blob observations whose token names no incarnation, so no deletion intent can be keyed by it. GC never deletes such a body. Check the `ETag` form of the store. |

#### Mounts {#cas-mounts}

These counters cover mount-lease renewal. They are process-global, so read the change over a
window.

| Event | Type | Description |
| --- | --- | --- |
| `CASMountExclusivityViolation` | `Number` | Mount releases where the runtime believed it owned the mount but found a foreign holder in the lease. The single-writer guarantee is broken. The release refuses and the write fence latches. Must always be zero. |
| `CASMountLeasesLost` | `Number` | Losses of an operational mount lease (`Live` to not live), counted once per loss and recovery. |
| `CASMountWritePauses` | `Number` | Pauses of writes on this server because the mount lease had too little time left, counted once per lease deadline under which writes were seen paused. A pause that ends before a renewal, a metrics update or a read of `system.cas_disks` is not counted. A pause after the lease was lost is in `CASMountLeasesLost`. Alert on the asynchronous metric `CASDiskIsLive`: this counter shows how often it happened. |
| `CASMountRenewalRetries` | `Number` | Physical conditional renewal `PUT`s sent after the first attempt of one logical lease renewal. |
| `CASAdmissionRefusedReads` | `Number` | Reads of table refs (listing parts, opening part files, checking a table exists) refused because the mount lease had too little time left or was lost, or the table runtime was detached. The query fails with code 210. For a short lease, a retry after the next confirmed renewal helps. A rate above zero means the lease is not renewed in time: see `CASMountWritePauses` and `system.cas_disks`. Reads fail in the last `cas_lease_safety_margin_ms` before the deadline even when they need no store request. A read of a table that is not loaded yet is not counted. One query can count several refusals when it retries or reads several tables. |
| `CASAdmissionRefusedWrites` | `Number` | Write-path admissions (publishing, committing or removing parts and tables, recovering table refs) refused for the same causes. The query fails with code 210. One insert can count more than once. A refusal during ref recovery that a read triggered counts here, not in `CASAdmissionRefusedReads`. An `INSERT` refused earlier, at the manifest upload, is counted in `CASRequestGaveUp` and `CASRetryLater` instead. |
| `CASMountRenewalDeadlineExceeded` | `Number` | Bounded lease renewals (start-up and remount re-anchors, and the background renewal of a member removal) stopped by the lease-safety deadline. Growth means the last confirmed lease had too little safe time for another attempt. |

#### Remount {#cas-remount}

These counters cover whole-chain remount attempts after a mount leaves `Live`.

| Event | Type | Description |
| --- | --- | --- |
| `CASMountRemountsFailed` | `Number` | Remount attempts that returned without restoring `Live`, including caught step exceptions. |
| `CASRemountHeldTransient` | `Number` | Remount attempts that could not decide the pool identity and were held transient: the `_pool_meta` probe was inconclusive or its body could not be decoded (a partly written object, an unreadable store, or a pool format this build no longer reads). The mount stays fenced and the loop retries. A value that keeps growing means the pool will not remount without operator action: read the warning for the reason. |

#### Request contract {#cas-request-contract}

These counters cover the shared CAS request engine: attempts, reissues, refusals, and unresolved writes.

| Event | Type | Description |
| --- | --- | --- |
| `CASRequestConnectFailureHint` | `Number` | Write attempts whose transport error named a failed connection (no free local port, refused or unreachable peer, connect timeout). Growth means the server cannot open connections to the store. Failed reads and read timeouts are not counted: look at `cas_requests_total` with `outcome = 'error'` and at `system.errors`. |
| `CASRequestGaveUp` | `Number` | Writes that ended without a proven outcome: at a deadline, on a lost mount fence, at the attempt cap, or unresolved. A nonzero value means callers are asked to retry later. Includes a write refused before any request was sent, and a write proven durable that then lost its admission. |
| `CASRequestRefused` | `Number` | Writes the store refused and proved never applied: a malformed request, an entity too large, or an access or credential denial that got no credential refresh. |
| `CASRequestReissue` | `Number` | Retries the request engine admits, immediate or after a pause. A counted retry can end before another request is sent. |
| `CASRetryLater` | `Number` | CAS retry-later errors created on this server (`NETWORK_ERROR` with a message ending in `retrying later`), once even when several callers share one error. A failure counted in `CASRequestGaveUp` is counted here again when it becomes this error. Chart `rate(ClickHouseProfileEvents_CASRetryLater[5m])`. Do not add it to `CASRequestGaveUp`. The matching warnings are rate limited to one per 30 seconds per kind: count the event, not log lines. |

#### Hot-key lane {#cas-hot-key}

These counters cover serialization of writers that share one key and the cache that seeds it.

| Event | Type | Description |
| --- | --- | --- |
| `CASHotKeyQueueWaitMicroseconds` | `Microseconds` | Total time writers of a shared key waited for the hot-key lane until they held it or left. |
| `CASHotKeyCacheStarts` | `Number` | Hot-key lane holds that started from the pool's last known object instead of a read. |
| `CASHotKeyReadStarts` | `Number` | Hot-key lane holds that started from a read of the key. |
| `CASHotKeyCacheVerdictsReread` | `Number` | Verdicts (refusal or decline) rendered on a cached object that were rendered again on a fresh read instead of delivered. |

#### Part-folder views {#cas-part-folder}

These counters cover the caches on the read path: the part-folder view cache and the manifest decode cache.

| Event | Type | Description |
| --- | --- | --- |
| `CASPartFolderManifestGets` | `Number` | Part-manifest bodies read from the store to build or validate folder views, counted when the body was found. Equals `CASManifestDecodeCacheMisses` while the decode cache is on and no read fails. |
| `CASManifestDecodeCacheHits` | `Number` | Manifest reads served from the manifest decode cache without a request. |
| `CASManifestDecodeCacheMisses` | `Number` | Manifest reads that found no cached decode while the cache was on, counted before the request. Readers that miss together each count one. |
| `CASManifestDecodeCacheEvictions` | `Number` | Decoded manifests the cache dropped to stay within its byte or entry limit. |
| `CASPartFolderCacheHits` | `Number` | Validated hits in the part-folder view cache. Compare with `CASPartFolderCacheMisses`. |
| `CASPartFolderCacheMisses` | `Number` | Part-folder view builds with no retained entry. Growth means low reuse or folder churn. |
| `CASPartFolderCacheOversizedBypasses` | `Number` | Views not retained because they exceeded the entry size limit. A nonzero value means large folders reduce cache effect. |
| `CASPartFolderCacheInvalidations` | `Number` | View cache erases after writes, ref drops or table drops. Growth means metadata changes. |
| `CASPartFolderCacheValidationMismatches` | `Number` | View lookups that found a retained view of another manifest and rebuilt it. Also counted in `CASPartFolderCacheMisses`. A nonzero value means concurrent manifest changes or stale views. |

#### Missing blob bodies {#cas-blob-read}

These counters cover reads of a part file whose blob body the store answered as absent. See [`system.cas_log`](/operations/system-tables/cas_log#missing-blob-bodies).

| Event | Type | Description |
| --- | --- | --- |
| `CASBlobReadAbsent` | `Number` | Reads of a blob body named by a part manifest that the store answered as absent. Counted for every failed read, with or without a `system.cas_log` row. |
| `CASBlobReadAbsentRowsSuppressed` | `Number` | `BlobRead` rows not written because the pool had already written 16 in the current fixed 60-second window. |

#### Relink confirmation {#cas-relink}

These counters cover fetch-by-relink confirms that this server answered `Unknown`.

| Event | Type | Description |
| --- | --- | --- |
| `CASRelinkConfirmRefusedLaneBroken` | `Number` | Relink confirms answered `Unknown` because the table's ref lane is in `NeedsRecovery`, `Closed` or `Faulted`, or is `Writing` with nothing carved. Growth outside induced faults is a lane defect, not load. |
| `CASRelinkConfirmRefusedLaneWedged` | `Number` | Relink confirms answered `Unknown` because the lane holds an unresolved append. It lasts until the next flush or a remount resolves it. |
| `CASRelinkConfirmRefusedMountCannotSpeak` | `Number` | Relink confirms answered `Unknown` because this mount cannot speak for the table: its ref table is unrecovered, its catalog life was invalidated, a remount superseded its runtime, or its fence is lost. Growth means this writer is losing, or has lost, its claim to the table. |
| `CASRelinkConfirmRefusedRefMutationInFlight` | `Number` | Relink confirms answered `Unknown` because a queued or in-flight ref mutation names the asked-about ref or the whole table. Expected under write load. The receiver retries the fetch. |
| `CASRelinkConfirmRefusedSlotMoved` | `Number` | Relink confirms that the ref ledger answered yes but that answered `Unknown` because this mount could not show it still owns its lease (absent, held by another writer, fenced, released, renewed during the confirm, replaced by a remount, or read-only). A sustained rise means a takeover, a remount or a read-only mount. |
| `CASRelinkConfirmRefusedSlotUnreadable` | `Number` | Relink confirms that the ref ledger answered yes but that answered `Unknown` because the read of this mount's lease failed (request error, refused admission, or undecodable body). Expected during a store outage. |
| `CASRelinkConfirmRefusedStateLockBusy` | `Number` | Relink confirms answered `Unknown` because the ref table's state lock was held. The confirm never waits for it. |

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

Gauges of [content-addressed storage](/antalya/cas) in `system.metrics`: thread-pool occupancy and
cache sizes. The per-disk gauges are the [asynchronous metrics](#cas-async-metrics).

| Metric | Description |
| --- | --- |
| `CASBlobUploadPoolThreads` | Threads in the CAS blob upload thread pool. |
| `CASBlobUploadPoolThreadsActive` | Threads in that pool running a task. |
| `CASBlobUploadPoolThreadsScheduled` | Queued or active jobs in that pool. |
| `CASHotKeyCacheBytes` | Bytes retained by the hot-key lane's cache of last known objects. |
| `CASHotKeyCacheEntries` | Entries retained by that cache. |
| `CASManifestDecodeCacheBytes` | Bytes retained by the manifest decode cache. |
| `CASManifestDecodeCacheEntries` | Entries retained by the manifest decode cache. |
| `CASPartFolderCacheBytes` | Estimated bytes retained by the part-folder view cache. |
| `CASPartFolderCacheEntries` | Entries retained by the part-folder view cache. |

#### Asynchronous metrics {#cas-async-metrics}

One value per CAS disk, in `system.asynchronous_metrics` and on the Prometheus endpoint as
`ClickHouseAsyncMetrics_<name>_<disk>`. They refresh on every asynchronous-metrics tick and read server
memory only: they send no request to the store. A metric that is absent has no value to report.
The pool statistics, `CASNamespacesWedged`, `CASGCLastSuccessfulRoundDurationSeconds` and the `CASFsck*`
metrics are absent while the disk holds no mounted pool: after `SYSTEM CAS FORGET`, at shutdown, and after an
identity loss or a replaced pool.

| Metric | Present | Meaning |
| --- | --- | --- |
| `CASDiskIsLive` | Always | `1` while the disk is `Live`. `0` in every other state. A read-only disk reads `1`. Healthy: `1`. |
| `CASDiskWritesPaused` | `Live` and `WritesPaused` | `1` while this server refuses writes: the mount lease has too little time left or was lost, or the mount fence is lost. `0` alone is not health: alert on `CASDiskIsLive`. |
| `CASWriteAdmissionRemainingSeconds` | Lease clock known, disk writable | Mount lease time left before this server stops admitting writes. Healthy: well above `0`, recovering after each renewal. |
| `CASGCIsLeader` | GC scheduler started | `1` if this server believes it leads GC. A hint of this server only: confirm with `leader_gc_id` in `system.cas_gc`. |
| `CASGCIsStopped` | GC scheduler exists | `1` if GC is stopped on this server (`SYSTEM CAS GC STOP`) or its loop exited. Healthy: `0`. |
| `CASGCStoppedSeconds` | GC stopped | Seconds since GC stopped on this server. |
| `CASGCRoundRunningSeconds` | GC scheduler exists | Seconds the GC round attempt in flight has run. `0` when none runs. Healthy: below your longest normal round. |
| `CASGCLastSuccessAgeSeconds` | After the first success | Seconds since this process last led a round that ended `Ok` or `TooFewChanges`. |
| `CASGCLastSuccessfulRoundDurationSeconds` | After the first success | Duration of that round in seconds. |
| `CASNamespacesWedged` | Pool mounted | Tables whose ref appends stop until an uncertain write resolves. |
| `CASPoolStatisticsGeneration` | Statistics shown | GC generation of the pool statistics this server shows. Equal values mean the same fold. |
| `CASPoolStatisticsAgeSeconds` | Statistics shown | Seconds since the leader wrote those statistics. |
| `CASFsckStatus` | After the first `SYSTEM CAS FSCK` | Result of the last run on this server: `Ok` = 1, `Failed` = 5. `Ok` means no hard finding and a scan of every table. |
| `CASFsckIsPartial` | After the first run | `1` if the last run left tables unchecked. |
| `CASFsckBlobsMissing` | After the first run | Blobs a live ref names and the pool does not hold. |
| `CASFsckManifestsMissingOrMismatched` | After the first run | Committed refs whose manifest is absent or not the ref's own. |
| `CASFsckNamespacesChainBroken` | After the first run | Tables whose ref-log chain has a proven hole. |
| `CASFsckGCRunsCorrupted` | After the first run | GC source-edge runs and fold seals a GC round refuses as corrupt. |
| `CASFsckBlobsUnaccounted` | After the first run | Blobs outside the GC view. |
| `CASFsckBlobsUnreferenced` | After the first run | Present blobs that no ref names. Includes blobs GC is about to delete. |
| `CASFsckBlobsListedStoredBytes` | After the first run | Stored bytes of all blob bodies the run found, used or not. |
| `CASFsckAgeSeconds` | After the first run | Seconds since the last run finished. |

The `CASPool*` metrics are the pool statistics of the last adopted GC fold, written by the GC leader. Each
is the [`system.cas_gc`](/operations/system-tables/cas_gc#pool-statistics) column of the same name in
`PascalCase` with the prefix `CASPool`. A metric is absent while this server shows no statistics, and
when its figure is unknown.

| Metric | Counts | Also absent when |
| --- | --- | --- |
| `CASPoolNamespacesLive`, `CASPoolNamespacesCreating`, `CASPoolNamespacesRemoving` | Tables in the catalog by state | |
| `CASPoolNamespacesStuckRemoving` | Tables `Removing` for at least 10 `GC` rounds without cleanup evidence. 10 is built in, not a setting | |
| `CASPoolNamespacesRemovingOldestAgeRounds` | GC rounds since the oldest `Removing` table was dropped. See [dropped tables waiting](/antalya/cas/operations/troubleshooting#dropped-tables-waiting) | No table is `Removing`, or its drop round is unknown |
| `CASPoolNamespacesHeld` | Tables whose ref log the fold did not read to its end | |
| `CASPoolServerRootsLive`, `CASPoolServerRootsFenced` | Server ids GC counts as live, and server ids it fenced. A dead mount counts as live until GC has observed it long enough, notably after a change of leader | |
| `CASPoolRefLogObjects` | Ref-log objects the fold listed and had not yet deleted | |
| `CASPoolBlobsCondemned` | Blobs in the deletion pipeline: candidates, `pending` and `standing` rows | |
| `CASPoolBlobsCondemnedStoredBytes` | Stored bytes of those blobs, header included. `standing` rows add nothing: their body is gone | |
| `CASPoolBlobsCondemnedOldestAgeRounds` | GC rounds since the oldest candidate (a blob without a confirmed deletion intent) was condemned. A value that keeps growing means the queue is stuck | No candidate |
| `CASPoolBlobsReferenced` | Blobs with at least one surviving reference. A blob counts once | Unknown figure |
| `CASPoolBlobReferences` | Surviving references, one per file entry of a manifest. A blob listed twice in one manifest counts twice | Unknown figure |
| `CASPoolBlobsReferencedPayloadBytes` | Payload bytes of each blob with a surviving reference, once per blob, header excluded | Unknown figure |
| `CASPoolBlobReferencesPayloadBytes` | Payload bytes summed over surviving references. A blob referenced twice counts twice | Unknown figure |
| `CASPoolManifestsOwned`, `CASPoolManifestsOwnedStoredBytes` | Part manifests that a committed or an unfinished part owns, and their stored size | Unknown figure |
| `CASPoolInlineFiles`, `CASPoolInlinePayloadBytes` | Files stored inline in the owned manifests instead of as blobs, and their bytes | Unknown figure |

The eight figures from `CASPoolBlobsReferenced` to `CASPoolInlinePayloadBytes` are running sums that the fold
seal stores, so they survive a restart and a change of leader. A new pool starts them at `0`.
`SYSTEM CAS GC REBUILD FORCE` recounts all eight from the parts. For when they are unknown, see
[unknown sums](/antalya/cas/operations/monitoring#pool-statistics-unknown-sums).

- `CASPoolBlobReferences / CASPoolBlobsReferenced` is the deduplication by count.
  `CASPoolBlobReferencesPayloadBytes / CASPoolBlobsReferencedPayloadBytes` is the deduplication by bytes.
- Stored bytes of the referenced blobs: `CASPoolBlobsReferencedPayloadBytes + CASPoolBlobsReferenced * blob_header_len`.
  `blob_header_len` is a pool constant: 256 bytes unless the pool was created with another value. The sum counts a
  referenced blob whose body is missing. `SYSTEM CAS FSCK` returns the stored bytes of the reachable blobs that exist as
  `blobs_reachable_stored_bytes`.

The `CASFsck*` metrics are numbers of the last `SYSTEM CAS FSCK` this server ran. Each is `CASFsck` plus a field of the
result in `PascalCase`, with `gc` as `GC`. The fields are in [`FSCK` output](/antalya/cas/reference/statements#output-fsck).
Only the fields in the table above are metrics. They are absent until the server runs a scan, and a restart clears
them. Other servers of the pool never have them. A scan that fails with an exception keeps the previous numbers and raises
`CASFsckRunsFailed`. A scan stopped by `KILL QUERY` or `max_execution_time` keeps them and raises nothing. `CASFsckStatus`
is `Ok` = 1 or `Failed` = 5. A field the scan did not measure has no metric.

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
| `blob` | `blobs/` |
| `manifest` | `cas/manifests/` |
| `ref` | `cas/ns/`: `stream/` (logs and snapshots), `state/` (checkpoints and files), and a listing of `cas/ns/` itself; `roots/` |
| `intent` | `blob-intents/` |
| `server_root` | `gc/server-roots/` (owner, epoch, mount) |
| `gc_state` | the rest of `gc/`: state, heartbeat, maintenance cursor, generation seals, runs and outcomes |
| `other` | `cas/ref_catalog`, `_pool_meta`, `_probe/`, `staging/`, any other key |

Do not compare this family with the raw S3 counters such as `S3GetObject`: they count different things.

- Retries inside the storage client are not seen here. `S3ReadRequestsCount` and `S3WriteRequestsCount` count the HTTP calls of the S3 client, SDK retries included. A temporary redirect hop is counted separately. `S3GetObject` and the other per-operation counters count calls of the client library, before its retries.
- A failure while the body of a streamed `get` is read, after the request opened, is not counted: that attempt stays `ok`.
- None of these equals the billed requests of the provider. Use the provider's usage report for cost.
- `S3ReadRequestsErrors` and `S3WriteRequestsErrors` do not count an answer the CAS request expects: a `404` with `NoSuchKey` to a `GET`, or to a write or `DELETE` with its own `If-Match`; any `404` to a `HEAD`; a `412` with `PreconditionFailed` to a write or `DELETE` with its own condition; a `409` with `ConditionalRequestConflict` to a write with its own condition. A `412` to a `DELETE` with another or an empty code, or without a condition, counts as an error.
- In `system.blob_storage_log`, a `Delete` row written for a CAS blob has `data_size = 18446744073709551615` (the largest `UInt64`), which means "size not known": GC deletes by key and token and does not read the size. Do not sum `data_size` of `Delete` rows to measure reclaimed bytes. `blobs_condemned_stored_bytes` in [`system.cas_gc`](/operations/system-tables/cas_gc) shows the bytes waiting for reclaim, not the bytes already reclaimed.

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
