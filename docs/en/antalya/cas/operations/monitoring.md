---
description: 'The three content-addressed system tables, a key-metrics table with healthy ranges, and queries for reading GC health from cas_gc_log.'
sidebar_label: 'Monitoring'
sidebar_position: 2
slug: /antalya/cas/operations/monitoring
title: 'CAS Operations — Monitoring'
doc_type: 'guide'
---

# Operations — monitoring {#monitoring}

Content-addressed (`CAS`) storage exposes three system tables and a family of `CAS`-prefixed
`ProfileEvents`. This page is the entry point for day-to-day health checks; see
[debugging](/antalya/cas/operations/debugging) for incident-time tooling and
[troubleshooting](/antalya/cas/operations/troubleshooting) for symptom-driven diagnosis.

## The system tables {#system-tables}

| Table | Grain | Use it for |
|---|---|---|
| [`system.cas_pool_members`](/operations/system-tables/cas_pool_members) | One row per mount slot in the pool, read live from the store on every query | Who is in the pool right now and the lease and epoch state of each slot |
| [`system.cas_disks`](/operations/system-tables/cas_disks) | One row per CAS disk of this server, from memory | The local state of each disk: mounted or not, lease, write pauses |
| [`system.cas_gc`](/operations/system-tables/cas_gc) | One row per CAS disk of this server, from memory | Whether this server leads GC, when GC last succeeded, the round in flight |
| [`system.cas_gc_log`](/operations/system-tables/cas_gc_log) | One `Start`/`Finish` row per GC round, plus one `Phase` row per phase reached | GC round outcomes, duration, and where a round's `LIST`/`GET`/`PUT`/`DELETE` budget went |
| [`system.cas_log`](/operations/system-tables/cas_log) | One row per writer/GC decision (blob puts, dedup adoptions, retire decisions, dangling-access findings) | Fine-grained forensics for one part, one blob hash, or one round |

`system.cas_pool_members`, `system.cas_disks` and `system.cas_gc` have no persisted backing log. Only
`system.cas_pool_members` sends requests to the store, and an unreachable pool fails the query unless a filter on `disk_name`
alone leaves it out. `system.cas_gc_log` and `system.cas_log` are ordinary `system.*_log` tables and follow the
usual flush/retention settings.

Rows emitted before a log starts wait in the log's queue. When the log starts, they enter its normal flush
cycle and are written at the next flush: after `flush_interval_milliseconds`, at the size threshold, or on
`SYSTEM FLUSH LOGS`. The queue takes its settings from the log's config section when it is first created, and keeps
them until restart. A CAS disk creates it, or the log itself if no disk did. The queue holds at most `max_size_rows` rows. Rows above that are dropped and their number is
written to the server log when the queue is next drained, so not at all if the log never starts. A server whose
system logs never start keeps the rows in memory until it exits and never writes them. `clickhouse-disks` and
`clickhouse-local` keep no rows emitted before their logs start.

## Key metrics {#key-metrics}

Every `CAS`-related profile event carries a `CAS` or `CASGC` prefix. This table is a curated
subset for a first health pass. The full list of Antalya-only profile events and metrics, including
every `CAS*` name, is on [Antalya profile events and metrics](/antalya/metrics-and-events).

