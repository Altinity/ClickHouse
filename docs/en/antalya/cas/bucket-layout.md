---
description: 'What a content-addressed storage (CAS) pool keeps in the bucket: each key prefix, who writes and who deletes it, how big it gets, and what you must never touch.'
sidebar_label: 'What is in the bucket'
sidebar_position: 3
slug: /antalya/cas/bucket-layout
title: 'What CAS Keeps in the Bucket'
doc_type: 'reference'
---

# What is in the bucket {#bucket-layout}

All objects of one pool live under one path: the `endpoint` of the `CAS` disk. Only the servers of the pool may write or delete there.

## Never touch the pool by hand {#never-touch}

- Do not delete, move, overwrite or restore any object under the pool path.
- Do not add lifecycle rules, except `AbortIncompleteMultipartUpload`.
- Do not turn on versioning, Object Lock, retention, legal holds or soft delete for the path.
- Do not replicate or sync the path object by object. For a second copy, use `BACKUP`.
- Do not let a second pool, a sync job or a script write under the path.

`CAS` cannot detect or repair objects removed outside its protocol. Details: [what must not run on the bucket](/antalya/cas/bucket-requirements#must-not).

## The pool at a glance {#at-a-glance}

```text
<pool path>/
├── _pool_meta                   pool identity and hash algorithms
├── blobs/                       your data: one object per unique file
├── blob-intents/                GC notes: "this blob will be deleted"
├── cas/
│   ├── ref_catalog              list of all tables in the pool
│   ├── manifests/               one object per part: its list of files
│   └── ns/                      per table: history of part names
├── gc/                          GC state, GC rounds, server leases
├── roots/                       loose files ClickHouse keeps outside parts
├── staging/                     upload scratch (only with cas_staging_backend = s3)
├── _probe/                      short-lived test objects of the startup check
└── _tmp/                        blobs being written (only on local object storage)
```

## Each prefix {#prefixes}

| Prefix | What it holds | Written by | Deleted by |
|---|---|---|---|
| `_pool_meta` | Pool id, hash algorithms, format version | The first server that starts on an empty path. Rewritten when a new hash is admitted (`cas_blob_hash_allow_new`) and by `cas-migrate-pool` | Never |
| `blobs/<algo>/<xx>/<hash>` | Bytes of one part file, or the `data.packed` archive of a `Packed` part | Any server, on `INSERT`, merge and mutation. Normally only when the blob is absent. A writer can upload it again when the old one is unusable or a deletion intent exists | The `GC` leader, when no part uses it |
| `blob-intents/<algo>/<xx>/<hash>/...` | A deletion note for one blob | The `GC` leader, and `cas-migrate-pool` | The `GC` leader |
| `cas/ref_catalog` | The list of tables in the pool | Servers, at each step of a table's life: `Creating`, `Live`, `Removing` | One row of a dropped table is removed by the `GC` leader. The object stays |
| `cas/manifests/<server_root_id>/...` | One manifest per part version | The server that builds the part | The `GC` leader, after the part is gone |
| `cas/ns/stream/<id>/_log/`, `_snap/` | Ref log and ref snapshots of one table | Servers on commit. Servers also publish the snapshots and advance the checkpoint | The `GC` leader, only after it checks the recovery base of the checkpoint and the fold coverage, or after `DROP TABLE` |
| `cas/ns/state/<id>/` | Checkpoint of one table, and loose files of the table | Servers | The `GC` leader, after `DROP TABLE`. A server can delete a loose file of a live table earlier |
| `gc/state`, `gc/hb`, `gc/maintenance_state` | `GC` state and lease, leader heartbeat, cursor of the namespace janitor | The `GC` leader | Never |
| `gc/gen/<n>/...` | Results of `GC` rounds | The `GC` leader | The `GC` leader. It keeps the last `cas_gc_snapshot_generations_to_keep` (3) |
| `gc/server-roots/<server_root_id>/` | `owner`, `epoch` and `mount` (the lease) of one server | That server, at start and on each renewal. `GC` writes a fence into `mount` | Never. They stay after `SYSTEM CAS DROP POOL MEMBER` |
| `roots/<server_root_id>/` | Loose files outside parts. A new pool has none | Servers | The server, when ClickHouse removes the file. `SYSTEM CAS DROP POOL MEMBER` removes what is left of a member |
| `staging/<server_root_id>/` | Upload scratch | That server, only with `cas_staging_backend = s3` | That server on commit and on abort. At its next start, only when `cas_staging_backend = s3` is still set. `SYSTEM CAS DROP POOL MEMBER` removes what is left. Switching to local staging can strand old scratch. Unfinished multipart uploads need an `AbortIncompleteMultipartUpload` rule |
| `_probe/`, `blob-intents/_probe/` | Test objects of the startup check | Each writable server at start, unless the disk sets `skip_access_check` | The same check |
| `_tmp/` | Blobs being written, on a pool over local object storage. A finished blob is renamed into `blobs/` | The server, on `INSERT`, merge and mutation | The server, when the write fails. A file left by a process that stopped mid-write stays: no reader uses it. Delete it by hand while the server is stopped |

`<algo>` is `ch128`, `xxh3` or `sha256`. `<xx>` is the first two characters of the hash.

### Temporary files of older builds {#older-publication-temporaries}

An older build wrote the temporary file of a blob next to the blob, on a pool over local object storage:
`blobs/<algo>/<xx>/<hash>.publish-<uuid>.tmp`. Such a file stays after an upgrade. No start, `GC` round or
`cas-migrate-pool` run removes it. Until it is removed, every full scan reports
a nonzero `keys_unparsable`: `SYSTEM CAS FSCK` returns `status = Failed`, and `cas-fsck` exits 1.

To remove these files:

1. Stop every process that uses the pool: the server and any `clickhouse-disks` run.
2. List them: `find <pool>/blobs -type f -name '*.publish-*.tmp'`.
3. Check that each listed name is `<hash>.publish-<uuid>.tmp`, under `blobs/<algo>/<xx>/`.
4. Delete the listed files.
5. Check the pool: run `cas-fsck` now, while every process is still stopped, or start the server and run
   `SYSTEM CAS FSCK`. Do not run `cas-fsck` on the pool of a running server.

## Which part files become blobs {#which-files}

A part has many files. Only some get their own blob.

| File | Where it goes |
|---|---|
| Column data (`.bin`) | Own blob, always |
| Marks (`.mrk`, `.mrk2`, `.mrk3`, `.cmrk`, `.cmrk2`, `.cmrk3`) | Own blob, always |
| Marks of a `Compact` part (`data.cmrk4`) | Inside the manifest, up to 1 MiB |
| `primary.idx` (the uncompressed primary index) | Own blob, always |
| `data.packed` (the whole part when it is `Packed`) | Own blob, always |
| Any other file up to 1 MiB, for example `count.txt`, `columns.txt`, `checksums.txt`, `primary.cidx` | Inside the manifest |
| Any other file above 1 MiB | Own blob |

- One manifest holds at most 16 MiB of such small files. Files beyond that limit become blobs.
- By default the primary index is compressed and named `primary.cidx`. So it is stored inside the manifest when it is 1 MiB or less.

Objects per part with default settings:

| Part | Blobs | Manifests |
|---|---|---|
| `Compact` (one `data.bin` for all columns) | 1: `data.bin`. Its marks are in the manifest | 1 |
| `Wide` (files per column) | At least 2 per column: data and marks. A `String` column adds 2 more | 1 |
| `Packed` (see [enabling `Packed` parts](/antalya/cas/configuration#enabling-packed-parts)) | 1: `data.packed`, plus projections | 1, plus projections |

A blob is shared. When two parts have a file with the same bytes, both use one blob.

Example keys from a live pool:

```text
blobs/ch128/7f/7fdbca011a8d3d22df4f8602c91d894e
blob-intents/ch128/da/da3d6870e4965557aa53149be8a38e22/etag/6638306639346337343932383033346664613565323862666164353665396364
cas/manifests/node1/store/283/28379674-f4a7-4820-b8fc-af11b988dd7c@cas@/0000000000000001-0000000000000002/000001.zst
```

## How big each kind gets {#sizes}

| Object | Size |
|---|---|
| Blob | The size of the file plus a 256-byte header. Not compressed again. |
| Manifest | The file list plus the small files, zstd-compressed. Small files add at most 16 MiB before compression. |
| Staging and loose files under `roots/` | As large as the files. Staging can hold whole uploads |
| Everything else | Mostly small control objects. Some `GC` objects grow with the pool |

The bucket holds your unique file bytes, plus about one blob header per unique file, plus metadata.

To estimate the pool, run `SYSTEM CAS FSCK cas`. It lists the whole pool and reads the manifest of every committed part. Compare scans of the same scope under a quiet workload.

| Column of the result | Meaning |
|---|---|
| `blobs_listed_stored_bytes` | Bytes of all blobs in the bucket, used or not |
| `blobs_reachable_stored_bytes` | Bytes of the blobs that live parts use, each counted once |
| `blob_references_payload_bytes` | Bytes the parts would take without sharing. It does not count inline data |

The difference of the first two estimates the unreferenced blob bytes. It includes work in flight and stale data, and the scan is not a snapshot. It is not a guaranteed saving. A scan can detect a missing object. It cannot tell who removed it or restore it.

## Who deletes what, and when {#who-deletes}

Only the `GC` leader deletes your data. One server of the pool leads `GC` at a time.

1. `DROP TABLE`, `DROP PARTITION`, a merge or a mutation removes refs. No blob is deleted yet.
2. A `GC` round sees that no part uses a blob. It writes a deletion intent for the blob.
3. A later `GC` round deletes the blob body. An intent confirmed in round R can allow the delete in round R+1.

So space comes back in a later round, not at once. `cas_gc_interval_sec` (60 by default) is the wait after a round, so a long round delays the next one.

Space does not come back in these cases:

- `GC` is stopped on every server that can lead, by `SYSTEM CAS GC STOP`, or disabled by `cas_gc_enabled = false`. A stop on one server does not stop the pool.
- A `FREEZE` snapshot still uses the blobs. `SYSTEM UNFREEZE` releases them.
- The bucket has soft delete on. `GC` deletes the object, but the store still bills for it.

## Notes {#notes}

- The exact key formats are in [storage layout](/antalya/cas/architecture/storage-layout).
- The access rights each server needs are in [the trust boundary](/antalya/cas/bucket-requirements#trust-boundary).
