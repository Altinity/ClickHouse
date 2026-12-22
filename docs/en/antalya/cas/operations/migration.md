---
description: 'Adding a content-addressed disk to an existing deployment, moving a partition onto it with ALTER TABLE MOVE PARTITION, rolling back, and decommissioning a pool member.'
sidebar_label: 'Migration'
sidebar_position: 6
slug: /antalya/cas/operations/migration
title: 'CAS Operations — Migration'
doc_type: 'guide'
---

# Operations — migration {#migration}

To upgrade a pool written by release 26.6, see [upgrade from 26.6](/antalya/cas/operations/upgrade).

This page walks through moving `MergeTree` data onto a content-addressed (`CAS`) disk from an
existing disk, and the reverse. `metadata_type = cas` is opt-in per disk (see the
[overview](/antalya/cas)), so this is an additive change to a running deployment: the existing
disk and its data are untouched until a partition is moved: by `MOVE PARTITION`, by a move TTL, or
by the free-space rule below.

## Add a CAS disk alongside an existing one {#add-disk}

A storage policy can carry both an ordinary disk and a `CAS` disk as separate volumes. `ALTER TABLE
... MOVE PARTITION ... TO DISK` then moves data between them without an `INSERT`/`DROP` cycle. As on
the [configuration](/antalya/cas/configuration#disk-config) page, the recommended shape layers a
`type=cache` disk over the `CAS` disk, and the policy's volume references the **cached** disk name.
`http_keep_alive_timeout` and `http_keep_alive_max_requests` are set here for the reason explained
under [recommended keep-alive settings](/antalya/cas/configuration#recommended-keep-alive-settings):

```xml
<clickhouse>
    <storage_configuration>
        <disks>
            <local_disk>
                <type>local</type>
                <path>/var/lib/clickhouse/local_disk/</path>
            </local_disk>
            <cas>
                <type>object_storage</type>
                <object_storage_type>s3</object_storage_type>
                <metadata_type>cas</metadata_type>
                <cas_server_root_id>{replica}</cas_server_root_id>
                <endpoint>https://bucket.s3.amazonaws.com/cas/</endpoint>
                <access_key_id>...</access_key_id>
                <secret_access_key>...</secret_access_key>
                <http_keep_alive_timeout>30</http_keep_alive_timeout>
                <http_keep_alive_max_requests>10000</http_keep_alive_max_requests>
            </cas>
            <cas_cache>
                <type>cache</type>
                <disk>cas</disk>
                <path>/var/lib/clickhouse/cas_cache/</path>
                <max_size>10Gi</max_size>
            </cas_cache>
        </disks>
        <policies>
            <tiered>
                <volumes>
                    <hot>
                        <disk>local_disk</disk>
                    </hot>
                    <cas_volume>
                        <disk>cas_cache</disk>
                    </cas_volume>
                </volumes>
                <move_factor>0</move_factor>
            </tiered>
        </policies>
    </storage_configuration>
</clickhouse>
```

A policy with more than one volume defaults to `move_factor` 0.1: when the free space of a disk in a
non-last volume falls below 10 %, `MergeTree` moves parts to the next volume in the background. The
example sets `<move_factor>0</move_factor>` to keep the trial under your control. Check the table's
move TTLs before you widen its policy.

See [configuration](/antalya/cas/configuration) for the full disk-level settings surface and
[bucket requirements](/antalya/cas/bucket-requirements) for what the target bucket needs to
support. A table does not need to be created for the first time on `CAS` to use it — an existing
table just needs its storage policy widened to include a volume backed by a `CAS` disk, which is a
metadata-only change (`ALTER TABLE ... MODIFY SETTING storage_policy = ...`, subject to the usual
constraint that the new policy must still contain every volume and disk of the old one — a storage
policy can only grow, never lose a disk it once had).

## Move a partition onto CAS {#move-partition}

`ALTER TABLE ... MOVE PARTITION ... TO DISK` moves every part of one partition to the named disk in
place — the ordinary `MergeTree` partition-move mechanism, unchanged by `CAS`:

```sql
CREATE TABLE events (event_date Date, event_id UInt64, payload String)
ENGINE = MergeTree ORDER BY event_id PARTITION BY event_date
SETTINGS storage_policy = 'tiered';

INSERT INTO events VALUES ('2026-08-04', 1, 'hello'), ('2026-08-04', 2, 'world');

SELECT name, partition, disk_name FROM system.parts WHERE database = currentDatabase() AND table = 'events' AND active;
```

```text
Row 1:
──────
name:      20260804_1_1_0
partition: 2026-08-04
disk_name: local_disk
```

The partition starts on `local_disk`, the first volume in the policy. Moving it onto `CAS` uploads
each part's files as content-addressed blobs, writes a part manifest, and publishes a ref — the same
write path an `INSERT` directly onto `CAS` takes (see
[what just happened](/antalya/cas/quick-start#what-happened) in the quick start). `TO DISK` names the
disk actually listed in the policy's volume — with a cache layered in front, that is the **cache**
disk's name (`cas_cache`). The raw `CAS` disk's name (`cas`) resolves to the same cache disk:

```sql
ALTER TABLE events MOVE PARTITION '2026-08-04' TO DISK 'cas_cache';

SELECT name, partition, disk_name FROM system.parts WHERE database = currentDatabase() AND table = 'events' AND active;
```

```text
Row 1:
──────
name:      20260804_1_1_0
partition: 2026-08-04
disk_name: cas_cache
```

```sql
SELECT * FROM events ORDER BY event_id;
```

```text
2026-08-04	1	hello
2026-08-04	2	world
```

`system.parts.disk_name` reports the cache disk's name, not the underlying `CAS` disk's — this is
the ordinary `type=cache` disk behavior (the same happens layering a cache over any other disk type)
and is not `CAS`-specific. `system.filesystem_cache` shows the part's files populated into the
`cas_cache` cache on this read-through.

## Roll back {#rollback}

The move is symmetric: `MOVE PARTITION ... TO DISK` back onto the original disk name returns the
partition to its previous location, with the data intact throughout:

```sql
ALTER TABLE events MOVE PARTITION '2026-08-04' TO DISK 'local_disk';

SELECT name, partition, disk_name FROM system.parts WHERE database = currentDatabase() AND table = 'events' AND active;
```

```text
Row 1:
──────
name:      20260804_1_1_0
partition: 2026-08-04
disk_name: local_disk
```

Moving a partition off `CAS` does not itself delete the blobs it stops referencing — dropping the
old ref makes them eligible for reclamation by the next
[GC round](/antalya/cas/architecture/garbage-collection), the same as dropping a part.

`UNKNOWN_DISK` with `All parts of partition '<id>' are already on disk '<disk>'` means no part of the
partition is left to move to that disk. Check `disk_name` in `system.parts`. `TO DISK 'cas'` gives
the same message once the partition is on `cas_cache`.

## Removing a pool member {#decommission}

A `CAS` pool can be shared by several servers (see [`server_root_id`](/antalya/cas/architecture/mounts-and-leases#server-root-id)).
Scaling down — removing a server and its data from the pool — is a distinct operation from an ordinary
restart or a temporary outage: it fences the member's current life and reclaims the storage attributable
only to it. The data is gone for good; the `server_root_id` can rejoin later as an empty member
([rejoin](#rejoin)).

`SYSTEM CAS DROP POOL MEMBER` claims the victim's mount slot as an administrative writer (refusing
immediately if the slot is held), tombstones its owner, drops every table namespace the member
owned, drains its debris and marks the retirement verified; the steps are in
[mount, unmount, crash](/antalya/cas/architecture/mounts-and-leases#mount-lifecycle). The member's control
objects (`owner`, `epoch`, `mount`) are kept: the epoch counter keeps epochs from being reused when the
`server_root_id` rejoins. It emits ordinary ref-edge deltas rather than a GC
transition: it does not synchronously reclaim shared blob content, it only makes the now-unreferenced
blobs eligible for an ordinary GC round to reclaim later.

The statement leaves its trace in [`system.cas_log`](/operations/system-tables/cas_log) on the server that ran it: a `PoolMemberRemoveStart` row, one `NamespaceRemove` row per namespace this run removed (a namespace the run resumed in `Removing` or skipped has none) and a `PoolMemberRemove` row with the outcome, all under the removed member's `server_root_id`.

**Preconditions.** Check all of these before you run the command:

- **The member is dead.** The command deletes namespace and drain state that cannot be recovered, and a
  server that comes back under that id after the run starts empty.
- **No other member's id starts with this id followed by `/`.** The command selects the member's data by
  the key prefix `<server_root_id>/`, so removing `a` also deletes the tables, staging and mountpoint
  objects of a member `a/b`. A pool can hold such ids.
  `system.cas_pool_members` lists only members that have a mount slot, so an empty result there does not prove
  that no such member exists. If the pool could hold ids with `/`, do not remove the id and escalate.
- **Never use `ON CLUSTER`.** Run the command once, on one server of the pool. `ON CLUSTER` runs it on
  every host against that host's own disk of that name: it can remove a member with the same id in another
  pool, a host that was down runs it when it comes back, and you get the distributed DDL status instead
  of the command's row.
- **A rerun follows the [rerun rule](#rejoin-rerun-rule).** Before you run the command again for the
  same id, check that rule's three conditions.

```sql
SYSTEM CAS DROP POOL MEMBER 'server_root_id' FROM DISK 'disk_name'
```

Both `server_root_id` and `disk_name` are required string literals. The offline CLI twin,
`clickhouse-disks --query "cas-drop-member '<server_root_id>'"`, does the same work against a disk opened
read-only — the pool-admin claim happens internally, so the disk it runs against must not be the
live server's own mount. On a local object storage the read-only flag blocks its writes, so use a supported store. The claim mounts the pool writable, so a pool below generation 4 is refused with the
command line of the migration tool (see [upgrade from 26.6](/antalya/cas/operations/upgrade)). The offline command opens the pool with the server's `CAS` disk configuration and never admits a new `cas_blob_hash` into the pool: run it with the algorithm the pool already records.

```bash
clickhouse-disks -C config.xml --disk cas --query "cas-drop-member 'replica-2'"
```

The command returns one row (or, offline, one line per field); the columns are in [command output](/antalya/cas/operations/debugging#output-drop-pool-member). It is resumable. A rerun finishes a namespace whose catalog row is already `Removing` and counts it in
`namespaces_already_removed`; `refs_removed`, `precommits_removed` and the `NamespaceRemove` rows cover
only namespaces this run moved to `Removing`. The offline command exits 0 also with
`status = 'RetirementUnverified'`: read `status` and `warnings` after every run. A per-object drain failure is recorded as
a `warning`; the owner keeps an unverified tombstone and the next run resumes over it. So does a run that
loses its claim during the drain; only a claim lost before the drain rolls the tombstone back. `status = 'Ok'`
means the owner carries a verified retirement; rows still listed under `namespaces_pending_gc` are deleted
by GC and need no rerun. See [troubleshooting](/antalya/cas/operations/troubleshooting) for
`status = 'RetirementUnverified'`.

**Slot state.** The command claims the slot without waiting and trusts no wall clock. It accepts a
terminal slot in `system.cas_pool_members`: `state = 'Terminated'` (clean stop) or `state = 'Fenced'`
(the lease was durably revoked, by GC). It also claims a member whose `mount` object is absent while its
`owner` and `epoch` exist. Such a member has no row in `system.cas_pool_members`, and the command cannot
tell it from a dead one: confirm that no server runs under the id. Do not delete a `mount` object to make
the command succeed. A `Live` or `Expired` row is refused with `alive or contended`. A hard-killed member
is `Expired` or `Live` until the disk's GC leader fences it at the start of a GC round. The leader fences
only after it has watched the lease unchanged for the longer of its own `cas_mount_lease_ttl_ms` and the
lease the holder declares, plus 5 % of that, plus its own `cas_mount_renew_period_ms`: 52 s with the
defaults. It checks only at round starts, so the wait has no fixed upper bound. `SYSTEM CAS GC RUN` on the leader
(`is_leader = 1` in `system.cas_gc`) can trigger the fence, but the run that fences must come at
least that long after the first run that saw the lease; two back-to-back runs do not fence.

A `Terminated` or `Fenced` slot says only that the slot is terminal. It means a possible **new** removal, and each new removal needs a fresh check of the identity, the shutdown and the intent. It is never a reason to repeat an earlier removal: for that, use the [rerun rule](#rejoin-rerun-rule).

**Verification.** After `status = 'Ok'`, `system.cas_pool_members` shows the member's
row as `Retired` with `is_retirement_verified = 1` (an unfinished run leaves `is_retirement_verified = 0`); a `SYSTEM CAS GC RUN` no longer waits on its heartbeat. Before running it, check that no one stopped GC on purpose: a manual run bypasses a stop (see [GC does not run](/antalya/cas/operations/health#gc-not-running)). Run it on the GC leader (`is_leader = 1` in `system.cas_gc`); on another node it does nothing. See
[mount, unmount, crash](/antalya/cas/architecture/mounts-and-leases#mount-lifecycle) for how the
claim, drain, and retirement steps fit into the mount-slot lifecycle.

### Bringing a member back {#rejoin}

Before you run `SYSTEM CAS GC RUN` or restart the server, check that no one stopped GC on purpose: both bypass a stop (see [GC does not run](/antalya/cas/operations/health#gc-not-running)).

Restart the server. A server whose `server_root_id` was decommissioned rejoins the pool on its next start,
with the same or a new `server_uuid`. It comes back empty: its local table definitions attach with no data.

The start rejoins only after the decommission finished:

- the last run reported `status = 'Ok'`, and `system.cas_pool_members` shows the member as `Retired` with
  `is_retirement_verified = 1`;
- GC removed the catalog rows and manifests of the old life. First check that no one stopped GC on purpose (`SYSTEM CAS GC RUN` and a restart both bypass a stop; see [GC does not run](/antalya/cas/operations/health#gc-not-running)). Then wait for background rounds, or run `SYSTEM CAS GC RUN '<disk>'` on the GC leader
  (`is_leader = 1` in `system.cas_gc`) after the verified run; it can take several rounds.

| Start fails with | Action |
|---|---|
| `cannot rejoin` | `epoch` or `mount` is missing: the id was retired by an older version, or the object was deleted by hand. Configure a new `cas_server_root_id` |
| `decommission is not finished` | finish the decommission under the [rerun rule](#rejoin-rerun-rule) until it returns `status = 'Ok'`, then restart |
| `previous life remains` | the message names the part left, and for catalog rows the first namespaces and their state. Catalog rows or manifests: first check that no one stopped GC on purpose, then wait for background rounds or run `SYSTEM CAS GC RUN '<disk>'` on the GC leader, `is_leader = 1` (it can take several rounds), and restart after the cleanup. A row that stays `removing` for many rounds is held by GC: the leader counts it in `CASGCStuckRemovals` and its stuck-removal warning names the reason. An object under `roots/<server_root_id>/`: do not delete it by hand: it can belong to a member whose id starts with `<server_root_id>/`. Escalate |
| `still running` | a decommission run, a killed run or an interrupted restart holds the slot: wait for the run to finish, or for the lease to lapse and GC to fence it (at a round start, after it has watched the lease unchanged for the threshold), then restart |
| `kept changing` | other starts or a decommission run kept rewriting the owner or the slot during this start: restart |
| `no server uuid` | the process (for example `clickhouse disks` before a uuid file exists) has no server uuid and never rejoins: start the server that should own the id |

Keep `/var/lib/clickhouse/uuid` (the server uuid file) on a persistent volume. A lost uuid file makes the
server start as a different server: a `server_root_id` that is not decommissioned refuses it as owned by a
different server, and a decommissioned one is rejoined under the new `server_uuid`. A server that takes over the data directory of another server on new hardware or in a new container must carry the old server's uuid file and keep its `cas_server_root_id`.

#### Rerun rule {#rejoin-rerun-rule}

This is the one rule for repeating `SYSTEM CAS DROP POOL MEMBER`. Other pages link here.

A first removal starts from a `Terminated` or `Fenced` row, after fresh checks of the identity, the shutdown and the intent. Only the **resume** of an interrupted retirement is restricted. Resume only while all three hold:

- `system.cas_pool_members` shows the id as `Retired` with `is_retirement_verified = 0`;
- no decommission of that id is running;
- no server has used the id since the removal began.

The command acts on the owner the id has when it runs. A `Terminated` or `Fenced` row, on its own, is not an unfinished retirement: it is a new removal, with the checks above.

A run killed after its tombstone leaves the row `Live`, then `Expired`, then `Retired` with
`is_retirement_verified = 0` once GC fences its lease, at a round start after the lease threshold. A run killed
before its tombstone ends `Fenced` with the owner not retired. That run deleted nothing: treat the next run as a new removal, with the checks above. Do not resume on any other state. `Retired` with
`is_retirement_verified = 1` is finished: restart the member to rejoin. A `Live` or `Expired` row belongs to whoever owns the id now, a rejoined member included, and the command refuses it. If a server has used the id since the removal began, a `Terminated` or `Fenced` row is that server's, and a run deletes its data.
A run that warns `the tombstone was rolled back` lost its claim and left the id unretired: running the command
again is a new decommission of the id. A run that warns `the admin claim was lost during the drain` keeps its tombstone and
is finished by a rerun under this rule.

A tombstone can land late: the store may apply it after the run reported an error. If a server of the id ran
after the tombstone time printed in its start error, do not rerun: the rerun deletes what that server wrote.
Keep the pool as it is, do not edit the owner object, and escalate.

## Recreating a member whose id contains `/` {#recreate-id-with-slash}

A `cas_server_root_id` that contains `/` is refused: the disk fails to open with `BAD_ARGUMENTS` and a
message that contains `contains '/'`. A pool can hold such an id. To bring the
server back:

1. Set `<cas_server_root_id>` to a new value without `/`, for example `shard-01-replica-a` instead of
   `shard-01/replica-a`. If the id comes from macros, remove the `/` from the template.
2. Restart the server. The disk claims the new id over an empty subtree.

Data stored under the old id is not visible under the new id. The old id's objects stay in the pool
and keep their blobs referenced. `SYSTEM CAS DROP POOL MEMBER` and `clickhouse-disks --query "cas-drop-member '<server_root_id>'"`
refuse an id with `/`, so they cannot reclaim them. Do not remove a member whose id is the part of such an
old id before a `/`, for example `shard-01` for `shard-01/replica-a`: the removal deletes the old id's
data too.
