---
description: 'Checks that tell whether a content-addressed storage (CAS) pool is healthy, and what to do in the common bad states.'
sidebar_label: 'Health'
sidebar_position: 1
slug: /antalya/cas/operations/health
title: 'CAS Health Checks'
doc_type: 'guide'
---

# CAS health checks {#health}

Run these checks to see whether a CAS pool is healthy. Each check is one query, one metric and one alert rule. Terms are in the [glossary](/antalya/cas/how-it-works#glossary). All pages: [overview](/antalya/cas).

**Daily check: checks 1, 2 and 3.** The disk accepts writes, one server leads `GC`, garbage does not pile up. On one server:

```sql
SELECT disk_name, state, is_read_only, write_admission_remaining_milliseconds > 0 AS can_write FROM system.cas_disks;
SELECT disk_name, state, is_leader, last_success_time, blobs_condemned_oldest_age_rounds FROM system.cas_gc;
```

On all servers at once ([find `<cluster>`](#check-gc-leader)):

```sql
-- change: <cluster>, the disk name
SELECT hostName() AS host, disk_name, state, is_read_only, write_admission_remaining_milliseconds > 0 AS can_write
FROM clusterAllReplicas('<cluster>', system.cas_disks) WHERE disk_name = 'cas';
SELECT hostName() AS host, state, is_leader, last_success_time, blobs_condemned_oldest_age_rounds
FROM clusterAllReplicas('<cluster>', system.cas_gc) WHERE disk_name = 'cas';
```

Healthy: every writing server is `Live` with `is_read_only` = `0` and `can_write` = `1`; exactly one `is_leader` = `1` per pool (with one pool per shard: per shard); no `Stopped`; `last_success_time` on the leader is a few minutes old at most; `blobs_condemned_oldest_age_rounds` is `NULL`, or below 120 and not above yesterday's value. **If `last_success_time` is old, the garbage figures can be frozen: go to [check 4](#check-gc-rounds).**

| I see | Go to |
|---|---|
| `state` is `IdentityLost` or `PoolReplaced` | Waiting does not help. Do not restart yet: [identity errors](/antalya/cas/reference/errors#identity-and-members) |
| `state` is `WritesPaused` or another value that is not `Live`; or `INSERT` fails with code 210 | [Bad state A](#writes-paused) |
| An `INSERT` failed with a CAS error: was the data written? | [Failed insert](#failed-insert) |
| No `GC` leader, `Stopped`, garbage grows | [Bad state B](#gc-not-running), [E](#garbage-piling-up) |
| A server does not answer, a member is `Expired` or `Fenced` | [Bad state C](#member-gone) |
| A server does not finish its start after a hard kill | [Restart wait](#restart-wait) |
| `S3ReadRequestsThrottling` or `S3ReadRequestsErrors` rises | [Bad state D](#store-throttling) |
| `system.cas_log` or `system.cas_gc_log` do not exist | [Enable the log tables](/antalya/cas/operations/monitoring#enable-logs) |

## The checks {#checks}

Run every query on each server of the pool, unless the check says otherwise. Replace `cas` with your disk name. Metric names are for the disk `cas`; the [naming rule](/antalya/cas/operations/monitoring#metric-names) gives the full Prometheus name.

| Check | Healthy | Metric | Alert |
|---|---|---|---|
| [1. The disk accepts writes](#check-disk) | `Live`, `is_read_only` `0`, write time left above `0` | `CASDiskIsLive_cas` | `CasWritesPaused`; for short pauses `CasWritesPausedRepeatedly` |
| [2. One server leads `GC`](#check-gc-leader) | One `is_leader` = `1` in the pool; `last_success_time` recent | `CASGCIsLeader_cas` | `CasNoGcLeader` |
| [3. Garbage does not pile up](#check-garbage) | Age `NULL`, or below 120 rounds and not growing | `CASPoolBlobsCondemnedOldestAgeRounds_cas` | `CasOldestGarbageAgeHigh`, `CasGarbageShareHigh` |
| [4. `GC` rounds succeed](#check-gc-rounds) | `Ok` or `TooFewChanges` on the leader | `CASGCRoundsFailed` (event) | `CasGcRoundsFailed`, `CasGcNoFirstSuccess` |
| [5. All servers are in the pool](#check-members) | One `Live` row per writer. Run once per pool | `CASPoolServerRootsLive_cas` | `CasPoolMemberMissing` |
| [6. No wedged namespace](#check-wedged) | `0` | `CASNamespacesWedged_cas` | `CasRefAppendStuck` |
| [7. Few failed store requests](#check-errors) | Small, steady | `cas_requests_total` | No alert on this share. Related: `CasServerRootListErrors`, `CasServerRootCasErrors`, `CasOtherGetErrors` (built-in file), `CasStoreErrorRatioHigh` (all S3 requests) |

Notes for all checks:

- `system.cas_log` and `system.cas_gc_log` exist only if the server config has the `cas_log` and `cas_gc_log` sections: [enable the log tables](/antalya/cas/operations/monitoring#enable-logs).
- `system.cas_disks` and `system.cas_gc` answer from memory, also during a store outage. `system.cas_pool_members` lists the bucket: during an outage it can hang for minutes, so set `max_execution_time` or run the client under `timeout 30`.
- Counters such as `system.errors` and `ProfileEvents` never go down. To see whether a problem is over, compare two samples or use `rate`.
- All alert rules and their first actions are in [monitoring](/antalya/cas/operations/monitoring#alert-rules). Metrics are in [key metrics](/antalya/cas/operations/monitoring#key-metrics). The `SYSTEM CAS` statements need [separate privileges](/antalya/cas/reference/statements).

### Check 1. The disk accepts writes {#check-disk}

```sql
SELECT disk_name, state, state_detail, is_read_only, write_admission_remaining_milliseconds FROM system.cas_disks;
```

A server that should write is healthy when `state` is `Live` with an empty `state_detail`, `is_read_only` is `0`, and `write_admission_remaining_milliseconds` is above `0`. The last one drops between renewals and jumps back after each. A read-only disk can be `Live` and still refuse writes.

Writes stop some seconds before the lease ends: see [lease timing](/antalya/cas/configuration#mount-lease-costs). Not healthy: [bad state A](#writes-paused).

### Check 2. One server leads `GC` {#check-gc-leader}

```sql
SELECT disk_name, state, is_leader, last_success_time FROM system.cas_gc;
```

Healthy, across all servers of the pool:

- Exactly one server of the pool has `is_leader` = `1`, with `state` `Idle` or `Running`. The others show `Follower`. `is_leader` is what each server believes: compare all servers of the pool.
- On the leader, `last_success_time` is recent. No server shows `Stopped`.

To see every server in one query, use `clusterAllReplicas('<cluster>', system.cas_gc)`. `<cluster>` is a cluster of `remote_servers` in the server config. Find it with:

```sql
SELECT DISTINCT cluster FROM system.clusters;
```

`cas_gc_interval_sec` (60 s by default) is the wait between rounds. After a leader stops, another server takes over in 1 to 2 minutes.

No leader in the pool means `GC` does not run. `Stopped` stops only the scheduler of that server. Both: [bad state B](#gc-not-running).

### Check 3. Garbage does not pile up {#check-garbage}

Run it on the leader (check 2 finds it):

```sql
SELECT disk_name, statistics_time, blobs_condemned, blobs_condemned_oldest_age_rounds,
       blobs_condemned_stored_bytes / nullIf(blobs_condemned_stored_bytes + blobs_referenced_payload_bytes + blobs_referenced * 256, 0) AS garbage_share
FROM system.cas_gc;
```

**Healthy: `blobs_condemned_oldest_age_rounds` is `NULL`, or below 120 rounds and not growing, and rounds succeed (check 4).** 120 rounds is about 2 hours at the default 60 s interval. Compare with yesterday's value. Read `statistics_time` first: the other columns are as of that time. A quiet pool publishes no new statistics, so an old `statistics_time` alone is not a failure.

- `garbage_share` is approximate and a lower bound. It uses a blob header of 256 bytes (`blob_header_len`) and leaves out blobs that no part references but `GC` has not condemned yet.
- `NULL` means the figure is unknown: [unknown sums](/antalya/cas/operations/monitoring#pool-statistics-unknown-sums). A `NULL` age means no candidate waits, or no statistics. An unknown value has no metric. It is never `0`.
- `blobs_condemned` also counts blobs whose body `GC` already deleted. "N blobs, 0 bytes" is normal.
- While `GC` is stopped on every server, or its rounds fail before they commit, the statistics freeze and can show `0` while garbage grows.

To measure the bucket itself, run `clickhouse-client --format Vertical --query "SYSTEM CAS FSCK cas"`. Garbage is `blobs_listed_stored_bytes` minus `blobs_reachable_stored_bytes`, valid only if the scan was complete. `FSCK` lists the whole pool and reads every manifest: run it rarely, not during an incident ([how long it runs](/antalya/cas/reference/statements#fsck-duration), [counters](/antalya/cas/reference/statements#fsck-unreferenced)).

**The age keeps growing, or `CasOldestGarbageAgeHigh` or `CasGarbageShareHigh` fires:** follow [bad state E](#garbage-piling-up).

### Check 4. `GC` rounds succeed {#check-gc-rounds}

`system.cas_gc_log` is local to each server: run the query on every server.

```sql
SELECT status, count() AS rounds
FROM system.cas_gc_log
WHERE disk_name = 'cas' AND event_type = 'RoundFinish' AND event_time > now() - INTERVAL 1 HOUR
GROUP BY status;
```

Healthy:

- Leader: `Ok` and `TooFewChanges`. `TooFewChanges` is a cheap round with little to do.
- Followers: `NotLeader`.
- The event `CASGCRoundsFailed` stays at zero or rare.

**What to do:**

- A leader with no good round yet is normal for a few minutes after a restart. `CasGcNoFirstSuccess` fires when a server leads and no server has reported a good round for 10 min: read `last_error` in `system.cas_gc` on the leader.
- One `Failed` row with `ABORTED` and `gc/state moved` after a change of the leader is expected: the old leader lost its commit. See [a paused server](/antalya/cas/operations/troubleshooting#vm-pause).
- Repeated `Failed` rows on the leader: read the `error` column of those rows, then follow [bad state B](#gc-not-running). Store errors in it: [bad state D](#store-throttling).

### Check 5. All servers are in the pool {#check-members}

Run it once per pool:

```sql
SELECT server_root_id, state, is_retirement_verified FROM system.cas_pool_members WHERE disk_name = 'cas';
```

Compare the rows with the list of `cas_server_root_id` values you expect to write. A read-only mount has no row.

| `state` | Meaning |
|---|---|
| `Live` | Healthy. One row per expected writer |
| `Terminated` | The server stopped cleanly. Check that you expect it |
| `Expired` | The lease ended more than half of `cas_mount_lease_ttl_ms` ago, as the reading server sees it. The server may be dead or only slow |
| `Fenced` | The lease was durably revoked, by `GC` or by the server itself. It does not prove that the process is dead |
| `Retired` | The server id was removed from the pool. `is_retirement_verified` = `1` means the removal is complete, `0` means it is not: read the [rerun rule](/antalya/cas/operations/servers#rerun-rule) before you run the removal again |
| `Corrupt` | The mount body, or the owner object of a stopped member, does not decode. Do not remove the member: see [`system.cas_pool_members`](/operations/system-tables/cas_pool_members) |

A dead server shows `Live`, then `Expired` or `Fenced`. `Fenced` can come first.

`CASPoolServerRootsLive_cas` counts live members. It is only as fresh as the newest `GC` statistics, freezes while `GC` is stopped, and counts a dead server as live until `GC` has observed it long enough. The pool does not store how many members to expect: `CasPoolMemberMissing` has the number written in, so set it.

### Check 6. No wedged namespace {#check-wedged}

```sql
SELECT disk_name, namespaces_wedged FROM system.cas_disks;
```

A namespace (a table in the pool) is wedged when one of its writes has an unknown outcome: its later writes fail until the server settles that write. A value above `0` goes with failed inserts: see [CAS commit errors](/antalya/cas/operations/troubleshooting#cas-commit-errors).

### Check 7. Few failed store requests {#check-errors}

```sql
SELECT sumIf(value, labels['outcome'] = 'error') / nullIf(sum(value), 0) AS error_share
FROM system.dimensional_metrics
WHERE metric = 'cas_requests_total';
```

The query returns the share of failed attempts since server start (`NULL`: no traffic). It counts every failed attempt, including attempts that a retry completed. No alert rule reads this share. Use `rate` in Prometheus for a trend: [reading `cas_requests_total`](/antalya/cas/operations/monitoring#reading-cas-requests-total).

## Bad state A. Writes are paused {#writes-paused}

First look, on the server that refuses writes:

```sql
SELECT disk_name, state, state_detail, write_admission_remaining_milliseconds, last_lease_renewal_error FROM system.cas_disks;
```

**What you see:**

- `system.cas_disks`: `state` = `WritesPaused`, `write_admission_remaining_milliseconds` = `0`.
- Prometheus: `CASDiskIsLive_cas` = `0`, `CASDiskWritesPaused_cas` = `1`, the event `CASMountWritePauses` rises.
- An `INSERT` that writes to the disk fails with code 210 (`NETWORK_ERROR`) or waits. A `SELECT` of column data fails the same way, later than writes. `SELECT count()` can still work.
- Replicas can differ in `count()` until they converge.
- **Before you retry a failed `INSERT`, read [failed insert](#failed-insert).** The message can hold the refusal text inside a commit phrase.
- Table refs are refused for the last `cas_lease_safety_margin_ms` before the lease deadline. The message says `reads and writes of this disk are refused until the mount lease renewal is confirmed; retry the query then`.
- `last_lease_renewal_error` in `system.cas_disks` names the failing request, for example `PUT pool/gc/server-roots/node1/mount: ... No route to host`.
- How close a renewal came to the deadline: `remaining_confirmed_budget_ms` in the log line `CAS mount renewal '<id>' recovered after ...` (`system.text_log`, logger `CasMountLeaseRenewer`).

`state_detail` names the cause:

| `state_detail` starts with | Meaning | What ends it |
|---|---|---|
| `the remaining mount lease is too short for a write` | Renewals do not commit in time | A confirmed renewal that leaves enough lease. No restart |
| `the mount lease was lost and the server is remounting` | The lease expired or was fenced | The remount. It needs the store. No time is guaranteed |
| `the mount fence is lost while the pool is still published` | The pool is being forgotten, for example by `SYSTEM CAS FORGET` | Nothing: writes stay refused. Read `state` again |

**What to do:**

1. Read `state_detail` and `last_lease_renewal_error`. Take several samples: each new renewal starts with an empty error, which stays empty until a request fails. If every server of the pool is paused at once, the cause is the store or the network, not a server.
2. Fix the path to the store: network, DNS, credentials, endpoint, throttling. The endpoint is the `<endpoint>` key of the disk in the config the server loaded. A full network link has the same effect as a slow store. If short pauses repeat in every cycle, see [pauses in every cycle](/antalya/cas/operations/troubleshooting#code-210).
3. For the first two causes, wait. The disk returns to `Live` by itself.
4. Decide about each failed `INSERT` from its message: [failed insert](#failed-insert).

**When did the pause happen?** `non_live_start_time` in `system.cas_disks` shows only the current pause. For history, read `CASDiskIsLive_cas` from `system.asynchronous_metric_log`. A pause shorter than its collection interval is missed.

```sql
SELECT toStartOfMinute(event_time) AS minute, min(value) AS min_is_live
FROM system.asynchronous_metric_log
WHERE metric = 'CASDiskIsLive_cas' AND event_time > now() - INTERVAL 1 DAY
GROUP BY minute
HAVING min_is_live = 0
ORDER BY minute;
```

## Bad state B. `GC` does not run {#gc-not-running}

**What you see:**

- `system.cas_gc`: `state` = `Stopped`, or no server has `is_leader` = `1`.
- Prometheus: `CASGCIsStopped_cas` = `1` on a stopped server, `CASGCIsLeader_cas` sums to `0`. `CASGCLastSuccessAgeSeconds_cas` grows or is absent.
- The numbers of check 3 do not change. Space in the bucket keeps growing.

**Why:** someone ran `SYSTEM CAS GC STOP`, or the scheduler stopped by itself (the pool was replaced, lost its identity or is being forgotten). `Disabled` instead of `Stopped` means the disk has no `GC` scheduler: `cas_gc_enabled` is off, the disk is read-only, its pool is not mounted, or `SYSTEM CAS FORGET` ran on this server ([`system.cas_gc`](/operations/system-tables/cas_gc)). A pool where no server runs a scheduler collects no garbage.

**What to do:**

1. A `Stopped` server is not a pool outage: another server can lead. On each server, see which server leads and when `GC` last succeeded:

    ```sql
    SELECT disk_name, state, is_leader, gc_stopped_since, last_success_time, last_error FROM system.cas_gc;
    ```

2. Find out why `GC` was stopped. `gc_stopped_since` in `system.cas_gc` (or `CASGCStoppedSeconds_cas`) says since when. `SYSTEM CAS GC STOP` writes no row to `system.cas_log`: search the query log of each server.

    ```sql
    SELECT event_time, user, query
    FROM system.query_log
    WHERE type = 'QueryFinish' AND query ILIKE 'SYSTEM CAS GC STOP%'
    ORDER BY event_time DESC
    LIMIT 10;
    ```

3. A stop can be deliberate: see [stopping GC to keep evidence](/antalya/cas/operations/debugging#hold-gc). Ask before you resume.
4. Read `state` in `system.cas_disks` and the server log. A scheduler that stopped by itself can reject `START` until the pool is usable again.
5. Resume only the servers you intend to resume: `SYSTEM CAS GC START cas;`.
6. Do not resume with `SYSTEM CAS GC RUN` or a restart: both bypass a stop. A manual run can also claim a free lease, so avoid it while `GC` is held for an investigation.
7. Expect delay. The first round after a long stop can run long, and freed blobs are deleted from the second round on (an intent first, then the delete).

## Bad state C. A server is gone {#member-gone}

First look, on a live server of the pool:

```sql
SELECT server_root_id, hostname, state, server_uuid, writer_epoch FROM system.cas_pool_members WHERE disk_name = 'cas';
```

**What you see:**

- `system.cas_pool_members`: the row of the server is `Expired` about 60 s after its last renewal with default settings. A `GC` round can fence it first or later, and the row then shows `Fenced`.
- The server does not answer.

**If the server is lost but its disks survive, do not remove it: [move them to new hardware](/antalya/cas/operations/servers#replace-hardware).** A removal loses every part that no other replica has.

**The server will come back.** Start it. After a hard kill it waits before it mounts: [the restart wait](#restart-wait).

**The server is gone for good.** **Removing it is irreversible: it drops every table this server owned in the pool. Do the [checks](/antalya/cas/operations/servers#remove-checks) first, run it once, on one other live member, never with `ON CLUSTER`. The row must be `Terminated` or `Fenced`; `Expired` is refused.**

Then remove it with `SYSTEM CAS DROP POOL MEMBER`, as in [remove a dead server](/antalya/cas/operations/servers#remove-dead).

### Restart wait after a hard kill {#restart-wait}

**What you see:** the server does not finish its start, and does not answer queries or scrapes. Its log has `Attempting to mount content-addressed server root <id> after node change or hard restart; waiting ~<N> ms`, or `a stale-looking mount lease is held by ...`. After the server answers, `system.cas_log` has a `MountClaim` row with `status = 'Deferred'` and `reason = 'HolderMaybeAlive'`. It is not an error.

A server that died without releasing its mount lease waits at its next start until its old mount lease object has stayed unchanged for a fixed time. The disk is created only after the wait.

- **How long:** about 51 s from the process start, with default settings. A longer lease makes it longer: [lease timing](/antalya/cas/configuration#mount-lease-costs).
- **During the wait** the port is closed: a client gets `Connection refused` (code 210).
- **Find the lease time** of the dead server on a surviving one:

    ```sql
    SELECT server_root_id, state,
           dateDiff('millisecond', lease_renewal_time, lease_expiration_time) AS lease_ms
    FROM system.cas_pool_members
    WHERE disk_name = 'cas' AND server_root_id = 'replica-2';
    ```

- **A restart during the wait** starts it from zero. Wait it out.
- Code 210 after the server has started is not the restart wait. Read the full message and `state` in `system.cas_disks`: [bad state A](#writes-paused).
- `cas_unsafe_remount_no_delay` skips the wait for a mount lease object with this server's own `server_uuid`. Use it only where one process per `server_uuid` is guaranteed: see [lease TTL costs](/antalya/cas/configuration#mount-lease-costs).

## Bad state D. The store throttles or fails requests {#store-throttling}

First look: the latest errors of the server.

```sql
SELECT name, code, value, last_error_time, last_error_message FROM system.errors ORDER BY last_error_time DESC LIMIT 10;
```

**Timeouts and 5xx answers (no 429 or 503):** follow [slow writes](/antalya/cas/operations/troubleshooting#slow-writes).

**What you see:**

- The events `S3ReadRequestsThrottling` and `S3WriteRequestsThrottling` rise. They count 429 and 503 answers together, for every S3 request of the server, not only CAS. If they rise while `CASRequestReissue` does not, look for other S3 users in `system.query_log`.
- Timeouts, 500 answers and `RequestTimeout` are not throttling. They show in `CASRequestReissue`, `S3ReadRequestsErrors` and `S3WriteRequestsErrors`.
- Dashboard panel "Throttling (429 and 503) per second" (`cas-prom-overview`) or "Throttling and object-store errors per second" (`cas-sql-overview`).
- `system.cas_gc_log`: `phase_metrics['delete_blob_throttle_answers']` above `0` in `DeleteScheduledBlobs` rows, for `GC` deletes.
- Writes slow down. If lease renewals fail, `last_lease_renewal_error` names the request.
- `system.cas_log` does not show throttling. It records retried lease renewals and retried or failed blob `HEAD` requests (`BlobProbe`), not every store retry.

**Do not restart servers while the store does not answer.** A server whose `CAS` disk cannot open its pool does not start, and its tables on local disks are not available either. A running server keeps serving them.

**Is it over?** Take the rate of the two events, for example `rate(ClickHouseProfileEvents_S3ReadRequestsThrottling[1m])`. It is `0` when nothing was throttled. A total says nothing about now.

**What to do:**

1. Compare the bucket's request-rate limits with the request rate of the pool: [bucket requirements](/antalya/cas/bucket-requirements), [capacity](/antalya/cas/operations/capacity).
2. If `SlowDown` lasts, lower `cas_blob_upload_pool_size`: [slow writes](/antalya/cas/operations/troubleshooting#slow-writes).
3. If only the deletes of `GC` fail, go on with the next section.

### Only `GC` deletes fail {#gc-deletes-fail}

**What you see:** inserts and reads work, but `GC` rounds fail or delete nothing. When the store throttles deletes, `phase_metrics['delete_blob_keys_per_chunk']` in the `DeleteScheduledBlobs` rows of `system.cas_gc_log` falls below its earlier values, down to `1`. A denied request does not change it, and on some S3 stores `1` is the normal value. Less insert load does not help.

1. Read `error` of the `Failed` rows in `system.cas_gc_log`. For a denied request, check the [delete right](/antalya/cas/bucket-requirements#rights) of the credential. Do not restart a server before you have fixed it: a writable disk also needs that right to mount.
2. For `SlowDown` or `Please reduce your request rate`, check the limits of the store for deletes. To send fewer at once, lower `cas_gc_blob_delete_max_keys_in_flight` and `cas_gc_io_concurrency`: [delete requests](/antalya/cas/configuration#gc-blob-delete-request-size). A change needs a restart.
3. Until a round commits, the pool statistics are old. To measure the blobs that are in the bucket now, run `SYSTEM CAS FSCK cas` (`blobs_listed_stored_bytes`). It only reads, so refused deletes do not stop it.

## Bad state E. Garbage piles up {#garbage-piling-up}

**What you see:** `blobs_condemned_oldest_age_rounds` keeps growing, the bucket grows while the tables stay the same size, or the alert `CasOldestGarbageAgeHigh` or `CasGarbageShareHigh` fires.

**What to do:**

1. Checks 2 and 4: does a leader run, and do rounds succeed? A stopped or failing `GC` is [bad state B](#gc-not-running).
2. Check `statistics_time`. If `GC` is stopped everywhere the numbers are frozen: use `SYSTEM CAS FSCK`.
3. Wait for the normal delays. Source parts of a merge stay for `old_parts_lifetime` (8 minutes by default) and their blobs become garbage only after that. A deletion needs an intent in one round and the delete in a later round. See [outdated parts](/antalya/cas/operations/troubleshooting#outdated-parts-hold-bytes) and [when space returns](/antalya/cas/operations/capacity).
4. If condemned blobs wait for a deletion intent that `GC` cannot confirm, read the events `CASGCIntentCreatesUnconfirmed` and `CASGCFoldsSuppressed` and the store errors (check 7, [bad state D](#store-throttling)).
5. Many dropped tables waiting: [dropped tables waiting for cleanup](/antalya/cas/operations/troubleshooting#dropped-tables-waiting).

## A failed `INSERT`: was the data written? {#failed-insert}

**Do not retry an `INSERT` only because it failed.** A CAS commit error can leave the part written, not written, or unknown. The message says which. Read the rules below, then the section of your table engine: [`ReplicatedMergeTree`](#failed-insert-replicated) or [`MergeTree`](#failed-insert-mergetree).

- **Deduplication.** Off by default on `MergeTree` (`non_replicated_deduplication_window = 0`). On by default on `ReplicatedMergeTree`, but not for an `INSERT ... SELECT` without `ORDER BY ALL` or an `insert_deduplication_token`. A `MergeTree` table deduplicates inserts when `non_replicated_deduplication_window` is above `0` and the `INSERT` does not turn deduplication off.
- **Several parts: a retry can duplicate rows.** An `INSERT` into several partitions or blocks commits its parts one at a time, and the parts before the error stay. Without deduplication, "retry" below is safe only for an `INSERT` of one part; for several parts, reconcile. With deduplication on `ReplicatedMergeTree`, repeat the whole `INSERT` unchanged, but only while [deduplication covers it](#failed-insert-replicated); else reconcile. On `MergeTree`, follow the last column of [its table](#failed-insert-mergetree). "Retry" there means the whole `INSERT`, unchanged, and only if `non_replicated_deduplication_window` is larger than the number of blocks inserted since the `INSERT` started, counted once for each partition; else reconcile. An `INSERT ... SELECT` of several parts without `ORDER BY ALL`: reconcile on both engines, also with a token.
- **Materialized views.** A verdict is about the part of the table that failed. The source table and other views of the same `INSERT` can already hold their rows: check each table.
- **No error at all.** While `state` is `WritesPaused`, an `INSERT` can wait for many minutes without an answer. When the store returns, the server finishes the query, and only the blocks already past the commit step are there. Cancel on the client side and treat the outcome as unknown: on `ReplicatedMergeTree` like code 319, on `MergeTree` [reconcile](#failed-insert-reconcile).

### `ReplicatedMergeTree` {#failed-insert-replicated}

**Never attach `detached/ignored_<part>` or `detached/unexpected_<part>` after the `INSERT` was retried.** That duplicates its rows.

**The table is about one part. For an `INSERT` of several parts, read [the rule](#failed-insert) first.**

| Error | Rows of this part appear? | Do |
|---|---|---|
| A CAS commit error: any phrase of the [`MergeTree` table](#failed-insert-mergetree) | No. It failed before the `Keeper` write | Retry when `state` is `Live`. The retry is not deduplicated against the failed part and does not duplicate rows |
| `UNKNOWN_STATUS_OF_INSERT` (code 319) | Maybe: the part can be committed and visible already | If deduplication still covers the `INSERT` (below), repeat the whole `INSERT` unchanged: same data, same order, same block settings, same `insert_deduplication_token`. Never send only the failed block: it can be skipped as a duplicate of another one. If not, or if you cannot tell: [reconcile](#failed-insert-replicated-reconcile) |

**Deduplication covers the `INSERT`** only if it was on for both attempts, and the table still remembers all its blocks. The table can forget a block after `replicated_deduplication_window_seconds` (1 hour by default), or earlier, when `replicated_deduplication_window` newer blocks (10000 by default) came after it. A busy table can reach the second limit in minutes. For an `INSERT ... SELECT` without `ORDER BY ALL`, always reconcile: a token does not fix the order of the rows.

#### Reconcile a `ReplicatedMergeTree` table {#failed-insert-replicated-reconcile}

Rows that you see on one replica do not prove a commit.

1. Stop the client from retrying this `INSERT`. Wait until `state` is `Live` in `system.cas_disks` and `Keeper` answers. On the server that got the `INSERT`, run `SYSTEM FLUSH ASYNC INSERT QUEUE` (async inserts are the default). Then make sure that the `INSERT` is gone from `system.processes`.
2. Wait for the server to check the part by itself. The message can name the delay. Then `parts_to_check` in `system.replicas` is `0`.
3. Run `SYSTEM SYNC REPLICA <table>` on every replica.
4. Compare the rows of the failed `INSERT` with the source, on every replica.
5. Resubmit only the confirmed missing rows, with a new `insert_deduplication_token`.

After a CAS commit error, a part that reached its final name in the pool moves to `detached/ignored_<part>` at the next restart. A part that reached only its temporary name is deleted. If such parts hold more than half of the table's rows, the table does not start: `TOO_MANY_UNEXPECTED_DATA_PARTS`.

A table whose later writes fail with `this write was not attempted`: [wedged table](/antalya/cas/operations/troubleshooting#cas-commit-errors).

### `MergeTree` {#failed-insert-mergetree}

**On a table that deduplicates inserts, a plain retry can lose rows.** The table records the block before the last commit step and keeps the record if that step fails. A retry of the same block is then reported as success and writes nothing. The log has `Block with ID ... already exists as part ...; ignoring it`. Use the last column.

**The table is about one part. For an `INSERT` of several parts, read [the rule](#failed-insert) first.** Find the first phrase of this list that the message contains. One message can hold another inside brackets, so the order matters: the first match decides.

| Message contains | Rows of this part appear? | Can a retry duplicate them? | Do: `MergeTree` without deduplication | Do: `MergeTree` with deduplication |
|---|---|---|---|---|
| `this write was not attempted` | No. An earlier write to this table is not settled, or the table needs recovery | No | Retry when `state` is `Live`. Reconcile any earlier `INSERT` to this table that had an unknown outcome | Reconcile |
| `the part is never published` | No | No | Retry | Retry |
| `is durable but was not acknowledged` | Maybe, after the next restart | Yes | Reconcile | Reconcile |
| `outcome is unknown` | Maybe, after the next restart | Yes | Reconcile | Reconcile |
| `nothing is durable`, `CLOSED by a successor's tombstone`, `this item was not attempted` | No | No | Retry when `state` is `Live` | Reconcile |
| `nothing was named`, `is UNCERTAIN`, `was not sent`, `was refused: this server no longer holds the mount`, `remained ambiguous after` | No | No | Retry | Retry |
| `refused until the mount lease renewal is confirmed`, `the operation is no longer admitted`, `CAS mount lost / lease expired`, `superseded by a self-remount`, `nothing was appended`, `CAS store is shutting down` | No | No | Retry when `state` is `Live` | Reconcile |
| `mount lease not held`, or none of these | Maybe, after the next restart | Yes | Reconcile | Reconcile |

**"Maybe, after the next restart"** means: the rows appear only if the last commit step landed, and only after a restart. A part that reached only its temporary name is deleted at the start. A merge before the restart can make a landed part obsolete; its rows are then gone. Do not count rows before the restart: you would resubmit them, and the original part would then appear as duplicates.

#### Reconcile a `MergeTree` table {#failed-insert-reconcile}

1. Stop the client from retrying this `INSERT`. Where you can, stop other writes to the table and run `SYSTEM STOP MERGES <table>`. The restart turns merges on again.
2. Wait until `state` is `Live` in `system.cas_disks`.
3. Restart the server. The restart settles the outcome: a part that landed becomes visible, and one that did not is deleted. Wait until `state` is `Live` again.
4. Count the rows of the failed `INSERT` and compare with the source. If the rows have a unique key, compare the keys, not only the count:

    ```sql
    -- change: the table, and a condition that selects exactly the rows of the failed INSERT
    SELECT count() FROM events WHERE event_date = '2026-12-22' AND event_id BETWEEN 1000 AND 1999;
    ```

5. Resubmit only the confirmed missing rows. On a table that deduplicates inserts, give the resubmission a new `insert_deduplication_token`, or it is skipped.
6. Run the count again. It must equal the source.
