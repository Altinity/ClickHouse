---
description: 'Convert a content-addressed pool written by release 26.6 for the current release: an offline, one-way conversion with clickhouse-disks cas-migrate-pool, the recovery copy that is the only way back, the checks after it and the rollback.'
sidebar_label: 'Upgrade from 26.6'
sidebar_position: 5
slug: /antalya/cas/operations/upgrade
title: 'CAS: Upgrade from 26.6'
doc_type: 'guide'
---

# Upgrade from 26.6 {#upgrade-from-26-6}

**The conversion is offline and one-way.** A [pool](/antalya/cas/how-it-works#glossary) written by release 26.6 must be converted once before a server of this release can use it. Once step 7 raises `min_reader_generation` in `_pool_meta` above `1` (line `M6: reader floor raised to 3`), no 26.6 server can open the pool. The only way back is the [recovery copy](#recovery-copy) of step 4. Plan for at least three minutes of downtime plus the copy. **On AWS S3 the copy and the rollback are untested: rehearse both on a small test pool first.**

The conversion tool ("the tool") is `cas-migrate-pool`, a command of `clickhouse-disks`. This page calls what it does "conversion"; the tool's output says "migration". "This release" on this page is 26.8 or later.

## Who needs this page {#who-needs-it}

To see the build, run `SELECT version()` on a server of the pool.

| Your situation | What to do |
|---|---|
| A pool written by 26.6.8.20004 | Follow this page |
| A pool written by an earlier 26.6 build | Upgrade every server of the pool to 26.6.8.20004 first, then follow this page |
| A pool already converted, or created by this release | Nothing |
| A server whose id `SYSTEM CAS DROP POOL MEMBER` removed on 26.6.4 | Follow this page. Step 5 gives that server a new id |

To see which pool you have, read its `_pool_meta` object. `BUCKET` and `POOL_PREFIX` are in the `<endpoint>` of the `CAS` disk: `https://HOST/BUCKET/POOL_PREFIX/`.

```bash
# Replace BUCKET and POOL_PREFIX. For a store other than AWS S3, add --endpoint-url URL.
aws s3 cp s3://BUCKET/POOL_PREFIX/_pool_meta -
```

A pool written by 26.6 shows `"min_reader_generation":1`:

```text
{"type":"cas_pool_meta","v":1}
{"pool_id":"458199419b40dfb0df5ab930a22f2b13","blob_header_len":256,"gc_shards":1,"min_reader_generation":1,"algos_used":["ch128"]}
```

A converted pool shows `4`. A `3` means an interrupted conversion: see [if the conversion stops](#interrupted).

## Prepare before the downtime {#prepare}

Have all of this ready while the 26.6 servers still run:

- **Store check.** On AWS S3, rehearse [step 4](#recovery-copy) and the [rollback](#rollback) on a small test pool. Keep a `BACKUP` of important tables elsewhere as a second way back.
- **The hosts.** Every server with this disk in its configuration, read-only ones too, and every host that runs `clickhouse-local` or `clickhouse-disks` on it. The tool cannot see a read-only server. `aws s3 ls s3://BUCKET/POOL_PREFIX/gc/server-roots/` lists the ids of writable servers, removed ids too.
- **Host A.** One host of the pool runs steps 6 and 7, once per pool. Use `tmux` or `screen` there: a closed SSH session stops the tool.
- **The copy bucket.** A second bucket in the same store that meets the [bucket requirements](/antalya/cas/bucket-requirements). One host has the `aws` CLI with a credential for both buckets.
- **Disk space for the archives** of step 4 on every host: `sudo du -sh /etc/clickhouse-server /var/lib/clickhouse LOCAL_DISK_PATH`. The hot tier can make the archive the longest part of the downtime.
- **Packages.** This release, and 26.6.8.20004 for a rollback, on every host.
- **`--grace-seconds`.** Read the `GC` interval on every server (default `60`): `sudo grep -rn gc_interval_sec /etc/clickhouse-server/`. If the largest is above `240`, step 7 needs `--grace-seconds N` with `N` = half of it, rounded up.
- **Configuration keys.** Check the keys of the [step 5 tables](#config-keys) now: `sudo grep -rn -E 'cas_gc_snapshot_generations_to_keep|cas_gc_meta_pool_size|cas_gc_round_graduation_budget|cas_attempt_timeout_ms|connect_timeout_ms|cas_server_root_id' /etc/clickhouse-server/`
- **A read-only configuration file** for `cas-gc-rebuild`, for [that refusal](#gc-state-refused): [how to write it](/antalya/cas/reference/tools#before-you-run).
- **Rollback access.** The credential of every server must read and write `COPY_BUCKET`.
- **The downtime**, from [how long it takes](#duration).

## How long it takes {#duration}

The pool is down from step 3 until the tool prints `M8: the pool is migrated` in step 7:

- The bucket copy and the archives of step 4.
- A wait of `--grace-seconds` × 1000 ms when given. Without it, 120 s or `cas_request_window_ms`, whichever is larger. A killed server adds about 43 s with the default `cas_mount_lease_ttl_ms`; the `M2` line `fenced if it does not renew for N ms` prints the wait.
- One `HEAD` and one `PUT` per blob, 48 at a time (`cas_gc_io_concurrency`).

Measured on RustFS, an S3-compatible store: 121 s for 14 blobs, 164 s with a killed server, 301 s with `--grace-seconds 300`, 191 s for 45 677 blobs on a busy host.

## Procedure {#procedure}

Output is from a test pool: two servers, RustFS, 14 blobs. If a step fails, see [rollback](#rollback).

| Step | Where | Servers |
|---|---|---|
| 1. Check the pool | One 26.6 server | Running, writes stopped |
| 2. Grant the rights | Bucket policy | Running |
| 3. Stop | Every host | Stopped from here on |
| 4. Recovery copy | Bucket: one host. Archives: every host | Stopped |
| 5. Install, fix the configuration | Every host | Stopped, do not start |
| 6. Dry run | Host A | Stopped |
| 7. Convert | Host A | Stopped |
| 8. Start | Every host | Start after the `M8` line |

### Step 1: check the pool with 26.6 {#check-with-26-6}

Stop inserts first. Keep the 26.6 servers running. On one 26.6 server:

```sql
-- Replace 'cas' with your CAS disk name.
SYSTEM CAS FSCK 'cas'
```

Expected: one row; `dangling`, `corrupted_runs`, `chain_broken`, `lifeless_keys` and `unchecked` are `0`. These are the 26.6 column names; this release names the columns differently ([output](/antalya/cas/reference/statements#output-fsck)). If not, do not convert: keep running 26.6 and [file a bug](/antalya/cas/operations/debugging#filing-a-bug). This is the last check: `cas-fsck` of this release refuses a 26.6 pool.

Record the row counts on every server. A table that is not replicated exists on one server only. For `ReplacingMergeTree` and other engines whose merges remove rows, also record `SELECT count() FROM db.table FINAL`.

```sql
SELECT database, table, sum(rows) FROM system.parts
WHERE active AND database NOT IN ('system', 'INFORMATION_SCHEMA', 'information_schema')
GROUP BY database, table ORDER BY database, table;
```

### Step 2: grant the rights on `blob-intents/` {#rights}

Servers of this release and the tool use `<pool prefix>/blob-intents/`. Grant the rights listed in [deletion intents](/antalya/cas/bucket-requirements#deletion-intents). A policy that grants them on the whole pool prefix needs no change. 26.6 ignores this prefix.

### Step 3: stop every server and tool {#stop}

On every host:

```bash
sudo systemctl disable --now clickhouse-server
systemctl is-active clickhouse-server
pgrep -a clickhouse
```

`systemctl is-active` must print `inactive`. In the `pgrep` list, no server, `clickhouse-local` or `clickhouse-disks` may use this pool. Keeper and clients may run. In containers, stop the container and keep the orchestrator from starting it. Stop backup jobs that open the pool.

- **Stop means the process has ended.** A paused process (`SIGSTOP`, a frozen VM) can resume after the conversion and write to the pool.
- **`disable`** keeps a supervisor from starting 26.6. `cas_gc_enabled = false` is not a stop.

### Step 4: make the recovery copy {#recovery-copy}

The [rollback](#rollback) restores this copy. A copy of a running pool is not consistent, so make it now.

**On AWS S3, rehearse this copy and the rollback on a small test pool first** (see [prepare](#prepare)). A copy can give objects new ETags. From the 26.6 code, 26.6 then keeps the blobs it condemned before the stop as unused objects. Table data is not affected.

**The bucket**, once, under the **same prefix**, into a `COPY_BUCKET` that holds nothing under that prefix. `GC` state names objects by the full key, so a copy under another prefix fails: `object pool1/gc/gen/3/attempt/3/blob_target/0/0 is absent`.

```bash
# Replace BUCKET, POOL_PREFIX and COPY_BUCKET. For a store other than AWS S3, add --endpoint-url URL to each command.
aws s3 sync s3://BUCKET/POOL_PREFIX/ s3://COPY_BUCKET/POOL_PREFIX/ &&
aws s3 ls s3://BUCKET/POOL_PREFIX/ --recursive > pool-list.txt &&
aws s3 ls s3://COPY_BUCKET/POOL_PREFIX/ --recursive > copy-list.txt &&
diff <(awk '{$1=$2=""; print}' pool-list.txt | sort) <(awk '{$1=$2=""; print}' copy-list.txt | sort) &&
echo "copy matches"
```

The last line must be `copy matches`: the sync and both listings succeeded, and every key has the same size. If it is missing, run the commands again. If it is still missing, stop here.

**One archive per host**, on every host: the configuration (step 5 changes it), the data directory and the local disks of the storage policy.

```bash
# Replace /backup with a place outside these paths.
# Replace LOCAL_DISK_PATH with each local disk path outside /var/lib/clickhouse, without the leading /. Drop it if there is none.
sudo tar -C / -cf /backup/clickhouse-$(hostname).tar etc/clickhouse-server var/lib/clickhouse LOCAL_DISK_PATH
```

A `BACKUP` replaces neither part: it holds table files, not the pool.

### Step 5: install this release and fix the configuration {#config-keys}

On every host, install this release. Do not start the server. The package enables the service again, so disable it, then check the installed build:

```bash
sudo systemctl disable clickhouse-server
clickhouse-server --version
```

The version must be 26.8 or later, for example `ClickHouse server version 26.8.65.20001.altinityantalya.`

The tool reads the server configuration, so fix these keys on every host now, inside `<storage_configuration><disks><DISK_NAME>`. Other keys load as in 26.6.

| Key in the 26.6 configuration | What this release does | What to do |
|---|---|---|
| A server id that `SYSTEM CAS DROP POOL MEMBER` removed on 26.6.4 | The server refuses to start: `cannot rejoin` | Set a new `<cas_server_root_id>` |
| `cas_gc_snapshot_generations_to_keep` = `0` | The server and the tool refuse to start | Set a positive number, for example `100` |
| `cas_gc_snapshot_generations_to_keep` = `1` | Loads it as `2`, with a warning | Set `2` or more |
| `cas_gc_meta_pool_size` | Ignores it, with a warning | Remove it |
| `cas_gc_round_graduation_budget` | Uses its value for `cas_gc_round_intent_create_budget`, with a warning | Rename it to `cas_gc_round_intent_create_budget` |
| A raised `cas_attempt_timeout_ms` or disk `connect_timeout_ms` | A writable disk refuses to open unless `cas_request_window_ms` (default `120000`) is above 2 × the attempt envelope | See [the quantities](/antalya/cas/configuration#lease-quantities) |

Changed defaults:

| Key | 26.6 default | Default now | Action |
|---|---|---|---|
| `cas_gc_round_redelete_budget`, `cas_gc_round_ref_cleanup_budget`, `cas_gc_round_outcome_entry_budget` | `5000` | `0` (no limit) | Set `5000` (recommended) |
| `cas_gc_round_handoff_prefix_wholesale_budget` | `5000` | `0` (no limit) | Leave unset ([why](/antalya/cas/configuration#advanced-gc-pacing-settings)) |
| `cas_gc_io_concurrency` | `16` | `48` | Set `16` if the store answers `SlowDown` |
| `cas_mount_lease_ttl_ms` | `30000` | `40000` | None |

Without the three budgets, the first rounds of the new [`GC` leader](/antalya/cas/how-it-works#glossary) can run long on the 26.6 backlog and delay the fence of dead servers. They only keep the 26.6 limits: remove the three lines when `duration_microseconds` of the `RoundFinish` rows in `system.cas_gc_log` is back at its usual level.

### Step 6: dry run {#dry-run}

On host A (the one host you chose in [prepare](#prepare)):

```bash
# Replace the configuration path and the disk name cas.
clickhouse-disks --config-file /etc/clickhouse-server/config.xml --disk cas --query 'cas-migrate-pool --dry-run'
echo $?
```

The dry run writes nothing. It reports the [`M3` refusals](#refusals) and checks the read rights on `blob-intents/`, not the write rights. The output ends with (last line shortened):

```text
dry run: 0 mount slot(s) not terminal, 14 bod(ies) listed, about 14 blob(s) would get an intent if present: each listed body, each blob a marker names and each condemned blob; nothing was written
status=Skipped reason_code=DryRun min_reader_generation=1 ...
0
```

**Step 6 passes** when the exit code is `0`. A non-zero exit code is a [refusal](#refusals).

If the line says more than `0 mount slot(s) not terminal`, read the `M2 (dry run): server root '<id>' ...` lines.

- **The process still runs:** stop it (step 3). It may have written during the copy, and then the copy cannot be used. Rename the first archives and keep them: they hold the 26.6 configuration. Repeat [step 4](#recovery-copy) into another empty bucket, then run step 6 again.
- **The server was killed:** go to step 7. The tool waits out its lease and fences it. With the default lease this adds about 43 s, once for all killed servers.

### Step 7: convert {#convert}

Options, from your [preparation](#prepare):
- **The largest 26.6 `GC` interval is above 240 s:** add `--grace-seconds N`, half of that interval, rounded up. For 600: `--query 'cas-migrate-pool --grace-seconds 300'`. `N` replaces the default wait of 120 s: never use a smaller number.
- **Otherwise:** no options.
- **Never `--trust-clean-markers`:** it is not safe on a pool where a 26.6 `GC` ran.

**Run it only when the bucket copy and every archive of step 4 are complete.** The point of no return is the write of the reader floor in `M6`. If the tool stops, read `min_reader_generation`, not the last printed line: at `1` you can still [go back to 26.6](#back-before-m6); at `3` or `4` only the [rollback to the copy](#rollback-to-copy) remains.

On host A (the one host you chose in [prepare](#prepare)):

```bash
# Replace the configuration path and the disk name cas. Add --grace-seconds N inside the quotes if you need it.
clickhouse-disks --config-file /etc/clickhouse-server/config.xml --disk cas --query 'cas-migrate-pool'
```

The output (lines left out). `M2` shows one mount slot per writable server:

```text
M2: waiting 120000 ms in which no mount slot and no GC lease may move
M2: 2 mount slot(s), 0 fenced; no slot and no GC lease moved in 120000 ms
M5: 14 intent(s) confirmed for 14 blob(s); until M6 an older build can still open and use this pool
M6: raising the reader floor to 3; after this write a 26.6 build can no longer open this pool
M6: reader floor raised to 3
M8: the pool is migrated: servers of this build may start now; marker removal needs no downtime
M9: 14 marker(s) removed, 0 already gone, 0 left because they changed during the removal; a rerun or `cas-fsck --fix legacy-markers` removes those
migration complete
```

Up to `M6` the tool writes only these: [deletion intents](/antalya/cas/how-it-works#glossary), which 26.6 ignores; a probe object it deletes again; the `gc_fenced` flag in the mount lease object of a killed server (the `N fenced` count of the `M2` line). The tool exits with `0` after `migration complete`. Any other stop (a refusal, Ctrl-C, a closed SSH session): keep every server stopped and see [if the tool refuses](#refusals) or [if the conversion stops](#interrupted).

### Step 8: start the servers {#start}

**Replicated tables: after this start, a [rollback to the copy](#rollback-to-copy) can lose their rows.** Merges and fetches run without clients and change the part list in Keeper, which the copy does not hold.

After the line `M8: the pool is migrated: servers of this build may start now`, run on every host. On local object storage, wait until the tool has exited:

```bash
sudo systemctl enable --now clickhouse-server
```

Servers may run while `M9` removes the old markers. Keep client traffic stopped until the [checks](#checks) pass.

## If the tool refuses {#refusals}

A refusal exits non-zero and prints no summary line.

**Keep every server stopped and read `min_reader_generation` first ([command](#who-needs-it)).** Only at `1` can you go back to 26.6. At `3` or `4` ignore every advice below to go back or to use 26.6: see [if the conversion stops](#interrupted).

| Message contains | Action |
|---|---|
| `the pool is already migrated and the tool cannot undo it` | The pool is converted, but a server ran meanwhile. Stop it. If it ran 26.6, or you are not sure, keep every server stopped and [file a bug](/antalya/cas/operations/debugging#filing-a-bug). Otherwise run the tool again to remove the markers |
| `changed during the migration` or `moved during the migration`, without `already migrated` | A server still runs. Stop it. At `1`, make a new recovery copy as in [step 6](#dry-run). Run the tool again |
| `CasProbe:` and `grant ... on '<pool>/blob-intents/'` | Grant the named [right](#rights), run the tool again |
| `CasProbe: the store refused the create of` | Use a credential that can write; on local object storage, a disk that is not read-only. Run the tool again |
| `mount slot of server root '<id>' cannot be decoded` | Stop the server that owns it, run the tool again |
| `CAS pool records token dialect '<a>', this disk uses '<b>'` | The pool was converted through a disk whose store client uses another token form. Use a disk configured like that one |
| `cas-migrate-pool must be the only command of --query` | Run the tool in a query of its own |
| `reading the legacy marker ... at M4` | A marker needs a newer reader, or its read failed. The pool is not converted. Find out which server wrote the marker before you go on |
| `could not be confirmed` | Run the tool again |
| `an intent create failed` | Fix the store error the message names, run the tool again |
| `gc/state changed under the migration` | A 26.6 `GC` still runs. Stop its server, run the tool again |
| `GC of this build refuses`, `holds GC left` or `gc/state names the fold seal` | See [the `GC` state cannot be converted](#gc-state-refused) |
| `leaves no room for blob intent keys` or `cannot serve as a blob identity` | Stop. The pool cannot be converted on this store. Go back to 26.6: [go back before `M6`](#back-before-m6) |
| Anything else | [Go back before `M6`](#back-before-m6) |

### The `GC` state cannot be converted {#gc-state-refused}

**This section is for `min_reader_generation` = `1` only.** The step 4 copy usually has the same damaged `GC` state and does not help. At `3` no release opens the pool: keep every server stopped, [roll back to the copy](#rollback-to-copy) and [file a bug](/antalya/cas/operations/debugging#filing-a-bug).

If it says `Recover gc/state with the build that last ran GC on this pool`:

1. On host A, install 26.6.8.20004 again and run `sudo systemctl disable clickhouse-server`. Do not start the server.
2. Run `clickhouse-disks --config-file READ_ONLY_CONFIG_FILE --disk DISK_NAME --query 'cas-gc-rebuild'`, with a separate configuration file: copy the `CAS` disk from the 26.6 server configuration (it is in the step 4 archive), set `<readonly>true</readonly>` on it and give it a writable `<path>` ([details](/antalya/cas/reference/tools#before-you-run)).
3. Install this release again and run `sudo systemctl disable clickhouse-server`. Make a new bucket copy as in [step 4](#recovery-copy), into another empty bucket: a rollback uses this copy. **Keep the archives of the first step 4 and make no new ones: they hold the 26.6 configuration.** Then repeat steps 6 and 7.

If it says `restore the pool from a consistent backup`: `cas-gc-rebuild` cannot recover this pool. Keep every server stopped, or start them with a read-only disk. **Do not start a writable 26.6 server with `GC` enabled:** its `GC` starts again from zero, without the holds that protect blobs in use. Restore a copy of the pool made while its `gc/state` was intact, and [file a bug](/antalya/cas/operations/debugging#filing-a-bug).

Any other message: [go back before `M6`](#back-before-m6) and [file a bug](/antalya/cas/operations/debugging#filing-a-bug).

## If the new server does not start: the pool is not converted {#skipped}

A server of this release on a 26.6 pool exits with code 31, writes nothing to the pool, and logs:

```text
<Error> Application: Code: 287. DB::Exception: CAS pool meta: pool is at reader generation 1, this build needs 4; stop every server of the pool, then run `clickhouse-disks --config-file SERVER_CONFIG_FILE --disk DISK_NAME --query 'cas-migrate-pool'`. (UNKNOWN_FORMAT_VERSION)
```

A read-only disk logs `pool is at reader generation 1, this build reads only generation 4`. The pool is unchanged. If steps 1 to 5 are done, stop the server again ([step 3](#stop)), then go on with [step 6](#dry-run). Otherwise reinstall 26.6.8.20004 with its configuration: step 1 needs a running 26.6 server. To go on, then follow the [procedure](#procedure) from step 1.

## If the conversion stops {#interrupted}

Keep every server stopped. Read `min_reader_generation` in `_pool_meta` ([command](#who-needs-it)):

| `min_reader_generation` | 26.6 server | Server of this release | What to do |
|---|---|---|---|
| `1` | Opens the pool | Refuses | After a refusal about the `GC` state: [see there](#gc-state-refused). Otherwise run the tool again, or [go back to 26.6](#back-before-m6) |
| `3` | Refuses | Refuses | Run the tool again. If it cannot finish: [roll back to the copy](#rollback-to-copy) |
| `4` | Refuses | Starts | The tool printed `M8: the pool is migrated`: start the servers (step 8). It did not: the last check for a running server did not finish, and a rerun does not repeat it. Start the servers only if you are sure that every 26.6 server stayed stopped during the whole conversion ([step 3](#stop)). If not, [file a bug](/antalya/cas/operations/debugging#filing-a-bug) first |

To run the tool again, use the same command with the same options.

## After the upgrade {#after}

### Check the pool {#checks}

Run the queries on each server, `SYSTEM CAS FSCK` once per pool.

```sql
SELECT disk_name, state FROM system.cas_disks;
```

```text
cas	Live
```

```sql
SELECT disk_name, server_root_id, state, is_fenced FROM system.cas_pool_members;
```

One row per writable server:

```text
cas	srv1	Live	0
cas	srv2	Live	0
```

```sql
SYSTEM CAS FSCK 'cas'
```

`status` must be `Ok`, and `blobs_missing` and `manifests_missing_or_mismatched` must be `0`. The server log has one line per pool:

```text
<Information> CasPool: CAS pool `pool1`: reader generation 4, token dialect etag
```

Run the row-count queries of [step 1](#check-with-26-6) on every server: the counts must be equal. Merges of `ReplacingMergeTree` and similar engines can lower the `system.parts` count: for those, compare the `FINAL` counts.

If a check fails, keep writes stopped, [file a bug](/antalya/cas/operations/debugging#filing-a-bug) and decide about a [rollback](#rollback).

### What to expect in the first hour {#first-hour}

- **One server leads `GC`.** On each server run this. The leader shows `is_leader` = `1` and `gc_id` equal to `leader_gc_id`:

  ```sql
  SELECT is_leader, gc_id, leader_gc_id FROM system.cas_gc WHERE disk_name = 'cas';
  ```

- **On a pool where 26.6 ran `GC`, the first `GC` round of the leader is `NotLeader`.** This is not an error: the 26.6 lease is still recorded. A later round, normally the next, leads. Other servers show only `NotLeader`. On the leader:

  ```sql
  SELECT gc_round_number, status FROM system.cas_gc_log WHERE event_type = 'RoundFinish' ORDER BY event_time_microseconds;
  ```

  ```text
  0	NotLeader
  7	Ok
  8	Ok
  9	TooFewChanges
  ```

  The round numbers continue from the 26.6 rounds, so your numbers differ. `TooFewChanges` is normal: the leader led, but too few tables changed to fold. [Status meanings](/operations/system-tables/cas_gc_log#statuses).

- **Pool statistics are `NULL`.** Columns of `system.cas_gc` such as `blobs_referenced` stay `NULL`; the log says `cause parent_seal_without_sums`. See [fill the pool statistics](#fill-statistics).
- **Uploads follow the [write bandwidth limits](/antalya/cas/configuration#write-bandwidth-limits).** 26.6 did not limit `CAS` uploads.
- **System tables.** `system.cas_log_N` and `system.cas_gc_log_N` keep the 26.6 rows. `system.cas_mounts` is replaced by `system.cas_disks`, `system.cas_pool_members` and `system.cas_gc`. Check dashboards and alerts written for 26.6: columns, status values and units of these tables changed, and an old name can read as empty or zero.
- **More objects and requests.** `blob-intents/` holds about one small object per blob. The first leading rounds delete the blobs that 26.6 condemned.

### Optional: fill the pool statistics {#fill-statistics}

Skip this if you do not read the statistics columns of `system.cas_gc`. The pool stays in service.

1. On the leader, after its first round with status `Ok`, repeat this until `blobs_condemned_oldest_age_rounds` is `NULL` and `blobs_condemned` is a number. The rebuild drops the condemned rows, so a blob still waiting for its deletion intent would stay in the bucket unused.

   ```sql
   SELECT blobs_condemned, blobs_condemned_oldest_age_rounds FROM system.cas_gc WHERE disk_name = 'cas';
   ```

2. On the leader (`FORCE` because the `GC` state is readable):

   ```sql
   SYSTEM CAS GC REBUILD FORCE 'cas';
   ```

   It returns at once with `status` = `Queued`. On another server it fails: `CAS GC rebuild refused: the GC lease is held by ...`.

3. After the next `GC` round, this must not be `NULL`:

   ```sql
   SELECT blobs_referenced FROM system.cas_gc WHERE disk_name = 'cas';
   ```

See [what a rebuild changes](/antalya/cas/reference/statements#rebuild-effect).

### Temporary files of older builds {#older-publication-temporaries}

Only for a pool over local object storage. A write that 26.6 did not finish can leave `blobs/<algo>/<xx>/<hash>.publish-<uuid>.tmp`. Nothing removes it. `SYSTEM CAS FSCK` then reports a nonzero `keys_unparsable` and `status = Failed`, and `cas-fsck` exits `1`.

1. Stop every server and `clickhouse-disks` run on the pool.
2. List the files: `find POOL_PATH/blobs -type f -name '*.publish-*.tmp'` (`POOL_PATH`: the pool directory). Check that each is `<hash>.publish-<uuid>.tmp` under `blobs/<algo>/<xx>/`, then delete them.
3. Start the servers and run `SYSTEM CAS FSCK`. Never run `cas-fsck` on the pool of a running server.

## Rollback {#rollback}

**If you made the archives twice ([step 6](#dry-run)):** take `etc/clickhouse-server` from the first archive and all other paths from the second.

### Go back before `M6` {#back-before-m6}

`min_reader_generation` is `1`: the tool did not raise the reader floor. The tool wrote only the items listed under [step 7](#convert). A 26.6 server whose mount lease the tool fenced starts normally: it takes a new writer epoch at once, without a wait. On every host:

1. Check that nothing uses the pool, as in step 3.
2. Install 26.6.8.20004 again.
3. Restore the 26.6 configuration from the step 4 archive:

   ```bash
   sudo mv /etc/clickhouse-server /etc/clickhouse-server.after-upgrade
   sudo tar -C / -xf /backup/clickhouse-$(hostname).tar etc/clickhouse-server
   ```

4. Run `sudo systemctl enable --now clickhouse-server`. 26.6 ignores the deletion intents.

### Roll back to the copy {#rollback-to-copy}

At `min_reader_generation` `3` or `4` only the step 4 copy can go back. Every write since step 4 is lost.

**Replicated tables: stop here if any insert, merge, mutation or fetch ran on them on this release.** Keeper is not part of the copy. These operations change the part list in Keeper, and the copy lacks those parts. 26.6 then logs `Part ... is lost forever`, and the table stays writable without those rows.

1. On every host: `sudo systemctl disable --now clickhouse-server`. Check as in step 3.
2. Install 26.6.8.20004 again.
3. On every host, move every archived path away and restore the archive. This also restores the 26.6 configuration: a 26.6 server refuses a disk with keys it does not know.

   ```bash
   # Replace LOCAL_DISK_PATH as in step 4. Delete the third mv line if there is no local disk.
   sudo mv /etc/clickhouse-server /etc/clickhouse-server.after-upgrade
   sudo mv /var/lib/clickhouse /var/lib/clickhouse.after-upgrade
   sudo mv /LOCAL_DISK_PATH /LOCAL_DISK_PATH.after-upgrade
   sudo tar -C / -xf /backup/clickhouse-$(hostname).tar
   ```

4. In the disk `<endpoint>`, replace `BUCKET` with `COPY_BUCKET` and keep the prefix. Do not copy the copy back over the converted pool: the objects of this release would stay beside the 26.6 objects.
5. On one host, run `sudo systemctl enable --now clickhouse-server` and `SYSTEM CAS FSCK 'cas'`: `dangling`, `corrupted_runs`, `chain_broken`, `lifeless_keys` and `unchecked` must be `0`, as in [step 1](#check-with-26-6). Then start the other hosts and the clients.

Next: [health checks](/antalya/cas/operations/health). All pages: [overview](/antalya/cas).