| Metric | Healthy range | A spike or nonzero means |
|---|---|---|
| `CASBlobCompareSwapConflict` | Near zero relative to `CASBlobCompareSwap` | Concurrent-update contention on blob metadata |
| `CASBlobHead` / `CASBlobHeadMiss` | Aggregate present/missing outcomes for every successful backend `HEAD` under `/blobs/`, across writer, `GC`, validation, and other callers | Global totals do not by themselves measure the one-`HEAD` writer budget or diagnose retries; attribute by query and path before drawing either conclusion |
| `CASBlobBodyPutAvoided` | Safe writer observations increment it when a physical body publication is avoided | Compare with query-attributed writer materialization tasks; the aggregate HEAD counters include unrelated callers |
| `CASRefAppendWedged` | Zero | A ref-log append lane exhausted its retries after an uncertain `PUT`; ref-log progress on that namespace may be stalled |
| `CASRefNeedsRecovery` | Zero | A ref-append lane could not install a known-durable transaction and now refuses writes, snapshots, and confirmation until durable replay completes |
| `CASRefAppendSealRejected` | Occasional (a deposed writer losing a race is the protocol working); sustained growth is not | A writer met a successor's tombstone in the slot it needed and was rejected; a lane that keeps counting is a writer that lost its mount and does not yet know it |
| `CASRefRecoveryEpochSealed` | Follows unclean restarts | Recovery wrote a tombstone because the last epoch that wrote to the namespace may have ended without a clean farewell. After a clean farewell the first append of the new epoch writes the tombstone instead |
| `CASRefAppendTombstoneWritten` | Follows epoch changes of namespaces that are written | An append lane wrote the tombstone that closes the previous epoch of a namespace before its first record in this epoch |
| `CASRefCheckpointStamped` | About one per namespace written after an upgrade, then zero | Recovery or an append lane replaced a generation 1 or 2 `_ckpt` with its generation 3 form |
| `CASRefCheckpointNotAdvanced` | Zero | A snapshot was published but its `_ckpt` could not be advanced (fenced out, refused, contended or failed); recovery keeps replaying from an older base. Ref-log appends never write `_ckpt` |
| `CASGCHeartbeatFenceOuts` | Zero on a healthy pool | GC fenced an expired mount; check `system.cas_mounts` for a member that should have cleanly unmounted |
| `CASGCUnmatchedRemoveDeltas` | Occasional (benign per-key no-op by design) | A persistent nonzero rate means removal deltas are reaching the reducer without their matching activation — a correctness signal worth a look, not an automatic false deletion |
| `CASGCIntentUnconfirmedCarry` | Zero | A deletion-intent create did not confirm (a refused or unanswered request, or other bytes at the intent key); the blob stays a `candidate` and its deletion is postponed. Sustained growth means object-storage errors, or a bucket policy that refuses `PUT` on `blob-intents/` |
| `CASGCIntentTokenRejected` | Zero | `GC` observed a body whose token names no incarnation, so no intent can be keyed by it; such a body is never deleted. Check the store's `ETag` form |
| `CASBlobReuseTokenRejected` | Zero | A writer found a body whose token names no incarnation and uploaded it again instead of reusing it |
| `CASBlobReuseIntentPresent` | Follows how often condemned content is written again | A writer found a deletion intent over the body and published a fresh body. Intents left over live bodies after a blob was referenced again also count here, once per next writer |
| `CASBlobIntentGet` / `CASBlobIntentPut` / `CASBlobIntentDelete` / `CASBlobIntentList` | `Get` follows blob reuse; `Put`, `Delete` and `List` follow `GC` rounds | Requests on `blob-intents/`. They are not counted in the `CASBlob*` request counters |
| `CASGCIntentAdopted` | Follows `CASGCIntentLeftOnSpare`; large after `SYSTEM CAS GC REBUILD` | The sweep gave a row to an intent that had none: an intent left on a spared blob, one whose leader died before its commit, or, after a rebuild, every intent of the pool |
| `CASGCIntentStandingAnomaly` | Zero | A `standing` row, whose body `GC` had deleted, saw its own token at the key again. The row is carried and nothing is deleted; the log names the first blob |
| `CASGCUndecodableBlobBody` | Zero | A body at a blob key is shorter than the pool's blob envelope. `GC` records nothing for it and deletes nothing; the key is in the log and in a `corrupt_decode` event (see [a body `GC` cannot decode](/antalya/cas/architecture/garbage-collection#undecodable-body)) |
| `CASGCIntentLeftOnSpare` | Follows how often condemned blobs are referenced again | A row dropped because a reference returned; its intent stays until the blob is unreferenced again |
| `CASGCIntentDeletedOnSpare` | Follows how often condemned content is written again and then referenced | A row dropped because a reference returned, whose body a writer had already replaced; the intent of the replaced body was deleted. Included in `CASGCIntentDeleted` |
| `CASBlobPublishDigestMismatch` | Zero | A streamed publication was refused because the payload did not hash to the blob's key: a corrupted or changed source |
| `CASRefRollbackBestEffortDropFailed` | Zero | A rollback cleanup drop hit a backend failure; refs may remain live and GC may be delayed on that namespace |

