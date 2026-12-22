---
description: 'The designs CAS rejected and the decisions it settled on, each with its reason.'
sidebar_label: 'Design decisions'
sidebar_position: 13
slug: /antalya/cas/architecture/design-history
title: 'CAS Architecture — Design History'
doc_type: 'reference'
---

# CAS architecture — design decisions {#design-history}

:::note
This page is for developers of CAS. To run CAS you do not need it. Start at the [overview](/antalya/cas).
:::

Designs that CAS tried and rejected, and the decisions it settled on, each with its reason. The other pages of this section describe the result.

## Rejected designs {#rejected-paths}

| What it was | Why it is rejected | What CAS does instead |
|---|---|---|
| **Generation-in-the-key** (blob keys carry a generation, `blobs/<hash>/<gen>`) | Needs `O(files)` persistent `Keeper` writes per commit and colliding intent keys across writers that build identical content; a stuck writer stalls reclamation pool-wide | The incarnation-token design: identity moved into the object body and delete precision into the backend token, removing the generation from every key |
| **Merkle tree layer** (a `Tree` object kind, `trees/<hash>` prefix, `child_gen` carried inside a tree's own identity) | Needs the generation in the key: a reclaim at any child propagates a new generation up the whole tree chain, and the tree layer is an extra surface for the same class of bug | Trees are manifest-internal, and `Blob` is the sole durable object kind besides the manifest and the ref |
| **Integer in-degree refcount** (a mutable counter, incremented per reference, decremented per release) | In the window between deciding to reference a blob and the reference being durable, the fold can see in-degree 0 for a live blob. A mutable counter also costs a `CAS` round trip per write | A derived count: `GC` folds a multiset of `+`/`-` source-edge deltas, so losing or duplicating a record can only delay reclamation, never accelerate one |
| **Extending zero-copy replication instead of a new mechanism** | Zero-copy's structural costs (a commit spanning local disk, S3, and `Keeper`; a mutable refcount) are inherent to its design, not a bug to patch | `CAS` is an alternative to zero-copy, not a replacement: both remain available, `metadata_type = cas` is opt-in per disk, and no existing deployment needs to migrate |
| **Per-incarnation body keys** (`blobs/xx/<hash>.<incarnation>`, an alternative to the in-body incarnation tag) | A resurrect that reuses the condemned incarnation instead of minting a fresh one brings back the shared-key race. Structurally it is generation-in-the-key again | The in-body `incarnation_tag` plus exact-token body delete, which keeps the generation out of every object key |
| **A per-hash marker object as the lifecycle linearizer** (an object beside every body whose presence/absence *was* the authority for a blob's lifetime) | It is a hint only, so treating it as the linearizer asserts a guarantee the design does not make. Written by every writer for every blob, it costs about as many requests as the bodies themselves, and few readers use it | The in-body incarnation tag and exact-token delete are the real authority. Only `GC` writes a [deletion intent](/antalya/cas/architecture/blob-protocol#deletion-intent), only for a blob it is about to delete, and writers read it instead of a marker |
| **Raw immutable bodies with a three-state tombstone meta** | A resurrect that displaces the body forces a terminal-tombstone handshake, a writer-to-`GC` liveness coupling that can re-enable data loss | One key per hash, with an in-body incarnation tag |
| **Conditional blob creation and conditional staged copy** | Couples immutable payload publication to provider-specific ETag and generation responses, forces generation-token GCS blobs into a single-`PUT` size cliff, and splits the writer into provider-specific and source-specific branches | One provider-neutral state machine: durable precommit, mandatory blob `HEAD`, unconditional publication for absent or condemned bodies, a deletion-intent read before any adoption, and explicit `Materialized`/`TrustedManifest` proof |
| **A persistent, append-only namespace registry for `GC` discovery** | It is never deregistered on drop, so it only grows, and its fence cost scales with the namespaces ever created, not the live ones | Discovery from the ref catalog and the ref data, made safe by two independent coordinates: a durable per-shard incarnation plus a pool-global round |
| **A separate all-shard fence-and-recheck phase per `GC` round** | Both phases cost `O(pool size)` `GET` and `CAS` requests every round regardless of churn | One streaming merge per round, with no separate fence or recheck phase. The request count follows the live work, not the pool size |
| **A pool-wide sparse ref-id allocator with completeness certificates bolted on** | Additive fixes do not close the root cause: absence is undecidable in a sparse id space | Dense per-life ids derived from applied state, an in-band epoch seal, and a `_ckpt` object that names the recovery base |

## Settled decisions {#settled-decisions}

| Decision | Reason |
|---|---|
| Every part file is content-addressed. The mutable file set is empty, and every disk transaction goes through one precommit contract | One contract is easier to reason about than a split between mutable and content-addressed files |
| Part manifests are root-local: one manifest holds the whole part tree, split into a hot part and a cold part | A forest of small `GC` objects per part costs requests and gives `GC` many more things to reconcile |
| All persisted objects use one self-describing text envelope | Objects are readable with ordinary tools, and one decoder checks the compatibility generation |
| A mount lease handover is boundary-exclusive | It closes the window in which two epochs overlap, without a timeout |
| An `INSERT` is acknowledged only after its durability guards have run | A removed guard once allowed an acknowledged `INSERT` to be lost |
| Recovery never trusts a `LIST` for what is durable. It works from authoritative objects | A `LIST` once omitted two already-durable ref entries |
| Blob creation is unconditional after a mandatory `HEAD` and an intent read | Conditional creation couples publication to provider responses, see the table above |

## The pattern underneath {#the-pattern}

A few reflexes recur and still apply to new design work:

- **Re-derive the invariant, don't patch the mechanism.** Every durable fix came from asking what property must hold, not from patching the failure at hand.
- **Delay is acceptable, authorization is not.** A stale but honest observation can only postpone a decision. The design rejects any mechanism that could accelerate a destructive action past its safety gates: a delay is a latency cost, a wrongful authorization is data loss.
- **A model that disagrees with the code is worse than no model.** Superseded models are removed, because an unfaithful proof is false comfort.
