---
description: 'How a CAS read resolves a ref to a manifest and then to ranged blob reads, and the two caches — manifest decode and part-folder view — that sit on that path.'
sidebar_label: 'Read path'
sidebar_position: 9
slug: /antalya/cas/architecture/read-path
title: 'CAS Architecture — Read Path'
doc_type: 'reference'
---

# CAS architecture — read path {#read-path}

:::note
This page is for developers of CAS. To run CAS you do not need it. Start at the [overview](/antalya/cas).
:::

A `CAS` read never touches a classical local-metadata path: there is no local directory listing to
consult, only a ref resolve followed by object-store reads. This page covers the three ways a file
access is served, the full chain for the common case, the two caches that sit on that chain, and
how a part still open inside a write transaction serves its own reads. A directory probe on a path
inside a part (`<table>/<part>/<file>`, which `MergeTree` issues for every checksum entry at load)
is answered from the part's retained folder manifest: a plain file is not a directory, a nested
directory is and lists its children. No object-store `LIST` is involved; only a probe whose part
does not resolve falls back to a listing: the table-level file listing on an `Atomic` table, the
mirrored live-tree listing on a non-`Atomic` table.

## How a file access is served {#access-kinds}

| Access kind | How it is served | S3 cost |
|---|---|---|
| Inline entry — small files such as `count.txt`, `columns.txt` | Decoded straight out of the manifest body | Zero additional operations |
| Blob-backed file — `.bin`, marks, large `primary.idx` | Ranged `GET` bounded by `[blob_header_len, blob_header_len + blob_size)` | One bounded range per read. The request count depends on the ranges read, buffering and cache hits |
| Verbatim file — `roots/…` objects | Plain object read, no `CAS` indirection | One `GET` |

The full chain for a blob-backed file is: resolve the ref, read the manifest, look up the path,
build a blob view plan, ranged `GET`, then `ReadBufferFromFileView`. Because the payload always
starts at a pool-constant offset (`blob_header_len` in `_pool_meta`), no header parse is needed to
locate content — see the [envelope format](/antalya/cas/architecture/storage-layout#envelope-format)
on the storage-layout page. The view buffer reports a store "no such key" answer to
[`system.cas_log`](/operations/system-tables/cas_log#missing-blob-bodies) and rethrows it unchanged.

Part manifests themselves are read whole after opening the object: there is no on-disk random
access, `seek`, or streaming requirement for their entry records — a manifest is small enough that
decoding the whole body is cheaper than any partial-read machinery would be.

## The two caches {#caches}

| Cache | Keyed by | Setting | Default | What still hits the network |
|---|---|---|---|---|
| Manifest decode cache | `ManifestId` | `cas_manifest_decode_cache_bytes` | 128 MiB | Nothing on a hit; a miss enters read admission, which can fail before any request, and retries can send several `GET`s |
| Part-folder view cache (`Cas::CachedPartFolderAccess`, `Parts/PartFolderAccess.h`) | Part ref key | `cas_part_folder_cache_bytes`, `cas_part_folder_cache_max_entries`, `cas_part_folder_cache_max_entry_bytes` | 64 MiB / 10 000 entries / 16 MiB | Nothing on a validated hit; `ForceFresh` and `StrictValidate` bypass the retained view and read through the manifest decode cache |

The manifest decode cache is counted by `CASManifestDecodeCacheHits`, `CASManifestDecodeCacheMisses` and `CASManifestDecodeCacheEvictions`; a miss is one failed lookup with the cache enabled, counted before any request, so misses and `CASPartFolderManifestGets` do not match one to one.

**A cache hit costs no request.** A manifest id is minted once and its body is written once, so one
id names one content forever and a cached decode can be served without asking the object store:

```mermaid
flowchart TD
    A["readManifestShared(ManifestId)"] --> B{"decode cache lookup by ManifestId"}
    B -->|hit| C["return the cached decode -- no request"]
    B -->|miss| D["GET the body"]
    D -->|"absent"| E["throw FILE_DOESNT_EXIST --<br/>a live ref must never name a missing object"]
    D -->|"present"| F{"body's own ref and namespace<br/>match the key?"}
    F -->|no| G["throw CORRUPTED_DATA"]
    F -->|yes| H["decode, insert into the cache keyed by ManifestId, return"]
```

On a miss, the `GET` is followed by the two identity checks in the diagram, each `CORRUPTED_DATA` on
failure, and only a fully validated decode enters the cache. A live ref that names a missing body is detected on a miss and by `fsck`. A reader that holds a cached decode of a manifest the collector has since removed sees a snapshot-consistent manifest. It fails with a typed error when it reads a blob that is gone.

Write paths that carry entries forward from a committed part (hardlinks, renames, single-file rewrites, relink) adopt the source blobs on the strength of the source ref's live edge, which the collector honours. Deleting objects out of band is outside that contract, and `fsck` reports it. Setting either cache's byte budget to `0` disables retention while leaving the
`GET`-and-validate sequence intact — a cache is purely an optimization, never a trust boundary.

A caller of the part-folder view picks a freshness:

| Freshness | Used for | Retained view |
|---|---|---|
| `CachedForLoad` | repeated reads while a table loads its parts | used, after a check against a fresh ref resolve |
| `ForceFresh` | reads of a mutable part, and the source reads of a write | bypassed |
| `StrictValidate` | `fsck` and debug tools | bypassed, with a fresh resolve and a validated read |

While the ref table is in memory, the check costs no request. After an eviction the check first recovers the table from the pool. A retained view is stale only if it names a different manifest id, and the resolve shows that. The cache is also invalidated on every promote, repoint and drop. A cold build is single-flight: concurrent readers of one uncached view share one build instead of sending independent `GET`s.

## Reads while a part is still being written {#in-flight-reads}

An in-flight part inside an open write transaction is not yet visible through the ordinary ref
resolve — reading it goes through the same explicit overlay used for read-your-writes, covered on
the [part-lifecycle page](/antalya/cas/architecture/part-lifecycle#in-flight-reads). The bare part
directory itself reports as absent in that overlay, precisely so that cleanup of a rejected
temporary part is never mistaken for a real, resolvable part.

## Diagnostic and read-only access {#read-only-access}

A read-only or diagnostic opener of a `CAS` disk (`cas-fsck`, `cas-gc-dryrun`, and similar tools)
must not claim mount ownership, schedule `GC`, or mint writer state — a read-only open writes
nothing and does not restrict the disk's credential. A mounted `Pool` caches its ref table and does not re-recover it on every read. A diagnostic tool recovers cold on each pass, so it can see a **less** stale ref table than a live mounted read. That is intended: such tools exist to catch drift that a live mount would not notice.
