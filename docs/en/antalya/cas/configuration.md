---
description: 'Reference of every setting of a content-addressed storage (CAS) disk: type, default, range and when to change it. Also the lease timing numbers and the settings of other layers that CAS depends on.'
sidebar_label: 'Settings reference'
sidebar_position: 7
slug: /antalya/cas/configuration
title: 'CAS Settings Reference'
doc_type: 'reference'
---

# Settings reference {#configuration-reference}

This page lists every `CAS` disk setting with its type, default, range and the case for changing it. To decide the few settings that matter before production, read [Plan a deployment](/antalya/cas/deployment).

| I want to | Go to |
|---|---|
| Write a disk block, or fix a startup error about a key | [Set a CAS disk setting](#disk-config) |
| Know which settings to decide, change or leave alone | [Settings by group](#which-settings) |
| Look up a disk setting | [Disk settings](#disk-settings) |
| Understand lease times and their limits | [Lease timing](#mount-lease-costs) |
| Look up keep-alive, bandwidth or table settings that `CAS` depends on | [Settings of other layers](#other-layer-settings) |
| Look up a server-wide setting | [Server settings](#server-settings) |
| Check the values a running disk uses | [Effective settings](#effective-settings) |

## Set a CAS disk setting {#disk-config}

**Restart the server to apply a change.** `SYSTEM RELOAD CONFIG` does not apply a `CAS` setting: the server reads them when it creates the disk.

Put the key in the disk block, next to `metadata_type`.

```xml
<clickhouse>
    <storage_configuration>
        <disks>
            <cas>
                <type>object_storage</type>
                <object_storage_type>s3</object_storage_type>
                <metadata_type>cas</metadata_type>
                <cas_server_root_id>{replica}</cas_server_root_id> <!-- change: the server id, unique in the pool -->
                <endpoint>https://BUCKET.s3.amazonaws.com/POOL_PREFIX/{shard}/</endpoint> <!-- change: BUCKET and POOL_PREFIX, the pool prefix -->
                <access_key_id>ACCESS_KEY_ID</access_key_id> <!-- change -->
                <secret_access_key>SECRET_ACCESS_KEY</secret_access_key> <!-- change -->
                <http_keep_alive_timeout>30</http_keep_alive_timeout>
                <http_keep_alive_max_requests>10000</http_keep_alive_max_requests>
            </cas>
        </disks>
        <policies>
            <hot_cold>
                <volumes>
                    <hot><disk>default</disk></hot>
                    <cold><disk>cas</disk></cold>
                </volumes>
                <move_factor>0</move_factor>
            </hot_cold>
        </policies>
    </storage_configuration>
</clickhouse>
```

- **Prefix.** `CAS` settings start with `cas_`. `type`, `object_storage_type`, `metadata_type`, `endpoint`, the credentials and the other generic disk keys belong to the disk layer, not to `CAS`.
- **Two keys have no prefix:** `skip_access_check` and `gcs_max_conditional_put_bytes`. The disk and S3 layers read them too.
- **One spelling per key.** A key set both without and with `cas_` stops the disk with `BAD_ARGUMENTS`: ``content_addressed disk `<path>`: both `<key>` and `cas_<key>` are set; remove the unprefixed one``. The unprefixed spelling of a `CAS` setting loads with a warning. Write `cas_` names.
- **Unknown or repeated key.** An unknown `cas_` key fails with `UNKNOWN_SETTING`. A key set twice fails with `BAD_ARGUMENTS`.
- **Cache disk.** Put `CAS` keys in the `CAS` disk block, never in a `type=cache` disk above it. See [caches](/antalya/cas/deployment#caches).

### Local object storage {#local-single-process}

`object_storage_type = local` is for tests and development. Use it from one server process per pool path, never over NFS or from a second process: the conditional writes are emulated inside one process. Different `cas_server_root_id` values do not make a second process safe, and the startup probe does not detect it. For a shared pool use an S3-compatible store that meets the [bucket requirements](/antalya/cas/bucket-requirements).

- Keep the whole pool directory on one filesystem. A blob is written to `<pool>/_tmp/` and renamed into `blobs/`; a rename cannot cross filesystems, and every blob write fails.
- Keep `_tmp/` and `blobs/` as separate real directories, not symbolic links.
- A file that a stopped process left in `_tmp/` is never used again. Delete it by hand while the server is stopped.

## Settings by group {#which-settings}

Every setting of the `CAS` layers is in exactly one group. This page is the only home of the grouping. All disk settings are read at start: restart to apply a change.

| Group | Settings |
|---|---|
| **Decide at deployment.** Set before the first production insert. `endpoint`, `cas_server_root_id` and `cas_gc_shards` cannot change later; the others can. A changed `cas_blob_hash` applies to new blobs only. [Plan a deployment](/antalya/cas/deployment#decide) gives the recommendation | `endpoint`, `cas_server_root_id`, `cas_blob_hash`, `cas_gc_shards`, `cas_scratch_path`, `http_keep_alive_timeout`, `http_keep_alive_max_requests`, `path` and `max_size` of an optional `type=cache` disk; table settings `min_bytes_for_wide_part` and `execute_merges_on_single_replica_time_threshold` |
| **Change only for a stated reason.** The default fits the supported layout. The last column of the row names the reason | `cas_mount_lease_ttl_ms`, `cas_mount_renew_period_ms`, `cas_lease_safety_margin_ms`, `cas_attempt_timeout_ms`, `cas_request_window_ms`, `connect_timeout_ms`; `cas_staging_backend`; the four cache sizes; `cas_gc_interval_sec`, `cas_gc_snapshot_generations_to_keep`, `cas_gc_io_concurrency`, `cas_gc_blob_delete_initial_chunk_keys`, `cas_gc_blob_delete_max_keys_in_flight`; `cas_blob_hash_allow_new`, `cas_allow_packed_parts`; `gcs_max_conditional_put_bytes`, `search_orphaned_parts_disks`, the write bandwidth limits; server settings `cas_blob_upload_pool_size` and `cas_log_max_manifest_entries` |
| **Keep the default in production.** | `cas_gc_enabled` (never `false`), `cas_unsafe_remount_no_delay`, `skip_access_check`, `cas_gc_bulk_delete_chunk_keys` and the twelve settings under [limits and budgets](#advanced-gc-pacing-settings), except three budgets for the first rounds [after an upgrade from 26.6](/antalya/cas/operations/upgrade#config-keys) |

## Disk settings {#disk-settings}

"Required" means the disk does not start without the key. In the Range column, `0 =` states what zero means.

### Identity and pool {#settings-identity}

| Setting | Type | Default | Range | Meaning | Change it when |
|---|---|---|---|---|---|
| `cas_server_root_id` | `String` | required | 1 to 255 bytes after macro expansion; no `/`; not `.`, `..`, `_files`, `_manifests` | The server id. Macros expand as in `endpoint`. The pool records a write-once owner claim, and a colliding id is refused at mount | Never after the first start: a new id is a new, empty subtree |
| `cas_blob_hash` | `String` | `cityhash128` | `cityhash128`, `xxh3-128`, `sha256` | Hash that names new blobs. The first server creates the pool with it. Later a server may use any hash the pool has admitted; another one is refused. See [choosing the hash](#choosing-blob-hash) | Before the pool exists |
| `cas_blob_hash_allow_new` | `Bool` | `false` | | Lets this server add a hash the pool does not have. One-way: the pool keeps both hashes for good. A hash the pool already has needs no flag. A read-only disk never adds one | You add a second hash on purpose. Not the fix for a `blob_hash mismatch` start error: set `cas_blob_hash` to the pool's hash |
| `cas_gc_shards` | `UInt64` | `1` | at least 1 | Number of hash-prefix partitions of `GC` work. Not related to cluster shards. Stored when the pool is created. A different value later is ignored: the stored value wins, and one warning logs both values, only when the key is set | Never on an existing pool |

### Lease and timeouts {#settings-lease}

The numbers and their relations are in [lease timing](#mount-lease-costs).

| Setting | Type | Default | Range | Meaning | Change it when |
|---|---|---|---|---|---|
| `cas_mount_lease_ttl_ms` | `UInt64` | `40000` | 1 to 600000; a larger value is cut to 600000 with a warning | Length of the mount lease | A server must recover faster after a crash (`30000`), or the store is slow (longer) |
| `cas_mount_renew_period_ms` | `UInt64` | `10000` | at least 1; must fit the lease rule below | Time between lease renewals | Rarely |
| `cas_lease_safety_margin_ms` | `UInt64` | `2000` | must fit the lease rules below | Time kept in reserve before the lease ends. Part of every cutoff in [lease timing](#mount-lease-costs) | Rarely |
| `cas_attempt_timeout_ms` | `UInt64` | `5000` | at least 1 | Budget of one HTTP attempt of a control-plane request. With the connect timeout it forms the attempt envelope | The store answers slowly, and the request window or lease rule refuses to open the disk |
| `cas_request_window_ms` | `UInt64` | `120000` | above 2 × envelope on a writable disk, above 1 × envelope on a read-only one | How long one failing request keeps starting attempts, with a random wait of up to 5 s between them. Then it fails with a retryable `NETWORK_ERROR`. It does not limit a [blob upload](/antalya/cas/operations/troubleshooting#slow-writes) | You raised the attempt or connect timeout, and the disk refuses to open |

### Uploads, scratch and staging {#settings-uploads}

| Setting | Type | Default | Range | Meaning | Change it when |
|---|---|---|---|---|---|
| `cas_scratch_path` | `String` | `<clickhouse-path>/disks/<disk_name>/cas_scratch/` | a relative path is anchored to the server data path | Local directory where part files wait for upload. See [scratch space](/antalya/cas/deployment#scratch) | The default filesystem is too small, or the container user cannot create it |
| `cas_staging_backend` | `String` | `local` | `local`, `s3` | Where files that always become blobs wait before upload. `s3` streams them to `POOL_PREFIX/staging/SERVER_ID/` in the bucket | Local scratch cannot hold the peak. See the notes below |

Notes on `cas_staging_backend = s3`:

- It needs native same-store copy. Otherwise the start fails with `NOT_IMPLEMENTED` (`cas_staging_backend=s3 requires native-only same-store copy`).
- Add an `AbortIncompleteMultipartUpload` lifecycle rule to the bucket.
- Check the old staging prefix before you change the backend or retire a server id.

### Reads and caches {#settings-caches}

| Setting | Type | Default | Range | Meaning | Change it when |
|---|---|---|---|---|---|
| `cas_part_folder_cache_bytes` | `UInt64` | 64 MiB | `0 =` no retention | Memory cache of part file lists | Rarely. `0` only to diagnose stale-looking part metadata: [troubleshooting](/antalya/cas/operations/troubleshooting#other-symptoms) |
| `cas_part_folder_cache_max_entries` | `UInt64` | `10000` | | Entry cap of that cache | Rarely |
| `cas_part_folder_cache_max_entry_bytes` | `UInt64` | 16 MiB | | A larger file list is not cached | Rarely |
| `cas_manifest_decode_cache_bytes` | `UInt64` | 128 MiB | `0 =` off | Memory cache of decoded manifests | Rarely. `0` only to diagnose, as above |

### GC {#settings-gc}

| Setting | Type | Default | Range | Meaning | Change it when |
|---|---|---|---|---|---|
| `cas_gc_enabled` | `Bool` | `true` | | Runs the background `GC` scheduler on this disk | Never in production. With `false`, garbage grows without limit unless another server runs `GC`. The server logs one `WARNING` per 10 minutes |
| `cas_gc_interval_sec` | `UInt64` | `60` | at least 1 | Seconds between `GC` rounds | Space should return sooner (shorter interval), or the request traffic should drop (longer) |
| `cas_gc_snapshot_generations_to_keep` | `UInt64` | `3` | at least 2; `1` loads as `2` with a warning; `0` is refused | `GC` snapshot generations kept. To keep very many, set a large number | Rarely |
| `cas_gc_io_concurrency` | `UInt64` | `48` | at least 1; `1 =` sequential | Threads of the `GC` request pool, per disk. `clickhouse-disks cas-migrate-pool --concurrency` defaults to it | The store answers `SlowDown`: set `16`. Or a big backlog drains too slowly |
| `cas_gc_bulk_delete_chunk_keys` | `UInt64` | `1000` | 1 to 1000 | Most keys in one `GC` delete request, including [deletion intent requests](#gc-intent-delete-request-size) | Never: `GC` also respects the store's limit |
| `cas_gc_blob_delete_initial_chunk_keys` | `UInt64` | `8` | 1 to 1000 | Keys per conditional blob-delete request that `GC` starts with. It adapts to the store while `GC` runs. See [blob-delete size](#gc-blob-delete-request-size) | A store where batches cost more per key than single deletes: `1` |
| `cas_gc_blob_delete_max_keys_in_flight` | `UInt64` | `3072` | at least 1 | Keys one `GC` keeps in concurrent blob-delete requests | The store answers `SlowDown`: lower it |

### Limits and budgets {#advanced-gc-pacing-settings}

These settings cap the work of one `GC` round. Keep the defaults, except as [the upgrade from 26.6](/antalya/cas/operations/upgrade#config-keys) says. Where a cap is `0 =` unbounded, a round with a backlog can run long and delays the fence of a dead server. A capped phase carries the rest to the next round.

| Setting | Type | Default | Range | Meaning |
|---|---|---|---|---|
| `cas_gc_round_intent_create_budget` | `UInt64` | `0` | `0 =` unbounded | Deletion-intent creates per round |
| `cas_gc_round_redelete_budget` | `UInt64` | `0` | `0 =` unbounded | Pending rows settled per round |
| `cas_gc_round_ref_cleanup_budget` | `UInt64` | `0` | `0 =` unbounded | Covered ref log and snapshot deletes per round |
| `cas_gc_round_prefix_wholesale_budget` | `UInt64` | `20000` | `0 =` unbounded | Objects deleted wholesale when old snapshot generations are pruned, per round |
| `cas_gc_round_handoff_prefix_wholesale_budget` | `UInt64` | `0` | `0 =` unbounded | Cap on the objects deleted in one round from old snapshot generations that a moved run left behind. Leave at `0`: no later round deletes what a cap leaves |
| `cas_gc_round_outcome_entry_budget` | `UInt64` | `0` | `0 =` unbounded | Audit rows of the `GC` log per round. At the cap only audit rows are dropped |
| `cas_gc_round_sweep_namespace_budget` | `UInt64` | `20` | `0 =` unbounded | Tables the orphan-manifest sweep inspects per page |
| `cas_gc_round_sweep_recovery_op_budget` | `UInt64` | `5000` | `0 =` unbounded | Ref log reads the sweep may spend per round |
| `cas_orphan_manifest_sweep_interval_sec` | `UInt64` | `3600` | `0 =` no wait | Wait after a finished orphan-manifest sweep. See [sweep schedule](#orphan-manifest-sweep-schedule) |
| `cas_manifest_sweep_list_budget_keys` | `UInt64` | `1000` | `0 =` pause | Manifest keys the sweep lists per page. At `0` the sweep keeps its cursor |
| `cas_manifest_sweep_delete_budget_keys` | `UInt64` | `100` | `0 =` list only | Deletion candidates per sweep page |
| `cas_intent_sweep_list_budget_keys` | `UInt64` | `999` | 1 to 999 | Keys of `blob-intents/` one round lists to find intents without a row |

### Experimental and unsafe {#settings-experimental}

**`cas_unsafe_remount_no_delay` can corrupt metadata.** Use it only where external controls guarantee that one process at most holds a `uuid`.

| Setting | Type | Default | Range | Meaning | Change it when |
|---|---|---|---|---|---|
| `cas_allow_packed_parts` | `Bool` | `false` | | Allows new `Packed` parts on this disk. Experimental. See [enabling `Packed` parts](#enabling-packed-parts) | Only to test `Packed` parts |
| `cas_unsafe_remount_no_delay` | `Bool` | `false` | | Reclaims the mount lease of this server's own uuid at once after a hard restart, without the restart wait | Test stands that run one process per `uuid`. Never otherwise |
| `skip_access_check` | `Bool` | `false` | | Skips the capability probe at start. The check for single-attempt conditional writes still runs. A disk on a store with generation tokens (GCS) refuses to mount with it | Never in production. Mount read-only to defer the check |

### Choosing the hash {#choosing-blob-hash}

The first server sets the hash of the pool with `cas_blob_hash`. The pool can admit another hash later, and then keeps both for good. The blob key shows the hash: `blobs/ch128/...` for `cityhash128`, `blobs/xxh3/...`, `blobs/sha256/...`.

| `cas_blob_hash` | Digest | Choose it when |
|---|---|---|
| `cityhash128` (default), `xxh3-128` | 16 bytes | You trust everyone who can insert data |
| `sha256` | 32 bytes | Users who do not trust each other insert data. Only `sha256` resists a crafted file with the same hash as another; manifests are larger |

- A server that asks for a hash the pool has not admitted does not start: `CAS pool blob_hash mismatch: pool has {ch128}; config requests sha256` (`BAD_ARGUMENTS`). Set `cas_blob_hash` to a hash in `pool has {...}`: for `ch128` write `cityhash128`, for `xxh3` write `xxh3-128`. Set [`cas_blob_hash_allow_new`](#settings-identity) only to add the second hash on purpose.
- An unknown value stops the start: `unknown cas_blob_hash config value 'md5'`.
- Switching `cas_blob_hash` does not rewrite existing blobs.
- Equal files under two hashes are two blobs.
- With a hash other than `sha256`, a user can craft a file that shares a blob with another file. One of the two then reads the wrong bytes.

### Enabling Packed parts {#enabling-packed-parts}

`Packed` parts are experimental and off by default. Set `cas_allow_packed_parts` in the block of the disk with `metadata_type=cas`. A `type=cache` disk above it takes the value from there. Restart to apply it.

- With `true`, the usual `min_bytes_for_full_part_storage`, `min_rows_for_full_part_storage` and `min_level_for_full_part_storage` thresholds may select `Packed`. At their defaults (`0`) no part qualifies, so the setting alone changes nothing. To get `Packed` parts, set `min_bytes_for_full_part_storage` above the part size you want packed.
- The setting controls creation only. Existing `Packed` parts stay readable with `false`.
- A mutation keeps the format of its source part, except `Packed` to `Full` on a disk that does not allow `Packed`.
- An `encrypted` disk over a `CAS` disk is not supported. Encrypt in the object store.
- Downgrade to a binary without `Packed` support is not supported.

### Blob-delete size {#gc-blob-delete-request-size}

`GC` deletes blobs in batches. It starts at `cas_gc_blob_delete_initial_chunk_keys` keys per request and adapts the size to the store while it runs. A slow, partly failed or throttled answer lowers the size and holds it down for a while.

- No request carries more than `cas_gc_bulk_delete_chunk_keys` keys, the limit of the store, or `cas_gc_blob_delete_max_keys_in_flight` divided by the number of workers.
- On S3, one key per request is used unless the mount probe verified per-key `ETag` conditions.
- The default of `cas_gc_blob_delete_max_keys_in_flight` fits AWS S3. When the store answers `SlowDown`, lower it, and lower `cas_gc_io_concurrency` too.
- `GC` reads the disk setting `objects_chunk_size_to_delete`. If it falls below the keys of a prepared chunk, the request fails with `LIMIT_EXCEEDED`, and the next round uses the new limit.
- The phase metrics `delete_blob_keys_per_chunk`, `delete_blob_keys_ceiling` and `delete_blob_throttle_answers` of [`system.cas_gc_log`](/operations/system-tables/cas_gc_log) show the size, its ceiling and the throttled answers.

For developers: the controller is described in [garbage collection](/antalya/cas/architecture/garbage-collection).

### Deletion intent request size {#gc-intent-delete-request-size}

GC deletes eligible intent keys using up to four workers, including the round thread. The worker count is bounded
by `cas_gc_io_concurrency` and the number of requests estimated for the group. The workers take keys from one queue,
one request at a time.
The initial request size is bounded by `cas_gc_bulk_delete_chunk_keys` and the storage limit for ordinary batch deletion.

After a retryable storage failure a worker can retry with fewer keys within the same retry window. The keys left out of
the shorter request go back to the queue, and any worker can take them. A slow successful response can lower the request
size for subsequent work.
With single-key deletion, workers can send concurrent requests for distinct input positions.
If cleanup fails, GC records every confirmed position in input order, including replies from already admitted requests.

The same GC instance keeps the learned request size and any temporary ceiling across successful and failed
rounds. Each round selects eligible intent keys again. After enough successful requests, GC can try a larger
batch within the current storage limit. The [`delete_intent_*` metrics](/operations/system-tables/cas_gc_log)
report the regular size and ceiling at the end of the send.

### Orphan-manifest sweep schedule {#orphan-manifest-sweep-schedule}

The sweep walks the manifests in pages and deletes manifests that no writer owns. It runs on ordinary `GC` folds and continues page by page. The wait `cas_orphan_manifest_sweep_interval_sec` starts when a whole traversal finishes. Repeated `SYSTEM CAS GC RUN` follows the same schedule. With the interval at `0`, the next fold can start a new traversal. With the list budget at `0`, the sweep pauses and keeps its cursor.

For developers: [garbage collection](/antalya/cas/architecture/garbage-collection).

## Lease timing {#mount-lease-costs}

Each server holds a mount lease in the pool and renews it every `cas_mount_renew_period_ms`. When renewals fail, the server first pauses writes, then reads. Other servers wait out the lease before they reclaim the mount lease of a dead server. The values below are local to each server. Mixed values on one pool are safe: an observer waits for the longer of its own lease and the lease the holder declares.

### The quantities {#lease-quantities}

| Name | Formula | Default on S3 |
|---|---|---|
| Connect cap | the disk's `connect_timeout_ms` (default 1000 ms) if it is non-zero and below `cas_attempt_timeout_ms`, else `cas_attempt_timeout_ms` | 1 s |
| Attempt envelope | `cas_attempt_timeout_ms` + 2 × connect cap | 7 s |
| Write reserve | 2 × envelope + `cas_lease_safety_margin_ms` | 16 s |

A disk on local object storage has no connect cap: its envelope is 5 s and its write reserve 12 s.

The disk refuses to open writable unless all three hold:

1. envelope + `cas_lease_safety_margin_ms` < `cas_mount_lease_ttl_ms`
2. `cas_mount_renew_period_ms` + 2 × envelope + `cas_lease_safety_margin_ms` < `cas_mount_lease_ttl_ms`
3. `cas_request_window_ms` > 2 × envelope (a read-only disk: > envelope)

With the defaults, rule 2 leaves 14 s of scheduling slack. The envelope must stay below 14 s. A disk `connect_timeout_ms` of `0`, or of 4500 ms or more, refuses to open. Lower the connect timeout, or raise the lease.

### Lease cutoffs: what happens when renewal fails {#lease-cutoffs}

First, a server that is alive but cannot renew its lease. Times count from the start of its last successful renewal, on S3, with a 10 s renewal period.

| Event | 30 s lease | 40 s lease (default) | 120 s lease | Rule |
|---|---|---|---|---|
| The server stops admitting writes | 14 s | 24 s | 104 s | lease − write reserve |
| It stops starting ordinary store reads | 21 s | 31 s | 111 s | lease − envelope − margin |
| It stops serving resident table refs | 28 s | 38 s | 118 s | lease − margin |
| `system.cas_pool_members` shows `Expired` | 45 s | 60 s | 180 s | lease + half of the observer's lease |
| `GC` can fence the server, at the earliest | 41.5 s | 52 s | 136 s | lease + lease / 20 + renewal period |

Second, a server that died, and another process that wants its mount lease:

| Wait | 30 s lease | 40 s lease (default) | 120 s lease | Rule |
|---|---|---|---|---|
| A restarted server claims its own old mount lease after | 36.5 s | 47 s | 131 s | lease + lease / 20 + renewal period / 2, counted from the moment the new process first reads the mount lease object, so after its start |

- Renewal and `GC` have their own admission, so work in flight can finish.
- A write pause ends after a renewal that leaves more than the write reserve.
- The restarted server polls every half renewal period, so its wait can end up to 5 s later than the table says.
- `GC` watches the lease only at the start of a round. A fence lands at a round start, after the wait, with no fixed upper bound.
- `cas_unsafe_remount_no_delay` skips the restart wait. See [experimental and unsafe](#settings-experimental).
- While a restarted server waits, its disk is not created yet and the server has not finished starting. No query reaches the disk. Code 210 `NETWORK_ERROR` with `mount lease not held` is the answer of a disk that runs and has lost its lease.

### Choosing the lease {#lease-choice}

- Keep `40000` unless you have a reason.
- `30000` recovers faster after a crash. Writes pause sooner when the store is slow.
- A longer lease, for example `60000`, tolerates a slow store or a full network link. Writes pause in every cycle when renewals steadily take more than half of (lease − write reserve): 12 s with `40000`, 22 s with `60000`.
- **Cost of a longer lease: a longer start after a hard stop.** The server waits until it is sure that its old process does not come back: 47 s with `40000`, 68 s with `60000`, 131 s with `120000`. After a clean stop there is no such wait. `GC` also fences a dead server later.
- A longer renewal period saves requests and leaves less slack. Check rule 2 above.
- The lease appears in [health](/antalya/cas/operations/health) as writes paused: the operator view and the actions are there.

## Settings of other layers {#other-layer-settings}

These keys are not `CAS` settings, but `CAS` depends on them.

| Setting | Where | Default | Meaning |
|---|---|---|---|
| `endpoint` | disk | none | Pool prefix (with `key_template`: `key_compatibility_prefix`). At most 668 bytes after macro expansion. A changed value opens another pool, a new empty one if nothing is there |
| `http_keep_alive_timeout` | disk | `5` | Seconds a connection stays open. Set `30` |
| `http_keep_alive_max_requests` | disk | `100` | Requests per connection. Set `10000` |
| `connect_timeout_ms` | disk | `1000` | Connect timeout of the S3 client. Part of the attempt envelope |
| `gcs_max_conditional_put_bytes` | disk | 1 GiB | Largest conditional non-blob `PUT` on a store with generation tokens (GCS). Blob uploads are not capped |
| `path`, `max_size` | a `type=cache` disk | none | Directory and size of the local filesystem cache. See [caches](/antalya/cas/deployment#caches) |
| `min_bytes_for_wide_part` | table | 10 MiB | Parts below it are `Compact`. See [small parts](/antalya/cas/deployment#compact-parts) |
| `execute_merges_on_single_replica_time_threshold` | table | `0` | See [merges on replicas](/antalya/cas/deployment#merges) |
| `search_orphaned_parts_disks` | table | `any` | See [below](#orphaned-parts-search) |

### Keep-alive {#recommended-keep-alive-settings}

Set `http_keep_alive_timeout` to `30` and `http_keep_alive_max_requests` to `10000` on every `CAS` disk. At the S3 default of 100 requests, `CAS` tears down and reopens a connection every 100 requests. Each closed port cycles through `TIME_WAIT`. Under sustained load this exhausts the ephemeral ports (`EADDRNOTAVAIL`) and starves the lease renewal.

### Tables with another storage policy {#orphaned-parts-search}

A table with a non-default storage policy, and no explicit `disk` setting, checks eligible disks outside its policy for parts when it loads. With the default `any`, that includes an extra `CAS` disk. A part with a valid name found there raises `UNKNOWN_DISK`. While the extra disk has no lease, the check can fail with `NETWORK_ERROR` and `mount lease not held`.

- `local` skips extra remote disks, which includes `CAS` disks on remote object storage. A `CAS` disk on local object storage counts as local: use `none` for it.
- `none` skips the extra-disk check entirely, also for local disks.

```sql
CREATE TABLE t (...) ENGINE = MergeTree ORDER BY ...
SETTINGS storage_policy = '<policy>', search_orphaned_parts_disks = 'local';
```

If startup loading already failed, restart ClickHouse after the extra disk is available again.

### Write bandwidth limits {#write-bandwidth-limits}

These limits pace the uploads of blob bodies and part files:

| Setting | Paces |
|---|---|
| `max_remote_write_network_bandwidth` | The uploads of the query |
| `max_remote_write_network_bandwidth_for_server` | Every upload of the server, also merges, mutations and moves |
| `max_network_bandwidth_for_user`, `max_network_bandwidth_for_all_users` | Uploads that run under a query, with the query's other network traffic |

**None of these limits paces the upload of a part that a replica fetches.** Limit the download instead: `max_replicated_fetches_network_bandwidth_for_server` (server) or `max_replicated_fetches_network_bandwidth` (table). This lowers only the average rate: with local staging, each part is still uploaded at full speed after its download. A change of either setting takes effect after a restart; for the table setting, `DETACH` and `ATTACH` of the table is enough. A [relink fetch](/antalya/cas/how-it-works#replica-fetch) uploads no blobs.

Manifests, refs, the catalog, the mount lease, the `GC` state and deletes are never paced. A low server-wide limit makes merges and mutations hold their queue slots longer. A stop ends such an upload: see [stopping CAS work](/antalya/cas/operations/troubleshooting#stopping-cas-work).

## Server settings {#server-settings}

These settings are server-wide, not per disk. Put them at the top level of `config.xml`, next to `<cas_log>`. Both are read at server start: restart to apply a change.

| Setting | Type | Default | Meaning |
|---|---|---|---|
| `cas_blob_upload_pool_size` | `UInt64` | `64` | Threads of the server-wide pool that uploads blobs in parallel when a part is committed. Zero is rejected |
| `cas_log_max_manifest_entries` | `UInt64` | `10000` | Most files of one manifest that a [`system.cas_log`](/operations/system-tables/cas_log) row lists in `files`. A longer list is cut and the row gets `is_files_truncated = 1`; `files_count` keeps the full count |

## Effective settings {#effective-settings}

When the disk starts, the server logs the values after defaults and limits at `Information` level:

```text
CAS disk 'cas' effective settings: cas_scratch_path=... cas_gc_enabled=1 cas_gc_interval_sec=60 ... skip_access_check=false
```

Find the last one with your disk name:

```sql
SELECT event_time, message FROM system.text_log
WHERE event_time >= now() - uptime() AND startsWith(message, 'CAS disk ''<disk>'' effective settings:')
ORDER BY event_time_microseconds DESC LIMIT 1
```

The line lists every `cas_*` disk setting in the order of the source, then `skip_access_check`. It has no endpoint and no credential. The line is written before the pool opens: confirm the mount in `system.cas_disks`. Two more lines help:

- ``CAS request budget in effect: ...`` shows the envelope and the write reserve.
- ``CAS pool `<prefix>`: reader generation 4, token dialect etag`` shows the pool format and token dialect (`etag`, `generation` or `emulated`) when the pool opens.

All pages: [overview](/antalya/cas).
