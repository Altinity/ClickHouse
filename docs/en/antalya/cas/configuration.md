---
description: 'Every disk-level and server-level setting content-addressed storage exposes.'
sidebar_label: 'Configuration'
sidebar_position: 5
slug: /antalya/cas/configuration
title: 'CAS Configuration Reference'
doc_type: 'reference'
---

# Configuration reference {#configuration-reference}

This page lists every setting. For the few that need a decision, with defaults and failure modes, see [tuning](/antalya/cas/tuning). To see which objects a pool writes, see [what is in the bucket](/antalya/cas/bucket-layout).

## The disk config block {#disk-config}

A `CAS` disk is an `object_storage` disk with `metadata_type` set to `cas` and an explicit
`cas_server_root_id`. The recommended shape layers a `type=cache` disk in front of it — the local
filesystem cache absorbs repeated reads of the same blob, while the `CAS` disk underneath stays the
single source of truth the pool's other members and GC also read from. The storage policy references
the **cached** disk, not the raw `CAS` disk directly. `http_keep_alive_timeout` and
`http_keep_alive_max_requests` are set here for the reason explained under
[recommended keep-alive settings](#recommended-keep-alive-settings):

```xml
<clickhouse>
    <storage_configuration>
        <disks>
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
            <cas>
                <volumes>
                    <main>
                        <disk>cas_cache</disk>
                    </main>
                </volumes>
            </cas>
        </policies>
    </storage_configuration>
</clickhouse>
```

`path` and `max_size` are ordinary `type=cache` disk settings (see
[external disk cache](/operations/storing-data#using-local-cache)), not `CAS`-specific — size the
cache to the working set of blobs a node reads repeatedly, not to the pool's total size. `type`,
`object_storage_type`, `metadata_type`, `endpoint`, `access_key_id`, `secret_access_key`, and the
other generic object-storage/disk keys (`path`, `name`, `region`, `use_environment_credentials`,
`readonly`, `use_fake_transaction`, and a handful more) belong to the shared disk layer, not to
`CAS` — they are accepted inside the `cas` disk's own block but are not `CAS` settings. `CAS`
validates its `cas_` namespace and leaves every other key, apart from the temporary unprefixed
aliases described below, to its relevant consumer.

The bare, uncached form — a storage policy pointing directly at the `CAS` disk, as used by
[quick start](/antalya/cas/quick-start) — remains valid and is the minimal way to try `CAS` out:

```xml
<policies>
    <cas>
        <volumes>
            <main>
                <disk>cas</disk>
            </main>
        </volumes>
    </cas>
</policies>
```

### Local object storage supports one server process {#local-single-process}

A pool on `object_storage_type = local` is for tests and development, not for production. It emulates conditional writes within one server process. Use one local CAS backend instance per physical pool path. Do not open that path through a second disk configuration or process. Sharing the path over NFS or another shared mount can violate `CAS` invariants even when the servers have different `cas_server_root_id` values. Each process keeps independent token state, and the capability probe does not test cross-process sharing. For a shared pool, use an S3-compatible store that meets the [bucket requirements](/antalya/cas/bucket-requirements). Follow the same single-process rule when using [offline tools](/antalya/cas/operations/debugging#offline-tools).

- **One filesystem.** Keep the whole pool directory on one filesystem. A blob is written to `<pool>/_tmp/` and renamed
  into `blobs/`. A rename cannot cross filesystems, and the server does not copy instead, so with `blobs/` or `_tmp/`
  on another mount every blob write fails.
- **`_tmp/` holds files being written.** A file that a stopped process left in `<pool>/_tmp/` is never used again.
  It costs only disk space; delete it by hand while the server is stopped. Keep `_tmp/` and `blobs/` separate
  real directories: do not alias one to the other or make either a symbolic link. A write through a symbolic-link
  `_tmp` is refused and nothing is written.

## Disk-level settings {#disk-settings}

The disk element is read by several components at once. `CAS` settings carry the `cas_` prefix;
every other key belongs to the object-storage or generic disk layer.

`CAS` is experimental: any setting below may change semantics, change its default, or disappear
entirely before release. Treat this table as a snapshot of the current build, not a stable contract.

| Setting | Default | Description |
|---|---|---|
| `cas_server_root_id` | — (required) | Explicit layout subtree identity; macros expand as in the `s3` `endpoint`. Anchored in the pool by a write-once owner claim — a colliding identity is refused at mount. May not contain `/`, also after macro expansion: `SYSTEM CAS DROP POOL MEMBER` selects objects by key prefix, so a member `a/b` would be drained by a decommission of `a`. A disk configured with such an id refuses to open, including one whose id already owns its owner object in the pool; see [recreating a member whose id contains `/`](/antalya/cas/operations/migration#recreate-id-with-slash) |
| `cas_scratch_path` | `<clickhouse-path>/disks/<disk_name>/cas_scratch/` | Server-local directory for temporary files. Relative paths resolve against the server data path. Even with `cas_staging_backend = s3`, CAS spills inline candidates here if a file exceeds 1 MiB or its writer cannot reserve more memory within the disk transaction's shared 16 MiB payload budget. See [local scratch space](#local-scratch). |
| `cas_gc_enabled` | `true` | Run the background GC scheduler on this disk. `false` is a debugging aid, not an operating mode: garbage then accumulates indefinitely and silently — watch `system.cas_gc_log` for round activity if you ever toggle it |
| `cas_gc_interval_sec` | `60` | Seconds between background GC rounds (≥ 1) |
| `cas_blob_hash` | `cityhash128` | Pool blob content-hash function (`cityhash128` \| `xxh3-128` \| `sha256`). Recorded in the pool at creation. A hash that the pool has not admitted is refused at mount; any admitted hash can be selected |
| `cas_blob_hash_allow_new` | `false` | Explicit opt-in to admit a new hash algorithm into an existing pool. One-way: once admitted, the pool carries both algorithms permanently |
| `cas_allow_packed_parts` | `false` | Allow creation of new `Packed` MergeTree parts on this disk. `Packed` parts are experimental and must be enabled explicitly. The decision uses the actual destination disk, not every disk in its storage policy. A `type=cache` disk inherits this capability from the wrapped `CAS` disk; set the key in the `metadata_type=cas` disk block. Existing `Packed` parts remain readable when this setting is `false` |
| `skip_access_check` | `false` | Skip the boot-time capability probe (start now, fix later). Only the preflight probe is skipped — the check that the object storage supports single-attempt conditional writes still runs on every ordinary writable start. **Not available on a writable generation-token (GCS) disk**, which refuses to mount with it: there, the probe battery is the only proof that a token-exact delete carries its generation precondition. Mount such a disk read-only if you need to defer the check |
| `cas_mount_lease_ttl_ms` | `40000` | The lease length. A server admits a write only while more than two attempt envelopes plus `cas_lease_safety_margin_ms` remain (24 s after the last renewal with defaults); every other server waits at least the TTL before fencing or reclaiming its slot (≥ 1, at most 600000 — a larger value is clamped to 10 minutes with a warning at startup, so no holder declares a longer lease). Lower values shorten recovery after this server's crash but reduce tolerance for object-storage and scheduling delays. Set `30000` for faster recovery after a crash, at the costs [below](#mount-lease-costs) |
| `cas_mount_renew_period_ms` | `10000` | Milliseconds between background mount-lease renewals (≥ 1). It must leave enough time for two attempt envelopes (a renewal write and its settlement read) and the lease safety margin before the TTL expires: `period + 2 × envelope + margin < TTL` |
| `cas_gc_snapshot_generations_to_keep` | `3` | GC snapshot generations retained. `0` is refused: set a large number instead. `1` is loaded as `2` with a warning: with one generation, a round that loses its commit can delete the generation the pool still adopts |
| `cas_gc_shards` | `1` | Blob-hash-prefix reducer shards (≥ 1). Recorded in the pool at creation. The pool keeps its recorded count, so a changed value is not a tuning knob for an existing pool. The value stored in the pool wins: a different value has no effect. A mount whose disk sets a different value logs one `WARNING` that names both values; a disk that leaves the setting out logs nothing. To use another count, create a new pool |
| `gcs_max_conditional_put_bytes` | 1 GiB | Largest conditional non-blob `PUT` on a generation-token store, including create-if-absent metadata/control artifacts and conditional replacements. Blob publication is unconditional, uses ordinary multipart, and is not subject to this cap |
| `cas_part_folder_cache_bytes` | 64 MiB | Part-folder view cache byte budget (`0` disables retention) |
| `cas_part_folder_cache_max_entries` | `10000` | Part-folder view cache entry cap |
| `cas_part_folder_cache_max_entry_bytes` | 16 MiB | Oversized part-folder views bypass retention above this size |
| `cas_manifest_decode_cache_bytes` | 128 MiB | Manifest decode cache byte budget (`0` disables) |
| `cas_gc_io_concurrency` | `48` | Bounded pool size for GC object-storage requests that run in parallel: the fold's read-ahead (checkpoints, ref logs, manifests, and the `HEAD`s of untouched `pending` rows at zero and of spared rows; a touched row at zero is read inline), the fold's deletion-intent creates (for a blob that reached zero and has no row, the create runs in one job with its `HEAD`), the orphan-manifest sweep planning reads, the `SYSTEM CAS GC REBUILD` read-ahead, the `DeleteScheduledBlobs` conditional blob `DELETE` fan-out, and the namespace janitor's batch deletes of dead ref logs and snapshots. Not covered: all other GC requests, which run on the round thread. `1` runs the covered requests sequentially. Above `1` the fold keeps up to four times this value of jobs sent whose answers it has not taken yet; at most this value run at once, and the round thread adds its open stream of the previous run and one inline request. Each `content_addressed` disk keeps its own pool of up to this many threads; `SYSTEM CAS GC REBUILD` runs as a GC round and uses the same pool. On a store with a network round trip the pool is what limits a GC round, so a larger value drains a backlog faster. On a store that is bound by its own write rate a larger value does not raise throughput. The default `48` permits three times as many concurrent pool requests as `16`, including conditional blob `DELETE`s. Set `16` to limit the pool to sixteen concurrent requests when GC and writers share a store that answers `SlowDown`. The `--concurrency` option of `cas-migrate-pool`, as in `clickhouse-disks --query 'cas-migrate-pool --concurrency 16'`, defaults to this setting. `cas_gc_read_concurrency` is rejected without an alias; use `cas_gc_io_concurrency` instead. A changed value takes effect after a server restart; a configuration reload does not apply it |
| `cas_attempt_timeout_ms` | `5000` | Budget for one HTTP attempt of a writable Native mount's control-plane requests (read, head, list, remove, conditional write, the mount-time bucket-versioning probe), at least 1. Together with the connect cap it forms the attempt envelope (`cas_attempt_timeout_ms + 2 × cap`; the cap is `cas_attempt_timeout_ms` itself when the disk's `connect_timeout_ms` is `0`, else `min(connect_timeout_ms, cas_attempt_timeout_ms)`) that the lease arithmetic reserves: one TCP connect and one TLS handshake under the cap each, send/receive bounded per socket operation by `cas_attempt_timeout_ms`. With background renewal the cadence check requires `cas_mount_renew_period_ms + 2 × envelope + cas_lease_safety_margin_ms < cas_mount_lease_ttl_ms`, which puts an effective ceiling on the frozen connect cap: under the defaults (TTL 40000, period 10000, margin 2000) the envelope must stay under 14000, so with the default attempt timeout a disk `connect_timeout_ms` of `0` or of 4500 ms or more refuses to open writable — lower the connect timeout or raise the TTL if you hit this. Blob body publication does not use this budget: its object-creating request is sent once under the disk's `request_timeout_ms`, with the connect timeout under the same cap |
| `cas_request_window_ms` | `120000` | How long one failing request keeps starting attempts, measured from the start of that request. Every request has its own window, so a series of requests is not bounded by it; the deadlines that successive requests share are the mount lease and the `--timeout` of an offline tool. The same value bounds, on its own, the wait in the catalog queue and the time after which a copy-source confirm starts no new poll pass (a pass already started, and its wait for the table's lock, finish). The read that settles an unclear write has its own window. A conditional update is decided at most 100 times, and a catalog update is submitted at most 100 times: see [updates that keep losing races](#contention-bound). A blob publication is tried at most 8 times, and its upload is under no window. Recovery of a table walks at most 8 times. At the limit the request gives up with a retryable `NETWORK_ERROR`, except when the eighth recovery walk fails: the table load then fails with that walk's own error. When a query loads a part's metadata and neither cache holds it, a `MEMORY_LIMIT_EXCEEDED` from the manifest read is not retried: the query fails at once with its own code. Another query waiting for the same part is not failed by that error: it reads the manifest again under its own memory limit. Every other manifest read, including the fresh read a write makes of a part it changes, still retries that error for the whole window. A writable disk refuses to open unless the window is larger than twice the attempt envelope (a write reserves its attempt and the read that settles it); a read-only disk, unless it is larger than the envelope. On a writable disk, the requests that tables make run under this server's mount lease, and each of their attempts also needs room left in it, so while renewals fail such a request stops when the lease runs out, even inside a longer window. Background lease renewal does not need that room. `90000` gives a 90 s window. `SYSTEM CAS GC STOP` prevents the next attempt of the catalog drain that a scheduled `GC` round runs before its fold, server shutdown that of the namespace removal of an `Atomic` table, and a killed or timed-out query prevents the next retry of a failed attempt, so a stopped request can end before its window does; an attempt in flight runs to its end: see [stopping CAS work](/antalya/cas/operations/troubleshooting#stopping-cas-work) |
| `cas_lease_safety_margin_ms` | `2000` | Startup-only margin validated against the mount lease TTL: the attempt envelope + `cas_lease_safety_margin_ms` must be strictly less than the mount lease TTL, and `cas_mount_renew_period_ms` + 2 × envelope + `cas_lease_safety_margin_ms` too, or the disk refuses to open writable |
| `cas_unsafe_remount_no_delay` | `0` | Reclaim a mount slot that carries this server's own uuid at once after a hard restart, without observing the slot's token for the lease TTL. Unsafe whenever two processes can hold the same `server_uuid` (a copied uuid file, a stalled predecessor). After such a reclaim the predecessor can still start conditional writes until its own cutoff (`confirmed deadline − cas_lease_safety_margin_ms − 2 × envelope`) or until its next renewal meets the token guard, and a request it already sent may still materialize later. Within each namespace life's ref-log stream, an append conditionally creates the slot identified by `(writer_epoch, sequence)`. Recovery uses a tombstone to close an older epoch that may have ended uncleanly. An overlapping predecessor can still overwrite a file in the same namespace life with bytes it already holds, or move a catalog entry it observed from `Live` to `Removing` while that exact entry still matches. This can lose a metadata update or leave the namespace stuck in `Removing`. Enable this setting only when external controls guarantee that at most one live process can use the same `cas_server_root_id` and `server_uuid` for the pool. |
| `cas_staging_backend` | `local` | Staging backend (`local` \| `s3`) for files that always use blob placement, such as column data and marks. The `s3` backend requires native same-store copy on writable mount. CAS attempts to delete staging objects on commit or abort. A writable S3 staging mount cleans up leftovers for the same `server_root_id` at startup. Neither step can see incomplete multipart uploads, so add an `AbortIncompleteMultipartUpload` lifecycle rule on the bucket to reclaim them. |

`cas_mount_lease_ttl_ms` and `cas_mount_renew_period_ms` are local to each server. Startup reclaim and GC's fence-out judge liveness by the mount slot's write
token holding stable on the observer's own `CLOCK_BOOTTIME` for `L + floor(L / 20) + step`. `L` is the
longer of the observer's `cas_mount_lease_ttl_ms` and the lease the holder's body declares
(`expires_at_ms − started_at_ms`; a body without stamps or with a non-positive interval declares
nothing). Startup's step is `max(1, floor(cas_mount_renew_period_ms / 2))` and GC's is
`cas_mount_renew_period_ms`, both the observer's own. GC checks only at the start of a round, so a
fence-out lands at a round start, after that wait; there is no fixed upper bound. When every server of the pool runs a build with
this rule, mixed values are safe in any order; a longer lease on one server delays recovery after that
server's crash. A server built without the rule waits only its own lease and can fence a holder that
declares a longer one while that holder can still write: see
[upgrading to the 40 s lease](#upgrading-lease-defaults) for the pin that a mixed pool must use.

A shorter TTL reduces the tolerance for object-storage delays; a shorter renewal period increases it
(renewal starts earlier) at the cost of more background traffic. With the defaults,
`cas_mount_lease_ttl_ms − cas_lease_safety_margin_ms − cas_mount_renew_period_ms − 2 × envelope =
14000` ms is the scheduling-lateness budget before the first renewal attempt of a period can begin,
where `envelope = cas_attempt_timeout_ms + 2 × cap` (7000 ms with defaults) and `cap` is
`cas_attempt_timeout_ms` when the disk's `connect_timeout_ms` is `0`, else
`min(connect_timeout_ms, cas_attempt_timeout_ms)` (1000 ms with defaults); the renewal then keeps
retrying until `confirmed deadline − cas_lease_safety_margin_ms`.

The `expires_at_ms` stamped into the mount object is a writer-stamped diagnostic used by
`system.cas_pool_members` (`lease_expiration_time`); it never
authorizes a reclaim or a GC fence-out. Local fencing is derived instead from the confirmed
request's pre-I/O `CLOCK_BOOTTIME` anchor plus the TTL.

### Local scratch space {#local-scratch}

With `cas_staging_backend = local` (the default), `CAS` stages column data files (`.bin`), mark files (`.mrk`, `.mrk2`, `.mrk3`, `.cmrk`, `.cmrk2`, `.cmrk3`), `primary.idx` at the part root, `data.packed`, and `data.packed.tmp` in local `.tmp` files in `cas_scratch_path`. It hashes the file as it writes it and can upload a new blob after the file is finalized.

- Budget for the peak sum of files staged concurrently by inserts, merges, and mutations, including finalized files still held by their transactions. Successful commit or transaction destruction attempts to remove those files.
- The default scratch directory is separate for each disk. Add the budgets of all disks whose scratch paths use the same filesystem.
- Startup creates the scratch directory and leaves existing files in place. An abrupt stop or failed cleanup can leave `.tmp` files behind.
- Any other part file is held in memory while it may still be stored inline. It moves to a local `.tmp` file in the same directory, with either staging backend, when it grows past 1 MiB or when the inline candidates of its transaction would exceed 16 MiB in memory. A file moved for the second reason can still be stored inline.

With `cas_staging_backend = s3`, these file kinds stream to `<pool-prefix>/staging/<server_root_id>/<writer_epoch>/<leaf>` while they are hashed. The first publication attempt can copy the staged object within the store when the destination blob is absent. A replacement, or a later attempt, streams from staging with a fresh envelope. Use this mode when local scratch cannot hold the peak staged volume. Inline candidates still spill to local scratch when either limit above is reached, so budget local scratch for those spills too. A writable disk configured for S3 staging fails at startup when the storage configuration does not advertise native-only copy, with `NOT_IMPLEMENTED` and a message containing `cas_staging_backend=s3 requires native-only same-store copy`.

### Updates that keep losing races {#contention-bound}

An update of a shared object that keeps losing races to other writers is retried at most 100 times, then fails with
`NETWORK_ERROR` and a message containing `did not converge`. Examples are the ref catalog under many concurrent
`CREATE` and `DROP` statements, and a hot ref. There is no total time budget for this loop: each attempt has its own
request window.

- **One lost race** on a healthy store costs one conditional write, a pause, and one read before the next attempt.
  The first lost race is retried at once. After that the pause grows by 40 ms with each race the same update loses in
  a row, up to a base of 750 ms, plus a random addition of up to a quarter of the base, so one pause lasts at most 937 ms.
  Five lost races in a row cost 400 to 500 ms of pauses. A race lost on a transport fault is paced like a fault
  instead, and the next lost race counts as a first one again.
- **A loss on a cached value:** an update may start from the last catalog this server knows, without a read. When
  that value is out of date, its write is refused and the update reads and writes again at once, with no pause and
  without counting it as a lost race. So 100 attempts can send 101 conditional writes.
- **Total at the limit:** 100 lost races cost about 100 conditional writes, about 100 reads, and 98 pauses (the first
  retry is not paced) of 66.8 s to 83.5 s in all, about 75.2 s on average. While lease renewals succeed, the count of 100 ends the loop, not the
  mount lease.
- **Worst case:** 100 slow answers, each inside its own window: about 100 request windows, more than 3 hours at the
  default `cas_request_window_ms`.
- **Earlier exits:** `KILL QUERY` or `max_execution_time` ends the loop at the next failed answer from the store.
  `SYSTEM CAS GC STOP` ends `GC`'s own catalog updates at their next attempt.

### Docker scratch-directory ownership {#docker-scratch-ownership}

**Docker.** When the shell entrypoint starts as root with default ownership handling, it creates configured disk directories and their missing parents. For a `local` disk under `<clickhouse-path>/disks/`, this can create `disks/` as root while changing ownership only within the configured disk directory. If `disks/` is not writable by the server user and ClickHouse must create `disks/<cas-disk>/` under it, disk initialization fails with a permission error. Put the sibling disk outside `disks/`, for example under `/var/lib/clickhouse/local_disks/<name>/`, or set `cas_scratch_path` to a directory the server user can create or write to:

```xml
<cas_scratch_path>cas-scratch/cas/</cas_scratch_path>
```

A relative value is anchored to the server data path, so this one becomes `<clickhouse-path>/cas-scratch/cas/`. See [local scratch space](#local-scratch).

### Lease TTL: 30 s, 40 s and 120 s {#mount-lease-costs}

The write reserve is `2 × envelope + cas_lease_safety_margin_ms` (16 s with defaults on S3, `envelope` as
above). Three cutoffs follow from the defaults, counted from the start of the last successful renewal. A server stops admitting writes one write reserve before its lease ends (24 s). It stops starting ordinary store reads one envelope and the margin before the end (31 s). It stops serving resident table refs at the margin (38 s). Renewal and `GC` have their own admission. The 40 s lease is not writable time. A local disk has no connect allowance, so its envelope is
shorter: with the default `cas_attempt_timeout_ms` 5000 and `cas_lease_safety_margin_ms` 2000 the envelope is 5 s and the write reserve 12 s, so writes stop at 28 s, reads at 33 s and resident refs at 38 s (derived, not measured).
A short-lease pause clears only after a renewal that leaves enough budget for a write.

| Effect | 30 s lease | 40 s lease (default) | 120 s lease | Source |
|---|---|---|---|---|
| Restart wait of a server that died without releasing its mount | about 43 s | 47 s plus the start time | about 138 s | 30 s and 120 s measured; 40 s derived from the threshold below |
| GC fence of a dead mount | about 103 s | 52 s at the earliest | about 224 s | 30 s and 120 s measured; 40 s derived from the range below |
| `system.cas_pool_members` shows `Expired` after | 45 s | 60 s | 180 s | Derived: expiry plus half the observer's lease TTL, here equal to the lease |
| A server whose renewals stop pauses its own writes after the start of its last successful renewal | 14 s | 24 s | 104 s | Derived: `lease − write reserve` |
| The same server starts no ordinary store read after the same start | 21 s | 31 s | 111 s | Derived: `lease − envelope − cas_lease_safety_margin_ms` |
| The same server stops serving resident table refs after the same start | 28 s | 38 s | 118 s | Derived: `lease − cas_lease_safety_margin_ms` |

The measured cells come from one test-stand run per lease, with a 10 s renewal period and a 60 s GC
interval; treat them as approximate. The restart wait is the observation threshold
`lease + lease / 20 + renewal period / 2` plus the server's own start time. The GC fence lands at a
round start, no earlier than `lease + lease / 20 + renewal period` after
the last renewal, and it has no fixed upper bound. `cas_unsafe_remount_no_delay` still skips the
restart wait.

### Enabling `Packed` parts {#enabling-packed-parts}

`Packed` parts are experimental and off by default. You enable them explicitly. Set `cas_allow_packed_parts` in the block of the `CAS` disk with `metadata_type=cas`. A
`type=cache` disk above it inherits the capability from the wrapped `CAS` disk and cannot override
it. The setting delegates the existing MergeTree part-storage choice to that disk. When it is
`true`, the usual `min_bytes_for_full_part_storage` and
`min_rows_for_full_part_storage` thresholds, together with `min_level_for_full_part_storage`, may
select `Packed`; when it is `false`, newly written parts on that destination use `Full`. `INSERT`
and merge first select a format from these thresholds and then apply the capability of the disk that
actually receives the new part. With the defaults (`0`) no part qualifies, so `cas_allow_packed_parts` alone changes
nothing. Also set `min_bytes_for_full_part_storage` above the part size you want packed.

A mutation inherits the complete format of its source part. After the destination disk is reserved,
the result may change from `Packed -> Full` when that disk does not allow `Packed`. A mutation does
not change `Full -> Packed`, either when thresholds change or when Packed capability is enabled; a
later merge may select `Packed` from the new thresholds and destination capability.

The setting controls creation, not readability. Existing `Packed` parts can still be opened,
attached, fetched, and read after the setting is changed to `false`. The setting also does not add
support for an `encrypted` disk layered over `CAS`; use object-store encryption at rest instead.

For a disk declared in server configuration, `cas_allow_packed_parts` is read when the disk object
is created. Changing it requires restarting the corresponding server; `SYSTEM RELOAD CONFIG` does
not change the capability of an existing disk object. For an inline `disk(...)`, the value is stored
in table metadata, so a restart does not change it and replacing the settings of an existing custom
disk in place is not supported.

For a rolling upgrade:

1. Keep the key absent from every server that still runs an older binary. An older binary rejects
   an unknown `cas_*` key even when its value is `false`; updated servers may keep the key absent or
   use its default `false`.
2. After every server that may open these parts can read and write the new archive layout, set
   `cas_allow_packed_parts = true` only in the underlying `metadata_type=cas` disk blocks where
   `Packed` creation is wanted.
3. Restart the corresponding servers so the new disk objects receive the capability.

Downgrade to a binary without CAS Packed support is not supported in the current MVP. Setting
`cas_allow_packed_parts = false` does not rewrite existing `Packed` parts and is not a safe downgrade
procedure. Such an older binary also rejects the unknown `cas_allow_packed_parts` key even when its
value is `false`.

### Tables with another storage policy {#orphaned-parts-search}

With sanity checks enabled and no explicit `disk` setting, a `MergeTree` table using a non-default storage policy checks eligible disks outside its policy when loading parts. With the default [`search_orphaned_parts_disks`](/reference/settings/merge-tree-settings/other#search_orphaned_parts_disks) = `'any'`, this can include an extra `CAS` disk. The check raises `UNKNOWN_DISK` if it finds an entry with a valid part name on an extra disk.

An error from the directory probe can fail the table load. During transient mount unavailability, the extra `CAS` disk can raise `NETWORK_ERROR` with a message containing `mount lease not held`.

`local` skips eligible extra remote disks, which include `CAS` disks backed by remote object storage. A `CAS` disk backed by local object storage counts as a local disk, so `local` still checks it, as it checks every eligible extra local disk; for such a disk use `none`. Parts left on extra remote disks after a policy change no longer trigger `UNKNOWN_DISK` in this check. `none` skips the extra-disk check entirely: it also skips the extra local disks, so a part left on one of them is no longer reported. Both values leave the loading of parts from policy disks in place. Final drop cleanup skips extra remote disks when the `MergeTree` storage object is available and this setting is `local`.

```sql
CREATE TABLE t (...) ENGINE = MergeTree ORDER BY ...
SETTINGS storage_policy = '<policy>', search_orphaned_parts_disks = 'local';
```

If startup loading already failed, restart ClickHouse after the extra disk is available again; see [troubleshooting](/antalya/cas/operations/troubleshooting#troubleshooting).

## Recommended keep-alive settings {#recommended-keep-alive-settings}

On a `CAS` disk, set `http_keep_alive_timeout` to `30` and `http_keep_alive_max_requests` to `10000`,
alongside the disk's other settings:

```xml
<clickhouse>
    <storage_configuration>
        <disks>
            <ca>
                <type>object_storage</type>
                <object_storage_type>s3</object_storage_type>
                <metadata_type>cas</metadata_type>
                <cas_server_root_id>{replica}</cas_server_root_id>
                <endpoint>https://example-bucket.s3.amazonaws.com/cas/</endpoint>
                <access_key_id>...</access_key_id>
                <secret_access_key>...</secret_access_key>
                <http_keep_alive_timeout>30</http_keep_alive_timeout>
                <http_keep_alive_max_requests>10000</http_keep_alive_max_requests>
            </ca>
        </disks>
    </storage_configuration>
</clickhouse>
```

The generic S3 default, `http_keep_alive_max_requests = 100`, is the whole lifetime of a
connection under `CAS`'s control-plane request rate rather than a headroom margin: every ~100
requests, a connection is torn down and recreated, and its local port then cycles through
`TIME_WAIT`. Under sustained load this churn exhausts the ephemeral port range
(`EADDRNOTAVAIL`) and starves the mount-lease renewal request. Raising the two settings above
removes that churn, with no measured cost.

## Advanced GC pacing settings {#advanced-gc-pacing-settings}

These settings control the schedule and work limits of a `GC` round. For per-round caps, `0` means
unbounded unless the table states otherwise.

Five of these caps (`cas_gc_round_intent_create_budget`, `cas_gc_round_redelete_budget`,
`cas_gc_round_ref_cleanup_budget`, `cas_gc_round_handoff_prefix_wholesale_budget`,
`cas_gc_round_outcome_entry_budget`) default to `0` (unbounded). With no cap, each of those phases
processes its whole eligible cohort in one round, so a round on a pool with a backlog can run long and
issue many requests. Such a round also delays the dead-member fence-out, which runs only at the start
of a round. One round still does not clear a backlog: a blob that gets its deletion intent in a round loses its body in a later round, and the sweep and prune caps stay finite.

A cap carries the rest of its cohort to the next round, with two exceptions. At the
`cas_gc_round_handoff_prefix_wholesale_budget` cap the rest of the generation prefix is never
revisited, so leave that key at `0`. At the
`cas_gc_round_outcome_entry_budget` cap only audit rows are dropped; the decisions and the round's
counters are unaffected, except for a shard whose log an earlier attempt of the round already wrote.

| Setting | Default | Bounds | Description |
|---|---|---|---|
| `cas_orphan_manifest_sweep_interval_sec` | `3600` | `UInt64` | Wait after a completed orphan-manifest traversal. See [clock-skew handling](#orphan-manifest-sweep-schedule). `0` means no wait |
| `cas_manifest_sweep_list_budget_keys` | `1000` | `UInt64` | Orphan-manifest sweep `LIST` budget per permitted round; `0` pauses the traversal without losing its cursor |
| `cas_manifest_sweep_delete_budget_keys` | `100` | `UInt64` | Orphan-manifest sweep candidate budget per page; `0` lists without nominating deletions |
| `cas_gc_bulk_delete_chunk_keys` | `1000` | `1`–`1000` | Upper limit of keys per conditional blob-delete request, and maximum keys per ordinary batch of [deletion intents](#gc-intent-delete-request-size), owner-removed manifests, covered ref logs and snapshots, or dead ref logs and snapshots. Each uses the storage limit for that operation. Conditional blob-delete requests start at `cas_gc_blob_delete_initial_chunk_keys`; see [blob-delete request size](#gc-blob-delete-request-size). `1` makes every conditional blob-delete request one key. S3 uses one key per conditional blob delete unless the writable mount's probe verified per-key `ETag` conditions |
| `cas_gc_blob_delete_initial_chunk_keys` | `8` | `1`–`1000` | Keys per conditional blob-delete request a GC instance starts from. Above `cas_gc_bulk_delete_chunk_keys`, the storage limit or `max(1, cas_gc_blob_delete_max_keys_in_flight / workers)` of a wave, that bound is used. Trial rounds on waves of at least 8 workers move the size; see [blob-delete request size](#gc-blob-delete-request-size). Set `1` for a store where a batch costs more per key than single deletes and GC waves are too small for trial rounds. A value outside the bounds is refused at startup |
| `cas_gc_blob_delete_max_keys_in_flight` | `3072` | at least `1` | Total keys one GC instance keeps in concurrent conditional blob-delete requests. A wave divides it by its workers, at least 1 key per request; see [blob-delete request size](#gc-blob-delete-request-size). The default comes from AWS S3, which refused whole requests above about 4000 keys in flight in a test on one fresh prefix. Raise it for a store that takes more, lower it when the store answers `SlowDown`. `0` is refused at startup |
| `cas_gc_round_intent_create_budget` | `0` | `0` = unbounded | Deletion-intent creates per round, summed over every GC shard and counted when a create is sent. The creates of a round run concurrently, at most `cas_gc_io_concurrency` at a time. A blob over the cap stays a `candidate` and its intent is created in a later round. When a round sends the whole cap, the next round resumes after the last key that was sent, so a key whose create cannot be confirmed does not starve the keys behind it: with `B` as the cap and `N` candidates, every candidate gets a create within `ceil(N / B) + 1` rounds that commit. The resume position is kept in memory: a new GC leader starts from the first key |
| `cas_intent_sweep_list_budget_keys` | `999` | `1` to `999` | Keys of `blob-intents/` one GC round lists to find intents that have no GC row, in one `LIST` response. A value outside the range is refused at startup |
| `cas_gc_round_redelete_budget` | `0` | `0` = unbounded | Untouched `pending` rows whose body `HEAD` one GC round sends, summed over every GC shard; this bounds the round's body deletes. A touched `pending` row that moves to `standing` also takes a slot. A row keeps its slot when it is carried after the `HEAD`. When a round uses the whole cap, the next round resumes after the last row that took a slot, so a row carried in every round does not starve the rows behind it; a round whose destructive work is suppressed keeps the position. The resume position is kept in memory: a new GC leader starts from the first row |
| `cas_gc_round_sweep_namespace_budget` | `20` | `0` = unbounded | Distinct namespaces per orphan-manifest sweep page whose protection view may be built |
| `cas_gc_round_sweep_recovery_op_budget` | `5000` | `0` = unbounded | Committed-tail ref-log `GET`/decode operations the orphan-manifest recovery walk may spend per round |
| `cas_gc_round_ref_cleanup_budget` | `0` | `0` = unbounded | Ref-object cleanup cap for covered log and snapshot deletes per round |
| `cas_gc_round_prefix_wholesale_budget` | `20000` | `0` = unbounded | Generation-prefix wholesale-delete object cap during pruning per round |
| `cas_gc_round_handoff_prefix_wholesale_budget` | `0` | `0` = unbounded | Post-`CAS` hand-off generation-prefix reclaim cap per round, reserved separately so pruning cannot starve the one-shot hand-off. At the cap the rest of the prefix is never revisited, and nothing reclaims it. Leave it at `0` |
| `cas_gc_round_outcome_entry_budget` | `0` | `0` = unbounded | `GcOutcomes` entry cap across the re-delete/spared audit log per round. At `0` the audit log of one shard is still limited: rows are dropped once a conservative estimate of its size reaches 128 MiB per round, so the written log is smaller (about 52 MiB with 34-character S3 ETags and a 128-bit hash). Deletes are unaffected |

GC reads the S3 disk's `objects_chunk_size_to_delete` limit when it starts the blob deletes of a shard.
If the limit falls below the number of keys in a prepared chunk before GC sends it, the request fails
with `LIMIT_EXCEEDED` and the round fails. The next round uses the new limit.

### Blob-delete request size {#gc-blob-delete-request-size}

GC sends conditional blob deletes in requests of `cas_gc_blob_delete_initial_chunk_keys` keys, 8 by default. On a
large wave, trial rounds move the size to one with a lower time per key. The size is kept per GC instance between
rounds, and every worker of a shard uses it. `T` is `cas_attempt_timeout_ms`.

- **Bound.** A shard runs `min(cas_gc_io_concurrency, rows)` workers. No request carries more than
  `cas_gc_bulk_delete_chunk_keys`, the storage limit, or `max(1, cas_gc_blob_delete_max_keys_in_flight / workers)` keys, with integer division. A
  larger size is used as that bound: 64 keys with 48 workers.
- **Even split.** Each pass of one request per worker splits the keys not yet sent evenly: a regular request carries
  at most `ceil(keys left / requests left in the pass)` keys. So a shard with fewer keys than one request of the
  current size per worker sends one smaller request per worker.
- **Bad answer.** The store answered after more than `T / 2`, returned a retryable error for some keys, or failed the
  whole request with a retryable error: a timeout, a lost connection, a 5xx such as `SlowDown` or `ServiceUnavailable`,
  HTTP 429, an incomplete reply, or a reply with an error for every key. A one-key request that still fails this way
  after its retries is a bad answer too, and its key fails for this round. A failure that a retry would repeat, such
  as a refusal, is not a bad answer: it changes neither the size nor the ceiling.
- **Trial round.** A wave runs trial rounds only when, at its start, it has at least 8 workers and its keys fill
  `4 × (workers × size + larger + 1)`: four passes at the current size plus four requests of each tried size. The
  wave keeps this decision: a wave refused at its start runs no round, even after a bad answer lowers the size. Each
  round also starts only when the keys left fill that amount at the current size. A round
  tries 4 times the current size, within the bound, and one key. It skips a tried size that equals the current size
  or is above the ceiling. At most two requests of each tried size are in flight, and only when a worker's even share
  and the keys waiting next fill one; the other workers send the current size.
- **Verdict.** A round ends when each tried size has 4 answers and 8 regular requests of the whole current size, taken
  during the round, were answered in time. A round takes 4 requests of each tried size and no more while it waits
  for these answers. The tried sizes'
  time per key is compared with that of all the regular requests of the whole current size taken and answered during
  the round. A tried size wins when it takes at most 80%
  of the regular time per key. When both win, the lower time per key wins, the larger size on a tie. A zero sum of
  time or keys gives no verdict. A win moves the size and the next round starts at once; otherwise the next round
  starts after 256 regular requests answered in time. When no bad answer or recovery request changed the size since
  the last win, a win that moves the size the other way counts as no win until 256 regular requests were answered in
  time since the last win. A change of the ceiling alone, such as the end of a hold, does not end this wait.
- **Ceiling.** A bad answer sets a ceiling at the last size that worked below the request: the current size for a
  trial of the larger size or a recovery request, the size a round moved from for a request of the size it moved to, and a quarter of the
  request's keys, at least 1, for any other request. A request shorter than the current size counts too. The ceiling
  only goes down. The size drops to the ceiling, a running round ends, and the ceiling holds for 256 regular requests
  answered in time. Each bad answer makes the next hold four times longer, up to 4096; 256 regular requests answered
  in time above the last removed ceiling bring the length back to 256.
- **End of a hold.** The ceiling goes away and a running round ends. A wave with trial rounds keeps its size and tries
  larger ones in its next rounds. In a wave without trial rounds, one worker sends a recovery request of
  `cas_gc_blob_delete_initial_chunk_keys` keys, within the bound, while the others keep the lowered size. Every worker
  uses the size of that request once it is answered in time; a bad answer starts the next, longer hold. A failure
  that a retry would repeat sets no ceiling, and the next recovery request waits as long as the next hold would last.
  So a store that refuses the configured size gets one recovery request per hold.
- **Keys sent again.** When the whole request fails, its keys go back to the queue and are sent in requests of at
  most half its keys. When the store answered some keys, they are recorded and only the others go back to the queue.
- **Request sent before the last change of the size or the ceiling**, answered or failed, changes nothing. A regular request
  taken before a round started, or shorter than the current size, is no sample of the round.
- **End of a wave.** A running round ends without a verdict. The size, the ceiling, the hold and the pause before the
  next round stay: regular requests answered in time in the next wave count toward the same pause.
- **One key per request.** When the limit is one key, no round runs and no answer sets or lowers the ceiling. A hold
  from an earlier wave still counts down, and its end removes the ceiling.

Known limits:

- The trial figures (4 answers per tried size, 4 times the size, 80%) are fitted to AWS S3 and RustFS. A store with a
  different cost curve may keep a size that is not its best.
- `cas_gc_blob_delete_max_keys_in_flight` keys in flight is a target for one wave. Other traffic on the store is not counted. It is not a hard cap: each worker gets at least one key, so a value of `1` can still allow `cas_gc_io_concurrency` (48 by default) one-key requests at once. Lower `cas_gc_io_concurrency` too when the store has a hard limit.
- A store that refuses a size only when every worker sends it passes the trial requests, at most two in flight. The
  size moves up, the first bad answer brings back the size it moved from, and each such move holds four times longer,
  up to 4096 requests.
- A size that is cheap for two trial workers and dear for all of them makes the size move back and forth. Each turn
  of direction waits for 256 regular requests answered in time since the previous move; moves in one direction do
  not wait.
- A wave with fewer than 8 workers or too few keys runs no trial round, so it cannot move the size by itself. Set
  `cas_gc_blob_delete_initial_chunk_keys` to 1 for a store where a batch costs more per key than single deletes and
  GC waves are that small.

A request of two or more keys is sent once. A request of one key retries as other requests do. A failure that a resend
cannot fix is final for the keys it left unanswered: a failed one-key request, a refusal such as `AccessDenied`, a
credential error, `LIMIT_EXCEEDED`, or a local error. The other keys are still sent. A delete marker, a stop of the
round, a refused admission and an internal error (`LOGICAL_ERROR`) end the shard's deletes: GC sends no new request.
Either way GC counts every row not deleted as failed and fails the round after the other requests end.

If the IO pool refuses to start a worker, the workers already started send every key, and the round still fails.

A GC instance starts at `cas_gc_blob_delete_initial_chunk_keys` with no ceiling; both are kept between rounds. The
`delete_blob_keys_per_chunk` and `delete_blob_keys_ceiling` phase metrics show the size and the ceiling at the end of
the `DeleteScheduledBlobs` phase. `delete_blob_throttle_answers` counts the attempts answered with `SlowDown`,
`ServiceUnavailable` (HTTP 503), HTTP 429 or `Throttling`. `delete_blob_wave_microseconds` is the wall time of the
blob deletes. GC logs each size change and each end of a hold at debug level. Per shard, it logs one warning with the
number of requests whose unanswered keys went back to the queue, one warning when bad answers lowered the ceiling,
naming the first, and one warning for the requests that failed for good, naming the first.

### Deletion intent request size {#gc-intent-delete-request-size}

GC deletes intents in order, one request at a time on the round thread. The initial request size is the smaller
of `cas_gc_bulk_delete_chunk_keys` and the storage limit for ordinary batch deletion. The settings for conditional
blob deletes do not affect intent cleanup.

After a retryable storage failure, GC can retry a shorter prefix of the same keys within the original retry
window. GC advances only past confirmed keys. A slow success can reduce the size of subsequent requests.
If the backend does not support batch deletion, GC sends single-key requests in order.

The same GC instance keeps the learned request size and any temporary ceiling across successful and failed
rounds. Each round selects eligible intent keys again. After enough successful requests, GC can try a larger
batch within the current storage limit. The [`delete_intent_*` metrics](/operations/system-tables/cas_gc_log)
report the regular size and ceiling at the end of the send.

### Orphan-manifest sweep schedule {#orphan-manifest-sweep-schedule}

The first eligible traversal starts on the next ordinary GC fold. Once started, it continues in bounded
pages on subsequent ordinary folds without waiting for `cas_orphan_manifest_sweep_interval_sec`
between successful pages. The interval
starts after the traversal's completion is committed. Completion means reaching the end of the key
space, not that every later manifest-body deletion succeeded. Repeated `SYSTEM CAS GC RUN` commands
respect the same schedule. Setting the interval to `0` allows another traversal on the next eligible
fold; setting the `LIST` budget to `0` pauses progress. Fold timing follows ref-log changes,
pending blob deletes, candidates due for an intent, and the ordinary bounded deferral.
An idle pool defers eight invocations by default before
each fold, including folds that start or continue a traversal.

A manifest can remain in storage for longer than the configured interval. For example, the sweep
may pass a manifest while its writer's build is still active. If the writer then stops before
`precommitAdd` records an owner for that manifest, the sweep will revisit the key after it finishes
the current traversal, waits for the interval, and reaches the key in the next traversal.

A zero wall-clock sample near commit allows page progress while preserving the previous completion
timestamp. If no completion time is known, the next traversal can start on the next ordinary fold. A later
completed traversal with a positive clock sample establishes the interval again.

With a positive clock reading, the next ordinary fold may start a new traversal if the saved
completion time is more than one interval ahead of the GC leader's clock. A zero clock reading at
the scheduling decision keeps waiting when the interval is positive, a completion time is known,
and the cursor is empty.

When destructive work is suppressed, the traversal's cursor and timestamps remain unchanged.
An exception while planning the page, writing the fold seal or pruning old generations fails the
round without committing traversal progress. A conflicting round-state `CAS` also leaves that
progress uncommitted. After an unknown write outcome, the next invocation reads `gc/state` to
determine the accepted cursor. The next ordinary fold resumes from that cursor. Ref-log changes
and pending work on blob deletion intents can cause that fold to run sooner. The fold thresholds are internal
values, not additional disk settings.

Normal blob reclamation and cleanup of manifests whose owners were removed keep their own GC rules;
the hourly interval applies to the orphan-manifest traversal.

During a rolling upgrade within pool generation 4, set `cas_orphan_manifest_sweep_interval_sec` explicitly only after
all servers that read the disk configuration support it. Older versions reject the unknown setting
when loading the disk. An older GC leader preserves `manifest_sweep_cursor` when rewriting
`gc/state`, but omits `orphan_manifest_sweep_completed_at_ms`. A newer leader resumes an unfinished
traversal from that cursor. If the cursor is empty, the missing timestamp makes a new traversal
eligible on the next ordinary fold, even if the previous traversal completed recently.

### Protocol version and retired settings {#protocol-version}

A pool at generation 4 uses the [deletion-intent protocol](/antalya/cas/architecture/blob-protocol).
This build requires generation 4 when opening a pool. Servers that only support earlier protocol
generations refuse a generation 4 pool. Builds that support generation 4 can share the pool during
the [sweep schedule rollout](#orphan-manifest-sweep-schedule). An older pool is converted once, offline,
by `clickhouse-disks --query 'cas-migrate-pool'` with every server of the pool stopped; see
[migrating a pool to generation 4](/antalya/cas/operations/migration).

Two settings are retired. They stay declared so existing configurations still load, and the server logs a warning
per disk at start when either is set, whatever the value:

| Setting | Effect |
|---|---|
| `cas_gc_meta_pool_size` | None: `GC` writes no per-blob metadata objects |
| `cas_gc_round_graduation_budget` | Its value applies to `cas_gc_round_intent_create_budget` when that is not set; when both are set, `cas_gc_round_intent_create_budget` wins. The warning names `cas_gc_round_intent_create_budget` |

Every open of a pool logs one line with the pool's reader generation and token dialect:
``CAS pool `<prefix>`: reader generation 4, token dialect etag``. The dialect is `etag`, `generation` or `emulated`. A
pool that opens with another dialect than the one it recorded is refused.

## Migration from unprefixed keys {#migration-from-unprefixed-keys}

The unprefixed spelling of a `CAS` setting is accepted and reported at server startup. It
will stop being accepted; update configurations to the `cas_` names in the table above.

Two keys deliberately remain unprefixed: `skip_access_check`, shared with the generic disk layer,
and `gcs_max_conditional_put_bytes`, an S3 client setting. The server-level
`skip_access_check` flag skips the generic disk access check, while the `CAS` capability probe is
governed by the disk's own `skip_access_check` key.

## Choosing `cas_blob_hash` {#choosing-blob-hash}

`cas_blob_hash` is fixed at pool creation, so pick it deliberately. `cas_blob_hash_allow_new` is the
escape hatch — it admits a second algorithm into an existing pool's `algos_used` rather than
requiring a fresh pool.

| Algorithm | Pick it for | Trade-off |
|---|---|---|
| `sha256` | Users who do not trust each other insert data | Resists a deliberate attacker; 32-byte digest, so manifests are larger. Measure the insert speed on your CPU |
| `xxh3-128` | Trusted inserters only | 16-byte digest; not collision-resistant against an attacker |
| `cityhash128` (default) | Trusted inserters only | 16-byte digest; not collision-resistant against an attacker |

## Upgrading to the 40 s lease and request window defaults {#upgrading-lease-defaults}

Compared with older builds, these defaults move:

- `cas_mount_lease_ttl_ms` moves from `30000` to `40000`. The wait after a hard restart grows with it,
  from about 43 s to 47 s plus the start time (see [the lease costs](#mount-lease-costs)).
- The request window moves from a fixed 90 s to `cas_request_window_ms`, default `120000`. Recovery of a
  ref table has no time budget: it walks at most 8 times.
- The four `cas_gc_round_redelete_budget`,
  `cas_gc_round_ref_cleanup_budget`, `cas_gc_round_handoff_prefix_wholesale_budget` and
  `cas_gc_round_outcome_entry_budget` caps move from `5000` to `0` (unbounded). The first rounds of an
  upgraded leader can run long on a backlog and delay the fence-out of dead mounts; see the budget list
  above.

A server that runs with default settings therefore changes its lease when it is upgraded.

**Pin the lease while the pool has older builds.** A build without the declared-lease rule (before
`v26.6.8.20003`; in the 26.8 line, before the merge of
https://github.com/Altinity/ClickHouse/pull/2805) waits only its own lease before it fences or reclaims a mount.
Before you upgrade any server of a pool that still has such a build, you must set
`cas_mount_lease_ttl_ms` to `30000` on every upgraded server. Remove the pin only after every server of
the pool runs a build with the rule.

**What happens without the pin.**

- A 40 s holder's writes pass its own lease check up to 24 s after the start of its last successful
  renewal (the lease minus the 16 s write reserve).
- An older server's GC fences that holder after 30 s + 5 % + its own renewal period of stalled
  renewals: 41.5 s with a 10 s period, after the holder's lease ends. With a renewal period below 8.5 s
  the fence lands inside the holder's lease.
- An older build started on the holder's own `server_root_id` after a hard kill reclaims the slot after
  30 s + 5 % + half its renewal period: 36.5 s with a 10 s period, inside the holder's lease.
- The holder learns of a fence or a reclaim only at its next renewal, which the store refuses. New writes
  stop 24 s after its last renewal; a request admitted before then can still land, and the store may apply a sent request after its envelope: the reserve does not bound late delivery.
- Its ref-log appends, catalog writes and checkpoint writes in that window are conditional, but the
  store refuses one only if another writer changed the same key first; the fence changes none of these
  keys. Blob publication has no store precondition, and namespace files are written without looking at
  the stored content.
- The pool treats the holder as gone while it can still write, so the writes of that window are not
  protected by the lease. Nothing destructive in GC keys off the fence itself, but other servers treat
  the fenced slot as terminal: a server that opens one of the holder's unfinished namespace creations may
  take it over, a `DROP` may cancel it, and `SYSTEM CAS DROP POOL MEMBER` accepts the slot.
- No test covers this case.

**Pools where every server has the rule.** The fence-out and the startup reclaim wait the longer of the
observer's own lease and the lease the holder declares, so mixed values are safe there.

**The request window key.** `cas_request_window_ms` is unknown to older builds, which refuse to load
the disk with `UNKNOWN_SETTING`. Set it only after every server that reads the configuration runs a
build that knows the key, and remove it before a downgrade.

**Long attempt envelopes.** A writable disk opens only when `cas_request_window_ms` is larger than
twice the attempt envelope, so with the default window an envelope of 60 s or more refuses to open.
At the default 40 s lease the cadence check already keeps the envelope below 14 s; this bites with a
raised `cas_mount_lease_ttl_ms`. Raise `cas_request_window_ms` above twice the envelope after the
upgrade, or lower `cas_attempt_timeout_ms` or the disk's `connect_timeout_ms`.

## Upgrading a pool from 26.6.x {#upgrading-from-26-6}

A 26.8 server renames a committed part with one ref-log `Move` record (`cas_log` event `RefMove`); a 26.6.x server cannot read such a record. The pool records the minimum reader generation it requires (`min_reader_generation`). A pool created by this build starts at generation 4. A mount never changes the value: only `clickhouse-disks --query 'cas-migrate-pool'` raises it, with every server and every tool of the pool stopped. A build that uses blob deletion intents refuses a pool below generation 4 at every open; convert it as described in [Migrating a pool to generation 4](/antalya/cas/operations/migration#migrate-generation-4). For 26.6.x servers the point of no return is step M6, which raises the reader floor to 3: after it a 26.6.x build cannot open the pool, even if a later step fails. See [Points of no return](/antalya/cas/operations/migration#migrate-generation-4-no-return).

Upgrade order: stop every 26.6.x server that mounts the pool, run the tool, upgrade the servers to 26.8, then start them. There is no per-server switch and no mixed-version operation. A 26.6.x server that stays up after the tool raised the floor cannot re-mount the pool on its own: after a lost mount lease or fence it stays unmounted until it is upgraded.

Replication while the versions are mixed: fetch-by-relink is off in both directions, and a fetch from a 26.8 server into a 26.6.x replica can fail. A 26.6.x server advertises replication protocol version 11 and offers a relink only to a receiver that advertises 11; a 26.8 server advertises 10 plus the `relink_confirm` capability and offers a relink only to a receiver that sends the capability. Neither side offers the other a relink, so every fetch between them moves the part bytes. The byte fetch into 26.6.x can fail: 26.8 sends `invalidated_system_columns.txt`, which a 26.6.x receiver counts into the checksums; the replication queue retries until both sides run 26.8. This window exists only when the upgrade order above is not followed.

What a 26.6.x server does if it meets a migrated pool: it refuses to mount after a restart (`UNKNOWN_FORMAT_VERSION` at startup: `CAS pool meta: pool requires reader generation 4 but this build supports at most 1`), and its GC is refused once the tool has rewritten `gc/state`. An already mounted 26.6.x server keeps serving what it recovered and reclaims nothing. Fetch-by-relink is protected by namespace ownership and the mount fence, not by the log version. No data is deleted or lost. Downgrading a migrated pool is not supported.

## Upgrading the snapshot generation setting {#upgrading-snapshot-generations}

The disk rejects `cas_gc_snapshot_generations_to_keep = 0` and refuses to load. To keep many generations, choose a large positive number before you upgrade. The diagnostic tools open the pool through the same configuration, so they refuse a configuration with `0` too.

`1` is accepted with a warning and acts as `2`.

Set `2` or more on every server that can be GC leader before the first upgraded server joins. An older server still configured with `1` can prune the generation the pool has just adopted, and an upgraded server then reports the missing seal as damage.

## Reading the effective settings of a running disk {#effective-settings}

When the disk starts, the server writes one line at `Information` level, with the values after defaults and limits are applied:

```text
CAS disk 'cas' effective settings: cas_scratch_path=... cas_gc_enabled=1 cas_gc_interval_sec=60 ... skip_access_check=false
```

Find it with `SELECT event_time, message FROM system.text_log WHERE event_time >= now() - uptime() AND startsWith(message, 'CAS disk ''<disk>'' effective settings:') ORDER BY event_time_microseconds DESC LIMIT 1`, with your disk name. Older lines of earlier starts stay in the table, and `LIKE` would treat an underscore in a disk name as a wildcard. The line lists every `cas_*` disk setting in this table, in the order of the source. It does not list the endpoint, any credential or the generic disk key `readonly`, which is read by the disk, not by this settings object. The request budget derived from some of these values has its own line, `CAS request budget in effect`. A change in the configuration file takes effect after the next start of the server. The line is written when the disk is created, before the pool opens: confirm a successful mount in `system.cas_disks` as well.

## Server-level settings {#server-settings}

These settings are process-wide rather than scoped to one disk block.

| Setting | Default | Description |
|---|---|---|
| `cas_blob_upload_pool_size` | `64` | Size of the dedicated server-wide thread pool used to upload blobs in parallel when committing a `CAS` part. Zero is rejected: the pool must have at least one thread |
| `cas_log_max_manifest_entries` | `10000` | Most files of one manifest a [`system.cas_log`](/operations/system-tables/cas_log) row lists in `files`. A longer list is cut and the row gets `is_files_truncated = 1`; `files_count` keeps the full count. Read when a content-addressed disk starts |

## Write bandwidth limits {#write-bandwidth-limits}

These limits pace the uploads of blob bodies and part files:

| Setting | Paces |
|---|---|
| `max_remote_write_network_bandwidth` | The uploads of the query |
| `max_remote_write_network_bandwidth_for_server` | Every upload of the server, also merges, mutations and moves |
| `max_network_bandwidth_for_user`, `max_network_bandwidth_for_all_users` | Uploads that run under a query, together with the query's other network traffic that these limits count |

Part manifests, refs, the catalog, the mount lease, the GC state and deletes are never paced by these limits.

A request that the S3 client sends by itself during an upload may be throttled with the upload. Two such requests
are a token request with `http_client = gcp_oauth` and the bucket region lookup of a client that has not sent a
request yet.

After an upgrade, a server that already has one of these limits set starts to pace `CAS` uploads. A low server-wide
limit makes merges and mutations hold their queue slots longer while they upload. A stop ends such an upload; see
[stopping `CAS` work](/antalya/cas/operations/troubleshooting#stopping-cas-work).

## `SYSTEM CAS` commands {#system-commands}

`SYSTEM CAS GC RUN`, `SYSTEM CAS GC STOP`, `SYSTEM CAS GC START`, `SYSTEM CAS GC REBUILD`,
`SYSTEM CAS FSCK`, `SYSTEM CAS FORGET`, and `SYSTEM CAS DROP POOL MEMBER '<server_root_id>' FROM
DISK '<disk>'` operate on a mounted `CAS` disk. Introspection lives in `system.cas_log`,
`system.cas_gc_log`, `system.cas_gc`, `system.cas_disks`, and `system.cas_pool_members`.
