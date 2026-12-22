---
description: 'Install a content-addressed storage (CAS) disk and create the first table in copy-paste steps, each with the expected output.'
sidebar_label: 'Quick start'
sidebar_position: 2
slug: /antalya/cas/quick-start
title: 'CAS Quick Start'
doc_type: 'guide'
---

# Quick start {#quick-start}

This page runs `CAS` on one server with a pool on a local folder and a policy with the `CAS` disk alone. It is a trial layout, not for production.
The production layout is a local hot disk plus a `CAS` cold volume on S3, for `ReplicatedMergeTree` tables: [two servers, one bucket](/antalya/cas/two-servers). [One server](/antalya/cas/two-servers#one-server) with plain `MergeTree` is possible, but [not generally available](/antalya/cas#what-it-is-for). To plan it: [plan a deployment](/antalya/cas/deployment).

## Before you start {#before-you-start}

- You need an Altinity Antalya build of ClickHouse. Other builds do not have `CAS`. Check: `SELECT version()` ends with `.altinityantalya`.
- Create the pool folder, owned by the `clickhouse` user:

```bash
sudo install -d -o clickhouse -g clickhouse /var/lib/clickhouse/cas_pool/
```

## Step 1. Add the disk and the policy {#add-disk}

**Do not share this folder between servers, not even over NFS.** Two servers can break the pool silently, and the startup checks do not notice. The local backend emulates conditional writes inside one server process. See [local object storage](/antalya/cas/configuration#local-single-process).

Save this as `/etc/clickhouse-server/config.d/cas.xml`:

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
| `cas_server_root_id` | The server id: the name of this server in the pool. Required. Unique per server. Never change it. |
| `path` | The pool folder. Use an absolute path with a trailing slash. The pool objects are under `<path>ca/`. |

A server id has 1 to 255 bytes, no `/`, and is not `.`, `..`, `_files` or `_manifests`. A bad value fails with `BAD_ARGUMENTS`.

**Keep `/var/lib/clickhouse/uuid` across restarts. Never copy it to another server.** A server that loses it is refused under its old `cas_server_root_id`.

## Step 2. Restart the server {#restart}

```bash
sudo systemctl restart clickhouse-server
```

Check: `clickhouse-client -q "SELECT 1"` answers. If the server does not start, read `/var/log/clickhouse-server/clickhouse-server.err.log`. Without `cas_server_root_id`, it logs `NO_ELEMENTS_IN_CONFIG` (code 139) and this message:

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

- `Live` means the disk is open and not paused. A read-only disk is also `Live`: `is_read_only` tells you.
- Any other `state` means a problem. `state_detail` says why. See [health checks](/antalya/cas/operations/health).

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

## Step 6. Check the garbage collector {#check-gc}

Wait one minute after the server start.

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
- Right after the start, `state` is `Follower`, `is_leader` is `0`, and `last_round_status` is `NULL`. That is fine: the first round runs within about one minute.
- On a pool of several servers, one server is the leader. The others show `Follower` and `NotLeader`.
- Any other `last_round_status`: see [health checks](/antalya/cas/operations/health).

## Step 7. Clean up {#clean-up}

```sql
DROP TABLE events SYNC;
```

The table disappears at once. The space comes back after later `GC` rounds, one round every `cas_gc_interval_sec` (60 seconds by default). See [what is in the bucket](/antalya/cas/bucket-layout#who-deletes).

To remove the trial, stop the server, delete `/etc/clickhouse-server/config.d/cas.xml` and `/var/lib/clickhouse/cas_pool/`, then start the server.

## What just happened {#what-happened}

The `INSERT` stored each large file of the part as a blob in the pool, wrote a manifest that lists the part files, and published the part. A blob whose bytes already exist in the pool is reused, not stored again. See [insert](/antalya/cas/how-it-works#insert).

To see which servers use the pool, query `system.cas_pool_members`. The columns are in the [system table page](/operations/system-tables/cas_pool_members).

Garbage collection deletes the blobs that no part uses any more; see [garbage collection](/antalya/cas/how-it-works#garbage-collection).

## Next steps {#next}

- Build the supported layout, two replicas with a `CAS` cold tier on S3: [two servers, one bucket](/antalya/cas/two-servers).
- Check a running disk: [health checks](/antalya/cas/operations/health).
- Read how it works: [how CAS works](/antalya/cas/how-it-works).
