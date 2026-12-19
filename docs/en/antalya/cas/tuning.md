---
description: 'The content-addressed storage (CAS) settings that matter: hash choice, one object per small part, lease and GC timing, caches. Each with its default and what happens when it is wrong.'
sidebar_label: 'Tuning'
sidebar_position: 4
slug: /antalya/cas/tuning
title: 'CAS Tuning'
doc_type: 'guide'
---

# Tuning {#tuning}

Most pools need only two decisions: the hash and the part size. Make both before the first production insert.

- `CAS` settings go into the disk block, next to `metadata_type`. They start with `cas_`.
- `MergeTree` settings go into the table: `SETTINGS` of `CREATE TABLE` or `ALTER TABLE ... MODIFY SETTING`.
- Most disk settings are read at server start. Restart after you change them.

## Settings that matter {#settings}

| Setting | Where | Default | When to change | If it is wrong |
|---|---|---|---|---|
| `cas_server_root_id` | disk | none, required | Never after the first start. Use a literal, unique value. `{replica}` works only where every server defines that macro | A colliding id is refused at mount. An id with `/`, or one longer than 255 bytes, is refused. A changed id does not recover the old subtree |
| `cas_blob_hash` | disk | `cityhash128` | Before the pool exists. See [choose the hash](#hash) | A hash that the pool has not admitted: the disk does not start. See [choose the hash](#hash) |
| `cas_allow_packed_parts` | disk | `false` | To store a small part as one object. See [pack small parts](#packed-parts) | Alone it changes nothing |
| `min_bytes_for_full_part_storage` | table | `0` | Together with `cas_allow_packed_parts` | `0` turns off the byte test only. The row and level tests can still pack a part |
| `min_bytes_for_wide_part` | table | 10485760 (10 MiB) | To keep bigger parts `Compact`. See [Compact parts](#compact-parts) | Too low: many objects per part. Rows and level (`min_level_for_wide_part`) also decide |
| `cas_mount_lease_ttl_ms` | disk | `40000` | Rarely. See [lease and GC timing](#timing) | Too low: writes pause on a slow store. Too high: longer wait after a crash |
| `cas_mount_renew_period_ms` | disk | `10000` | Rarely | Too long for the lease: the disk does not start writable |
| `cas_gc_interval_sec` | disk | `60` | Rarely | Too long: space comes back later |
| `cas_gc_enabled` | disk | `true` | Never in production | `false`: garbage grows without limit, with no warning |
| `cas_gc_io_concurrency` | disk | `48` | Set `16` when the store answers `SlowDown` | Too high: throttling. Too low: slow `GC` on a big backlog |
| `cas_gc_shards` | disk | `1` | Only before the pool exists | The pool keeps the count it was created with. A different value has no effect. A mount whose disk sets a different value logs one `WARNING` with both values; a disk that leaves it out logs nothing. Zero is refused |
| `cas_staging_backend` | disk | `local` | Keep `local` unless you need `s3` | `s3` needs an `AbortIncompleteMultipartUpload` lifecycle rule, and still needs local scratch space. Check the old staging prefix before you change the backend or retire a server root |
| `http_keep_alive_timeout` | disk | `5` | Set `30` | Short-lived connections, port exhaustion under load |
| `http_keep_alive_max_requests` | disk | `100` | Set `10000` | Same as above |
| `execute_merges_on_single_replica_time_threshold` | table | `0` | On replicated tables: set above your usual merge time | `0`: no replica waits for another. With a threshold, the choice is best effort: replicas can still merge or fetch, so budget for repeated merges |
| `cas_blob_upload_pool_size` | server | `64` | Rarely | `0` is refused |

The full list: [configuration](/antalya/cas/configuration).

## Choose the hash {#hash}

The hash names every blob. You choose it once, before the pool exists.

| `cas_blob_hash` | Digest | Choose it when |
|---|---|---|
| `cityhash128` (default) | 16 bytes | You trust everyone who can insert data |
| `xxh3-128` | 16 bytes | You trust everyone who can insert data |
| `sha256` | 32 bytes | Users who do not trust each other insert data through your servers |

- Only `sha256` resists a deliberate attack. With the other two, a user can craft a file with the same hash as another file. Both files then share one blob, so one of them reads wrong bytes.
- `sha256` has a 32-byte digest, so manifests are larger. Measure the insert speed of each hash on your hardware.
- The pool records the hashes it admits. A server that asks for a hash the pool has not admitted does not start. The error is `CAS pool blob_hash mismatch: pool has {ch128}; config requests sha256` (code 36, `BAD_ARGUMENTS`).
- An unknown value, for example `md5`, also stops the start: `unknown cas_blob_hash config value 'md5'`.
- The blob key shows the hash: `blobs/ch128/...`, `blobs/xxh3/...` or `blobs/sha256/...`.
- You can select any hash that the pool already holds. `cas_blob_hash_allow_new = true` on a writable mount adds a supported hash to the pool for good. A switch does not rewrite existing blobs.
- Equal files under two hashes are two blobs. Sharing does not cross hashes.

## One object per small part: two recipes {#one-object-per-part}

Both recipes below reduce the external blobs of a small part to one. They work differently. A part still has a manifest and commit metadata, and a blob that already exists in the pool costs no new object.

| | `Packed` parts | `Compact` parts |
|---|---|---|
| Settings | `cas_allow_packed_parts` on the disk, and `min_bytes_for_full_part_storage` on the table | `min_bytes_for_wide_part` on the table |
| Server restart | Required for the disk key | Not needed |
| What changes | The part is stored as one archive, `data.packed`. `part_storage_type` is `Packed` | The part is `Compact`: one `data.bin` for all columns. Its marks go into the manifest |
| External blobs per part below the limit | 1 `data.packed`, in `Wide` and in `Compact` parts, plus projections | 1 `data.bin` in a typical part. `.cmrk3` marks and an uncompressed `primary.idx` stay external. Marks (`data.cmrk4`) and `primary.cidx` go into the manifest only while each file is at most 1 MiB and the manifest holds at most 16 MiB. Projections and other files add blobs |
| Existing parts | Keep their format | Keep their format |
| Limit compares with | Uncompressed part size | Uncompressed part size |
| Upgrade and downgrade | Older builds reject the disk key. Downgrade to a build without `Packed` support is not supported | No `CAS`-specific restriction |

Other thresholds can pick the smaller form even when the byte limit is `0`: the row and level limits of `MergeTree` (`min_rows_for_full_part_storage`, `min_level_for_full_part_storage`, `min_rows_for_wide_part`). An insert uses the size of its input block. A merge uses an estimate from its inputs. The size of the finished part is not a strict boundary. A mutation can turn a `Packed` part into `Full` when the destination disk does not allow `Packed`. After you change a setting, check both `part_type` and `part_storage_type` of newly written parts.

Steps for both follow in the next two sections.

## Pack small parts into one object {#packed-parts}

By default a `Compact` part has 1 blob: `data.bin`. A `Wide` part has 2 or more blobs per column. A `Packed` part has one main blob, the `data.packed` archive. Projections and separately written files can add objects.

Fewer objects mean fewer requests per part. To pack parts smaller than 150 MiB:

**1. Allow `Packed` parts on the disk.** Put the key into the disk block with `metadata_type` = `cas`. Not into the cache disk.

```xml
<cas>
    <type>object_storage</type>
    <metadata_type>cas</metadata_type>
    <!-- other keys of the disk -->
    <cas_allow_packed_parts>true</cas_allow_packed_parts>
</cas>
```

**2. Restart the server.** `SYSTEM RELOAD CONFIG` does not apply this key.

**3. Set the size limit on the table.** 157286400 bytes = 150 MiB.

```sql
CREATE TABLE events (event_date Date, event_id UInt64, payload String)
ENGINE = MergeTree ORDER BY event_id
SETTINGS storage_policy = 'cas', min_bytes_for_full_part_storage = 157286400;
```

For an existing table:

```sql
ALTER TABLE events MODIFY SETTING min_bytes_for_full_part_storage = 157286400;
```

**4. Check.** Insert some rows, then:

```sql
SELECT name, part_type, part_storage_type, data_uncompressed_bytes
FROM system.parts
WHERE database = currentDatabase() AND table = 'events' AND active;
```

New parts show `part_storage_type` = `Packed`. Parts of 150 MiB or more (uncompressed) usually show `Full`. See the note on other thresholds above.

```text
   ┌─name──────┬─part_type─┬─part_storage_type─┬─data_uncompressed_bytes─┐
1. │ all_1_1_0 │ Wide      │ Packed            │                33741383 │
   └───────────┴───────────┴───────────────────┴─────────────────────────┘
```

`part_type` stays `Wide` or `Compact`: the packing is separate. The bucket gets one `blobs/` object, `data.packed`, for the main files of each such part. Projections and the files written separately (`txn_version.txt`, `delete-on-destroy.txt`, `invalidated_system_columns.txt`) are outside the archive and can add objects or manifest entries.

What to know:

- The limit compares with the **uncompressed** size of the part. The object in the bucket is smaller.
- Both settings are needed. With `cas_allow_packed_parts = false`, new parts are `Full` whatever the limit.
- Existing parts keep their format. A mutation keeps the format of its source part, except when the destination disk does not allow `Packed`. A later merge uses the new limit.
- A change to any file inside `data.packed` makes a new archive blob. The separately written files change without rewriting it.
- `Packed` parts stay readable when you set `cas_allow_packed_parts` back to `false`.
- Rolling upgrade: an older build refuses the unknown key `cas_allow_packed_parts`. Add the key only after every server runs a build that knows it.
- You cannot downgrade to a build without `Packed` support. Setting the key to `false` does not convert existing parts.

## Keep bigger parts `Compact` {#compact-parts}

`min_bytes_for_wide_part`, with `min_rows_for_wide_part` and `min_level_for_wide_part`, chooses between `Compact` and `Wide`. It does not make one object.

| Part | Blobs with default settings |
|---|---|
| `Compact` | 1: `data.bin`. The marks go into the manifest |
| `Wide` | At least 2 per column: data and marks. A `String` column adds 2 more |

To keep parts up to 150 MiB `Compact`:

```sql
ALTER TABLE events MODIFY SETTING min_bytes_for_wide_part = 157286400;
```

- This limit also compares with the uncompressed size.
- You can combine it with `min_bytes_for_full_part_storage`. A part below the packing limit is one `Packed` archive, whether it is `Wide` or `Compact`.

## Lease and GC timing {#timing}

Each server holds a mount lease in the bucket. It renews it every `cas_mount_renew_period_ms` (10 s). When renewals fail, the server first pauses writes, then all requests.

Times with the default 40 s lease, 10 s renewal and 2 s safety margin, for S3. They count from the start of the last successful renewal:

| Event | When |
|---|---|
| The server stops admitting writes (two request attempts and the margin are reserved) | 24 s |
| The server stops starting ordinary store reads (one attempt and the margin) | 31 s |
| The server stops serving resident table refs (the margin only) | 38 s |
| `system.cas_pool_members` shows the slot `Expired` | 60 s |
| A server killed hard and restarted soon waits for its old lease to run out. Queries fail with code 210 meanwhile | about 50 s plus the start time (a 47 s window sampled every 5 s) |
| A short-lease pause ends | only after a confirmed renewal that leaves more than the write reserve (16 s) of lease |
| `GC` fences a dead server, from its last renewal | 52 s at the earliest. No upper bound: it needs regular observations by a stable leader |
| A `GC` round starts | after the wait `cas_gc_interval_sec` (60 s) that follows the previous round |
| Space comes back after `DROP` | in a later `GC` round |

A local disk has no connect allowance, so its attempt is shorter. Derived from the defaults `cas_mount_lease_ttl_ms` 40000, `cas_attempt_timeout_ms` 5000 and `cas_lease_safety_margin_ms` 2000 (envelope 5 s, write reserve 12 s), not measured: writes stop at 28 s, reads at 33 s and refs at 38 s. Renewal continues, and `GC` has its own admission, so work in flight can finish.

The values for 30 s and 120 s leases, and the formulas, are in [lease TTL costs](/antalya/cas/configuration#mount-lease-costs).

How to choose:

- Keep the default unless you have a reason.
- `30000` gives faster recovery after a crash. Writes pause sooner when the store is slow.
- A longer lease tolerates a slow store. A crashed server blocks its slot longer.
- The maximum is `600000`. A larger value is cut to it with a warning.
- The renewal period must fit into the lease. Otherwise the disk does not start writable. The rule is in [configuration](/antalya/cas/configuration#disk-settings).
- Pool with older builds: keep `cas_mount_lease_ttl_ms = 30000` on every server until all servers are upgraded. See [upgrading to the 40 s lease](/antalya/cas/configuration#upgrading-lease-defaults).

## Caches {#caches}

| Cache | Setting | Default | What it holds |
|---|---|---|---|
| Filesystem cache | a `type=cache` disk over the `CAS` disk | none | Ranges of blobs read from the bucket |
| Part folder cache | `cas_part_folder_cache_bytes` | 64 MiB | File lists of parts, in memory |
| Manifest cache | `cas_manifest_decode_cache_bytes` | 128 MiB | Decoded manifests, in memory |

Add a filesystem cache when the bucket is not close to the server.

```xml
<disks>
    <cas>
        <!-- the CAS disk as in the quick start -->
    </cas>
    <cas_cache>
        <type>cache</type>
        <disk>cas</disk>
        <path>/var/lib/clickhouse/cas_cache/</path>
        <max_size>10Gi</max_size>
    </cas_cache>
</disks>
<policies>
    <cas>
        <volumes>
            <main>
                <disk>cas_cache</disk>
            </main>
        </volumes>
    </cas>
</policies>
```

- The policy points to the cache disk, not to the `CAS` disk.
- Size the cache to the data you read often, not to the pool.
- The cache disk has no rows of its own in `system.cas_*` tables. Its pool shows under the `CAS` disk name.
- Put `CAS` settings into the `CAS` disk block, not into the cache disk.
