---
description: 'SQL-first CAS debugging: live investigation queries against cas_log/cas_gc_log/cas_gc/cas_disks/cas_pool_members/blob_storage_log, SYSTEM CAS FSCK/GC RUN/GC STOP-START/FORGET, and the offline clickhouse-disks tools for when the server cannot answer.'
sidebar_label: 'Debugging'
sidebar_position: 8
slug: /antalya/cas/operations/debugging
title: 'CAS Operations — Debugging'
doc_type: 'guide'
---

# Operations — debugging {#debugging}

Debugging a content-addressed (`CAS`) incident starts on a **live server**, with SQL: the three
system tables plus `SYSTEM CAS` commands cover reachability checks, forced GC rounds, and
per-object/per-round forensics without ever touching the bucket directly. The offline
`clickhouse-disks` tools at the [end of this page](#offline-tools) are the fallback for when SQL
cannot reach the pool at all — the server is down, or the access is deliberately read-only forensic.

## Investigating on a live server {#live-investigation}

See [monitoring](/antalya/cas/operations/monitoring#system-tables) for the system tables'
grain and general health queries; this section is investigation queries for a specific incident,
not a health dashboard.

### What happened to this part or blob {#part-blob-history}

`system.cas_log` carries one row per writer/GC decision, keyed by `ref_name` (a part name) or
`blob_hash` (a blob's content hash):

```sql
SELECT event_time_microseconds, event_type, status, reason, manifest_id, blob_hash, object_version, gc_round_number, error
FROM system.cas_log
WHERE disk_name = 'cas' AND (ref_name = '<part_name>' OR old_ref_name = '<part_name>')
ORDER BY event_time_microseconds;
```

```sql
SELECT event_time_microseconds, event_type, status, reason, ref_name, gc_round_number, gc_condemn_round_number, error
FROM system.cas_log
WHERE disk_name = 'cas' AND blob_hash = '<algorithm>:<hex_digest>'
ORDER BY event_time_microseconds;
```

`event_type`, `status` and `reason` are the columns to read first; `error` holds the runtime
detail. A `RefMove` row (a committed part renamed in place) carries the new part name in `ref_name` and
the old one in `old_ref_name`, so a search by the earlier name must also match that column. See
[`system.cas_log`](/operations/system-tables/cas_log) for the full column reference.

### A query failed with `CAS_OWNERSHIP_CONFLICT` {#ownership-conflict}

Error code 1039. The committed reference a writer had read was moved, dropped or repointed by another
writer before the writer's own change landed: a rename found the destination name already committed
with other content, the source renamed away, or a live precommit under the destination; a standalone
write into a committed part found the part renamed or dropped meanwhile.

A failed cross-table rename can leave the destination committed. If the source changes after the
destination is published, removing the source can fail with this code, and the destination is kept. Before you
retry, check both names, their namespaces and their manifests. Do not assume the source still refers to the same
part.

The writer must re-resolve the part before trying again. Background work of a replicated table (replication
queue entries) retries on its own and records the message in `system.replication_queue.last_exception`. A
standalone `MergeTree` table has no such queue: read the server log for its merges and mutations. A user command (`ATTACH PART`, `MOVE PARTITION TO TABLE`, `ALTER ... MATERIALIZE`) reports the error
and is rerun by the user. A conflict that repeats on every retry names two parts that really collide
under one name — look at both sides:

```sql
SELECT event_time_microseconds, event_type, status, reason, ref_name, old_ref_name, error
FROM system.cas_log
WHERE disk_name = 'cas' AND (ref_name IN ('<src_part>', '<dst_part>') OR old_ref_name IN ('<src_part>', '<dst_part>'))
ORDER BY event_time_microseconds;
```

`system.errors` counts every refusal under `CAS_OWNERSHIP_CONFLICT`.

### Why GC is not reclaiming {#why-not-reclaiming}

Two questions, in order: is this node's scheduler leading, and did its recent rounds actually fold?

```sql
SELECT server_root_id, is_leader, state, last_success_time,
       dateDiff('second', last_success_time, now()) AS last_success_age_seconds
FROM system.cas_gc WHERE disk_name = 'cas';

SELECT event_time, status, blobs_newly_condemned, blobs_scheduled_for_deletion,
       blob_deletes_answered, blob_delete_failures, is_deletion_suppressed, anomalies
FROM system.cas_gc_log
WHERE event_type = 'RoundFinish' AND disk_name = 'cas'
ORDER BY event_time DESC LIMIT 10;
```

A `NULL` `last_success_time` means this server's GC has not completed a round as leader since it
started. A `0` `is_leader` means this node does not reclaim for this disk now, unless a manual run takes a free lease — check the peer that holds
leadership instead. A steady `blobs_newly_condemned` with `blobs_scheduled_for_deletion` stuck at `0` means objects
are being found but their deletion intents are never confirmed: check `CASGCIntentCreatesUnconfirmed` and
the bucket's rights on `blob-intents/` (see [condemnation and deletion](/antalya/cas/architecture/garbage-collection#condemn-delete)).
A store that refuses an intent create or an intent delete outright fails the round instead: the `RoundFinish` row carries
the store's error in `error`, and the fix is the credential's rights on `blob-intents/` (see
[rights on `blob-intents/`](/antalya/cas/bucket-requirements#deletion-intents)).
A body that `GC` cannot decode is neither condemned nor deleted: `CASGCUndecodableBlobBody` counts it, and the key is in
the log and in a `BlobHeaderValidate` row of `system.cas_log` (see
[a body `GC` cannot decode](/antalya/cas/architecture/garbage-collection#undecodable-body)).
A specific blob's own story — was it ever condemned, spared, or is it not being seen at all — is the
per-blob query in the previous section.

A round that logs `destructive work SUPPRESSED this pass ... frontier INCOMPLETE (0 of 0 namespace(s) proven;
catalog holds N row(s), none walkable/provable: N `Creating`, ...)` found only `Creating` rows in `cas/ref_catalog`:
see [`Creating` rows in the catalog](#creating-catalog-rows).

### Deduplication efficiency and GC progress {#dedup-and-gc-progress}

Deduplication: the payload bytes of all blob references against the payload bytes of the distinct referenced blobs. A ratio above 1 means references share blobs; replicas of one table count as sharing. The figures come from the last adopted fold and are `NULL` when unknown (see [unknown sums](/antalya/cas/operations/monitoring#pool-statistics-unknown-sums)).

```sql
SELECT disk_name, statistics_time,
       blobs_referenced_payload_bytes AS distinct_payload_bytes,
       blob_references_payload_bytes AS referenced_payload_bytes,
       blob_references_payload_bytes / nullIf(blobs_referenced_payload_bytes, 0) AS deduplication_by_bytes
FROM system.cas_gc
WHERE disk_name = 'cas' AND statistics_generation IS NOT NULL;
```

GC progress: the last rounds with their outcome, duration and deletions. A run of `Failed` rounds, or `blob_delete_failures` above `0`, is where to look first.

```sql
SELECT event_time, trigger, status, duration_microseconds / 1000000 AS duration_seconds,
       blobs_deleted, manifests_deleted, blob_delete_failures
FROM system.cas_gc_log
WHERE event_type = 'RoundFinish' AND disk_name = 'cas'
ORDER BY event_time DESC LIMIT 20;
```

### `Creating` rows in the catalog {#creating-catalog-rows}

The first mutating access to a namespace (`CREATE TABLE`, an `INSERT`, a `FREEZE`, a part move) adds its row
to `cas/ref_catalog` as `Creating` and flips it to `Live` once the namespace is created. A row left `Creating`
owns no data, but it stays in the catalog. Once every table of a pool is dropped, such rows alone keep `GC`
from deleting anything: an emptied pool is proven empty only by a catalog with no rows.

`cas-fsck` prints one line per `Creating` row: the namespace, the creator's `server_root_id` and writer epoch,
and what the creator's mount slot says; a slot it cannot read is listed as `unreadable` with the error and counted in `checks_failed`, and the
scan goes on. `namespaces_creating_stalled` counts the `terminal` rows, `namespaces_creating_unproven` the others. The `GC` leader
cancels a row in the catalog cleanup each round runs before its fold. For each cancel it observes as successful
it writes one INFO line; this is not an exact audit of which
actor removed each row. The table says what the leader does; the creating server also cancels its own idle rows,
whatever its slot says (see below).

| Mount slot | What the `GC` leader does | Operator action |
|---|---|---|
| `terminal`: a slot at a later writer epoch than the row's, or at the row's own epoch a `GC` fence or a clean farewell | The next round cancels the row. | None. |
| `live`: a slot at the row's own epoch with no fence or farewell, or at an older epoch, fenced or not (an older slot says nothing about this creator) | Nothing yet. The row turns `terminal` when the creator's server mounts again, which takes a new writer epoch, or when the leader fences its slot at the row's own epoch after watching it unrenewed for longer than the mount lease. | None for a server that comes back or is gone; for a server that keeps running, see below. To clear the rows of a server retired for good at once, drop the member with [`SYSTEM CAS DROP POOL MEMBER`](/antalya/cas/operations/migration#decommission), or offline with `clickhouse-disks --query "cas-drop-member '<server_root_id>'"`: it takes a later writer epoch, which makes those rows `terminal`, and cancels the rows under that server's namespaces itself. |
| `absent` on this read | Does not cancel the row while the slot is absent. | None. |
| `undecodable` | Never cancels the row while the slot does not decode, and warns once per creator per round. | Decode the slot with `cas-inspect '<pool prefix>/gc/server-roots/<server_root_id>/mount'`. |

A store error reading one creator's slot keeps that creator's rows for the round, with one warning, and the
cleanup goes on with the other rows.

A foreground refusal under a `Creating` row (a table drop or a table open that finds one) names the creator's
root, its writer epoch and the state of its mount slot, so you can tell a regressed slot from a live creator.

A cold admission that fails after it wrote the row, on a server that keeps running, leaves the row `live`.
That server cancels the row itself on a later tick of its `GC` scheduler, leader or not, once no statement on
that server is creating the same namespace. Each such cancel writes one INFO line. Until then `cas-fsck` lists the row with its slot `live`, and when no other row is
walkable, the `GC` warning `destructive work SUPPRESSED` counts it among the `Creating` rows. What to do
depends on whether the namespace is still wanted:

- **Still wanted.** Run the statement again on the same server. If the row is still there, the retry finds it
  under its own writer epoch and finishes the creation; if the server already cancelled it, the retry creates
  the namespace afresh. This holds for an `INSERT` into the same table and for a `FREEZE` with the same
  `WITH NAME`: each resolves the same namespace again.
- **Abandoned.** A retried `CREATE TABLE` without a `UUID` clause gets a new table UUID, and a `FREEZE` without
  `WITH NAME` takes the next backup number, so each retry writes a new namespace and leaves the old row. The
  server cancels that row on a later `GC` tick. A server that is read-only for the disk, has `GC` disabled or
  has it stopped with `SYSTEM CAS GC STOP` does not, and the row stays until the server restarts or `GC` fences
  its slot. To clear it then, restart that server; when the server is gone for good, drop the member as in the
  table above.

### GC refuses its bookkeeping {#gc-bookkeeping-corrupt}

The refusals below fail a round with `CORRUPTED_DATA`, and each message except the pre-fold drain one ends with
`GC bookkeeping is corrupt: GC stops reclaiming on this pool; stored data is not affected. See /antalya/cas/operations/debugging#gc-bookkeeping-corrupt in the CAS documentation`.

| Message starts with | What GC found |
|---|---|
| `CAS GC: the adopted fold seal (generation <g>, attempt <a>) is missing under a live gc/state` | `gc/state` names a fold seal that is absent. `cas-gc-dryrun` fails with `CORRUPTED_DATA` and the same text after its `cas-gc-dryrun:` prefix when `gc/state` did not change during the read. `cas-fsck` counts it in `checks_failed` when two reads of `gc/state` name the same absent seal |
| `CAS GC pre-fold drain: adopted parent seal (generation <g>, attempt <a>) is missing` | The same absent seal, as a GC round reports it: the round checks the seal before its fold |
| `CAS GC baseline guard: table <ns> has snapshot <id> but no surviving log` | A table has no sealed fold cursor, and its logs at or below its snapshot are gone |
| `CAS GC fold: namespace <ns> sealed a cursor at <id> that does not close the run it walked` | A sealed cursor disagrees with the logs the round walked |
| `CAS GC fold: <n> ref transaction(s) folded and merged into the round buffers but NONE of their blob deltas reached a shard reducer` | A folded transaction reached no reducer |
| `CAS GC fold: the round sealed coverage over <n> ref log(s) but only <m> fully folded` | The coverage a round would seal exceeds what it folded |
| ``CAS source-edge run `<key>` of GC shard <n>: the row of blob <b> source <s>`` | A run the adopted fold seal inherits breaks a row rule (a blob of another shard, rows out of order, a sentinel row or an active edge at the wrong key, a condemned row stamped after the parent round); the key, shard and row name what to inspect with `cas-inspect` |
| ``CAS GC shard <n> (source-edge run `<key>`): its rows hold``, ``CAS GC shard <n> (no source-edge run): its rows hold`` | The condemned rows the adopted fold seal inherits for a shard differ from the seal's summary of that shard; the message gives both counts. A shard with several runs lists them as `` `<key>`, `<key>` `` |

[`SYSTEM CAS GC REBUILD FORCE`](#sql-gc-rebuild) on the server that holds the GC lease writes a new baseline. It reads
the holds of the adopted fold seal and none of its runs. When that seal is missing or does not decode, as in the first
row, the rebuild fails too and says the pool must be recreated.

Collect what [What to collect before filing a bug](#filing-a-bug) lists before you change anything on the pool.

### What one GC round did {#gc-round-detail}

Every round attempt writes a `RoundStart` row, one `PhaseFinish` row per phase reached and a `RoundFinish` row to
[`system.cas_gc_log`](/operations/system-tables/cas_gc_log), correlated by `gc_round_attempt_id`. A phase row carries
that phase's `duration_microseconds`, `ProfileEvents` and `phase_metrics`. One attempt in order:

```sql
SELECT event_type, phase_number, phase, status, duration_microseconds
FROM system.cas_gc_log
WHERE gc_round_attempt_id = '<gc_round_attempt_id>'
ORDER BY event_time_microseconds;
```

### Who holds the mount {#who-holds-mount}

```sql
SELECT pool_id, server_root_id, is_local, hostname, process_id, state, writer_epoch,
       lease_renewal_number, lease_expiration_time
FROM system.cas_pool_members
WHERE disk_name = 'cas'
ORDER BY is_local DESC, server_root_id;
```

Every `server_root_id` sharing the pool shows up here, not just this node's own. A `state` other
than `Live` (`Expired`, `Terminated`, `Fenced`, `Retired`, `Corrupt`) on a member that should be up is the first
thing to check before assuming a lease problem is this node's own. The table lists slots only: this node's own
disk state, lease renewal and wedged namespaces are in `system.cas_disks`, and GC leadership is in `system.cas_gc`,
each read on the node it describes.

### Trace a renewal through remount {#trace-renewal-remount}

Nontrivial mount recovery is represented by aggregate `MountLeaseRenew` and `MountRemount` rows,
not by one warning per physical request. Query both event types in one timeline:

```sql
SELECT event_time_microseconds, event_type, status, reason,
       server_root_id, writer_epoch, lease_renewal_number, lease_write_id,
       attempts, remount_number, error
FROM system.cas_log
WHERE disk_name = 'cas'
  AND event_type IN ('MountLeaseRenew', 'MountRemount')
ORDER BY event_time_microseconds;
```

A renewal that recovers after one or more physical attempts produces one `MountLeaseRenew` row when
it settles. `attempts` is the number of write attempts the logical renewal sent; reads that settle an attempt are
not counted.
Interpret the rows as follows:

- `status = 'Ok'` means a renewal landed after a retry or a settling read, in the same epoch.
  Writes are re-admitted only if it left more than `2 × envelope + safety_margin` of lease.
  `reason` says how: `OutcomeReadBack` means an exact `GET` proved a landed request;
  `AttemptRetried` means a later identical physical `PUT` completed and the response itself proved it.
- `status = 'Conflict'`: an exact resolve read found another body. `reason` names it:
  `SlotFenced` (a GC-fenced body), `SlotStateUncertain` (the same writer epoch advanced past this renewal's sequence), `HolderEpochNewer`
  (a successor epoch), `HolderForeign` (a foreign holder), or `ObjectAbsent` (the mount slot is absent:
  the pool directory was removed or renamed out of band, or a decommission of an older version deleted the slot;
  a decommission of this version keeps it).
- `status = 'Failed'` carries the decisive `reason`:
  - `LeaseDeadlineExceeded`: a bounded renewal only. The confirmed lease's own safety margin, not
    the request policy, ran out first. Check object-store latency or `BOOTTIME` advancement first.
  - `RequestDeadlineExceeded`: a bounded renewal only. The configured request window
    (`cas_request_window_ms`, default 120 s) ran out first.
  - `OutcomeUnresolved`: every attempt was ambiguous and none settled before the operation gave up.
  - `ServerStopping`: a renewal in flight was cancelled by shutdown or a remount park request;
    expected during graceful shutdown.
  - `FenceLost`: another local fence loss or a terminal lifecycle transition closed admission while
    the operation was active.
  - `ErrorPermanent`: a local failure or, for a bounded renewal, a store answer proving the write never
    applied. The background renewal sends a refused write again.
  - empty: the renewal ended through a path that assigned no reason. That is a defect to report with
    the surrounding rows, not an operator condition.

  Do not collapse these into a generic timeout: the action differs by reason, and only
  `LeaseDeadlineExceeded` and `RequestDeadlineExceeded` are about a deadline.
- A following `MountRemount` row names the whole-chain `remount_number`. An `Ok` row
  restored `Live` under the reported fresh `writer_epoch`; a `Failed` row's `error` starts with the
  step where that whole-chain attempt stopped.

Use deltas of the mount counters from
[monitoring](/antalya/cas/operations/monitoring#mount-renewal-remount-counters) with these rows to check completeness:
a recovered blip writes an `Ok` `MountLeaseRenew` row and increments neither `CASMountLeasesLost` nor
`CASMountRemountsFailed`; a terminal operational loss increments `CASMountLeasesLost` once, then each whole-chain
attempt writes one `MountRemount` row, and each failed attempt increments `CASMountRemountsFailed`.

### Slow inserts, store latency, retries and reuse {#slow-inserts-latency}

Start from the slowest `INSERT` queries and the CAS counters each one raised. `S3WriteMicroseconds` sums the time of all
writer threads, so it can exceed `query_duration_ms`.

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

Where one of these queries spent its time, by `system.cas_log` event. A `BlobProbe` row exists only for a blob `HEAD`
that needed retries or gave up. A `ManifestRead` row exists only for a read
that failed. See [event types](/operations/system-tables/cas_log#event-types).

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

Object-store latency as this server sees it: the mean time of an S3 call since the server started. The counters are
server-wide, not only CAS, and a mean hides a slow tail.

```sql
SELECT round(sumIf(value, event = 'S3ReadMicroseconds') / nullIf(sumIf(value, event = 'S3ReadRequestsCount'), 0) / 1000, 1) AS mean_read_ms,
       round(sumIf(value, event = 'S3WriteMicroseconds') / nullIf(sumIf(value, event = 'S3WriteRequestsCount'), 0) / 1000, 1) AS mean_write_ms,
       round(sumIf(value, event = 'S3HeadObjectMicroseconds') / nullIf(sumIf(value, event = 'S3HeadObject'), 0) / 1000, 1) AS mean_head_ms
FROM system.events
WHERE event IN ('S3ReadMicroseconds', 'S3ReadRequestsCount', 'S3WriteMicroseconds', 'S3WriteRequestsCount',
                'S3HeadObjectMicroseconds', 'S3HeadObject');
```

The tail of the calls the disk logged, per operation, from `system.blob_storage_log`. The query needs that log
enabled in the server config; without it the table can be missing and the query fails with `UNKNOWN_TABLE`. A batch delete writes one row per key with the call time divided by the number of keys, so its quantiles
are not the time of one call:

```sql
SELECT event_type, count() AS calls,
       round(quantile(0.5)(elapsed_microseconds) / 1000, 1) AS p50_ms,
       round(quantile(0.99)(elapsed_microseconds) / 1000, 1) AS p99_ms
FROM system.blob_storage_log
WHERE disk_name = 'cas' AND event_time > now() - INTERVAL 1 HOUR
GROUP BY event_type
ORDER BY p99_ms DESC;
```

Retries since server start. `CASRequestReissue` counts a retry by the request engine, also one that then succeeded.
`CASRequestGaveUp` and `CASBlobPublishGaveUp` count writes that ended without success.

```sql
SELECT event, value
FROM system.events
WHERE event IN ('CASRequestReissue', 'CASRequestGaveUp', 'CASBlobPublishAttemptFailed', 'CASBlobPublishGaveUp')
ORDER BY event
SETTINGS system_events_show_zero_values = 1;
```

Which call fails. `cas_requests_total` counts attempts, so `error` includes attempts that a retry then completed. See
[reading `cas_requests_total`](/antalya/cas/operations/monitoring#reading-cas-requests-total).

```sql
SELECT labels['object'] AS object, labels['request'] AS request, labels['outcome'] AS outcome, value
FROM system.dimensional_metrics
WHERE metric = 'cas_requests_total' AND labels['outcome'] IN ('error', 'conflict')
ORDER BY value DESC;
```

Reuse. `CASBlobsReused` counts each use of a blob body that was already in the store, so a part write uploaded nothing for
it. A publication whose answer was lost, and whose body the next attempt finds, also counts here. A share near zero on data you write repeatedly is a finding.

```sql
SELECT sumIf(value, event = 'CASBlobsReused') AS blobs_reused,
       sumIf(value, event = 'CASBlobsWritten') AS blobs_written,
       sumIf(value, event = 'CASBlobsReusedBytes') / nullIf(sumIf(value, event IN ('CASBlobsReusedBytes', 'CASBlobsWrittenBytes')), 0) AS reused_byte_share
FROM system.events
WHERE event IN ('CASBlobsReused', 'CASBlobsWritten', 'CASBlobsReusedBytes', 'CASBlobsWrittenBytes');
```

The same split for one query:

```sql
SELECT event_type, count() AS blobs, sum(payload_bytes) AS payload_bytes
FROM system.cas_log
WHERE query_id = '<query_id>' AND event_type IN ('BlobWrite', 'BlobReuse')
GROUP BY event_type;
```

## SQL commands for live diagnosis {#sql-commands}

### `SYSTEM CAS FSCK` {#sql-fsck}

The online consistency check — unlike the offline tools below, this runs against a disk the server
already has **mounted and serving traffic**. The scan rechecks a missing blob before it reports it, so it needs no
quiesce. Counters come from different moments of the scan:

```sql
SYSTEM CAS FSCK cas;
```

Returns one row. `clickhouse-client` prints it as one line without column names. For named columns, run `clickhouse-client --format Vertical --query "SYSTEM CAS FSCK cas"`. A `FORMAT` clause after a `SYSTEM` statement is a syntax error, for every `SYSTEM` statement: set the format in the client, as shown. The columns, with their meaning, are in [command output](#output-fsck). `status` is `Ok` when
the scan covered every namespace and has no hard finding, else `Failed`. `first_failure_reason` names the first hard
finding, and is `ScanPartial` when the scan was incomplete and no hard finding came first. The `SYSTEM` form
returns the row whatever the verdict. `cas-fsck` throws on most hard findings, but not on stale references: see the exit code note in [offline tools](#offline-tools).

`blobs_missing` and `manifests_missing_or_mismatched` are the columns that mean data loss. The other hard findings are
`namespaces_chain_broken`, `gc_runs_corrupted`, `keys_unparsable`, `intents_malformed`, `checks_failed`,
`blobs_pending_without_intent` and `blobs_with_stale_references` (`NULL` in the SQL scan). `namespaces_unchecked` counts
namespaces the scan could prove neither way, for example because the checkpoint changed during the scan; the scan is
then partial. Rerun it and treat only a repeat as a finding.
This summary-only form has no per-object `--detail` equivalent yet — for that, the offline `cas-fsck --detail`
below is still needed.

The disk name is required: `SYSTEM CAS FSCK` without it is a syntax error. The scan lists the pool (the namespace
tree, `blobs/`, `blob-intents/` and the manifests), reads the ref logs, reads the manifest of every committed part and
rechecks findings with fresh reads. Run it on demand, not as a frequent poll.

#### How long it runs and what it blocks {#fsck-duration}

The scan runs in one thread and sends its requests one after another. It makes one `GET` per committed part, so the duration grows with the number of parts. For a lower bound, multiply the number of parts by the `GET` latency of your store, and add the time of the `LIST` pages. The scan also reads the ref logs and their checkpoints, so the real time is longer. Measure it on your pool before you rely on it.

The statement has no partial mode and no progress column. It returns one row when the scan ends. The server log gets a progress line at most every 30 seconds and one line when the scan ends (`cas-fsck: scan finished in <seconds> s`), from the logger `ContentAddressedMetadataStorage`. The lines start with `cas-fsck:`.

While the scan runs, the disk's lifecycle lock is held on this server:

| Action | During the scan |
|---|---|
| A second `SYSTEM CAS FSCK` for the same disk | Waits until the scan ends, then runs a full scan |
| `SYSTEM CAS GC STOP`, `GC START`, `FORGET` for the same disk | Wait until the scan ends |
| `KILL QUERY` on a waiting statement | Has no effect. The statement keeps waiting |
| Inserts, merges, selects, background `GC` rounds, `GC RUN`, `GC REBUILD`, the lease renewal | Not blocked |

`KILL QUERY` and the query setting `max_execution_time` stop a running scan. The scan checks the query between requests, but not inside a catalog read, so it ends within a few requests of the stop. The statement fails with `QUERY_WAS_CANCELLED` or `TIMEOUT_EXCEEDED`. It publishes no report: the last report and the `CASFsck*` gauges stay as they were, and `CASFsckRunsFailed` does not count the run. The lifecycle lock is held until the scan ends, so the waiting statements in the table above proceed only then.

- Run it off-peak, or from a spare replica.
- Do not start it during an incident where you may need `GC STOP`: the statement would wait until the scan ends. If a scan is running, `KILL QUERY` on it ends the scan, and the waiting statements proceed.
- Start it from `clickhouse-client` with a raised `receive_timeout`, or in the background of a shell.
- To bound the scan, set `max_execution_time` on the statement.
- For `--partial` output, use the offline `cas-fsck` (see [offline tools](#offline-tools)).

After a scan, the `CASFsck*` gauges exist only on the server that ran it and reset at a restart; see [the last `fsck`](/antalya/cas/operations/monitoring#pool-statistics-fsck).

### Reading the unreferenced counters {#fsck-unreferenced}

`blobs_unreferenced` is the total of present blobs that no ref names. These three fields count common classes of it. They do not partition it: unchecked blobs, standing rows with a present body, rejected tokens and stale edges can fall outside all three:

| Field | Meaning | Reclaimable? |
|---|---|---|
| `blobs_unreferenced_scheduled_for_deletion` | The blob has a condemned row in the deletion pipeline. | Normally. A candidate can still be spared, replaced or delayed. |
| `blobs_awaiting_fold` | `GC` has not folded the drop of the last reference yet, or no `GC` round has run. | Normally. Not a blob whose every source edge names a missing manifest: a default scan counts it here, and `--detail` counts it in `blobs_with_stale_references`. |
| `blobs_unaccounted` | The blob is outside the `GC` view. Transient for a blob created and dropped between two rounds. | Not promised. Investigate when the count persists across rounds. |

`blobs_unreferenced` is an estimate of the garbage, valid only for a complete, successful scan. Some of it may belong to writes in flight, and nothing here promises reclamation.
No field counts the bytes of a single class. The bytes of all unreferenced blobs are estimated by
`blobs_listed_stored_bytes - blobs_reachable_stored_bytes`, which has weaker coverage gates than the counts. While `GC` is stopped, `blobs_awaiting_fold` grows as parts are dropped.

A read of `SYSTEM CAS FSCK` that hits the query's memory limit is retried until its request window (`cas_request_window_ms`, 120 s by default) ends, then fails with a retryable `NETWORK_ERROR` that names the memory error. A scan under a held limit takes about two minutes per failed read and reports the failure as a failed check or an unchecked namespace, not as `MEMORY_LIMIT_EXCEEDED`. `KILL QUERY` and `max_execution_time` stop the retries after the attempt in flight. Raise `max_memory_usage` for the query and run it again.

### Reading the intent classes {#fsck-intent-classes}

A scan of the whole pool lists `blob-intents/` and classifies each intent from its key alone: it counts the
keys that parse (`intents_listed`) and flags the ones that do not (`intents_malformed`). It sends no request per
intent. It deletes no intent and no body, and it decides nothing from an absent body: a deletion intent outlives its
body until a later `GC` round. A scan with `--namespace` lists no intents.

The one place a default scan reads an intent is a `pending` row of `GC`, the only state from which `GC` deletes a
body without reading the intent again. For each `pending` row whose token has a canonical identity, the scan sends one
`GET` of the intent, whether or not the body is present or referenced. When the intent is absent it sends a `HEAD` of the body and,
if the body is still there, reads `gc/state` once more before it reports. Only a complete second read clears the
row: when the seal it names is missing or a run fails its checksum, the scan reports `checks_failed` with the reason
`inconclusive`. The first read of the `GC` snapshot is taken again, a bounded number of times, when the fold seal
`gc/state` names is absent, or when a seal or run is refused and `gc/state` moved since: a newer round may have pruned
it. Under a `gc/state` that did not move, an absent seal is counted in `checks_failed` and a refused seal or run in
`gc_runs_corrupted`. A `gc/state` that moved at every read is counted in `checks_failed`. An unreferenced blob whose
shard's rows were not read is not examined: under `--detail` its row is `unchecked`. While a namespace is unchecked or chain-broken, an object that looks unreferenced is also `unchecked` under `--detail`: that namespace may reference it. A referenced body is not counted in the backlog classes. A default scan does not see an intent whose bytes are not the
intent record, nor an intent over a replaced or absent body: those need `cas-fsck --verify-intents`, which sends a
`GET` for every intent and a `HEAD` of the body for each valid record (up to two requests per intent, on top of the reads for `pending` rows, body probes and rereads; raise `--timeout` for a large pool). `GC` does not
accept an intent with other bytes as a confirmation.
`SYSTEM CAS FSCK` never verifies intents.

| Class | State | Finding? | Action |
|---|---|---|---|
| `intents_listed` | A key under `blob-intents/` that parses | No | None. A count, not a verdict |
| `intents_current` | `--verify-intents` only. The body now at the blob's key is the incarnation the intent names | No | None. The intent of a `pending` row, or of a blob that is referenced again |
| `intents_replaced` | `--verify-intents` only. The body now at the key is another incarnation | No | None. `GC` removes the intent once no part references the blob; until then it stays |
| `intents_body_gone` | `--verify-intents` only. No body at the key | No | None. This is the normal state of a deleted blob until `GC` removes the intent |
| `intents_malformed` | The key is not an intent key; with `--verify-intents` also: the bytes are not the intent record | **Yes**: the report is unclean and `cas-fsck` exits 1 | No build writes such an object. Keep the key from the `--detail` output and file a bug; do not delete it by hand while `GC` runs |
| `checks_failed` | A read of an intent (a `pending` row's, or any with `--verify-intents`) or a `HEAD` of its body failed, the body's token has no canonical identity, the fold seal `gc/state` names is absent, `gc/state` moved at every read of the `GC` snapshot, or `gc/state` is below generation 4, which every `GC` round refuses, so the `pending` rows were not checked; a creator's mount slot that could not be read also counts | **Yes**: the report is unclean and `cas-fsck` exits 1, naming the first failure | The scan could not check what it was asked to. A denied `GET` or `HEAD` of one object lands here. A denied `LIST` of `blob-intents/` fails the whole scan with the store's error, and no summary is printed. Fix the store or the credential's rights and run again |
| `blobs_pending_without_intent` | A `pending` row, its intent absent, its body present with the row's token | **Yes**: the report is unclean and `cas-fsck` exits 1 | `GC` would delete this body without warning any writer. Stop `GC` on every server of the pool before you scan again, and report it with the `--detail` output. The scan repairs nothing |
| `blobs_pending_intent_absent` | A `pending` row, its intent absent, and its body gone or replaced (or the row moved on while the scan ran) | No | None. The row is about to become `standing` or to move; nothing is at risk |
| `blobs_pending_token_rejected` | A `pending` row whose token has no canonical identity, so no intent key exists for it | No | None. `GC` never deletes such a body |
| `blobs_standing_present` | A `standing` row, with the body present again under the row's token | No | `GC` records it and deletes nothing. The scan does not read the intent of a `standing` row. Investigate only if it persists |
| `legacy_markers` | A `.meta` object beside a body, left from the marker protocol | No | None needed: nothing reads it. `cas-migrate-pool` removes them; `cas-fsck --fix legacy-markers` removes any that remain. It is the only fix mode |

On a local object storage, which `cas-fsck` opens read-only and which then refuses every delete, `--fix
legacy-markers` is refused before the scan; run `cas-migrate-pool` instead, which removes the markers of a migrated
pool. `--fix legacy-markers` deletes each marker with a `HEAD` followed by a delete conditional on what the `HEAD` saw;
`cas-migrate-pool` removes markers the same way. Only a key spelled exactly as a marker's is deleted. A marker
replaced between the two requests is left and counted in `legacy_markers_changed`; run the fix again. It
sends through the scan's own read-only operation: no mount, no lease, no write. A refused or unanswered delete
stops the run with an error that carries the count deleted so far, and a rerun continues. `SYSTEM CAS FSCK` never
fixes.

### `SYSTEM CAS GC RUN` {#sql-gc-run}

Runs one round synchronously and returns its result row — driving
a round on demand while watching its outcome interactively is one of the most direct diagnostics
available:

```sql
SYSTEM CAS GC RUN cas;
```

Run it on the GC leader (`is_leader = 1` in `system.cas_gc`). One node leads each pool; a non-leader
returns `status = 'NotLeader'`, zero counts and no error; the lease holder it saw may be a stale incumbent whose lease has not yet expired. On a pool that `cas-migrate-pool` migrated before any GC ran, `gc/state` holds a lease that was
never held, and a manual run takes it at once. A manual run never takes a lease another server holds. It renews its own
lease and takes a free or never-held one, also on a stopped scheduler. It creates an absent `gc/state` only if this scheduler has no earlier observation of it; otherwise it fails with `CORRUPTED_DATA`. A manual run that returns `NotLeader` records no such observation, so it does not protect against a later loss of `gc/state`. Avoid manual runs while GC is held for an investigation, and after `gc/state` was lost.

One row per disk it ran on; the columns are in [command output](#output-gc-run). `status` is `Ok`, `NotLeader` or `TooFewChanges`; a failed round raises its exception.
`gc_round_attempt_id` joins the row to the round's rows in `system.cas_gc_log`. `blobs_pending_delete` describes the pipeline after the
round and is `NULL` unless `status = 'Ok'`. To see a drain end, wait for `blobs_condemned = 0` in `system.cas_gc` after an `Ok` round. `status` is part of the node-local
result only, not of the status an `ON CLUSTER` run returns. Omitting
the disk name runs one round on each content-addressed disk of the node in turn. A read-only or `GC`-disabled disk throws, possibly after earlier disks already ran. Name the disk, and read its log before you repeat. A manual run executes
regardless of `SYSTEM CAS GC STOP` — `STOP` pauses only the background scheduler. The run is synchronous, and on a large backlog its ref intake
can exceed 30 minutes: the 30-minute slice bounds only its second pass. If the client's `receive_timeout` (300 s by default) expires first, the client
disconnects but the round continues and may delete: run it with a larger `receive_timeout`.

### `SYSTEM CAS GC STOP` / `START` {#sql-gc-stop-start}

Pause the background scheduler of one server while investigating a suspect object, then resume it. One
stop does not protect the object. Other servers can take over `GC` leadership, and a manual `SYSTEM CAS GC RUN` still runs on a stopped scheduler. A restarted server starts its scheduler again. `SYSTEM CAS GC REBUILD` is refused on a stopped scheduler.

To keep an object from being condemned or deleted during an investigation:

1. Stop `GC` on every server that can lead the pool, and make sure nobody runs `GC RUN`.
2. Wait until each `STOP` returns. It waits for the round in flight.
3. Check that `system.cas_gc` shows `Stopped` on every one of them. Write down which servers you stopped.
4. Do not restart servers while you investigate.
5. When you finish and have clearance to let deletion go on, run `START` on exactly the servers you stopped. Do not start others.

On each server:

```sql
SYSTEM CAS GC STOP cas;
-- investigate, e.g. cas-inspect a specific blob's raw key
SYSTEM CAS GC START cas;
```

`STOP` is idempotent and stops-in-place (the same scheduler instance resumes on `START`, keeping its
`gc_id` and lease-observation history); it works even on a not-live disk. A background
round whose final intake poll sees the request ends its ref intake at the next step. After the intake that round deletes no blob bodies, deletion intents, ref logs, manifests or snapshot generations. Catalog rows cleaned up before the fold may already be erased. A round already past its final intake
poll finishes normally, deletes included. `STOP` waits for the request in flight and for the rest of that round. The next round continues from the cursors the
stopped one reached. `STOP` does not interrupt a manual `SYSTEM CAS GC RUN`; it waits until that round ends.

`STOP` signals the scheduler's round before it waits for any other lifecycle command (`FSCK`, `START`, a manual `RUN`), so a running rebuild ends at its next stop check even when those are queued. This is a promise about the round that runs when `STOP` arrives, not about when the query returns.

- **Known limit.** Two `START` commands, a rebuild and a manual round issued during one `STOP` can admit a round after `STOP`'s first signal. `STOP` can then wait for that round, and a rebuild has no time limit. Run `STOP` again to cancel it. Any other lifecycle command that runs between that `START` and `STOP`, `FSCK` included, delays `STOP`'s second signal the same way.
- **State while it ends.** From the signal until the round ends, `system.cas_gc` shows `state = 'Running'` and `gc_stopped_since` `NULL`. `is_leader` can read 0 or 1 until the round is joined.
- **A waiting manual round is not cancelled.** It runs its own round once the rebuild ends.
See [a stop request](/antalya/cas/architecture/garbage-collection#phase-8-fold-ref-intake) for what a stop does not interrupt. See the [operational surface](/antalya/cas/architecture/garbage-collection#operational-surface)
table for the full command list.

### `SYSTEM CAS GC REBUILD` {#sql-gc-rebuild}

Rebuilds the reference accounting of the GC from the ref logs, the ref snapshots and the part manifests they name.
Run it when regular rounds fail on their own bookkeeping: `gc/state` does not decode, `gc/state is absent on a pool
with GC history; run SYSTEM CAS GC REBUILD`, or a refusal from [GC refuses its bookkeeping](#gc-bookkeeping-corrupt).

```sql
SYSTEM CAS GC REBUILD FORCE cas;
```

- **Where.** On the server that holds the GC lease: its `gc_id` equals `leader_gc_id` in `system.cas_gc`, and `leader_gc_id` can be empty or stale. The scheduler there must be running, so run `SYSTEM CAS GC START` first. When `gc/state` is absent or
  does not decode, no server holds the lease: run it on any one server. Two servers that rebuild a lost state at once
  write the same generation and attempt, and the slower one can fail with `CORRUPTED_DATA`. With `ON CLUSTER` the command returns the distributed DDL status, so run it once, on one server.
- **Answer.** One row with `status = 'Queued'`; the columns are in [command output](#output-gc-rebuild). The command
  does not wait. The scheduler runs the rebuild as its next round, with `trigger = 'Rebuild'`.
- **The pool stays in service.** Reads, inserts and merges go on. No regular round runs on the pool until the
  rebuild round ends.
- **Progress.** `system.cas_gc` shows `trigger = 'Rebuild'` and the live `phase`. The outcome is the `RoundFinish` row
  with `trigger = 'Rebuild'` in `system.cas_gc_log`. The figures of the new baseline are in `phase_metrics` of that
  round's `ReplayOwners` row.
- **Waiting.** The request waits in memory until the scheduler's next tick takes it. A second command joins the
  queued request: the flags are OR-ed, and the answer shows the result in `is_forced`. The server log line of the
  command says when it joined.
- **Not kept.** A queued request is one attempt. Each of these drops it with one warning in the server log,
  ``CAS GC rebuild on disk '<disk>': the queued request is dropped: <reason>``, with `(FORCE)` after `request` when
  the request was forced: `SYSTEM CAS GC STOP` (reason `GC STOP`); `SYSTEM CAS FORGET` (`the pool is being
  forgotten`, or `the pool is terminal or being forgotten` when the scheduler's loop sees the intent first); a
  terminal pool (`the pool is terminal or being forgotten`); a server shutdown or the disk's teardown (`teardown`); a
  scheduler that failed to start (`the scheduler failed to start`). A request the scheduler took and then could not
  run is logged when the round ends: `the rebuild did not run`, with the refusal, or because this server no longer
  holds the GC lease. A round that fails after it started logs `the request is dropped`. Only the death of the
  process loses the request without a line. Run the command again. A rebuild stopped before its commit request
  leaves `gc/state` as it was. Once the commit request was sent, the new baseline may be adopted although
  the round reports `Cancelled`; neither that row nor `last_success_time` shows it.

The `phase_metrics` keys of the rebuild's `ReplayOwners` row:

| Key | Meaning |
|---|---|
| `namespaces_read` | Tables whose ref chain the rebuild replayed. |
| `gc_shards` | GC shards of the pool. |
| `refs_committed` | Committed parts counted. |
| `precommits_live` | Unfinished parts counted. |
| `blob_references` | References from those parts to blobs. |
| `adopted_seal_generation` | Generation of the fold seal the rebuild read holds from. Absent when it read none. |
| `is_forced` | `1` when the rebuild ran with `FORCE`: the command had it, or a request it joined had. |
| `is_baseline_absent` | `1` when the rebuild found no earlier fold seal and carried no hold forward. |

When `FORCE` is needed:

| `gc/state` | Without `FORCE` | With `FORCE` |
|---|---|---|
| Absent | queued | queued |
| Does not decode | queued | queued |
| Readable, its lease free or held by this server | refused | queued |
| Readable, its lease held by another server | refused | refused |
| Of a newer format, or below generation 4 | refused | refused |

What the rebuild does:

- It reads each table's ref log up to the end it found when it started reading that table, then commits.
- When `gc/state` is readable and names a fold seal, written by a regular round or by an earlier rebuild, it counts
  each table at the position that seal folded it to: the parts at the end, minus the changes written after that
  position. The table keeps that position, so the next regular round folds the records after it as it would without
  the rebuild: it releases the parts removed there and counts the parts added there. A table created after that seal
  has no position: the rebuild counts none of its parts, and the next round folds it from its first record, removals
  included.
- It counts a table at the end of its chain instead, and moves its position there, in these cases:
  - `gc/state` is absent, does not decode, or names no fold seal yet;
  - the last regular round held the table;
  - a record after the table's position does not decode, or the records after it do not lead to the end the replay found;
  - the manifest of a part removed after that position does not decode, or is absent and the part was committed, so
    the next round could not release the part. A missing manifest of an unfinished part is skipped, as a regular round
    skips it.

  Each case logs a WARNING ``CAS GC rebuild: namespace '<ns>' is rebuilt at the end of its ref chain``, with the
  reason at its end. In the first two cases it is logged only for a table that the fold seal names and that has
  records after the seal's position.
- A failed store read does not move a table to the end of its chain: the rebuild fails with the store's error, and the
  operator runs the command again. The same holds for a record, manifest or fold seal in a newer format, until the
  server is upgraded.
- It reads the manifest of every committed part at the end of the chain, also one added after the table's position.
  A missing one refuses the rebuild; see the errors below.
- It counts a reference for every committed and unfinished part it counts, from the manifests they name.
- It does not count a manifest that no ref log names. The
  [orphan-manifest sweep](/antalya/cas/architecture/manifests-and-refs#orphan-sweep) deletes such a manifest only
  after the table's writer epoch has moved past the manifest's build, and a blob only that manifest names is then
  reclaimed. Until then `cas-fsck` counts the manifest in `manifests_unreferenced` and that blob in
  `blobs_unaccounted`.
- It carries the holds of the newest fold seal that lie past the end of the chain it replayed. A hold at or below
  that end is resolved: the rebuild counted the parts of the table after that position.
- It drops every condemned row, so no blob is pending deletion afterwards. Deletion intents stay. The intent sweep
  and the orphan manifest sweep start from the beginning.
- It deletes nothing and condemns nothing.

What it does not do:

- It does not reclaim a blob body that no reference names after it. `cas-fsck` counts such a body in
  `blobs_unaccounted`.
- For a table it counts at the end of its chain, it does not reclaim a part removed after the table's last regular
  round: no later round sees the removal. Without a fold seal in `gc/state` this is every removal the lost state had
  not folded. The part's manifest and the blobs only it names stay; `cas-fsck` counts them in
  `manifests_unreferenced` and `blobs_unaccounted`. The orphan-manifest sweep deletes such a manifest only once its
  build is below the watermark of its writer's mount lease, and keeps it while that lease is missing, for example
  after the writer's server root is unmounted.
- When the first regular round after the rebuild ends its ref intake at the time slice, it deletes no manifest body,
  and a manifest whose removal it folded stays. Its `RoundFinish` row has `is_deletion_suppressed = 1`, `cas-fsck`
  counts the manifest in `manifests_unreferenced`, and the orphan-manifest sweep deletes it under the rule above. The
  blobs of that part are still reclaimed by later rounds.
- It does not free the body of a `blobs_with_stale_references` blob. It drops the stale edge from the accounting; the bytes stay.

While `gc/state` does not parse, every regular round fails with `CORRUPTED_DATA`, `CANNOT_PARSE_ESCAPE_SEQUENCE` or `TOO_DEEP_RECURSION`. The rebuild treats all three as damaged state and replaces it; a `gc/state` of a newer format is refused (`UNKNOWN_FORMAT_VERSION`). A `DROP TABLE` that moves a table from `Live` to `Removing` fails too, but one that resumes a `Removing` table reads no `gc/state`, and an `Atomic` database can drop the table name and queue the cleanup anyway. Do not use `DROP TABLE` to test for corruption.
Rounds work again once the rebuild commits. A rebuild that stops before its commit leaves the adopted baseline as it was.

The command refuses with an exception and returns no row:

| Message | Cause |
|---|---|
| `Garbage collection is not enabled on this content-addressed disk` | `cas_gc_enabled` is off on this server |
| `Content-addressed disk is opened read-only: GC rebuild is rejected` | The disk has `<readonly>true</readonly>` |
| `CAS GC rebuild refused: GC is stopped on this server; run SYSTEM CAS GC START first` | `SYSTEM CAS GC STOP` ran on this server |
| `CAS GC rebuild refused: gc/state is readable; FORCE replaces a readable baseline` | `FORCE` was not given |
| `CAS GC rebuild refused: the GC lease is held by <gc_id> on server root '<root>'; either another server holds it (run the command there) or this server restarted and another server won the lease (compare gc_id with leader_gc_id in system.cas_gc on each server; leader_gc_id can be empty or stale). REBUILD needs a running scheduler on the lease holder, so run SYSTEM CAS GC START there first` | Another server leads GC, or this server restarted and another server won the lease. Run the command on the server whose `gc_id` equals `leader_gc_id` in `system.cas_gc`, after `SYSTEM CAS GC START` there. If no server has that `gc_id`, the holder restarted and has a new one: keep a scheduler running, its loop takes the lease once the old one stops moving, then run the command there. The server root is named only when this server shows pool statistics that leader wrote |
| An `UNKNOWN_FORMAT_VERSION` error | `gc/state` was written by a newer build (also: it holds a mandatory field this build does not know) or is below generation 4; it is never replaced |

The round fails, and its `RoundFinish` row carries the error:

| Error starts with | Cause | What to do |
|---|---|---|
| `committed ref '<ns>/<ref>' names a missing or invalid part manifest` | A committed part has no readable manifest: data loss. This includes a part committed after the table's last regular round | Run `SYSTEM CAS FSCK` and collect what [filing a bug](#filing-a-bug) lists |
| `live precommit '<ns>/<ref>' names part manifest <key>, which cannot be read` | The manifest of an unfinished part write is missing from the object store. Writers store the manifest before the precommit, so the object was lost after it was written | Run the command again after the writer abandons the part, or after its server mounts the table again and its stale-precommit sweep removes the precommit. If the writer commits the part instead, the next run reports data loss for that ref. Last resort, only when that server never returns and all of its data is to be discarded: `SYSTEM CAS DROP POOL MEMBER` drops every table of that member, so check the [decommission preconditions](/antalya/cas/operations/migration#decommission) first |
| `CAS GC rebuild: the prior fold seal` ... `this pool must be recreated` | The fold seal that `gc/state` adopts is missing or its bytes do not decode | Read the error: `MISSING` means the object is absent; `UNDECODABLE (<error>)` means the bytes were read and do not decode. Keep GC stopped, change nothing on the pool and [file a bug](#filing-a-bug). `FORCE` does not help. A failed read of the seal (access denied, timeout, `SlowDown`) or a seal in a newer format does not give this error: the rebuild fails with the store's error or `UNKNOWN_FORMAT_VERSION`; fix store access or upgrade the server and run the command again |
| `CAS GC rebuild: gc/state names no adopted baseline and the newest fold seal` ... `this pool must be recreated` | The bytes of the newest fold seal do not decode, or it vanished | Read the error: `MISSING` means the object is absent; `UNDECODABLE (<error>)` means the bytes were read and do not decode. Keep GC stopped, change nothing on the pool and [file a bug](#filing-a-bug). `FORCE` does not help. A failed read of the seal (access denied, timeout, `SlowDown`) or a seal in a newer format does not give this error: the rebuild fails with the store's error or `UNKNOWN_FORMAT_VERSION`; fix store access or upgrade the server and run the command again |
| `gc/state changed under the rebuild (a competing writer) — re-run` | Another writer replaced `gc/state` before the commit | Run the command again |
| `CAS request did not complete (CAS GC rebuild: a GC round committed after the rebuild read the adopted fold seal` | A regular round committed between the rebuild's read of the fold seal and its lease | Run the command again |

The rebuild writes `gc/state`, the fold seal and the runs in the format of a regular round. Any server that opens the
pool can lead GC after it.

### `SYSTEM CAS FORGET` {#sql-forget}

Node-local operator assertion that a disk is permanently gone — the "fire marshal" verb for a stuck
disk (a transient/`IdentityLost` pool, an operator-asserted decommission):

```sql
SYSTEM CAS FORGET cas;
```

It is an assertion, not a proof of erasure: the disk stays registered and answers further store-class
access with a typed error, and a server restart re-registers the name. This is different from
[`SYSTEM CAS DROP POOL MEMBER`](/antalya/cas/operations/migration#decommission), which decommissions
one pool *member* across the whole shared pool — `FORGET` only affects this node's
own local view of one disk.

## Offline tools {#offline-tools}

When the server cannot answer — it is down, or the access needs to be read-only forensic against the
bucket directly, or a raw object decode — `clickhouse-disks` runs
these against the pool's backend without a live server. All of them require the disk to be opened with
`<readonly>true</readonly>` in the `clickhouse-disks` config; they must never claim a live server's
mount. `cas-fsck` and the other tools of this build refuse a pool below generation 4: [convert it](/antalya/cas/operations/upgrade) first. Two instances of
the local object-storage backend on one path are not supported, so an offline tool must not run against the
data directory of a server that is running on the local backend.

| Command | Use it for |
|---|---|
| `cas-fsck [--detail] [--timeout N] [--namespace PREFIX] [--partial] [--fix legacy-markers] [--concurrency N] [--verify-intents]` | The same reachability scan as `SYSTEM CAS FSCK`, offline. It prints one summary line of `name=value` pairs; the keys are in [command output](#output-fsck). `--verify-intents` also reads every deletion intent and sends a `HEAD` for the body of each valid record (up to two requests per intent; see [reading the intent classes](#fsck-intent-classes)); it needs a scan of the whole pool, so it cannot be combined with `--namespace`. `--detail` adds a per-object `<class>\t<key>\t<size>` listing (`reachable`, `missing`, `manifest-unreferenced`, `pending-gc`, `awaiting-gc`, `unaccounted`, `stale-edge`, `corrupted-run`, `chain-broken`, `unchecked`, `key-unparsable`, `janitor-pending`, `intent-current`, `intent-replaced`, `intent-body-gone`, `intent-malformed`, `intent-unread`, `pending-without-intent`, `pending-intent-absent`, `pending-token-rejected`, `standing-present`, `legacy-marker`) — the only way to get per-object, not just per-pool, findings. `--timeout`/`--partial` bound a scan on a large pool, the intent loop and the `--fix` loop included; progress goes to stderr: each phase prints a `started` line, periodic count lines and a `done` line, each count with its unit, such as `refs`, `rows` or `keys`; a scan that stops early leaves the interrupted phase as the last line. `--fix legacy-markers` deletes the legacy markers and nothing else, `--concurrency` at a time (default 1); it needs a scan of the whole pool, so it cannot be combined with `--namespace`, and it is refused on a local object storage, where `cas-migrate-pool` removes them |
| `cas-gc-dryrun` | Lists the condemned rows the adopted `gc/state` records, read-only, no lease. Over-reports away from quiescence (does not fold new owner events) — a diagnostic only, never a delete source. The next round sends a delete for a row only after a `HEAD` of its body shows the row's token; a body that is gone, replaced or touched in the round's window, or a round with deletion suppressed or out of budget, changes what is sent. A `Standing` row names its deletion intent, with the intent's size; a row whose token names no intent has no row. The preview sends one `HEAD` per zero marker it examines and emits an `Unreachable` row only when that body exists. It sends no body or intent `HEAD` for condemned rows, and can `HEAD` `gc/state` to confirm a shard refusal or a missing seal. The next round keeps the intent when the body is back under the row's token. The listed keys need not be a subset of what the next round deletes, and an empty list does not show that everything was reclaimed. A GC shard whose runs a round refuses as corrupt adds no row: its shard line is `Failed` with the refusal as `detail`, and the command exits non-zero. A refusal under a `gc/state` that moved meanwhile is not printed: the newer snapshot is read instead. When `gc/state` moves at every read, or vanishes while a read is confirmed, the command prints nothing and fails with `ABORTED`. When `gc/state` names a fold seal that is absent and `gc/state` did not move, the command prints nothing and fails with `CORRUPTED_DATA`. The output lines are described in [command output](#output-gc-dryrun). A drained pool is status 0 with `is_snapshot_adopted=1` and `blobs_previewed=0`; a failure sets status 1 |
| `cas-inspect '<raw-object-key>'` | Decodes one raw object-storage key (as printed by `cas-fsck`/`cas-gc-dryrun`) straight to JSON. A deletion intent key under `blob-intents/` prints the blob and the incarnation it names. A fold seal prints each coverage `last_folded_ref_id` as an object or `null`, plus `never_folded`, and for a `clamped` row `hold` with its reason and offending position |

The program takes one disk as an argument. It reads each command from `--query` or from its prompt. Commands
are not positional arguments. `--namespace` takes a prefix, not a full namespace name. With `--partial`, a scan that reaches `--timeout` prints the counts of the phases it finished with `is_partial=1`. It leaves out the counts of unfinished phases, except a nonzero hard finding (a lower bound), a nonzero `namespaces_unchecked` and the counts of a `--fix` that started before the stop. The command still exits 1, with `TIMEOUT_EXCEEDED` unless a hard finding already failed it.

```bash
clickhouse-disks -C config.xml --disk cas --query 'cas-fsck --detail'
clickhouse-disks -C config.xml --disk cas --query 'cas-fsck --namespace <prefix> --partial --timeout 120'
clickhouse-disks -C config.xml --disk cas --query 'cas-gc-dryrun'
clickhouse-disks -C config.xml --disk cas --query "cas-inspect '<raw-object-key>'"
```

Use a separate configuration file for inspection, with the disk marked `<readonly>true</readonly>` and a `<path>`
the tool can write to. For a local disk, point the disk `path` at the pool of the stopped server, and keep that
server stopped. To read the contents of deletion intents, also pass `--verify-intents`:
`--query 'cas-fsck --detail --verify-intents'`. Without it, a well-formed key skips the body read.

Exit code 0 does not mean the pool is clean. A scan with only stale references reports `status=Failed` and still exits 0.
Automation must check the exit code and the summary line: accept a result only when the line shows a complete
`status=Ok` summary, and treat missing or partial output as inconclusive.

Exit code of a non-interactive `--query`: 1 when any `cas-*` command in it threw (`cas-fsck` throws on
`blobs_missing` and `manifests_missing_or_mismatched`, `namespaces_chain_broken`, `gc_runs_corrupted`, `keys_unparsable`, `intents_malformed`, `checks_failed` and `blobs_pending_without_intent`; `blobs_unreferenced` is a soft count that
includes the GC pipeline and in-flight builds; a `--partial` scan cut short by its deadline also exits 1 with `TIMEOUT_EXCEEDED` unless a finding already failed it; a scan that left a namespace unchecked exits 1 with `BAD_ARGUMENTS` when nothing earlier failed it, the same error as a finding, so only the message on stderr tells them apart), and so does a `cas-*` command given bad arguments,
whatever ran after it; the upstream commands keep `clickhouse-disks`'s "always 0" contract, as does an
unknown command name.

`cas-drop-member` — the offline twin of `SYSTEM CAS DROP POOL MEMBER` — is covered on the
[migration page](/antalya/cas/operations/migration#decommission) alongside the SQL form, since
decommissioning a pool member is a migration/scale-down operation, not an incident-time tool.

## Command output {#command-output}

Columns of `SYSTEM CAS GC RUN`, `GC REBUILD`, `FSCK` and `DROP POOL MEMBER`, and keys of the offline tools `cas-fsck`, `cas-drop-member`, `cas-gc-dryrun` and `cas-migrate-pool`. This section is the one place that lists them. `cas-inspect` prints the field names of the wire format and is not listed.

Rules that hold for all of them:

- A SQL row starts with `disk_name`. `status` is the verdict. For `FSCK`, `status` (`Ok` or `Failed`), `first_failure_reason` and `is_partial` follow `disk_name`. `GC RUN` uses the `status` values of `system.cas_gc_log`; `GC REBUILD` returns `Queued`; `DROP POOL MEMBER` returns `Ok` or `RetirementUnverified`. The shard lines of `cas-gc-dryrun` and the line of `cas-migrate-pool` carry `status` and a `reason_code` that is `None` when there is nothing to add.
- A name is the name of the same fact in `system.cas_gc_log` and `system.cas_log` where one exists.
- Counts are `UInt64`. A flag is a `UInt8` that starts with `is_`. A byte count ends in `_bytes` and says `stored` (bytes as stored, envelope included) or `payload`. A duration ends in `_microseconds`.
- Zero counts and false flags are valid measured values. NULL means no value is available for this row, including unmeasured, unknown, or inapplicable values. Non-nullable coordinates may use documented zero or empty sentinels. Partial-scan counts may be lower bounds.
- An offline tool prints the SQL names in the SQL order as `name=value` pairs on one line, without `disk_name`. A list prints one pair per element. A `NULL` value prints no pair: an absent key means not measured.
- A command that throws returns no row. The exception is documented with the command.

In the tables, a meaning that starts with `SQL result only.` describes a column the offline line does not print. A meaning that starts with `Tool line only.` describes a key the SQL row does not have.

### `SYSTEM CAS GC RUN` {#output-gc-run}

One row per disk. There is no offline tool for it. A failed round raises its exception and returns no row.

| Column | Type | Meaning |
|---|---|---|
| `disk_name` | `String` | Disk the round ran on. |
| `gc_round_attempt_id` | `String` | Id of the attempt. Joins the row to `gc_round_attempt_id` of the round's rows in `system.cas_gc_log` and `system.cas_log`. |
| `gc_round_number` | `Nullable(UInt64)` | Round the attempt tried, as in `system.cas_gc_log`; a `TooFewChanges` round does not commit it. `NULL` when `NotLeader`. |
| `status` | `LowCardinality(String)` | A `status` value of `system.cas_gc_log`. `Ok`: the round folded. `NotLeader`: another server leads. `TooFewChanges`: the round did not fold. `Failed` and `Cancelled` do not occur: a failed or stopped round raises instead. `Queued` is the answer of `SYSTEM CAS GC REBUILD` and does not occur here. |
| `duration_microseconds` | `UInt64` | Duration of the round. |
| `blobs_newly_condemned` | `UInt64` | Blobs condemned by this round. |
| `blobs_scheduled_for_deletion` | `UInt64` | Condemned blobs whose deletion intent this round confirmed. |
| `blobs_deleted` | `UInt64` | Blob deletes answered as removed or already absent. |
| `blobs_already_absent` | `UInt64` | The part of `blobs_deleted` answered as already absent. |
| `blobs_replaced` | `UInt64` | Blob deletes refused because the body is newer than the one the row condemned. |
| `blobs_spared` | `UInt64` | Condemned blobs dropped from the pipeline because a ref names them again. |
| `blob_delete_failures` | `UInt64` | Failed `HEAD` requests, failed deletes and delete jobs the pool refused. |
| `blob_deletes_answered` | `UInt64` | Blob body deletes that got any answer. |
| `manifests_deleted` | `UInt64` | Manifests of removed parts whose delete request returned. A batch delete does not tell removed from already absent. |
| `mounts_fenced` | `UInt64` | Mounts with an expired lease that the round fenced. |
| `anomalies` | `UInt64` | Fold anomalies the round recorded. |
| `blobs_pending_delete` | `Nullable(UInt64)` | Blobs with a confirmed deletion intent in the `gc/state` the round committed, including `standing` rows, whose body is already gone while their intent remains. `NULL` unless `status` is `Ok`. |

### `SYSTEM CAS GC REBUILD` {#output-gc-rebuild}

One row. The command queues the rebuild and returns without waiting: the GC scheduler runs it as its next round, with
`trigger = 'Rebuild'` in `system.cas_gc` and `system.cas_gc_log`. A refusal raises an exception and returns no row.

| Column | Type | Meaning |
|---|---|---|
| `disk_name` | `String` | Disk the rebuild is queued on. |
| `gc_id` | `String` | GC identity of this server's scheduler, which runs the round. |
| `status` | `LowCardinality(String)` | `Queued`: the request is accepted, not done. |
| `is_forced` | `UInt8` | `1` when the queued request is forced: this command had `FORCE`, or a request it joined had. |

### `SYSTEM CAS FSCK` and `cas-fsck` {#output-fsck}

One row, or one summary line. The SQL row never throws on a finding. `cas-fsck` throws on a hard finding, except stale references. A SQL scan runs without `--detail`, `--verify-intents` and slot reads, so the keys marked `Tool line only.` are not in the row.

Hard findings: `blobs_missing`, `manifests_missing_or_mismatched`, `namespaces_chain_broken`, `gc_runs_corrupted`, `keys_unparsable`, `intents_malformed`, `checks_failed`, `blobs_pending_without_intent` and `blobs_with_stale_references`. `status` is `Failed` when one is nonzero or the scan is partial. `first_failure_reason` names the first nonzero one in the order of that list.

Counters come from different moments of the scan, so under writes they are not one snapshot.

A count is `NULL` where the scan did not run the phase that measures it. A scan scoped with `--namespace` lists neither `blobs/` nor the namespace tree nor the intents, so their counts are `NULL`. A scan stopped by its deadline leaves the counts of every phase it did not finish `NULL`. A nonzero hard finding is shown even from a phase that did not finish; it is then a lower bound. `legacy_markers_deleted` and `legacy_markers_changed` count what the fix did before the stop. When the GC snapshot rows could not be read, `gc_runs_corrupted`, `blobs_pending_without_intent` and the counts of the GC classes are `NULL` too, unless nonzero. `blobs_pending_without_intent` is also `NULL`, unless nonzero, when the intent of a `pending` row could not be read, or when the second read of `gc/state` did not settle every suspect row; `blobs_unreferenced_scheduled_for_deletion`, `blobs_pending_intent_absent` and `blobs_pending_token_rejected` are then `NULL` too, since such a row can belong to any of them. When that read returned an inconclusive snapshot, `checks_failed` counts each such row; when the deadline stopped it, the scan is partial and `checks_failed` can stay 0.

| Column | Type | Meaning |
|---|---|---|
| `disk_name` | `String` | SQL result only. Disk the scan ran on. |
| `status` | `LowCardinality(String)` | `Ok` or `Failed`; `Skipped`, `Conflict` and `Deferred` do not occur. `Ok` when no hard finding is nonzero and the scan is complete, else `Failed`. Stale references are checked only by `cas-fsck --detail`, so `Ok` from `SYSTEM CAS FSCK` says nothing about them: `blobs_with_stale_references` is `NULL` there. `Ok` does not mean the payloads were read. With `--namespace PREFIX`, a prefix that matches no namespace also gives `Ok`: check the prefix against the catalog. `ref_records_walked` does not show coverage. |
| `first_failure_reason` | `LowCardinality(String)` | Empty on `Ok`. Else the first hard finding in the order of the list above: `BlobMissing`, `ManifestMissingOrMismatched`, `ChainBroken`, `GCRunCorrupted`, `KeyUnparsable`, `IntentMalformed`, `CheckFailed`, `PendingWithoutIntent` or `StaleReferences`. A partial scan with no finding is `ScanPartial`. Several findings can apply at once; the counts show all of them. |
| `is_partial` | `UInt8` | `1` when the scan did not cover the pool: it hit its deadline under `--partial`, or `namespaces_unchecked` is nonzero. |
| `blobs_missing` | `Nullable(UInt64)` | Hard finding. Blobs a live ref names that the pool does not hold, after a recheck against the ref's current manifest. If that recheck cannot read the manifest, the blob stays counted and its namespace is also counted in `namespaces_unchecked`. |
| `manifests_missing_or_mismatched` | `Nullable(UInt64)` | Hard finding. Committed refs whose manifest body is absent or is not that ref's own. |
| `namespaces_chain_broken` | `Nullable(UInt64)` | Hard finding. Namespaces whose ref-log chain has a proven hole. |
| `gc_runs_corrupted` | `Nullable(UInt64)` | Hard finding. GC source-edge runs and fold seals a GC round refuses as corrupt. |
| `keys_unparsable` | `Nullable(UInt64)` | Hard finding. Keys no `Layout` parser accepts, keys under `blobs/` included, `.meta` keys that are no legacy marker among them, plus ambiguous catalog lives. `NULL` when the scan did not list both the namespace tree and `blobs/` and found no such key. A `<hash>.publish-<uuid>.tmp` key under `blobs/` is a temporary file of an older build; see [temporary files of older builds](/antalya/cas/bucket-layout#older-publication-temporaries). |
| `intents_malformed` | `Nullable(UInt64)` | Hard finding. Keys under `blob-intents/` that are no intent key; with `--verify-intents` also intents whose bytes are not the intent record. |
| `checks_failed` | `UInt64` | Hard finding. Reads of an intent or its body that failed, manifest bodies that did not decode for the stale-edge check, re-reads of the GC snapshot that gave no answer, GC snapshots the scan could not read, and creator mount slots `cas-fsck` could not read. |
| `blobs_pending_without_intent` | `Nullable(UInt64)` | Hard finding. Condemned `pending` rows whose intent is absent while the body is present: GC would delete a body no writer is warned about. `NULL` when the second read of `gc/state` did not settle a suspect row; a nonzero count is then a lower bound. |
| `blobs_with_stale_references` | `Nullable(UInt64)` | Hard finding. Blobs whose every remaining source edge names a manifest that no longer exists, so no round can reclaim them. `NULL` where the cross-check did not finish: it needs `--detail` over the whole pool, a GC snapshot read in full, every manifest body decoded, and a conclusive second snapshot read. |
| `blobs_with_stale_references_superseded` | `Nullable(UInt64)` | Tool line only. Candidates for `blobs_with_stale_references` that a later read of the GC snapshot no longer shows. Not a finding. `NULL` where the cross-check did not finish. |
| `namespaces_unchecked` | `Nullable(UInt64)` | Namespaces the walk could prove neither way. Not a finding, but the scan is partial: `status` is `Failed` and `first_failure_reason` is `ScanPartial` unless a hard finding comes first. Rerun and treat a repeat as a finding. `NULL` when the presence check of the referenced blobs did not finish and none was found: that check can still add one. |
| `ref_records_walked` | `Nullable(UInt64)` | Ref-log records above the checkpoints that the walk read, including records of a walk that then failed. The count does not show that the records validated. A namespace a checkpoint covers adds none. |
| `intents_listed` | `Nullable(UInt64)` | Keys under `blob-intents/` that parse. `NULL` when the scan did not finish counting them. |
| `intents_stored_bytes` | `Nullable(UInt64)` | Stored bytes of every listed deletion intent. |
| `intents_current` | `Nullable(UInt64)` | Tool line only. With `--verify-intents`: intents whose blob body is the incarnation they name. |
| `intents_replaced` | `Nullable(UInt64)` | Tool line only. With `--verify-intents`: intents whose blob body is another incarnation. |
| `intents_body_gone` | `Nullable(UInt64)` | Tool line only. With `--verify-intents`: intents with no blob body. The normal state of a deleted blob. |
| `is_intents_verified` | `UInt8` | Tool line only. `1` when the scan ran `--verify-intents` to its end. |
| `blobs_listed_stored_bytes` | `Nullable(UInt64)` | Stored bytes of the blob bodies the scan found, by listing or by `HEAD`. Includes unreferenced bodies. `NULL` until both the listing of `blobs/` and the presence check finish. |
| `blobs_reachable` | `Nullable(UInt64)` | Distinct blobs a live ref names and the pool holds. |
| `blobs_reachable_stored_bytes` | `Nullable(UInt64)` | Stored bytes of the reachable blobs that exist, each once however many refs name it. A missing blob adds nothing. |
| `blobs_referenced` | `Nullable(UInt64)` | Distinct blobs the refs name, a missing one included. |
| `blob_references` | `Nullable(UInt64)` | Blob entries over every manifest read, one per reference. |
| `blob_references_payload_bytes` | `Nullable(UInt64)` | Payload bytes of the referenced blobs, summed once per reference. |
| `blobs_unreferenced` | `Nullable(UInt64)` | Present blobs no ref names. A total that overlaps `blobs_unreferenced_scheduled_for_deletion`, `blobs_awaiting_fold` and `blobs_unaccounted`. `NULL` in a scoped scan and while `namespaces_unchecked` or `namespaces_chain_broken` is nonzero: the blobs of a namespace the walk could not read would count here. |
| `blobs_unreferenced_scheduled_for_deletion` | `Nullable(UInt64)` | Unreferenced blobs with a condemned row that is a candidate or has a read-confirmed intent. Moving through the normal delete rounds. |
| `blobs_pending_intent_absent` | `Nullable(UInt64)` | Tool line only. `pending` rows whose intent is absent and whose body is gone or replaced. Not a finding. |
| `blobs_pending_token_rejected` | `Nullable(UInt64)` | Tool line only. `pending` rows whose token has no canonical identity, so no intent key exists. Not a finding. |
| `blobs_standing_present` | `Nullable(UInt64)` | Tool line only. `standing` rows whose body is back under the row's token. Not a finding. |
| `blobs_awaiting_fold` | `Nullable(UInt64)` | Unreferenced blobs whose drop the GC snapshot has not folded yet, or that no GC round has seen. |
| `blobs_unaccounted` | `Nullable(UInt64)` | Blobs outside the GC view. |
| `manifests_unreferenced` | `Nullable(UInt64)` | Manifest bodies no committed ref owns: debris of builds that never committed, reclaimable or still in flight. `NULL` while `namespaces_unchecked` or `namespaces_chain_broken` is nonzero. |
| `legacy_markers` | `Nullable(UInt64)` | `.meta` markers of the old marker protocol found under `blobs/`. Debris; nothing reads them. |
| `legacy_markers_deleted` | `Nullable(UInt64)` | Tool line only. Markers `--fix legacy-markers` deleted. A marker found gone after a failed attempt of its delete counts here: that attempt may have landed. `NULL` without the fix. |
| `legacy_markers_changed` | `Nullable(UInt64)` | Tool line only. Markers replaced between the fix's `HEAD` and its delete, and left. |
| `namespace_objects_pending_cleanup` | `Nullable(UInt64)` | Objects of namespaces whose catalog row is gone and that the namespace janitor has not deleted yet. Not a finding. |
| `namespace_objects_pending_cleanup_stored_bytes` | `Nullable(UInt64)` | Stored bytes of those objects. |
| `namespace_lives_pending_cleanup` | `Nullable(UInt64)` | Distinct namespace lives behind `namespace_objects_pending_cleanup`. |
| `namespaces_creating_stalled` | `Nullable(UInt64)` | Tool line only. `Creating` catalog rows whose creator's slot is terminal; the next GC round cancels them. `NULL` when the scan did not finish reading the creator slots. |
| `namespaces_creating_unproven` | `Nullable(UInt64)` | Tool line only. The other `Creating` rows; GC does not cancel them. `NULL` when the scan did not finish reading the creator slots. |

### `SYSTEM CAS DROP POOL MEMBER` and `cas-drop-member` {#output-drop-pool-member}

One row, or one line per key. The counts describe the work this run did, whatever `status` is.

| Column | Type | Meaning |
|---|---|---|
| `disk_name` | `String` | SQL result only. Disk the command ran on. |
| `server_root_id` | `String` | Pool member the command decommissioned. |
| `status` | `LowCardinality(String)` | `Ok` when the owner carries a verified retirement. `RetirementUnverified` when the run stopped before its verified mark; `warnings` say why. |
| `warnings` | `Array(String)` | Per-object drain failures and other notes. Offline, one `warnings=` pair per element, and none when empty. |
| `namespaces_removed` | `UInt64` | Namespaces this run dropped. The catalog row of a `Live` namespace stays `Removing` until GC deletes it; see `namespaces_pending_gc`. |
| `namespaces_already_removed` | `UInt64` | Catalog rows that were already `Removing` when this run reached them. The run completes their removal if it was unfinished; their refs and precommits are not in `refs_removed` or `precommits_removed`. |
| `namespaces_pending_gc` | `UInt64` | Catalog rows GC still has to delete. They need no rerun. |
| `refs_removed` | `UInt64` | Committed refs of the member this run removed. |
| `precommits_removed` | `UInt64` | Precommits of the member this run removed. |
| `manifests_deleted` | `UInt64` | Manifest debris objects of the member this run deleted. |
| `staging_objects_deleted` | `UInt64` | Staging objects of the member this run deleted. |
| `mount_objects_deleted` | `UInt64` | Mountpoint objects of the member this run deleted. |

### `cas-gc-dryrun` {#output-gc-dryrun}

Offline only; read-only. The output has three kinds of line: two header lines, one line per GC shard of `gc/state`, and one tab-separated row per previewed blob. Rows have no header line. A shard a round would refuse as corrupt is `Failed`; the command prints the rest of the preview and then throws `CORRUPTED_DATA`. When `gc/state` is absent there are no shard lines.

#### Header lines {#output-gc-dryrun-header}

Two lines, `name=value`:

| Key | Type | Meaning |
|---|---|---|
| `blobs_previewed` | `UInt64` | Rows below. The sum of the shard counts. |
| `is_snapshot_adopted` | `UInt8` | `1` when the fold seal named by `gc/state` was read, also when it holds no row. `0` when there is no baseline yet. |

#### Shard lines {#output-gc-dryrun-shard}

One line per GC shard, `name=value` separated by spaces:

| Key | Type | Meaning |
|---|---|---|
| `gc_shard` | `UInt64` | GC shard of `gc/state`. |
| `blobs_previewed` | `Nullable(UInt64)` | Rows of this shard among the rows below. Absent from the line of a refused shard. |
| `status` | `Enum8` | `Ok` or `Failed`. `Skipped`, `Conflict` and `Deferred` do not occur. |
| `reason_code` | `LowCardinality(String)` | `None` with `Ok`. `GCRunCorrupted` with `Failed`: a round refuses the shard's runs as corrupt. |
| `detail` | `String` | Printed only for a refused shard: the refusal text, which names the run key. Last on the line. |

#### Rows {#output-gc-dryrun-row}

One row per previewed blob, columns separated by a tab, in this order:

| Column | Type | Meaning |
|---|---|---|
| `blob_state` | `Enum8` | Why the row is listed. `Unreachable`: no ref and no row name it. `Candidate`: condemned, intent not yet confirmed. `Pending`: condemned with a confirmed intent. `Standing`: condemned, and its body delete was answered; the row names the blob's deletion intent, and the preview reads neither the intent nor the body. |
| `object_key` | `String` | Key of the body. For `Standing` the key of the deletion intent, since the body is gone. |
| `stored_bytes` | `UInt64` | Stored bytes, envelope included. `Unreachable`: the body now at the key. `Pending` and `Candidate`: the body as it was when the row was written, which can have changed since. `Standing`: the size of the canonical deletion intent record, whether or not its key exists. |

### `cas-migrate-pool` {#output-migrate-pool}

Offline only. Progress lines go to stdout before the summary line. The summary line is `name=value` pairs. A refusal throws and prints no summary line.

| Key | Type | Meaning |
|---|---|---|
| `status` | `Enum8` | `Skipped` for a dry run, else `Ok`. `Conflict`, `Deferred` and `Failed` do not occur: a run that cannot migrate the pool throws. |
| `reason_code` | `LowCardinality(String)` | `None` when the run completed. `DryRun` for a dry run. `MarkersKept` when the pool is migrated and `--keep-markers` left the legacy markers. |
| `min_reader_generation` | `UInt64` | Reader generation floor of the pool, read at the start of the run. `4` means an earlier run migrated the pool. |
| `probes_run` | `UInt64` | `1` when the run sent the capability probe write, else `0`. |
| `slots_read` | `UInt64` | Mount slots listed when the run checked that no member renews. |
| `blobs_condemned_read` | `UInt64` | Condemned rows, candidate or pending, read from the runs of the adopted fold seal. |
| `legacy_markers_read` | `UInt64` | Legacy `.meta` markers the run read and recognized; the dry run of a migrated pool counts listed markers. A rerun that only removes markers reports `0` here and in `blobs_listed`: read `legacy_markers_deleted`. |
| `blobs_listed` | `UInt64` | Blob bodies listed under `blobs/` while the markers were read. |
| `intents_confirmed` | `UInt64` | Deletion intent creates the store confirmed, an intent that was already present included. A blob can have more than one intent. |
| `control_objects_written` | `UInt64` | Control objects written before the final floor raise: the raise of the floor to `3` on a pool below it, and the `gc/state` rewrite that landed. |
| `slots_reread` | `UInt64` | Mount slots read again right before the floor raise. |
| `is_min_reader_generation_raised` | `UInt8` | `1` when this run sent the write that raised the floor to `4`. |
| `legacy_markers_deleted` | `UInt64` | Markers the run removed. A marker found gone after a failed attempt of its delete counts here: that attempt may have landed. |
| `legacy_markers_changed` | `UInt64` | Markers replaced between their `HEAD` and the delete, and left. A rerun removes them. |
| `legacy_markers_absent` | `UInt64` | Markers that were gone at the first attempt of their removal. |
| `is_migrated` | `UInt8` | `1` when the floor is `4`, raised by this run or an earlier one. |
| `is_completed` | `UInt8` | `1` when the pool is migrated and the marker removal ran to its end. |

#### Options {#output-migrate-pool-options}

Run the command through `--query`, alone: every content-addressed disk of the process then skips its own pool open, which would refuse the pool, so no other command can run in the same query. Every refusal exits non-zero.

| Option | Effect |
|---|---|
| `--grace-seconds N` | How long no mount slot and no GC lease may move before the tool converts anything. Default 120, or the disk's `cas_request_window_ms` in the tool's configuration when that is longer; at most 604800. Set it to at least twice the `gc/hb` cadence of the older servers, `gc_interval_sec / 4`, and to at least their `cas_request_window_ms` |
| `--trust-clean-markers` | An intent only for a body a marker or a GC row condemns, not for every body. By default every body gets an intent, so the first reuse of each old body after the migration publishes it once more. With the option, a body with a `Clean` marker gets no intent, and a writer of this build reuses it without an upload: a delete of that body that an older build sent and the store applies later leaves a committed ref with no body. Pass the option only for a pool known never to have run a 26.6.x GC and never to have had `gc/state` rebuilt: a `Clean` marker on another pool proves nothing. After a `cas-gc-rebuild`, run the tool without it. Ignored on a pool below generation 3 |
| `--keep-markers` | Stop once the pool is migrated (after M8) and leave the legacy markers. A rerun, or `cas-fsck --fix legacy-markers`, removes them later |
| `--concurrency N` | Requests in flight while markers are read (M4), intents are created (M4, M5) and markers are removed (M9). Default: the disk's `cas_gc_io_concurrency` (48 unless configured); `--concurrency` overrides it |
| `--dry-run` | Writes and deletes nothing, on a pool at any generation. On a pool already at generation 4 it reads `_pool_meta` and lists the markers. Below generation 4 it also checks the store's token form and that `GET` and `LIST` are allowed under `blob-intents/`, also with `skip_access_check`, and reads the mount slots, the reference catalog, `gc/state` with the runs of its fold seal, and the markers. It does not check the rights to create and delete, which need a write: the run checks those at M1, before it writes anything |

The tool runs the rights probe of [`blob-intents/`](/antalya/cas/bucket-requirements#deletion-intents) and checks the token form with a `HEAD` of `_pool_meta` also when the disk sets `skip_access_check`: the servers need both once the pool is at generation 4. A `--dry-run` sends only the first `GET` and the `LIST`s of the probe.

#### Refusals not listed in the upgrade guide {#output-migrate-pool-refusals}

The common refusals and their actions are in [if the tool refuses](/antalya/cas/operations/upgrade#refusals).

| Message | Cause | Action |
|---|---|---|
| `mount slot of server root '<id>' cannot be decoded` | The slot holds bytes this build cannot read | Stop the server that owns it, run the tool again |
| `CAS pool records token dialect '<a>', this disk uses '<b>': identities are not comparable` | The pool was converted through a disk whose store client uses another token dialect | Use a disk configured like the one the conversion used |
| `cas-migrate-pool must be the only command of --query` | The query has another command beside the tool | Run the tool in a query of its own |
| `CasProbe: the store refused the create of '<key>': <message>` | The store refuses writes: a read-only local object storage, or no permission to write | Run the tool on a disk the store lets write |
| `reading the legacy marker ... at M4` | A marker needs a newer reader, or its read failed | Only fences (`M2`) and the intents of earlier pages were written; find out which build wrote the marker before you go on |

## What to collect before filing a bug {#filing-a-bug}

- `SYSTEM CAS FSCK '<disk>'` output (or `clickhouse-disks --query 'cas-fsck --detail'`, if the server cannot
  answer or a per-object listing is needed) — the reachability findings at the time of the incident.
- The `system.cas_gc_log` rows for the relevant `gc_round_attempt_id`(s): `RoundStart`, every `PhaseFinish`, and `RoundFinish`.
- The `system.cas_log` rows for the specific ref name, blob hash, or object key involved, filtered by
  `event_time` around the incident.
- `system.cas_disks` and `system.cas_gc` output from every node sharing the pool, and `system.cas_pool_members` (one
  disk per query) from one of them, to capture disk, lease and epoch state at incident time — they are live views
  and will not reflect a state that has since changed.
- For a suspected object-store issue, `system.blob_storage_log` rows for the affected `disk_name`
  with a nonzero `error_code`, and the relevant `CAS*` `ProfileEvents` (`system.query_log`'s
  `ProfileEvents` map for one query, or `system.metric_log`'s `ProfileEvent_*` columns for a window —
  see [monitoring](/antalya/cas/operations/monitoring#key-metrics) for which counters matter and the
  restart-resets-`system.events` caveat).
- The server version and, if the incident is reproducible, the exact `CREATE TABLE` / `INSERT` /
  `ALTER` sequence that triggers it.
