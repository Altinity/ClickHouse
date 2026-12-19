---
description: 'Install a content-addressed storage (CAS) disk and create the first table in copy-paste steps, each with the expected output.'
sidebar_label: 'Quick start'
sidebar_position: 2
slug: /antalya/cas/quick-start
title: 'CAS Quick Start'
doc_type: 'guide'
---

# Quick start {#quick-start}

Six steps: add a disk, restart, check the disk, create a table, insert, check the part.
Step 1 uses a local folder, so you need no bucket. The local folder is for one server and for trying `CAS` out. For S3, see [use an S3 bucket instead](#use-s3).

## Before you start {#before-you-start}

- You need an Altinity Antalya build of ClickHouse. Other builds do not have `CAS`.
- For S3 you also need a bucket path that only this pool uses. Read [bucket requirements](/antalya/cas/bucket-requirements) first.

## Step 1. Add the disk and the policy {#add-disk}

The local backend emulates conditional writes inside one server process. Do not share this folder between servers, not even over NFS. Two servers can then break the pool silently, and the startup checks do not notice.

Save this as `/etc/clickhouse-server/config.d/cas.xml`. Create `/var/lib/clickhouse/cas_pool/` first, owned by the `clickhouse` user:

```xml
<clickhouse>
    <storage_configuration>
        <disks>
            <cas>
                <type>object_storage</type>
                <object_storage_type>local</object_storage_type>
                <metadata_type>cas</metadata_type>
                <cas_server_root_id>quickstart-demo</cas_server_root_id>
                <path>/var/lib/clickhouse/cas_pool/</path>
            </cas>
        </disks>
        <policies>
            <cas>
                <volumes>
                    <main>
                        <disk>cas</disk>
                    </main>
                </volumes>
            </cas>
        </policies>
    </storage_configuration>
</clickhouse>
```

What each `CAS` key does:

| Key | Meaning |
|---|---|
| `metadata_type` = `cas` | Makes this object-storage disk a `CAS` disk. |
| `cas_server_root_id` | The name of this server inside the pool. Required. Use a literal, stable value here. It must be different on every server that shares the pool. It must be 1 to 255 bytes, must not contain `/`, and must not be `.`, `..`, `_files` or `_manifests`. The code enforces the 255-byte maximum without stating a reason. A longer id is refused with `BAD_ARGUMENTS`: `server_root_id '<id>' is too long (<n> > 255 bytes)`. |
| `path` | The pool folder for a local disk. Use an absolute path with a trailing slash. A relative path is relative to the working directory of the server, not to the data path. The pool objects are under `<path>ca/`. Only one server process may use a local pool folder; see [local object storage](/antalya/cas/configuration#local-single-process). |

Keep the server UUID file (`/var/lib/clickhouse/uuid`) across restarts. A server that loses it starts as a different server, and the pool refuses it under the old `cas_server_root_id`. Never copy the UUID file to a second live server.

## Step 2. Restart the server {#restart}

```bash
sudo systemctl restart clickhouse-server
```

Without `cas_server_root_id`, the server does not start. It exits with code 139 (`NO_ELEMENTS_IN_CONFIG`) and this message:

```text
Expected `cas_server_root_id` in config for a content-addressed disk
```

## Step 3. Check the disk {#check-disk}

```sql
SELECT disk_name, state, is_read_only, write_admission_remaining_milliseconds > 0 AS can_write
FROM system.cas_disks;
```

Expected output:

```text
   ┌─disk_name─┬─state─┬─is_read_only─┬─can_write─┐
1. │ cas       │ Live  │            0 │         1 │
   └───────────┴───────┴──────────────┴───────────┘
```

- `Live` means the disk is open and not paused. A read-only disk is `Live` too: check `is_read_only` in `system.cas_disks`.
- Any other `state` means a problem. `state_detail` says why. See [health in five minutes](/antalya/cas/operations/health).

## Step 4. Create a table and insert rows {#create-table}

A `CAS` table is an ordinary `MergeTree` table with the `cas` storage policy.

```sql
CREATE TABLE events (event_date Date, event_id UInt64, payload String)
ENGINE = MergeTree ORDER BY event_id
SETTINGS storage_policy = 'cas';

INSERT INTO events VALUES ('2026-08-04', 1, 'hello'), ('2026-08-04', 2, 'world');

SELECT * FROM events ORDER BY event_id;
```

Expected output:

```text
   ┌─event_date─┬─event_id─┬─payload─┐
1. │ 2026-08-04 │        1 │ hello   │
2. │ 2026-08-04 │        2 │ world   │
   └────────────┴──────────┴─────────┘
```

## Step 5. Check that the part is on `CAS` {#check-part}

```sql
SELECT name, disk_name, part_type, part_storage_type
FROM system.parts
WHERE database = currentDatabase() AND table = 'events' AND active;
```

Expected output:

```text
   ┌─name──────┬─disk_name─┬─part_type─┬─part_storage_type─┐
1. │ all_1_1_0 │ cas       │ Compact   │ Full              │
   └───────────┴───────────┴───────────┴───────────────────┘
```

Then check the garbage collector. Wait about one minute after the start first.

```sql
SELECT disk_name, state, is_leader, last_round_status FROM system.cas_gc;
```

Expected output on a single server:

```text
   ┌─disk_name─┬─state─┬─is_leader─┬─last_round_status─┐
1. │ cas       │ Idle  │         1 │ Ok                │
   └───────────┴───────┴───────────┴───────────────────┘
```

- `Running` instead of `Idle` is also fine: a round runs now.
- `TooFewChanges` instead of `Ok` is also fine: the round had little to do.
- `Follower`, `0` and `ᴺᵁᴸᴸ` in `last_round_status` right after the start are fine: no round has run yet. The first round runs within about one minute.
- On a pool of several servers, one server is the leader. The others show `Follower` and `NotLeader`.

## Step 6. Clean up {#clean-up}

Do this while the disk still points at the local folder.

```sql
DROP TABLE events SYNC;
```

The table disappears at once. The space comes back after later `GC` rounds. A round waits `cas_gc_interval_sec` (60 seconds by default) after the previous one. See [what is in the bucket](/antalya/cas/bucket-layout#who-deletes).

## What just happened {#what-happened}

The `INSERT` stored the manifest of the part, recorded a precommit, published the blobs, and promoted the part. Refs are appended to a log of immutable records. A blob whose bytes already exist in the pool is normally reused, not stored again. A writer can still upload it again when the existing one is unusable or a deletion intent exists.

On a second replica of the same pool, a fetch of the same part publishes refs. The manifest, with its inline small files, is still transferred. The large files are not uploaded again when their blobs exist. When a part is dropped, `GC` deletes its blobs once nothing uses them. See [garbage collection](/antalya/cas/architecture/garbage-collection).

To see which pool members are mounted, query `system.cas_pool_members`. Column meanings are in the [system table pages](/operations/system-tables/cas_pool_members).

## Use an S3 bucket instead {#use-s3}

Use a new disk, a new policy and a new table. Do not change the `cas` disk under an existing table. The table definition is stored separately, and changing the endpoint does not move the parts.

Add this block to the `<disks>` of the config, and a policy `cas_s3` that lists the disk `cas_s3`:

```xml
<cas_s3>
    <type>object_storage</type>
    <object_storage_type>s3</object_storage_type>
    <metadata_type>cas</metadata_type>
    <cas_server_root_id>server-1</cas_server_root_id>
    <endpoint>https://bucket.s3.amazonaws.com/cas/</endpoint>
    <access_key_id>...</access_key_id>
    <secret_access_key>...</secret_access_key>
    <http_keep_alive_timeout>30</http_keep_alive_timeout>
    <http_keep_alive_max_requests>10000</http_keep_alive_max_requests>
</cas_s3>
```

- Use a literal, unique `cas_server_root_id` on each server. `{replica}` also works, but only when every server defines that macro in `<macros>`. An undefined macro stops the server at start with `No macro 'replica' in config` (code 139). The same `{replica}` value on two shards that share one pool path would collide.
- Keep the two `http_keep_alive_*` keys. The default of 100 requests per connection makes `CAS` open new connections too often. Under load this can use up local ports and delay the lease renewal.
- The bucket path (`/cas/` here) belongs to this pool. No other tool may write or delete there. The pool prefix, after macro expansion, must be at most 668 bytes. Blob-intent object keys are limited to 1024 bytes, and `CAS` reserves 356 bytes for the longest key suffix after the prefix. A longer prefix is refused when the pool is created, with `BAD_ARGUMENTS`: `pool prefix of <n> bytes leaves no room for blob intent keys; the limit is 668`. Ordinary mounts do not recheck an existing pool's prefix. `cas-migrate-pool` checks it again.
- Set each `CAS` key once, with its `cas_` name. The same key set twice, or in both the unprefixed and the `cas_` spelling, stops the disk.
- When the bucket is far from the server, add a cache disk. See [caches](/antalya/cas/tuning#caches).

Restart. Repeat steps 3 to 5 with the policy `cas_s3` and a table named `events_s3`. Use `WHERE disk_name = 'cas_s3'` in the queries. The output has the same shape.

## Next steps {#next}

- Before production: read [tuning](/antalya/cas/tuning) and [health in five minutes](/antalya/cas/operations/health).
- For dashboards and alerts: use the files in `utils/cas-monitoring/`, in the source repository (path from the repository root). The server packages do not install them: take them from a checkout of the version you run. Its `README.md` explains the installation.
- To learn what the bucket holds: read [what is in the bucket](/antalya/cas/bucket-layout).
