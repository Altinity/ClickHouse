---
description: 'Symptom index and fixes for content-addressed storage (CAS) incidents: failed inserts, paused writes, space that does not return, dropped tables that stay, departed servers, and check-tool findings.'
sidebar_label: 'Troubleshooting'
sidebar_position: 8
slug: /antalya/cas/operations/troubleshooting
title: 'CAS troubleshooting'
doc_type: 'guide'
---

# Troubleshooting {#troubleshooting}

Find what you see in the [symptom index](#symptom-index), then follow the link. For a first look at a running pool, use [health](/antalya/cas/operations/health). To investigate with the log tables, use [investigation](/antalya/cas/operations/debugging). For the text of a message, use [error messages](/antalya/cas/reference/errors). All pages: [overview](/antalya/cas).

## Symptom index {#symptom-index}

### Start and mount {#index-start}

| You see | Likely cause | Go to |
|---|---|---|
| The server exits: `pool is at reader generation ..., this build needs ...` | The pool is not converted to the format of this release | [Upgrade from 26.6](/antalya/cas/operations/upgrade) |
| The server exits: `owned by a different server` | The `uuid` file was regenerated, or two servers share one server id | [Identity errors](/antalya/cas/reference/errors#identity-and-members) |
| `contains '/'`, `decommission is not finished`, `previous life remains`, `no server uuid`, `cannot rejoin` | A server id with `/`, or a removed id that cannot rejoin | [Identity errors](/antalya/cas/reference/errors#identity-and-members) |
| `system.cas_disks.state = 'IdentityLost'` | The owner changed, or the member was removed, while this process was fenced | [Identity errors](/antalya/cas/reference/errors#identity-and-members) |
| `both ... and cas_... are set` | One key is set with and without the `cas_` prefix | [Settings errors](/antalya/cas/reference/errors#disk-settings) |
| `CasProbe:` at mount or pool creation | The bucket lacks a capability or a right | [Bucket requirements](/antalya/cas/bucket-requirements#capability-table) |
| The server does not finish its start after a hard kill and a quick restart | It waits until its old lease ends | [Restart wait](/antalya/cas/operations/health#restart-wait) |
| A table does not load; `mount lease not held` on a table that has no `CAS` disk | The load probed a `CAS` disk that was not `Live` | [Startup errors](#other-startup) |
| A table stays unavailable after a store error at start | The load job failed once | [Startup errors](#other-startup) |
| The servers show different `pool_id` | A wrong `endpoint` opened a second, empty pool | [Different `pool_id`](#pool-id-differs) |

### Inserts and merges {#index-writes}

| You see | Likely cause | Go to |
|---|---|---|
| `INSERT` fails with code 210 and `was not sent: the mount lease has too little time left` | Writes are paused | [Code 210](#code-210) |
| `INSERT` fails in bursts with code 210, then works again | Short write pauses | [Code 210](#code-210) |
| `INSERT` fails with a CAS error: was the data written? (`outcome is unknown`, `is durable but was not acknowledged`, `nothing is durable`, `this write was not attempted`) | A commit failed. The phrase says if the rows can still appear | [Commit errors](#cas-commit-errors) |
| `INSERT` fails with `TOO_MANY_PARTS` (252), or is slow while `DelayedInserts` rises | A limit on parts | [Too many parts](#inserts-too-many-parts) |
| An `ALTER`, `TRUNCATE` or `KILL MUTATION` on a plain `MergeTree` table fails with code 210, also with `outcome is unknown` | It can still take effect after a restart | [Failed `ALTER`](#failed-alter) |
| An `INSERT` hangs with no answer, and `state` is `WritesPaused` | The store is unreachable. The query finishes when it returns; only some blocks are there | [Failed insert](/antalya/cas/operations/health#failed-insert): treat as an unknown outcome |
| Writes are slow or stall, no exception reaches the client | The store answers `SlowDown` or 5xx; requests are retried | [Slow writes](#slow-writes) |
| `is Removing in the catalog`, or `a removal write may still land` | A dropped table not yet erased | [Stuck removal](#stuck-removal) |
| A mutation never finishes, with `always_use_copy_instead_of_hardlinks = 1` | Not supported on a `CAS` disk | [Status and limits](/antalya/cas/roadmap#statements) |
| A merge or an upload ends after `KILL QUERY`, `SYSTEM STOP MERGES` or a shutdown | A stop reached the upload | [Stopping `CAS` work](#stopping-cas-work) |
| A wide merge fails with port exhaustion | One merge opens a connection per column | [Other symptoms](#other-symptoms) |

### Reads {#index-reads}

| You see | Likely cause | Go to |
|---|---|---|
| `SELECT` fails with code 210 and `refused until the mount lease renewal is confirmed` | The lease has too little time left | [Code 210](#code-210) |
| `SELECT` from the `CAS` volume is slow | Cold parts are read from the bucket | [Caches](/antalya/cas/deployment#caches), [store latency](/antalya/cas/operations/debugging#slow-inserts-latency) |
| An S3 `NoSuchKey` on a key under `blobs/`, or `live ref names manifest at ... but its object is missing` | A blob or a manifest is missing. The alert `CasBlobMissing` fires for a blob | [Missing blob](#missing-blob) |
| `CORRUPTED_DATA` on a read | Data loss, or a damaged ref log | [Check-tool findings](#fsck-findings) |
| `CHECK TABLE` reports `file ... .tmp_proj not in manifest` (code 107) | A projection part that was rebuilt | [Detached part with a prefix](#attach-prefixed-detached-part) |
| Part metadata looks stale after an out-of-band change to the pool | A cache serves a retained view | [Other symptoms](#other-symptoms) |

### GC and space {#index-gc}

| You see | Likely cause | Go to |
|---|---|---|
| The bucket grows while the tables stay the same size | `GC` stopped, outdated parts, drops waiting, a `FREEZE` snapshot | [Bucket grows](#bucket-grows) |
| Stored bytes stay high after a merge or a mutation | Outdated parts stay until `old_parts_lifetime` ends | [Outdated parts](#outdated-parts-hold-bytes) |
| Space does not return after `DROP TABLE` | Another replica still has the table: drop it on every replica. Otherwise normal for a few `GC` rounds: the table waits in `Removing` | [Dropped tables waiting](#dropped-tables-waiting) |
| `DROP TABLE` hangs, or the log says `Cannot drop table ... Will retry later.` | The store refuses or throttles deletes | [Dropped tables waiting](#dropped-tables-waiting) |
| `GC` does not run: `Stopped`, no leader, `CasNoGcLeader`, `CasGcStopped` | Someone stopped `GC`, or no server can lead | [`GC` does not run](/antalya/cas/operations/health#gc-not-running) |
| `namespaces_removing` grows and its oldest age stays 1 to 3 rounds | Drops arrive faster than rounds erase them | [Backlog grows](#dropped-tables-growing) |
| `CAS GC namespace removal is stuck`, or `CasNamespaceRemovalStuck` | A removal did not finish | [Stuck removal](#stuck-removal) |
| `GC` rounds get longer, many members listed that are not yours | Departed members cost one `GET` each per round | [Departed members](#many-departed-members) |
| `SYSTEM CAS GC RUN` returns `NotLeader` | Another server holds the `GC` lease | [Bucket grows](#bucket-grows) |
| `GC` rounds fail with the store's error on `blob-intents/` | The credential lacks a right | [Bucket requirements](/antalya/cas/bucket-requirements#deletion-intents) |
| `CASGCUndecodableBlobBody` grows | A short object under `blobs/` | [Check-tool findings](#fsck-findings) |
| `slow or failed blob delete requests lowered the request ceiling` | `GC` sends smaller deletes for a while | [Normal messages](#normal-noise) |

### Servers and members {#index-servers}

| You see | Likely cause | Go to |
|---|---|---|
| A server died and will not come back | If its disks survive, move them to new hardware. Remove the member only if they are lost | [A server died](#server-died) |
| `SYSTEM CAS DROP POOL MEMBER` refuses: `alive or contended`, or returns `RetirementUnverified` | The lease is not terminal, or the run stopped early | [A server died](#server-died) |
| A server keeps losing its mount lease and remounting | Renewals fail or are slow | [Renewal and remount](#mount-renewal-remount-flow) |

### Replication {#index-replication}

| You see | Likely cause | Go to |
|---|---|---|
| `NO_REPLICA_HAS_PART` with `did not prove it still holds the manifest` | A relink fetch was not confirmed. Retried later | [Normal messages](#normal-noise) |
| `BuildAbort` rows with `thread_name = 'Fetch'` | The abandoned fetch's part write ended | [Normal messages](#normal-noise) |

### Tools {#index-tools}

| You see | Likely cause | Go to |
|---|---|---|
| `cas-fsck` exits 1, or `SYSTEM CAS FSCK` reports a nonzero finding | The scan found a problem or could not finish | [Check-tool findings](#fsck-findings) |
| `SYSTEM CAS FSCK` ends with `NETWORK_ERROR` naming a memory error, or `GC STOP` hangs during a scan | The query hit its memory limit; the scan holds a lock | [How long it runs](/antalya/cas/reference/statements#fsck-duration) |
| `cas-migrate-pool` refuses | A server still runs, or the store lacks something | [Upgrade: if the tool refuses](/antalya/cas/operations/upgrade#refusals) |
| Writes or `ALTER` fail with a `READONLY` error | The disk was opened read-only | [Other symptoms](#other-symptoms) |

## Code 210 on `INSERT` or `SELECT` {#code-210}

Code 210 (`NETWORK_ERROR`) covers every retry-later refusal. The message tells which one.

**A commit phrase decides first.** If the message also holds a phrase of [commit errors](#cas-commit-errors), such as `is durable but was not acknowledged` or `outcome is unknown`, that phrase decides. The refusal text then sits inside it and describes a later step, and the advice below does not apply.

**The "Do" column is not for a failed `INSERT`, `ALTER`, `TRUNCATE` or `KILL MUTATION`.** For an `INSERT`, [failed insert](/antalya/cas/operations/health#failed-insert) decides. For the others, see [failed `ALTER`](#failed-alter).

| Message contains | Cause | Do |
|---|---|---|
| `refused until the mount lease renewal is confirmed` | The lease has too little time left. A read of table refs is refused with no store request. `CASAdmissionRefusedReads` rises | Retry after the renewal |
| `lost or re-armed its lease` | The lease was lost and the server is remounting | Wait for `Live` |
| `gave up at the lease deadline after zero attempt(s)`, for example from `CREATE TABLE` | Writes are paused. This step sent nothing | A `CREATE TABLE`: repeat it when the disk is `Live` |
| `gave up at the policy deadline after zero attempt(s)`, for example from `CREATE TABLE` | One `cas_request_window_ms` ended before this step sent a write. The statement waited too long behind other catalog writes of this server, or its read of the catalog kept failing | A `CREATE TABLE`: repeat it. A `GC` round tries again by itself. If it happens often: [slow writes](#slow-writes) |
| `was not sent: the mount lease has too little time left` | Writes are paused. The manifest upload was refused before any request. `CASRequestGaveUp`, `CASRetryLater` and `CASMountWritePauses` rise; `CASAdmissionRefusedWrites` does not | Retry when the disk is `Live` |

1. Read `state`, `state_detail` and `last_lease_renewal_error` in `system.cas_disks`. [Bad state A](/antalya/cas/operations/health#writes-paused) lists the causes.
2. Fix the path to the store. The disk returns to `Live` by itself after a confirmed renewal.
3. Count the refused inserts: `exception_code = 210 AND exception LIKE '%was not sent: the mount lease has too little time left%'` in `system.query_log`.

**Bursts of 210, then success.** Writes pause for a few seconds each time a renewal is slow. A pause shorter than 30 s never fires `CasWritesPaused`; `CasWritesPausedRepeatedly` counts the pauses. The store can answer its health check while the small conditional writes on the server root fail (`CasServerRootCasErrors`).

1. During a burst, read `last_lease_renewal_error` and `lease_renewal_attempts` in `system.cas_disks`.
2. Afterwards, read `system.cas_log` with `event_type = 'MountLeaseRenew'` (not `status != 'Ok'`): `reason = 'AttemptRetried'` marks the retried renewals. Read `cas_requests_total` with `object = 'server_root'`, `request = 'compare_and_swap'`, `outcome = 'error'`.
3. Fix latency, throttling or timeouts for small conditional writes.

**Pauses in every cycle, for minutes or hours.** Renewals steadily take more than half of (lease − write reserve), 12 s with the default lease, so each good one comes after the writes stopped: see [lease timing](/antalya/cas/configuration#lease-choice). The lease is not lost, there is no remount, and `writer_epoch` stays the same. It ends when renewals are fast again.

- **The store is slow for small writes.** Fix the store or the path to it.
- **The network link is full.** One large upload, merge or scan can slow the renewal down while the store is healthy. Compare the traffic of the server with the speed of its link. Set `http_keep_alive_timeout` to `30` on the disk: see [settings of other layers](/antalya/cas/configuration#other-layer-settings). Keep uploads below the link speed, in bytes per second, with `max_remote_write_network_bandwidth_for_server` ([write bandwidth limits](/antalya/cas/configuration#write-bandwidth-limits)), and scans with `max_remote_read_network_bandwidth_for_server`.
- **You cannot make it faster.** You can raise `cas_mount_lease_ttl_ms`. Read the cost first: [choosing the lease](/antalya/cas/configuration#lease-choice).

Never write the mount lease object by hand, also not as a test. A foreign write there makes the server lose its lease.

## A server was paused or frozen {#vm-pause}

A virtual machine that is suspended, migrated or out of CPU for longer than the lease looks like a failed server. It recovers by itself.

**What you see.** Not every sign appears, and the order can differ:

1. The other servers show it as `Expired`, or as `Fenced` if a `GC` round started late enough. If it led `GC`, another server takes over in 1 to 2 minutes.
2. When it runs again, it refuses reads and writes with code 210 until its lease is valid. The log has `writes are paused since`. A lost lease means a remount with a higher `writer_epoch`.
3. Its `Keeper` session has expired, so replicated tables are read-only for a short time.
4. If it led `GC`, it can log one `Failed` round with code 236 (`ABORTED`) and `gc/state moved`, with errors about missing records before it. It worked from an old view, and the newer leader refused its result.

**What to do:** wait for `Live` in `system.cas_disks`. Then check on the new leader that the next round is `Ok` or `TooFewChanges`, and `namespaces_held` is `0`. Decide about failed `INSERT` queries from their messages: [failed insert](/antalya/cas/operations/health#failed-insert). Find out why the machine stopped: `CAS` does not record it.

## Slow writes without an exception {#slow-writes}

The store answers `SlowDown`, `ServiceUnavailable`, `RequestTimeout` or `InternalError`. `CAS` retries these requests by itself.

1. Confirm: `CASRequestReissue` rises (`ProfileEvents` in `system.query_log`, or `system.metric_log`), and `system.blob_storage_log` has rows with a nonzero `error_code` for the disk.
2. Confirm that the lease still renews: `lease_expiration_time` in `system.cas_pool_members` moves forward. If it does, the slowdown resolves itself.
3. If `SlowDown` is sustained, compare the pool's request rate with the bucket's limits ([bucket requirements](/antalya/cas/bucket-requirements)) and lower `cas_blob_upload_pool_size`. See [bad state D](/antalya/cas/operations/health#store-throttling).

A write fails with `NETWORK_ERROR` in three cases: a request's window (`cas_request_window_ms`, 120 s by default) ends; 8 attempts to publish one blob fail; 100 races on one update are lost. Merges and mutations retry by themselves. An `INSERT` fails to the client and may still have landed: see [commit errors](#cas-commit-errors).

**100 lost races take about 67 to 84 s of pauses.** There is no total time limit: each attempt has its own request window. A `CREATE` or `DROP` that waits about a minute under many concurrent `CREATE` and `DROP` statements on one pool is expected.

**A blob above `s3_max_single_part_upload_size` (32 MiB by default) can wait much longer.** It is uploaded in parts, and the S3 client itself repeats a failed part. The limit is `s3_retry_attempts` (disk key or server setting, default 500), so in a long store failure one request can take over 40 minutes. A lower value on the disk shortens this, but also cuts the retries of its other requests, such as reads. No [stop](#stopping-cas-work) shortens the cleanup request `AbortMultipartUpload`.

## CAS commit errors and retries {#cas-commit-errors}

**Do not retry an `INSERT` only because it failed.** The code, usually `NETWORK_ERROR` (210), does not tell the cases apart; the phrase does. First look, on the server that ran it:

```sql
SELECT disk_name, state, namespaces_wedged FROM system.cas_disks;
SELECT event_time, query_id, exception FROM system.query_log
WHERE type = 'ExceptionWhileProcessing' AND query_kind = 'Insert' AND event_time > now() - INTERVAL 1 HOUR
ORDER BY event_time DESC
LIMIT 10;
```

1. Stop the client from retrying.
2. `ReplicatedMergeTree`: follow [the replicated case](/antalya/cas/operations/health#failed-insert-replicated).
3. Plain `MergeTree`: find the first phrase of the [`MergeTree` table](/antalya/cas/operations/health#failed-insert-mergetree) that the message contains, and follow its verdict.

Background merges and running mutations retry by themselves. Their failures need no action unless they repeat. An `ALTER` that returns an error to the client is different: see [failed `ALTER`](#failed-alter).

**A wedged table.** A table whose ref log write has an unknown outcome is wedged: `namespaces_wedged` in `system.cas_disks` counts it, and `CasRefAppendStuck` fires.

1. Decide about the `INSERT` that failed with `outcome is unknown` or `is durable but was not acknowledged`: [failed insert](/antalya/cas/operations/health#failed-insert). If it was an `ALTER` on a plain `MergeTree` table, follow [failed `ALTER`](#failed-alter) instead: it always needs a restart.
2. Wait for `Live`. Each later write to the table first sends the unsettled write again, so that write usually lands. Until it settles, later writes fail with `this write was not attempted`.
3. If the value does not fall back, restart the server: the restart settles the write. Restart only when the store answers ([why](/antalya/cas/operations/health#store-throttling)). If the retry finds an object of another writer at that key, the message says `impossible foreign interference` and the server remounts by itself.
4. A `namespaces_wedged` value above `0` that does not fall back after a restart: [file a bug](/antalya/cas/operations/debugging#filing-a-bug).

`CASRefNeedsRecovery` rose and `namespaces_wedged` is `0`: the table refuses writes until its ref log is read again. Search the server log for `NEEDS RECOVERY`.

## A failed `ALTER` on a plain `MergeTree` table {#failed-alter}

**Do not repeat an `ALTER` that failed with code 210, and delete nothing, before you restart the server.** Some of its changes can already be in the pool. They take effect when the table loads again.

**Which statements:** all of them when the `CAS` disk is the first disk of the storage policy. With local disks for hot data, check `DETACH`, `ATTACH`, `REPLACE PARTITION` and `MOVE PARTITION` of parts on the `CAS` disk. There a mutation is not affected, and a drop only when the local volumes are full. `ReplicatedMergeTree` keeps mutations in `Keeper`, so the mutation case does not apply to it.

1. Run `SYSTEM STOP MERGES <table>` at once. A merge before the restart can remove rows. It can also leave parts that intersect, and then the table does not load.
2. Wait until the store answers and `state` in `system.cas_disks` is `Live`.
3. Only after a failed `RENAME COLUMN`: first copy the column to another table, under its old name and together with the columns that identify a row. The restart can run the mutation, and the data can be lost.
4. Restart the server. The restart turns merges and mutations on again.
5. Compare the table with what you expect: `SHOW CREATE TABLE`, `system.mutations`, `system.parts`, `system.detached_parts`. Read this table before you repeat a statement:

| After the restart | Do |
|---|---|
| An `UPDATE`, `DELETE` or `MATERIALIZE` mutation is in `system.mutations` | **Do not repeat it.** It runs in the background, and an `UPDATE` such as `x = x + 1` would be applied twice. If it is not listed, check the rows first: old finished mutations are removed from the list. After a failed `KILL MUTATION`: if the mutation is listed, kill it again |
| A column change (`DROP`, `RENAME`, `MODIFY COLUMN`): the mutation is listed, but `SHOW CREATE TABLE` shows the old definition | Definition and data differ: the column can read as default values. Check the values, after a `RENAME COLUMN` against your copy. When `is_done = 1`, repeat the `ALTER` so that the definition matches |
| `ATTACH`, `REPLACE PARTITION`, `MOVE PARTITION` | It can be done in part: check the parts and rows of both tables before you repeat it |
| `DETACH`: a copy of the part is in `detached/` | **Keep the copy: it can be the only one.** If its rows are still in the table, do not attach it: that adds them twice |

## Mount renewal and remount: match the rows {#mount-renewal-remount-flow}

Run this on the server that has the trouble. For an older incident, change the interval:

```sql
SELECT event_time_microseconds, event_type, status, reason, attempts, remount_number,
       server_root_id, writer_epoch, lease_renewal_number, lease_write_id, error
FROM system.cas_log
WHERE disk_name = 'cas' AND event_type IN ('MountLeaseRenew', 'MountRemount', 'MountFence') AND event_time > now() - INTERVAL 1 HOUR
ORDER BY event_time_microseconds;
```

Match the rows from the oldest to the newest. A renewal that succeeds at the first attempt writes no row.

**A `Conflict` or `Failed` renewal closes writes.** A running server then remounts by itself, unless the pool is gone or its server id changed owner. A server that is starting does not start the disk. **Never delete or rewrite the mount lease object by hand.**

| `event_type`, `status`, `reason` | Meaning | Do |
|---|---|---|
| `MountLeaseRenew`, `Ok`, `AttemptRetried` or `OutcomeReadBack` | A short failure. The server kept its lease and its `writer_epoch` | Nothing. If such rows go on, check store throttling and latency |
| No row, but `state` is `WritesPaused` | The renewal is still trying, under the same `writer_epoch` | Fix the path to the store: [bad state A](/antalya/cas/operations/health#writes-paused) |
| `MountLeaseRenew`, `Conflict`, `SlotFenced` | `GC` fenced this server because its lease ran out | Find out why it did not renew: the store, the network, or a paused host. [Who fenced it](#who-fenced) |
| `MountLeaseRenew`, `Conflict`, `SlotStateUncertain` or `HolderEpochNewer` | The lease moved past this renewal, or a newer writer epoch of this server holds it | `error` names the holder: `hostname`, `pid`, `writer_epoch`. Make sure that only one server process uses this server id |
| `MountLeaseRenew`, `Conflict`, `HolderForeign` | Another server holds the lease | [Identity errors](/antalya/cas/reference/errors#identity-and-members) |
| `MountLeaseRenew`, `Conflict`, `ObjectAbsent` | The lease object is gone: the pool prefix was removed or renamed outside `CAS` | **Do not restart yet.** Check `endpoint` and the pool prefix in the bucket: a start on an empty prefix creates a new, empty pool |
| `MountLeaseRenew`, `Failed`, `LeaseDeadlineExceeded` | A renewal at start, at remount or for a member removal ran out of lease | Check store latency, and whether the host was suspended (`BOOTTIME` moved) |
| `MountLeaseRenew`, `Failed`, `RequestDeadlineExceeded` | The request window (`cas_request_window_ms`, 120 s by default) ended first | The same |
| `MountLeaseRenew`, `Failed`, `OutcomeUnresolved` | No attempt got a clear answer | Check store latency and errors |
| `MountLeaseRenew`, `Failed`, `ErrorPermanent` | A local failure. At start or remount, also a refusal by the store | Read `error` |
| `MountLeaseRenew`, `Failed`, empty `reason` | The lease object does not decode, or an unclassified failure | Read `error`. [File a bug](/antalya/cas/operations/debugging#filing-a-bug) with the rows around it |
| `MountLeaseRenew`, `Failed`, `FenceLost` | Writes were already closed: another lease loss, a remount, or `SYSTEM CAS FORGET` | Read the next `MountRemount` row |
| `MountLeaseRenew`, `Failed`, `ServerStopping` | A shutdown stopped the renewal | Nothing |
| `MountRemount`, `Failed`, `PoolIdentityLost`, or `Conflict`, `OwnerChanged` or `PoolReplaced` | The server has stopped trying | Before you restart, look up `error` in [identity errors](/antalya/cas/reference/errors#identity-and-members) |
| `MountRemount`, `Failed`, any other `reason` | One remount attempt failed. The server tries again from the first step, after a pause | `error` starts with the step. If the same step fails again and again, fix what it names |
| `MountRemount`, `Ok` | The disk is `Live` again, under a new `writer_epoch` | Nothing |
| `MountFence` | This server led `GC` and fenced the member in `server_root_id` | Look at that member |

Other `MountRemount` rows: [`system.cas_log`](/operations/system-tables/cas_log#sentences). In the server log, a renewal of the table ends with `recovered after N physical attempts` or `fenced after N physical attempts`.

Three events count the same story for the whole server. Compare how much they grew during the incident:

- `CASMountLeasesLost`: lost leases, one per loss. A retried renewal does not count. Several per hour on one host: the lease is flapping.
- `CASMountRemountsFailed`: failed remount attempts.
- `CASMountRenewalDeadlineExceeded`: `LeaseDeadlineExceeded` renewals. The background renewal of a running server never counts here.

### Who fenced this server {#who-fenced}

1. Take `server_root_id` of the fenced server from `system.cas_pool_members` (`is_local = 1`).
2. On each server that can lead `GC`, search `system.cas_log` for `event_type = 'MountFence'` with that `server_root_id`. The server that has the row did it.

## `INSERT` fails with `TOO_MANY_PARTS` or is delayed {#inserts-too-many-parts}

Clients get code 252 (`TOO_MANY_PARTS`). The event `RejectedInserts` rises for every `MergeTree` table of the server. The alert is `CasInsertsRejected`.

```sql
SELECT event_time, query_id, exception
FROM system.query_log
WHERE exception_code = 252 AND event_time > now() - INTERVAL 1 HOUR
ORDER BY event_time DESC
LIMIT 10;
```

**Read and change the limit on every replica.** `ALTER TABLE ... MODIFY SETTING` is local, also on a `ReplicatedMergeTree` table. A rise of `DelayedInserts` often comes before the first refusal, but not always.

The message names the limit; see [error messages](/antalya/cas/reference/errors#limits) for the list.

When the message is about active parts in a partition, find the partitions with the most parts. For other limits (inactive parts, all parts of the table, `Too many dead blobs in queue`), its row there names the setting; the partition query below does not apply. The partition limit counts the largest partition of the table, whichever partition the `INSERT` writes to:

```sql
SELECT database, table, partition, count() AS parts, round(avg(rows)) AS avg_rows, round(avg(bytes_on_disk)) AS avg_bytes
FROM system.parts
WHERE active
GROUP BY database, table, partition
ORDER BY parts DESC
LIMIT 10;
```

The table settings `parts_to_delay_insert` and `parts_to_throw_insert` set the limits. A nonzero query or profile setting of the same name overrides them. Read the table values from `SHOW CREATE TABLE`: `system.merge_tree_settings` shows the server default only. A partition whose average part size is above a nonzero `max_avg_part_size_for_too_many_parts` is exempt.

**Why a `CAS` disk feels it more.** Each part has a manifest and ref log records in the bucket. With many tiny inserts, merges fall behind and `GC` work grows.

1. Make fewer, larger `INSERT`s: batch on the client, or use `async_insert`.
2. Cut the object count of a small part: [keep small parts Compact](/antalya/cas/deployment#compact-parts).
3. Raising `parts_to_throw_insert` only moves the failure later.
4. A pool with hot data and a high change rate is a poor fit: see the [overview](/antalya/cas).

## The bucket grows while the tables stay the same size {#bucket-grows}

Check in this order:

1. **`GC` stopped.** `SELECT disk_name, state, is_leader, last_round_status FROM system.cas_gc`. `Stopped` on every server means no garbage is collected: [bad state B](/antalya/cas/operations/health#gc-not-running). The `CASPoolBlobsCondemned` numbers are frozen then.
2. **`GC` fails.** `SELECT * FROM system.cas_gc_log WHERE event_type = 'RoundFinish' ORDER BY event_time DESC LIMIT 5`. A `status` other than `Ok` or `TooFewChanges` is in [statuses](/operations/system-tables/cas_gc_log#statuses).
3. **Outdated parts.** Merges and mutations leave source parts for `old_parts_lifetime` (8 minutes by default): [outdated parts](#outdated-parts-hold-bytes).
4. **Dropped tables.** They wait in `Removing`: [dropped tables waiting](#dropped-tables-waiting).
5. **A `FREEZE` snapshot** still uses blobs (`SYSTEM UNFREEZE` releases them: run it on every server where you ran `FREEZE`), or **the bucket keeps deleted objects** (soft delete). See [who deletes what](/antalya/cas/bucket-layout#who-deletes).
6. **Churn.** Many inserts, merges and drops make garbage that later rounds collect.

Otherwise wait for `old_parts_lifetime`, one removal batch and a few `GC` rounds. To measure, run `SYSTEM CAS FSCK` and read `blobs_listed_stored_bytes` ([the last `fsck`](/antalya/cas/operations/monitoring#pool-statistics-fsck)).

A manual `SYSTEM CAS GC RUN` does not finish the job: an intent is written in one round and the body deleted in a later one. If it returns `NotLeader`, another server holds the lease. A manual run takes only a free lease. Run it on the leader (`is_leader = 1` in `system.cas_gc`).

## Stored bytes stay high after merges or mutations {#outdated-parts-hold-bytes}

`Live data` and the bucket stay several times the active size for minutes after a merge or mutation, then drop in steps. The figure counts everything a manifest references, outdated parts included. They are removed in batches after `old_parts_lifetime`; their blobs are reclaimed by a later `GC` round. A full-table mutation run often keeps another copy referenced each time. Files whose content does not change reuse their blobs.

Bytes held by outdated parts, per table. These are logical part sizes, not stored bytes: use them to find tables, not to compute the bucket size.

```sql
SELECT database, table,
       sumIf(bytes_on_disk, active) AS active_bytes,
       sumIf(bytes_on_disk, NOT active) AS outdated_bytes,
       minIf(remove_time, NOT active) AS oldest_outdated_since
FROM system.parts
GROUP BY database, table
ORDER BY outdated_bytes DESC
LIMIT 10;
```

Mutations still running: `SELECT database, table, mutation_id, command, parts_to_do FROM system.mutations WHERE NOT is_done`.

Wait for `old_parts_lifetime` plus one removal batch and a few `GC` rounds, then measure with `SYSTEM CAS FSCK`. Run full-table mutations less often. Do not read the figure as a leak before that.

## Dropped tables waiting for cleanup {#dropped-tables-waiting}

A dropped table stays `Removing` until `GC` erases it, a few rounds after the drop. **First check that `GC` works:** `state`, `last_round_status` and `statistics_time` below. If it does, act only when `namespaces_stuck_removing` is above `0` ([stuck removal](#stuck-removal)) or the count keeps growing ([backlog](#dropped-tables-growing)).

```sql
SELECT disk_name, state, last_round_status, statistics_time, namespaces_removing, namespaces_stuck_removing, namespaces_removing_oldest_age_rounds
FROM system.cas_gc;
```

A short wait is normal: space returns after it ([when space returns](/antalya/cas/operations/capacity#space-returns)).

| Column | Meaning |
|---|---|
| `namespaces_removing` | How many dropped tables wait |
| `namespaces_removing_oldest_age_rounds` | How many `GC` rounds the oldest has waited. Rounds, not seconds |
| `namespaces_stuck_removing` | How many wait 10 rounds or more with no cleanup evidence. 10 is built in, not a setting |

- A value is `NULL` when unknown: no statistics yet, no table in `Removing`, or a drop whose round is unknown. `namespaces_stuck_removing` above 0 with a `NULL` age is possible for a table dropped before the first `GC` round.
- The values come from the last round that wrote statistics. They freeze while `GC` is stopped **and while its rounds fail before they commit**, so an age that does not grow, or a `0`, can mean that `GC` makes no progress.
- Prometheus names: [metrics](/antalya/metrics-and-events#cas-async-metrics).

**`DROP TABLE` hangs, or the log says `Cannot drop table ... Will retry later.`** When the `CAS` disk is the first disk of the storage policy, a `DROP` also deletes objects of the table. While the store refuses deletes, it fails: with code 210 for throttling and `5xx` answers, with `S3_ERROR` (499) for a denied request. In an `Atomic` database the server tries again, and `DROP TABLE ... SYNC` waits all this time. `KILL QUERY` ends only the waiting: the server still drops the table in the background.

### The backlog grows while the age stays small {#dropped-tables-growing}

`namespaces_removing` rises (tile `Drops`, rule `CasNamespaceBacklogGrowing`) while `namespaces_removing_oldest_age_rounds` stays at 1 to 3.

A table waits one or two rounds, so the count follows the drop rate and the length of a round. An age of 2 rounds can be minutes.

**Will `GC` catch up?** Compare the tables dropped with the tables erased.

Dropped per minute, an estimate. **Run it on every server and add the results:** each server logs only its own drops, and each replica of a table is a separate drop for `GC`. The query also counts tables on other disks, and misses other operations that remove a table:

```sql
SELECT toStartOfMinute(event_time) AS minute, count() AS drops
FROM system.query_log
WHERE type = 'QueryFinish' AND query_kind = 'Drop' AND query ILIKE '%DROP TABLE%'
  AND query NOT ILIKE '%ON CLUSTER%' -- each host logs its own drop
  AND event_time > now() - INTERVAL 2 HOUR
GROUP BY minute
ORDER BY minute;
```

Erased per good round: the query adds up what every attempt erased before it. The `GC` leader can move: on a cluster, read `clusterAllReplicas('<cluster>', system.cas_gc_log)`.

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

Multiply the drops per minute by the minutes between two `finished` values, and compare with `tables_erased`. A backlog of one or two such products is normal.

- Erased is close to the drops of the previous round: `GC` keeps up. The backlog is bounded and falls to 0 about two rounds after the last drop. To shrink it, shorten the rounds: see the panel `Phase time and object-store requests over the range` on the SQL `GC` dashboard.
- Erased is lower than drops, round after round: the backlog grows until the drops slow down.
- Erased stays 0 for several rounds while the count grows: check `state` in `system.cas_gc` (`CasGcStopped`) and `namespaces_stuck_removing`, then [stuck removal](#stuck-removal).

## Many departed pool members {#many-departed-members}

**What you see:** `GC` rounds get longer without more data, and the `CheckMountLeases` phase grows. `system.cas_pool_members` lists many members that are not your servers, for example replicas named after pods that are gone. `CasMountsFencedByGC` fires each time `GC` fences one.

**Why.** Each round reads every mount lease of the pool: one `GET` per lease, one after another, `Terminated` and `Fenced` ones too. The phase takes about the number of leases times the latency of one `GET`.

```sql
SELECT disk_name, state, count() AS members
FROM system.cas_pool_members
GROUP BY disk_name, state
ORDER BY disk_name, state;
```

Prometheus cannot show this: it has `Live` and `Fenced` only. The SQL overview dashboard has the panel `Pool members by state`. What the phase costs, per hour:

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

**What to do.** Stop adding members. A `cas_server_root_id` macro that changes with every new pod or host adds one lease each time. Use an id that survives the restart, and keep the `uuid` file on a persistent volume, so a restarted server reclaims its own lease.

`SYSTEM CAS DROP POOL MEMBER` does not shorten the rounds: a removed member keeps its lease object and `GC` still reads it. The statement removes a member for good and discards its data. Use it only for that, after the checks in [bad state C](/antalya/cas/operations/health#member-gone).

## A dropped table or a removal that does not finish {#stuck-removal}

**What you see:** the log repeats `CAS GC namespace removal is stuck ... cleanup evidence is absent because terminal has not folded` (or `because ref-log body '...' is unreadable`, last row of the table), and `CASGCStuckRemovals` grows. Writes to the table fail with `is Removing in the catalog` or `a removal write may still land`.

A removal turned the table's catalog row `Removing` and did not finish. These four operations remove a table: `DROP TABLE`, the last step of a table rename that moves data, `SYSTEM UNFREEZE`, `SYSTEM CAS DROP POOL MEMBER`. While the row is `Removing`, writes are refused and reads see no data after a restart or remount. The data stays in the bucket until the removal completes. The warning starts after 10 `GC` rounds and repeats every round.

**Which server and table?** For a table in an `Atomic` database the warning names `<server id>/store/<3 hex>/<table UUID>@cas@`. The first part is always the `cas_server_root_id` of the server that owns the table.

No tool returns the row to `Live`. The fix depends on the operation:

| Operation | Fix |
|---|---|
| `DROP TABLE` in an `Atomic` database | The server retries the drop and logs `Cannot drop table ... Will retry later.`. A retry that succeeds finishes the removal. A warning that persists means the retry keeps failing: read its error |
| `DROP TABLE`, and the server that ran it is down | Start that server: only it can finish its removal. The row goes a few `GC` rounds after the start. Do not run `SYSTEM CAS DROP POOL MEMBER` for this. Other tables are not affected. If the server will never return: [remove a dead server](/antalya/cas/operations/servers#remove-dead) |
| `DROP TABLE` in an `Ordinary` database | The failed drop re-attaches the table. Run `DROP TABLE` again |
| `SYSTEM CAS DROP POOL MEMBER` | Rerun it under the rerun rule on [add and remove servers](/antalya/cas/operations/servers#rerun-rule) |
| `SYSTEM UNFREEZE WITH NAME` | A rerun finishes the removal only while another table under that backup name still has a part. Otherwise [file a bug](/antalya/cas/operations/debugging#filing-a-bug) |
| A failed rename that moved data (`RENAME TABLE move was only partially applied`) | Not a stuck removal: see [a table split by a failed rename](#rename-split) |
| The log says `ref-log body '...' is unreadable` | A ref log object is lost or damaged: data loss. First [stop `GC` on every server](/antalya/cas/operations/debugging#hold-gc). Do not drop anything, and do not put the object back by hand. Stop writes to the table, keep the pool as it is, and [file a bug](/antalya/cas/operations/debugging#filing-a-bug) with the key and the full message |

**`a removal write may still land`.** A `DROP` sent its `Live -> Removing` catalog write and then failed, so the write may still apply. The table stays closed for writes until a retried drop succeeds, even while its row reads `Live`. The log has `the outcome of its Live -> Removing catalog write is unknown`. **In an `Atomic` database, do not run `DROP TABLE` again: the server retries by itself, and the name can already belong to a new table.** In an `Ordinary` database, run `DROP TABLE` again. If the error repeats, restart the server; in an `Ordinary` database, then drop the table again. Restart only when the store answers ([why](/antalya/cas/operations/health#store-throttling)). A restart reopens the table for writes only while its row still reads `Live`, and does not cancel the removal write ([removal](/antalya/cas/architecture/namespaces#removal)).

`its catalog row is Removing, so this server closes it` alone is normal after a drop on another server or before a restart, until `GC` erases the row.

## A table split by a failed rename {#rename-split}

**What you see:** `RENAME TABLE` fails, and the log has `RENAME TABLE move was only partially applied: the table is SPLIT across namespaces '...' and '...'`.

**Do not repeat the rename, although the log line says so, and do not drop the table.** [File a bug](/antalya/cas/operations/debugging#filing-a-bug) with the log lines of the failure.

The table stays attached under its old name. Parts that already moved to the new namespace cannot be read. A repeat can lose track of them: a rename into an `Atomic` database takes a new UUID each time.

Only a rename that involves an `Ordinary` database can split a table. A rename between `Atomic` databases moves no data.

## A server died {#server-died}

**If its disks survive, do not remove it: [move them to new hardware](/antalya/cas/operations/servers#replace-hardware).** A removal loses every part that no other replica has.

**Removal is irreversible: it drops the member's tables. Do the [checks](/antalya/cas/operations/servers#remove-checks) first.** Then follow [remove a dead server](/antalya/cas/operations/servers#remove-dead).

| You see | Do |
|---|---|
| `pool member is alive or contended`, but the member is down | `Expired` is not proof of death. Wait for `Fenced`: [remove a dead server](/antalya/cas/operations/servers#remove-dead). Never delete a mount lease object to make the statement succeed |
| `status = 'RetirementUnverified'`, or a nonempty `warnings` column | The run stopped early. Follow the [rerun rule](/antalya/cas/operations/servers#rerun-rule). `namespaces_pending_gc` alone is not a reason to rerun |

## The servers show different `pool_id` {#pool-id-differs}

A wrong `endpoint` (a typo in the pool prefix, or a different `{shard}` value) opened another pool on one server, usually a new, empty one. Compare `pool_id` in `system.cas_disks` on every server that should share a pool. Compare the `endpoint` too, with its macros expanded: an offline copy of a pool has the same `pool_id`.

**Before you restart, stop writes to the server with the wrong `endpoint` and check what it wrote.** After the fix, this server does not see the parts under the wrong prefix. A part that no other replica has is then lost, also on a `ReplicatedMergeTree` table. While the server still runs with the wrong `endpoint`:

- Run `SYSTEM FLUSH ASYNC INSERT QUEUE` on it: a restart would write the buffered rows under the wrong prefix.
- Then run `SYSTEM SYNC REPLICA <table>` on the other replicas. It must finish, and `system.replication_queue` there must hold no `GET_PART` entry.
- Copy out the rows of every part that no other replica has.

On the server with the wrong `endpoint`, list the parts it holds on the disk:

```sql
SELECT database, table, count() AS parts, sum(rows) AS rows
FROM system.parts
WHERE disk_name IN ('cas', 'cas_cache') AND active -- change: the CAS disk and its cache disk
GROUP BY database, table;
```

1. Fix the `endpoint` of that server: its pool prefix must equal that of the other replicas of its shard. Restart it.
2. Compare `pool_id` again.
3. Parts that the right pool lacks and `Keeper` lists for this replica are fetched again from another replica. Watch `system.replication_queue` and `system.detached_parts`.

A lost table looks like this:

- `ReplicatedMergeTree` with no other replica: the server log has `Part <name> is lost forever` at `Error` level, each lost part is replaced by an empty part, and `lost_part_count` in `system.replicas` is above `0`.
- Plain `MergeTree`: the part is simply absent. Nothing is logged.

The wrong prefix keeps its copy of the data. `CAS` does not clean it up, and deleting objects by hand is not supported. Leave the prefix, and [file a bug](/antalya/cas/operations/debugging#filing-a-bug) if you need it removed. Prevent it with one `endpoint` per pool: see [two servers: common mistakes](/antalya/cas/two-servers#mistakes).

## Check-tool findings {#fsck-findings}

`SYSTEM CAS FSCK` and `clickhouse-disks ... cas-fsck`. What each finding column means and what to do: [read the result](/antalya/cas/operations/debugging#output-fsck). A scan that hangs other statements or hits a memory limit: [how long it runs](/antalya/cas/reference/statements#fsck-duration). Other symptoms:

| You see | Cause | Do |
|---|---|---|
| `CASGCUndecodableBlobBody` grows | A body at a blob key is shorter than the blob envelope. `GC` makes no intent and deletes nothing | Find the key in the log line or in the `BlobHeaderValidate` row of `system.cas_log`. `GC` never reclaims the object. Keep it and [file a bug](/antalya/cas/operations/debugging#filing-a-bug) with the key |
| `cas-fsck` times out (default `--timeout` 600 s) | The pool is large | Raise `--timeout`, or run with `--partial` for the counts of finished phases (the exit code stays 1), or `--namespace <prefix>` |
| `is_partial = 1` without `--partial` | The scan could not check some tables | See `ScanPartial` in [read the result](/antalya/cas/operations/debugging#output-fsck) |

### A blob is missing from the store {#missing-blob}

A query fails with an S3 `NoSuchKey` (`The specified key does not exist`) on a key under `blobs/`. A missing manifest fails with `live ref names manifest at <key> but its object is missing`. Do the same, but use `event_type = 'ManifestRead'` in step 2 (`ref_name` is empty) and read `manifests_missing_or_mismatched` in step 3.

1. **[Stop `GC` on every server of the pool](/antalya/cas/operations/debugging#hold-gc) first.** Do it before any scan: `GC STOP` waits for a running `FSCK`.
2. List the failed reads:

   ```sql
   SELECT event_time, disk_name, namespace, ref_name, files.name, blob_hash, object_key, query_id
   FROM system.cas_log
   WHERE event_type = 'BlobRead' AND reason = 'ObjectAbsent'
   ORDER BY event_time;
   ```

   `namespace`, `ref_name` and `files.name` name the table, part and file; `object_key` is the missing key. Each mounted pool writes at most 16 such rows per 60-second window, so a long list is cut. `CASBlobReadAbsent` counts every failed read, and `CASBlobReadAbsentRowsSuppressed` the rows left out.
3. Run `SYSTEM CAS FSCK <disk>`. `blobs_missing` counts suspected missing blobs across the whole pool. Check `is_partial` and `namespaces_unchecked`, then match the exact `object_key` to a `missing` row of `cas-fsck --detail`.
4. Collect what [filing a bug](/antalya/cas/operations/debugging#filing-a-bug) lists. Change nothing on the pool before that.
5. Restore the affected table or partitions from a [backup](/antalya/cas/operations/backup#restore) into a new table. Do not restore into the damaged table with `allow_non_empty_tables`: that duplicates its good rows. `GC` does not repair a missing body.

The part is unreadable until the data is restored. Removing pool objects by hand, or a bucket lifecycle rule, is unsupported: see [what must not run on the bucket](/antalya/cas/bucket-requirements#must-not).

## Messages that look like errors but are normal {#normal-noise}

A healthy pool shows these in `system.errors`, `system.cas_log` and the server log.

| You see | Why it is normal | When it is NOT normal |
|---|---|---|
| `system.errors`: `NO_REPLICA_HAS_PART`, `last_error_message` = `Source <host> did not prove it still holds the manifest it offered for part <part> by relink; the relink is abandoned and the fetch will be retried later`. The log line is at `Information` level | A replica tried a relink fetch and the source could not confirm it. The queue retries later | The same part keeps failing and never arrives. Then read the `CASRelinkConfirmRefused*` events on the source server named in the message: the one that rises names the cause. If none rises, the source did not answer: check that server and the network |
| `system.cas_log`: `event_type = 'BuildAbort'`, `status = 'Ok'`, empty `reason`, `thread_name = 'Fetch'`, in the same second as the line above | The part write of the abandoned fetch ended without publishing. `reason = 'NamespaceRemoved'` means the table was dropped meanwhile | `status` other than `Ok`, or `BuildAbort` rows from `INSERT` threads that do not stop while the inserts fail |
| Log, `Warning`: `CAS gc: ... slow or failed blob delete requests lowered the request ceiling` | A delete request was slow or failed with a retryable error, so `GC` sends smaller requests for a while. See [delete requests](/antalya/cas/configuration#gc-blob-delete-request-size) | `phase_metrics['delete_blob_keys_per_chunk']` stays at `1` or far below `cas_gc_blob_delete_initial_chunk_keys` round after round on `PhaseFinish` rows of `DeleteScheduledBlobs` with `phase_metrics['delete_chunks'] > 0`, or `blob_delete_failures` in `system.cas_gc_log` is above `0` |
| Log, `Warning`: `Will mimic <replica>`, then many `Source replica does not have part <part>. Removing it from ZooKeeper` lines, after a server was away for a long time | The replication log that this replica needed was already cleaned. It copies the part list of another replica and fetches what it misses | The server was not away. Or the lines end with `Removing it from working set`: a local part that the other replica does not have leaves the table. Look for it in `system.detached_parts` (`clone_...`) |
| `CasMountsFencedByGC` fires for a server that you stopped by force | `GC` closed the lease of the dead server. The `MountFence` row in `system.cas_log` of the `GC` leader names it in `server_root_id` | The row names another server, or you stopped it cleanly |
| `last_error_message` of an S3 error ends with `This error is expected for S3 disk.` | The pool asked for a key that may be absent (an `If-Match` write of a deleted key, a read of a key not there yet). The store's `404` is an answer | Not normal when the error kind before the suffix is not a missing key or a failed precondition that the pool asked about. A timeout or 5xx inside a delete, a multipart upload or a request on the mount lease can also carry the suffix. With `This error happened for S3 disk.`: `NoSuchKey` means a key the pool needs is missing; `NoSuchBucket` means a wrong bucket or endpoint |

## Stopping `CAS` work {#stopping-cas-work}

`KILL QUERY` and time limits stop `CAS` work only where a stop leaves the state a storage failure there would leave. Check before you repeat a statement.

| Stopped | What happens | Then |
|---|---|---|
| An `INSERT` that uploads a part | `QUERY_WAS_CANCELLED` after `KILL QUERY`, `TIMEOUT_EXCEEDED` at `max_execution_time`. Parts committed before the stop stay. The part in flight has an unknown outcome | [Reconcile first](/antalya/cas/operations/health#failed-insert) |
| A merge, mutation, fetch or move that uploads a part | The upload stops and the source parts stay active. The log may show `Cancelled merging parts` (`ABORTED`): expected. `SYSTEM STOP MERGES`, `STOP FETCHES`, `STOP MOVES`, `KILL MUTATION`, `DROP TABLE`, `DETACH TABLE` and shutdown stop it. `KILL QUERY` on a foreground `OPTIMIZE` does not: the merge runs under its own task. `SYSTEM STOP MERGES ON VOLUME` does not either: it changes only which merges start | Eligible work is scheduled again after `SYSTEM START` or a restart |
| `SYSTEM CAS FSCK` | Ends with `QUERY_WAS_CANCELLED` or `TIMEOUT_EXCEEDED` within a few requests. No report, not a failed run | Statements waiting behind its lifecycle lock cannot be killed |
| `SYSTEM CAS GC RUN`, `SYSTEM CAS DROP POOL MEMBER` | Stops at its next step. A stopped `GC` round is `Cancelled` or `Failed` in `system.cas_gc_log`. A `DROP POOL MEMBER` stopped after its drain began leaves the member `Retired` and unverified | Check the rerun rule before you run it again |

A stop can leave leftovers:

- An incomplete multipart upload of a cut blob body. The server aborts it. If the abort fails, the upload stays until the bucket's lifecycle rule removes it ([abort rule](/antalya/cas/bucket-requirements#multipart-rule)).
- A `tmp-fetch_` or `moving/` directory. A `moving/` directory is removed when the table loads again (`allow_remove_stale_moving_parts`, on by default). `ALTER TABLE ... DROP DETACHED PART` removes a leftover under `detached/` and needs `allow_drop_detached`.

**A stop does not mean that no more requests are sent**, and a stopped call can take long to return. A stopped metadata write can return `ABORTED` (236) with `conflict`, or `NETWORK_ERROR` (210) with `the write is unresolved`. An unresolved write may have landed: check the table before you repeat it.

## A detached part whose name has a prefix {#attach-prefixed-detached-part}

The server detaches a part it does not trust under a name such as `broken_all_0_0_0_2` or `covered-by-broken_all_0_0_0`. This recipe covers one cause: `CHECK TABLE` reported `file <projection>_<n>.tmp_proj not in manifest` (code 107) for a part whose projection was rebuilt, and on a `ReplicatedMergeTree` table detached it. The rows are intact. For any other reason a `broken_` part may hold damaged data: do not attach it this way.

Before you attach:

- With several replicas, wait: the replica fetches the part again by itself (`system.replication_queue`). Attaching next to a pending fetch duplicates rows.
- List candidates in `system.detached_parts` and the active parts in `system.parts`. Attach the `broken_` part, the newest version of its block range. A `covered-by-broken_` part is older and lacks later mutations: deleted or updated rows come back.
- Check that the rows are missing from the table. `ATTACH PART` can add rows that are already there: on `ReplicatedMergeTree` it refuses only a part with the same checksum, and only within the deduplication window.
- Never attach parts with overlapping block ranges, or a part that overlaps an active part.

Then, in this order:

1. Attach the part. The first argument is the part name without the prefix, the second the directory under `detached/`. Check that it is active.

   ```sql
   ALTER TABLE db.t ATTACH PART '<part name>' FROM '<directory in detached>';
   ```

2. Rewrite it: `OPTIMIZE TABLE db.t FINAL SETTINGS alter_sync = 2`. Attaching leaves the manifest unchanged, so the part still fails the check. Check that the active part has a new name.
3. Only now run `CHECK TABLE`. On a `ReplicatedMergeTree` table an earlier check detaches the part again, and with one replica the lost range is replaced by an empty part.

## Startup errors on tables {#other-startup}

| You see | Cause | Do |
|---|---|---|
| A table that does not use a `CAS` disk fails to load with `NETWORK_ERROR` and `content-addressed disk '<name>' -- mount lease not held` | The check for orphaned parts probed an extra `CAS` disk that was not `Live` ([tables with another storage policy](/antalya/cas/configuration#orphaned-parts-search)) | Restart ClickHouse once the `CAS` disk is available. For later loads set `search_orphaned_parts_disks = 'local'` on the table if the `CAS` disk is on remote object storage, or `'none'` if it is on local object storage |
| A table stays unavailable after a transient `NETWORK_ERROR` at start | A failed table load job is not retried | Restart the server once the store answers, or issue a fresh load for the table |

## Other symptoms {#other-symptoms}

| You see | Cause | Do |
|---|---|---|
| Writes or `ALTER` fail with a `READONLY` error on a `CAS` disk | The disk was opened with `<readonly>true</readonly>`, as every offline `clickhouse-disks` inspection tool does | A production disk that serves writes must not carry `<readonly>true</readonly>` |
| Part metadata looks stale after an out-of-band change to the pool | The part-folder view cache serves a retained view | Diagnosis only: set `cas_part_folder_cache_bytes = 0` and `cas_manifest_decode_cache_bytes = 0`, then run `fsck`. These are not steady-state settings |
| A wide merge (thousands of columns) fails with a port-exhaustion error | A wide part can need a request per column in one merge, and local ephemeral ports run out | Lower merge concurrency on that table, or widen the host's ephemeral port range |
| `CREATE TABLE` right after `DROP TABLE` of the same name fails for some minutes (`Ordinary` database) | `GC` has not erased the old table's row yet | Retry later. Use an `Atomic` database: [status and limits](/antalya/cas/roadmap#statements) |
