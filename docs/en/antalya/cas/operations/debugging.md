---
description: 'Investigate a CAS incident with SQL: recipes over system.cas_log, system.cas_gc_log, system.cas_gc, system.cas_pool_members and system.blob_storage_log, how to see what a GC stop or a rebuild did, and what to collect for a bug report.'
sidebar_label: 'Investigation'
sidebar_position: 9
slug: /antalya/cas/operations/debugging
title: 'CAS investigation'
doc_type: 'guide'
---

# Investigation {#debugging}

This page answers questions about a [`CAS`](/antalya/cas/how-it-works#glossary) incident with SQL on a running server. Use it when the [troubleshooting index](/antalya/cas/operations/troubleshooting) did not solve a symptom, or when you collect evidence for a bug report.

- Statement syntax, output columns and refusals: [`SYSTEM CAS` statements](/antalya/cas/reference/statements).
- Tools that work without a server: [offline tools](/antalya/cas/reference/tools).
- The queries use the disk name `cas`. Replace it, and every `<...>` value, with yours.
- `system.cas_log` and `system.cas_gc_log` exist only if the server config has the `cas_log` and `cas_gc_log` sections: [enable the log tables](/antalya/cas/operations/monitoring#enable-logs).
- Each server writes its own log rows. Run a query on the server that did the work. Run `SYSTEM FLUSH LOGS` first to see the newest rows.

## What are you investigating {#what-are-you-investigating}

| Question | Recipe |
|---|---|
| Keep `GC` from deleting an object while you look | [Hold `GC`](#hold-gc) |
| What happened to this part or blob? | [Part or blob history](#part-blob-history) |
| A query failed with `CAS_OWNERSHIP_CONFLICT` | [Ownership conflict](#ownership-conflict) |
| Space does not come back. Why does `GC` not delete? | [Why `GC` does not reclaim](#why-not-reclaiming) |
| How much does deduplication save? Does `GC` keep up? | [Deduplication and `GC` progress](#dedup-and-gc-progress) |
| What did one `GC` round do? | [One `GC` round](#gc-round-detail) |
| Dropped tables pile up; departed members slow `GC` | [Catalog and member cost per round](#gc-catalog-member-cost) |
| What did `GC STOP` or `GC REBUILD` do? | [After a stop or a rebuild](#gc-stop-rebuild-outcome) |
| A round fails with `GC bookkeeping is corrupt` | [`GC` refuses its bookkeeping](#gc-bookkeeping-corrupt) |
| `GC` logs `destructive work SUPPRESSED`; `Creating` rows | [`Creating` rows in the catalog](#creating-catalog-rows) |
| Which servers use the pool? Who holds a mount lease? | [Pool members](#who-holds-mount) |
| What did the mount lease do at 03:12? | [Lease renewals and remounts](#trace-renewal-remount) |
| Why is an insert slow? What did it cost? | [Slow inserts](#slow-inserts-latency) |
| Is the pool consistent? | [Check the pool](#sql-fsck) |
| The server cannot answer | [When the server is down](#offline-tools) |
| What to send with a bug report | [What to collect](#filing-a-bug) |

## Hold `GC` {#hold-gc}

**Do this first when a finding says data may be lost.** Stop `GC` while you look at an object that must not be condemned or deleted. A stop on one server does not protect the object: another server can take over `GC`, and a manual `SYSTEM CAS GC RUN` still runs on a stopped scheduler.

1. Run this on every server that can lead the pool. Make sure nobody runs `SYSTEM CAS GC RUN`.

    ```sql
    SYSTEM CAS GC STOP cas;
    ```

2. Wait until each `STOP` returns. It waits for the round in flight.
3. Check that `system.cas_gc` shows `state = 'Stopped'` on each of them. Write down which servers you stopped.
4. Investigate. Do not restart these servers meanwhile: a restart starts `GC` again.
5. Start `GC` again only when you have clearance to let deletion go on, and only on the servers you stopped:

    ```sql
    SYSTEM CAS GC START cas;
    ```

What a stop interrupts and what it does not: [`GC STOP` and `START`](/antalya/cas/reference/statements#sql-gc-stop-start).

## Part or blob history {#part-blob-history}

`system.cas_log` has one row per decision of a writer or of `GC`. Search by part name or by [blob](/antalya/cas/how-it-works#glossary) hash.

By part name:

```sql
SELECT event_time_microseconds, event_type, status, reason, manifest_id, blob_hash, object_version, gc_round_number, error
FROM system.cas_log
WHERE disk_name = 'cas' AND (ref_name = '<part_name>' OR old_ref_name = '<part_name>')
ORDER BY event_time_microseconds;
```

By blob hash:

```sql
SELECT event_time_microseconds, event_type, status, reason, ref_name, gc_round_number, gc_condemn_round_number, error
FROM system.cas_log
WHERE disk_name = 'cas' AND blob_hash = '<algorithm>:<hex_digest>'
ORDER BY event_time_microseconds;
```

How to read the result:

- Read `event_type`, `status` and `reason` first. `error` has the detail.
- A `RefMove` row is a part renamed in place. It has the new name in `ref_name` and the old name in `old_ref_name`, so a search by the old name must match both columns.
- All columns, event types and reasons: [`system.cas_log`](/operations/system-tables/cas_log).

## Ownership conflict {#ownership-conflict}

`CAS_OWNERSHIP_CONFLICT` (code 1039) means another writer moved, dropped or repointed a part between the read and the write of this writer. Examples: a rename finds the destination name taken by other content, or the part was renamed or dropped meanwhile.

Who retries:

- Background work of a replicated table retries by itself. The message is in `system.replication_queue.last_exception`.
- A plain `MergeTree` table has no queue: read the server log for its merges and mutations.
- A user command (`ATTACH PART`, `MOVE PARTITION TO TABLE`, `ALTER ... MATERIALIZE`) fails, and you run it again.

A failed rename across tables can leave the destination committed. Before you retry, check both names, their tables and their manifests. Do not assume the source still names the same part.

A conflict that repeats on every retry means two parts really collide under one name. Look at both:

```sql
SELECT event_time_microseconds, event_type, status, reason, ref_name, old_ref_name, error
FROM system.cas_log
WHERE disk_name = 'cas' AND (ref_name IN ('<src_part>', '<dst_part>') OR old_ref_name IN ('<src_part>', '<dst_part>'))
ORDER BY event_time_microseconds;
```

`system.errors` counts every such refusal under `CAS_OWNERSHIP_CONFLICT`.

## Why `GC` does not reclaim {#why-not-reclaiming}

Answer two questions in order: does this server lead `GC`, and did the recent rounds finish?

```sql
SELECT server_root_id, is_leader, state, leader_server_root_id, last_success_time,
       dateDiff('second', last_success_time, now()) AS last_success_age_seconds
FROM system.cas_gc WHERE disk_name = 'cas';

SELECT event_time, status, error, blobs_newly_condemned, blobs_scheduled_for_deletion,
       blob_deletes_answered, blob_delete_failures, is_deletion_suppressed, anomalies
FROM system.cas_gc_log
WHERE event_type = 'RoundFinish' AND disk_name = 'cas'
ORDER BY event_time DESC LIMIT 10;
```

| You see | It means | Do |
|---|---|---|
| `last_success_time` is `NULL` | This server has not finished a round as [`GC` leader](/antalya/cas/how-it-works#glossary) since it started | Run the queries on the leader. `leader_server_root_id` names it when known |
| `is_leader = 0` | This server does not lead `GC`. If no server of the pool shows `1`, the pool has no leader | Run the queries on the leader. A manual run can still take a free lease here |
| `state = 'Stopped'` | `SYSTEM CAS GC STOP` ran here, or the scheduler stopped by itself: look for `the queued request is dropped` and `entered IdentityLost` or `Vanished` in the server log | See [`GC STOP` and `START`](/antalya/cas/reference/statements#sql-gc-stop-start) |
| `blobs_newly_condemned` grows, `blobs_scheduled_for_deletion` stays `0` | Blobs are [condemned](/antalya/cas/how-it-works#glossary), but their [deletion intents](/antalya/cas/how-it-works#glossary) are never confirmed | Check `CASGCIntentCreatesUnconfirmed` and the rights on [`blob-intents/`](/antalya/cas/bucket-requirements#deletion-intents) |
| `status = 'Failed'`, `error` has a store error about `blob-intents/` | The store refuses an intent create or delete | Fix the rights on [`blob-intents/`](/antalya/cas/bucket-requirements#deletion-intents) |
| `CASGCUndecodableBlobBody` grows | A blob body `GC` cannot decode is neither condemned nor deleted. The key is in the server log and in a `BlobHeaderValidate` row of `system.cas_log` | Keep the key and [file a bug](#filing-a-bug) |
| Server log: `destructive work SUPPRESSED ... frontier INCOMPLETE ... none walkable/provable: N Creating` | The catalog holds only `Creating` rows | See [`Creating` rows](#creating-catalog-rows) |

For one blob (condemned, spared, or never seen), use the [blob history](#part-blob-history).

For developers: [condemnation and deletion](/antalya/cas/architecture/garbage-collection#condemn-delete), [a body `GC` cannot decode](/antalya/cas/architecture/garbage-collection#undecodable-body).

## Deduplication and `GC` progress {#dedup-and-gc-progress}

Deduplication compares the payload bytes of all blob references with the payload bytes of the distinct blobs they name. A ratio above 1 means references share blobs. Replicas of one table count as sharing. The figures come from the last adopted fold, and are `NULL` when unknown (see [unknown sums](/antalya/cas/operations/monitoring#pool-statistics-unknown-sums)).

```sql
SELECT disk_name, statistics_time,
       blobs_referenced_payload_bytes AS distinct_payload_bytes,
       blob_references_payload_bytes AS referenced_payload_bytes,
       blob_references_payload_bytes / nullIf(blobs_referenced_payload_bytes, 0) AS deduplication_by_bytes
FROM system.cas_gc
WHERE disk_name = 'cas' AND statistics_generation IS NOT NULL;
```

`GC` progress: the last rounds with their outcome, duration and deletions. Look first at a run of `Failed` rounds, or at `blob_delete_failures` above `0`.

```sql
SELECT event_time, trigger, status, duration_microseconds / 1000000 AS duration_seconds,
       blobs_deleted, manifests_deleted, blob_delete_failures
FROM system.cas_gc_log
WHERE event_type = 'RoundFinish' AND disk_name = 'cas'
ORDER BY event_time DESC LIMIT 20;
```

The deletion backlog: `blobs_pending_delete` of the latest committed rounds. Run it on the server that led them, and compare several rounds:

```sql
SELECT disk_name, event_time, blobs_pending_delete
FROM system.cas_gc_log
WHERE event_type = 'RoundFinish' AND gc_generation IS NOT NULL
ORDER BY event_time_microseconds DESC
LIMIT 5 BY disk_name;
```

## One `GC` round {#gc-round-detail}

Every round attempt writes to `system.cas_gc_log` a `RoundStart` row, one `PhaseFinish` row per phase it reached, and a `RoundFinish` row. `gc_round_attempt_id` links them. A phase row has the phase's `duration_microseconds`, `ProfileEvents` and `phase_metrics`.

One attempt, in order:

```sql
SELECT event_type, phase_number, phase, status, duration_microseconds
FROM system.cas_gc_log
WHERE gc_round_attempt_id = '<gc_round_attempt_id>'
ORDER BY event_time_microseconds;
```

Take the `gc_round_attempt_id` from a `RoundFinish` row, from the row of [`SYSTEM CAS GC RUN`](/antalya/cas/reference/statements#sql-gc-run), or from `system.cas_gc` while a round runs. The slowest phase names where the time went. Phase names and their metrics: [`system.cas_gc_log`](/operations/system-tables/cas_gc_log).

## Catalog and member cost per round {#gc-catalog-member-cost}

Dropped tables: how many each good round erased, and how long the round took. `GC` erases finished table removals at the start of every attempt, so a `TooFewChanges` or `Failed` attempt can erase rows too. The query adds them up to each good folding round and leaves out rebuilds. The leader can move: on a cluster, read `clusterAllReplicas('<cluster>', system.cas_gc_log)`.

```sql
SELECT r.finished AS finished,
       r.gc_round_number AS gc_round_number,
       r.round_s AS round_s,
       sum(e.erased) AS tables_erased
FROM
(
    SELECT disk_name, event_time_microseconds AS t, phase_metrics['removing_rows_erased'] AS erased
    FROM system.cas_gc_log
    WHERE disk_name = 'cas' AND event_time > now() - INTERVAL 2 HOUR
      AND event_type = 'PhaseFinish' AND phase = 'ReconcileNamespaceCatalog'
) AS e
ASOF JOIN
(
    SELECT disk_name, event_time_microseconds AS finished, gc_round_number, round(duration_microseconds / 1e6, 1) AS round_s
    FROM system.cas_gc_log
    WHERE disk_name = 'cas' AND event_time > now() - INTERVAL 2 HOUR
      AND event_type = 'RoundFinish' AND status = 'Ok' AND trigger != 'Rebuild'
) AS r
ON e.disk_name = r.disk_name AND e.t <= r.finished
GROUP BY finished, gc_round_number, round_s
ORDER BY finished DESC
LIMIT 20;
```

Compare `tables_erased` with the tables dropped between two good rounds: drops per minute times the minutes between two `finished` values. That time includes `cas_gc_interval_sec` and deferred attempts. If drops stay ahead, see [dropped tables growing](/antalya/cas/operations/troubleshooting#dropped-tables-growing).

Departed members: time of the `CheckMountLeases` phase per hour, and the mount leases it classified.

```sql
SELECT toStartOfHour(event_time) AS hour,
       round(avg(duration_microseconds) / 1e6, 2) AS check_mount_leases_s,
       round(avg(phase_metrics['mounts_live'])) AS live,
       round(avg(phase_metrics['mounts_released'])) AS released,
       round(avg(phase_metrics['mounts_already_fenced'])) AS already_fenced
FROM system.cas_gc_log
WHERE event_type = 'PhaseFinish' AND phase = 'CheckMountLeases' AND event_time > now() - INTERVAL 1 DAY
GROUP BY hour
ORDER BY hour;
```

What to do about many departed members: [many departed members](/antalya/cas/operations/troubleshooting#many-departed-members).

## After a stop or a rebuild {#gc-stop-rebuild-outcome}

`SYSTEM CAS GC STOP` and `SYSTEM CAS GC REBUILD` act on the `GC` scheduler of one server. What they promise is in the [statements reference](/antalya/cas/reference/statements#sql-gc-stop-start). Here is how to see what happened.

The state now, on each server of the pool:

```sql
SELECT server_root_id, gc_id, state, gc_stopped_since, is_leader, leader_gc_id, trigger, phase
FROM system.cas_gc WHERE disk_name = 'cas';
```

- `state = 'Stopped'` with a `gc_stopped_since` time: the stop is done.
- `state = 'Running'` and `gc_stopped_since` `NULL` right after a `STOP`: the round in flight has the stop signal and is ending. `is_leader` can read `0` or `1` until it ends.
- `trigger = 'Rebuild'` and a `phase`: a rebuild runs now.

The outcome of a rebuild:

```sql
SELECT event_time, status, error, gc_round_attempt_id
FROM system.cas_gc_log
WHERE event_type = 'RoundFinish' AND trigger = 'Rebuild' AND disk_name = 'cas'
ORDER BY event_time DESC LIMIT 5;
```

- `Ok`: the rebuild wrote a new baseline. Its figures are in `phase_metrics` of the `ReplayOwners` row of that attempt (keys: [phase metrics](/operations/system-tables/cas_gc_log#phase-metrics)).
- `Failed`: `error` has the cause, or the refusal of a rebuild the scheduler took and then refused (server log: `the rebuild did not run: <refusal>`). Look it up in [rebuild errors](/antalya/cas/reference/statements#rebuild-errors).
- `NotLeader`: another server holds the `GC` lease now. The server log says `the rebuild did not run, this server no longer holds the GC lease`. Run the command on the lease holder.
- `Cancelled`: a stop ended the round. If the round had already sent its commit, the new baseline may be in use anyway. Neither this row nor `last_success_time` shows that.

A queued rebuild that never ran leaves no row in `system.cas_gc_log`. Look in the server log:

| Server log line contains | Meaning |
|---|---|
| `CAS GC rebuild on disk '<disk>' queued` | The command was accepted. `joined a request already queued` means it joined an earlier request |
| `the queued request is dropped: GC STOP` | `SYSTEM CAS GC STOP` dropped it |
| `the queued request is dropped: the pool is being forgotten` | `SYSTEM CAS FORGET` dropped it |
| `the queued request is dropped: teardown` | Server shutdown or disk teardown dropped it |
| `the queued request is dropped: the pool is terminal or being forgotten` | `SYSTEM CAS FORGET`, or the pool turned terminal |
| `the queued request is dropped: the scheduler failed to start` | `SYSTEM CAS GC START` failed |
| `the queued request is dropped: the scheduler loop exited` | The scheduler stopped by itself |

`(FORCE)` after `request` marks a forced request. Run the command again after any of these. Only a crash of the process loses a request without a line.

## `GC` refuses its bookkeeping {#gc-bookkeeping-corrupt}

These refusals fail a `GC` round with `CORRUPTED_DATA`. Every message except the pre-fold drain one ends with `GC bookkeeping is corrupt: GC stops reclaiming on this pool; stored data is not affected. See /antalya/cas/operations/debugging#gc-bookkeeping-corrupt in the CAS documentation`.

| Message starts with | What `GC` found |
|---|---|
| `CAS GC: the adopted fold seal (generation <g>, attempt <a>) is missing under a live gc/state` | `gc/state` names a fold seal that is absent. `cas-gc-dryrun` fails with the same text. `cas-fsck` counts it in `checks_failed` |
| `CAS GC pre-fold drain: adopted parent seal (generation <g>, attempt <a>) is missing` | The same absent seal, as a round reports it before its fold |
| `CAS GC baseline guard: table <ns> has snapshot <id> but no surviving log` | A table has no sealed fold cursor, and its logs at or below its snapshot are gone |
| `CAS GC fold: namespace <ns> sealed a cursor at <id> that does not close the run it walked` | A sealed cursor disagrees with the logs the round walked |
| `CAS GC fold: <n> ref transaction(s) folded and merged into the round buffers but NONE of their blob deltas reached a shard reducer` | A folded transaction reached no reducer |
| `CAS GC fold: the round sealed coverage over <n> ref log(s) but only <m> fully folded` | The round would seal more than it folded |
| ``CAS source-edge run `<key>` of GC shard <n>: the row of blob <b> source <s>`` | A run the adopted fold seal inherits breaks a row rule. The key, shard and row name what to inspect with [`cas-inspect`](/antalya/cas/reference/tools#cas-inspect) |
| ``CAS GC shard <n> (source-edge run `<key>`): its rows hold``, ``CAS GC shard <n> (no source-edge run): its rows hold`` | The condemned rows of a shard differ from the seal's summary of that shard. The message gives both counts |

What to do:

1. Collect what [the bug report list](#filing-a-bug) names. Change nothing on the pool before that.
2. On the server that holds the `GC` lease, run [`SYSTEM CAS GC REBUILD FORCE`](/antalya/cas/reference/statements#sql-gc-rebuild). It writes a new baseline.
3. When the fold seal is missing or does not decode (first row), the rebuild fails too, with `this pool must be recreated`. Keep `GC` stopped and file a bug.

## `Creating` rows in the catalog {#creating-catalog-rows}

The first write to a new table namespace (`CREATE TABLE`, an `INSERT`, a `FREEZE`, a part move) adds a `Creating` row to the catalog `cas/ref_catalog`. The row turns `Live` once the namespace exists. A row left `Creating` owns no data. But when every table of a pool is dropped, such rows alone keep `GC` from deleting anything: an empty pool is proven empty only by a catalog with no rows.

`cas-fsck` prints one line per `Creating` row: the namespace, the creator's server id and writer epoch, and the state of the creator's mount lease object. `namespaces_creating_stalled` counts `terminal` rows, `namespaces_creating_unproven` the others.

| Creator's mount lease | What the `GC` leader does | Your action |
|---|---|---|
| `terminal` | The next round cancels the row | None |
| `live` | Nothing yet. The row turns `terminal` when the creator mounts again or when `GC` fences its mount lease | None, unless the creator keeps running (see below), or the creator is gone for good: then [remove the member](/antalya/cas/operations/servers#remove-dead) |
| `absent` | Keeps the row while the mount lease object is absent | None |
| `undecodable` | Keeps the row and warns once per round | Decode the object: `cas-inspect '<pool prefix>/gc/server-roots/<server id>/mount'` |

A creation that fails on a server that keeps running leaves a `live` row. That server cancels it on a later tick of its `GC` scheduler, leader or not. It does not when the disk is read-only, `GC` is disabled, or `GC` is stopped there: restart that server then. If you still want the namespace, run the statement again on the same server:

- An `INSERT` into the same table, or a `FREEZE` with the same `WITH NAME`, finishes the same namespace.
- A `CREATE TABLE` without `UUID`, or a `FREEZE` without `WITH NAME`, writes a new namespace and leaves the old row for that cancel.

A table drop or open that meets a `Creating` row names the creator's server id, its writer epoch and the state of its mount lease.

## Pool members {#who-holds-mount}

```sql
SELECT pool_id, server_root_id, is_local, hostname, process_id, state, writer_epoch,
       lease_renewal_number, lease_expiration_time
FROM system.cas_pool_members
WHERE disk_name = 'cas'
ORDER BY is_local DESC, server_root_id;
```

- Every [pool member](/antalya/cas/how-it-works#glossary) is listed, not only this server.
- Check first for a member that should be up and is not `Live`: `Expired`, `Terminated`, `Fenced`, `Retired` or `Corrupt`. Do this before you blame this server's own lease.
- The table lists mount lease objects only. This server's own disk state, renewals and wedged tables are in `system.cas_disks`. `GC` leadership is in `system.cas_gc`. Read each on the server it describes.

## Lease renewals and remounts {#trace-renewal-remount}

A renewal that needed retries, and every remount, writes one row to `system.cas_log`. A smooth renewal writes none. One timeline of both:

```sql
SELECT event_time_microseconds, event_type, status, reason,
       server_root_id, writer_epoch, lease_renewal_number, lease_write_id,
       attempts, remount_number, error
FROM system.cas_log
WHERE disk_name = 'cas'
  AND event_type IN ('MountLeaseRenew', 'MountRemount')
ORDER BY event_time_microseconds;
```

`attempts` counts the write attempts of one renewal. Reads that settle an attempt are not counted.

The server log, at the default level, has no line for the first retry. Each retry is logged at `DEBUG`. A renewal that needed retries ends with one `INFO` line `recovered after N physical attempts` or one `WARNING` line `fenced after N physical attempts`. Each remount attempt adds one line.

| `MountLeaseRenew` `status`, `reason` | Meaning |
|---|---|
| `Ok`, `OutcomeReadBack` | A read proved that an earlier attempt landed. Same writer epoch |
| `Ok`, `AttemptRetried` | A later identical attempt landed. Same writer epoch |
| `Conflict`, `SlotFenced` | `GC` fenced this server's lease |
| `Conflict`, `SlotStateUncertain` | The same writer epoch moved past this renewal |
| `Conflict`, `HolderEpochNewer` | A newer writer epoch holds the mount lease |
| `Conflict`, `HolderForeign` | Another server holds the mount lease |
| `Conflict`, `ObjectAbsent` | The mount lease object is gone: the pool prefix was removed or renamed outside `CAS` |
| `Failed`, `LeaseDeadlineExceeded` | A bounded renewal ran out of lease before it landed. Check store latency, and whether the host paused (VM suspend: `BOOTTIME` moved) |
| `Failed`, `RequestDeadlineExceeded` | The request window (`cas_request_window_ms`, default 120 s) ran out first |
| `Failed`, `OutcomeUnresolved` | No attempt settled before the renewal gave up |
| `Failed`, `ServerStopping` | A shutdown cancelled the renewal. Expected during a clean shutdown |
| `Failed`, `FenceLost` | Writes were closed meanwhile: another lease loss, a remount that parked the server, or `SYSTEM CAS FORGET` |
| `Failed`, `ErrorPermanent` | A local failure. In a renewal at start or remount, also a refusal by the store. The mount is fenced: a running server remounts, a starting one does not start the disk |
| `Failed`, empty `reason` | The mount lease object does not decode, or an unclassified failure: `error` says which. The mount is fenced. [File a bug](#filing-a-bug) with the rows around it |

**Who fenced this server.** Take `server_root_id` of the affected server from `system.cas_pool_members` (`is_local = 1`). On each possible `GC` leader, search `system.cas_log` for `event_type = 'MountFence'` with that `server_root_id`: its `hostname` is the server that fenced it. On the fenced server, a `MountRemount` row follows.

Writes resume after an `Ok` renewal only if it left enough lease time; see [writes paused](/antalya/cas/operations/health#writes-paused).

A `MountRemount` row is one whole remount attempt, numbered by `remount_number`. `Ok` restored `Live` under the new `writer_epoch`. For `Failed`, `error` starts with the step where it stopped. Other statuses and reasons: [`system.cas_log` reasons](/operations/system-tables/cas_log#reasons).

Check the rows against the counters in [monitoring](/antalya/cas/operations/monitoring#mount-renewal-remount-counters):

- A recovered blip writes an `Ok` `MountLeaseRenew` row and moves neither `CASMountLeasesLost` nor `CASMountRemountsFailed`.
- A lost lease adds `1` to `CASMountLeasesLost`. Then each remount attempt writes a `MountRemount` row, and each failed one adds `1` to `CASMountRemountsFailed`.

## Slow inserts {#slow-inserts-latency}

Start from the slowest `INSERT` queries and the `CAS` counters of each. `S3WriteMicroseconds` sums the time of all writer threads, so it can exceed `query_duration_ms`.

```sql
SELECT event_time, query_id, query_duration_ms,
       ProfileEvents['CASBlobsWritten'] AS blobs_written,
       ProfileEvents['CASBlobsReused'] AS blobs_reused,
       ProfileEvents['CASRequestReissue'] AS request_reissues,
       round(ProfileEvents['S3WriteMicroseconds'] / 1000) AS s3_write_ms
FROM system.query_log
WHERE type = 'QueryFinish' AND query_kind = 'Insert' AND event_time > now() - INTERVAL 1 HOUR
ORDER BY query_duration_ms DESC
LIMIT 10;
```

Where one query spent its time, by event. A `BlobProbe` row exists only for a blob `HEAD` that needed retries or gave up. A `ManifestRead` row exists only for a read that failed. See [event types](/operations/system-tables/cas_log#event-types).

```sql
SELECT event_type, status, count() AS events,
       round(sum(duration_microseconds) / 1000) AS total_ms,
       round(max(duration_microseconds) / 1000) AS max_ms,
       max(attempts) AS max_attempts
FROM system.cas_log
WHERE query_id = '<query_id>'
GROUP BY event_type, status
ORDER BY total_ms DESC;
```

Blobs written and reused by one query:

```sql
SELECT event_type, count() AS blobs, sum(payload_bytes) AS payload_bytes
FROM system.cas_log
WHERE query_id = '<query_id>' AND event_type IN ('BlobWrite', 'BlobReuse')
GROUP BY event_type;
```

Store latency as this server sees it: the mean time of an S3 call since the server started. The counters cover all S3 disks, not only `CAS`, and a mean hides a slow tail.

```sql
SELECT round(sumIf(value, event = 'S3ReadMicroseconds') / nullIf(sumIf(value, event = 'S3ReadRequestsCount'), 0) / 1000, 1) AS mean_read_ms,
       round(sumIf(value, event = 'S3WriteMicroseconds') / nullIf(sumIf(value, event = 'S3WriteRequestsCount'), 0) / 1000, 1) AS mean_write_ms,
       round(sumIf(value, event = 'S3HeadObjectMicroseconds') / nullIf(sumIf(value, event = 'S3HeadObject'), 0) / 1000, 1) AS mean_head_ms
FROM system.events
WHERE event IN ('S3ReadMicroseconds', 'S3ReadRequestsCount', 'S3WriteMicroseconds', 'S3WriteRequestsCount',
                'S3HeadObjectMicroseconds', 'S3HeadObject');
```

The tail per operation, from `system.blob_storage_log`. The query needs that log enabled in the server configuration; without it the query fails with `UNKNOWN_TABLE`. A batch delete writes one row per key with the call time divided by the number of keys, so its quantiles are not the time of one call.

```sql
SELECT event_type, count() AS calls,
       round(quantile(0.5)(elapsed_microseconds) / 1000, 1) AS p50_ms,
       round(quantile(0.99)(elapsed_microseconds) / 1000, 1) AS p99_ms
FROM system.blob_storage_log
WHERE disk_name = 'cas' AND event_time > now() - INTERVAL 1 HOUR
GROUP BY event_type
ORDER BY p99_ms DESC;
```

Retries since server start. `CASRequestReissue` counts every retry, also one that then succeeded. `CASRequestGaveUp` and `CASBlobPublishGaveUp` count writes that ended without success.

```sql
SELECT event, value
FROM system.events
WHERE event IN ('CASRequestReissue', 'CASRequestGaveUp', 'CASBlobPublishAttemptFailed', 'CASBlobPublishGaveUp')
ORDER BY event
SETTINGS system_events_show_zero_values = 1;
```

Which call fails. `cas_requests_total` counts attempts, so `error` includes attempts that a retry then completed. See [reading `cas_requests_total`](/antalya/cas/operations/monitoring#reading-cas-requests-total).

```sql
SELECT labels['object'] AS object, labels['request'] AS request, labels['outcome'] AS outcome, value
FROM system.dimensional_metrics
WHERE metric = 'cas_requests_total' AND labels['outcome'] IN ('error', 'conflict')
ORDER BY value DESC;
```

Reuse. `CASBlobsReused` counts each use of a blob that was already in the store: the write uploaded nothing for it. A publication whose answer was lost, and whose body the next attempt finds, also counts here. A share near zero on data you write again and again is a finding.

```sql
SELECT sumIf(value, event = 'CASBlobsReused') AS blobs_reused,
       sumIf(value, event = 'CASBlobsWritten') AS blobs_written,
       sumIf(value, event = 'CASBlobsReusedBytes') / nullIf(sumIf(value, event IN ('CASBlobsReusedBytes', 'CASBlobsWrittenBytes')), 0) AS reused_byte_share
FROM system.events
WHERE event IN ('CASBlobsReused', 'CASBlobsWritten', 'CASBlobsReusedBytes', 'CASBlobsWrittenBytes');
```

## Check the pool {#sql-fsck}

`SYSTEM CAS FSCK` checks that every part's blobs and manifests exist, on a running server, without a pause in traffic. It returns one row. Use it when an alert or a symptom points at lost data.

```bash
clickhouse-client --format Vertical --query "SYSTEM CAS FSCK cas"
```

- The scan makes one `GET` per committed part, in one thread. It can run for a long time on a big pool. While it runs, `SYSTEM CAS GC STOP` on this server waits for it: see [how long it runs](/antalya/cas/reference/statements#fsck-duration).
- If the statement fails with an exception, there is no new result: the stored one is older. Read the exception and run it again. A memory limit shows as a retryable `NETWORK_ERROR`: raise `max_memory_usage` for the query.
- Syntax, privileges, every column: [`SYSTEM CAS FSCK`](/antalya/cas/reference/statements#sql-fsck).

### Read the result {#output-fsck}

The server that ran the last scan shows its numbers without a new scan:

```sql
SELECT metric, value FROM system.asynchronous_metrics WHERE metric LIKE 'CASFsck%' ORDER BY metric;
```

| Column | Value | Do |
|---|---|---|
| `status` | `Ok` | Nothing. The scan covered the pool and found no hard finding |
| `status` | `Failed` | Read `first_failure_reason` and the columns below |
| `first_failure_reason` | `ScanPartial` | The scan did not cover every table (`namespaces_unchecked` above `0`). Run it again. Treat only a repeat as a finding |
| `blobs_missing`, `manifests_missing_or_mismatched` | above `0` | Data loss. [Stop `GC` on every server](#hold-gc) first, then change nothing on the pool. [Collect the evidence](#filing-a-bug) and get the per-object list with [`cas-fsck --detail`](/antalya/cas/reference/tools#cas-fsck). Then restore from a [backup](/antalya/cas/operations/backup) |
| `blobs_pending_without_intent` | above `0` | `GC` would delete bodies without warning writers. [Stop `GC` on every server of the pool](#hold-gc) at once, then file a bug. Do not recreate an intent by hand |
| `namespaces_chain_broken`, `gc_runs_corrupted` | above `0` | A table's ref log has a hole, or `GC` refuses its own runs. File a bug. For `gc_runs_corrupted`, see [`GC` refuses its bookkeeping](#gc-bookkeeping-corrupt) |
| `keys_unparsable`, `intents_malformed` | above `0` | Keys that no server writes, or an unreadable catalog entry. Do not delete them by hand. File a bug with the `--detail --verify-intents` output. A `<hash>.publish-<uuid>.tmp` key under `blobs/` is not a bug: see [upgrade](/antalya/cas/operations/upgrade) |
| `checks_failed` | above `0` | A read failed, often a missing right. Fix the store or the rights and run again |
| `blobs_unreferenced` | any | Not a finding: garbage on its way out, and writes in flight. See [the unreferenced counters](/antalya/cas/reference/statements#fsck-unreferenced) |

All columns: [`SYSTEM CAS FSCK` output](/antalya/cas/reference/statements#output-fsck). The last result also feeds the `CASFsck*` metrics: see [the last `fsck`](/antalya/cas/operations/monitoring#pool-statistics-fsck).

## When the server is down {#offline-tools}

When no server can answer, `clickhouse-disks` reads the pool directly. First write its read-only configuration file `inspect.xml`: [how](/antalya/cas/reference/tools#before-you-run). Do not point it at the data directory of a running server on a local disk.

```bash
clickhouse-disks -C inspect.xml --disk cas --query 'cas-fsck --detail'
clickhouse-disks -C inspect.xml --disk cas --query 'cas-gc-dryrun'
clickhouse-disks -C inspect.xml --disk cas --query "cas-inspect '<raw-object-key>'"
```

Flags, output and exit codes: [offline tools](/antalya/cas/reference/tools).

## What to collect before filing a bug {#filing-a-bug}

Collect these before you change anything on the pool. The live views show only the present state. Send them to your support channel.

1. The server version: `clickhouse-client --query "SELECT version()"`.
2. The server log (`clickhouse-server.log` and `clickhouse-server.err.log`) of every server of the pool, for the incident window.
3. The `CAS` disk and storage policy configuration, with the keys and secrets removed.
4. The `system.cas_gc_log` rows of the `gc_round_attempt_id` values involved: `RoundStart`, every `PhaseFinish`, `RoundFinish`.
5. The `system.cas_log` rows of the part name, blob hash or object key involved, around the time of the incident.
6. `system.cas_disks` and `system.cas_gc` from every server of the pool, and `system.cas_pool_members` (one disk per query) from one of them.
7. For a store problem: the `system.blob_storage_log` rows of the disk with a nonzero `error_code`. Also the `CAS*` `ProfileEvents`: from `system.query_log` for one query, or from the `ProfileEvent_*` columns of `system.metric_log` for a time window. Which counters matter, and why `system.events` resets at restart: [key metrics](/antalya/cas/operations/monitoring#key-metrics).
8. A pool check. The `CASFsck*` metrics hold the last result. Run a new `SYSTEM CAS FSCK cas` once the first actions of the incident are done: it lists the whole pool, and a `SYSTEM CAS GC STOP` on this server waits for it. When the server cannot answer, or you need the list of objects: `cas-fsck --detail` ([offline tools](/antalya/cas/reference/tools#cas-fsck)).
9. If you can repeat it: the exact `CREATE TABLE`, `INSERT` and `ALTER` statements that trigger it.

Save a table to a file with `clickhouse-client --format TSVWithNames --query "SELECT * FROM system.cas_disks" > cas_disks.tsv`.

All pages: [overview](/antalya/cas).
