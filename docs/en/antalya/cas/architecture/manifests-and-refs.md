---
description: 'Part manifest structure and lifecycle, the ref table as the only mutable pointer in the data path of a CAS pool, the ref log, recovery, and the orphan-manifest sweep.'
sidebar_label: 'Manifests and refs'
sidebar_position: 5
slug: /antalya/cas/architecture/manifests-and-refs
title: 'CAS Architecture — Manifests and Refs'
doc_type: 'reference'
---

# CAS architecture — manifests and refs {#manifests-and-refs}

:::note
This page is for developers of CAS. To run CAS you do not need it. Start at the [overview](/antalya/cas).
:::

A part manifest is the immutable file list of one `MergeTree` part. A ref is the mutable pointer
from a part name to the manifest that currently backs it. A ref is the only mutable pointer in the
data path. The control objects (the catalog, `gc/state`, the mount leases) are replaced by
conditional writes.

This page covers what a manifest contains, how a manifest becomes reachable or an orphan, how a ref
change is published, and how a server recovers a ref table after a crash or a fresh mount. The
user terms are in the [glossary](/antalya/cas/how-it-works#glossary): "ref log" is the stream of
log objects of this page, and the code calls the writer of one table's ref log its "lane". In this
page "`CAS`" in a phrase like "round `CAS`" means compare-and-swap, a conditional write.

The write and promote sequence that drives these primitives is on the
[part-lifecycle page](/antalya/cas/architecture/part-lifecycle). How `GC` folds ref history into blob
liveness is on the [garbage-collection page](/antalya/cas/architecture/garbage-collection).

## Part manifests {#part-manifests}

A manifest (`cas_part_manifest`, `Formats/CasPartManifestFormat.h`) has four top-level fields:

- `ref`: its own id, repeated in the body so a reader can check the body against its key.
- `root_namespace_id`: the owning namespace, likewise repeated.
- `payload_digest`: integrity and debugging only. It is never a key, a deduplication input or a `GC` edge.
- `entries`: strictly ascending by path after decode.

Each entry is `{path, placement, BlobRef, blob_size, inline_bytes}`. The placement is `Inline`
(the bytes ride in the manifest's raw payload zone) or `Blob`. The hash algorithm travels **per
entry**, so one manifest may mix algorithms if the pool admits more than one.

A manifest holds **no** offsets, projections field, codec info, parent-manifest link, source edges
or incarnation token. One blob is one file's bytes, and a read window is
`{blobKey, blob_header_len, blob_size}`. A projection is an ordinary entry whose path has a `.proj`
component. A `Packed` part is one entry, `data.packed`, which is one blob. The incarnation token is
the backend `ETag` observed by a `HEAD`. It is never stored in the manifest.

**The manifest id is neither a content hash nor random.** It is
`ManifestRef = {writer_epoch, build_sequence, manifest_ordinal}`: the durable writer epoch, a
build sequence that grows within the epoch, and an ordinal that grows within the build. No id is
reused, by construction. The `GC`-level identity is the pair `ManifestId = (RootNamespace,
ManifestRef)`. Two namespaces may carry the same `ManifestRef`.

The manifest object lives at `cas/manifests/<namespace>/<epoch-hex>-<sequence-hex>/<ordinal>.zst`
(`Layout::manifestKey`).

`stageManifest` enforces these caps before it writes the body (`Pool/CasPartWriteTxn.cpp`,
`Pool/CasPartWriteTxn.h`, `Formats/CasFormat.cpp`). A breach is `LIMIT_EXCEEDED`:

| Cap | Limit |
|---|---|
| Entries per manifest | 1 048 576 |
| Encoded manifest text, before compression | 256 MiB |
| Longest line of the manifest text (one entry record) | 64 KiB |
| Total inline bytes | 16 MiB |
| Largest single inline entry | 1 MiB |

A manifest is written once with a conditional create and **never rewritten**. If the key is
already occupied, an object with the same bytes is adopted. A different object is an id collision
and fails with `CORRUPTED_DATA` before any owner transition names it. Rewriting a part therefore
writes a **new** manifest over the **same** blobs and moves the ref in one ref log record. That is a
repoint, described on the [part-lifecycle page](/antalya/cas/architecture/part-lifecycle#repoint).

## Manifest lifecycle and the orphan sweep {#manifest-lifecycle}

```mermaid
stateDiagram-v2
    [*] --> Staged: stageManifest, body PUT write-once
    Staged --> PrecommitOwned: precommitAdd, ref-log OwnerTransition, plus-one edges on fold
    PrecommitOwned --> Committed: promote, Precommit to Committed, no edge, net zero
    Committed --> OwnerRemoved: drop or repoint or namespace removal, minus-one edges
    OwnerRemoved --> [*]: GC deletes the body after the decrements are sealed

    Staged --> OrphanA: writer died before precommitAdd
    OrphanA --> [*]: writer best-effort delete, else the orphan sweep

    PrecommitOwned --> DanglingPrecommit: writer died before promote
    DanglingPrecommit --> OwnerRemoved: binding removed by abandon or a later mount's stale-precommit sweep
```

Two failure classes matter here:

- **Pre-precommit orphan.** The body exists but no ref log record ever named it. It contributes no
  edges and nothing protects it. The orphan sweep below reclaims it.
- **Dangling precommit.** The transaction died between `precommitAdd` and `promote`. Nothing resumes
  it: a `PartWriteTxn` is never persisted. A ref log transaction must remove the binding. Either the
  live writer's own `abandon` does it, or the stale-precommit sweep of a later mount of the same
  server id does. That sweep runs on the first touch of a recovered table. It removes the precommits
  whose `manifest_ref.writer_epoch` is below the live epoch, and it retries with a backoff until a
  pass finds none (`CasRefLedger::sweepStalePrecommitsNow`). `GC` never removes a precommit. Only
  after the minus-one edges are folded does `GC` delete the body, on the ordinary owner-removal path.

The writer's best-effort cleanup **skips** the precommit target once a precommit was attempted,
including an attempt with an unknown outcome. A body that turns out to be a live precommit must not
be deleted: `GC` would find a live precommit without a body and hold its fold barrier forever.

### The orphan-manifest sweep {#orphan-sweep}

The [sweep interval](/antalya/cas/configuration#orphan-manifest-sweep-schedule) controls when an
ordinary fold may plan a page. Each manifest on that page must have a build prefix below the
watermark in its writer's mount lease to be considered for deletion. A missing lease retains the
manifest regardless of its age. For a namespace in the catalog, the sweep also checks ownership
and fold coverage. It rereads the catalog before fetching candidate bodies, as described below.
The fold derives the blob-source retirements from each validated body. The `DeleteOrphanManifests`
phase of the round ([orphan sweep](/antalya/cas/architecture/garbage-collection#phase-16-orphan-sweep))
deletes that body after the round commits the retirements.

The page reads an initial catalog cut `K0`. The mount floor applies to every candidate, including
manifests whose namespace is absent from `K0`: a writer can stage a manifest before its first
`precommitAdd` creates the catalog row. An active build, or a build above a lagging published floor,
must therefore be retained even when no row exists.

Ownership recovery and fold coverage use the row from `K0`. After collecting tentative candidates,
the page reads one more catalog cut, `K1`, after all floor observations and before any candidate body
is hinted or read. A candidate passes only if its namespace row is absent in both cuts or the full
`CatalogEntry` is equal in both. A row that appears, disappears, changes incarnation, or changes
lifecycle state retains that candidate. A change to another namespace does not block it. Recovery
never switches to a newer row during this page.

The second cut costs one extra catalog `GET` per page with tentative candidates; pages with none,
including list-only pages, do not read it. The floor is read once per namespace per page. Candidates
retained by `K1` increment `skipped` without refilling the nomination budget or rolling back the
decision cursor. A read or decode error, or an ambiguous life index in `K1`, fails planning before
body reads and before the new cursor can be adopted.

```mermaid
flowchart TD
    A["LIST one page of cas/manifests/<br/>read initial catalog K0"] --> B{"build-prefix eligible?<br/>mount floor, including rowless namespaces"}
    B -->|"epoch less than lease epoch"| ELIG["eligible, old-epoch debris"]
    B -->|"same epoch, min_active_build_sequence clears build_seq"| ELIG
    B -->|"no lease, or epoch ahead, or build may be live"| SKIP["skip"]
    ELIG --> ROW{"namespace row in K0?"}
    ROW -->|yes| C["protection view from K0:<br/>committed manifests, live precommits,<br/>and unfolded removal targets"]
    ROW -->|no| T["tentative candidate"]
    C -->|"key protected"| SKIP2["skip"]
    C -->|"not protected"| P{"deletion premise:<br/>fold coverage permits deletion?"}
    P -->|no| SKIP2
    P -->|yes| T
    T --> K["read and validate one post-floor<br/>catalog K1 for all tentative candidates"]
    K --> Q{"namespace row equal in K0 and K1<br/>or absent in both?"}
    Q -->|no| SKIP2
    Q -->|yes| GET["freeze candidate with exact GET"]
    GET --> D{"open and decode<br/>frozen body"}
    D -->|"cannot open or decode"| U["retain, skipped++ and undecodable++<br/>log exact key, advance decision cursor<br/>continue to later candidates"]
    D -->|decoded| I{"body ref and namespace<br/>match key?"}
    I -->|no| BAD["CORRUPTED_DATA<br/>fail-closed round error"]
    I -->|yes| R["derive exact blob-source<br/>retirement records"]
    R --> F["round CAS adopts retirements<br/>and advanced cursor"]
    F --> X["DeleteOrphanManifests phase: HEAD, compare with the frozen token,<br/>delete conditional on the HEAD token"]
    X -->|removed| E["emit ManifestDelete audit event"]
    X -->|absent| NF["spared"]
    X -->|"token ABA"| ABA["retain replacement<br/>CORRUPTED_DATA round error"]
```

The protection view is built from the **same complete replay** that writer recovery uses, and a
namespace whose view fails to build is added to an errored set with **all** of its deletions
skipped — an empty owner set is never substituted for a failed one. A body that cannot be opened
or decoded is likewise retained: it increments both `skipped` and `undecodable`, advances the page
decision cursor, logs the exact key, and does not prevent later candidates from being examined. It
is not repaired or deleted, and remains visible to `cas-fsck` as an unreachable object. A decoded
body whose ref or namespace does not match its key instead fails the round with `CORRUPTED_DATA`.

For every legal nomination, the sweep derives exact source-retirement records for the body's blob
entries. The fold places those retirements in the new generation, and the round `CAS` adopts both
that generation and the advanced sweep cursor before any manifest body is deleted. This is the
same adopt-before-delete safety ordering as owner removal; here the retirements come directly from
the frozen body rather than from a ref log minus-one. The `DeleteOrphanManifests` phase then removes
each body with a version-checked `remove`. Each outcome emits a `ManifestDelete` row: `Ok` for a removal, `Skipped` with
`ObjectAbsent` when the `HEAD` finds no body, `Ok` with `ObjectAbsent` when the body is gone at removal, and
`Failed` when the token changed; the last also fails the round with `CORRUPTED_DATA`.

Operators can find rounds that retained undecodable bodies through
`system.cas_gc_log` and the `phase_metrics['manifests_undecodable']` count on `PhaseFinish` rows for
`DeleteOrphanManifests`:

```sql
SELECT event_time, gc_round_attempt_id,
       phase_metrics['orphan_manifests_retained'] AS retained,
       phase_metrics['manifests_undecodable'] AS undecodable
FROM system.cas_gc_log
WHERE event_type = 'PhaseFinish'
  AND phase = 'DeleteOrphanManifests'
  AND phase_metrics['manifests_undecodable'] > 0
ORDER BY event_time DESC;
```

## Source edges: how a manifest makes blobs live {#source-edges}

Blob liveness is a **set of source edges**, not a counter (`Gc/CasBlobInDegree.h`). A set makes the
`GC` fold idempotent. An edge id is `sourceEdgeId(ManifestId, path)`: a hash over the namespace,
epoch, build sequence, ordinal and path. It identifies the edge. It is not a content hash.

Nothing writes an edge when a manifest is written. Edges appear when `GC` folds a ref log transaction
that changes ownership (`manifestEdgesOfTxn`, `Pool/CasRefProtocol.cpp`):

| Owner transition | Edge |
|---|---|
| Add precommit | `+1` per blob entry |
| Remove precommit, remove committed | `-1` per blob entry |
| Promote | none: the manifest keeps an owner, so the net change is zero |
| Move (rename of a committed ref) | none: the owner does not change |

Inline entries produce no edges. They have no separate object to reclaim.

## The ref table {#ref-table}

A ref is the only mutable pointer in the data path, so the concurrency design of the writer is
concentrated here.

- **Name** — a canonical clean relative path, in practice the part directory name with an optional
  `detached/` or `moving/` prefix.
- **Value** — `{ref_name, ManifestRef, published_at_ms}`. There is **no** token/`ETag` in a ref
  row; the cross-server "confirm token" is the text form `epoch:build:ordinal`.
- **Scope** — one ref table per `RootNamespace`, i.e. per table per server root.
- **Ownership slots** — a `ManifestRef` has at most one owner across the table, in one of two
  slots: `Committed` or `Precommit`. Precommits are keyed by the pair `(ref_name, manifest_ref)`,
  so several in-flight builds may legitimately contend for one ref name.

In memory, `RefTableState` holds a copy-on-write map of committed rows, a set of precommits, an
ownership index that enforces the one-owner rule, a lifecycle (`Live` or `Removed`), the greatest
applied transaction id, and byte-size counters for admission. Copying a state costs a reference
count, so the trial and candidate copies of a flush cost in proportion to the rows they touch. The
code holds no network request under the state lock, so a reader sees a whole transaction or none of
it.

Two immutable object kinds carry the durable form under `cas/ns/stream/<life_id>/` (see the
[storage-layout key table](/antalya/cas/architecture/storage-layout#key-table)):

- A log object, `_log/<epoch>-<sequence>.zst`, holds exactly one transaction `{namespace, txn_id, ops[]}`.
- A snapshot object, `_snap/<epoch>-<sequence>.zst`, holds one table image: the sorted committed rows and the precommits. It takes the id of the last log it covers.

Path-addressed mutable state lives under `cas/ns/state/<life_id>/`: the per-life `_ckpt` checkpoint
and any namespace-owned `_files/`. The `<life_id>` is the opaque id of one life of a namespace (the
catalog's incarnation).

A transaction holds at most 5000 ops and 20 MiB of text. One op is at most 4096 bytes. The terminal
transaction that carries `RemoveNamespace` is exempt from both op limits and has a 64 MiB budget
(`Formats/CasRefLogFormat.h`).

`RefTxnId = {writer_epoch, ref_sequence}` renders as two fixed-width hex fields, so lexical key
order equals tuple order. Within one `(namespace, writer_epoch)` ids run `1, 2, 3, …` with no holes,
and a new mount epoch restarts the sequence at `1`. A hole inside an epoch is corruption. A
[tombstone](#epoch-tombstone) links the chain across epochs, so an epoch that wrote nothing leaves no
object. A record that is not the successor of the previous one is rejected as `CORRUPTED_DATA`.

The op vocabulary has five kinds: `NamespaceBirth`, `OwnerTransition{old?, new?}`, `SetPublishedAt`,
`RemoveNamespace`, and `EpochSeal`, the only op of a tombstone. `OwnerTransition` has exactly five
legal shapes: add precommit, remove precommit, remove committed, promote, and move (a committed ref
changes its name and keeps its manifest). One function, `classifyOwnerTransitionShape`, classifies a
shape for both the state machine and the `GC` edge extractor, so the two readers cannot disagree.

Logs are conditional creates on write-once keys. The ref lane has no append-to-object and no
compare-and-swapped mutable pointer. The writer never deletes ref objects. Only `GC` does, once
coverage and a live snapshot both make a log safe to remove.

Snapshots publish in the background, best-effort, one in flight per table. A publication starts when
the tail since the last snapshot reaches 256 log objects or 1 MiB of log bytes
(`snapshot_log_count_threshold`, `snapshot_log_bytes_threshold` in `Pool/CasPool.h`). It creates the
`_snap` object, then raises `checkpoint_snapshot_id` in `_ckpt` with one conditional replace. Until
that replace lands, cleanup does not rely on the snapshot, and recovery starts from the older base.

## Publishing a ref mutation {#publish-protocol}

All mutations go through one flat-combining lane, `CasRefLedger::appendRefOps`. One caller becomes
the leader and runs a flush. A flush carves a batch out of the queue and commits it as one or more
transactions.

```mermaid
flowchart TD
    Q["appendRefOps enqueues ops"] --> REC["ensure the table is recovered"]
    REC --> FEN{"mount fence still live?"}
    FEN -->|no| FAIL0["fail the whole carved queue, retry error"]
    FEN -->|yes| W{"outstanding wedge?"}
    W -->|yes| WR["resolve the wedge by its exact key first"]
    WR -->|resolved durable| INST0["install candidate, clear wedge"]
    WR -->|still unresolved| FAIL1["fail the queue, stay wedged, never allocate a new id"]
    W -->|no| EP{"chain epoch equals the live epoch?"}
    EP -->|"no, an earlier epoch"| TOMB["create the tombstone of the chain's last epoch first"]
    EP -->|yes| CARVE
    TOMB --> CARVE["two-phase carve: plan may throw, publish never throws"]
    CARVE --> VAL["per-item validation: caps, shape, byte budget<br/>a failing item fails alone"]
    VAL --> PREP["build candidate state and the complete wedge before the PUT"]
    PREP --> PUT["putIfAbsent the ref-log key"]
    PUT -->|Committed| OK["allocation-free install: swap state, bump counters, complete waiters"]
    PUT -->|DefiniteFailure| GAP["fail survivors, id not consumed"]
    PUT -->|"Unresolved, provably nothing sent"| NOSEND["do not wedge"]
    PUT -->|"Unresolved, otherwise"| WEDGE["install the prepared wedge, survivors fail Uncertain"]
    OK --> SNAP["maybe schedule a snapshot publish"]
```

The **wedge** records a conditional `PUT` whose outcome is unknown. A table has at most one. It holds
the key and the sealed bytes. The next flush must resolve *that exact key* before it allocates a new
transaction id. An unresolved write therefore never becomes a gap, and the ledger never publishes
twice. The user page calls such a table a wedged namespace.

An ordinary append is one create-if-absent of `_log/<epoch>-<sequence>`. A log that is durable on the
chain is committed history. No append reads or writes `_ckpt`. No ordinary append reads the catalog.
Only the terminal `RemoveNamespace` append reads its catalog row first. The mount lease fences the
acknowledgement: the lane checks it after the response and again inside the install hold.

| Operation | Requests |
|---|---|
| Positive append | 1: log `PUT` |
| Ref removal | 1: log `PUT` |
| Terminal `RemoveNamespace` append | 2: catalog `GET`, log `PUT` |
| First append of an epoch in a namespace | one more: the tombstone `PUT` |
| `INSERT` of one part, blob requests not counted | 4: manifest `PUT`, then three log `PUT`s (precommit, promote, rename of the temporary name to the final name) |

The counts are for a warm namespace and one writer.

If the log is durable but the install is refused, the lane moves to `NeedsRecovery`: the record is
history and is never acknowledged. If the outcome of the `PUT` is unknown, the lane is wedged and
`{epoch, sequence}` stays reserved until the same key and bytes resolve.

Crash points: between the `PUT` and the install, the object is durable and unapplied. The next
recovery replays it. A precommit without a promote is a dangling precommit, reclaimed as
[described above](#manifest-lifecycle). The client-visible outcomes of every window are in the
[crash-point table](/antalya/cas/architecture/part-lifecycle#crash-points).

### The epoch tombstone {#epoch-tombstone}

A tombstone is a log whose only op is `EpochSeal`, carrying the critical field `!next_epoch = W`. It
sits in the next slot of the last epoch `X` that wrote to the namespace and points forward to the
first slot of epoch `W`. Epochs between `X` and `W` get no object.

- **Lazy.** A writer of epoch `W` whose chain ends in an earlier epoch `X` creates the tombstone
  before its first append. Its record `{W, 1}` names that tombstone in `!prev_epoch`/`!prev_seq`.
- **Eager after an unclean end.** Recovery writes the tombstone itself, before it installs the table,
  when `X` is at or below `last_unclean_epoch` of the mount lease (see
  [mounts and leases](/antalya/cas/architecture/mounts-and-leases#last-unclean-epoch)). The tombstone
  occupies the slot a straggler `PUT` of the dead epoch would need, so that request loses its create
  and is never acknowledged.
- **Deposed writers.** A writer that meets a later epoch's tombstone in its next slot gets a conflict,
  closes its lane and rejects the write with `INVALID_STATE`; the message reads `CLOSED by a successor's tombstone`.
  Cleanup deletes a tombstone like any other covered log.

### Where history ends {#history-end}

One shared walk, `walkRefChain`, decides where a namespace's history ends. Recovery and the orphan sweep
call it, and GC intake follows the same successor rule (`refChainSuccessor`).

| Record at `{e, s}` | Successor |
|---|---|
| Ordinary | `{e, s+1}` |
| Tombstone with `!next_epoch = n` | `{n, 1}` |
| Tombstone without `!next_epoch` (log header generation below 3) | `{e+1, 1}` |
| Contains `RemoveNamespace` | none: the stream ends and no later key is read |

History ends at the first absent key on this chain, or at a terminal record. Keys are read by exact
`GET` in successor order. A GC round's walk reads no key at or past the stop the round fixed before it started walking; see
[the stop](/antalya/cas/architecture/garbage-collection#phase-8-fold-ref-intake). The record after a tombstone must name it in its backlink, and no other record carries a backlink.

Cleanup deletes only logs strictly below the snapshot id read from `_ckpt`, and that id only grows. So a
walk from a snapshot base re-reads `_ckpt` after its last read: an unchanged token proves that no
cleanup passed the base while the walk ran, and a changed token restarts the walk. A reader that
could have started before GC erased the namespace's catalog row also re-reads the catalog afterwards
and installs nothing for a life that is gone.

## Recovery {#recovery}

Recovery is lazy per table, on first touch (`Pool/CasRefLedger.cpp`), and reads only named,
authoritative objects — there is no `LIST` anywhere in this path:

1. **Exact `GET` of `_ckpt`.** The durable checkpoint is the sole source of the recovery grounding:
   `chooseRecoveryGrounding` derives the base (a snapshot id, or genesis if there is none) and the
   key to walk from purely from the checkpoint's own fields (`checkpoint_snapshot_id` and
   `life_epoch`) — recovery never enumerates its own stream to find them. A missing or undecodable
   `_ckpt` of a namespace the catalog still names is `CORRUPTED_DATA`.
2. If the grounding names a snapshot, `GET` and decode it as the replay base.
3. Walk forward by exact key from there with [`walkRefChain`](#history-end), one transaction resident
   at a time: `GET` `cas/ns/stream/<life_id>/_log/<epoch>-<sequence>`, decode, apply, discard, follow
   the successor. Every key is the deterministic successor of the last. The walk never lists and never
   guesses a key.
4. **Absence ends the walk.** The first absent key on the chain is the end of history. Whether the
   chain's last epoch is still live is decided by comparing it with the live epoch.
5. **Stamp.** Generation 3 is the `_ckpt` format of the tombstone chain. A new namespace gets it when
   it is created. If recovery is about to write a tombstone and the `_ckpt` is older, recovery first
   replaces it with the generation 3 body (one conditional write on the token read in step 1). A
   mismatch restarts the walk. Otherwise the append lane stamps the `_ckpt` before the first
   tombstone or append of the namespace.
6. **Tombstone.** If the stream is not terminal and the chain's last epoch `X` is below the live epoch
   and at or below `last_unclean_epoch`, recovery creates the tombstone before it installs the table.
   A conflict adopts the occupant (a predecessor's late record or a tombstone) and the walk continues
   from it, at most 64 attempts per epoch. Recovery after a clean farewell writes nothing.
7. Re-read `_ckpt` after the last read or write. A token other than the one read in step 1, or the
   stamp's, restarts the walk from the new base: the slot a tombstone just filled may have been
   reclaimed by cleanup.
8. Confirm in the catalog that the namespace's life still exists. A removed life installs nothing.
9. Transient network errors retry the whole attempt with a capped backoff, for at most 8 walks
   (`kCasMaxRecoveryWalks`). A walk that restarts because the checkpoint moved or a snapshot vanished
   restarts at most 3 times. Corruption and logic errors fail at once.

A quiet namespace costs 6 reads after admission, and 1 more request, the tombstone `PUT`, after an
unclean predecessor. The reads are the `_ckpt` twice, the base's log, the snapshot, the absent successor key
and the catalog confirmation. A snapshot that is the first record of its epoch adds one read: the tombstone
its backlink names. Cold admission adds 2 catalog reads that the 6 does not include.

For a mounted writer the recovered in-memory table is authoritative for reads of its own
namespaces — there is no other writer of that namespace. S3 is authoritative for durability:
in-memory state advances only after a durable `PUT`, and a caller's `appendRefOps` returns only
after the durable install. In-flight precommits are visible only through the precommit set, never
through an ordinary ref resolve.

Two cross-process readers see a different, colder view, but only at the discovery boundary: `GC`
lists the stream hints and then reads the catalog; `cas-fsck` reads the catalog, picks the lives and then
lists. The catalog decides which namespaces exist, and a namespace born after the catalog read is not seen by
that pass. Within
each discovered namespace, the replay itself is not `LIST`-driven — it is the same exact-`GET`,
`_ckpt`-grounded chain walk described above, just called from a caller-supplied catalog entry
instead of a live mount. The relink-confirm handshake (see the
[replication page](/antalya/cas/architecture/replication#relink-gates)) answers from the resident,
warm, fence-live in-memory table. It makes no object-store request unless that table says `Yes`.
Then it reads the mount slot and answers `Yes` only if the slot is still held. On `Unknown` it polls
with a backoff until `cas_request_window_ms` is spent. A `No` is not proof of the negative. Only a
`Yes` is fence-gated.

## Counters of the ref lane {#ref-lane-counters}

The [events page](/antalya/metrics-and-events) lists every `CAS` event. These count the states of this page:

| Event | Counts |
|---|---|
| `CASRefAppendWedged` | Lanes wedged by an unknown `PUT` outcome, including a refused create whose occupant could not be read |
| `CASRefAppendUnwedged` | Wedged lanes that later resolved to a durable record |
| `CASRefNeedsRecovery` | Lanes moved to `NeedsRecovery` because a durable transaction could not be installed |
| `CASRefAppendTombstoneWritten` | Tombstones written by the append lane before the first record of an epoch |
| `CASRefRecoveryEpochSealed` | Tombstones written by recovery after an unclean end |
| `CASRefAppendOccupantUnreadable` | Appends that found a different object at their derived id and could not read it to tell a successor's tombstone from a breach of mount write exclusivity. Sustained growth can hide a real breach, because the loud interference path needs a readable occupant |
| `CASRefRecoveryStreamHole` | Recoveries that found a missing record below a same-epoch seal. Recovery restarts because a racing cleanup looks the same. A new increase together with a recovery failure that names the hole means corruption |

## Namespace removal {#namespace-removal}

Namespace removal does not wait for the namespace to be physically empty. The writer changes the
catalog row from `Live` to `Removing`, appends the exact removals plus `RemoveNamespace`, and deletes
nothing itself. The `GC` fold attaches cleanup evidence to that life row. The pre-fold drain of a
later `GC` round deletes the matching `Removing` row with an exact conditional delete, before any
successor plan publishes. A perpetual namespace janitor and the orphan-manifest sweep reclaim the
physical debris independently. A birth under the same name waits only for the catalog row to
disappear.
