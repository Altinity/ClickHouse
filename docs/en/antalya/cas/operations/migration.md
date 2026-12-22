---
description: 'Move MergeTree data from a plain disk to a CAS disk and back with a storage policy of two volumes: add the disk, widen the policy, MOVE PARTITION, TTL moves, per-replica moves and rollback.'
sidebar_label: 'Move data to and from CAS'
sidebar_position: 7
slug: /antalya/cas/operations/migration
title: 'CAS Operations: Move Data to and from CAS'
doc_type: 'guide'
---

# Move data to and from CAS {#migration}

You move `MergeTree` data between a plain disk and a `CAS` disk with a storage policy that has a volume on each. Adding the disk changes nothing by itself: a part moves only when you move it, or when a move TTL or a free-space rule does. To convert a pool that an older release wrote, see [upgrade](/antalya/cas/operations/upgrade).

| I want to | Go to |
|---|---|
| Add a `CAS` disk to a server | [Add a `CAS` disk](#add-disk) |
| Put an existing table on the new policy | [Widen the policy](#widen-policy) |
| Move data onto `CAS` | [Move to `CAS`](#move-partition), [TTL move](#ttl-move) |
| Move a replicated table | [Replicas](#replicas) |
| Move back, or undo the migration | [Move back](#rollback) |
| Know what a move costs | [Cost](#cost) |

## Add a CAS disk next to an existing disk {#add-disk}

Put both disks in one storage policy, as two volumes. The recommended shape layers a `type=cache` disk over the `CAS` disk, and the volume names the **cache** disk. Bucket and credentials: [bucket requirements](/antalya/cas/bucket-requirements). Disk settings: [settings reference](/antalya/cas/configuration#disk-config).

```xml
<clickhouse>
    <storage_configuration>
        <disks>
            <cas>
                <type>object_storage</type>
                <object_storage_type>s3</object_storage_type>
                <metadata_type>cas</metadata_type>
                <cas_server_root_id>{replica}</cas_server_root_id> <!-- unique per server -->
                <endpoint>https://bucket.s3.amazonaws.com/cas/{shard}/</endpoint> <!-- change: your pool prefix -->
                <access_key_id>...</access_key_id> <!-- change -->
                <secret_access_key>...</secret_access_key> <!-- change -->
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
                    <default> <!-- the volume name of the table's present policy -->
                        <disk>default</disk>
                    </default>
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

Then:

1. **Restart the server.** It reads a new disk only at start.
2. Keep `move_factor` at `0`. A policy with more than one volume defaults to `0.1`: when a disk in a non-last volume has under 10 % free space, `MergeTree` moves parts to the next volume in the background. `0` keeps every move under your control.
3. Check the move TTLs of the table before you widen its policy: `SHOW CREATE TABLE events`.

## Put an existing table on the policy {#widen-policy}

A new table takes the policy at creation: `SETTINGS storage_policy = 'tiered'`. For an existing table, change the setting. This is a metadata change:

```sql
ALTER TABLE events MODIFY SETTING storage_policy = 'tiered';
```

The new policy must contain every volume of the old one, by name. A table on the policy `default` has the volume `default`, so `tiered` above keeps a volume of that name. A policy without it fails the statement. Example: a policy `hot_cold` with the volumes `hot` and `cold` fails:

```text
Code: 36. DB::Exception: New storage policy `hot_cold` shall contain volumes of the old storage policy `default`. (BAD_ARGUMENTS)
```

A policy can only grow. A table cannot go back to a policy without the `CAS` volume.

## Move data onto CAS {#move-partition}

`MOVE PARTITION` moves every part of one partition. `MOVE PART` moves one part. Both name a volume or a disk.

1. Take the check numbers. The query reads the whole table: on a large table, add a `WHERE` on the partition you move.

   ```sql
   -- change: the table
   SELECT count(), sum(cityHash64(*)) AS checksum FROM events;
   ```

2. Move:

   ```sql
   ALTER TABLE events MOVE PARTITION '2026-08-04' TO VOLUME 'cas_volume'; -- change: table, partition, volume
   ALTER TABLE events MOVE PART '20260805_2_2_0' TO DISK 'cas_cache'; -- change: table, part, disk
   ```

3. Run the check query again: the numbers must match. The parts must show the new disk:

   ```sql
   SELECT name, partition, disk_name FROM system.parts WHERE database = currentDatabase() AND table = 'events' AND active ORDER BY name;
   ```

   Output after moving only the first partition:

   ```text
      ┌─name───────────┬─partition──┬─disk_name─┐
   1. │ 20260804_1_1_0 │ 2026-08-04 │ cas_cache │
   2. │ 20260805_2_2_0 │ 2026-08-05 │ default   │
      └────────────────┴────────────┴───────────┘
   ```

- `disk_name` shows the cache disk (`cas_cache`), not the `CAS` disk, when a cache is layered on top. `TO DISK 'cas'` is accepted and resolves to the same cache disk.
- A table without `PARTITION BY` has one partition: `MOVE PARTITION tuple()`.
- `All parts of partition '<id>' are already on disk '<disk>'` (`UNKNOWN_DISK`) means nothing is left to move. The id is the partition id, for example `20260805`.

## Move by TTL {#ttl-move}

A move TTL moves parts in the background, and rows that are already older than the TTL go to `CAS` at insert:

```sql
ALTER TABLE events MODIFY TTL event_date + INTERVAL 30 DAY TO VOLUME 'cas_volume';
```

`MODIFY TTL` replaces the whole TTL of the table: repeat your existing rules in the statement. It also applies to the parts already in the table: those past the TTL move in the background. The rule stays active, so it moves a part back to `CAS` after you moved it off. [Remove it](#rollback) before a move back.

## Replicated tables {#replicas}

A move is **per replica**. `MOVE PARTITION` acts on the replica where you run it; a move TTL acts on each replica for its own parts. A replica you skip keeps the part where it was. Run the statement on each replica, one after the other, and wait on each until `system.parts` shows the part on the new disk. Replicas on one pool share the blobs: a blob already in the pool is not uploaded again ([`CASBlobsReused`](/antalya/cas/two-servers#verify)). A replica that fetches a part chooses its own disk for it: a part from the hot volume of the source arrives on the hot volume.

## What a move costs {#cost}

A move with `CAS` on either side reads every byte of the part from the source and writes it to the target through the server, with no copy inside the store. Blobs that the pool already holds are not uploaded again, but the source part is still read. Numbers and request counts: [capacity](/antalya/cas/operations/capacity#measured).

## Move back, and undo the migration {#rollback}

The move is symmetric: name the old volume or disk. Data stays readable throughout.

1. Remove the move TTL, so that it does not move the parts back: `ALTER TABLE events REMOVE TTL`.
2. List the partitions of the table that are on `CAS`:

   ```sql
   -- change: the table, the disk names
   SELECT DISTINCT partition FROM system.parts WHERE active AND database = currentDatabase() AND table = 'events' AND disk_name IN ('cas', 'cas_cache');
   ```

3. Move each partition of the list, on each replica:

   ```sql
   ALTER TABLE events MOVE PARTITION '2026-08-04' TO VOLUME 'default'; -- change: table, partition
   ```

4. Run the query of step 2 again on each replica. It must return no rows.

5. The blobs are not deleted by the move. Dropping the last refs makes them eligible, and `GC` removes them in later rounds, as after a `DROP`: [when space returns](/antalya/cas/operations/capacity#space-returns). The `CAS` volume stays in the table's policy and costs nothing while it is empty. No statement removes a volume from a table's policy, and a config reload refuses a policy that lost one (`New storage policy ... shall contain volumes of the old storage policy`). To be rid of it, copy the rows into a new table on the old policy with `INSERT INTO ... SELECT`.
