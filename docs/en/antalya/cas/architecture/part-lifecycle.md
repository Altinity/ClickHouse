---
description: 'The part-add protocol from local build through blob upload to promote, its crash points and their cleaners, and how each MergeTree operation maps onto it.'
sidebar_label: 'Part lifecycle'
sidebar_position: 6
slug: /antalya/cas/architecture/part-lifecycle
title: 'CAS Architecture — Part Lifecycle'
doc_type: 'reference'
---

# CAS architecture — part lifecycle {#part-lifecycle}

:::note
This page is for developers of CAS. To run CAS you do not need it. Start at the [overview](/antalya/cas).
:::

Publishing a `MergeTree` part on a `CAS` disk is one durable protocol,
`stageManifest → precommitAdd → putBlob → promote`, driven by `Cas::PartWriteTxn`
(`Pool/CasPartWriteTxn.cpp`). This page walks that protocol end to end: local build, the durable
order and why each step is where it is, every crash window and who cleans it up, and how each
`MergeTree`-level operation (insert, merge, mutation, detach, …) maps onto it. Manifest structure
and the ref table it writes into are covered on the
[manifests-and-refs page](/antalya/cas/architecture/manifests-and-refs); the fetch-side protocol
for replicated parts is on the [replication page](/antalya/cas/architecture/replication).

## The protocol {#protocol}

```mermaid
sequenceDiagram
    autonumber
    participant MT as MergeTree
    participant TX as CA transaction overlay
    participant PW as PartWriteTxn
    participant S3 as Object store

    rect rgba(140,190,140,0.12)
    Note over MT,S3: Phase A -- stage files before publishing the part
    MT->>TX: writeFile data.bin
    TX->>TX: hash and stage data.bin on local disk or S3
    MT->>TX: writeFile count.txt, columns.txt, ...
    TX->>TX: buffer inline candidates in memory or spill to local scratch
    MT->>TX: moveDirectory tmp_merge to final name (replicated merge)
    Note over TX: No committed source ref, rename affects only the overlay
    end

    rect rgba(120,160,255,0.12)
    Note over MT,S3: Phase B -- publish, per part, serially
    MT->>TX: commit
    TX->>TX: choose inline entries and read back any that spilled
    TX->>PW: stageManifest entries
    PW->>S3: PUT manifest, write-once, no preliminary HEAD
    PW->>S3: append ref-log PRECOMMIT, plus NamespaceBirth if needed
    Note over PW: precommit durable, the observe gate opens
    TX->>PW: fan out blob uploads, one task per unique BlobRef
    par blob 1
        PW->>S3: HEAD, then adopt or unconditional publish
    and blob 2
        PW->>S3: ...
    end
    PW->>PW: merge upload results on the owning thread, one no-throw swap
    TX->>PW: promote
    PW->>S3: append ref-log txn: retire old committed, Precommit to Committed, SetPublishedAt
    Note over PW: commit durable, then retire the build sequence
    end
```

**Phase A — staging.** `writeFile` immediately classifies each file by its path. Column data
files such as `data.bin` and mark files such as `data.mrk2` always use blob placement.
CAS stages these files on local disk by default. With
`cas_staging_backend = s3`, CAS stages each as a complete `[header][payload]` object and requires
native same-store copy on a writable mount. If the destination blob is absent, the first
publication can copy the staged object verbatim. To replace a condemned blob or publish the same
staged file again, CAS streams the payload with a fresh tag.

