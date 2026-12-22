---
description: 'System table showing what the garbage collector of every content-addressed (CAS) disk does now.'
sidebar_label: 'cas_gc'
sidebar_position: 29
slug: /operations/system-tables/cas_gc
title: 'system.cas_gc'
doc_type: 'reference'
---

## Description {#description}

The `system.cas_gc` table has one row per content-addressed (CAS) disk of the server, also when GC on that disk is
idle, stopped, disabled or led by another server. A row is a copy of this server's GC scheduler state for the disk.
Reading the table sends no request to the store and does not wait for a running round. The statistics columns are the same on every server of the pool, apart from a delay of one GC tick. While this server cannot read the statistics the leader wrote, it keeps showing the values it read last. See
[Live values](#live-values) for what the values of a running round mean.
A cache disk over a CAS disk has no row of its own: its pool shows under the CAS disk's name.

The finished rounds are in [`system.cas_gc_log`](/operations/system-tables/cas_gc_log).

Zero counts and false flags are valid measured values. NULL means no value is available for this row, including unmeasured, unknown, or inapplicable values. Non-nullable coordinates may use documented zero or empty sentinels. Partial-scan counts may be lower bounds.

## Columns {#columns}

- `disk_name` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — Content-addressed disk.
- `server_root_id` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — This server's root on the disk's pool. Empty when `state` is `Disabled`. To join with [`system.cas_pool_members`](/operations/system-tables/cas_pool_members), use `disk_name` and `server_root_id`.
- `gc_id` ([String](/sql-reference/data-types/string)) — Id of this server's GC scheduler for the disk, as in `system.cas_gc_log`. Empty when `state` is `Disabled`.
- `state` ([Enum8](/sql-reference/data-types/enum)) — The first value that applies:
  - `Disabled` — the disk has no GC scheduler: GC is disabled, the disk is read-only, its pool is not mounted, or `SYSTEM CAS FORGET` ran on this server.
  - `Running` — a round runs on this server now, scheduled or started by `SYSTEM CAS GC RUN`.
  - `Stopped` — the scheduler is stopped by `SYSTEM CAS GC STOP`, or it stopped by itself because the pool was replaced, lost its identity or is being forgotten.
  - `Idle` — this server leads GC on the pool and waits for its next round.
  - `Follower` — another server leads GC, or this server has not run a round yet.
- `gc_stopped_since` ([Nullable(DateTime)](/sql-reference/data-types/nullable)) — When the scheduler of this server stopped: `SYSTEM CAS GC STOP`, or the loop exiting by itself. A second stop keeps the first time. `NULL` unless `state` is `Stopped`, and for a scheduler that was never started. Kept in memory only, so a server restart clears it.
- `is_leader` ([UInt8](/sql-reference/data-types/int-uint)) — `1` if the scheduler of this server believes it leads GC: it is set when a round takes the lease; cleared on stop, by a round that ends without the lease, and by a scheduled round that fails for a non-transient reason. A failed manual round leaves it unchanged. A hint of this server only; confirm the owner with `leader_gc_id` on other members.
- `last_tick_time` ([Nullable(DateTime)](/sql-reference/data-types/nullable)) — Last tick of the scheduler. A round started by `SYSTEM CAS GC RUN` is not a tick.
- `next_tick_time` ([Nullable(DateTime)](/sql-reference/data-types/nullable)) — When the scheduler ticks next. `NULL` when it is stopped and while a round attempt runs.
- `leader_gc_id` ([String](/sql-reference/data-types/string)) — The GC lease owner this server last read. Empty before its first round attempt.
- `leader_server_root_id` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — Server root of the GC lease owner, when the pool statistics this server shows were written by that owner. Empty otherwise.
- `leader_last_progress_time` ([Nullable(DateTime)](/sql-reference/data-types/nullable)) — When this server last saw the lease owner renew its lease, or advance the heartbeat under its own id. `NULL` until this server read the same owner twice, and again after the owner changed.
- `gc_round_attempt_id` ([String](/sql-reference/data-types/string)) — Id of the round attempt in flight, as in `system.cas_gc_log`. Empty unless `state` is `Running`.
- `gc_round_number` ([Nullable(UInt64)](/sql-reference/data-types/nullable)) — The round number the attempt works toward. `NULL` until the attempt knows it, and unless `Running`. A folding round knows it when its `AcquireLease` phase ends; a rebuild, during its `ReplayOwners` phase, after reading the owners.
- `trigger` ([LowCardinality(Nullable(String))](/sql-reference/data-types/lowcardinality)) — `Scheduled`, `Manual` or `Rebuild` for the attempt in flight. `NULL` unless `state` is `Running`.
- `query_id` ([String](/sql-reference/data-types/string)) — Query that runs a manual round.
- `round_start_time` ([Nullable(DateTime64(6))](/sql-reference/data-types/nullable)) — Start of the attempt in flight.
- `round_elapsed_microseconds` ([Nullable(UInt64)](/sql-reference/data-types/nullable)) — Time since the attempt started, at the time of the query.
- `phase_number` ([UInt8](/sql-reference/data-types/int-uint)) — Place of the running phase in the phase list of its round kind, from `1`. A folding round and the rebuild have different lists, so the same `phase` can have different numbers. `0` unless a phase runs.
- `phases_in_round` ([UInt8](/sql-reference/data-types/int-uint)) — Phases in the phase list of the round kind in flight. An upper bound: a round can end before its last phase. `0` unless `state` is `Running`.
- `phase` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — The GC phase running now, named as in `system.cas_gc_log`. Empty between phases.
- `phase_elapsed_microseconds` ([Nullable(UInt64)](/sql-reference/data-types/nullable)) — Time since the phase started, at the time of the query.
- `phase_work_done` ([Nullable(UInt64)](/sql-reference/data-types/nullable)) — Units of work the phase finished. `NULL` for a phase that reports no progress, and until the phase first reports. See [Progress by phase](#progress-by-phase).
- `phase_work_total` ([Nullable(UInt64)](/sql-reference/data-types/nullable)) — Units of work the phase has. `NULL` when the phase does not know it in advance; `0` when it has nothing to do.
- `phase_metrics` ([Map(LowCardinality(String), UInt64)](/sql-reference/data-types/map)) — Counts of the phase that move while it runs. Each is a key of the phase's row in `system.cas_gc_log`.
- `ProfileEvents` ([Map(LowCardinality(String), UInt64)](/sql-reference/data-types/map)) — Counters of the attempt in flight so far, including its I/O workers. For a manual round, without what its query counted before the round. Empty unless `state` is `Running`.
- `last_round_status` ([LowCardinality(Nullable(String))](/sql-reference/data-types/lowcardinality)) — `status` of the `RoundFinish` row of the last finished attempt on this server: `Ok`, `NotLeader`, `TooFewChanges`, `Failed` or `Cancelled`, as described in [statuses](/operations/system-tables/cas_gc_log#statuses). `NULL` before one.
- `last_round_end_time` ([Nullable(DateTime)](/sql-reference/data-types/nullable)) — End of the last finished attempt.
- `last_round_duration_microseconds` ([Nullable(UInt64)](/sql-reference/data-types/nullable)) — Duration of the last finished attempt.
- `last_error_code` ([Int32](/sql-reference/data-types/int-uint)) — Exception code of the last finished attempt when it was `Failed` or `Cancelled`. `0` otherwise, and for a refusal that did not throw.
- `last_error` ([String](/sql-reference/data-types/string)) — `error` of the last finished attempt, as in `system.cas_gc_log`: the exception message, or the refusal of a rebuild.
- `last_success_time` ([Nullable(DateTime)](/sql-reference/data-types/nullable)) — End of the last attempt that led a round: `Ok` or `TooFewChanges`.
- `too_few_changes_rounds` ([UInt64](/sql-reference/data-types/int-uint)) — Consecutive finished attempts that ended `TooFewChanges`.
- `statistics_generation` ([Nullable(UInt64)](/sql-reference/data-types/nullable)) — GC generation of the pool statistics this server shows. `NULL` while it shows none.
- `statistics_time` ([Nullable(DateTime)](/sql-reference/data-types/nullable)) — When the GC leader wrote those statistics. `NULL` while this server shows none. While GC is stopped on every server, the statistics do not advance, and `blobs_condemned` does not show the garbage that piles up. Measure it with `SYSTEM CAS FSCK`.
- `namespaces_live`, `namespaces_creating`, `namespaces_removing`, `namespaces_stuck_removing`, `namespaces_removing_oldest_age_rounds`, `namespaces_held`, `server_roots_live`, `server_roots_fenced`, `ref_log_objects`, `blobs_condemned`, `blobs_condemned_stored_bytes`, `blobs_condemned_oldest_age_rounds`, `blobs_referenced`, `blob_references`, `blobs_referenced_payload_bytes`, `blob_references_payload_bytes`, `manifests_owned`, `manifests_owned_stored_bytes`, `inline_files`, `inline_payload_bytes` ([Nullable(UInt64)](/sql-reference/data-types/nullable)) — Figures of the pool statistics at the last adopted GC fold: counts, and bytes for `blobs_condemned_stored_bytes`, `blobs_referenced_payload_bytes`, `blob_references_payload_bytes`, `manifests_owned_stored_bytes` and `inline_payload_bytes`. `NULL` while this server shows no statistics (also for a disk whose pool was forgotten or replaced, which keeps its row), and for a figure that is unknown, never `0`. The eight figures from `blobs_referenced` to `inline_payload_bytes` are unknown until a rebuild after an upgrade, and after some folds; see [unknown sums](/antalya/cas/operations/monitoring#pool-statistics-unknown-sums). `blobs_condemned_oldest_age_rounds` is the number of GC rounds since the oldest candidate was condemned, counted at the round of the statistics; it is `NULL` when there is no candidate. `namespaces_removing_oldest_age_rounds` is the number of GC rounds since the oldest namespace in state `Removing` (a dropped table that GC has not dismantled) was dropped, counted at the round of the statistics; it is `NULL` when no namespace is `Removing`, and when the drop round of one of them is unknown. `blobs_condemned` also counts rows whose body GC already deleted and whose deletion intent waits for the next fold; `blobs_condemned_stored_bytes` does not. A count with `0` bytes means the bodies are gone, so "N blobs, 0 bytes" is normal. Such rows can stay for more than one round, for example while deletion is suppressed. The same counts are the asynchronous metrics described in [pool statistics](/antalya/cas/operations/monitoring#pool-statistics).

## Live values {#live-values}

A row is a copy of the scheduler's state at the time of the query.

- `phase_work_done`, `phase_work_total` and `phase_metrics` are as of the phase's last update. A phase updates them after a
  request to the store, or once per batch of steps that need no request. A phase waiting for a slow request shows
  the values from before it.
- A count that a phase knows only at its end is not shown here. It is in the phase's row of `system.cas_gc_log`.
- `phase_work_done` never decreases while one phase runs. At the start of a phase all three are empty.
- `round_elapsed_microseconds` and `phase_elapsed_microseconds` are computed at the time of the query.
- `ProfileEvents` is read from the attempt's counters at the time of the query, so it can be ahead of
  `phase_metrics`.

## States {#states}

| `state` | Meaning | `gc_round_attempt_id` | `next_tick_time` |
|---|---|---|---|
| `Running` | A round attempt runs on this server: a scheduler tick, `SYSTEM CAS GC RUN`, or the rebuild `SYSTEM CAS GC REBUILD` queued. | set | `NULL` |
| `Idle` | This server leads GC and waits for its next tick. | empty | set |
| `Follower` | Another server leads GC, or this server has not led a round yet. | empty | set |
| `Stopped` | `SYSTEM CAS GC STOP`, or the scheduler stopped by itself because the pool was replaced, lost its identity or is being forgotten. | empty | `NULL` |
| `Disabled` | The disk has no GC scheduler, also after `SYSTEM CAS FORGET` on this server. | empty | `NULL` |

A round started by `SYSTEM CAS GC RUN` on a stopped scheduler shows `Running` while it runs, then `Stopped`.

## Progress by phase {#progress-by-phase}

Phases not listed here report no progress: `AcquireLease`, `ReconcileNamespaceCatalog`, `CheckMountLeases`,
`LoadParentRuns`, `GroupRefObjects`, `LoadFoldState`, `ListDeletionIntents`, `WriteFoldSeal`, `WritePoolStatistics`.

| `phase` | `phase_work_done` | `phase_work_total` | `phase_metrics` |
|---|---|---|---|
| `PlanFold` | pages of the ref listing walked | `NULL` | `ref_keys_listed` |
| `ReadRefChanges` | namespaces with nothing left to read | namespaces the intake walks | `ref_logs_applied` |
| `ReduceBlobReferences` | shards finished | `gc_shards` | none |
| `ReplayOwners` | namespace lives replayed | namespace lives to replay | none |
| `DeleteScheduledBlobs` | blob deletes answered | blob deletes decided | none |
| `CommitRound` | old generations visited | old generations to visit this round | none |
| `ReclaimUnusedGenerations` | generations reclaimed | `NULL` | `generations_reclaim_attempted`, `objects_delete_attempted` |
| `DeleteRemovedPartManifests` | manifests deleted | manifests released by the round | none |
| `DeleteOrphanManifests` | orphan manifests handled | orphan manifests nominated | `orphan_manifests_deleted` |
| `DeleteRemovedNamespaceObjects` | pages of objects of removed namespaces walked | `NULL` | `removed_namespace_objects_listed`, `removed_namespace_objects_deleted`, `removed_namespace_pages` |
| `DeleteFoldedRefObjects` | namespaces finished | namespaces planned | `ref_objects_planned`, `ref_objects_deleted` |

The intake shows a namespace that needs no read together with the next namespace that reads. The reduce shows a
shard that it only carries together with the next shard that it merges.

## Examples {#examples}

### Is GC stuck {#is-gc-stuck}

A round that runs long shows the phase it is in and whether the phase still advances. Run the query twice and
compare `phase_work_done`.

```sql
SELECT
    disk_name,
    state,
    gc_round_number,
    phase_number,
    phases_in_round,
    phase,
    round_elapsed_microseconds / 1e6 AS round_seconds,
    phase_elapsed_microseconds / 1e6 AS phase_seconds,
    phase_work_done,
    phase_work_total,
    last_round_status,
    last_success_time
FROM system.cas_gc
```

### What has this round cost {#what-has-this-round-cost}

The object store requests of the attempt in flight, its I/O workers included. Server-wide CAS calls are in `cas_requests_total`; see [requests by object, request and outcome](/antalya/metrics-and-events#cas-requests-total).

```sql
SELECT
    disk_name,
    gc_round_attempt_id,
    phase,
    mapFilter((name, value) -> name IN ('S3ListObjects', 'S3HeadObject', 'S3GetObject', 'S3PutObject', 'S3DeleteObjects'), ProfileEvents) AS requests
FROM system.cas_gc
WHERE state = 'Running'
```

### Who leads and is it alive {#who-leads-and-is-it-alive}

On a follower, `leader_last_progress_time` far behind `last_tick_time` means the leader neither renewed its lease
nor advanced its heartbeat over that time.

```sql
SELECT
    disk_name,
    state,
    is_leader,
    leader_gc_id,
    leader_last_progress_time,
    last_tick_time,
    dateDiff('second', leader_last_progress_time, last_tick_time) AS seconds_without_progress
FROM system.cas_gc
```
