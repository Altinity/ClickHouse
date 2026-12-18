---
description: 'Five queries that tell whether a content-addressed storage (CAS) pool is healthy, and what to do in the three most common bad states.'
sidebar_label: 'Health in five minutes'
sidebar_position: 1
slug: /antalya/cas/operations/health
title: 'CAS Health in Five Minutes'
doc_type: 'guide'
---

# Health in five minutes {#health}

Run the five checks below on every server of the pool. Replace `cas` with your disk name.

`system.cas_log` and `system.cas_gc_log` exist only when the server config has a `<cas_log>` or `<cas_gc_log>` section. See [enable the log tables](#enable-logs).

Terms used on this page:

- **Pool:** all objects under one bucket path. Several servers can share it.
- **Lease:** a temporary permission to write to the pool. Each server renews its own lease every 10 s by default.
- **`GC`:** the garbage collector. It deletes blobs that no part uses. One server of the pool leads it.

Notes on the queries:

- Each check has a SQL query and, where one exists, a Prometheus name. The names are complete, for disk `cas`. See [enable the Prometheus endpoint](#enable-prometheus) and [monitoring](/antalya/cas/operations/monitoring#writes-paused-alert) for alert rules.
- `system.cas_disks` and `system.cas_gc` answer from memory. They work during a store outage.
- `system.cas_pool_members` lists the bucket. It fails during a store outage.
- `system.cas_log` and `system.cas_gc_log` exist only when the server config has a `<cas_log>` or `<cas_gc_log>` section. The shipped `config.xml` has both. A minimal config does not, and the queries fail with `UNKNOWN_TABLE`. See [enable the log tables](#enable-logs).
- The `SYSTEM CAS` statements need [separate privileges](#privileges).
- Counters such as the totals in `system.errors` and `ProfileEvents` never go down. To see whether a problem is over, compare two samples or use `rate` or `increase`.
- A query that the client abandoned can show in `system.query_log` with code 236 (`ABORTED`, `Client has dropped the connection`), not with code 210.

## Check 1. The disk serves writes, on each server that should write {#check-disk}

```sql
SELECT disk_name, state, state_detail, is_read_only, write_admission_remaining_milliseconds
FROM system.cas_disks;
```

A server that should write is healthy when all three hold:

- `state` is `Live`. `state_detail` is empty.
- `is_read_only` is `0`. A read-only disk can be `Live` and still refuse writes.
- `write_admission_remaining_milliseconds` is above `0`. It drops between renewals and jumps back after each one.

Prometheus:

| Name | Healthy | Meaning |
|---|---|---|
| `ClickHouseAsyncMetrics_CASDiskIsLive_cas` | `1` | `0` in every state except `Live`. A read-only disk reads `1`, so this alone does not prove writes work |
| `ClickHouseAsyncMetrics_CASDiskWritesPaused_cas` | `0` | `1` while writes are paused. Absent in other states, so `0` alone is not health |
| `ClickHouseAsyncMetrics_CASWriteAdmissionRemainingSeconds_cas` | above `0` | Seconds of lease left before writes pause. Absent on a read-only disk and when the lease clock is unknown |
| `ClickHouseProfileEvents_CASMountWritePauses` | flat | How often this server saw a write pause. A pause that is not observed is not counted |

A remaining time of `0` means writes are paused. See [bad state A](#writes-paused).

With default settings on S3, the server stops admitting writes 24 s after the start of its last successful renewal. The request budget sets this number. Find the startup log line `CAS request budget in effect`. Read `write_reserve_ms` and `envelope_ms` there.

## Check 2. All expected servers are in the pool, once per pool {#check-members}

```sql
SELECT server_root_id, state, hostname, lease_expiration_time, is_retirement_verified
FROM system.cas_pool_members
WHERE disk_name = 'cas'
ORDER BY server_root_id;
```

Compare the rows with the list of `cas_server_root_id` values you expect to write. A read-only mount has no slot.

Healthy:

- One `Live` row per expected writer.
- `Terminated` is a server that stopped cleanly. Check that you expect it to be stopped.
- `Retired` is a `server_root_id` that was removed from the pool. A `is_retirement_verified` of `1` means the removal is complete. A `0` means it is not. See [bad state C](#member-gone).

Prometheus: `ClickHouseAsyncMetrics_CASPoolServerRootsLive_cas` counts the live members. Read it with these limits:

- It is only as fresh as the newest GC statistics.
- A dead server still counts as live until GC has observed it long enough.
- The value freezes while GC is stopped.
- The rule `CasPoolMemberMissing` reads it from the server with the newest statistics generation. The pool does not store how many members to expect: the rule has the number written in.

The query above lists the bucket and is the live view.

`Expired` means the wall time is strictly past the lease expiry plus half of the observer's `cas_mount_lease_ttl_ms`. The server may be dead or only slow. `Fenced` means the lease was durably revoked, by `GC` or by the server itself. It does not prove that the process is dead.

## Check 3. One server leads GC, compared across the pool {#check-gc-leader}

```sql
SELECT disk_name, state, is_leader, last_round_status, last_success_time
FROM system.cas_gc;
```

Healthy, across all servers of the pool:

- Exactly one server has `is_leader` = `1`. Its `state` is `Idle` or `Running`. `is_leader` is the belief of that one server.
- The other servers show `Follower`.
- On the leader, `last_success_time` is recent. Compare it with the usual gap between your rounds.
- No server shows `Stopped`.

To see all servers in one query, use `clusterAllReplicas('<cluster>', system.cas_gc)`.

`cas_gc_interval_sec` (60 s by default) is a wait between rounds, not a schedule. A long round delays the next one. After a leader stops, another server takes over once it has observed the lease and the heartbeat both frozen twice, at least one interval apart: about 1 to 2 minutes by default.

Prometheus:

| Name | Healthy | Meaning |
|---|---|---|
| `ClickHouseAsyncMetrics_CASGCIsLeader_cas` | `1` on one server, `0` on the others | The sum over the pool is `1` |
| `ClickHouseAsyncMetrics_CASGCIsStopped_cas` | `0` | `1` after `SYSTEM CAS GC STOP` |
| `ClickHouseAsyncMetrics_CASGCLastSuccessAgeSeconds_cas` | small on the leader | Only the leader keeps it small. Use the minimum over the pool |
| `ClickHouseAsyncMetrics_CASGCRoundRunningSeconds_cas` | below your longest normal round | Keeps growing when a round is stuck |

`Stopped`, or no leader at all, means `GC` does not run. See [bad state B](#gc-not-running).

## Check 4. GC rounds succeed, on the leader {#check-gc-rounds}

```sql
SELECT status, count() AS rounds, max(event_time) AS last_round
FROM system.cas_gc_log
WHERE disk_name = 'cas' AND event_type = 'RoundFinish' AND event_time > now() - INTERVAL 1 HOUR
GROUP BY status;
```

Healthy:

- On the leader: `Ok` and `TooFewChanges`. `TooFewChanges` is a cheap round with little to do.
- On followers: `NotLeader`.
- The table is local to each server. Run the query on every server.

Several `Failed` rows on the leader need a look. The `error` column of those rows says why.

Prometheus: the events `ClickHouseProfileEvents_CASGCRoundsFailed` and `ClickHouseProfileEvents_CASGCRoundsCancelled`. The first should stay at zero or rare. The second follows a `SYSTEM CAS GC STOP` that reaches a round early, and shutdown.

## Check 5. Garbage does not pile up, on the leader {#check-garbage}

```sql
SELECT disk_name, statistics_time, blobs_condemned, blobs_condemned_stored_bytes, blobs_condemned_oldest_age_rounds,
       blobs_condemned_stored_bytes / nullIf(blobs_condemned_stored_bytes + blobs_referenced_payload_bytes + blobs_referenced * 256, 0) AS garbage_share
FROM system.cas_gc;
```

Read `statistics_time` first. The other columns are as of that time.

`garbage_share` is the condemned bytes over the condemned bytes plus the stored bytes of the referenced blobs, with a blob header of 256 bytes (`blob_header_len`). It is approximate, and a lower bound: blobs that no part references but GC has not condemned yet are not counted. It is `NULL` while the blob sums are unknown, for example after an upgrade: see [unknown sums](/antalya/cas/operations/monitoring#pool-statistics-unknown-sums). Run `SYSTEM CAS GC REBUILD FORCE` there, after the candidates are drained. The dashboards show the share as `Garbage share`; see [size, garbage and deduplication](/antalya/cas/operations/monitoring#size-garbage-dedup).

Healthy:

- Rounds succeed (check 4). A quiet pool does not publish new statistics on every round, so an old `statistics_time` alone is not a failure.
- `blobs_condemned_oldest_age_rounds` is `NULL` or small, and it does not keep growing.

A `NULL` age means that no candidate waits, or that the statistics are not available. Other blobs can still wait for a delete.

`blobs_condemned` also counts rows whose body GC already deleted and whose deletion intent waits for the next fold; `blobs_condemned_stored_bytes` does not. A count with `0` bytes means the bodies are gone, so "N blobs, 0 bytes" is normal. Such rows can stay for more than one round, for example while deletion is suppressed.

Prometheus: `ClickHouseAsyncMetrics_CASPoolBlobsCondemned_cas`, `..._CASPoolBlobsCondemnedStoredBytes_cas`, `..._CASPoolBlobsCondemnedOldestAgeRounds_cas` and `..._CASPoolStatisticsAgeSeconds_cas`. A value that is unknown has no metric, so it is never reported as `0`. This is a different case from frozen statistics, below.

While `GC` is stopped on every server, no round writes new statistics. `blobs_condemned` and the `CASPoolBlobsCondemned` metrics then keep their last values (often `0`) and `CASPoolStatisticsAgeSeconds` keeps growing, while garbage piles up in the bucket. Use `SYSTEM CAS FSCK` to measure it.

Warnings:

- The `GC` leader writes these numbers. When `GC` stops, they stop changing. They can show `0` while garbage grows.
- Servers can show different numbers for a short time. Each server shows the last `GC` result it has read.
- `SYSTEM CAS FSCK` measures the bucket, which the statistics cannot. For an estimate of the garbage in the bucket, run `clickhouse-client --format Vertical --query "SYSTEM CAS FSCK cas"`. The default client format prints one row without column names. Run it twice under a quiet workload. Use the result only if the scan was complete and successful. The estimate is `blobs_listed_stored_bytes` minus `blobs_reachable_stored_bytes`. Blobs of work in flight are included, so it is not a guaranteed saving, and `GC` is not promised to reclaim all of it. The command lists the whole pool and reads the manifest of every committed part, so run it rarely on a big pool, and not during an incident (see [how long it runs](/antalya/cas/operations/debugging#fsck-duration)). For the meaning of the counters, see [reading the unreferenced counters](/antalya/cas/operations/debugging#fsck-unreferenced).

## Bad state A. Writes are paused {#writes-paused}

**What you see:**

- `system.cas_disks`: `state` = `WritesPaused`, `write_admission_remaining_milliseconds` = `0`.
- Prometheus: `CASDiskIsLive_cas` = `0`, `CASDiskWritesPaused_cas` = `1`. The event `CASMountWritePauses` rises.
- `INSERT` fails with code 210 (`NETWORK_ERROR`). A `SELECT` that reads column data can fail the same way, but later than writes: ordinary store reads stop 7 s after writes with the default lease on S3, and resident table refs 14 s after (24 s, 31 s and 38 s after the last renewal started, derived from the defaults). `SELECT count()` can still work.
- A read of table refs is refused for the last `cas_lease_safety_margin_ms` before the lease deadline, and until a renewal is confirmed, even when it needs no store request. The message contains `reads and writes of this disk are refused until the mount lease renewal is confirmed; retry the query then`; the code is 210, and a retry after the renewal works. `CASAdmissionRefusedReads` counts the read refusals. `CASAdmissionRefusedWrites` counts a write refused at the ref-table admission check only. An `INSERT` refused at the upload of the part manifest (`was not sent: the mount lease has too little time left`) is counted in `CASRequestGaveUp` and `CASRetryLater`, so `CASAdmissionRefusedWrites` can stay at `0` while inserts fail.
- The error text can contain `TRANSIENT unavailability, not damage`. Some refusals say `no lease budget` instead.
- `last_lease_renewal_error` in `system.cas_disks` names the failing request, for example `PUT pool/gc/server-roots/node1/mount: ... No route to host`. A refused renewal is listed there too.
- Check 2 fails while the store is unreachable.

`state_detail` names the cause. There are three.

| `state_detail` starts with | Meaning | What ends it |
|---|---|---|
| `the remaining mount lease is too short for a write` | The renewals do not commit in time | A confirmed renewal that leaves enough lease for a write. A renewal that is confirmed too late leaves the pause in place |
| `the mount lease was lost and the server is remounting` | The lease expired or was fenced | The remount. It needs the store and can take longer |
| `the mount fence is lost while the pool is still published` | The pool is being forgotten, for example by `SYSTEM CAS FORGET` | Writes stay refused. Read `state` again |

**What to do:**

1. Read `state_detail` and `last_lease_renewal_error`.
2. Fix the path to the store: network, DNS, credentials, endpoint, throttling. The endpoint is the `<endpoint>` key of the disk under `storage_configuration` in the config the server loaded. A copy of the config outside the server can differ. The address of a failing request is in `last_lease_renewal_error` and in the message of the matching row of `system.errors`.
3. For the first cause, wait. The disk returns to `Live` after a confirmed renewal that leaves enough lease for a write. No restart is needed. For the second cause, wait for the remount and read `state` again. No time is guaranteed.
4. Decide about the failed statements by their error. See [what to do with a failed insert](#failed-insert).

**When did the pause happen?** `non_live_start_time` in `system.cas_disks` shows only the current pause, and is `NULL` once the disk is `Live`. `CASMountWritePauses` counts pauses, and it can miss a short one that ends between two observations. For history, read the metric `CASDiskIsLive_cas` (`1` is `Live`) from `system.asynchronous_metric_log`. A pause shorter than the collection interval of that table can still be missed.

```sql
SELECT toStartOfMinute(event_time) AS minute, min(value) AS min_is_live
FROM system.asynchronous_metric_log
WHERE metric = 'CASDiskIsLive_cas' AND event_time > now() - INTERVAL 1 DAY
GROUP BY minute
HAVING min_is_live = 0
ORDER BY minute;
```

A renewal that needed retries but succeeded leaves one `MountLeaseRenew` row in `system.cas_log` with `status = 'Ok'` and `reason = 'AttemptRetried'`. It records `attempts` and `duration_microseconds`, and its `error` is empty. A renewal settled by a read-back leaves the same row with `reason = 'OutcomeReadBack'`. Filter on `event_type = 'MountLeaseRenew'`, not on `status != 'Ok'`. The time that the previously confirmed lease still had when the renewal ended is not a column: the server log has it as `remaining_confirmed_budget_ms` in the line `CAS mount renewal '<server_root_id>' recovered after N physical attempts in M ms`, written at `INFO` level by the logger `CasMountLeaseRenewer` (see `system.text_log`).

### What to do with a failed insert {#failed-insert}

Do not retry an `INSERT` only because it failed. A retry can duplicate rows, or skip rows that were never written.

Three separate states decide the outcome: the commit in the pool, the deduplication state of the table (the log of `MergeTree`, `Keeper` for `ReplicatedMergeTree`) and the final rename of the part. A failure can leave them in different states, and `Keeper` can be unknown after a failed `ReplicatedMergeTree` insert. Treat any failure that matches no message below as an unknown outcome.

Read the full error message:

- **`the part is never published`.** The failure came at the precommit step. The part never appears.
- **`nothing is durable` or `CLOSED by a successor's tombstone`.** This commit cannot take effect later. It says nothing about the deduplication state.
- **`outcome is unknown`, or `is durable but was not acknowledged` without `the part is never published`.** The write can still take effect. Wait until the disk is `Live`, then compare the table with the source data. A count taken right after the error can miss a part that becomes visible later. On `ReplicatedMergeTree` a durable part is moved to `detached/ignored_<part>` at the next restart, so also look there.
- **`is UNCERTAIN`, `was not sent` or `was refused` (a manifest upload), or a `CAS` commit error with none of the phrases.** No ref-log write was acknowledged. An error from another layer after the commit, such as `UNKNOWN_STATUS_OF_INSERT`, is not in this case: the part can exist.

Before you resubmit, reconcile each source block against the table, the detached parts and the deduplication state, including the earlier parts of an insert that writes several parts. Resubmit only the data you confirmed missing, after you have resolved deduplication (`non_replicated_deduplication_window` for `MergeTree`).

The full table of messages, and what a retry does in each case, is in [troubleshooting](/antalya/cas/operations/troubleshooting#cas-commit-errors).

## Bad state B. GC does not run {#gc-not-running}

**What you see:**

- `system.cas_gc`: `state` = `Stopped`, or no server has `is_leader` = `1`.
- Prometheus: `CASGCIsStopped_cas` = `1` on a stopped server. `CASGCIsLeader_cas` sums to `0` over the pool.
- `last_success_time` gets older. `CASGCLastSuccessAgeSeconds_cas` grows or is absent.
- The pool numbers of check 5 do not change. Space in the bucket keeps growing.

**Why:** someone ran `SYSTEM CAS GC STOP`, or the scheduler stopped by itself because the pool is forgotten or unusable, or the disk has no `GC` scheduler.

To see since when `GC` is stopped, read `gc_stopped_since` in `system.cas_gc` or the gauge `CASGCStoppedSeconds_cas`. To see who ran `SYSTEM CAS GC STOP`, search `system.query_log` on that server.

`SYSTEM CAS GC STOP` writes no row to `system.cas_log` or `system.cas_gc_log`. Find it in the query log of each server. The query log is local, so run the query on every server:

```sql
SELECT event_time, user, query
FROM system.query_log
WHERE type = 'QueryFinish' AND query ILIKE 'SYSTEM CAS GC STOP%'
ORDER BY event_time DESC
LIMIT 10;
```

**What to do:**

1. A `Stopped` server is not a pool outage. Another server can lead `GC`. First check, across the pool, which server leads and when `GC` last succeeded (checks 3 and 4).
2. Find out why `GC` was stopped. Read the query log of each server (query above) and ask the person who stopped it. A stop can be deliberate, for example to keep evidence during an investigation (see [stopping GC to keep evidence](/antalya/cas/operations/debugging#sql-gc-stop-start)).
3. Check `state` in `system.cas_disks` and the server log. A scheduler that stopped by itself can reject `START` until the pool is usable again.
4. Resume only the servers you intend to resume. Run `SYSTEM CAS GC START cas;` on each of them. Do not start every stopped scheduler by reflex.
5. `Disabled` instead of `Stopped`: the disk has no `GC` scheduler. [`system.cas_gc`](/operations/system-tables/cas_gc) lists the causes.
6. After a leader stops, another server takes over once it has observed the lease and the heartbeat both frozen twice, at least one `GC` interval apart. With the default 60 s interval, this takes about 1 to 2 minutes. The first round after a long stop can run long.
7. Deletes come in later rounds: first an intent, then the delete. Blobs freed by a backlog are deleted from the second round on.
8. Run `SYSTEM CAS FSCK cas` to estimate the garbage. Run it again later to see it shrink.

A manual `SYSTEM CAS GC RUN` and a server restart both bypass a stop. A manual run can also claim a free lease or create a lost `gc/state`, so avoid it while GC is held for an investigation.

## Bad state C. A server is gone {#member-gone}

**What you see:**

- `system.cas_pool_members`: the slot of a server is `Expired` about 60 s after its last renewal with default settings. A `GC` round can fence it first or later; the row then shows `Fenced`.
- The server does not answer.

**The server will come back.** Start it.

- After a restart, `system.cas_log` has a new `MountClaim` row with a higher `writer_epoch`; `old_writer_epoch` is the earlier one. The `reason` is `HolderShutDown` after a clean shutdown, and another one after a hard kill, such as `HolderObservedDead` or `HolderFenced`.
- After a hard kill and a quick restart, the server waits until its old slot has stayed unchanged for `L + L / 20 + P / 2`: 47 s with default settings, so the wait ends at about 50 s, plus the start time. Queries can fail with code 210 meanwhile. Read the formula, how to find `L` and what a restart does to the wait in [the restart wait](#restart-wait).
- A server that was down for a long time can still wait. With no other server to fence its old slot, it must first observe the slot unchanged.

**The server is gone for good.** Remove it from the pool only after these checks:

1. The pool, the disk and the `server_root_id` are the ones you mean. Run check 2 and read the row.
2. You mean to retire this identity. A server that restarts later under the same id can rejoin the pool empty.
3. The slot is `Terminated` or `Fenced`. A `Live` or `Expired` slot is refused with `alive or contended` (code 236, `ABORTED`). A hard-killed server is `Expired` or `Live` until a `GC` round fences it. A member with no row here but with `owner` and `epoch` objects in the bucket is also claimed: confirm that no server runs under the id. `GC` fences only after it has watched the lease unchanged for the whole threshold, so the wait has no fixed upper bound.
4. No `ON CLUSTER`: run the command once, on one server. A concurrent run on another server is refused at the claim, but an `ON CLUSTER` copy that runs later can meet the rerun rule below.
5. No member id extends this id with `/`. Removing `a` also deletes the data of a member `a/b`. `system.cas_pool_members` lists only members with a mount slot, so it cannot rule one out. If the pool could hold ids with `/`, do not remove the id and escalate.

Then run:

```sql
SYSTEM CAS DROP POOL MEMBER 'replica-2' FROM DISK 'cas';
```

- The command drops every table namespace that this server owned in the pool. `GC` deletes the blobs that no part uses any more later. Blobs that other servers use stay. You cannot undo it.
- After success the slot is `Retired` with `is_retirement_verified` = `1`. The removal is complete. Do not run the command again.

**Rerun only to finish an unfinished removal.** A plain `Terminated` or `Fenced` row is a possible new removal, with fresh checks of identity, shutdown and intent. It is never proof that an old removal needs repeating. Rerun only when all hold:

- the row is `Retired` and `is_retirement_verified` = `0`;
- no removal of that id runs now;
- no server used the id since the removal started.

If a server ran under that id after the tombstone time, stop and investigate. A rerun deletes what that server wrote. The full rule and the repair steps are in [removing a pool member](/antalya/cas/operations/migration#rejoin-rerun-rule).

### Restart wait after a hard kill {#restart-wait}

A server that died without releasing its mount waits at its next start until its old slot has stayed unchanged for a fixed time. Until then the disk is not mounted: `INSERT` and `SELECT` on `CAS` tables fail with code 210, and the server may not answer scrapes yet.

**Formula.** The slot must stay unchanged for `L + L / 20 + P / 2`, counted from the first read of the slot by this process. The wait ends at the next sample after that, up to `P / 2` later.

- `L` is the longer of this server's `cas_mount_lease_ttl_ms` and the lease the old slot declared.
- `P` is `cas_mount_renew_period_ms`. The server samples the old slot every `P / 2`.
- Defaults: `L` = 40 s and `P` = 10 s give 40 + 2 + 5 = 47 s, so the wait ends at about 50 s, plus the start time. A 600 s lease gives 600 + 30 + 5 = 635 s, plus the start time.

**Find `L`.** Ask a surviving server for the slot of the dead one. The lease length is the expiration minus the last stamp of the writer:

```sql
SELECT server_root_id, state, lease_renewal_time, lease_expiration_time,
       dateDiff('millisecond', lease_renewal_time, lease_expiration_time) AS lease_ms
FROM system.cas_pool_members
WHERE disk_name = 'cas' AND server_root_id = 'replica-2';
```

The `GC` leader logs a warning with `declares a lease of <N> ms` when the lease of a slot differs from its own `cas_mount_lease_ttl_ms`, so the log is a second source for `L`. Observers wait for the longer of the two.

**What you see while it waits.**

- The server log of the restarting server has `Attempting to mount content-addressed server root <id> after node change or hard restart; waiting ~<N> ms`. `N` is the computed wait.
- After the server answers, `system.cas_log` has a `MountClaim` row with `status = 'Deferred'` and `reason = 'HolderMaybeAlive'`. It means the old slot is held by an incarnation that is not proven dead, so the server keeps waiting. It is not an error.
- The claim that ends the wait has `status = 'Ok'` and a `reason` such as `HolderObservedDead` (the slot stayed unchanged) or `HolderFenced` (a `GC` round fenced it first, which ends the wait at the next sample).

**What resets the wait.**

- The count lives in the starting process. Restarting the server during the wait starts it again from zero. Wait it out.
- A change of the old slot, for example its holder renewing it, also starts the count again. Three changes are tolerated; at the fourth the start stops waiting and reports a live holder.
- `cas_unsafe_remount_no_delay` skips the wait for a slot that carries this server's own `server_uuid`. Use it only where one process per `server_uuid` is guaranteed: see [lease TTL costs](/antalya/cas/configuration#mount-lease-costs).

## Bad state D. The store answers 429 or 503 {#store-throttling}

**What you see:**

- Prometheus: the events `S3ReadRequestsThrottling` and `S3WriteRequestsThrottling` rise. They count 429 and 503 answers together, not each status, and no other server counter, metric or table column splits them today. The store's access log does. The event `CASRequestReissue` can rise too, when the CAS request engine retries; a throttled answer that the S3 client retries by itself does not reach it.
- These events count every S3 request of the server, not only CAS. If they rise while `CASRequestReissue` does not, look for other S3 users, for example in `system.query_log`.
- Timeouts, 500 answers and `RequestTimeout` are not counted as throttling. They show in `CASRequestReissue` and in `S3ReadRequestsErrors` and `S3WriteRequestsErrors`.
- On a server without [pull request 3165](https://github.com/Altinity/ClickHouse/pull/3165), `S3ReadRequestsErrors` also counts the `404` answers to the blob `HEAD` before each new blob, so it is not zero on a healthy server that writes. See [reading `cas_requests_total`](/antalya/cas/operations/monitoring#reading-cas-requests-total).
- Dashboard: the panel "Throttling (429 and 503) per second" in `cas-prom-overview` (operator metric names), or "Throttling and object-store errors per second" in `cas-sql-overview`.
- `system.cas_gc_log`: `phase_metrics['delete_blob_throttle_answers']` above `0` in `DeleteScheduledBlobs` phase rows, for GC deletes.
- `last_lease_renewal_error` in `system.cas_disks` names the failing request, when lease renewals fail.
- Writes slow down. See [troubleshooting](/antalya/cas/operations/troubleshooting) for the full symptom.

**`system.cas_log` does not show it.** The table records decisions, not individual store retries. Two exceptions: a mount lease renewal that needed a retry is a `MountLeaseRenew` row with `status = 'Ok'`, `reason = 'AttemptRetried'` and `attempts` above `1`, and a blob `HEAD` before a write that needed more than one attempt is a `BlobProbe` row with the same reason. A renewal settled by a read-back is the same row with `reason = 'OutcomeReadBack'`; its `attempts` can be `1`. Any other request that succeeded after retries is an ordinary `Ok` row.

**Is it over?** Take the rate of the two throttling events over the last minute, for example `rate(ClickHouseProfileEvents_S3ReadRequestsThrottling[1m])`. It is `0` when no answer was throttled. The counters themselves never go down, so a total says nothing about now.

**What to do:** check the bucket's request-rate limits against the pool's request rate (see [bucket requirements](/antalya/cas/bucket-requirements)).

## Privileges for `SYSTEM CAS` statements {#privileges}

Each statement needs its own global privilege, with the same name as the statement.

| Statement | Privilege |
|---|---|
| `SYSTEM CAS FSCK` | `SYSTEM CAS FSCK` |
| `SYSTEM CAS GC RUN` | `SYSTEM CAS GC RUN` |
| `SYSTEM CAS GC REBUILD` | `SYSTEM CAS GC REBUILD` |
| `SYSTEM CAS GC STOP` | `SYSTEM CAS GC STOP` |
| `SYSTEM CAS GC START` | `SYSTEM CAS GC START` |
| `SYSTEM CAS FORGET` | `SYSTEM CAS FORGET` |
| `SYSTEM CAS DROP POOL MEMBER` | `SYSTEM CAS DROP POOL MEMBER` |

Grant them one by one. Their effects differ:

- `GC RUN` and `DROP POOL MEMBER` can delete data. `DROP POOL MEMBER` cannot be undone.
- `GC REBUILD` replaces the reference accounting of `GC`.
- `FORGET` fences this server's mount and disables the disk on this server.
- `GC STOP` and `GC START` pause and resume the scheduler of one server.
- `FSCK` lists the whole pool and reads the manifest of every committed part.

## Enable the Prometheus endpoint {#enable-prometheus}

The shipped `config.xml` has the `<prometheus>` section commented out. Add it to a file in `config.d/`:

```xml
<clickhouse>
    <prometheus>
        <endpoint>/metrics</endpoint>
        <port>9363</port>
        <metrics>true</metrics>
        <events>true</events>
        <asynchronous_metrics>true</asynchronous_metrics>
    </prometheus>
</clickhouse>
```

Then scrape `http://<host>:9363/metrics`. Dimensional metrics such as `ClickHouseDimensionalMetrics_cas_requests_total` are exposed by default.

- Check that the output has `ClickHouseAsyncMetrics_CASDiskIsLive_cas`. It exists in every disk state, so it proves the asynchronous metrics are on.
- Give each scrape target a label for its pool, for example `job="cas-pool-a"`. The metric names do not name the pool. The alert rules in `utils/cas-monitoring/` (in the source repository) select every series, so add this label to their selectors when several pools share one Prometheus.
- The disk names `my-disk` and `my_disk` give the same metric name. Use distinct names.

## Enable the log tables {#enable-logs}

`system.cas_log` and `system.cas_gc_log` need these sections in the server config. Restart the server after you add them.

```xml
<clickhouse>
    <cas_log>
        <database>system</database>
        <table>cas_log</table>
        <partition_by>toYYYYMM(event_date)</partition_by>
        <flush_interval_milliseconds>7500</flush_interval_milliseconds>
    </cas_log>
    <cas_gc_log>
        <database>system</database>
        <table>cas_gc_log</table>
        <partition_by>toYYYYMM(event_date)</partition_by>
        <flush_interval_milliseconds>7500</flush_interval_milliseconds>
    </cas_gc_log>
</clickhouse>
```

Rows appear after the flush interval. Rows are best effort.

## More {#more}

- All metrics and alert rules: [monitoring](/antalya/cas/operations/monitoring).
- Dashboards, alert rule files and their tests are in the source repository, in `utils/cas-monitoring/` (path from the repository root). The server packages do not install them: take them from a checkout of the version you run. Its `README.md` explains how to install them.
- Other symptoms and error messages: [troubleshooting](/antalya/cas/operations/troubleshooting).
- Column meanings: [`system.cas_disks`](/operations/system-tables/cas_disks), [`system.cas_pool_members`](/operations/system-tables/cas_pool_members), [`system.cas_gc`](/operations/system-tables/cas_gc).
