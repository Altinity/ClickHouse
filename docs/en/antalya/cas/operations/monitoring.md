---
description: 'The content-addressed system tables, the operator questions they answer, a monitoring recipe, a key-metrics table with healthy ranges, and queries for reading GC health from cas_gc_log.'
sidebar_label: 'Monitoring'
sidebar_position: 3
slug: /antalya/cas/operations/monitoring
title: 'CAS Operations — Monitoring'
doc_type: 'guide'
---

# Operations — monitoring {#monitoring}

Content-addressed (`CAS`) storage exposes five system tables and a family of `CAS`-prefixed
`ProfileEvents`. This page is the entry point for day-to-day health checks; see
[debugging](/antalya/cas/operations/debugging) for incident-time tooling and
[troubleshooting](/antalya/cas/operations/troubleshooting) for symptom-driven diagnosis.

## Is the pool healthy? {#five-checks}

The five checks, each with its SQL query and its Prometheus name, are on [health in five minutes](/antalya/cas/operations/health). Two more checks suit a monitor. Run them on every server of the pool. Replace `cas` with the disk name.

1. **Request error ratio.** Healthy: a small and steady share. A busy pool can have none: a missing `error` cell means no
   attempt threw. `error` counts every failed attempt, including attempts that a retry then completed (see
   [reading `cas_requests_total`](#reading-cas-requests-total)). Misses and conflicts have their own outcomes. The value is
   cumulative since server start; use `rate` in Prometheus for a trend. With no traffic the result is `NULL`: no traffic.

    ```sql
    SELECT sumIf(value, labels['outcome'] = 'error') / nullIf(sum(value), 0) AS error_ratio
    FROM system.dimensional_metrics WHERE metric = 'cas_requests_total';
    ```

2. **Wedged namespaces.** A namespace is wedged when its writes are blocked until an uncertain write resolves. Healthy: `0`.

    ```sql
    SELECT disk_name, namespaces_wedged FROM system.cas_disks WHERE disk_name = 'cas';
    ```

## The system tables {#system-tables}

| Table | Grain | Use it for |
|---|---|---|
| [`system.cas_disks`](/operations/system-tables/cas_disks) | One row per CAS disk of this server, from memory with no store request | Whether the disk serves requests and why not, write admission, lease renewal, wedged namespaces |
| [`system.cas_pool_members`](/operations/system-tables/cas_pool_members) | One row per mount slot in the pool, read live from the store on every query | Who is in the pool right now, lease and epoch of each slot |
| [`system.cas_gc`](/operations/system-tables/cas_gc) | One row per CAS disk of this server, from memory | Whether this server leads GC, what a running round does, when GC last succeeded |
| [`system.cas_gc_log`](/operations/system-tables/cas_gc_log) | One `RoundStart` and one `RoundFinish` row per GC round attempt, plus one `PhaseFinish` row per phase reached | GC round outcomes, duration, and where a round's `LIST`/`GET`/`PUT`/`DELETE` budget went |
| [`system.cas_log`](/operations/system-tables/cas_log) | One row per writer/GC decision (blob puts, dedup adoptions, retire decisions, dangling-access findings). It records no store retries except lease renewals (`MountLeaseRenew` rows with `AttemptRetried` or `OutcomeReadBack`): count the rest with `CASRequestReissue`. Filter lease rows on `event_type`, not on `status` | Fine-grained forensics for one part, one blob hash, or one round |

`system.cas_disks` and `system.cas_gc` are live views of this server and answer during a store outage.
`system.cas_pool_members` is a live view of the store: it has no persisted backing log, and a failed listing
fails the query unless a filter on `disk_name` alone leaves that pool out. The log tables are ordinary `system.*_log` tables and follow the usual flush/retention settings.
`system.cas_log` and `system.cas_gc_log` exist only when the server config has a `<cas_log>` or `<cas_gc_log>` section; the shipped `config.xml` has both, and a snippet is on [health in five minutes](/antalya/cas/operations/health#enable-logs).
Rows are best effort: a full queue drops them with a warning, and a row appears only after the flush interval
(7.5 s in the stock config). A missing row does not prove that nothing happened.

## Operator questions {#operator-questions}

Each query below runs as written; replace `cas` with the disk name.

**Is my disk writable, and why not?** `state` says whether the disk serves requests. `state_detail` says why
not and what clears it; for `WritesPaused` it tells a lost lease from one with too little time left. `is_read_only` is `1` on a disk opened without a writable incarnation, which can be `Live` and still
refuse writes. `namespaces_wedged` and the lease renewal columns show a stuck renewal or stuck ref appends.

```sql
SELECT disk_name, state, state_detail, is_read_only, namespaces_wedged,
       lease_renewal_state, is_lease_renewal_in_progress, lease_renewal_attempts, last_lease_renewal_error
FROM system.cas_disks
WHERE disk_name = 'cas';
```

**Who else is mounted on this pool?** `pool_id` tells pools apart when you collect rows from several servers.

```sql
SELECT pool_id, server_root_id, is_local, state, hostname, process_id
FROM system.cas_pool_members
WHERE disk_name = 'cas'
ORDER BY server_root_id;
```

**Is a dead server's slot holding GC back?** A slot of a dead server that GC has not yet fenced is the candidate: an `Expired`
slot, or a `Corrupt` one. GC skips clean and already fenced slots, so a `Terminated` or `Fenced` slot does not hold it back. GC fences a
dead server only after it has observed the same lease token unchanged for the longer of its own and the declared lease, plus 5 % of that, plus `cas_mount_renew_period_ms`: 52 s at the earliest with the defaults. How long it takes in practice depends on the observation cadence of a stable leader. The query shows candidates only. The `CheckMountLeases` phase rows of `system.cas_gc_log` give totals only: slots that are live,
released and already fenced. Read `mounts_fenced` from the `RoundFinish` row for the new fences. The per-slot fact is the `MountFence` row of
`system.cas_log`, written by the GC leader with the fenced slot's `server_root_id`.

```sql
SELECT server_root_id, state, build_sequence_watermark, is_fenced, is_retirement_verified
FROM system.cas_pool_members
WHERE disk_name = 'cas' AND state IN ('Expired', 'Corrupt')
ORDER BY server_root_id;

SELECT event_time, gc_round_number, phase_metrics
FROM system.cas_gc_log
WHERE disk_name = 'cas' AND event_type = 'PhaseFinish' AND phase = 'CheckMountLeases'
ORDER BY event_time DESC
LIMIT 5;
```

**When do my writes stop?** `write_admission_remaining_milliseconds` counts down while renewals do not commit and
works during a store outage. `NULL` means a read-only disk, no mounted pool, or a terminal state. `0` means writes are paused.

```sql
SELECT write_admission_remaining_milliseconds
FROM system.cas_disks
WHERE disk_name = 'cas';
```

A server refuses work in three steps as its lease runs out. With the defaults on S3 (40 s lease, 7 s attempt envelope, 2 s margin), counted from the start of the last successful renewal:

| Cutoff | Refused from | What stops |
|---|---|---|
| Write reserve (two envelopes and the margin) | 24 s | Writes. The disk is `WritesPaused`. |
| One envelope and the margin | 31 s | A first attempt of an ordinary store read. A read that is retrying is refused earlier, because it also reserves its pause. |
| The margin only | 38 s | Reads of table refs held in memory. |

All the lease times, with the defaults and the setting that moves each:

| Time after the last renewal started | Value with defaults | Setting |
|---|---|---|
| Lease length | 40 s | `cas_mount_lease_ttl_ms` |
| Renewal period | 10 s | `cas_mount_renew_period_ms` |
| Writes refused | 24 s | lease minus `2 × envelope + cas_lease_safety_margin_ms` (envelope 7 s on S3: `cas_attempt_timeout_ms` 5 s plus 2 × 1 s connect timeout) |
| Store reads refused | 31 s | lease minus `envelope + cas_lease_safety_margin_ms` |
| Resident table refs refused | 38 s | lease minus `cas_lease_safety_margin_ms` (2 s) |
| Slot shows `Expired` | 60 s | expiry plus half the observer's `cas_mount_lease_ttl_ms` |
| `GC` can fence a dead server, at the earliest | 52 s | `lease + lease / 20 + cas_mount_renew_period_ms`, on the observer's clock, from its first look at the slot |
| Restart wait after a hard kill, plus start time | about 50 s | a window of `lease + lease / 20 + renewal period / 2` (47 s), on the restarted server's clock, sampled every `renewal period / 2` |

Renewal and GC have their own admission. A read that resolves the refs of a table (listing the parts, opening the files of a part, checking
that a table exists) fails when the lease has no time left for it. The exception has code `210` (`NETWORK_ERROR`) and a message
such as `resident readable runtime: the operation is no longer admitted -- the mount lease has too little time left
for another request, so reads and writes of this disk are refused until the mount lease renewal is confirmed; retry the query then`.
A pause for too little lease time ends after a confirmed renewal that leaves more than the write reserve (16 s). A renewal confirmed late does not end it. After a lost or re-armed lease,
a detached table runtime or `SYSTEM CAS FORGET`, the message says so and points to `state` in `system.cas_disks`. After `SYSTEM CAS FORGET` the refusal never ends; after a loss a retry helps once the disk is `Live` again or the table is reopened. The check covers reads that resolve refs; nothing here says that every other read fails.

`lease_expiration_time` is the expiry stored in the pool, as the holder's clock wrote it. It needs a store listing,
so this query fails during a store outage.

```sql
SELECT server_root_id, lease_expiration_time
FROM system.cas_pool_members
WHERE disk_name = 'cas' AND is_local;
```

**Was I fenced, and by whom?** `is_fenced` on the slot of this server says whether this incarnation was fenced;
compare its `writer_epoch` with the one in `system.cas_disks`. `MountFence` and `MountRemount` rows of
`system.cas_log` say who fenced and what the server did next. The GC leader writes the `MountFence` row, so run the
second query on every server that can lead.

```sql
SELECT m.is_fenced, m.writer_epoch AS slot_epoch, d.writer_epoch AS own_epoch
FROM system.cas_pool_members AS m
INNER JOIN system.cas_disks AS d ON m.pool_id = d.pool_id AND m.server_root_id = d.server_root_id
WHERE m.disk_name = 'cas' AND d.disk_name = 'cas' AND m.is_local;

SELECT hostname, event_time, event_type, server_root_id, reason, gc_round_attempt_id
FROM system.cas_log
WHERE disk_name = 'cas' AND server_root_id = '<server_root_id of the slot>'
    AND event_type IN ('MountFence', 'MountRemount')
ORDER BY event_time_microseconds DESC
LIMIT 10;
```

**How much data does the pool hold, and how much of it is garbage?** The first column is the bytes of the referenced blobs, with a blob header of 256 bytes. The second is the condemned bytes, blobs GC will delete. Both are `NULL` while the figures are unknown. Details and caveats are in [size, garbage and deduplication](#size-garbage-dedup).

```sql
SELECT disk_name,
       blobs_referenced_payload_bytes + blobs_referenced * 256 AS live_stored_bytes,
       blobs_condemned_stored_bytes AS garbage_stored_bytes
FROM system.cas_gc
WHERE disk_name = 'cas' AND statistics_generation IS NOT NULL;
```

**How well does deduplication work?** The ratio of the payload bytes of all references to the payload bytes of the distinct blobs. Replicas of one table on the pool count as sharing.

```sql
SELECT disk_name, blob_references_payload_bytes / nullIf(blobs_referenced_payload_bytes, 0) AS deduplication_by_bytes
FROM system.cas_gc
WHERE disk_name = 'cas' AND statistics_generation IS NOT NULL;
```

**Which dropped tables still wait?** See [dropped tables waiting for cleanup](/antalya/cas/operations/troubleshooting#dropped-tables-waiting): `namespaces_removing` is the count and `namespaces_removing_oldest_age_rounds` the age of the oldest, in GC rounds. A count that grows while the age stays small is [a backlog](/antalya/cas/operations/troubleshooting#dropped-tables-growing).

## Monitoring recipe {#monitoring-recipe}

- Read `system.cas_disks` for all disks in one query. It does not touch the store, so a poll sees every disk,
  also during an outage. Alert on `state != 'Live'`, on `is_read_only` where the disk should be writable, and on a
  `write_admission_remaining_milliseconds` that falls to `0`.
- Read `system.cas_pool_members` one disk per query, `WHERE disk_name = '<disk>'`. An exception means that pool
  could not be listed. A query over all disks fails as a whole when one pool is unreachable.
- Read `system.cas_gc` for GC leadership and for the time of the last success.
- A monitor must accept an enum label it does not know: during an upgrade, servers of two versions answer.
- `state` in the CAS system tables and `system.cas_log.status` are `Enum8`: compare them only with their values.
  `!=` with any other string, `''` included, is an exception that fails the whole query; `=` with one matches no row.
- `system.cas_gc_log.status`, `system.cas_gc.last_round_status` and the `status` of every `SYSTEM CAS` result are
  `LowCardinality(String)`: a value they never take matches no row and raises no error.
- Load the ready alert rules from `utils/cas-monitoring/alerts/`. Prometheus does not read them until
  `rule_files` in `prometheus.yml` names one of the two files. `utils/cas-monitoring/README.md` has the steps
  and the command that confirms the rules are loaded.

```sql
SELECT disk_name, state, write_admission_remaining_milliseconds
FROM system.cas_disks
WHERE state != 'Live' OR is_read_only OR write_admission_remaining_milliseconds = 0;
```

Rows emitted before a log starts wait in the log's queue. When the log starts, they enter its normal flush
cycle and are written at the next flush: after `flush_interval_milliseconds`, at the size threshold, or on
`SYSTEM FLUSH LOGS`. The queue takes its settings from the log's config section when it is first created, and keeps
them until restart. A CAS disk creates it, or the log itself if no disk did. The queue holds at most `max_size_rows` rows. Rows above that are dropped and their number is
written to the server log when the queue is next drained, so not at all if the log never starts. A server whose
system logs never start keeps the rows in memory until it exits and never writes them. `clickhouse-disks` and
`clickhouse-local` keep no rows emitted before their logs start.

## Key metrics {#key-metrics}

Every `CAS`-related profile event carries a `CAS` or `CASGC` prefix. This table is a curated
subset for a first health pass. The full list of Antalya-only profile events and current metrics is on
[Antalya profile events and metrics](/antalya/metrics-and-events). Asynchronous metrics (`<metric>_<disk>`) are documented on this page, in the table below and in [pool statistics](#pool-statistics).

| Metric | Healthy range | A spike or nonzero means |
|---|---|---|
| `CASRefAppendWedged` | Zero | A ref-log append lane exhausted its retries after an uncertain `PUT`; ref-log progress on that namespace may be stalled |
| `CASRefNeedsRecovery` | Zero | A ref-append lane could not install a known-durable transaction and now refuses writes, snapshots, and confirmation until durable replay completes. Recovery can already be complete: read the current `namespaces_wedged` in `system.cas_disks` |
| `CASRefRecoveryEpochSealed` | Follows unclean restarts | Recovery wrote a tombstone because the last epoch that wrote to the namespace may have ended without a clean farewell. After a clean farewell the first append of the new epoch writes the tombstone instead |
| `CASRefAppendTombstoneWritten` | Follows epoch changes of namespaces that are written | An append lane wrote the tombstone that closes the previous epoch of a namespace before its first record in this epoch |
| `CASRefCheckpointNotAdvanced` | Zero | A snapshot was published but its `_ckpt` could not be advanced (fenced out, refused, contended or failed); recovery keeps replaying from an older base. Ref-log appends never write `_ckpt` |
| `CASMountsFencedByGC` | Zero on a healthy pool | GC fenced an expired mount; check `system.cas_pool_members` (`state != 'Live'`) for a member that should have cleanly unmounted |
| `CASGCUnmatchedRemoveDeltas` | Occasional (benign per-key no-op by design) | A persistent nonzero rate means removal deltas are reaching the reducer without their matching activation — a correctness signal worth a look, not an automatic false deletion |
| `CASGCIntentCreatesUnconfirmed` | Zero | A deletion-intent create did not confirm (an unanswered request, or other bytes at the intent key); the blob stays a `candidate` and its deletion is postponed. A refused create fails the round and is not counted here. Sustained growth means object-storage errors |
| `CASGCIntentTokenRejected` | Zero | `GC` observed a body whose token names no incarnation, so no intent can be keyed by it; such a body is never deleted. Check the store's `ETag` form |
| `CASBlobReuseTokenRejected` | Zero | A writer found a body whose token names no incarnation and uploaded it again instead of reusing it |
| `CASGCIntentStandingAnomaly` | Zero | A `standing` row, whose body `GC` had deleted, saw its own token at the key again. The row is carried and nothing is deleted; the log names the first blob |
| `CASGCUndecodableBlobBody` | Zero | A body at a blob key is shorter than the pool's blob envelope. `GC` records nothing for it and deletes nothing; the key is in the log and in a `BlobHeaderValidate` row of `system.cas_log` (see [a body `GC` cannot decode](/antalya/cas/architecture/garbage-collection#undecodable-body)) |
| `CASBlobPublishDigestMismatch` | Zero | A streamed publication was refused because the payload did not hash to the blob's key: a corrupted or changed source |
| `CASRefRollbackBestEffortDropFailed` | Zero | A rollback cleanup drop hit a backend failure; refs may remain live and GC may be delayed on that namespace |
| `CASRequestReissue` | Follows store trouble and write contention; no healthy number is claimed | The request engine retried a CAS request. A retry that then succeeds raises only this counter; `CASRequestGaveUp` counts the writes the engine gave up on: also a write refused before any request was sent, and a write proven durable that then lost its admission. A counted retry can end before another request is sent |
| `CASBlobPublishGaveUp` | Zero | A data blob upload ended with an exception after at least one failed attempt: `CASRequestGaveUp` does not count it. The counter does not say how the parent `INSERT`, merge or mutation ended: check it separately. A query stopped after a failed attempt also counts. Alert rule `CasBlobPublishGaveUp`. First check: the exception in `system.query_log` on that server |
| `CASRequestConnectFailureHint` | Zero | Failed write attempts only, whose transport error names a failed connection (refused or unreachable peer, no free local port, connect timeout). Failed reads and read timeouts are not counted: look for them in `cas_requests_total{outcome="error"}` and in `system.errors`. Growth means the server cannot open connections to the object store |
| `CASRetryLater` | Follows mount lease loss and object-store trouble; no healthy number is claimed | Callers were asked to retry; counts invocations of the retry-later helper. The warning is rate-limited, so use this count |
| `CASMountWritePauses` | Zero, or rare after a store blip | The mount lease had too little time left for a write and this server paused writes. A pause is seen at a renewal attempt, an asynchronous metrics update or a read of `system.cas_disks`, so one that ends before any of them is not counted. A renewal that commits a deadline still inside the closing window continues the pause under a new deadline and counts again. A pause that ends in a successful renewal is not a lease loss, so `CASMountLeasesLost` stays flat. Alert on `CASDiskIsLive`; this counter shows how often |
| `CASAdmissionRefusedReads` | Zero, or a short burst at a lease renewal that ran late | Reads of table refs were refused with code 210 because the lease had too little time left, or was lost. Reads fail in the last `cas_lease_safety_margin_ms` before the deadline even when they need no store request. One query can count more than once. A read of a table that is not loaded yet, which the request engine refuses on its own request, is not counted |
| `CASAdmissionRefusedWrites` | Zero, or a short burst at a lease renewal that ran late | Write-path admissions were refused with code 210 for the same reasons. A refusal met inside a read that recovers a table is counted here. One insert can count more than once. An `INSERT` refused earlier, at the upload of the part manifest (`was not sent: the mount lease has too little time left`), is counted in `CASRequestGaveUp` and `CASRetryLater`, not here |
| `CASGCRoundsFailed` | Zero or rare | A GC round attempt on this server ended `Failed`, except a queued rebuild refused because `gc/state` is readable and the request has no `FORCE`. An isolated failure after a store error is retried at a later tick; a steady rate means GC makes no progress, see `last_error` in `system.cas_gc` |
| `CASFsckRunsFailed` | Zero | A `SYSTEM CAS FSCK` run on this server ended with an exception, so its result is unknown. A run stopped by `KILL QUERY` or `max_execution_time` is not counted. The `CASFsck*` metrics still show the previous run. A run refused before the scan starts is not counted. First check: run `SYSTEM CAS FSCK` again and read the exception |
| `CASGCRoundsCancelled` | Follows `SYSTEM CAS GC STOP` and shutdown | A stop that reaches a round before it reads ref-log changes, a killed manual query or a disk teardown cut a GC round short. A stop later in a round lets the round finish and is not counted. A rate without any of these is a finding |
| `CASGCStoppedSeconds_<disk>` (asynchronous metric) | Absent | Seconds since GC stopped on this server. Absent while it is not stopped, and when the stop time is unknown. `gc_stopped_since` in `system.cas_gc` has the time of day |
| `CASGCRoundRunningSeconds_<disk>` (asynchronous metric) | Below the longest normal round | Seconds the GC round attempt in flight on this server has run; 0 when none runs. A value that keeps growing is a round stuck in a request or a phase |
| `CASDiskIsLive_<disk>` (asynchronous metric) | One | `0` means the disk is not `Live`: writes paused, pool identity lost, pool replaced, startup, shutdown or a forget in progress. `state` in `system.cas_disks` names it. A read-only disk is `Live` and reads 1. Exists in every disk state |
| `CASDiskWritesPaused_<disk>` (asynchronous metric) | Zero, but zero alone is not health: use `CASDiskIsLive` | This server refuses writes because its mount lease has too little time left, or its fence was lost while the pool is still published (for example during `SYSTEM CAS FORGET`). Reads are refused later, see the cutoffs above. A short-lease pause clears after a renewal that leaves more than the write reserve; a lost fence never clears by renewal. Present in the `Live` and `WritesPaused` states, absent in every other state (lost pool identity, `PoolReplaced`, startup, shutdown) |
| `CASWriteAdmissionRemainingSeconds_<disk>` (asynchronous metric) | Well above zero, recovering after each renewal | Seconds of mount lease left before this server stops admitting writes. Absent when the lease clock is unknown, the disk is read-only or it holds no mounted pool |
| `CASGCIsStopped_<disk>` (asynchronous metric) | Zero | GC is stopped on this server by `SYSTEM CAS GC STOP`, or its scheduler loop exited. A stopped server has `CASGCIsLeader` 0 like a follower, unless a manual round took the lease. Absent when the disk has no GC scheduler |
| `CASRefCatalogConflictPause` | Follows write contention on the reference catalog (several servers adding or dropping tables); no healthy number is claimed | The catalog update loop lost a race to another writer with no transport fault and paused. Counts pauses of positive length only; the first clean loss of a run incurs no pause if retried and is not counted |
| `cas_requests_total` (in `system.dimensional_metrics`) | Follows traffic; no healthy number is claimed | A rising rate with `outcome` of `error` or `conflict` means the store or a competing writer is failing CAS calls. Group by `object`, `request` and `outcome` to find which; see [reading `cas_requests_total`](#reading-cas-requests-total) and [requests by object, request and outcome](/antalya/metrics-and-events#cas-requests-total). A conditional batch delete of blobs counts as one `delete_batch` request per batch |

`CASRetryLater` counts every invocation of the retry-later helper of CAS, for writes, reads and other requests. Chart it
with `rate(ClickHouseProfileEvents_CASRetryLater[5m])`. Do not add it to
`CASRequestGaveUp`: a give-up that becomes a retry-later error is counted in both.

### Reading `cas_requests_total` {#reading-cas-requests-total}

One count is one attempt of a storage call. A retry by the request engine is another attempt and another count.
Which outcomes are normal:

| `outcome` | Requests | Normal? |
|---|---|---|
| `ok` | all | Yes. |
| `exists` | `put` | Yes. A create found the key already present. |
| `miss` | `head`, `get`, `delete` | Yes. CAS probes for objects that may be absent. A steady rate is no sign of loss. |
| `conflict` | `compare_and_swap`, `delete` | Yes at a low rate. Another writer replaced the version first. A rising rate means contention. |
| `error` | all | No as a steady rate. It counts every attempt that threw, including attempts that a later retry completed. |

Do not compare this family with the raw S3 request counters such as `S3GetObject`: they count different things.

- Not counted here: reads of part data, staging uploads, capability checks and sentinel reads. A failure while the body of a streamed `get` is read, after the request opened, is not counted either: that attempt stays `ok`. The requests of a mount's capability probe are counted, under objects `other` and `intent`. A conditional batch delete of blobs that `GC` sends (`DeleteObjects` with per-key ETags) counts as one `delete_batch` request; `DiskS3ConditionalDeleteObjects` counts the S3 disk's attempts.
- Retries inside the storage client are not seen here. The S3 request counters (`S3ReadRequestsCount`, `S3WriteRequestsCount`) count the HTTP calls of the server's S3 client, SDK retries included. A temporary redirect hop is counted separately. `S3GetObject` and the other per-operation S3 counters count calls of the client library, before its retries.
- None of these equals the provider's billed requests; use the provider's usage report for cost.

A cell appears at its first count, so a pool with no error has no `error` cell, and the first burst of errors creates it already at its final value. `increase` and `rate` need two samples, so they miss that burst: five errors between two scrapes give the series `absent, 5, 5`. `or vector(0)` after `rate` turns a missing cell into zero for a dashboard, but it cannot reconstruct the first increase.

`CasServerRootListErrors` and `CasOtherGetErrors` need 5 failed attempts within a minute, so one blip that a retry settles does not fire. They compare each cell with its value a minute ago and count a cell that did not exist then as 0, so a first burst is counted. The target must have been up a minute ago:

```promql
sum by (instance) (X - (X offset 1m or 0 * X)) >= 5 and on (instance) (up offset 1m == 1)
```

Here `X` is `ClickHouseDimensionalMetrics_cas_requests_total{object="server_root",request="list",outcome="error"}` for `CasServerRootListErrors` and `ClickHouseDimensionalMetrics_cas_requests_total{object="other",request="get",outcome="error"}` for `CasOtherGetErrors`. A restart of the server hides errors for the restart time plus 1 minute.

`CasServerRootCasErrors` needs two errors within 2 minutes, not one. A server root is written by lease renewals, and one failed attempt that a retry or read-back settles is normal under store load: in a recorded burst of 20,000-row inserts, one renewal per server took 14 to 20 s because of a store 503 and still ended `Ok`, with no lease lost and no write pause. The rule compares each cell with its value 2 minutes ago and counts a cell that did not exist then as 0, so a first burst is counted and a lone error is not:

```promql
sum by (instance) (X - (X offset 2m or 0 * X)) >= 2 and on (instance) (up offset 2m == 1)
```

Here `X` is `ClickHouseDimensionalMetrics_cas_requests_total{object="server_root",request="compare_and_swap",outcome="error"}`. A restart of the server hides errors for the restart time plus 2 minutes: the counter resets, and `up` was 0 two minutes earlier. A single failed renewal still shows in `CASWriteAdmissionRemainingSeconds_<disk>` and, if it costs the lease, in `CasWritesPaused`.

A dashboard query can use `sum(rate(ClickHouseDimensionalMetrics_cas_requests_total{job="cas-pool-a",outcome="error"}[5m])) or vector(0)`. The `or vector(0)` also hides a target that is down. Monitor `up` separately.

To find the cause of errors, read `system.errors` (the error codes and the last message, for example `S3_ERROR`
or `NETWORK_ERROR`) and the `error` column of `system.blob_storage_log` for the disk. Neither says which CAS
call failed: the `object` and `request` labels do.
Some rows of `system.errors` are normal on a healthy pool: see [messages that look like errors but are normal](/antalya/cas/operations/troubleshooting#normal-noise).

`S3ReadRequestsErrors` and `S3WriteRequestsErrors` do not count an answer the CAS request expects: a `404` with `<Code>` `NoSuchKey` to a `GET`, or to a write or `DELETE` with its own `If-Match`; any `404` to a `HEAD`, which has no body and so also covers a missing bucket; a `412` with `<Code>` `PreconditionFailed` to a write or `DELETE` with its own condition; a `409` with `<Code>` `ConditionalRequestConflict` to a write with its own condition. A `412` to a `DELETE` with another or an empty `<Code>`, or to a `DELETE` that sends no condition, counts as an error.

In `system.blob_storage_log`, a `Delete` row written for a `CAS` blob has `data_size = 18446744073709551615` (the largest `UInt64`). It means "size not known": `GC` deletes by key and token and does not read the size. Do not sum `data_size` of `Delete` rows to measure reclaimed bytes. `blobs_condemned_stored_bytes` in [`system.cas_gc`](/operations/system-tables/cas_gc) shows the bytes waiting for reclaim, not the bytes already reclaimed.

### Mount renewal and remount counters {#mount-renewal-remount-counters}

These counters are process-global, not tagged metrics; compare deltas over the incident window and
correlate them with the `server_root_id` in `system.cas_log`.

| Metric | Counting dimension | Interpretation |
|---|---|---|
| `CASMountRenewalDeadlineExceeded` | One per bounded logical renewal (startup or remount re-anchor, or a decommission's background renewal) stopped by the external lease-safety deadline | Growth means a bounded renewal found too little confirmed lease left; a mount's own background renewal never counts here |
| `CASMountRemountsFailed` | One per whole-chain attempt that returned without restoring `Live` | Includes a named step exception or a step that returned transiently |

`CASMountLeasesLost` complements those two counters. It increments exactly once per operational
`Live -> TransientNotLive` recovery generation: either the initiating external loss or the first
ordinary terminal renewal consumer owns it. A parked terminal result and shutdown do not duplicate
the count.

To inspect the current cumulative values, including counters that have never incremented:

```sql
SELECT event, value
FROM system.events
WHERE event IN ('CASMountRenewalDeadlineExceeded', 'CASMountLeasesLost', 'CASMountRemountsFailed')
SETTINGS system_events_show_zero_values = 1;
```

`system.cas_log` records only nontrivial logical renewals. A `MountLeaseRenew` row has `status`
`Ok` after a retry or a settling read, or a terminal `Conflict` or `Failed`; there is no per-attempt
row. It carries `server_root_id`, `writer_epoch`, `lease_renewal_number`, a shortened
`lease_write_id`, `attempts`, `duration_microseconds` and the `reason` (see
[debugging](/antalya/cas/operations/debugging#trace-renewal-remount) for the values). Ordinary
first-attempt success produces no row. Every whole-chain remount attempt produces one final
`MountRemount` row with `status` `Ok`, `Failed`, `Skipped`, `Conflict` or `Deferred` (see
[statuses](/operations/system-tables/cas_log#sentences)), `remount_number`, `writer_epoch` when one
was claimed, and `error` starting with the step.

Default-level text logging is bounded per logical operation: the first ambiguous transition may
emit one retry `WARNING`, followed by one recovery `INFO` or final fence `WARNING`; individual
physical retries remain `DEBUG`. Each whole-chain remount attempt emits one final default-level line
with its attempt number and last/current step. Use the structured rows for correlation instead of
counting backend-attempt log lines.

Two counter-reading caveats that apply to `system.events`-backed metrics generally, not only `CAS`
ones: a counter that has never incremented can be **absent** from `system.events` rather than
present at zero — query with `system_events_show_zero_values = 1` to tell "never happened" from "not
shown". A server restart resets `system.events` to zero, so a cumulative `CAS` total across a
restart has to be computed from summed per-second deltas in `system.metric_log`, not read directly
off `system.events`.

## Pool statistics {#pool-statistics}

Pool-wide counts as asynchronous metrics `<metric>_<disk>` and as columns of [`system.cas_gc`](/operations/system-tables/cas_gc).
`<disk>` is the CAS disk: a cache disk over it gets no metrics of its own.
The GC leader counts them while it folds (a fold is a GC pass that updates the reference counts) and writes them to one small object next to the fold seal, and shows them
after it adopts that fold. Another server reads the object and the fold seal at its next GC tick
(`cas_gc_interval_sec`) and shows the same values once both reads succeed. A failed read is tried again at a later tick.

A value that is not known has no metric and is `NULL` in `system.cas_gc`. It is never `0`. A server shows
nothing in these cases:

- no fold has run on the pool since this feature was introduced, or this server has not yet read the adopted fold: after a restart the first scheduler tick reads it;
- a server without this feature led the last fold. The pool shows nothing until a server with it leads a fold. The older server reads and deletes the object's generation like any other and does not fail;
- the disk no longer holds its pool: after `SYSTEM CAS FORGET`, a shutdown, or an identity loss or replacement of the pool. The pool statistics, `CASGCLastSuccessfulRoundDurationSeconds`, `CASNamespacesWedged` and `CASFsck*` metrics of the disk disappear at the next asynchronous metrics update. On a remounted pool, `CASNamespacesWedged` returns at mount; the pool statistics return once the server adopts a fold, its own or one another leader wrote; `CASGCLastSuccessfulRoundDurationSeconds` returns after this server leads an attempt that ends `Ok` or `TooFewChanges`; `CASFsck*` return after the next `SYSTEM CAS FSCK`;
- the object could not be written, or does not match the adopted fold: the values are absent until a later fold writes them. A server whose read failed keeps its older values; `CASPoolStatisticsGeneration` and `CASPoolStatisticsAgeSeconds` show how old they are.

A round that defers its fold writes nothing, so the values stay as they were.

### How fresh the statistics are {#pool-statistics-freshness}

- GC rounds refresh the statistics. While GC is stopped on every server, they freeze. `CASPoolBlobsCondemned` can then
  read `0` with garbage in the bucket: it counts the deletion pipeline of the last fold, not the bytes in the bucket.
  `SYSTEM CAS FSCK` measures the bucket; see [reading the unreferenced counters](/antalya/cas/operations/debugging#fsck-unreferenced).
- A server shows the numbers of a fold at its next GC tick after the leader wrote them, and a failed read waits for a later tick.
  Servers can differ for a while. Equal `CASPoolStatisticsGeneration` means the same fold; compare it before you compare the numbers.
- The first round after a long stop can run long, because its work grows with the ref-log backlog. A blob whose
  in-degree reaches zero in a round gets its deletion intent in that round and loses its body in the next round at the
  earliest, so the blobs freed by the backlog are deleted from the second round on.
- `CASPoolBlobsCondemnedOldestAgeRounds` has no value while there is no candidate.

### Counts of the pool {#pool-statistics-counts}

All of them describe the last adopted fold and are written by the GC leader.

| Metric | Counts | Absent when |
|---|---|---|
| `CASPoolNamespacesLive`, `CASPoolNamespacesCreating`, `CASPoolNamespacesRemoving` | Namespaces in the catalog by state | No statistics |
| `CASPoolNamespacesStuckRemoving` | Namespaces in `Removing` for at least `gc_stuck_removal_rounds` rounds without cleanup evidence | No statistics |
| `CASPoolNamespacesRemovingOldestAgeRounds` | GC rounds since the oldest namespace in `Removing` was dropped. See [dropped tables waiting for cleanup](/antalya/cas/operations/troubleshooting#dropped-tables-waiting) | No statistics, no namespace in `Removing`, or its drop round is unknown |
| `CASPoolNamespacesHeld` | Namespaces whose reference log the fold did not read to its end | No statistics |
| `CASPoolServerRootsLive`, `CASPoolServerRootsFenced` | Server roots GC counts as live, and server roots it fenced. A dead mount counts as live until GC has observed it long enough, notably after a change of leader | No statistics |
| `CASPoolRefLogObjects` | Reference log objects the fold listed and had not yet deleted | No statistics |
| `CASPoolBlobsCondemned` | Blobs in the deletion pipeline: candidates, pending and standing rows. Replaces `CASGCPendingReclaim` | No statistics |
| `CASPoolBlobsCondemnedStoredBytes` | Stored bytes of those blobs, header included. Standing rows add nothing: their body is gone | No statistics |
| `CASPoolBlobsCondemnedOldestAgeRounds` | GC rounds since the oldest candidate, a blob without a confirmed deletion intent, was condemned. A value that keeps growing means the queue is stuck | No statistics, or no candidate |
| `CASPoolBlobsReferenced` | Blobs with at least one surviving reference. A blob counts once | No statistics, or the figure is unknown: see [unknown sums](#pool-statistics-unknown-sums) |
| `CASPoolBlobReferences` | Surviving references, one per file entry of a manifest. A blob listed twice in one manifest counts twice | No statistics, or the figure is unknown: see [unknown sums](#pool-statistics-unknown-sums) |
| `CASPoolBlobsReferencedPayloadBytes` | Bytes: payload size of each blob with at least one surviving reference, counted once per blob. Blob header excluded | No statistics, or the figure is unknown: see [unknown sums](#pool-statistics-unknown-sums) |
| `CASPoolBlobReferencesPayloadBytes` | Bytes: payload size summed over surviving references. A blob referenced twice counts twice | No statistics, or the figure is unknown: see [unknown sums](#pool-statistics-unknown-sums) |
| `CASPoolManifestsOwned` | Part manifests that a committed or an unfinished part owns | No statistics, or the figure is unknown: see [unknown sums](#pool-statistics-unknown-sums) |
| `CASPoolManifestsOwnedStoredBytes` | Bytes: size of the owned part manifests as stored | No statistics, or the figure is unknown: see [unknown sums](#pool-statistics-unknown-sums) |
| `CASPoolInlineFiles` | Files stored inline in the owned part manifests instead of as blobs | No statistics, or the figure is unknown: see [unknown sums](#pool-statistics-unknown-sums) |
| `CASPoolInlinePayloadBytes` | Bytes: summed size of the inline files of the owned part manifests | No statistics, or the figure is unknown: see [unknown sums](#pool-statistics-unknown-sums) |
| `CASPoolStatisticsGeneration` | GC generation of the fold the statistics belong to | No statistics |
| `CASPoolStatisticsAgeSeconds` | Seconds since the leader wrote them | No statistics |

### Byte figures {#pool-statistics-bytes}

The eight rows from `CASPoolBlobsReferenced` to `CASPoolInlinePayloadBytes` are running sums. The fold seal stores them, so they survive a restart and a change
of leader. A fold adds the changes it applied to the sums of the previous seal.

- `CASPoolBlobReferences / CASPoolBlobsReferenced` is the deduplication by count.
  `CASPoolBlobReferencesPayloadBytes / CASPoolBlobsReferencedPayloadBytes` is the deduplication by bytes.
- The stored bytes of the referenced blobs are `CASPoolBlobsReferencedPayloadBytes + CASPoolBlobsReferenced * blob_header_len`.
  `blob_header_len` is a pool constant, 256 bytes unless the pool was created with another value. The sum counts a
  referenced blob whose body is missing. `SYSTEM CAS FSCK` measures the bucket and returns the stored bytes of the
  reachable blobs that exist as `blobs_reachable_stored_bytes`.
- A new pool starts every figure at 0. `SYSTEM CAS GC REBUILD FORCE` recounts all eight from the parts and writes
  them as the starting point.

How ownership changes move the four manifest figures:

| Change the fold applies | Effect |
|---|---|
| An unfinished part is registered and its manifest is readable | The manifest is added |
| An unfinished part is registered, its manifest is missing and its build is provably dead | Nothing. The fold skips the part |
| An unfinished part becomes committed, or a part moves to another owner | Nothing. The manifest keeps its owner |
| A part is removed, committed or unfinished, and its manifest is readable | The manifest is subtracted |
| An unfinished part is removed and its manifest is missing | Nothing. An add that was counted stays counted |
| A table is dropped and its namespace removed | The manifest of every owner of the table is subtracted |
| An unfinished part is skipped as dead because its manifest was lost after it was written, the manifest reappears, and its removal then folds | The removal subtracts what was never added: the manifest, its stored length, its inline files and their bytes. These figures read low by that part's share until a rebuild. The blob figures stay right |

Limits:

- Payload bytes exclude the blob header.
- Whether a file is stored inline or as a blob is fixed when the part is written.
- Disks that mount one pool show the same figures. Do not add them across disks.

### Unknown sums {#pool-statistics-unknown-sums}

`NULL` in `system.cas_gc`, and no metric, means unknown. It never means 0. A known 0 is shown as 0.

The figures form two groups. A group can be unknown while the other is known.

| Group | Figures |
|---|---|
| Blob | `blobs_referenced`, `blob_references`, `blobs_referenced_payload_bytes`, `blob_references_payload_bytes` |
| Manifest | `manifests_owned`, `manifests_owned_stored_bytes`, `inline_files`, `inline_payload_bytes` |

`is_blob_sums_known` and `is_manifest_sums_known` in `phase_metrics` of the `WritePoolStatistics` row of
[`system.cas_gc_log`](/operations/system-tables/cas_gc_log#phase-metrics) are `1` when all four figures of the group
are known. A group with `0` has at least one `NULL` figure.

When a group turns from known to unknown, the GC leader logs one WARNING:

```text
CAS GC: the blob sums of the pool are unknown from generation 41 on, cause `size_doubt`; `SYSTEM CAS GC REBUILD FORCE` restores them
```

The text names the group (`blob` or `manifest`) and one cause. A group that is already unknown logs nothing more. A
new leader over an unknown group logs it once, with the cause `parent_seal_without_sums`. When the group is known again
the leader logs an information line: `CAS GC: the blob sums of the pool are known again from generation 42 on`.

| Cause | Group | What happened | What you see |
|---|---|---|---|
| `parent_seal_without_sums` | Either | The fold seal that the fold continued from has no value for the figure. An older server wrote it, or an earlier fold left the figure unknown | `NULL` from the first fold after an upgrade, or after a leader that did not know the figure |
| `size_doubt` | Blob | The reducer saw no size for a blob whose references changed, two sizes for one blob, or an overflow | The two byte figures are `NULL`. The two counts stay known, and `is_blob_sums_known` is `0` |
| `matched_retirement` | Manifest | The orphan-manifest sweep deleted a manifest whose references the fold still counted. Its release cannot be subtracted | The four manifest figures are `NULL`. `retirements_matched` in the `ReduceBlobReferences` row is above `0` |
| `seal_over_cap` | Both | The seal with the figures was above the size limit of a fold seal (256 MiB), so the fold wrote it without any figure | All eight figures are `NULL` |
| `step_failed` | Either | A statistics step threw an exception. The fold goes on. An earlier WARNING `CAS GC pool statistics: ... failed, the statistics of this fold are unknown` has the exception. When the blob sums fail, the manifest group is unknown too | Figures of the group are `NULL` |
| `arithmetic` | Either | A figure overflowed, or fell below 0, or a figure that cannot exceed another did: referenced blobs above references, or the payload bytes of distinct blobs above the payload bytes of references | The affected figures are `NULL`. Both figures of a pair that broke the check are `NULL` |

Action: run `SYSTEM CAS GC REBUILD FORCE <disk>` on the leader. It makes all eight figures known again, except for
`seal_over_cap`, where the rebuild writes a seal of the same size and drops the figures again.

A figure stays unknown across later folds until a rebuild: a later fold adds to a figure it does not have.

#### What a rebuild does to the figures {#pool-statistics-rebuild}

The rebuild runs as the next GC round, with `trigger = 'Rebuild'`. See [`SYSTEM CAS GC REBUILD`](/antalya/cas/operations/debugging#sql-gc-rebuild).

- It recounts the eight figures from the committed and unfinished parts it counts and writes them into its seal. They
  do not depend on the earlier figures. When `gc/state` names a fold seal, written by a regular round or by an
  earlier rebuild, it counts each table at its position in that seal, so the figures are those of that seal. The
  next regular round continues from them.
- It condemns and deletes nothing. It drops every condemned row, and the orphan-manifest sweep and the intent sweep
  start from the beginning. Reclaim of garbage waits until later rounds and those sweeps find it again. A part
  removed after the last regular round is reclaimed by the next rounds, except for a table the rebuild counts at the
  end of its chain: without a fold seal in `gc/state`, for a held table, when the table's records after that round
  cannot be read, or when the manifest of a part removed there does not decode or, for a committed part, is absent. A table created after
  that round is not one of them: the next round folds it from its first record. When the first round after the
  rebuild ends its ref intake at the time slice, it deletes no manifest body, so a manifest whose removal it folded
  stays; the blobs are still reclaimed. See [`SYSTEM CAS GC REBUILD`](/antalya/cas/operations/debugging#sql-gc-rebuild).
- A `candidate`, a condemned blob without a deletion intent, is found by neither sweep after the rebuild drops its row.
  Its body stays until a later part references the blob and its references drop to zero again. Candidates exist when
  `cas_gc_round_intent_create_budget` caps the creates or an intent create did not confirm. Before a planned rebuild,
  let regular rounds run until `CASPoolBlobsCondemnedOldestAgeRounds` has no value.
- The pool stays in service, but no regular round runs until the rebuild ends.

When `gc/state` is readable, the rebuild compares its figures with those of the adopted fold seal. It compares them
only on an equal cut: the same ref-log lives, each ending at the same last folded reference.

- Equal cut, and a figure that is known in both seals differs: one WARNING per figure, for example
  ``CAS GC rebuild: `manifests_owned` was 12 in the adopted fold seal and is 11 after the rebuild over the same ref logs``.
  The running sum had drifted, and the rebuild corrected it. A drift by the share of one part can be the
  last row of the table above. Report any other drift with both values and the log lines.
- Different cut, and the adopted seal has a known figure: one information line, ``CAS GC rebuild: the figures of the adopted fold seal were not compared with the rebuilt ones: the pool changed since that seal``.
  The cut differs when a table was created or drained since that seal, or when the rebuild counted a table at the end
  of its chain and that end is past the table's position in the seal.
- A figure that is unknown in the adopted seal is not compared. Without a fold seal in `gc/state` nothing is compared.

#### Upgrade {#pool-statistics-upgrade}

After an upgrade the figures are `NULL` until every server that can lead GC runs this version and one
`SYSTEM CAS GC REBUILD FORCE` has run; drain the candidates first, as [above](#pool-statistics-rebuild). This includes `CASPoolBlobsReferenced` and `CASPoolBlobReferences`. One round by an older leader writes a seal without the figures and makes them `NULL` again.

### Duration of the last round {#pool-statistics-duration}

| Metric | Counts | Written by | Absent when |
|---|---|---|---|
| `CASGCLastSuccessfulRoundDurationSeconds` | Duration of the last round this server led that ended `Ok` or `TooFewChanges` | This server | This server has not led such a round since it started |

A pool has no round duration: a follower cannot measure it. Read it on the server with `CASGCIsLeader` = 1.

### Wedged namespaces {#pool-statistics-wedged}

| Metric | Counts | Written by | Absent when |
|---|---|---|---|
| `CASNamespacesWedged` | Namespaces whose ref appends are stopped until an uncertain write resolves; `namespaces_wedged` in `system.cas_disks` | This server | The disk does not hold its pool, or its state could not be read on this collection tick |

### The last `fsck` {#pool-statistics-fsck}

The server that runs `SYSTEM CAS FSCK` keeps some numbers of the last scan in memory and shows them as metrics. Each
metric is `CASFsck` plus a field of the statement's result in PascalCase, with the word `gc` as `GC`; the fields are
described in [command output](/antalya/cas/operations/debugging#output-fsck). Only the fields below are metrics; the
rest of the result is in SQL only. The metrics are written by the server that ran the scan, are absent until it runs
one, and are lost at a restart. Other servers of the pool never have them. A scan that fails with an exception keeps
the previous numbers and raises `CASFsckRunsFailed`; a scan stopped by `KILL QUERY` or `max_execution_time` keeps them and raises nothing. A field that the scan did not measure has no metric.

| Metric | Field of the result |
|---|---|
| `CASFsckAgeSeconds` | Seconds since the scan finished |
| `CASFsckStatus` | `status` as a number: `Ok` = 1 or `Failed` = 5. `Skipped`, `Conflict` and `Deferred` do not occur. |
| `CASFsckIsPartial` | `is_partial` |
| `CASFsckBlobsMissing` | `blobs_missing` |
| `CASFsckManifestsMissingOrMismatched` | `manifests_missing_or_mismatched` |
| `CASFsckNamespacesChainBroken` | `namespaces_chain_broken` |
| `CASFsckGCRunsCorrupted` | `gc_runs_corrupted` |
| `CASFsckBlobsUnaccounted` | `blobs_unaccounted` |
| `CASFsckBlobsUnreferenced` | `blobs_unreferenced` |
| `CASFsckBlobsListedStoredBytes` | `blobs_listed_stored_bytes` |

### Reading the statistics {#pool-statistics-queries}

```sql
SELECT
    disk_name,
    statistics_generation,
    statistics_time,
    blobs_condemned,
    blobs_condemned_stored_bytes,
    blobs_condemned_oldest_age_rounds,
    blob_references / nullIf(blobs_referenced, 0) AS deduplication_by_count
FROM system.cas_gc;
```

`leader_server_root_id` names the leader's server root when the statistics were written by the leader this server
last read.

### Size, garbage and deduplication {#size-garbage-dedup}

Each question has a panel on the overview and GC dashboards of `utils/cas-monitoring` (SQL and Prometheus sets), a figure in `system.cas_gc` and a metric. The figures are as of the last adopted fold: compare `statistics_time` with `now` before you trust them. Unknown means `NULL` or no metric, and the panels then show "no value", never 0. Select one disk per pool.

| Question | Panel | Figure and metric | What to know |
|---|---|---|---|
| How many bytes does the pool hold? | `Live data`, `Pool bytes by class (stacked)` | `blobs_referenced_payload_bytes + blobs_referenced * blob_header_len`; `CASPoolBlobsReferencedPayloadBytes`, `CASPoolBlobsReferenced` | Approximate: the panels assume `blob_header_len` is 256, set by the hidden dashboard variable `header_len`. It counts a referenced blob whose body is missing. It leaves out garbage, manifests, ref logs and GC state. `SYSTEM CAS FSCK` measures the bucket |
| How much is garbage? | `Garbage %`, `Garbage`, `Garbage age` | `blobs_condemned_stored_bytes / (blobs_condemned_stored_bytes + live bytes)`; `CASPoolBlobsCondemnedStoredBytes` | A lower bound. Blobs that no part references but GC has not condemned yet, and blobs GC never accounted for, are not counted. The share rises when a large table is dropped and falls as GC deletes |
| How much does deduplication save? | `Refs/byte`, `Deduplication: referenced and stored payload bytes` | `blob_references_payload_bytes / blobs_referenced_payload_bytes`; the saving is their difference | Exact for the fold. It includes sharing between replicas of one table, so it is not the saving of content deduplication alone. Example: three replicas whose parts reference the same blobs give a ratio of 3, although no two parts hold the same content. Replicas whose merges differ, or that lag, share fewer blobs |
| How much is inline? | `Inline stock: bytes and files`, `Inline share of stored file bytes` | `inline_payload_bytes`, `inline_files`; `CASPoolInlinePayloadBytes`, `CASPoolInlineFiles` | A stock: what is held now. The tiles `Inline share of written bytes (1 h)` (Prometheus) and `Inline share of written bytes (range)` (SQL) are a write rate over a time range |
| How big are manifests? | `Manifests: count and mean size` | `manifests_owned_stored_bytes / manifests_owned`; `CASPoolManifestsOwnedStoredBytes`, `CASPoolManifestsOwned` | Exact for the fold. It counts the manifests of committed and unfinished parts. See [how ownership changes move the figures](#pool-statistics-bytes) |
| How fast is garbage reclaimed? | `Reclaimed bytes per second` | profile event `CASBlobsDeletedBytes` | Payload bytes, header not counted. `Garbage arrival (estimate)` adds the growth of the condemned bytes to it: it is an estimate |

All eight sums can be unknown, for example after an upgrade: the tile `Unknown sums` says which group, and [unknown sums](#pool-statistics-unknown-sums) says what to do.

One query for all of them. Replace `256` if the pool was created with another `blob_header_len`.

```sql
SELECT
    disk_name,
    statistics_time,
    blobs_referenced_payload_bytes + blobs_referenced * 256 AS live_stored_bytes,
    blobs_condemned_stored_bytes AS garbage_stored_bytes,
    garbage_stored_bytes / nullIf(garbage_stored_bytes + live_stored_bytes, 0) AS garbage_share,
    blob_references_payload_bytes / nullIf(blobs_referenced_payload_bytes, 0) AS deduplication_by_bytes,
    blob_references_payload_bytes - blobs_referenced_payload_bytes AS deduplication_saved_bytes,
    inline_files,
    inline_payload_bytes,
    manifests_owned,
    manifests_owned_stored_bytes / nullIf(manifests_owned, 0) AS mean_manifest_bytes
FROM system.cas_gc
WHERE statistics_generation IS NOT NULL;
```

The same in Prometheus, for the disk `cas` (use the names of the metrics from the table above, and add `and on (instance)` with the newest `CASPoolStatisticsGeneration` when servers lag, as the dashboards do):

```text
max(ClickHouseAsyncMetrics_CASPoolBlobsReferencedPayloadBytes_cas) + 256 * max(ClickHouseAsyncMetrics_CASPoolBlobsReferenced_cas)
max(ClickHouseAsyncMetrics_CASPoolBlobReferencesPayloadBytes_cas) / max(ClickHouseAsyncMetrics_CASPoolBlobsReferencedPayloadBytes_cas)
```

## Reading GC health from `cas_gc_log` {#gc-health}

Round statuses over the last day, per disk:

```sql
SELECT disk_name, status, count() AS rounds, avg(duration_microseconds) AS avg_microseconds
FROM system.cas_gc_log
WHERE event_type = 'RoundFinish' AND event_time > now() - INTERVAL 1 DAY
GROUP BY disk_name, status
ORDER BY disk_name, rounds DESC;
```

A steady stream of `Ok` and `TooFewChanges` rows is healthy; `TooFewChanges` means the round found too few changed
namespaces to fold and no deletion was due — a cheap round, not a stuck one (see
[the round](/antalya/cas/architecture/garbage-collection#the-round)). `NotLeader` rows are normal on followers, and
`Cancelled` rows are normal while GC stops. Investigate repeated `Failed` rows on the leader, or a `last_success_time`
in `system.cas_gc` older than your limit on all servers of the disk. `anomalies` in the `RoundFinish` row is worth a steady watch:
it is fold clamps surfaced and survived, so a non-zero value that persists across rounds is more interesting than
an isolated one.

A round that deletes nothing although rows are `pending` or `standing` is either carrying them (the next fold
decides), or has `is_deletion_suppressed = 1`. When its parent check failed, the `ReduceBlobReferences` row has `is_parent_unconfirmed = 1` in `phase_metrics`, the server
log has a WARNING with that name, and `CASGCFoldsSuppressed` counts the pass. The check does not fail the
round, but when `gc/state` moved or is absent the round's commit is refused with `ABORTED`.

A backlog that rounds carry without deleting shows in `blobs_pending_delete` of the `RoundFinish` row: the number
of `pending` and `standing` rows on file after the round. An equal value over many rounds can hide turnover: rows leave while others arrive. With
`blob_deletes_answered` at 0 in all of those rounds, no body delete was answered. Compare `blob_deletes_answered`,
`blob_delete_failures`, `is_deletion_suppressed` and `namespaces_held` of the same rounds, and look for replaced bodies and scheduling limits; a flat
`blobs_pending_delete` alone does not say which applies.

Page on no successful round across the pool for longer than your limit. Use repeated `Failed` rows for diagnosis. Do not alert on one `error_code`. A round that fails with a transient code again and again
still deserves attention: it keeps retrying, but the underlying condition (backend unavailability, a lost lease, a
competing leader) has not gone away. See [statuses](/operations/system-tables/cas_gc_log#statuses).

Each finished round also writes one `Information` line to the server log, for operators who have only
the text log:

```text
GC round finished: gc_round_number=42 status=Ok trigger=Scheduled duration_microseconds=815000 blobs_deleted=12 blobs_newly_condemned=30 error_code=0 keys_listed=1043
```

The line is written for every finished round except `NotLeader` and `TooFewChanges`: `Ok`, `Failed` and `Cancelled`,
scheduled, started by `SYSTEM CAS GC RUN`, or a rebuild. `RoundFinish` is the structured source. Every field except `keys_listed` is the column of the same name of
the `RoundFinish` row. `keys_listed` is the `ref_keys_listed` metric of the `PlanFold` row; `0` when the round ends
before that phase.

Which phase dominates round duration or the `LIST` budget:

```sql
SELECT phase,
       count() AS rows,
       quantile(0.99)(duration_microseconds) AS p99_microseconds,
       sum(ProfileEvents['S3ListObjects']) AS lists
FROM system.cas_gc_log
WHERE event_type = 'PhaseFinish' AND disk_name = 'cas'
GROUP BY phase
ORDER BY p99_microseconds DESC;
```

A slow round with a low used share, or a high wasted rate, of GC reads points at `cas_gc_io_concurrency` (`1` reads one request at a time) or at walks that stop early, so reads started ahead are dropped. The panels `GC read-ahead: used, inline, wasted per second` and `GC read-ahead: used share` on the GC dashboard show it; the SQL dashboard also has `GC read-ahead by family`, which names the family.

Whether this server leads GC and when its GC last succeeded, from the live GC state:

```sql
SELECT disk_name, state, is_leader, last_success_time,
       dateDiff('second', last_success_time, now()) AS last_success_age_seconds
FROM system.cas_gc
ORDER BY disk_name;
```

The backlog of blobs waiting for deletion is `blobs_pending_delete` of the latest committed round:

```sql
SELECT disk_name, event_time, blobs_pending_delete
FROM system.cas_gc_log
WHERE event_type = 'RoundFinish' AND gc_generation IS NOT NULL
ORDER BY event_time_microseconds DESC
LIMIT 5 BY disk_name;
```

Run it on the server that led the rounds, and compare several attempts.

A `blobs_pending_delete` that grows over rounds means GC does not keep up with reclaim. The backlog of the whole
pool, in blobs and bytes and with the age of its oldest candidate, is in the [pool statistics](#pool-statistics).
The scheduler columns of `system.cas_gc` describe this server only, so run it on each server to see the whole pool's view of itself.

`last_success_time` is `NULL`, and the asynchronous metric `CASGCLastSuccessAgeSeconds_<disk>` is
absent, until this server's GC completes its first round as leader. The age counts every round that
completed as leader, a `TooFewChanges` one included; a round that failed with an exception does not count.
A `TooFewChanges` round commits no fold, so a recent age does not prove that a fold was committed.

### Alerts on GC {#gc-alerts}

Prometheus names are built from the table of the metric. A profile event is `ClickHouseProfileEvents_<event>`, a
current metric `ClickHouseMetrics_<metric>`, an asynchronous metric `ClickHouseAsyncMetrics_<metric>`, and a
dimensional metric `ClickHouseDimensionalMetrics_<metric>`. A per-disk asynchronous metric carries the disk name as a
suffix: `ClickHouseAsyncMetrics_CASGCLastSuccessAgeSeconds_cas` for the disk `cas`. Every character outside
`[a-zA-Z0-9_:]` in the whole name becomes `_`, so the disk `my-disk` gives `..._my_disk`.

Ready-made rule files are in the source repository, in `utils/cas-monitoring/` (path from the repository root; the server packages do not install them). Its `README.md` explains how to install them: one for the server's own Prometheus endpoint, one for the Kubernetes operator's exporter, each with `promtool` tests. The examples below are rules from those files, without the `description` annotations. The file for the built-in endpoint selects every series of the metric. Its `CasServerDown` selects `up{job="clickhouse"}`: set the job name to that of your scrape job. If several pools share one Prometheus, add a label that selects exactly one pool (for example `job="cas-pool-a"`) to **every** selector of its rules: the metric names do not name the pool, so a stalled pool hides behind a healthy one. The operator file groups each pool rule by `namespace` and `chi`, so one copy judges every pool; only `CasGcSchedulerMissing` needs a selector there.

Scrape every 15 s and evaluate the rules every 15 s: the rule groups of the kit set `interval: 15s`, which overrides the global `evaluation_interval` (1m by default). With a 60 s scrape an `increase(...[1m])` window holds one sample, so `CasConnectFailures` cannot fire. With a 1m evaluation, consecutive one-minute windows can miss a burst between them. With a slower scrape the last-minute guard of `CasStoreErrorRatioHigh` can reset its `for`, and one failed sample can fire `CasWritesPaused` and `CasServerDown`, whose `for` is 30 s.

The Kubernetes operator's exporter reads `system.metrics`, `system.asynchronous_metrics`, `system.events` and `system.errors`. It does not export `system.dimensional_metrics` or histograms. `cas_requests_total` and latency percentiles are available only from the server's own Prometheus endpoint. The operator names series `chi_clickhouse_metric_<metric>` and `chi_clickhouse_event_<event>`; the rule file for the operator uses those names. Set `system_events_show_zero_values = 1` in the exporter user's profile: without it a zero event is not exported, and the `increase` rules miss the first burst after each server start.

In `/api/v1/alerts`, `activeAt` is when the condition began. The alert fires `for:` later, so `activeAt` is earlier than the firing time.

Evaluate `CasNoGcLeader` and `CasGcSuccessStale` over all servers of the pool, not per server. Only the leader's age stays small. A server that led
once keeps reporting an age that grows without bound after it loses leadership, and a follower that never led reports
none. A follower's own `CASGCLastSuccessAgeSeconds` growing is not a problem by itself.

| Rule | Fires when | `for` | Severity |
|---|---|---|---|
| `CasNoGcLeader` | No server leads GC | 3m | `page` |
| `CasGcSchedulerMissing` | No server reports a GC scheduler | 5m | `ticket` |
| `CasGcNoFirstSuccess` | A leader exists, but no server reports a good round | 10m | `warning` |
| `CasGcStopped` | GC is stopped on this server | 2m | `ticket` |
| `CasGcStoppedEverywhere` | GC is stopped on every reporting server | 1m | `page` |
| `CasGcSuccessStale` | The smallest age of the last good round is above 120 s | 0m | `warning` |

The expressions are in `utils/cas-monitoring/alerts/cas-alerts-prometheus.yml`.

- **`for:` of `CasNoGcLeader`.** Use 3 x `cas_gc_interval_sec` (3m at the default 60 s). After a leader stops, another server takes over only after two observations of the lease and the heartbeat, both frozen, at least one interval apart. A pool is normally without a leader for 1 to 2 minutes after a restart of the leader, and during the first interval after start. A pause of that length is harmless: garbage only waits.
- **Threshold of `CasGcSuccessStale`.** `120` is two default GC intervals. Derive it from `cas_gc_interval_sec`: a few intervals plus the longest healthy round duration you see in
  `CASGCLastSuccessfulRoundDurationSeconds`, with a margin for slow storage. A fixed value taken from an example
  detects a stopped GC late when the interval is short. A server can report leadership before its first successful round, so a recent age does not prove that the first round finished.
- **Scope.** `CasNoGcLeader`, `CasGcStopped` and `CasGcSuccessStale` have no `absent` branch. If every scrape is lost, they stay silent. These rules describe the servers that report: check the expected targets, `up` and the exporter first, because a server that does not report cannot show its own errors. If only the leader's scrape is lost, `CasNoGcLeader` fires after 3 minutes and `CasGcSuccessStale` can fire from a former leader's growing age. Alert on `up` separately and check it first; the files do this with `CasServerDown`.
- **Restarts.** After a restart of every server the age series is absent until the first good round, so `CasGcSuccessStale` stays silent. `CasGcNoFirstSuccess` covers it after 10 minutes.
- **Disabled GC.** If GC is disabled on every server (`cas_gc_enabled = false`), no server reports the metrics. An empty `sum`, `max` or `min` returns no series, so `CasNoGcLeader`, `CasGcStopped` and `CasGcSuccessStale` stay silent. For a pool that must run GC, `CasGcSchedulerMissing` fires when no scheduler series exists for 5 minutes, and `CasGcNoFirstSuccess` fires when a leader exists but no server reported a good round for 10 minutes. Scope both to the pool with a label, and remove them for a pool without GC.
- **`CasGcStoppedEverywhere`.** It takes `min` over the series it sees. A lost scrape of the only server that still runs GC can fire it. A server with GC disabled reports nothing, so the rule means every reporting server. A single-server pool fires both `CasGcStopped` and `CasGcStoppedEverywhere`. In the built-in endpoint file `min` spans every pool of the Prometheus: it stays silent while any pool runs GC, so scope it with a label. The operator file takes it per pool. Like `CasGcStopped`, it has no `absent` branch.
- **Several CAS disks.** The files hard-code one disk suffix, `_cas`. Copy once per disk, and rename the copies, only the rules whose metric name ends in the disk name: `CasWritesPaused`, `CasNoGcLeader`, `CasGcSchedulerMissing`, `CasGcNoFirstSuccess`, `CasGcStopped`, `CasGcStoppedEverywhere`, `CasGcSuccessStale`, `CasGcRoundSlow`, `CasGcRoundRunningTooLong`, `CasPoolMemberMissing`, the [pool-statistics rules](#pool-statistics-alerts), `CasFsckProblem`, `CasFsckIncomplete`, and the `CASNamespacesWedged` term of `CasRefAppendStuck`. Rules on profile events (`CASMountWritePauses`, `CASGCRoundsFailed`, `CASFsckRunsFailed`, `CASMountLeasesLost`), on `cas_requests_total` (it has no disk label) or on `up` are per server and sum over all disks: keep one copy.
- **Stopped GC.** `SYSTEM CAS GC STOP` clears `CASGCIsLeader`, so a stop on every server fires `CasNoGcLeader`. A
  stopped server reports `CASGCIsStopped` 1 and a follower reports 0, so `CasGcStopped` tells a stop from a pool whose
  leader is somewhere else. `SYSTEM CAS GC RUN` on a stopped server can still take the lease: `CASGCIsLeader` is then 1
  while `CASGCIsStopped` is 1, except during the manual round, when `CASGCIsStopped` reads 0. The flag stays 1 until the next round attempt on this server finds another leader, or until `STOP`; `START` alone does not refresh it. So a stopped server can hide a leaderless pool from `CasNoGcLeader`; `CasGcStopped` still fires.

### Alerts on pool statistics {#pool-statistics-alerts}

The rule files also have seven rules on the pool statistics. All have severity `ticket`. The thresholds of the garbage and backlog rules are starting values: tune them.

| Rule | Fires when | `for` |
|---|---|---|
| `CasPoolStatisticsMissing` | A server leads GC and no server shows pool statistics | 30m |
| `CasPoolBlobSumsUnknown` | The newest statistics are shown and a blob figure has no value | 1h |
| `CasPoolManifestSumsUnknown` | The same for a manifest figure | 1h |
| `CasNamespaceBacklogGrowing` | Over 50 dropped tables wait, and more than 10 minutes earlier | 15m |
| `CasNamespaceRemovalStuck` | A namespace has stayed `Removing` for at least 10 rounds without cleanup evidence | 15m |
| `CasGarbageShareHigh` | Garbage is over half of garbage plus live data and over 1 GiB | 6h |
| `CasOldestGarbageAgeHigh` | The oldest condemned blob without a confirmed deletion intent has waited over 120 rounds | 15m |

- `CasPoolStatisticsMissing` covers statistics absent on every server. A failed statistics step makes the GC leader log `CAS GC pool statistics: ... failed` and show no statistics, while the round still succeeds and the GC rules stay silent. A follower that keeps an older generation keeps the rule silent, so it does not prove that the leader publishes: compare `statistics_generation` across servers.
- `CasNamespaceBacklogGrowing` needs a count above its value 10 minutes earlier for 15 minutes, longer than the comparison. A bulk drop that GC works off stops growing within 10 minutes, so it stays silent. A count that stays high without growing does not fire it; a stuck row fires `CasNamespaceRemovalStuck`. See [the backlog grows](/antalya/cas/operations/troubleshooting#dropped-tables-growing).
- The unknown-sums rules wait an hour because the figures stay unknown after an upgrade until one `SYSTEM CAS GC REBUILD FORCE` has run. See [unknown sums](#pool-statistics-unknown-sums).
- `CasGarbageShareHigh` takes the blob header as `256`. Change it in the rule if the pool uses another `blob_header_len`.
- `CasOldestGarbageAgeHigh` counts rounds, so a longer `cas_gc_interval_sec` stretches the time. With the default `cas_gc_round_intent_create_budget` a blob gets its deletion intent in the round that condemns it. An intent create that GC cannot confirm (`CASGCIntentCreatesUnconfirmed`) leaves the blob a candidate, and a suppressed fold (`CASGCFoldsSuppressed`) holds the intent creates of older candidates. The dashboard tiles turn red at 120; the rule needs over 120 for 15 minutes.
- None of the rules fires on the age of the statistics alone: a quiet pool does not publish new ones. A stopped GC is covered by `CasGcStopped` and `CasGcStoppedEverywhere`.

### Alert on paused writes {#writes-paused-alert}

A disk that refuses writes is a per-server condition, so evaluate this rule per server. `CASDiskIsLive` is 0 in every
state except `Live`, including a lost pool identity, startup and shutdown. A read-only disk is `Live` and reads 1.

```yaml
- alert: CasWritesPaused
  expr: min by (instance) (ClickHouseAsyncMetrics_CASDiskIsLive_cas) == 0 or max by (instance) (ClickHouseAsyncMetrics_CASDiskWritesPaused_cas) == 1
  for: 30s
  labels:
    severity: page
  annotations:
    summary: "CAS disk cas refuses writes on {{ $labels.instance }}"
```

A short pause that ends in a successful renewal is normal after a store blip. Choose `for:` longer than the pauses you
tolerate. In a 100 s store outage the pause began 24 to 30 s after the outage and the rule fired about 60 s after it. The disk state is in `system.cas_disks`. This rule has no series when a server is down, a scrape fails or the server cannot read the disk state:
alert on `up` separately. It also misses a live read-only disk and a disk that is absent. For servers that must write, also check that
`ClickHouseAsyncMetrics_CASWriteAdmissionRemainingSeconds_cas` exists and is above 0 on every expected target, and confirm `is_read_only` in SQL.

A pause shorter than `for:` never fires this rule, yet `INSERT` queries fail with code 210 during it. Lowering `for:` would page on every store blip, so a second rule counts the pauses:

```yaml
- alert: CasWritesPausedRepeatedly
  expr: sum by (instance) (increase(ClickHouseProfileEvents_CASMountWritePauses[10m])) >= 3
  for: 0m
  labels:
    severity: warning
```

It fires when `CASMountWritePauses` grows by 3 in 10 minutes, and clears once fewer than 3 counts remain in the window. The counter grows once per lease deadline that writes were seen paused under, so one long pause can count several times, and a pause that ends between two observations is not counted. The rule does not measure how long a pause lasts. Repeated short pauses can also fire `CasRequestGaveUp` or `CasServerRootCasErrors`.

GC rows in `system.cas_log` carry the candidate `gc_round_number`. A round attempt can write rows and then fail
to commit, and a later successful attempt can use the same number. Filtering by `gc_round_number` admits rows of both
attempts; join on `gc_round_attempt_id` with the `RoundFinish` row of `system.cas_gc_log` where `gc_generation` is set
to keep only the attempt that committed.
