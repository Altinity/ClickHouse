---
description: 'The developer part of the CAS docs: the Git-analogy mental model, the object model, the safety invariants, and a table of the pages that explain each mechanism.'
sidebar_label: 'Architecture overview'
sidebar_position: 1
slug: /antalya/cas/architecture/
title: 'CAS Architecture — Overview'
doc_type: 'reference'
---

# CAS architecture — overview {#overview}

This section is for developers of CAS and for readers who want the mechanisms. To run CAS you do not need it.

Back to the [overview](/antalya/cas) or to [how CAS works](/antalya/cas/how-it-works).

`CAS` is a `MetadataStorage` back-end for object-storage disks (`metadata_type = cas`). It stores each large part file once, addressed by the hash of its content, in a pool that many servers share. The pool holds all its own coordination state as objects in the bucket, on a store that meets the [bucket requirements](/antalya/cas/bucket-requirements). For the status of the feature, see [status and limits](/antalya/cas/roadmap).

What `CAS` removes compared with zero-copy replication:

- Duplicate bytes across replicas.
- Reference state in `Keeper` and on local disks.
- A mutable reference counter per blob.

## The architecture pages {#subsystem-pages}

Start with storage layout, then blob protocol, then part lifecycle. The source layout is in `README.md` of
`src/Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/`.

| Page | What it explains |
|---|---|
| [Storage layout](/antalya/cas/architecture/storage-layout) | Every S3 key shape, the object envelope, codecs, a worked example tree |
| [Blob protocol](/antalya/cas/architecture/blob-protocol) | Conditional writes, deduplication, the writer-versus-`GC` race |
| [Mounts and leases](/antalya/cas/architecture/mounts-and-leases) | Server identity, the owner claim, the mount lease, fencing |
| [Manifests and refs](/antalya/cas/architecture/manifests-and-refs) | Part manifests and the ref machinery: publish, fold, recovery |
| [Part lifecycle](/antalya/cas/architecture/part-lifecycle) | Build, precommit, upload, promote; crash points and their cleaners |
| [Replication](/antalya/cas/architecture/replication) | Fetch by relink between replicas that share one pool |
| [Garbage collection](/antalya/cas/architecture/garbage-collection) | Leadership, the round, sharding, cost, observability |
| [Read path](/antalya/cas/architecture/read-path) | Ref resolution, manifest reads, ranged blob reads, the caches |
| [Namespaces](/antalya/cas/architecture/namespaces) | Namespaces, `life_id`, the catalog, and their lifetime |
| [Backend abstraction](/antalya/cas/architecture/backend) | The transport seam and request engine, retries, token dialects, the capability probe |
| [Correctness](/antalya/cas/architecture/correctness) | TLA+ models, counterexamples, soak methodology, test coverage |
| [Design decisions](/antalya/cas/architecture/design-history) | The rejected designs, the settled decisions and the reasons |

## The Git analogy {#git-analogy}

Git gives the fastest model of `CAS`:

| Git | CAS |
|---|---|
| blob (file content by hash) | **blob**: one part file's bytes, keyed by content hash |
| tree (directory listing) | **part manifest**: the immutable file list of one part |
| ref (`refs/heads/main`) | **ref**: `part name → manifest id`, the only mutable pointer in the data path |
| `gc` / reachability | **GC round**: an in-degree fold over refs → manifests → blobs |

The analogy breaks in two places:

- Git objects are addressed locally, and `gc` runs against one repository with no concurrent writers. `CAS` objects live in a shared, multi-writer pool, and a `GC` round must reason about ambiguity: crashed writers, in-flight precommits, and writes whose outcome is unknown. The store itself is strongly consistent (the capability probe checks list-after-write).
- Git has no precommit state. A `CAS` writer records a precommit for a part before it uploads the blobs. The promote record, which publishes the part's ref, comes after the blobs exist. The table sees the part only after the engine adds it.

## The object model {#object-model}

Pool data has four kinds: ref, part manifest, blob and deletion intent. A ref changes only by new log records. Its log objects, manifests and intents are never rewritten, and a blob body changes only when a writer re-uploads it. Control objects (the catalog, `gc/state`, mount leases) are different: they are replaced in place by conditional writes.

```mermaid
graph TD
    R["Ref: part name maps to manifest id"]
    M["Part manifest: file list of one part"]
    B["Blob: one part file's bytes, keyed by content hash"]
    BI["Deletion intent: GC warning for one body incarnation"]

    R -->|names| M
    M -->|entry references| B
    BI -.->|names one incarnation of| B
```

**The reachability rule:** a blob is live if and only if some live manifest names it. A manifest is live if and only if some ref, committed or precommitted, names it. `GC` computes exactly this and nothing else.

## Safety invariants {#safety-invariants}

| Invariant | What it means |
|---|---|
| No silent data loss | No path deletes an object that a committed reference still names. A delete needs proven unreachability, at an exact token |
| Revival is re-upload only | A condemned blob is never revived by copying it, only by re-uploading the original bytes under a fresh identity |
| Exact-token deletes | A blob-body delete names the exact incarnation it removes, never "the object at this key". Write-once metadata (manifests, log objects) is deleted by key, after safety checks |
| A token names its bytes | A repeated write token means unchanged bytes. The backend must never reuse a token over different content ([token contract](/antalya/cas/architecture/backend#token-contract)) |
| Fail closed on ambiguity | An operation that may have landed is never treated as one that did not |
| Only `GC` deletes blob bodies | A body delete follows the round that condemned the blob |
| `GC` never invents history | A writer tries to clean up its own abandoned write. `GC` reclaims abandoned work only where it can prove nothing references it, such as an orphan manifest |
| No delete on an incomplete view | A record folded twice changes nothing. A `GC` round that may have missed a record deletes nothing |

The [correctness page](/antalya/cas/architecture/correctness#properties) states the resulting properties (no dangling reference, no loss, no return) and the models that check them.

## What is shared and what is not {#positioning}

Each server owns the catalog rows under its own identity and writes only its own state objects. That part is shared-nothing, as in `ReplicatedMergeTree`. `CAS` adds shared resources: the blob content space, addressed by content hash, and the pool's catalog, control state and deletion intents.

The blob space is conflict-free by construction. Two servers that write the same content write the same key and the same payload. Only the 256-byte blob header differs: it holds the build, the provenance and a fresh incarnation tag. A writer reuses an existing body after a `HEAD`, when no matching deletion intent exists, so there is nothing to reconcile. The only mutual exclusion `CAS` needs is a conditional write (create-if-absent, or compare-and-swap on a token) against a single object.

`CAS` has no coordinator and no serializable metadata service, and no `Keeper` use inside the pool protocol. `Keeper` stays where `ReplicatedMergeTree` already used it: the replication log and part-set consensus. Its load does not grow with pool size, because the pool's own bookkeeping never touches it.
