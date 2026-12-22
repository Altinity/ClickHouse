---
description: 'What CAS ships today, what is still planned, known platform limitations, and design directions deliberately not taken.'
sidebar_label: 'Roadmap'
sidebar_position: 7
slug: /antalya/cas/roadmap
title: 'CAS Roadmap'
doc_type: 'guide'
---

# CAS roadmap {#cas-roadmap}

CAS is experimental (see [status](/antalya/cas#status)): settings and the SQL surface can still change.
This page tracks what already works, what is still ahead, and — since a project this deep in
adversarial verification collects real dead ends — what was tried and deliberately not shipped.

## Shipped {#shipped}

**Storage and object model.** Content-addressed blobs deduplicated across every replica sharing
a pool; immutable part manifests; a pluggable blob-hash algorithm (`cityhash128` default,
`xxh3-128`, or `sha256`) fixed per pool at creation for new writes; a text envelope on every object (JSON Lines for control data),
with raw payload zones for blobs and manifests.

**Write path.** Conditional writes for mutable metadata/control objects; mandatory blob `HEAD`
followed by adoption or unconditional, multipart-capable publication; a bounded thread pool
fanning out multi-blob part materialization in parallel; carry-forward on mutation for `Wide` parts
(an untouched column is re-referenced, not re-hashed); experimental `Packed` parts, enabled explicitly through
`cas_allow_packed_parts`, with each base or projection `data.packed` archive published as one CAS
blob. `INSERT` and merge select `Packed` from the part-storage thresholds only when the actual
destination disk allows it. A mutation preserves the source storage type, except that destination
capability may change `Packed -> Full`; mutation does not provide `Full -> Packed` conversion.

**Read path.** Ref resolution to manifest to ranged blob reads, with a manifest-decode cache and
a part-folder view cache sitting on that path.

**Replication.** Fetch by relink between replicas sharing a pool — a replicated fetch publishes a
ref pointing at blobs the pool already has, with no blob payload bytes on the wire — with a publish-then-confirm
protocol that closes the sender-crash and stale-cache races a naive relink would be exposed to.

**Garbage collection.** An 18-phase round built on a causal ack-floor (no separate fence-and-recheck
phase); sharded folding (`cas_gc_shards`); condemn/spare bookkeeping; generation pruning with a
configurable retention window; a dry-run mode and a rebuild path for recovery.

**Mounts and identity.** Explicit `cas_server_root_id` per disk; a renewable mount lease with
observation-based reclaim of an expired predecessor (never trusting a foreign body's wall-clock
timestamp); clean decommission of a permanently departed pool member
(`SYSTEM CAS DROP POOL MEMBER`).

**Backends.** AWS S3 (`ETag`-based conditional dialect) is validated. Google Cloud Storage's
generation-token implementation and deterministic tests are complete, but its real-GCS release gate is
open: the regular `gcs_hmac` live tests passed on an earlier build. The `gcp_oauth` live tests and the held-delete and response-loss scenarios have not run against real GCS. A capability probe runs when a writable disk starts and refuses a backend that does not enforce the
conditions CAS depends on.

**Operability.** `system.cas_log`, `system.cas_gc_log`, `system.cas_gc`, `system.cas_disks`, and `system.cas_pool_members` for introspection;
`clickhouse-disks` commands `cas-fsck`, `cas-inspect`, and `cas-gc-dryrun`; the
`SYSTEM CAS` SQL control surface (`GC RUN`/`STOP`/`START`/`REBUILD`, `FSCK`, `FORGET`, `DROP POOL
MEMBER`).

**Coexistence.** `metadata_type = cas` is opt-in per disk; zero-copy replication keeps working
unmodified on disks that do not opt in — see [why CAS exists](/antalya/cas/) for the fuller
positioning.

## In progress / planned {#in-progress}

- **GCS and Azure real-store validation.** The `gcp_oauth` live tests and the held-delete and response-loss scenarios have not run against real GCS. CI does not supply the credentials required by `test_gcs_live`, so its live cases are skipped;
  Azure has no wired CAS conditional dialect. See [known limitations](#known-limitations) below.
- **WORM deployments.** A read-only disk mode exists today; a fuller write-once story — a pool
  served immutably, with pinned snapshots for read-only replicas — has a draft design and is not
  yet implemented.
- **Backup and restore.** See [Backups](#backups) below — this is further along as a design than as
  an implementation.
- **First-class local-disk pools.** Today a pool over local paths runs a minimal best-effort
  emulation of the token-conditional mutable-object dialect. Blob publication materializes a whole
  object and is serialized to retain a one-body memory bound. Making the
  local mode efficient in its own right is under consideration: a local CAS tier is a natural target
  for backups, pinned snapshots, and moving data between CAS tiers.

## Known limitations {#known-limitations}

- **Azure Blob Storage's REST API documents the equivalent conditional headers CAS needs, but no
  CAS conditional-write dialect is wired up for it yet** — untested, not validated by the capability
  probe. See [bucket requirements](/antalya/cas/bucket-requirements) and
  [the backend page](/antalya/cas/architecture/backend) for the AWS/GCS dialects that are wired.
- **Other S3-compatible object stores qualify only if they pass the capability probe** — a store
  that silently ignores conditional writes is refused at mount time rather than trusted. Bucket
  versioning must never have been enabled on plain S3. See [bucket requirements](/antalya/cas/bucket-requirements#capability-table).
- **An `encrypted` disk wrapping a `CAS` disk is not supported yet** — the disk is rejected when it
  is created (`Encrypted disk cannot wrap a content-addressed disk`). Layering a `cache` disk in front of `CAS` is the supported
  wrapper shape (see [configuration](/antalya/cas/configuration)); encryption at rest currently has
  to come from the object store side. Enabling `cas_allow_packed_parts` does not change this
  limitation.
- **Settings and the SQL surface can still change.** CAS is experimental: settings, `SYSTEM CAS`
  statements, system tables and metric names can change between releases. The pool format is covered
  by the [compatibility position](/antalya/cas#status): starting with 26.8 a later release reads a pool
  written by an earlier one. See also [migration](/antalya/cas/operations/migration).

## Backups {#backups}

Ordinary `BACKUP` and `RESTORE` already work for a table on a `CAS` disk — see
[backup](/antalya/cas/operations/backup) for how they behave and what the limits are. What follows is
about the `CAS`-native model, which is a different thing.

A `snapshot` / `mirror` / `fetch` / `restore` design is **approved but not implemented**. The
model is deliberately git-shaped: `snapshot` is instant and free (like `git tag` — it references
existing manifests, copies nothing); `mirror` is a continuous pull from a production pool into a
backup pool (like `git push --mirror`); `fetch` is a selective pull from a backup pool into a
fresh pool (a partial clone); `restore` is an in-pool relink (like `git checkout`, instant). One
closure-walk-and-hash-verification primitive is meant to serve all three pool-to-pool movements.
None of this is wired into the `BACKUP`/`RESTORE` SQL surface yet.

## Deliberately rejected directions {#rejected}

A short pointer list; the reasons and the counterexamples that drove each decision are in
[design history](/antalya/cas/architecture/design-history).

- A Merkle tree layer as a distinct object kind.
- Epoch-based reclamation as the GC core.
- An integer in-degree refcount instead of a folded edge set.
- A persistent, append-only namespace registry for GC discovery.
- Per-incarnation body keys as an alternative to an in-body incarnation tag.
- A separate all-shard fence-and-recheck phase per GC round.
- A sparse ref-id allocator with a certificate stack bolted on to prove completeness.
- Extending zero-copy replication instead of building a new mechanism — CAS is an alternative to
  zero-copy, not a replacement; both remain available.
