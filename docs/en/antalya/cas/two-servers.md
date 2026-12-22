---
description: 'Build a two-replica cluster with a local hot tier and a CAS cold tier on one S3 bucket: full configs of both servers, a replicated table with a TTL move, and a check that the replicas share the data.'
sidebar_label: 'Two servers, one bucket'
sidebar_position: 5
slug: /antalya/cas/two-servers
title: 'CAS: Two Servers, One Bucket'
doc_type: 'guide'
---

# Two servers, one bucket {#two-servers}

This page builds the supported `CAS` layout: one shard with two replicas, a local disk as the hot tier, and a `CAS` disk on S3 as the cold tier. The replicas keep one copy of the cold data in the bucket, not two. The output below comes from a real run.

## What you build and what you need {#overview}

```text
   server-1 (replica)            server-2 (replica)
   hot:  local disk              hot:  local disk
   cold: CAS disk ──┐       ┌──  cold: CAS disk
                    ▼       ▼
          pool prefix  .../cas/01/   (one pool)
   both servers ──── Keeper ──── replication log
```

- Both servers use one storage policy `hot_cold`: volume `hot` is the local disk, volume `cold` is the `CAS` disk.
- Both `CAS` disks use the same pool prefix. The objects under it are the *pool*, and each server is a *pool member* ([glossary](/antalya/cas/how-it-works#glossary)).
- A `ReplicatedMergeTree` table moves old parts to `cold` by TTL.
- Each replica moves its own copy, and the bucket keeps one blob per file.

You need:

- A bucket that meets the [bucket requirements](/antalya/cas/bucket-requirements#checklist), and an access key with the [rights](/antalya/cas/bucket-requirements#rights) on one path of it.
- A Keeper (or ZooKeeper) for `ReplicatedMergeTree`. `CAS` itself keeps nothing in Keeper.
- Two servers that run an Altinity Antalya build, and can reach the bucket and the Keeper.
- Each server must reach the other on port `9009` (`interserver_http_port`). The default config listens only on loopback: set `interserver_listen_host`. If the other server cannot resolve the host name, set `interserver_http_host` too.

## One server only {#one-server}

This layout uses plain `MergeTree`. It is possible, but [not generally available](/antalya/cas#what-it-is-for): a failed `INSERT` can take effect later. The same steps work on one server with S3:

- Use `storage.xml` from [configure both servers](#configure) with two changes: `<cas_server_root_id>server-1</cas_server_root_id>` and an `endpoint` without `{shard}`, for example `https://BUCKET.s3.amazonaws.com/POOL_PREFIX/`. Skip `macros.xml` and `zookeeper.xml`.
- Create the table with `ENGINE = MergeTree` and the same `ORDER BY`, `TTL` and `SETTINGS`. Skip the steps on server 2.
- The bucket check in [check that the replicas share the blobs](#verify) shows the objects of this one server.

## Configure both servers {#configure}

Put three files in `/etc/clickhouse-server/config.d/` on each server. Only `macros.xml` differs.

`macros.xml` on server 1:

```xml
<clickhouse>
    <macros>
        <shard>01</shard>
        <replica>server-1</replica> <!-- differs: unique per server -->
    </macros>
</clickhouse>
```

`macros.xml` on server 2:

```xml
<clickhouse>
    <macros>
        <shard>01</shard>
        <replica>server-2</replica> <!-- differs: unique per server -->
    </macros>
</clickhouse>
```

`zookeeper.xml`, the same on both servers:

```xml
<clickhouse>
    <zookeeper>
        <node>
            <host>KEEPER_HOST</host> <!-- change: your Keeper host -->
            <port>2181</port> <!-- change: your Keeper port -->
        </node>
    </zookeeper>
</clickhouse>
```

`storage.xml`, the same on both servers:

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
                <move_factor>0</move_factor> <!-- a full hot disk moves no part before its TTL -->
            </hot_cold>
        </policies>
    </storage_configuration>
</clickhouse>
```

What must match and what must differ:

| Item | Rule |
|---|---|
| `endpoint` after macro expansion | The same on every replica of the shard. It is the pool prefix. On AWS S3 it looks like `https://<bucket>.s3.amazonaws.com/<prefix>/{shard}/`. On a store with path-style addresses: `http://<host>:<port>/<bucket>/<prefix>/{shard}/`. |
| `{shard}` in `endpoint` | One pool per shard. A second shard has `<shard>02</shard>` and so a second pool. |
| `cas_server_root_id` | The server id. Unique per server and never changed after the first start. `{replica}` expands as in `endpoint`, so each server needs its own `replica` macro. A literal value works too. |
| Policy and volume names | The same on every server: the table refers to them by name. |
| Access key | Rights on this path only. No other tool writes or deletes there. |
| Prefix length | At most 668 bytes after macro expansion. The first start on a new prefix checks it and fails with `pool prefix of <n> bytes leaves no room for blob intent keys; the limit is 668`. |
| Spelling of keys | Set each key once. A key set both without and with the `cas_` prefix stops the disk. |

The two `http_keep_alive_*` keys stay as shown. Without them, `CAS` opens new connections too often under load.

## Start the servers and check the pool {#start}

Restart both servers. A change of a `CAS` disk setting needs a restart; `SYSTEM RELOAD CONFIG` does not apply it.

```bash
sudo systemctl restart clickhouse-server
```

Without `systemd`, stop the server and start it as the user that owns the data directory:

```bash
sudo -u clickhouse clickhouse-server --config-file=/etc/clickhouse-server/config.xml --daemon
```

On each server, check the disk. Both servers must show the same `pool_id`. The expected output follows the query:

```sql
SELECT disk_name, server_root_id, pool_id, state FROM system.cas_disks;
```

```text
-- on server 1
   ┌─disk_name─┬─server_root_id─┬─pool_id──────────────────────────┬─state─┐
1. │ cas       │ server-1       │ 572e03d3d76a59d664aaf06de3a4b89b │ Live  │
   └───────────┴────────────────┴──────────────────────────────────┴───────┘
-- on server 2
   ┌─disk_name─┬─server_root_id─┬─pool_id──────────────────────────┬─state─┐
1. │ cas       │ server-2       │ 572e03d3d76a59d664aaf06de3a4b89b │ Live  │
   └───────────┴────────────────┴──────────────────────────────────┴───────┘
```

Check that the pool sees both members, and that the policy has both volumes. Run this on server 1; on server 2 the `is_local` values swap.

```sql
SELECT server_root_id, is_local, state FROM system.cas_pool_members ORDER BY server_root_id;
SELECT policy_name, volume_name, disks FROM system.storage_policies WHERE policy_name = 'hot_cold';
```

```text
-- on server 1
   ┌─server_root_id─┬─is_local─┬─state─┐
1. │ server-1       │        1 │ Live  │
2. │ server-2       │        0 │ Live  │
   └────────────────┴──────────┴───────┘
   ┌─policy_name─┬─volume_name─┬─disks───────┐
1. │ hot_cold    │ hot         │ ['default'] │
2. │ hot_cold    │ cold        │ ['cas']     │
   └─────────────┴─────────────┴─────────────┘
```

Both rows `Live`, with an equal `pool_id` and the same expanded `endpoint`, mean the servers share one pool. A copy of a pool has the same `pool_id`, so compare the `endpoint` too. A different `pool_id` means another pool: see [common mistakes](#mistakes).

## Create a replicated table with a TTL move {#table}

Run this on both servers. The `{shard}` and `{replica}` macros fill the Keeper path and the replica name.

```sql
CREATE TABLE events (event_date Date, event_id UInt64, payload String)
ENGINE = ReplicatedMergeTree('/clickhouse/tables/{shard}/events', '{replica}')
ORDER BY event_id
TTL event_date + INTERVAL 7 DAY TO VOLUME 'cold'
SETTINGS storage_policy = 'hot_cold';
```

On server 1, insert:

```sql
INSERT INTO events SELECT today(), number, randomPrintableASCII(200) FROM numbers(100000);
```

On server 2, wait for the replica to catch up, then count:

```sql
SYSTEM SYNC REPLICA events;
SELECT count() FROM events;
```

```text
   ┌─count()─┐
1. │  100000 │
   └─────────┘
```

Fresh rows stay on the hot volume of both replicas. Run on both servers:

```sql
SELECT name, disk_name, rows, formatReadableSize(bytes_on_disk) AS size
FROM system.parts WHERE database = currentDatabase() AND table = 'events' AND active;
```

```text
   ┌─name──────┬─disk_name─┬───rows─┬─size──────┐
1. │ all_0_0_0 │ default   │ 100000 │ 19.54 MiB │
   └───────────┴───────────┴────────┴───────────┘
```

## Move the data to the cold tier {#move}

TTL moves a part by itself once all its rows are older than 7 days. Each replica moves its own copy in the background. **A part whose rows are all older than the TTL goes to `cold` at insert.** Insert today's date, as above, to see the move.

To move now, run the statement on each replica, one after the other. A move is not replicated: a replica you skip keeps the part on `hot`. `tuple()` names the single partition of a table without `PARTITION BY`.

**Run it on server 1 first, then on server 2.** The numbers in the next section assume that order.

```sql
ALTER TABLE events MOVE PARTITION tuple() TO VOLUME 'cold';
```

1. Server 1: run it, then run the `system.parts` query above until the part is on `cas`.
2. Server 2: run it.

Run the `system.parts` query again on both servers. The part is on `cas` on both.

```text
   ┌─name──────┬─disk_name─┬───rows─┬─size──────┐
1. │ all_0_0_0 │ cas       │ 100000 │ 19.54 MiB │
   └───────────┴───────────┴────────┴───────────┘
```

## Check that the replicas share the blobs {#verify}

Equal row counts prove nothing here. On a fresh pool with no other load, two numbers prove it: what each server uploaded, and what the bucket holds. The event counters count from the start of the server, for all tables.

```sql
SELECT sumIf(value, event = 'CASBlobsWrittenBytes') AS uploaded_bytes,
       sumIf(value, event = 'CASBlobsReusedBytes') AS reused_bytes
FROM system.events WHERE event LIKE 'CASBlobs%';
```

```text
-- on server 1, which moved first
   ┌─uploaded_bytes─┬─reused_bytes─┐
1. │       20484660 │            0 │
   └────────────────┴──────────────┘
-- on server 2
   ┌─uploaded_bytes─┬─reused_bytes─┐
1. │              0 │     20484660 │
   └────────────────┴──────────────┘
```

Server 2 uploaded nothing: it found every blob in the pool and used it. Now count what the pool holds. **The next query puts the pool credential into the query text. Run it once, as an administrator.** Users must not hold the pool credential: see [rights](/antalya/cas/bucket-requirements#rights).

```sql
SELECT count() AS objects, formatReadableSize(sum(_size)) AS size
FROM s3('https://BUCKET.s3.amazonaws.com/POOL_PREFIX/01/blobs/**', 'ACCESS_KEY_ID', 'SECRET_ACCESS_KEY', 'RawBLOB'); -- change: URL, key, secret
```

```text
   ┌─objects─┬─size──────┐
1. │       8 │ 19.54 MiB │
   └─────────┴───────────┘
```

The bucket holds 19.54 MiB for two replicas that each report 19.54 MiB. Without sharing it would hold about 39 MiB. The URL is `<endpoint>blobs/**` with the macros expanded. The query counts every blob of the pool, also unused ones.

## Before production {#before-production}

- Check the bucket against the [requirements](/antalya/cas/bucket-requirements#checklist), including the lifecycle rule for incomplete uploads.
- Run the [daily health checks](/antalya/cas/operations/health) and set up [monitoring and alerts](/antalya/cas/operations/monitoring).
- Plan [backup and restore](/antalya/cas/operations/backup) before the first real data.
- Learn how to [add and remove servers](/antalya/cas/operations/servers). A server that never returns keeps its tables in the pool until you remove it.
- Size the bucket and the request budget with [capacity and cost](/antalya/cas/operations/capacity).
- Read [upgrade](/antalya/cas/operations/upgrade) before you upgrade a server.
- Keep the `uuid` file of each server (`/var/lib/clickhouse/uuid`) across restarts and rebuilds. A server without it cannot reuse its server id.
- Read [how CAS works](/antalya/cas/how-it-works) for the lease, garbage collection and what a restart does.

## Common mistakes {#mistakes}

| Symptom | Cause | Fix |
|---|---|---|
| `CREATE TABLE` fails with `All connection tries failed while connecting to ZooKeeper` (`KEEPER_EXCEPTION`) | The Keeper does not answer on the host and port of `zookeeper.xml`. A Keeper in a container may listen on its loopback only. | Fix the host or port. Check from the server host. |
| The server does not start: `No macro 'replica' in config while processing substitutions in '{replica}'` (`NO_ELEMENTS_IN_CONFIG`) | `macros.xml` has no `replica` macro, and `cas_server_root_id` uses it. | Define the macro, or write a literal server id. |
| The server does not start: `CAS server-root 'server-1' is owned by a different server ... refusing to claim` (`CORRUPTED_DATA`) | Two servers have the same server id, or this server lost its `uuid` file. | Give each server its own `replica` macro. After a lost `uuid` file, restore the file. A new `cas_server_root_id` starts empty, and the cold parts stay under the old id: read [start under a new server id](/antalya/cas/operations/servers#new-id) first. |
| The server starts, but `pool_id` differs between the servers | A typo in the prefix, or a different `{shard}` value. The server opened another pool, usually a new, empty one. | Stop writes and [save the parts under the wrong prefix](/antalya/cas/operations/troubleshooting#pool-id-differs) before you change the `endpoint` or restart. |
| Tables look empty or parts are broken after `endpoint` changed on an existing disk | A new `endpoint` opens another pool. It does not hold the old parts, and they do not move. | Stop writes and [save the parts under the wrong prefix](/antalya/cas/operations/troubleshooting#pool-id-differs). If every replica has the wrong `endpoint`, copy out the rows of all parts on the `CAS` disk. Then restore the old `endpoint` and restart. To use another pool, create a new disk, policy and table. |
| The server does not start: `both <key> and cas_<key> are set; remove the unprefixed one` (`BAD_ARGUMENTS`) | One key is set in both spellings. | Keep one spelling. |
| The table is read only: `No metadata in ZooKeeper for /clickhouse/tables/02/events` | The `shard` macro of this server is wrong, so its Keeper path and its pool prefix are wrong too. | First [save the parts under the wrong prefix](/antalya/cas/operations/troubleshooting#pool-id-differs). Then set the same `shard` value on both replicas and restart. |
| ``Unknown storage policy `hot_cold` `` (`UNKNOWN_POLICY`) on `CREATE TABLE` | The policy is missing on this server, or its file was not loaded. | Put `storage.xml` on every server and restart. |
| `ALTER TABLE ... MOVE` fails with ``No such volume `x` in storage policy `hot_cold` `` (`UNKNOWN_VOLUME`), or `CREATE TABLE` fails with ``No such volume `x` for given storage policy`` (`BAD_TTL_EXPRESSION`) | The volume name does not match the policy. | Use the names of `system.storage_policies`. |
| A part is on `cas` on server 1 and on `default` on server 2 | A move runs on one replica only. | Run the `ALTER TABLE ... MOVE` on every replica. |
| `All parts of partition 'all' are already on volume 'cold'` (`UNKNOWN_DISK`) | The move has nothing to do. | None. The check of `system.parts` shows the result. |

Next: [health checks](/antalya/cas/operations/health). All pages: [overview](/antalya/cas).
