---
description: 'What a CAS pool keeps in the bucket: each key prefix, who writes and who deletes it, which part files become blobs, and what you must never touch.'
sidebar_label: 'What is in the bucket'
sidebar_position: 8
slug: /antalya/cas/bucket-layout
title: 'What CAS Keeps in the Bucket'
doc_type: 'reference'
---

# What is in the bucket {#bucket-layout}

All objects of one [CAS](/antalya/cas/how-it-works#glossary) pool live under one pool prefix: the `endpoint` of the `CAS` disk. Only the servers of the pool may write or delete there. This page lists what is under the prefix. For the size of each kind and the request traffic, see [capacity and cost](/antalya/cas/operations/capacity).

## Never touch the pool by hand {#never-touch}

- Do not delete, move, overwrite or restore any object under the pool prefix. The only exceptions:
  - leftover files in `_tmp/` of a pool on local object storage, while its server is stopped (see [notes](#notes));
  - what the documented statements and tools delete: `SYSTEM CAS DROP POOL MEMBER`, [`cas-drop-member`](/antalya/cas/reference/tools#cas-drop-member), `cas-fsck --fix legacy-markers`, [`cas-migrate-pool`](/antalya/cas/reference/tools#cas-migrate-pool).
- Do not add lifecycle rules, except `AbortIncompleteMultipartUpload`.
- Do not turn on versioning, Object Lock, retention, legal holds or soft delete for the prefix.
- Do not replicate or sync the prefix object by object while a server of the pool runs. For a second copy, use `BACKUP`.
- Do not let a second pool, a sync job or a script write under the prefix.

`CAS` cannot detect or repair objects removed outside its protocol. Details: [what must not run on the bucket](/antalya/cas/bucket-requirements#must-not).

## The pool at a glance {#at-a-glance}

```text
<pool prefix>/
├── _pool_meta                   pool identity and hash algorithms
├── blobs/                       your data: one object per unique file
├── blob-intents/                GC notes: "this blob will be deleted"
├── cas/
│   ├── ref_catalog              list of all tables in the pool
│   ├── manifests/               one object per part: its list of files
│   └── ns/                      per namespace (table and server): history of part names
├── gc/                          GC state, GC rounds, server leases
├── roots/                       loose files ClickHouse keeps outside parts
├── staging/                     upload scratch (only with cas_staging_backend = s3)
├── _probe/                      short-lived test objects of the startup check
└── _tmp/                        blobs being written (only on local object storage)
```

Example keys from a live pool:

```text
blobs/ch128/7f/7fdbca011a8d3d22df4f8602c91d894e
blob-intents/ch128/da/da3d6870e4965557aa53149be8a38e22/etag/6638306639346337343932383033346664613565323862666164353665396364
cas/manifests/node1/store/283/28379674-f4a7-4820-b8fc-af11b988dd7c@cas@/0000000000000001-0000000000000002/000001.zst
```

## Each prefix {#prefixes}

Only the `GC` leader deletes your data. One server of the pool leads `GC` at a time.

| Prefix | What it holds | Written by | Deleted by |
|---|---|---|---|
| `_pool_meta` | Pool id, hash algorithms, format version | The first server that starts on an empty prefix. Rewritten when a new hash is admitted (`cas_blob_hash_allow_new`) and by `cas-migrate-pool` | Never |
| `blobs/<algo>/<xx>/<hash>` | Bytes of one part file, or the `data.packed` archive of a `Packed` part | Any server, on `INSERT`, merge and mutation. Normally only when the blob is absent. A writer can upload it again when the old one is unusable or has a deletion intent | The `GC` leader, when no part uses it |
| `blob-intents/<algo>/<xx>/<hash>/...` | A deletion note for one blob | The `GC` leader, and `cas-migrate-pool` | The `GC` leader |
| `cas/ref_catalog` | The list of tables in the pool | Servers, at each step of a table's life: `Creating`, `Live`, `Removing` | The `GC` leader removes the row of a dropped table. The object stays |
| `cas/manifests/<server_root_id>/...` | One manifest per part version | The server that builds the part | The `GC` leader, after the part is gone |
| `cas/ns/stream/<id>/_log/`, `_snap/` | Ref log and ref snapshots of one [namespace](/antalya/cas/how-it-works#glossary): one table on one server | Servers on commit. Servers also publish the snapshots and advance the checkpoint | The `GC` leader, only after it checks the recovery base of the checkpoint and the fold coverage, or after `DROP TABLE` |
| `cas/ns/state/<id>/` | Checkpoint of one namespace, and loose files of the table | Servers | The `GC` leader, after `DROP TABLE`. A server can delete a loose file of a live table earlier |
| `gc/state`, `gc/hb`, `gc/maintenance_state` | `GC` state and lease, leader heartbeat, cursor of the cleanup of dropped tables | The `GC` leader | Never |
| `gc/gen/<n>/...` | Results of `GC` rounds | The `GC` leader | The `GC` leader. It keeps the last `cas_gc_snapshot_generations_to_keep` (3) |
| `gc/server-roots/<server_root_id>/` | `owner`, `epoch` and `mount` (the mount lease) of one server | That server, at start and on each renewal. `GC` writes a fence into `mount` | Never. `SYSTEM CAS DROP POOL MEMBER` keeps all three, the mount lease included |
| `roots/<server_root_id>/` | Loose files outside parts. A new pool has none | Servers | The server, when ClickHouse removes the file. `SYSTEM CAS DROP POOL MEMBER` deletes what is left of a member (`mount_objects_deleted`) |
| `staging/<server_root_id>/` | Upload scratch | That server, only with `cas_staging_backend = s3` | That server on commit and on abort, and at its next start. `SYSTEM CAS DROP POOL MEMBER` removes what is left. See [notes](#notes) |
| `_probe/`, `blob-intents/_probe/` | Test objects of the startup check | Each writable server at start, unless the disk sets `skip_access_check` | The same check |
| `_tmp/` | Blobs being written, on a pool over local object storage. A finished blob is renamed into `blobs/` | The server, on `INSERT`, merge and mutation | The server, when the write fails. See [notes](#notes) |

`<algo>` is `ch128`, `xxh3` or `sha256`. `<xx>` is the first two characters of the hash.

## Which part files become blobs {#which-files}

A part has many files. Only some get their own blob. A blob is shared: when two parts have a file with the same bytes, both use one blob.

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
- By default the primary index is compressed and named `primary.cidx`, so it is stored inside the manifest when it is 1 MiB or less.

How many objects a part makes, how big each kind is, and how bucket size relates to data size: [objects of a part](/antalya/cas/operations/capacity#objects-of-a-part) and [bucket size against data size](/antalya/cas/operations/capacity#bucket-size).

## Who deletes what, and when {#who-deletes}

Only the `GC` leader deletes your data. A drop or a merge removes refs first. Blobs go in later `GC` rounds, so space comes back late, not at once. The steps, the timing and the cases in which space does not come back are in [when space returns after a delete](/antalya/cas/operations/capacity#space-returns) and [garbage collection](/antalya/cas/how-it-works#garbage-collection).

## Notes {#notes}

- `staging/`: the server cleans its scratch at start only while `cas_staging_backend = s3` is set. Switching to local staging can strand old scratch. Unfinished multipart uploads need an `AbortIncompleteMultipartUpload` rule.
- `_tmp/`: a file left by a process that stopped mid-write stays, and no reader uses it. You may delete such files while the server of the pool is stopped.
- The exact key formats are in [storage layout](/antalya/cas/architecture/storage-layout).
- The access rights each server needs are in [rights](/antalya/cas/bucket-requirements#rights).
