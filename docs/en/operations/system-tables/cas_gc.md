---
description: 'System table showing what the garbage collector of every content-addressed (CAS) disk does now.'
sidebar_label: 'cas_gc'
sidebar_position: 29
slug: /operations/system-tables/cas_gc
title: 'system.cas_gc'
doc_type: 'reference'
---

## Description {#description}

`system.cas_gc` shows what the garbage collector (GC) of each [CAS](/antalya/cas/how-it-works#glossary) disk does now. It has one row per CAS disk, also when GC on that disk is idle, stopped, disabled or led by another server. A cache disk over a CAS disk has no row.

A row is a copy of this server's GC scheduler state. Reading the table sends no request to the store and does not wait for a running round.

- The pool statistics columns are the same on every server of the pool, apart from a delay of one GC tick. While this server cannot read the statistics the leader wrote, it shows the values it read last.
- Finished rounds are in [`system.cas_gc_log`](/operations/system-tables/cas_gc_log).
- For what the live values of a running round mean, see [Live values](#live-values).

`NULL` means the value is not available for this row. Zero counts and false flags are measured values.

| I want to know | Go to |
|---|---|
| Is GC stuck | [Is GC stuck](#is-gc-stuck) |
| Who leads GC | [Who leads and is it alive](#who-leads-and-is-it-alive) |
| What a round has cost so far | [What has this round cost](#what-has-this-round-cost) |
| How much garbage waits for deletion | [Pool statistics](#pool-statistics) |

## Columns {#columns}

### Scheduler {#scheduler-columns}

| Column | Type | Meaning |
|---|---|---|
| `disk_name` | `LowCardinality(String)` | The CAS disk. |
| `server_root_id` | `LowCardinality(String)` | The server id of this server in the pool. Empty when `state` is `Disabled`. Join with [`system.cas_pool_members`](/operations/system-tables/cas_pool_members) on `disk_name` and `server_root_id`. |
| `gc_id` | `String` | Id of this server's GC scheduler for the disk, as in `system.cas_gc_log`. Empty when `Disabled`. |
| `state` | `Enum8` | State of the scheduler. See [States](#states). |
| `gc_stopped_since` | `Nullable(DateTime)` | When the scheduler stopped (`SYSTEM CAS GC STOP`, or its loop exited). A second stop keeps the first time. `NULL` unless `Stopped`. Kept in memory: a restart clears it. |
| `is_leader` | `UInt8` | `1` if this server believes it leads `GC`. It is a hint for this server only: confirm with `leader_server_root_id` and `leader_gc_id`. Set when a round takes the lease. Cleared by a stop, by a round that ends without the lease, and by a scheduled round that fails for a non-transient reason. A failed manual round leaves it unchanged. |
| `last_tick_time` | `Nullable(DateTime)` | Last tick of the scheduler. A round started by `SYSTEM CAS GC RUN` is not a tick. |
| `next_tick_time` | `Nullable(DateTime)` | Next tick. `NULL` when stopped and while a round attempt runs. |
| `leader_gc_id` | `String` | The GC lease owner this server last read. Empty before its first round attempt. |
| `leader_server_root_id` | `LowCardinality(String)` | Server id of the lease owner, when the pool statistics shown were written by that owner. Empty otherwise. |
| `leader_last_progress_time` | `Nullable(DateTime)` | When this server last saw the owner renew its lease or advance its heartbeat. `NULL` until this server read the same owner twice, and after the owner changed. |

### Round in flight {#round-columns}

Empty or `NULL` unless `state` is `Running`.

| Column | Type | Meaning |
|---|---|---|
| `gc_round_attempt_id` | `String` | Id of the attempt, as in `system.cas_gc_log`. |
| `gc_round_number` | `Nullable(UInt64)` | The round number the attempt works toward. `NULL` until the attempt knows it: a folding round when `AcquireLease` ends, a rebuild during `ReplayOwners`. |
| `trigger` | `LowCardinality(Nullable(String))` | `Scheduled`, `Manual` or `Rebuild`. |
| `query_id` | `String` | The query that runs a manual round. |
| `round_start_time` | `Nullable(DateTime64(6))` | Start of the attempt. |
| `round_elapsed_microseconds` | `Nullable(UInt64)` | Time since the attempt started, at query time. |
| `phase_number` | `UInt8` | Place of the running phase in the phase list of its round kind, from `1`. A folding round and a rebuild have different lists. `0` unless a phase runs. |
| `phases_in_round` | `UInt8` | Phases in the list of this round kind. An upper bound: a round can end early. |
| `phase` | `LowCardinality(String)` | The running phase, named as in `system.cas_gc_log`. Empty between phases. |
| `phase_elapsed_microseconds` | `Nullable(UInt64)` | Time since the phase started, at query time. |
| `phase_work_done` | `Nullable(UInt64)` | Units of work the phase finished. `NULL` for a phase that reports no progress, and until the phase first reports. See [Progress by phase](#progress-by-phase). |
| `phase_work_total` | `Nullable(UInt64)` | Units of work the phase has. `NULL` when not known in advance. `0` when there is nothing to do. |
| `phase_metrics` | `Map(LowCardinality(String), UInt64)` | Counts of the phase that move while it runs. Each is a key of the phase's row in `system.cas_gc_log`. |
| `ProfileEvents` | `Map(LowCardinality(String), UInt64)` | Counters of the attempt so far, I/O workers included. For a manual round, without what its query counted before. |

### Last attempt {#last-attempt-columns}

| Column | Type | Meaning |
|---|---|---|
| `last_round_status` | `LowCardinality(Nullable(String))` | `status` of the `RoundFinish` row of the last finished attempt on this server: `Ok`, `NotLeader`, `TooFewChanges`, `Failed` or `Cancelled` (see [statuses](/operations/system-tables/cas_gc_log#statuses)). `NULL` before one. |
| `last_round_end_time` | `Nullable(DateTime)` | End of that attempt. |
| `last_round_duration_microseconds` | `Nullable(UInt64)` | Duration of that attempt. |
| `last_error_code` | `Int32` | Exception code when it was `Failed` or `Cancelled`. `0` otherwise, and for a refusal that did not throw. |
| `last_error` | `String` | `error` of that attempt, as in `system.cas_gc_log`: the exception message, or the refusal of a rebuild. |
| `last_success_time` | `Nullable(DateTime)` | End of the last attempt of this server that led a round: `Ok` or `TooFewChanges`. `NULL` on a server that never led. It is not a pool-wide time. |
| `too_few_changes_rounds` | `UInt64` | Consecutive finished attempts that ended `TooFewChanges`. |

### Pool statistics {#pool-statistics}

Figures from the last GC fold that the pool adopted. All are `Nullable(UInt64)`. They belong to one generation; servers see a new generation at different times. The same figures are the asynchronous metrics `CASPool*` (see [metrics](/antalya/metrics-and-events#cas-async-metrics)). When they are old or unknown: [monitoring](/antalya/cas/operations/monitoring#pool-statistics).

| Column | Meaning |
|---|---|
| `statistics_generation` | GC generation of the statistics this server shows. `NULL` while it shows none. |
| `statistics_time` | When the GC leader wrote them (`Nullable(DateTime)`). `NULL` while none are shown. |
| `namespaces_live` | Tables in state `Live` in the catalog. |
| `namespaces_creating` | Tables in state `Creating`. |
| `namespaces_removing` | Tables in state `Removing`: dropped, not yet dismantled by GC. |
| `namespaces_stuck_removing` | Tables `Removing` for at least 10 GC rounds without cleanup evidence. 10 is built in, not a setting. |
| `namespaces_removing_oldest_age_rounds` | GC rounds since the oldest `Removing` table was dropped. `NULL` when none is `Removing`, and when its drop round is unknown. |
| `namespaces_held` | Tables whose ref log the fold could not read to its end and held. |
| `server_roots_live` | Server ids that GC counted as live. A dead mount counts as live until GC has observed it long enough. |
| `server_roots_fenced` | Server ids that GC had fenced. |
| `ref_log_objects` | Ref-log objects listed and not yet deleted. |
| `blobs_condemned` | Blobs in the deletion pipeline: condemned blobs and rows whose body is already deleted and whose deletion intent waits for the next fold. |
| `blobs_condemned_stored_bytes` | Stored bytes of those blobs, header included. Rows whose body is gone add nothing, so "N blobs, 0 bytes" is normal. Such rows can stay for more than one round, for example while deletion is suppressed. |
| `blobs_condemned_oldest_age_rounds` | GC rounds since the oldest candidate was condemned. `NULL` when there is none. |
| `blobs_referenced` | Blob keys with at least one surviving reference. |
| `blob_references` | Surviving references to blobs, one per file entry of a manifest. |
| `blobs_referenced_payload_bytes` | Payload bytes of the referenced blobs, header excluded. |
| `blob_references_payload_bytes` | Payload bytes summed over references: a blob referenced twice counts twice. |
| `manifests_owned` | Part manifests whose owner the fold applied and has not released. |
| `manifests_owned_stored_bytes` | Stored bytes of those manifests. |
| `inline_files` | Files stored inline in those manifests. |
| `inline_payload_bytes` | Bytes of those inline files. |

All figures from `namespaces_live` on are `NULL` while this server shows no statistics (also for a disk whose pool was forgotten or replaced, which keeps its row) and when the figure is unknown. They are never `0` for unknown. The eight figures from `blobs_referenced` to `inline_payload_bytes` can be unknown after some folds, until a rebuild: see [unknown sums](/antalya/cas/operations/monitoring#pool-statistics-unknown-sums).

A follower can show the figures of an earlier generation for a round or two: compare `statistics_generation`.

While GC is stopped on every server, or its rounds fail before they commit, the statistics do not advance, and `blobs_condemned` does not show the garbage that piles up. Measure it with `SYSTEM CAS FSCK`.

## Live values {#live-values}

A row is a copy of the scheduler state at the time of the query.

- `phase_work_done`, `phase_work_total` and `phase_metrics` are as of the phase's last update. A phase updates them after a request to the store, or once per batch of steps that need no request. A phase waiting for a slow request shows the values from before it.
- A count that a phase knows only at its end is not shown here. It is in the phase's row of `system.cas_gc_log`.
- `phase_work_done` never decreases within one phase. At the start of a phase all three are empty.
- `round_elapsed_microseconds` and `phase_elapsed_microseconds` are computed at query time.
- `ProfileEvents` is read at query time, so it can be ahead of `phase_metrics`.

## States {#states}

`state` is the first value that applies, top to bottom.

| `state` | Meaning | `gc_round_attempt_id` | `next_tick_time` |
|---|---|---|---|
| `Disabled` | The disk has no GC scheduler: GC is disabled, the disk is read-only, its pool is not mounted, or `SYSTEM CAS FORGET` ran on this server. | empty | `NULL` |
| `Running` | A round attempt runs on this server: a scheduler tick, `SYSTEM CAS GC RUN`, or a queued `SYSTEM CAS GC REBUILD`. | set | `NULL` |
| `Stopped` | `SYSTEM CAS GC STOP`, or the scheduler stopped by itself because the pool was replaced, lost its identity or is being forgotten. | empty | `NULL` |
| `Idle` | This server leads GC and waits for its next tick. | empty | set |
| `Follower` | Another server leads GC, or this server has not led a round yet. | empty | set |

A round started by `SYSTEM CAS GC RUN` on a stopped scheduler shows `Running` while it runs, then `Stopped`.

## Progress by phase {#progress-by-phase}

Phases not listed here report no progress: `AcquireLease`, `ReconcileNamespaceCatalog`, `CheckMountLeases`, `LoadParentRuns`, `GroupRefObjects`, `LoadFoldState`, `ListDeletionIntents`, `WriteFoldSeal`, `WritePoolStatistics`.

| `phase` | `phase_work_done` | `phase_work_total` | `phase_metrics` |
|---|---|---|---|
| `PlanFold` | pages of the ref listing walked | `NULL` | `ref_keys_listed` |
| `ReadRefChanges` | tables with nothing left to read | tables the intake walks | `ref_logs_applied` |
| `ReduceBlobReferences` | shards finished | `gc_shards` | none |
| `ReplayOwners` | table lives replayed | table lives to replay | none |
| `DeleteScheduledBlobs` | blob deletes answered | blob deletes decided | none |
| `CommitRound` | old generations visited | old generations to visit this round | none |
| `ReclaimUnusedGenerations` | generations reclaimed | `NULL` | `generations_reclaim_attempted`, `objects_delete_attempted` |
| `DeleteRemovedPartManifests` | manifests deleted | manifests released by the round | none |
| `DeleteOrphanManifests` | orphan manifests handled | orphan manifests nominated | `orphan_manifests_deleted` |
| `DeleteRemovedNamespaceObjects` | pages of objects of removed tables walked | `NULL` | `removed_namespace_objects_listed`, `removed_namespace_objects_deleted`, `removed_namespace_pages` |
| `DeleteFoldedRefObjects` | tables finished | tables planned | `ref_objects_planned`, `ref_objects_deleted` |

The intake shows a table that needs no read together with the next table that reads. The reduce shows a shard that it only carries together with the next shard that it merges.

## Examples {#examples}

### Is GC stuck {#is-gc-stuck}

A long round shows its phase and whether the phase still advances. Run the query twice and compare `phase_work_done`.

```sql
SELECT disk_name, state, gc_round_number, phase_number, phases_in_round, phase,
    round_elapsed_microseconds / 1e6 AS round_seconds,
    phase_elapsed_microseconds / 1e6 AS phase_seconds,
    phase_work_done, phase_work_total, last_round_status, last_success_time
FROM system.cas_gc
```

### What has this round cost {#what-has-this-round-cost}

The object store requests of the attempt in flight, I/O workers included. Server-wide CAS calls are in `cas_requests_total`: see [requests by object, request and outcome](/antalya/metrics-and-events#cas-requests-total).

```sql
SELECT disk_name, gc_round_attempt_id, phase,
    mapFilter((name, value) -> name IN ('S3ListObjects', 'S3HeadObject', 'S3GetObject', 'S3PutObject', 'S3DeleteObjects'), ProfileEvents) AS requests
FROM system.cas_gc
WHERE state = 'Running'
```

### Who leads and is it alive {#who-leads-and-is-it-alive}

On a follower, `leader_last_progress_time` far behind `last_tick_time` means the leader neither renewed its lease nor advanced its heartbeat over that time.

```sql
SELECT disk_name, state, is_leader, leader_server_root_id, leader_gc_id, leader_last_progress_time, last_tick_time,
    dateDiff('second', leader_last_progress_time, last_tick_time) AS seconds_without_progress
FROM system.cas_gc
```

### How much garbage waits for deletion {#how-much-garbage-waits}

```sql
SELECT disk_name, statistics_time, blobs_condemned, blobs_condemned_stored_bytes,
    blobs_condemned_oldest_age_rounds, namespaces_removing, namespaces_stuck_removing
FROM system.cas_gc
```

### Did the last rounds fail {#did-the-last-rounds-fail}

```sql
SELECT disk_name, last_round_status, last_round_end_time, last_error_code, last_error,
    last_success_time, too_few_changes_rounds
FROM system.cas_gc
```

All CAS pages: [overview](/antalya/cas).
