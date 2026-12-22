---
description: 'Add a server or a replica to a CAS pool, replace the hardware of a server, remove a live or a dead server with SYSTEM CAS DROP POOL MEMBER, bring a removed server id back, and read the errors of these steps.'
sidebar_label: 'Add and remove servers'
sidebar_position: 6
slug: /antalya/cas/operations/servers
title: 'CAS Operations: Add and Remove Servers'
doc_type: 'guide'
---

# Add and remove servers {#servers}

This page covers the life of a [pool member](/antalya/cas/how-it-works#glossary): add a server, replace its hardware, remove it, bring its id back. The pool knows a server by two things: its server id (`cas_server_root_id`) and the `uuid` file in its data directory.

| I want to | Go to |
|---|---|
| Add a server, or a replica of a table | [Add a server](#add-server), [add a replica](#add-replica) |
| Move a server to new hardware, keep its id | [Replace the hardware](#replace-hardware) |
| Start a server under another id | [Start under a new server id](#new-id) |
| Remove a server that is stopped or alive | [Checks](#remove-checks), then [live server](#remove-alive) |
| Remove a server that died for good | [Checks](#remove-checks), then [dead server](#remove-dead) |
| Start a removed id again | [Bring a removed id back](#rejoin) |
| Repeat a removal that did not finish | [Rerun rule](#rerun-rule) |
| A start or a removal fails | [Errors](#errors) |

## Add a server to a pool {#add-server}

1. Copy `storage.xml` and `zookeeper.xml` from an existing server. The `endpoint` must expand to the same pool prefix: see [two servers, one bucket](/antalya/cas/two-servers#configure).
2. Give the server its own id. If `cas_server_root_id` is `{replica}`, set a new value in `macros.xml`:

   ```xml
   <clickhouse>
       <macros>
           <shard>01</shard>
           <replica>server-2</replica> <!-- change: unique per server -->
       </macros>
   </clickhouse>
   ```

3. Start the server. Its id is fixed from this first start: never change it, never give one id to two servers.
4. Check that it joined. `pool_id` and the expanded `endpoint` must equal those of the other servers (a copy of a pool has the same `pool_id`), and both rows must be `Live`:

   ```sql
   SELECT disk_name, server_root_id, pool_id, state FROM system.cas_disks;
   SELECT server_root_id, is_local, state FROM system.cas_pool_members ORDER BY server_root_id;
   ```

   ```text
      ┌─disk_name─┬─server_root_id─┬─pool_id──────────────────────────┬─state─┐
   1. │ cas       │ server-2       │ d84c94df5aea8a56d6816cb44c8cd98e │ Live  │
      └───────────┴────────────────┴──────────────────────────────────┴───────┘
      ┌─server_root_id─┬─is_local─┬─state─┐
   1. │ server-1       │        0 │ Live  │
   2. │ server-2       │        1 │ Live  │
      └────────────────┴──────────┴───────┘
   ```

A different `pool_id` means another pool, usually a new, empty one at a wrong prefix. Stop the server before it takes writes and fix the `endpoint`. If it took writes: [different `pool_id`](/antalya/cas/operations/troubleshooting#pool-id-differs).

## Add a replica of a table {#add-replica}

Create the table on the new server with the same Keeper path and its own replica name:

```sql
CREATE TABLE events (event_date Date, event_id UInt64, payload String)
ENGINE = ReplicatedMergeTree('/clickhouse/tables/{shard}/events', '{replica}')
ORDER BY event_id
TTL event_date + INTERVAL 7 DAY TO VOLUME 'cold'
SETTINGS storage_policy = 'hot_cold';
```

A part that is on the `CAS` disk of the source normally arrives by [relink fetch](/antalya/cas/how-it-works#replica-fetch): the manifest moves, no blob bytes move. A part on the hot volume of the source moves as bytes, as on any disk. To see which one happened, run on the new server:

```sql
SYSTEM SYNC REPLICA events;
SELECT sumIf(value, event = 'CASBlobsWrittenBytes') AS uploaded_bytes, sumIf(value, event = 'CASBlobsReusedBytes') AS reused_bytes FROM system.events WHERE event LIKE 'CASBlobs%';
```

```text
   ┌─uploaded_bytes─┬─reused_bytes─┐
1. │              0 │     20484660 │
   └────────────────┴──────────────┘
```

`uploaded_bytes = 0` and the part size in `reused_bytes` mean no blob was uploaded: a relink, or a byte fetch that found every blob in the pool. The debug log line `Relink of part ... finished (no bytes transferred)` confirms a relink. `system.parts` shows the part on `cas`.

## Replace the hardware of a server {#replace-hardware}

To keep the id, the new machine must carry the `uuid` file of the old one. The pool refuses any other server under that id.

1. Stop the old server. After a hard kill, the new server waits for the old lease to end: see [restart wait](/antalya/cas/operations/health#restart-wait).
2. Copy the whole data directory (`/var/lib/clickhouse`) and the path of every local disk of the storage policy. They hold the `uuid` file, the table definitions and the hot-volume parts. The `CAS` disk holds only the cold parts. **If you copy only `uuid` and the table metadata, the hot parts are lost, except those that another replica has.**
3. Keep `cas_server_root_id` and `endpoint`. Start the new server. Never run old and new together.
4. Check that the row of the id in `system.cas_pool_members` is `Live` with the old `server_uuid`.

A machine without the file fails at start:

```text
CORRUPTED_DATA: CAS server-root 'server-2' is owned by a different server (owner server_uuid=ba85e04e..., ours=c7e55ccd...) — refusing to claim. ...
```

Restore the file and start again. If the file is lost for good: [start under a new server id](#new-id).

## Start under a new server id {#new-id}

**A server with a new `cas_server_root_id` starts empty. Its cold parts stay under the old id, and its tables do not see them.** Before you change the id:

1. Make sure that another replica or a backup holds every cold part of the old id. A replicated table can have parts that no other replica has fetched: do [check 3](#remove-checks).
2. If the old id may hold the only copy of a part, do not change the id and do not remove the old one. Restore the `uuid` file, or contact your support channel.

Then start under the new id: the server joins as a new member. When its tables are complete, [remove the old id](#remove).

**Pool of one member:** start under the new id before the removal. Only a running `GC` leader fences a hard-killed old id.

## Remove a server {#remove}

**`SYSTEM CAS DROP POOL MEMBER` cannot be undone.** It drops every table of a member in the pool and deletes its loose objects under `roots/<id>/`. The `owner`, `epoch` and `mount` objects of the member under `gc/server-roots/<id>/` stay, so writer epochs are never reused if the id returns.

### Before you start {#remove-checks}

1. **The id is the one you mean.** Read its row in `system.cas_pool_members`: `hostname`, `server_uuid`, `writer_epoch`, `state`. Write down `server_uuid`: the [rerun rule](#rerun-rule) compares it.
2. **The row is `Terminated` or `Fenced`.** `Fenced` does not prove that the server will not return: you must know that. `Expired` is not enough: the statement refuses it. `Live` is refused too. There is no force option. A member with no row: see the note under [dead server](#remove-dead).
3. **No part lives only on this server.** A table with no other replica loses its data. A replicated table loses the parts that no other replica has fetched yet. On each other replica, after writes stop, `SYSTEM SYNC REPLICA <table>` must finish and `system.replication_queue` must hold no `GET_PART` entry. A dead server's unfetched parts are lost by the removal: if its disks survive, [move them to new hardware](#replace-hardware) instead.
4. **No id starts with this id and `/`.** The statement selects objects by the prefix `<server_id>/`, so removing `a` also removes the tables of a member `a/b`. The server refuses such an id at start, but a pool can still hold one: see [id with `/`](#id-with-slash). `system.cas_pool_members` lists only members with a mount lease object, so an empty answer proves nothing. If such ids may exist, do not remove the id: contact your support channel.
5. **Run it once, on one live member of the same pool. Never use `ON CLUSTER`.** Each host would run the statement against its own disk of that name, and a host that was down would run it when it returns.
6. **You hold the privilege** `SYSTEM CAS DROP POOL MEMBER`, and the disk is not read-only.

### The server is alive {#remove-alive}

**Read all [checks](#remove-checks) first. The removal drops the member's tables for good.** Do check 3 while the server runs, and check 2 after it stopped.

1. Stop clients that write to it.
2. On each other replica, run `SYSTEM SYNC REPLICA <table>` for every replicated table, and read check 3 again. The replicas fetch from this server, so do it before you stop it.
3. Stop the server cleanly. Its row on another server turns `Terminated`:

   ```sql
   SELECT server_root_id, state, is_retirement_verified FROM system.cas_pool_members ORDER BY server_root_id;
   ```

   ```text
      ┌─server_root_id─┬─state──────┬─is_retirement_verified─┐
   1. │ server-1       │ Live       │                      0 │
   2. │ server-2       │ Terminated │                      0 │
      └────────────────┴────────────┴────────────────────────┘
   ```

4. [Run the removal](#run-removal).

### The server is dead and will not return {#remove-dead}

**Do the [checks](#remove-checks) first. The removal drops the member's tables for good.**

A hard-killed member stays `Live`, then usually turns `Expired`, until the `GC` leader fences it. A fence can come before `Expired`. A fenced server can never write again under its old lease.

1. Make sure the machine is down.
2. Wait until the row of the id is `Fenced`. With the defaults, `Expired` shows after about a minute and `Fenced` after about two. The leader checks only at the start of a `GC` round, so long rounds make the wait longer. The arithmetic is in [lease timing](/antalya/cas/configuration#mount-lease-costs).

   ```sql
   SELECT server_root_id, state FROM system.cas_pool_members ORDER BY server_root_id;
   ```

3. Optional, to speed it up. **First check that nobody stopped `GC` on purpose** ([`GC` does not run](/antalya/cas/operations/health#gc-not-running)): a manual run bypasses a stop. Then, on the leader (`is_leader = 1` in `system.cas_gc`), run `SYSTEM CAS GC RUN 'cas'`. The run that fences must come 52 s or more after the first run that read the last renewal of the dead server. Two runs back to back do not fence.
4. [Run the removal](#run-removal).

The statement also claims a member whose mount lease object (`mount`) is absent while its `owner` and `epoch` exist. Such a member has no row in `system.cas_pool_members` and looks dead. Confirm that no server runs under the id. Never delete a mount lease object to make the statement work.

**The pool's only member died.** No live member can run the statement or fence its mount lease. The offline tool [`cas-drop-member`](/antalya/cas/reference/tools#cas-drop-member) does not work on local object storage: the read-only local disk it needs refuses its writes. It does not fence either: after a hard kill it refuses with `pool member is alive or contended`, and keeps refusing, because the member stays `Expired`. Make it `Terminated` first:

1. Start the server once more. It waits about a minute: [restart wait](/antalya/cas/operations/health#restart-wait).
2. Stop it cleanly (`SIGTERM`). The member becomes `Terminated`.
3. Run `cas-drop-member` from a host with access to the bucket.

The same checks and the same [rerun rule](#rerun-rule) apply. The tool exits `0` also with `status=RetirementUnverified`: require `status=Ok`. If the server cannot start at all, the tool cannot remove the member: no tool fences the mount lease of a one-member pool. [File a bug](/antalya/cas/operations/debugging#filing-a-bug).

### Run the removal {#run-removal}

**Irreversible. Do the [checks](#remove-checks) first.**

1. On another live member, run the statement. Both arguments are quoted strings. Syntax and output columns: [`SYSTEM CAS DROP POOL MEMBER`](/antalya/cas/reference/statements#sql-drop-pool-member). Start `clickhouse-client` with `--format Vertical` to see the column names.

   ```sql
   SYSTEM CAS DROP POOL MEMBER '<dead server id>' FROM DISK 'cas'; -- change: the id, the disk
   ```

   ```text
   disk_name:                  cas
   server_root_id:             server-2
   status:                     Ok
   warnings:                   []
   namespaces_removed:         2
   namespaces_already_removed: 0
   namespaces_pending_gc:      2
   refs_removed:               2
   precommits_removed:         0
   manifests_deleted:          0
   staging_objects_deleted:    0
   mount_objects_deleted:      0
   ```

2. Read `status` and `warnings`. `Ok` means the retirement is verified. An exception can stop the run after part of the work: then there is no row. On an exception, `RetirementUnverified` or any warning, follow the [rerun rule](#rerun-rule).
3. Skip this step if the server lives on under a new server id with the same replica names. For each replicated table, remove the member's replica from Keeper, from a live replica. Otherwise Keeper keeps the dead replica and its queue ([`SYSTEM DROP REPLICA`](/sql-reference/statements/system#drop-replica)). Use the replica name of the table: the second argument of its engine, usually the `{replica}` macro of the removed server. Keeper lists the names under `<zookeeper_path>/replicas` (`zookeeper_path` is in `system.replicas`):

   ```sql
   SYSTEM DROP REPLICA '<replica name>' FROM TABLE events; -- change: the replica name, the table
   ```

### Check the result {#after-removal}

1. The row of the id is `Retired` with `is_retirement_verified = 1`:

   ```text
      ┌─server_root_id─┬─state───┬─is_retirement_verified─┐
   1. │ server-1       │ Live    │                      0 │
   2. │ server-2       │ Retired │                      1 │
      └────────────────┴─────────┴────────────────────────┘
   ```

2. On the `GC` leader, `namespaces_removing` in `system.cas_gc` falls to `0` within a few rounds. Rows counted in `namespaces_pending_gc` need no rerun. A row that stays for many rounds is stuck: see [troubleshooting](/antalya/cas/operations/troubleshooting).
3. Space returns later, see below.

### What happens to the data {#removal-data}

| What | When it goes |
|---|---|
| Refs, precommits, leftover manifests, staging objects and the loose objects under `roots/<id>/` (`mount_objects_deleted`) of the member | In the statement |
| Its `Creating` catalog rows | In the statement |
| The other catalog rows of its tables | `GC` deletes them in the next rounds |
| Blobs no other part uses | `GC` deletes them in later rounds. Expect a few rounds with the 60 s default |
| Blobs that other servers or tables use | They stay. Removing a replica of a replicated table frees no blobs |
| `owner`, `epoch`, `mount` under `gc/server-roots/<id>/` | They stay |

When space returns: [capacity](/antalya/cas/operations/capacity#space-returns).

### Rerun rule {#rerun-rule}

**A rerun deletes everything under the id, also what a server wrote there after the last run.** So `Retired` alone does not allow a rerun: the store can apply the removal's owner write late, after a server started with the id.

A run with `status` `Ok` and empty `warnings` is finished: skip this section. In every other case:

1. Keep the id stopped, and make sure that no other removal of it runs.
2. On the server that ran the removal, read the `writer_epoch` of the last run and the row of the id:

   ```sql
   SYSTEM FLUSH LOGS;
   SELECT event_time, writer_epoch FROM system.cas_log WHERE event_type = 'PoolMemberRemoveStart' AND disk_name = 'cas' AND server_root_id = '<id>' ORDER BY event_time DESC LIMIT 1;
   SELECT state, is_retirement_verified, server_uuid, writer_epoch FROM system.cas_pool_members WHERE disk_name = 'cas' AND server_root_id = '<id>';
   ```

3. Take the first row that matches. The removal raises `writer_epoch` too, so only the two values of step 2 count.

| You see | Do |
|---|---|
| `Retired`, `is_retirement_verified = 1` | Finished. No rerun needed. One exception: an object under `roots/<id>/` that appeared later, see [errors](#errors) |
| `Live` or `Expired` | A server or a removal holds the id. Do not rerun. If it was a killed removal, wait for `Fenced` and start again at step 2 |
| The two `writer_epoch` values differ, `server_uuid` is not the one from check 1, or the state is `Retired` and there is no `PoolMemberRemoveStart` row | A server may have used the id: a rerun would delete its data. Do not rerun. Keep the id stopped. Save the `warnings`, the server log, both results and the object `gc/server-roots/<id>/owner`, and contact your support channel |
| `Retired`, `is_retirement_verified = 0` | No server used the id after the last run. Rerun to resume |
| `Terminated` or `Fenced` | The id is not retired. The next run is a new removal: do the [checks](#remove-checks) first |

- Do steps 1 to 3 again before each further rerun.
- A statement refused with `pool member is alive or contended` removed nothing. This rule does not apply to it.
- `cas-drop-member` writes no `PoolMemberRemoveStart` row. Rerun it only if you know that no server started with the id after the last run. If you do not know, contact your support channel.

## Bring a removed id back {#rejoin}

A server rejoins at its next start, with the same or a new `uuid`, as an **empty** member. It rejoins only when:

- the last removal ended with `status = 'Ok'`: `Retired` with `is_retirement_verified = 1`;
- `GC` has removed the old catalog rows and manifests. Wait for rounds, or run `SYSTEM CAS GC RUN 'cas'` on the leader (check first that nobody stopped `GC` on purpose). It can take several rounds.

Steps:

1. Decide that an empty rejoin is wanted. All `CAS` data of the member is gone. Parts on its local volumes stay and load again.
2. Start the server. A refused start names the cause: see [errors](#errors).
3. The table definitions attach with no `CAS` data. A table with no other replica keeps only its parts on local volumes. A replicated table whose replica you dropped from Keeper is read only (`is_readonly = 1` in `system.replicas`). Register it again:

   ```sql
   SYSTEM RESTORE REPLICA events;
   SYSTEM SYNC REPLICA events;
   SELECT table, is_readonly, queue_size FROM system.replicas;
   ```

   ```text
      ┌─table──┬─is_readonly─┬─queue_size─┐
   1. │ events │           0 │          0 │
      └────────┴─────────────┴────────────┘
   ```

The replica fetches its parts again. Parts that are on `CAS` at the source normally relink.

## Fix a server id that contains `/` {#id-with-slash}

A `cas_server_root_id` that contains `/`, also through a macro, stops the disk. **The cold parts of the old id do not move to the new one: read [start under a new server id](#new-id) first.** Then use an id without `/`, for example `shard-01-replica-a` for `shard-01/replica-a`, and restart. The objects of the old id stay in the pool and keep their blobs. Neither the statement nor `cas-drop-member` accepts an id with `/`, so neither can reclaim them. Never remove a member whose id is the part before the `/` of such an id: the removal deletes the old id's data too.

## Errors {#errors}

Match by the text. More rows and codes: [error messages](/antalya/cas/reference/errors#identity-and-members).

| Message contains | Code | When | Do |
|---|---|---|---|
| `pool member is alive or contended` | `ABORTED` | The statement; the lease is not terminal | Wait for `Terminated` or `Fenced`: [dead server](#remove-dead) |
| `server_root_id '<id>' contains '/'` | `BAD_ARGUMENTS` | Start, or the statement | [Id with `/`](#id-with-slash) |
| `is owned by a different server` | `CORRUPTED_DATA` | Start | Restore the `uuid` file: [replace the hardware](#replace-hardware). If it is lost: [new server id](#new-id) |
| `has no owner anchor but its data subtree is non-empty` | `CORRUPTED_DATA` | Start | A restored `uuid` file does not help. [Start under a new server id](#new-id) |
| `is retired but data of its previous life remains: catalog rows` or `: manifests` | `ABORTED` | Start after a removal | Run `SYSTEM CAS GC RUN 'cas'` on the leader, then restart. It can take several rounds |
| `is retired but data of its previous life remains: an object under roots/<id>/ appeared after the drain` | `ABORTED` | Start after a removal | Do not delete the object by hand, although the message says so. Check that the row of the id is still `Retired` with `is_retirement_verified = 1`. Then run `SYSTEM CAS DROP POOL MEMBER` for the id again on another member: it deletes what is under `roots/<id>/`. Then restart |
| `the decommission is not finished` | `CORRUPTED_DATA` | Start | Finish the removal under the [rerun rule](#rerun-rule), then restart |
| `is retired and its mount slot is held` | `ABORTED` | Start | A removal still runs, or `GC` has not fenced its lease. Restart later |
| `kept changing during 4 rejoin attempts` | `ABORTED` | Start | Another start or removal rewrote the owner. Restart |
| `has no server uuid, so it does not rejoin it` | `CORRUPTED_DATA` | A process that is not a server start, so it has no server UUID. A server without a `uuid` file creates a new one | Start the id from a server, or use a new id |
| `is retired but its epoch object is missing`, `... its mount object is missing` | `CORRUPTED_DATA` | Start | The id cannot rejoin. [Start under a new server id](#new-id) |
| `was decommissioned while this process was fenced` | Log only | A process that was paused during a removal of its id | The disk is `IdentityLost` in `system.cas_disks` and writes nothing more. A restart rejoins it empty, and only if the removal finished and left no old data: [bring a removed id back](#rejoin) |

Next: [health checks](/antalya/cas/operations/health). All pages: [overview](/antalya/cas).