`CASRefCheckpointPublished` and `CASRefCheckpointIdenticalSkip` count `_ckpt` writes by snapshot
publication only.

### Mount renewal and remount counters {#mount-renewal-remount-counters}

These counters separate physical renewal work, logical renewal outcomes, and whole-chain remount
attempts. They are process-global counters, not tagged metrics; compare deltas over the incident
window and correlate them with the `server_root_id` in `system.cas_log`.

| Metric | Counting dimension | Interpretation |
|---|---|---|
| `CASMountRenewalAttempts` | One per physical conditional renewal `PUT` sent | Physical object-store load; one logical renewal can contribute several |
| `CASMountRenewalRetries` | One per physical renewal `PUT` after the first in the same logical renewal | Positive growth shows in-period retry, not a later cadence beat |
| `CASMountRenewalResolved` | One per logical renewal proved committed by an exact resolving `GET` | A response was ambiguous, but exact bytes and `write_attempt_id` proved the write |
| `CASMountRenewalRecovered` | One per logical renewal committed after a retry or exact resolving `GET` | Recovered object-store blips that retained the existing mount incarnation |
| `CASMountRenewalDeadlineExceeded` | One per bounded logical renewal (startup or remount re-anchor, or a decommission's background renewal) stopped by the external lease-safety deadline | Growth means a bounded renewal found too little confirmed lease left; a mount's own background renewal never counts here |
| `CASRemountAttempts` | One per invocation of the existing whole-chain remount attempt | Includes both successful and failed attempts |
| `CASRemountSucceeded` | One per whole-chain attempt that restored `Live` under a fresh writer epoch | Must be a subset of `CASRemountAttempts` |
| `CASRemountFailed` | One per whole-chain attempt that returned without restoring `Live` | Includes a named step exception or a step that returned transiently |

`CASMountLeaseLost` complements those eight counters. It increments exactly once per operational
`Live -> TransientNotLive` recovery generation: either the initiating external loss or the first
ordinary terminal renewal consumer owns it. A parked terminal result and shutdown do not duplicate
the count.

To inspect the current cumulative values, including counters that have never incremented:

```sql
SELECT event, value
FROM system.events
WHERE event IN (
    'CASMountRenewalAttempts', 'CASMountRenewalRetries', 'CASMountRenewalResolved',
    'CASMountRenewalRecovered', 'CASMountRenewalDeadlineExceeded', 'CASMountLeaseLost',
    'CASRemountAttempts', 'CASRemountSucceeded', 'CASRemountFailed')
SETTINGS system_events_show_zero_values = 1;
```

`system.cas_log` records only nontrivial logical renewals. A `watermark_renew` row has outcome
`recovered` or `failed` — there is no per-attempt `retrying` row; the terminal event is the whole
story — with detail keys `server_root_id`, `writer_epoch`, `seq`, a shortened `write_attempt_id`,
`attempts_sent`, `elapsed_ms`, `remaining_confirmed_budget_ms`, and `classification`. The older
`unresolved_reason`, `deadline_source`, and `stop_cause` keys no longer exist; `classification`
carries what they used to say between them (see [debugging](/antalya/cas/operations/debugging#trace-renewal-remount)
for the full value list). Ordinary first-attempt
success produces no row. Every `mount_remount` attempt produces one final row with outcome `ok` or
`failed` and details `attempt_no`, `step`, `server_root_id`, optional `writer_epoch`, and optional
`error`.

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

## Disk metrics {#disk-metrics}

Asynchronous metrics `<metric>_<disk>` of a CAS disk. `<disk>` is the CAS disk: a cache disk over it gets no metrics of its own.

After `SYSTEM CAS FORGET`, a shutdown, or an identity loss or replacement of the pool, the disk no longer holds its pool. The `CASGCLastSuccessfulRoundDurationSeconds`, `CASNamespacesWedged` and `CASFsck*` metrics of the disk then disappear at the next asynchronous metrics update. On a remounted pool, `CASNamespacesWedged` returns at mount; `CASGCLastSuccessfulRoundDurationSeconds` returns after this server leads an attempt that ends `Ok` or `TooFewChanges`; `CASFsck*` return after the next `SYSTEM CAS FSCK`.

### Duration of the last round {#disk-metrics-duration}

| Metric | Counts | Written by | Absent when |
|---|---|---|---|
| `CASGCLastSuccessfulRoundDurationSeconds` | Duration of the last round this server led that ended `Ok` or `TooFewChanges` | This server | This server has not led such a round since it started |

A pool has no round duration: a follower cannot measure it. Read it on the server with `CASGCIsLeader` = 1.

### Wedged namespaces {#disk-metrics-wedged}

| Metric | Counts | Written by | Absent when |
|---|---|---|---|
| `CASNamespacesWedged` | Namespaces whose ref appends are stopped until an uncertain write resolves; `namespaces_wedged` in `system.cas_disks` | This server | The disk does not hold its pool |

### The last `fsck` {#disk-metrics-fsck}

The server that runs `SYSTEM CAS FSCK` keeps some numbers of the last scan in memory and shows them as metrics. Each
metric is `CASFsck` plus a field of the statement's result in PascalCase, with the word `gc` as `GC`; the fields are
described in [command output](/antalya/cas/operations/debugging#output-fsck). Only the fields below are metrics; the
rest of the result is in SQL only. The metrics are written by the server that ran the scan, are absent until it runs
one, and are lost at a restart. Other servers of the pool never have them. A scan that fails with an exception keeps
the previous numbers and raises `CASFsckRunsFailed`; a scan stopped by `KILL QUERY` or `max_execution_time` keeps them and raises nothing. A field that the scan did not measure has no metric.

| Metric | Field of the result |
|---|---|
| `CASFsckAgeSeconds` | Seconds since the scan finished |
| `CASFsckStatus` | `status` as its `Enum8` number: `Ok` = 1 or `Failed` = 5. `Skipped`, `Conflict` and `Deferred` do not occur. |
| `CASFsckIsPartial` | `is_partial` |
| `CASFsckBlobsMissing` | `blobs_missing` |
| `CASFsckManifestsMissingOrMismatched` | `manifests_missing_or_mismatched` |
| `CASFsckNamespacesChainBroken` | `namespaces_chain_broken` |
| `CASFsckGCRunsCorrupted` | `gc_runs_corrupted` |
| `CASFsckBlobsUnaccounted` | `blobs_unaccounted` |
| `CASFsckBlobsUnreferenced` | `blobs_unreferenced` |
| `CASFsckBlobsListedStoredBytes` | `blobs_listed_stored_bytes` |

## Reading GC health from cas_gc_log {#gc-health}

Round outcomes over the last day, per disk:

```sql
SELECT disk_name, outcome, count() AS rounds, avg(duration_ms) AS avg_ms
FROM system.cas_gc_log
WHERE event_type = 'Finish' AND event_time > now() - INTERVAL 1 DAY
GROUP BY disk_name, outcome
ORDER BY disk_name, rounds DESC;
```

A steady stream of `Success` and `Deferred` rows is healthy; `Deferred` means the round found no
changed shard needing a fold and no deletion was due — a cheap round, not a stuck one (see
[the round](/antalya/cas/architecture/garbage-collection#the-round)). Recurring `Error` rows, or
`NotALeader` outcomes for the disk's own scheduler, warrant investigation. `anomalies` in the
`Finish` row is worth a steady watch: it is fold clamps surfaced and survived, so a non-zero value
that persists across rounds is more interesting than an isolated one.

A round that deletes nothing although rows are `pending` or `standing` may be suppressed because its parent
check failed: the `fold_reduce` row of the round has `parent_unconfirmed = 1` in `phase_metrics`, the server log has
a WARNING with that name, and `CASGCClampSuppressedPasses` counts the pass. The check does not fail the round, but
when `gc/state` moved or is absent the round's commit is refused with `ABORTED`.

A backlog that rounds carry without deleting shows in `pending_rows` of the `fold_reduce` row: the number of
`pending` and `standing` rows on file after the round. A value that stays the same over many rounds, with the
`bodies_deleted` metric of the `pending_deletes` row at 0, means the rows are carried, not reclaimed.

A dashboard alert that filters on `outcome = 'Error'` alone misses `Aborted` and `Stopped` rows too
— see the [`outcome` column](/operations/system-tables/cas_gc_log#columns) for what each one means.
A round that is recurring `Aborted` rather than `Error` still deserves attention: it keeps retrying,
but the underlying transient condition (backend unavailability, a lost lease, a competing leader)
has not gone away.

Each finished round also writes one `Information` line to the server log, for operators who have only
the text log:

```text
GC round finished: round=42 outcome=Success trigger=Scheduled duration_ms=815 deleted=12 condemned=30 error_code=0 keys_listed=1043
```

The line is written for the outcomes `Success`, `Aborted`, `Error` and `Stopped`, for scheduled rounds and
for `SYSTEM CAS GC RUN`. A round that ends as `NotALeader` or `Deferred` writes no `Information` line.

| Field | `system.cas_gc_log` column of the `Finish` row |
|---|---|
| `round` | `round` |
| `outcome` | `outcome` |
| `trigger` | `trigger` |
| `duration_ms` | `duration_ms` |
| `deleted` | `objects_deleted` |
| `condemned` | `entries_condemned` |
| `error_code` | `error_code` |
| `keys_listed` | none: the `ref_keys_listed` metric of the `defer_decision` phase row; `0` when the round ends before that phase |

Which phase dominates round duration or the `LIST` budget — reproduced from the
[per-phase rows](/operations/system-tables/cas_gc_log#per-phase-rows) reference:

```sql
SELECT phase,
       count() AS rounds,
       quantile(0.99)(phase_duration_microseconds) AS p99_microseconds,
       sum(ProfileEvents['S3ListObjects']) AS lists
FROM system.cas_gc_log
WHERE event_type = 'Phase' AND disk_name = 'cas'
GROUP BY phase
ORDER BY p99_microseconds DESC;
```

Pending-reclaim backlog and time since a disk's GC last led, from the live mount view:

```sql
SELECT disk, server_root_id, is_leader, pending_reclaim, last_success_age_seconds, wedged_namespace_count
FROM system.cas_mounts
WHERE is_leader IS NOT NULL
ORDER BY disk, server_root_id;
```

`is_leader`, `pending_reclaim`, `last_success_age_seconds`, and `wedged_namespace_count` are
process-local — `NULL` on every row describing a peer's mount — so this query is only informative
run against the node whose GC leadership you are checking; run it on each node to see the whole
pool's view of itself.

`last_success_age_seconds` is `NULL`, and the asynchronous metric `CASGCLastSuccessAgeSeconds_<disk>` is
absent, until this server's GC completes its first round as leader. The age counts every round that
completed as leader, a `Deferred` one included; a round that failed with an exception does not count.
A threshold rule on the age alone reads the missing state as healthy, so alert on the absence of a
recent age across all servers of the disk:

```yaml
- alert: CasGcStale
  # <disk> is the disk name with every character outside [a-zA-Z0-9_:] replaced by "_".
  expr: absent(ClickHouseAsyncMetrics_CASGCLastSuccessAgeSeconds_<disk> < 2400)
  for: 5m
```

The rule fires when no server of the disk reports an age below 2400 s. Evaluate it over all servers of
the disk, not per server: a server that led once keeps reporting an age that grows without bound after
it loses leadership, so a per-server rule fires on every former leader. After a restart of every
server the expression is true until the first round completes, because no server reports the metric
before that; the alert fires only if that takes longer than 5 minutes.
Do not deploy it for a disk whose GC is disabled on every server (`cas_gc_enabled = false`): no server
ever reports the metric, so the rule fires forever. Treat 2400 s as an example. Set the
threshold above the configured `cas_gc_interval_sec` plus the longest healthy full-round duration you expect, with a
margin for slow storage. The 30-minute deadline only decides whether the second pass of the intake starts another record.

Fold begin and end events in `system.cas_log` carry the candidate round number. A fold can emit begin alone,
or both events, before its commit fails. A later successful attempt can use the same number. Filtering `Finish` to
`Success` still admits events from both attempts. `round_id` correlates rows within `system.cas_gc_log` only.
