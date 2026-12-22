---
description: 'Plan a content-addressed storage (CAS) deployment: the supported layout, one pool per shard, server ids, scratch space and caches, merges on replicas, the few settings to decide before production, and a full example for three shards with two replicas.'
sidebar_label: 'Plan a deployment'
sidebar_position: 6
slug: /antalya/cas/deployment
title: 'CAS: Plan a Deployment'
doc_type: 'guide'
---

# Plan a deployment {#plan-a-deployment}

This page is for the reader who ran [two servers, one bucket](/antalya/cas/two-servers) and now designs a real cluster. Each section gives a decision, the recommendation first, and the reason.

| Decision | Section |
|---|---|
| Where `CAS` sits in the storage policy | [The layout](#layout) |
| How many pools, and how to write the `endpoint` | [One pool per shard](#pool-per-shard) |
| What to name each server | [Server ids](#server-ids) |
| Local disk for scratch files, the caches | [Scratch space](#scratch), [caches](#caches) |
| Who merges on a replicated table | [Merges on replicas](#merges) |
| The settings to set before production | [Settings to decide](#decide) |
| A full configuration for several shards | [Example](#example) |

## The layout {#layout}

**Use `CAS` as the cold tier of a storage policy.** The hot tier is a local disk. A TTL rule or `MOVE PARTITION` sends older parts to the `CAS` volume. For `ReplicatedMergeTree` tables this layout is [generally available](/antalya/cas#what-it-is-for), and the production examples use it.

Why: fresh data changes fast, and `GC` work grows with the number of parts and how fast they change. The cold tail changes slowly, and sharing between replicas pays most there.

### Other layouts: not the supported one {#other-layouts}

These layouts work. They are not generally available and the docs do not recommend them. Test with your own load.

| Layout | What to watch |
|---|---|
| `CAS` as the only volume of a table | `GC` work grows with the write rate and the number of parts: watch the duration of `GC` rounds ([health](/antalya/cas/operations/health)). Every insert and merge uploads its large files through [scratch space](#scratch). Size the request traffic with [capacity and cost](/antalya/cas/operations/capacity). A [filesystem cache](#caches) speeds up repeated reads |
| Servers added and removed dynamically on one shared pool | Every server needs its own [server id](#server-ids) and its `uuid` file. A server that never returns keeps its tables in the pool until you remove it: [add and remove servers](/antalya/cas/operations/servers). All servers share one `GC` leader: [one pool per shard](#pool-per-shard) |

## One pool per shard {#pool-per-shard}

**Put `{shard}` in the pool prefix**, so every shard has its own pool. Replicas of one shard use the same prefix.

```xml
<endpoint>https://BUCKET.s3.amazonaws.com/POOL_PREFIX/{shard}/</endpoint> <!-- change: BUCKET and POOL_PREFIX -->
```

Why: each pool has one `GC` leader. Its load grows with the writes and the metadata changes of every server on the pool. One pool per shard keeps that load per shard. The shards can share one bucket.

- The expanded `endpoint` must be the same on every replica of the shard, and different between shards.
- It is the pool prefix: at most 668 bytes after macro expansion. The first start on a new prefix checks it.
- A prefix must not lie inside another pool's prefix. `CAS` does not detect it.
- A changed `endpoint` on an existing disk opens another pool, usually empty. The old parts stay where they were.
- Each pool's credential is its trust boundary. Give the key rights on one prefix only: see [rights](/antalya/cas/bucket-requirements#rights) and [what must not run on the bucket](/antalya/cas/bucket-requirements#must-not).

## Server ids {#server-ids}

**Set `cas_server_root_id` to `{replica}` and define a different `replica` macro on every server.** A literal value works too.

- The id identifies a server in its pool. Within one pool, no two servers may share an id.
- The id is 1 to 255 bytes after macro expansion. It has no `/`, and is not `.`, `..`, `_files` or `_manifests`.
- **Never change an id** after the first start. A changed id starts an empty subtree. The objects of the old id stay in the pool.
- The pool binds the id to the server's `uuid` file, `/var/lib/clickhouse/uuid`. Keep it across restarts and rebuilds. **Never copy it to another server.** A server with an id but a different `uuid` is refused: ``CAS server-root '<id>' is owned by a different server``. After a lost file, restore it. A new id starts empty: read [start under a new server id](/antalya/cas/operations/servers#new-id) first.
- An unset macro stops the start: ``No macro 'replica' in config``.

## Scratch space {#scratch}

**Give the `CAS` disk local scratch space** (`cas_scratch_path`). The default is `<clickhouse-path>/disks/<disk_name>/cas_scratch/`.

**In a container, check that the server user can create `disks/<disk>/`.** The entrypoint can create `disks/` as root, and then the server cannot start the disk. Put the scratch directory where the server user can write: `<cas_scratch_path>cas-scratch/cas/</cas_scratch_path>` resolves to `<clickhouse-path>/cas-scratch/cas/`.

- Column data (`.bin`), marks, `primary.idx` and `data.packed` are written to scratch files while the server hashes them. A file can be uploaded once it is finished, but it stays in scratch until the transaction of its part ends. Then the transaction removes it.
- Plan scratch space for the peak sum of the large files of every part written at the same time: inserts, merges and mutations. A part keeps its files until its transaction ends.
- The default scratch directory is per disk. Add the budgets of every `CAS` disk on the same filesystem.
- Startup creates the directory and leaves old files. An abrupt stop can leave `.tmp` files. Delete them while the server is stopped.
- Other part files stay in memory while the server decides whether they go inside the manifest. They move to scratch when one file passes 1 MiB, or when the inline candidates of one transaction pass 16 MiB.
- If scratch cannot hold the peak, set `cas_staging_backend` to `s3`. It still needs some scratch for the files above. See [uploads and staging](/antalya/cas/configuration#settings-uploads).

## Caches {#caches}

| Cache | Setting | Default | What it holds |
|---|---|---|---|
| Filesystem cache | a `type=cache` disk over the `CAS` disk | none | Ranges of blobs read from the bucket |
| Part folder cache | `cas_part_folder_cache_bytes` | 64 MiB | File lists of parts, in memory |
| Manifest cache | `cas_manifest_decode_cache_bytes` | 128 MiB | Decoded manifests, in memory |

**Add a filesystem cache when the bucket is not close to the server.** Size it to the data you read often, not to the pool.

```xml
<disks>
    <cas>
        <!-- the CAS disk as in the two-servers example -->
    </cas>
    <cas_cache>
        <type>cache</type>
        <disk>cas</disk>
        <path>/var/lib/clickhouse/cas_cache/</path> <!-- change -->
        <max_size>10Gi</max_size> <!-- change -->
    </cas_cache>
</disks>
<policies>
    <hot_cold>
        <volumes>
            <hot><disk>default</disk></hot>
            <cold><disk>cas_cache</disk></cold>
        </volumes>
    </hot_cold>
</policies>
```

- The volume names the cache disk, not the `CAS` disk.
- `CAS` settings stay in the `CAS` disk block.
- The cache disk has no rows in the `system.cas_*` tables. Its pool shows under the name of the `CAS` disk.

## Merges on replicas {#merges}

By default every replica runs each merge itself and writes its own result. The new files are byte-equal, so they reuse blobs. The cost is requests and scratch space on every replica, not bucket bytes.

**To let one replica merge and the others fetch, set `execute_merges_on_single_replica_time_threshold` above your usual merge time.** The default is `0`: no replica waits for another.

```sql
ALTER TABLE <table> MODIFY SETTING execute_merges_on_single_replica_time_threshold = 600; -- change: seconds
```

- The choice is not guaranteed. A replica that gets no result within the threshold merges for itself. Expect repeated merges.
- `always_fetch_merged_part` on a replica makes it never merge and always fetch. Keep it off on at least one replica.
- A part fetched from a replica of the same pool moves only its manifest: [replica fetch](/antalya/cas/how-it-works#replica-fetch).

## Settings to decide {#decide}

Decide these before the first production insert. [Settings by group](/antalya/cas/configuration#which-settings) lists every other setting and says when to change it.

| Decision | Setting | Recommendation |
|---|---|---|
| Pool prefix | `endpoint` | `{shard}` in it, as [above](#pool-per-shard) |
| Server id | [`cas_server_root_id`](/antalya/cas/configuration#settings-identity) | `{replica}`; never change it |
| Hash of the blobs | [`cas_blob_hash`](/antalya/cas/configuration#choosing-blob-hash) | `cityhash128` if you trust everyone who inserts data; `sha256` if users who do not trust each other insert. The first server sets it when it creates the pool |
| GC partitions | [`cas_gc_shards`](/antalya/cas/configuration#settings-identity) | Keep the default `1`. The pool stores the value at creation and ignores a later change |
| Connection reuse | `http_keep_alive_timeout`, `http_keep_alive_max_requests` | `30` and `10000`: [why](/antalya/cas/configuration#recommended-keep-alive-settings) |
| Scratch space | [`cas_scratch_path`](/antalya/cas/configuration#settings-uploads) | A filesystem that holds the peak, as [above](#scratch) |
| Size of `Compact` parts | `min_bytes_for_wide_part` (table) | `157286400`, as [below](#compact-parts) |
| Merges on replicas | `execute_merges_on_single_replica_time_threshold` (table) | Above your usual merge time |

### Keep small parts Compact {#compact-parts}

**Keep parts below 150 MiB `Compact`.** A `Compact` part typically makes one blob, `data.bin`. A `Wide` part makes several per column, so it costs more requests.

```sql
ALTER TABLE <table> MODIFY SETTING min_bytes_for_wide_part = 157286400;
```

The small metadata files of a `Compact` part (`data.cmrk4`, `primary.cidx`, `columns.txt`, `checksums.txt`) go inside the manifest while each is at most 1 MiB. An uncompressed `primary.idx` and version-3 marks (`data.mrk3`, `data.cmrk3`) stay separate blobs. When the small files of one part total more than 16 MiB, the largest become blobs too.

- A part is `Compact` when its uncompressed size is below the limit. `min_rows_for_wide_part` and `min_level_for_wide_part` also decide. An insert uses the size of its input block, a merge an estimate from its inputs.
- Existing parts keep their format. A later merge uses the new limit.
- After the change, check `part_type` of new parts in `system.parts`.

## Example: three shards, two replicas {#example}

Six servers. Each shard has its own pool, and the replicas of a shard share it. The files follow [two servers, one bucket](/antalya/cas/two-servers). Only the shard and replica values differ. Replace the upper-case words.

`macros.xml` on each server. Only these two values differ:

| Server | `shard` | `replica` |
|---|---|---|
| server-1-1 | `01` | `server-1-1` |
| server-1-2 | `01` | `server-1-2` |
| server-2-1 | `02` | `server-2-1` |
| server-2-2 | `02` | `server-2-2` |
| server-3-1 | `03` | `server-3-1` |
| server-3-2 | `03` | `server-3-2` |

```xml
<clickhouse>
    <macros>
        <shard>01</shard> <!-- differs: the shard of this server -->
        <replica>server-1-1</replica> <!-- differs: unique per server -->
    </macros>
</clickhouse>
```

`zookeeper.xml` and `storage.xml` are the same on all six servers:

```xml
<clickhouse>
    <zookeeper>
        <node>
            <host>KEEPER_HOST</host> <!-- change: your Keeper host -->
            <port>KEEPER_PORT</port> <!-- change: your Keeper port -->
        </node>
    </zookeeper>
</clickhouse>
```

```xml
<clickhouse>
    <storage_configuration>
        <disks>
            <cas>
                <type>object_storage</type>
                <object_storage_type>s3</object_storage_type>
                <metadata_type>cas</metadata_type>
                <cas_server_root_id>{replica}</cas_server_root_id> <!-- the server id: unique per server -->
                <endpoint>https://BUCKET.s3.amazonaws.com/POOL_PREFIX/{shard}/</endpoint> <!-- change: BUCKET and POOL_PREFIX -->
                <access_key_id>ACCESS_KEY_ID</access_key_id> <!-- change -->
                <secret_access_key>SECRET_ACCESS_KEY</secret_access_key> <!-- change -->
                <http_keep_alive_timeout>30</http_keep_alive_timeout>
                <http_keep_alive_max_requests>10000</http_keep_alive_max_requests>
            </cas>
        </disks>
        <policies>
            <hot_cold>
                <volumes>
                    <hot>
                        <disk>default</disk>
                    </hot>
                    <cold>
                        <disk>cas</disk>
                    </cold>
                </volumes>
            </hot_cold>
        </policies>
    </storage_configuration>
</clickhouse>
```

Create the table on every server:

```sql
CREATE TABLE events (event_date Date, event_id UInt64, payload String)
ENGINE = ReplicatedMergeTree('/clickhouse/tables/{shard}/events', '{replica}')
ORDER BY event_id
TTL event_date + INTERVAL 7 DAY TO VOLUME 'cold'
SETTINGS storage_policy = 'hot_cold';
```

Check on every server, as in [two servers](/antalya/cas/two-servers#start):

```sql
SELECT disk_name, server_root_id, pool_id, state FROM system.cas_disks;
```

Each server shows one row for its disk with `state` `Live`. The two replicas of a shard show the same `pool_id` and different `server_root_id` values. Different shards show different `pool_id` values. A shard whose replicas show different ids has a typo in the `endpoint` or a different `shard` macro: see [common mistakes](/antalya/cas/two-servers#mistakes).

Then add the [merge threshold](#merges) and the [`Compact` limit](#compact-parts) to the table settings, and run the [checks before production](/antalya/cas/two-servers#before-production).

Next: [health checks](/antalya/cas/operations/health). All pages: [overview](/antalya/cas).