Writers for files eligible for inline placement share a 16 MiB memory budget across all parts
in one disk transaction. The budget counts the capacity of payload buffers, including those
retained after `finalize`. If a file grows beyond 1 MiB or the writer cannot reserve its next
buffer, the writer copies the buffered bytes to a temporary file in `cas_scratch_path` and
continues writing there. This limits memory held in payload buffers at the cost of extra local
I/O, even with `cas_staging_backend = s3`. To track spills caused by the shared budget, use
[`CASInlineWriteMemoryBudgetSpills`](/antalya/metrics-and-events#cas-manifest-inline-budget).

The diagram shows a replicated merge with no committed ref under the temporary
name. The rename changes only the name in the transaction's overlay. Ordinary
`INSERT` and non-replicated merges commit the part under its temporary name
first, then [rename the committed ref](replication.md#detach-attach-drop).

When rebuilding a text index, a separate transaction can publish temporary
segments under the same part name. Both `moveDirectory` and `publishStaging`
may discard this base only if the manifest is nonempty, every path starts with
`text_index_tmp/`, and the staged part has both a finalized write and a
top-level file. A captured base must still match. This preserves other nested
files, including projections, even if the transaction adds a top-level file
after the rename.

When keeping a base, `moveDirectory` moves its ref immediately. Readers see
the original files under the new name until `commit` publishes the edits.
If the destination already has writes or removals staged against its own
base, the rename fails with `CAS_OWNERSHIP_CONFLICT` before moving the ref.
Otherwise a removal intended for the old destination could delete a file
at the same path in the source.

File collisions are checked before transferring any staged entries. Once
the transfer starts, an exception leaves the entire disk transaction unable
to commit. Retry with a new transaction after checking the current refs.
Discarding the transaction does not undo a ref change that already took effect.

**Step 1 — `stageManifest`.** At commit, CAS chooses which files to store inline using the
[manifest limits](/antalya/cas/architecture/manifests-and-refs#part-manifests) of 1 MiB per file
and 16 MiB per manifest. These limits apply independently of the writer memory budget. For example,
if `checksums.txt` spilled because other writers held the available memory, CAS can read it back
from local scratch, verify its hash, and store it inline. Building and encoding the manifest can
use additional memory.

`stageManifest` checks the limits before writing the manifest and assigns it the
`ManifestRef` `{epoch, build_seq, ordinal++}`. The encoder refuses
a bad or duplicate entry path (such as a `..` segment), which no writer builds (`LOGICAL_ERROR`), and
a line over the line cap, which an oversized legal input can produce (`LIMIT_EXCEEDED`). The sealed body is then decoded
with the readers' own decoder, so nothing a reader would reject is written; such a body fails with
`CORRUPTED_DATA` before any object exists. The decode also records the blob leaves that `promote`
checks. The body goes out
with a conditional create and no preliminary `HEAD`. Blob publication is different; manifests
remain small write-once metadata objects. Both a definite failure and an unresolved
outcome throw retry-later.

**Step 2 — `precommitAdd`.** The intent — target namespace, final ref name, manifest — is recorded
before the append, because an unresolved append may have landed anyway. One ref-log transaction
adds the precommit binding. A same-name birth is refused with retry-later while the catalog still
says `Removing`; once the predecessor row is absent, creation receives a new opaque life id and
starts its own stream. On return the precommit is durable, and only now may the writer adopt
existing blobs.

**Step 3 — blob materialization fan-out.** One task per unique `BlobRef`, deterministic dispatch order, one
pre-sized result slot per ref (see the write-path sequence on the
[blob-protocol page](/antalya/cas/architecture/blob-protocol#conditional-write-sequence)). The
calling thread only submits and joins, never occupies a pool slot, so a pool of size one degenerates
to a correct serial run and can never deadlock. The contract is merge-nothing: if any task threw,
nothing is merged and the first error in dispatch order is rethrown. Results are folded into the
dependency set on the owning thread, into a copy, committed by one no-throw swap. Every physical
task starts with blob `HEAD`; a present body without a deletion intent or a completed publication yields an
explicit `Materialized` proof. A trusted source manifest instead yields `TrustedManifest` without
blob I/O. Pool size is the
server setting `cas_blob_upload_pool_size` (default 64).

**Step 4 — `promote`.** Sends no manifest request: the leaves recorded by `stageManifest` are the
dependency set. It sets the commit
state to Uncertain before the append — past that point, failure is no longer proof of the negative
— then checks that the precommit is still the live owner and validates explicit dependency proofs.
`Materialized` leaves are edge-protected; `TrustedManifest` leaves are trusted through the durable
source-manifest edge with no per-file `HEAD`; anything else is a `LOGICAL_ERROR`. The
whole thing lands as one ref-log record: optional retirement of the old committed binding, the pure
Precommit-to-Committed owner move, and `SetPublishedAt`. Promotion emits no blob deltas — the
manifest never loses an owner, so it is net zero.

## Crash points and their cleaners {#crash-points}

This table is the single best summary of the design's crash-safety story: no row loses committed
data or leaves a dangling reference. In C6 and C10 the part itself may take effect; C3 and C11
leave only a precommit binding.

| # | Crash window | Left behind | Who cleans it |
|---|---|---|---|
| C1 | During staging | Local temp files, or S3 staging objects | Local: unconditional cleanup plus buffer destructor. S3: the transaction deletes it on commit or abort (best-effort); after a crash, the next mount of the same `server_root_id` sweeps it, or `SYSTEM CAS DROP POOL MEMBER` drains it |
| C2 | After `stageManifest`, before `precommitAdd` | An unreferenced manifest body | Writer's best-effort exact-token delete; durable backstop is the orphan-manifest sweep |
| C3 | `precommitAdd` returned Unresolved | A possibly-live precommit binding | Intent recorded pre-append; `abandon` appends the exact removal, tolerating absence. The body is never writer-deleted |
| C4 | Between `precommitAdd` and `promote` | A live precommit plus uploaded blobs | No resume path exists. Removed by `abandon`, else by a fenced successor's stale-precommit sweep |
| C5 | Mid blob fan-out | Already-uploaded blobs | Nothing merged; blobs become `GC`-reclaimable debris; the part is not published |
| C6 | `promote` append Unresolved | The ref may or may not be committed | Commit state Uncertain — the relink layer maps this to "retry the whole fetch", never to a byte fetch. The client sees `outcome is unknown` |
| C7 | A later part throws after earlier parts published | A partial multi-part commit | Precise rollback: drop only the refs this call created, matching the exact manifest — never clobbers a concurrent writer's repoint |
| C8 | Transaction destroyed uncommitted | Open builds | Destructor abandons every build |
| C9 | Namespace dropped mid-build | — | One atomic flag; every further op fails closed at the alive check |
| C10 | `promote` ref-log `PUT` committed, then the install was refused: the mount fence or the install admission failed after the create, or the table changed before installation | A durable promotion this server has not installed; the ref lane needs recovery | The next ref-log recovery installs it. The in-memory part was already rolled back, and part cleanup later drops the ref. A restart before that drop brings the part back on `MergeTree`; on `ReplicatedMergeTree` the part has no Keeper entry and startup detaches it as `ignored_<part>`. The client sees `is durable but was not acknowledged`. When the install was refused at the admission, the message says the write may still take effect; when the table changed before installation, it says only that the lane needs recovery. If a successor's tombstone already holds the slot, the `PUT` conflicts instead and nothing is durable: the client sees `INVALID_STATE` with `was CLOSED by a successor's`, the write was never acknowledged and the lane is closed |
| C11 | `precommitAdd` ref-log `PUT` committed, then the install was refused, as in C10 | A durable precommit binding this server has not installed | The next ref-log recovery installs the binding; the part is never published. `abandon`, else the stale-precommit sweep, removes it. The client sees `is durable but was not acknowledged` with `the part is never published`. A conflict with a successor's tombstone gives the same result as in C10 |

What each client-visible message means is in
[CAS commit errors](/antalya/cas/operations/troubleshooting#cas-commit-errors).

## The repoint {#repoint}

Writing into an already-committed part — an `ALTER`-style metadata rewrite, or any standalone
write against a committed source — never mutates the existing manifest. It writes a **new**
manifest over the (possibly partly reused) blob set and moves the ref to it in one ref-log record.
Unchanged columns are adopted by hash through a tokenless evidence dependency with no `HEAD` and no
`GET`; changed columns are fresh uploads. A repoint therefore costs zero bytes moved for the
carry-forward portion of the file set — only the changed content re-uploads.

## Part removal {#part-removal}

Removing an outdated part from a `CAS` disk is one atomic ref-log record that drops the part's ref.
`MergeTree` does not rename the part to `delete_tmp_<name>` first, as it does on other disks, and it
does not unlink the part's files one by one. A removal costs one ref-log transaction and no manifest
write, whatever the number of files or projections. A crash leaves either the part or no part.

## How each MergeTree operation maps {#operation-mapping}

| Operation | CAS mechanics |
|---|---|
| `INSERT` | Publish under the temporary name, then rename. Projections share the parent part's transaction |
| Merge | A replicated merge renames before disk commit. A non-replicated merge commits first. `<proj>.tmp_proj → <proj>.proj` changes the path prefix inside the staged part |
| Mutation | `createHardLink` per unchanged file: a source staged in *this* transaction copies the entry and its pending-blob record; a **committed** source records a tokenless evidence dependency with no `HEAD` and no `GET`. A mutation is a manifest rewrite where zero bytes move for the carry-forward |
| `ALTER` / metadata rewrites | Standalone writes into a committed part, i.e. a repoint |
| Outdated-part removal | One ref drop, see [Part removal](#part-removal) |
| `DROP PART` | The part becomes outdated and is removed as in [Part removal](#part-removal): one ref drop |
| `DROP TABLE` / `DETACHED` / `UNFREEZE` | A namespace or prefixed-ref drop. Blobs are never deleted here — removal is pointer-unlink plus deferred `GC` |
| `RENAME TABLE` | In an `Atomic` database the table keeps its UUID and namespace; nothing moves. When the namespace changes (a non-`Atomic` layout), every ref and verbatim file is republished into the new namespace and the old one is dropped. The move is not atomic: a failure leaves the table split across both namespaces. Keep both sides as they are and escalate: an unchanged source does not make a rerun safe, and an existing destination can block it |
| `FREEZE` / `BACKUP` / `RESTORE` / cross-disk `MOVE` | Each wraps the whole clone in one disk transaction, because a CAS part is one atomic unit |

`FREEZE` is the one operation that materializes real bytes into a genuinely separate shadow
namespace rather than reusing a table's own ref names — that shadow namespace is a `GC`
reachability root, and `UNFREEZE` releases its refs.

## Reads while a part is in flight {#in-flight-reads}

Read-your-writes for a part still inside an open transaction is served by an explicit overlay
rather than by any durable object. One deliberate subtlety: the bare part directory reports as absent in the
overlay, so cleanup of a deduplication-rejected temporary part does not mistake it for a real part.
