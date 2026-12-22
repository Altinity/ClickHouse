---
description: 'What a namespace is, the opaque life_id that qualifies every object it owns, the pool-wide namespace catalog, and a namespace lifetime end to end from first write to catalog-row deletion.'
sidebar_label: 'Namespaces'
sidebar_position: 10
slug: /antalya/cas/architecture/namespaces
title: 'CAS Architecture — Namespaces'
doc_type: 'reference'
---

# CAS architecture — namespaces {#namespaces}

:::note
This page is for developers of CAS. To run CAS you do not need it. Start at the [overview](/antalya/cas).
:::

A namespace (`Cas::RootNamespace`) is the opaque, per-table, per-server string under which one table's part
manifests and one ref table live. The wiring layer composes it, for example `srv1/store/<u3>/<uuid>@cas@` for
a table of an `Atomic` database (`srv1/data/<db>/<tbl>@cas@` otherwise), or
`srv1/shadow/<backup>/store/<u3>/<uuid>` for a `FREEZE` shadow. `CAS` never interprets its contents beyond a
shape check: non-empty, no empty or reserved path segment, at most 512 bytes (`kMaxNamespaceBytes`).

This page covers the namespace itself: its physical identity, the catalog that is the sole authority for
whether it exists, and its lifetime from first write to the deletion of its catalog row. The ref table of a
namespace is on the [manifests-and-refs page](/antalya/cas/architecture/manifests-and-refs#ref-table).

Names used here and their user terms: a namespace is one table on one server; a *life* (`life_id`, the
catalog field `incarnation`) is one lifetime of a namespace name between its creation and its removal. A
"conditional write" is the store's create-if-absent or replace-if-unchanged; the code calls the token-guarded
form a compare-and-swap.

## `life_id`: the physical identity {#life-id}

A namespace **name** can be reused: a table dropped and recreated keeps the same name. What is never
reused is the **physical identity** that keys every durable object under that name. So a stale reader of
the old life can never be handed bytes of the new one. That identity is `life_id`: an opaque, pool-wide,
randomly minted 128-bit value (two `thread_local_rng` draws, `Pool/CasRefCatalog.cpp`). A zero draw is
retried, because `0` is reserved as "never a valid life". In the code it is the catalog's `incarnation`
field, aliased as `NamespaceLifePhysicalId`. Paired with the namespace name it forms
`NamespaceLifeId{ns, incarnation}` (`Primitives/CasNamespaceLifeId.h`).

`NamespaceLifeId` has no default construction and no conversion from a bare namespace name. Code that
holds only the name cannot address a ref object or a namespace file, so a missing life qualifier is a
compile error, not a runtime aliasing bug. A permanent `NamespaceLifeId` comes only from `fromCatalogEntry`,
read off one immutable catalog cut. That makes "this life belongs to this name" a catalog fact, not
something a caller could reconstruct wrongly.

`life_id` is written as 32 lowercase hex digits. It appears in exactly the two subtrees a life owns (see the [storage-layout key table](/antalya/cas/architecture/storage-layout#key-table)):

| Subtree | Contents |
|---|---|
| `cas/ns/stream/<life_id>/` | The immutable `_log`/`_snap` ref-transaction history |
| `cas/ns/state/<life_id>/` | The mutable `_ckpt` checkpoint and any namespace-owned `_files/` |

Part manifests do **not** carry `life_id`: a manifest already has its own globally unique identity (`{writer_epoch, build_sequence, manifest_ordinal}` under the server root, see the
[manifests-and-refs page](/antalya/cas/architecture/manifests-and-refs#part-manifests)) and needs no
further qualification. Loose mountpoint objects under `roots/` are outside namespace ownership
altogether and carry no `life_id` either.

## The namespace catalog {#catalog}

One pool-wide object, `cas/ref_catalog` (`Layout::refCatalogKey`), is the sole authority for which
namespaces exist. It is read on every fold round and every ref-table recovery. Each lifecycle transition
changes it with one conditional write against the read token. Its entries are ordered by namespace bytes,
strictly ascending, with no duplicate name. Both the encoder and the decoder enforce this, so an
out-of-order or duplicate catalog can never become durable.

Each row (`CatalogEntry`) carries:

| Field | Meaning |
|---|---|
| `ns` | The namespace name |
| `state` | `Creating`, `Live` or `Removing`; see below |
| `incarnation` | The `life_id` for this row, nonzero, never reused |
| `creator` | The identity of the mounted writer that creates this row: server id, writer epoch and the mount's fence generation at admission. The fence generation is a local counter that changes on every lease loss (see [the mount lease](/antalya/cas/architecture/mounts-and-leases#mount-lease)). Present exactly when `state == Creating` |
| `removal_started_round` | The `GC` round observed when removal began. Present exactly when `state == Removing` |

The stored state words `creating`, `live` and `removing` are append-only, like every stored enum in
`CAS`: a catalog written by one build is read by another, so a value is never renumbered or reused.

```mermaid
stateDiagram-v2
    [*] --> Creating: casAdmitEntry -- fresh random life_id, creator fence stamped
    Creating --> Live: completeCreation -- publish genesis _ckpt, then flip, clear creator
    Creating --> Creating: a live foreign creator fence -- retry later, no steal
    Creating --> Live: reconcileStaleCreator finds the creator fence provably dead,<br/>a fresh opener steals and completes it
    Live --> Removing: beginRemoving -- table drop, stamps removal_started_round
    Removing --> [*]: GC drains the row once a fold sealed positive cleanup evidence
    Creating --> [*]: cancelled as stalled -- the GC leader once the creator fence is provably dead,<br/>or the creating mount itself while no admission of the name is in flight there
    [*] --> Creating: a fresh createNamespace call, only once the old row is fully absent -- brand new life_id
```

Each row is linear: `Creating → Live → Removing → gone`. The catalog as a whole is not, for two reasons
shown above. A stalled `Creating` row can be completed or cancelled, depending on whose creator fence it
carries and whether that fence is alive. And a name becomes creatable again only once its previous row is
completely gone.

## Lifetime end to end {#lifetime}

### Creation, on first write {#creation}

No statement creates a namespace. It is created the first time anything resolves its ref table
(`CasRefLedger::resolveNamespaceLife`, at most 32 loop attempts). If the catalog has no row for the name, the
resolving mount admits a `Creating` entry with its own creator fence and a fresh `life_id`
(`CasRefCatalog::createNamespace` → `createNamespaceStep1`). Each decision mints a new `life_id`. An
attempt of unknown fate is decided again on a fresh read and is never resent. Two more steps make it usable:

1. **Publish the genesis checkpoint.** The first `_ckpt` ever written for this `life_id` carries
   `life_epoch = creator.writer_epoch`. Only this writer knows the namespace's genesis epoch.
2. **Flip to `Live`.** One conditional write moves the row from `Creating` to `Live` and clears `creator`.

Both steps recheck the resolving mount's own fence before writing. A mount that lost its lease during
creation reports `FencedOut` instead of completing. Several openers that race on a new name all see "no
entry", but only one wins the admit. The rest see `Superseded`, re-read the catalog and find the winner's
`Creating` row.

An opener that finds a `Creating` row under a **different** mount's creator fence does not force it. While
that fence is provably alive, the opener retries later. Once the fence is provably dead, `reconcileStaleCreator`
lets the opener take the row onto its own fence and finish both steps itself. "Provably dead" is the same
slot classification the `GC` leader uses ([below](#stalled-creating)).

#### Stalled `Creating` rows {#stalled-creating}

A failed cold admission (any first mutating access that wrote the `Creating` row) often has no opener coming
back for its row. A row left `Creating` owns no data, because nothing can be published under it. But it stays
in the catalog: once every table of a pool is dropped, such rows alone keep `GC` from deleting anything, since
an emptied pool is proven empty only by a catalog with no rows. Two actors cancel such rows.

**The `GC` leader** cancels a `Creating` row whose creator's mount slot certifies that the creator's writer
epoch cannot finish it. It does so in `ReconcileNamespaceCatalog`, the catalog cleanup each round runs before
its fold, from a pool's second round on (`Gc::drainCompletedRemoving`). Each cancel is one exact conditional
write on the catalog. The row's `_ckpt` is left to the namespace janitor. An opener that takes the row over at
a later epoch, or a `DROP` that cancels it, wins the write first, and the cleanup leaves the row to it. The
leader reads each creator's slot once per round (`probeCreatorSlot`, `CatalogLifecycleReconciler`):

| Creator's slot | Classified | The leader |
|---|---|---|
| a later writer epoch than the row's | terminal | cancels the row |
| the row's own epoch, with a `GC` fence or a farewell | terminal | cancels the row |
| the row's own epoch, no fence or farewell | live | keeps the row |
| an older epoch, fenced or not: it says nothing about this creator | live | keeps the row |
| absent | absent | keeps the row: absence proves nothing about liveness |
| does not decode | undecodable | keeps the row; one `WARNING` per creator per round |
| the read fails | — | keeps that creator's rows for the round; one `WARNING`; goes on with other rows |

A wall-clock expiry is never a certificate. Each cancel the leader sees succeed logs one `INFO` line. A
foreground refusal under a `Creating` row (a table drop or a table open that finds one) names the creator's
server id, its writer epoch and the state of its slot. A
`live` row turns terminal when its creator mounts again, which takes a new writer epoch, or when the leader
fences the creator's slot. A member removal also makes them terminal: its claim takes a later writer epoch,
and its drain drops the `Creating` rows under the member's namespaces itself.

**The creating mount.** A cold admission that fails after it wrote the row, on a server that keeps running,
leaves the row under that server's live writer epoch. No certificate covers that epoch, so the `GC` leader
keeps the row. The creating mount removes it itself (`CasRefLedger::cancelIdleOwnCreatingRows`). Every tick
of its `GC` scheduler, leader or follower, scans the catalog and cancels up to 16 rows that carry its exact
live creator fence and whose name has no admission in flight on that server. The idle check is repeated
inside the catalog's write lane, and the cancel is the same exact conditional write as the flip to `Live`, so
at most one of them lands. A retry that resumes the row before the cancel finishes the creation; a retry that
loses creates the namespace under a fresh `life_id`.

The scan costs one catalog `GET` per tick on a healthy store. Each cancel can add one catalog `GET` and one
conditional write, and a refused write one more `GET`. A read-only mount, a mount with `GC` disabled and a
stopped scheduler run no such pass. The row then stays until the server restarts or `GC` fences its mount
slot. The operator view is [`Creating` rows in the catalog](/antalya/cas/operations/debugging#creating-catalog-rows).

### Removal {#removal}

Four operations remove a namespace through `CasRefLedger::dropNamespace`
(`ContentAddressedTransaction.cpp`, `Tools/CasDecommission.cpp`):

| Operation | Namespace removed |
|---|---|
| `DROP TABLE`, and every operation that reduces to it | the table's namespace |
| a table rename that moves the data to a new namespace | the source namespace |
| `SYSTEM UNFREEZE` | the `FREEZE` shadow namespaces under the backup name |
| `SYSTEM CAS DROP POOL MEMBER` | every namespace of the removed member |

`dropNamespace` runs three steps:

1. Close the namespace's local positive-mutation lane. New positive writers are refused while the in-flight
   ones drain.
2. Move the catalog row from `Live` to `Removing` in one conditional write (`beginRemoving`). It stamps
   `removal_started_round` with the `GC` round currently observed.
3. Append **one** ref-log transaction. It removes every current committed and precommit binding and ends with
   a terminal `RemoveNamespace` op.

The terminal `RemoveNamespace` transaction is exempt from the usual operation-count and per-operation limits, because it only shrinks state. It still needs mount admission, and it can fail on a catalog change or a store error.

When the drop fails before the row is `Removing`, what happens to the lane depends on whether a write was sent:

- No attempt of the `Live -> Removing` write was sent (for example a failed catalog read or
  `gc/state` read, a lost lease, or a row that changed before the write): nothing can land. The lane
  reopens if a fresh read still shows the original `Live` row under the same mount fence, and no
  earlier attempt on this runtime left a write that may still land.
- An attempt was sent and the row is not proven `Removing`: the write may have reached the store and
  may still land. The lane stays closed, even if a fresh read shows the original `Live` row.

A runtime acquired for a row that is already `Removing` (a presence probe, a retried `DROP TABLE`)
refuses writes from the moment it exists with "is Removing" and serves no reads. A failed removal does
not reopen it.

A lane closed by an unresolved removal write has two ways out: a retried `DROP TABLE` that completes
the removal, or a remount of the disk (a server restart, or the self-remount after a lost lease). A
remount reopens the lane but does not cancel the write. Until one of the two happens:

- Writes to the table fail with a retry-later error that says "a removal write may still land".
- Reads see the table as absent, although the catalog row can still be `Live`.
- The ref-table cache does not evict the table, because a fresh runtime would start with the lane open.
- The server logs `the outcome of its Live -> Removing catalog write is unknown` once per drop attempt
  that ends this way.

If the write lands after a remount, the row becomes `Removing` while the table keeps accepting writes
and serving reads. The stop comes when an admission reads the row: a restart, a remount, a
`DROP TABLE`; on the server that is the `GC` leader, also its next `GC` round. An eviction of the
runtime or a presence probe is not a reliable stop. From then on writes fail with "is Removing" and
reads see no files. Without a terminal record `GC` does not erase the row and deletes none of the
table's live data; it still cleans what the table itself dropped, as for a live table.

The writer deletes nothing at this point. No blob, manifest or ref-log object disappears here; only
pointers move, like an ordinary [`DROP TABLE`](/antalya/cas/architecture/part-lifecycle#operation-mapping)
on any other ref.

### What `GC` does with a `Removing` namespace {#gc-and-removal}

The terminal `RemoveNamespace` transaction is folded like any other ref-log record, during the
[round's fold phases](/antalya/cas/architecture/garbage-collection#the-round). Folding it stamps
positive **cleanup evidence** onto that `life_id`'s row in the new fold seal. There is no physical listing
and no handshake: the evidence is a fact about which ref-log transaction folded.

The **next** round's `ReconcileNamespaceCatalog` phase is what actually removes the catalog row: it reads
the just-adopted parent fold seal, and for every `Removing` row whose life carries durable cleanup
evidence, it deletes the catalog entry with an exact conditional write before the round does anything else.
Evidence is sealed in round *n* and the row is deleted in round *n+1*. So removal needs no separate proof of
physical emptiness: by the time the row is deleted, a fold has already proven its ref history drained.

A `Removing` row without cleanup evidence for 10 rounds or more after `removal_started_round` is stuck
(`gc_stuck_removal_rounds`, a built-in value, not a setting). The leader logs
`CAS GC namespace removal is stuck` every round, with the reason: the terminal record has not folded, or a
ref-log body is unreadable. It counts `CASGCStuckRemovals` and the gauge `namespaces_stuck_removing`
(`stuckRemovalWarning`, `Gc/CasGc.cpp`). The operator procedure is
[stuck removal](/antalya/cas/operations/troubleshooting#stuck-removal).

### What disappears, and when {#what-disappears}

| Object class | Reclaimed by | When |
|---|---|---|
| Catalog row (`cas/ref_catalog` entry) | `GC`, [`ReconcileNamespaceCatalog`](/antalya/cas/architecture/garbage-collection#reconcile-namespace-catalog) | The round after the fold that sealed cleanup evidence for this life |
| Part manifest bodies | `GC`, [`DeleteRemovedPartManifests`](/antalya/cas/architecture/garbage-collection#delete-removed-part-manifests), for every manifest that had a committed or precommit binding. The [orphan-manifest sweep](/antalya/cas/architecture/manifests-and-refs#orphan-sweep) handles manifests that never acquired an owner | After `GC` commits the fold of the removal transaction, independent of the catalog row |
| Blob bodies | The ordinary pipeline: condemn, delete the body, remove the intent | Whenever the manifests that named them stop being live, same as any other blob |
| Ref stream/state objects (`_log`, `_snap`, `_ckpt`, `_files`) under the dead `life_id` | The perpetual namespace janitor ([`DeleteRemovedNamespaceObjects`](/antalya/cas/architecture/garbage-collection#delete-removed-namespace-objects)) | Best-effort, in bounded `LIST` pages under a per-round time budget, whenever it next lists a key whose `life_id` is absent from a fresh catalog cut. It skips every life the catalog still names |

The janitor is leak-only: an ordinary failure leaves debris for its next page and does not fail the round, and
it never blocks progress on an unreadable key. `SYSTEM CAS GC STOP` does not cancel it: the janitor stops
when the round loses the lease or its time budget runs out, and a stop waits for a running round. Cancelling
the query of a manual round ends the janitor too, and the round ends as `Cancelled` after its commit.

### Recreate while removing {#recreate-while-removing}

A `createNamespace` call for a name whose catalog row is still `Live` or `Removing` is a misuse
`LOGICAL_ERROR`. The open loop (`resolveNamespaceLife`) filters that case out first and reports a typed
retry-later error instead: `creation waits for its terminal fold and catalog removal to complete`. A
caller that keeps resolving the same name keeps retrying until the row is gone.

Once `ReconcileNamespaceCatalog` has deleted the row, the name is free again. The next opener mints a
**new**, independently random `life_id`, never the retired one. The old physical identity is never revived.
Every key written under it (`_log`, `_snap`, `_ckpt`, `_files`) stays addressed by a value nothing will mint
again. A reader that still holds the old `NamespaceLifeId` sees only stale or absent data, never a byte of
the new life.
