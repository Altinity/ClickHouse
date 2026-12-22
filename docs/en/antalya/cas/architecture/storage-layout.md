---
description: 'S3 key layout and on-disk text-object formats used by the content-addressed storage (CAS) MergeTree disk backend.'
sidebar_label: 'Storage layout'
sidebar_position: 2
slug: /antalya/cas/architecture/storage-layout
title: 'CAS Architecture — Storage Layout'
doc_type: 'reference'
---

# CAS architecture — storage layout {#storage-layout}

:::note
This page is for developers of CAS. To run CAS you do not need it. Start at the [overview](/antalya/cas).
:::

Every key in a pool is built by one class, `Cas::Layout` (`Formats/CasLayout.h`), which owns
exactly the pool prefix. Every persisted object has a one-line JSON envelope header. Decode by type:
control-plane bodies are JSON Lines — one JSON object per line, sorted where the object is a log
or a set of entries — some types are zstd-compressed (`.zst`), and blobs and part manifests carry a raw
payload zone after a text descriptor (`Formats/README.md`; see [Envelope format](#envelope-format) below). An
uncompressed object can be read with ordinary line-oriented tools while debugging, `cas-inspect` decodes the layouts it recognizes (not `_pool_meta` or `cas/ref_catalog`). Format changes follow the [compatibility position](/antalya/cas#status). A new optional field is a plain key,
and an old reader skips it. A field that changes a reader's decisions is written with the `!`
prefix, and an old reader fails with `UNKNOWN_FORMAT_VERSION` instead of half-reading the object.

## Key table {#key-table}

For the operator view of the same keys, see [what is in the bucket](/antalya/cas/bucket-layout). All key patterns are shown under the pool prefix. A **namespace** is the opaque per-table string under which one `MergeTree` table's part manifests and ref history live. For a live table it is the table's canonical disk path (`store/<xx>/<uuid>`, `@cas@`-marked) prefixed by the owning server's `server_root_id`. A `FREEZE` backup gets its own `<server_root_id>/shadow/<backup>/…` namespace under that root. `Cas::Layout` validates a namespace's shape and never interprets its contents.

Code names and user terms: `life_id` is the physical identity of a namespace, which the catalog (`cas/ref_catalog`) maps to the table's namespace. `server_root_id` is the server id. A `blob-intents/` object is a deletion intent. `ch128` in a key is the `cityhash128` hash algorithm.

| Key pattern | Object | Codec | Writer |
|---|---|---|---|
| `_pool_meta` | pool identity + floors | `cas_pool_meta` | pool create/admit |
| `cas/ref_catalog` | catalog of the tables of the pool | `cas_ref_catalog` | catalog update on `CREATE TABLE` and `DROP TABLE` |
| `blobs/<algo>/<hex[0:2]>/<hex>` | blob envelope + payload | `cas_blob` | uploads |
| `blob-intents/<algo>/<hex[0:2]>/<hex>/<dialect>/<tag-hex>` | deletion intent of one body incarnation | `cas_blob_intent` | GC |
| `cas/ns/stream/<life_id>/_log/<epoch-hex>-<seq-hex>.zst` | ref transaction log | `cas_ref_log` | writer commit path |
| `cas/ns/stream/<life_id>/_snap/<epoch-hex>-<seq-hex>.zst` | complete ref table snapshot | `cas_ref_snap` | writer/GC fold |
| `cas/ns/state/<life_id>/_ckpt` | mutable per-life checkpoint | `cas_ref_ckpt` | namespace creation, snapshot publication, generation 3 stamp |
| `cas/ns/state/<life_id>/_files/<relative-name>` | namespace-owned verbatim file | — (raw passthrough) | upper layers |
| `cas/manifests/<namespace>/<epoch-hex>-<seq-hex>/<ordinal>.zst` | part manifest | `cas_part_manifest` | part build |
| `gc/state` | GC state (incl. GC lease) | `cas_gc_state` | GC |
| `gc/hb` | GC leader heartbeat | `cas_gc_hb` | GC |
| `gc/maintenance_state` | cursor of the namespace janitor | `cas_gc_maintenance_state` | GC (namespace janitor) |
| `gc/gen/<gen>/attempt/<att>/fold_seal` | fold seal (deterministic) | `cas_fold_seal` | GC |
| `gc/gen/<gen>/attempt/<att>/fold_stats.zst` | advisory pool statistics of the fold | `cas_fold_stats` | GC |
| `gc/gen/<gen>/attempt/<att>/blob_target/<shard>/<seq>` | GC source-edge run segment | `cas_run` | GC |
| `gc/gen/<gen>/attempt/<att>/outcomes/<round>/<shard>.zst` | GC outcome log | `cas_gc_outcomes` | GC |
| `gc/server-roots/<server_root_id>/owner` | server-root owner singleton | `cas_owner` | mount |
| `gc/server-roots/<server_root_id>/epoch` | server-root epoch singleton | `cas_epoch` | mount |
| `gc/server-roots/<server_root_id>/mount` | mount lease (incl. `min_active_build_sequence` watermark) | `cas_mount_lease` | mount |
| `roots/<key>` | loose mountpoint object, verbatim | — (never interpreted) | upper layers |
| `staging/<server_root_id>/<writer_epoch>/<leaf>` | S3-native upload staging scratch | — | writer of that server root |
| `_probe/<u128hex>/…` | scratch objects of the startup capability probe, under one random prefix per mount | — | probe, on a writable start |
| `blob-intents/_probe/…` | scratch object of the same probe under `blob-intents/` | — | probe, on a writable start |
| `_tmp/<hex>.publish-<uuid>.tmp` | blob body being written on local object storage, renamed into `blobs/` when complete | — | writer; the writer removes it when the write fails. A leftover of a stopped process stays until deleted by hand |

`blob-intents/` holds the [deletion intents](/antalya/cas/architecture/blob-protocol#deletion-intent):
the first four segments mirror the blob's own key, and `<dialect>/<tag-hex>` is the lowercase hex of the
body's token, as the pool's token dialect (`etag`, `generation` or `emulated`, recorded in `_pool_meta`)
renders it. Only `GC` and `cas-migrate-pool` create intents, and only `GC` deletes them. A key is at most 1024 bytes and the part after the blob key reserves 356 of them, so the pool prefix is at most 668 bytes. Pool creation and `cas-migrate-pool` refuse a longer prefix with `BAD_ARGUMENTS`.

`<algo>` is `ch128`, `xxh3`, or `sha256` — the hash algorithm is a path segment because one pool may
legally hold blobs under several algorithms at once. `<hex[0:2]>` is a flat two-character S3 key
shard for request-fan-out, unrelated to the separate `cas_gc_shards` GC-internal reduction fan-out
(which appears only inside `gc/gen/…` keys and routes by the digest's high 64 bits, read
big-endian). Discovery LISTs use fixed prefixes: `cas/ns/stream/`, `cas/ns/`, `cas/manifests/`,
`blobs/` (deliberately without the algorithm segment, so one recursive LIST covers every
algorithm), `blob-intents/`, `roots/`, `gc/server-roots/`. `staging/` is a top-level sibling that no GC LIST ever
touches. The owning server sweeps it at its next writable start with `cas_staging_backend = s3`, and `SYSTEM CAS DROP POOL MEMBER` drains it. `_tmp/` is outside every discovery LIST too.

## Envelope format {#envelope-format}

Every persisted CAS metadata object is text: a header line, a body, and an optional trailer.

```
{"type":"cas_<object>","v":N}          <- header line, always present
<body>                                  <- one JSON object, sorted NDJSON records,
                                            or a descriptor + raw payload zone
{"n":…}                                 <- optional trailer (record/entry count)
```

`v` is the only version field. It is the [compatibility generation](#generations) the object needs: `1` for most objects; `2` for a ref log that holds an owner move; `3` for a ref log that carries `!next_epoch` or the `!prev_epoch`/`!prev_seq` backlink, and for each `_ckpt` the code writes; `4` for `gc/state` and for every deletion intent. A reader whose ceiling is below `v` rejects the object with `UNKNOWN_FORMAT_VERSION` before it reads the body. The same code rejects a body key with a `!` prefix that the reader does not know. A `.zst` key suffix means, exactly, that the
object kind's compression policy is `Always`: the object is stored as one zstd frame with the
checksum flag on, and its declared content size is checked against a per-kind cap before
allocation. Always-small and deterministic kinds (`cas_ref_ckpt`, `cas_fold_seal`,
`cas_run`, …) are stored raw, with no `.zst` suffix.

The blob envelope is a special case of the header/body shape: a JSON descriptor padded with ASCII
spaces to a pool-constant `blob_header_len` (256 bytes by default, recorded in `_pool_meta`), terminated by
`\n`, so the raw payload always starts at that fixed offset with no header parse needed to locate
it. The part manifest is the other `PayloadHybrid` kind: text header, descriptor, sorted NDJSON
entry records, `{"n":…}` trailer, then a banner-framed raw payload zone for small inline file
bytes.

## Codec table {#codec-table}

| Type string | Family | Compression |
|---|---|---|
| `cas_blob` | `PayloadHybrid` | never (raw, fixed offset) |
| `cas_blob_meta` (legacy marker, no writer) | `Control` | never |
| `cas_pool_meta` | `Control` | never |
| `cas_ref_log` | `Control` | always (`.zst`) |
| `cas_ref_snap` | `Control` | always (`.zst`) |
| `cas_ref_ckpt` | `Control` | never |
| `cas_ref_catalog` | `Control` | never |
| `cas_part_manifest` | `PayloadHybrid` | always (`.zst`) |
| `cas_run` | `RecordStream` | pinned raw |
| `cas_fold_seal` | `Control` | pinned raw |
| `cas_gc_state` | `Control` | never |
| `cas_gc_hb` | `Control` | never |
| `cas_gc_outcomes` | `Control` | always (`.zst`) |
| `cas_fold_stats` | `Control` | always (`.zst`) |
| `cas_gc_maintenance_state` | `Control` | never |
| `cas_blob_intent` | `Control` | pinned raw |
| `cas_owner` | `Control` | never |
| `cas_epoch` | `Control` | never |
| `cas_mount_lease` | `Control` | never |

"Pinned raw" objects (`cas_run`, `cas_fold_seal`, `cas_blob_intent`) need stable bytes across
re-encodes for deterministic-artifact adoption, so their bytes are never recompressed once
written. `cas_blob` and `cas_part_manifest` are the `PayloadHybrid` family: a text descriptor
followed by a raw payload zone, rather than a single JSON body.

## Worked example tree {#worked-example}

Pool prefix `ca-pool`, server root `srv1`, one `Atomic` table, one part `all_1_1_0` with one blob
column file, written at `writer_epoch = 1, sequence = 3`:

```
ca-pool/_pool_meta

ca-pool/cas/ns/stream/0123456789abcdef0123456789abcdef/_log/0000000000000001-0000000000000003.zst
ca-pool/cas/ns/stream/0123456789abcdef0123456789abcdef/_snap/0000000000000001-0000000000000003.zst
ca-pool/cas/ns/state/0123456789abcdef0123456789abcdef/_ckpt

ca-pool/cas/manifests/srv1/store/3f2/3f2a1b7c-…-abcdefabcdef@cas@/0000000000000001-0000000000000003/000001.zst

ca-pool/blobs/xxh3/a1/a1b2c3d4e5f60708b1c2d3e4f5061728
ca-pool/blob-intents/xxh3/a1/a1b2c3d4e5f60708b1c2d3e4f5061728/etag/613162326333

ca-pool/roots/srv1/clickhouse_access_check_8f3a1c2d

ca-pool/gc/state
ca-pool/gc/hb
ca-pool/gc/server-roots/srv1/{owner,epoch,mount}
ca-pool/gc/gen/7/attempt/1/fold_seal
ca-pool/gc/gen/7/attempt/1/blob_target/0/1
ca-pool/gc/gen/7/attempt/1/outcomes/1/0.zst

ca-pool/staging/srv1/<upload scratch>
```

`0123456789abcdef0123456789abcdef` is the opaque physical `life_id` the catalog maps the table's
namespace to; the ref log and snapshot keys reuse the same `RefTxnId` rendering
(`0000000000000001-0000000000000003`) as the manifest's build-scoped directory, but they are
different counters with different semantics, not the same identifier. The `data.bin` entry inside
the part manifest names the blob by `{XXH3_128, a1b2…1728}`, which is what resolves to the
`blobs/xxh3/a1/…` key above. A small file such as `count.txt` has no object of its own — it is
inline inside the manifest's raw payload zone, not a separate key.

## Notes {#notes}

- `cas/ns/state/<life_id>/_ckpt` carries **no** `.zst` suffix: `cas_ref_ckpt`'s compression policy
  is `never`, while its `_log`/`_snap` siblings in the same `cas/ns/` tree compress `always`.
- `_ckpt` holds two fields: `life_epoch`, set once when the namespace is created, and
  `checkpoint_snapshot_id`, raised when a snapshot is published. It names the base of recovery and
  nothing else: no ref-log append writes it, and the end of a stream is found by reading the chain
  from the base.
- The legacy blob marker (`cas_blob_meta`, key `<blob key>.meta`) has no writer. `cas-migrate-pool` and `cas-inspect` read it; `cas-fsck --fix legacy-markers` removes it.
- A ref-log object that is a tombstone (see [the ref table](/antalya/cas/architecture/manifests-and-refs#epoch-tombstone))
  has the same key shape as any other `_log` object.
- The namespace-stream tree is `cas/ns/stream/` (immutable `_log`/`_snap` objects) and
  `cas/ns/state/` (mutable `_ckpt`, verbatim `_files/`).

## Compatibility generations {#generations}

The header field `v` and the pool's `min_reader_generation` (in `_pool_meta`) use one scale. A build reads and writes up to its ceiling, `G_BUILD = 4`. The pool floor tells every mount which generation the pool's objects need.

| Generation | What it adds |
|---|---|
| 1 | Base envelope, ref log and snapshots, blob bodies, GC state |
| 2 | Committed-owner move in the ref log |
| 3 | Forward-linked epoch tombstone (`!next_epoch`), the `!prev_epoch`/`!prev_seq` backlink and the two-field `_ckpt`: the one-request ref append |
| 4 | [Deletion intents](/antalya/cas/architecture/blob-protocol#deletion-intent); `_pool_meta` records `token_dialect` |

A mount never raises the floor. `cas-migrate-pool` raises it, one way, while no server runs. The tool is documented under [tools](/antalya/cas/reference/tools#output-migrate-pool).
