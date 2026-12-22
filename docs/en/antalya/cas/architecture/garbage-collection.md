---
description: 'The CAS garbage collector: leadership, the round phases, suppression, deletion intents and exact-token deletion, sharding, round cost, the rebuild, pool statistics, the checks of fsck, and observability.'
sidebar_label: 'Garbage collection'
sidebar_position: 8
slug: /antalya/cas/architecture/garbage-collection
title: 'CAS Architecture — Garbage Collection'
doc_type: 'reference'
---

# CAS architecture — garbage collection {#garbage-collection}

:::note
This page is for developers of CAS. To run CAS you do not need it. Start at the [overview](/antalya/cas).
:::

## GC model {#gc-model}

`GC` is the only place in `CAS` that ever deletes a blob body, and the only reachability-driven
deleter of manifest bodies (a writer may exact-delete its own never-precommitted staged manifests
when it abandons a transaction, and `SYSTEM CAS DROP POOL MEMBER` sweeps a dead member's manifest
debris; neither consults in-degree). It runs as a
background, lease-paced loop per mount (`Gc::runRegularRound`, `Gc/CasGc.cpp`), folding ref-log
history into blob in-degree, condemning what reaches zero with a deletion intent, and deleting a
body only in a later round whose cut still shows no reference. Each call to `Gc::runRegularRound` is one round
execution. It first processes the `GC` lease by creating, renewing, observing or stealing it, then
either returns as a follower, defers the fold when no destructive decision is due, or folds ref-log
history into a new in-degree snapshot and publishes it.

This page uses the code's names. Map them to the [glossary](/antalya/cas/how-it-works#glossary) terms:

| Code name | User term |
|---|---|
| `CAS` on an object (`gc/state`, the catalog, a mount slot) | conditional write (compare-and-swap) |
| life, `incarnation` | one namespace from its creation to its removal; a re-created table is a new life |
| mount, mount slot, server root | mount lease, its object `gc/server-roots/<server id>/mount`, server id |
| body | blob |
| `candidate`, `pending`, `standing` row | condemned blob in each state |
| fence-out | fence |

The [`cas_gc_interval_sec`](/antalya/cas/configuration#disk-settings) disk setting controls the
normal interval between background round executions (60 seconds by default). It is a scheduler
cadence, not a limit on the duration of one round execution. Round duration depends on the amount
of ref-log, manifest, candidate, and cleanup work and on the configured per-round work budgets. A
manual `SYSTEM CAS GC RUN` can request a round execution without waiting for the interval.

This page covers leadership, the round's phases, condemnation and deletion, sharding, pruning,
round cost, the rebuild, pool statistics, the checks of `fsck`, and observability. Manifest and ref mechanics that `GC` folds are covered on the
[manifests-and-refs page](/antalya/cas/architecture/manifests-and-refs); the writer-versus-`GC`
race over one blob is covered on the
[blob-protocol page](/antalya/cas/architecture/blob-protocol#writer-gc-race).

## The round {#the-round}

A folding round execution is one pass of 19 numbered phases, ending in
exactly one commit `CAS` over `gc/state` (`Gc::runRegularRound`, `Gc/CasGc.cpp`; the order is
`kFoldingRoundPhases` in `Gc/CasGcPhaseNames.h`). Every round execution starts with phase 1, but a
follower or a deferred round execution returns before that commit.

| # | Phase | Runs on | What it does |
|---|---|---|---|
| 1 | `AcquireLease` | always | Create, renew, observe or steal the lease inside `gc/state`. The only phase a round that does not lead emits |
| 2 | `ReconcileNamespaceCatalog` | leader | Resolve catalog `Removing` rows whose cleanup evidence the adopted parent already sealed; drop the completed ones, and cancel `Creating` rows whose creator's mount slot proves it cannot finish, before defer or new fold work |
| 3 | `CheckMountLeases` | leader | One `LIST` of `gc/server-roots/`, one `GET` per mount slot, fence-out `PUT` for any mount whose write-token has held stable past the threshold |
| 4 | `PlanFold` | leader | One full `LIST` of `cas/ns/stream/`, build the catalog-keyed ref walk plan; decide `DEFER` (fewer changed rows than the fold threshold, no deletion due, defer limit not reached) or continue to a full fold |
| 5 | `LoadParentRuns` | fold | Capture the parent fold seal's run references before the fold mutates the in-memory generation/attempt |
| 6 | `GroupRefObjects` | fold | Regroup the one `LIST` from phase 4 into per-namespace listings — no I/O, the keys are already in hand |
| 7 | `LoadFoldState` | fold | `GET` and decode the adopted fold seal that anchors this fold's coverage |
| 8 | `ReadRefChanges` | fold | `GET` every new ref-log record and every referenced manifest, extracting blob source edges |
| 9 | `ListDeletionIntents` | fold; absent from a round whose destruction is suppressed | One `LIST` page of `blob-intents/` from the stored cursor, nominating [deletion intents](#orphan-intents) that have no row |
| 10 | `ReduceBlobReferences` | fold | Merge prior edges, new deltas, the parent's rows and the nominated intents: create an intent for each blob that reached zero, spare referenced blobs, decide body and intent deletes, adopt orphan intents |
| 11 | `WriteFoldSeal` | fold | Write the new fold seal once, write-once deterministic, adopting a byte-identical replay instead of rewriting it |
| 12 | `WritePoolStatistics` | fold | Write the pool statistics object `fold_stats` next to the seal. Advisory: a failure leaves the statistics unknown and never fails the round |
| 13 | `DeleteScheduledBlobs` | fold | Delete blobs from already committed `pending` rows in conditional chunks using the tokens from phase 10, then remove eligible deletion intents and write the outcome logs |
| 14 | `CommitRound` | fold | Retention-prune old generations, then publish the single `gc/state` `CAS` that adopts the whole round |
| 15 | `ReclaimUnusedGenerations` | post-`CAS` | Reclaim a generation a ref moved off during this round, which the ordinary retention prune already skipped and will not revisit |
| 16 | `DeleteRemovedPartManifests` | post-`CAS` | Delete manifest bodies whose owner-removal minus-one edge the `CAS` in phase 14 just adopted |
| 17 | `DeleteOrphanManifests` | post-`CAS`, right after phase 16 | Exact-token deletion for the [orphan-manifest sweep](/antalya/cas/architecture/manifests-and-refs#orphan-sweep), after phase 14 adopted each candidate's blob-source retirements and the cursor |
| 18 | `DeleteRemovedNamespaceObjects` | leader; suppressed on `DEFER` | Pages of the perpetual namespace janitor under a 20 s soft budget, reclaiming dead-life debris |
| 19 | `DeleteFoldedRefObjects` | post-`CAS` | Prune ref logs and snapshots once both fold coverage and a live snapshot make them safe to delete |

The numbers are the `phase_number` of a folding round in `system.cas_gc_log` and `system.cas_gc`. A rebuild
numbers its own, shorter list: see [Rebuild](#rebuild).

Each phase writes a `PhaseFinish` row to `system.cas_gc_log`; [its keys](/operations/system-tables/cas_gc_log#phase-metrics)
are listed there.

Phases 2 through 4 run on every leader round; a follower returns after phase 1. Phases 5–17 and 19
run only when phase 4 decides to fold (phase 9 only when the round does not suppress destruction). Phase 18 runs on
every leader round: on a fold after phases 16 and 17, on a `DEFER` right after phase 4. A `DEFER` verdict is therefore not a bare no-op: it still runs one bounded
namespace-janitor page with `suppress_destructive = true` — listing and classification only, no
deletes and no cursor advance — and then returns, publishing no fold artifact and no commit `CAS`.
Its lease `CAS` may already have created or renewed the lease in phase 1:

```mermaid
flowchart LR
    D4{"4 PlanFold"} -->|"below the fold threshold,<br/>no deletion due"| DEF["DEFER: one suppressed<br/>namespace-janitor page, then return"]
    D4 -->|"changed namespace rows, or a deletion due"| FOLD["phases 5 through 19: full fold and round commit"]
```

Orderings that are load-bearing:

- **2 before 4** — a row proved complete by the adopted parent is resolved before `DEFER` or any
  successor plan can publish.
- **16 after 14** — manifest bodies are deleted only after the `CAS` adopted their decrements.
- **14's prune before the `CAS`** — a pre-`CAS` destructive action may rely only on already-
  published state.

### Suppression of destructive work {#suppression}

A round whose view of the references may be incomplete still folds, but deletes nothing. The fold computes
`suppress_destructive` once, after the intake (`Gc/CasGc.cpp`, the end of the fold's intake), and every destructive
site of the round reads that one value, so the sites cannot disagree:

```text
suppress_destructive = !anomalies.empty() || !carried_holds.empty() || !frontier_complete
                       || stop_seen || parent_unconfirmed
```

| Term | True when |
|---|---|
| `anomalies` | the round recorded an [anomaly](#gc-anomalies) |
| `carried_holds` | the seal about to be made durable carries a hold |
| `!frontier_complete` | a namespace of the universe is unproven (`frontier_proven ≠ frontier_namespaces`), the universe is empty but the catalog cut did not prove it empty (a `Creating`-only catalog), or the caller supplied no universe |
| `stop_seen` | the final intake poll saw a stop request (phase 8) |
| `parent_unconfirmed` | the [parent check](#phase-10-fold-reduce) after the intake did not show the leased version. It is sent only when the parent holds a `pending` or `standing` row; the metric `is_parent_unconfirmed` is on the `ReduceBlobReferences` row |

Terms of the table:

- The *universe* is the `Live` and `Removing` rows of the round's catalog cut ([phase 8](#phase-8-fold-ref-intake)).
- A namespace is *proven* when its walk reached its stop or a terminal record. `frontier_namespaces` counts the
  universe; `frontier_proven` counts its proven part.
- A *hold* is a per-namespace stop of the fold, recorded in the seal ([GC anomalies](#gc-anomalies)).

Under suppression the round does not:

- delete a blob body or a deletion intent;
- create the intent of a carried `candidate` row;
- list or adopt orphan intents (phase 9 does not run);
- plan the orphan-manifest sweep or adopt its cursor;
- prune generations or reclaim a hand-off (phases 14 and 15);
- delete manifests or ref objects (phases 16, 17 and 19).

The namespace janitor (phase 18) lists and classifies one page, without deletes and without a cursor advance.

The round still creates the intents of fresh condemnations and transitions, writes rows, spares and carries. None of
these removes anything a writer relies on. A carried `candidate` row waits for an unsuppressed round to create its
intent.

The `RoundFinish` row shows suppression as `is_deletion_suppressed`, and `CASGCFoldsSuppressed` counts it. The fold
logs one line with the cause and the frontier deficit: a WARNING for a cause on the pool, an INFO line for a stop
request alone or a missing universe.

### Fail-closed aborts {#fail-closed-aborts}

A throw before the commit `CAS` means no successor state is adopted. The exact-token deletes and the prune that
earlier phases justified from *already* published state may have run; they are idempotent. The checks
that throw: unapplied transactions and a cursor/apply mismatch (both
`CORRUPTED_DATA`, checked between phases 10 and 11), a missing adopted seal, a table with a snapshot
but no surviving log and no cursor, a non-total condemned summary (all `CORRUPTED_DATA`), and an
observed delete marker (`CAS_DELETE_MARKER`). The per-phase "fails the round
if" lists below name the protocol checks; an uncaught backend or decode exception fails the round
execution too.

## Phase 1 — lease {#phase-1-lease}

Establishes whether this GC may run the round. There is no separate lease object: the lease lives
inside `gc/state` as `{owner, seq}`, and a round is authorized by winning a token-guarded `CAS` on
that object.

- **Runs on:** always — the only phase a round that does not lead emits
- **Reads:** `gc/state`; `gc/hb` (only when another GC owns the lease)
- **Writes / deletes:** one successful `CAS` on `gc/state` (acquire, renew or steal); a conflict is
  re-observed and re-decided by the request engine, at most 100 times, each request within its own window (`cas_request_window_ms`, default 120 s); no
  deletes
- **Safety:** the lease is *work de-duplication, not mutual exclusion* — see below
- **Fails the round if** (`CORRUPTED_DATA`): this `Gc` instance saw `gc/state` before and it has since
  disappeared; `gc/state` is absent and a one-key `LIST` under `gc/gen/` finds a key (`gc/state is absent on a pool
  with GC history; run SYSTEM CAS GC REBUILD`); `gc/state` does not decode; the `gc_shards` in `gc/state` disagrees
  with the pool's `_pool_meta` value
- **Observability:** phase row `AcquireLease`; the `RoundFinish` row's `status` says whether the round led

```mermaid
%%{init: {"flowchart": {"curve": "linear", "nodeSpacing": 15, "rankSpacing": 20}, "themeVariables": {"lineColor": "#000000"}}}%%
flowchart TD
    READ["GET gc/state"] --> EXISTS{"gc/state exists?"}
    EXISTS -->|yes| OWNER{"lease.owner = gc_id?"}
    EXISTS -->|no| OBSERVED{"Observed before, or<br/>keys under gc/gen/?"}
    OWNER -->|yes| RENEW["Renew"]
    OWNER -->|no| NEVER{"owner 0 and seq 0?"}
    NEVER -->|yes| ACQUIRE
    NEVER -->|no| STEALABLE{"Steal allowed and both<br/>lease and heartbeat frozen?"}
    OBSERVED -->|yes| CORRUPT["CORRUPTED_DATA"]
    OBSERVED -->|no| ACQUIRE["Acquire"]
    STEALABLE -->|yes| STEAL["Steal"]
    STEALABLE -->|no| FOLLOWER["Follower"]
```

**Acquire / renew.** If `gc/state` is absent, this `Gc` never saw it and no key exists under `gc/gen/`, this GC
creates it with `owner = gc_id`, `seq = 1`, and fixes `gc_shards`. The first round creates `gc/state` before its
first write under `gc/gen/`, so a key there means a lost state. A `LIST` that misses such a key only creates a fresh
state; a `LIST` never invents a key, so it never refuses a pool without history. If `lease.owner` is already this
`gc_id`, it increments `seq` with a token-guarded `CAS`. Non-lease fields are always preserved; a conflict causes a
bounded re-read.

**Follower / steal.** If another GC owns the lease, this GC reads `gc/hb` and normally reports
`NotLeader`. The leader advances an advisory `gc/hb` object; the heartbeat proves activity but
grants no authority. A candidate compares `(lease.owner, lease.seq)` and the `gc/hb` writer/sequence
against what it recorded on its *previous* scheduled round. If either signal moved, the owner is
live and the candidate records a fresh observation and backs off. A steal is allowed only when both
signals stayed frozen across two paced observations; the candidate then rewrites `lease.owner`,
increments `seq`, and `CAS`es. A conflict is re-observed and re-decided; if the refreshed state
shows a live incumbent the steal declines and the round finishes `NotLeader`. A new process has no
recorded observations, so it can never steal on first sight. A pool is therefore without a leader for one to two
`cas_gc_interval_sec` after its leader stops, and during the first interval after start. A manual `SYSTEM CAS GC RUN` may
acquire or renew but never steals. It shows the foreign lease it reads in `system.cas_gc` but does not record it as an observation: only a round that acquires or renews the lease, or a scheduled round that sees a live incumbent, does. A manual run that returns `NotLeader` therefore does not arm a steal and does not make a later vanished `gc/state` a `CORRUPTED_DATA` error.

**A lease that was never held.** A `gc/state` whose lease reads `owner = 0` and `seq = 0` was written by no GC:
`cas-migrate-pool` creates it so on a pool that never ran GC. Any caller takes it with the conditional write at once,
a manual run included, because `gc_id` `0` is reserved and no incumbent can be alive. A lease that has ever been held
is never taken that way.

**The `CAS` token.** Acquire / renew / steal return the `gc/state` version's backend token; phase 14's
commit `CAS` uses it, so any intervening write to `gc/state` rejects a stale leader's commit. The
resulting `lease.seq` is the folding round's attempt id.

**Safety after leadership changes.** A deposed leader may keep running; correctness does not need
exclusive execution:

1. a folding round is published by exactly one commit `CAS` — a deposed leader's commit fails and
   its candidate generation is never adopted;
2. every fold artifact is written under that leader's own attempt number, invisible to readers and
   reclaimed by generation pruning;
3. destructive pre-`CAS` actions are justified only by already published durable state, so they
   are replay-idempotent;
4. deletes are exact-token, so a stale leader can never delete a newer incarnation.

## Phase 2 — pre-fold ref drain {#phase-2-pre-fold-ref-drain}

Finishes namespace removals that the last committed fold already proved safe: removes the matching
`Removing` row from the ref catalog. Removal is split across rounds — one fold writes
`cleanup_evidence` into its seal, a *later* round's phase 2 acts on it — so phase 2 never trusts
evidence from the fold running now.

- **Runs on:** always (leader), including on a round that later returns `TooFewChanges`
- **Reads:** the adopted fold seal (`ref_lives` coverage + `cleanup_evidence` only); the ref
  catalog; `gc/state` (leadership re-check around every write); one mount slot `GET` per creator of a `Creating`
  row, to decide whether that row can still finish (see [creation](/antalya/cas/architecture/namespaces#creation))
- **Writes / deletes:** rewrites the ref catalog via `CAS` to drop each eligible row (not a backend
  `DELETE`); no blob, manifest or namespace-object deletes
- **Safety:** a row is dropped only if the adopted parent seal carries `cleanup_evidence` for the
  *same* `incarnation` and that life has no coverage hold; each write is token-guarded and checked
  against `gc/state` around the write
- **Fails the round if:** `gc/state` points at a missing parent seal (`CORRUPTED_DATA`, or `ABORTED` when a `HEAD`
  of `gc/state` then shows another version or no object: the leadership was lost); leadership changes mid-drain (`NETWORK_ERROR`; the round ends `Failed`, or `Cancelled` after a stop, and the next round retries — a write
  already sent stays safe, authorized by the parent seal and the catalog token)
- **Retry order:** when an erase is refused because the catalog changed, the drain pauses first
  (full-jitter backoff, growing to 5 s), then re-reads the catalog, then sends the next erase against
  that fresh read. A catalog write that lands during the pause therefore cannot refuse the next erase.
  A permanently contended catalog ends the drain with `NETWORK_ERROR` after
  100 erases on one row, with no pause after the last. Each erase request has its own window.
- **Observability:** phase row `ReconcileNamespaceCatalog`; metric `removing_rows_erased` (erases the store
  acknowledged, counted before the resolution read so a drain that throws still reports them, plus erases a
  resolution read proved); metric `creating_rows_cancelled` (see
  [`Creating` rows in the catalog](/antalya/cas/operations/debugging#creating-catalog-rows))

On a fresh pool (`snap_generation = 0`) phase 2 is a no-op that still emits its phase row; it can
first remove a row only in a leader round *after* some earlier fold committed a generation. Phase 3
starts only once every parent-authorized removal has been resolved — phase 2 is a barrier. Phase 18
later deletes the old namespace's physical `_log` / `_snap` / `_ckpt` / `_files` objects.

## Phase 3 — mount lease check {#phase-3-heartbeat-floor}

Checks each mounted writer for liveness and fences any writer incarnation that stopped renewing its
mount lease. It watches the backend token of each `mount` object. The GC heartbeat `gc/hb` belongs to phase 1.

- **Runs on:** always (leader), fold and deferred paths
- **Reads:** `LIST` of `gc/server-roots/`, then a `GET` of each `<server_root_id>/mount`
- **Writes / deletes:** a token-guarded `PUT` per fenced mount (`gc_fenced = true`, `seq + 1`); no
  deletes
- **Safety:** fences only after this leader's own clock has watched the mount's write-token unchanged for the
  [observation threshold](/antalya/cas/architecture/mounts-and-leases#observation) (52 s with the defaults). The
  write is guarded by that exact token. A completed fence-out stays valid even if this GC later loses
  leadership. `expires_at_ms` (another host's wall clock) is never trusted.
- **Fails the round if:** a store request, or the decoding of a mount slot, throws. A per-mount `PUT` conflict is
  re-observed and re-classified within the standard write policy, and a mount whose incarnation moved is classified
  `live`. A stop request ends the phase
- **Observability:** phase row `CheckMountLeases`; the fences of the round are the `mounts_fenced` column of the
  `RoundFinish` row; `MountFence` rows in `system.cas_log`

The first observation of any mount is always `live`. A mount with
`min_active = UINT64_MAX` is a clean farewell (`terminated`). Results feed metrics and events only —
phase 4 takes no input from them.

## Phase 4 — defer decision {#phase-4-defer-decision}

Builds the round's one ref-stream work plan and decides `fold` vs `defer`. `fold` continues to
phase 5 and builds a new in-degree snapshot; `defer` skips generation construction and the commit.

- **Runs on:** always (leader)
- **Reads:** one full `LIST` of `cas/ns/stream/` (key names only); the ref catalog; the adopted fold
  seal (twice, on an adopted generation)
- **Writes / deletes:** none
- **Safety:** a missing / invalid / incomplete adopted seal cannot produce a quiet defer — the
  deletion-due check refuses to defer and the plan read surfaces the bad state
- **Fails the round if:** the plan-building seal read reports an invalid adopted seal. When the adopted seal is
  missing and a `HEAD` of `gc/state` shows another version, a newer leader's retention removed it; when it shows no
  object, the state itself is gone, and this leader's next lease fails with `CORRUPTED_DATA`. Either way the round ends with
  `ABORTED` ("gc/state moved during the round"), as a lost commit does
- **Observability:** phase row `PlanFold`; `namespaces_changed` is the signal the defer decision uses

The plan has one row per admitted catalog life (`Live` or `Removing`; `Creating` excluded), joining
its last folded position, its greatest listed `_log` position, and the keys later phases need. A row
is *changed* when the listed `_log` is newer than the last folded position. Phase 4 chooses `fold`
if any of: changed rows ≥ `gc_fold_threshold` (default 1); an adopted shard has a published pending
delete; an adopted shard has a `candidate` row condemned before this round
(`oldest_nonpending_condemn_round < round + 1`); or `gc_fold_max_defer_rounds` (default 8)
consecutive defers were reached (`shouldDeferRound`, `Gc/CasGc.cpp`). Both thresholds are internal `PoolConfig`
fields, not disk settings. The count of consecutive defers lives in the memory of the `Gc` instance. On `defer`, one
suppressed namespace-janitor page runs (phase 18's work) and the round returns without a commit. On `fold`, phase 6
reuses this plan and the same `LIST`.

Planning also counts each `Removing` namespace that has stayed `Removing` for `gc_stuck_removal_rounds` rounds
(default 10, a `PoolConfig` field) without cleanup evidence, once per planning pass, in `CASGCStuckRemovals`. The
count is diagnostic only: it changes no decision of the round.

Phase 4 also decides whether the orphan-manifest sweep may take a page in this fold: see
[the sweep schedule](#orphan-sweep-schedule).

## Phase 5 — parent seal read {#phase-5-parent-seal-read}

Copies the adopted fold seal's run references into memory before the new fold can
overwrite them. "Parent" is the prior GC state the new one builds on, not a key-hierarchy parent.

- **Runs on:** fold path only
- **Reads:** the adopted fold seal (its run-reference list only, never the run objects)
- **Writes / deletes:** none
- **Safety:** read-only; a stale leader's saved list only feeds decisions its own commit `CAS` gates
- **Fails the round if:** the seal is unreadable — a seal that vanished after phase 4 yields an
  empty list here, and phase 7 re-checks and reports `CORRUPTED_DATA` before the commit
- **Observability:** phase row `LoadParentRuns`

An adopted seal can reference a run stored under an older generation, and the new fold may replace
that run and stop referencing its old generation. Keeping the parent's references lets phase 14
shield those generations from retention pruning if the commit loses, and lets phase 15 reclaim a
generation the parent referenced but the new seal does not. Empty on a fresh pool.

## Phase 6 — fold ref group {#phase-6-fold-ref-group}

Regroups phase 4's flat key list into per-namespace listings against the catalog cut phase 4 read.
No backend I/O.

- **Runs on:** fold path only
- **Reads:** nothing (keys already in memory from phase 4)
- **Writes / deletes:** none
- **Safety:** the fold is catalog-authoritative — a namespace exists iff the catalog cut names its
  incarnation; the `LIST` is only a per-namespace hint
- **Fails the round if:** a ref-object key under the stream prefix is unparseable — the round aborts
  the ref walk, produces no ref delta, advances no cursor, records the `ref_folding_aborted`
  anomaly, and forces [suppression](#suppression) for the whole round (not re-raised)
- **Observability:** phase row `GroupRefObjects`

Also computes an empty-universe proof (catalog snapshot has a token and zero entries of any state)
used by the [destructive gate](#suppression). A malformed key does not skip phase 8's `_ckpt` reads.

## Phase 7 — fold seal read {#phase-7-fold-seal-read}

Reads the adopted fold seal that anchors this fold's coverage and sets up the fold's base state (the
prior coverage view, the mutable successor, the new generation / attempt numbers).

- **Runs on:** fold path only
- **Reads:** the adopted fold seal, twice at the same address. The first read serves only the
  missing-seal check below; the second supplies the parent run references and the condemned
  summary. The second read repeats the first: same generation, attempt and bytes (see
  [per-phase backend cost](#per-phase-cost))
- **Writes / deletes:** none
- **Safety:** read-only
- **Fails the round if:** the adopted seal is absent while `snap_generation > 0` — `gc/state` points
  at a missing artifact (`CORRUPTED_DATA`), and GC stops reclaiming on this pool (see
  [GC refuses its bookkeeping](/antalya/cas/operations/debugging#gc-bookkeeping-corrupt)). When a `HEAD` of
  `gc/state` then shows another version or no object, the round ends with `ABORTED` instead
- **Observability:** phase row `LoadFoldState`

The fold's writes land under `attempt = lease.seq` and `new_generation = snap_generation + 1`, while
reads of the parent generation keep using `snap_attempt`. On a fresh pool both reads return nothing
and the fold starts from an empty baseline.

## Phase 8 — fold ref intake {#phase-8-fold-ref-intake}

Reads every new ref-log record of every walkable namespace and the manifests it references,
extracting blob source edges. Usually the dominant read phase on ref-log- and manifest-heavy rounds.

- **Runs on:** fold path only
- **Reads:** one `_ckpt` per namespace in the universe; `_log` records from the successor of each
  namespace's cursor to the stop the round fixes for that namespace before it reads any manifest (see
  *The stop* below), or to a terminal record; one manifest body per folded owner edge; extra `_log`
  reads to find the successor of a cursor this GC process does not remember
- **Writes / deletes:** none (the successor seal's `cleanup_evidence` rows are written between this
  phase's timer and phase 10's)
- **Safety:** per-namespace failures stay per-namespace — a *hold*, never a whole-round abort. A
  concurrent writer appending mid-round changes nothing: the round fixes where each namespace's walk
  ends before it reads any manifest. A record appended after that is not folded this round, and the
  next round folds it. Transactions apply atomically; the durable cursor advances once per fully
  folded record.
- **Fails the round if** (`CORRUPTED_DATA`): a manifest body whose ref / namespace disagrees with its
  key; a table with no sealed cursor whose baseline logs are already gone; a sealed cursor that does
  not close the run the walk produced; a `RemoveNamespace` for a namespace absent from the catalog
  cut. (`logs_accounted` and `logs_applied` are counted here but compared only after phase 10 — see
  there)
- **Observability:** phase row `ReadRefChanges`; the `RoundFinish` row carries `namespaces_in_frontier` /
  `namespaces_proven` (universe and its proven part) and `namespaces_held`; per-cause hold reasons are in
  [GC anomalies](#gc-anomalies)
- **Log lines:** one `INFO` line per folding round when planning ends, `CAS GC ref intake planned`, and
  while the walk is in its second pass at most one `CAS GC ref intake progress` line per minute. Neither
  changes any decision; fields are listed under *The planning line* below

**The universe** is exactly the `Live` and `Removing` rows of the frozen catalog cut. A namespace
the phase-4 hint omitted, with no carried hold and no `_ckpt`, is walked only while
`gc_frontier_probe_budget` lasts; once spent, the rest ride their cursors verbatim and the round is
suppressed. **The walk** starts at the successor of the cursor (or at the namespace's first key,
`{life_epoch, 1}`, when nothing is folded yet) and follows the chain by exact `GET`.

**The stop.** Before it reads any manifest, the round fixes each namespace's stop with exact `GET`s:

- It reads the first key, then the greatest key the listing names in that epoch, if that one is higher.
- From the higher present key it probes in doubling steps to the first absent key, then bisects back.
- The stop is the absent key right after the last present one. For a quiet namespace it is the first key.
- A seal sends planning to the epoch the seal names. A terminal record, a malformed ref record or
  more than 64 seal crossings leave the namespace without a stop.

The walk applies records up to the stop and ends there. A record appended at or above the stop after
planning is left to the next round. A key at or below the greatest key planning read present in its epoch
must hold a record. If the walk reads it absent, a record was lost: the namespace is held, not proven. Most
such keys are ones planning skipped between two probes. A body planning read is applied without a second
read, for at most 64 MiB of such bodies per round; beyond that the walk reads the body again.

A namespace is *proven* only when its walk reaches the stop or a terminal record. Any other exit — a
hold, an unusable checkpoint, the probe budget, the time slice, a stop request, or a key past what
planning observed — leaves it unproven, which feeds phase 10's gate.

**The time slice.** The ref intake of one round has a slice of 30 minutes. Planning time counts against
it. The slice never cuts pass 1, which gives every namespace its start and one read window, so a round
that is not stopped proves every quiet namespace. Pass 2 continues the unfinished walks from
`round mod n` and starts no read after the slice ends. A namespace whose walk does not reach its stop
inside the slice stays unproven. That round folds, seals and keeps the cursor it reached, but deletes
nothing. The next round continues from that cursor.

**A stop request** (`SYSTEM CAS GC STOP`, `SYSTEM CAS FORGET`) ends a background round's ref intake at its next
step: before the next planning probe of a namespace, before the next record of the walk (in either pass), and
between two cancellations of the mount's own unfinished table creations. Every namespace not finished then stays
unproven, as at the end of the slice. The intake polls once more after its last walk. A stop request seen by
that final intake poll suppresses the round's destructive work, even when every namespace finished or the
catalog is empty. After the intake the round deletes no blob bodies, deletion intents, ref logs, manifests or
snapshot generations. Catalog rows cleaned up before the fold may already be erased. The next round continues.

A stop request also ends the pre-fold catalog drain (phase 2) and the mount check (phase 3) at their next step,
and the round ends `Cancelled`. An erase or fence already sent still completes. A stop request does not interrupt:

- requests already sent;
- the reads of checkpoints at the start of the intake;
- the resolution of a namespace's starting position when it has no remembered one, which can follow one link per epoch;
- a round past its final intake poll: it finishes, deletes included;
- a manual `SYSTEM CAS GC RUN`: `SYSTEM CAS GC STOP` waits until that round ends.

A manual `SYSTEM CAS GC RUN` is synchronous. The 30-minute slice bounds only pass 2, so on a large backlog its
intake can exceed 30 minutes. If the
client's `receive_timeout` (300 s by default) expires first, the client disconnects but the round continues and
may delete. Run it with a larger `receive_timeout`.

**The planning line.** Each folding round logs `CAS GC ref intake planned` once, with these fields. The counts
cover the plans that completed; a plan a stop request interrupted is not counted. The retained-bytes number is the exception: it also includes bodies kept by a plan that a later probe interrupted.

| Field | Meaning |
|---|---|
| `round` | the round number |
| `lives` | namespace lives whose plan completed |
| `quiet` / `hot` | lives whose first key is absent / present |
| `empty_hint` | lives with no listed id above their first key |
| `crossings` | epoch seals that planning followed |
| `crossing_limit` | lives where planning stopped following seals at the limit; each is left unproven |
| `planner_misses` | absent keys read by the plans that completed |
| `retained_bytes` | bytes of log bodies kept from planning for the walk |

`CAS GC ref intake progress` carries `round`, the namespace being walked, the id it has applied, its
stop, `logs_applied`, and how many of the lives have finished.

Two more `INFO` lines mark an intake that ended early:

- `CAS GC ref intake: round <n> was asked to stop; it deletes nothing, and every namespace it has not finished stays unproven and keeps the cursor it reached`.
  A stop request ended the intake, and the round deletes nothing. No action: the next round continues.
- `CAS GC ref intake: namespace <ns> (life <life>) reached <id>, past what planning observed; it stays unproven this round and keeps the cursor <cursor>`.
  The walk met a key that planning had not seen, such as an epoch beyond its 64 seal crossings. Each round logs it once, for the first such
  namespace. No action for an occasional line. If the same namespace appears round after round, the round deletes nothing; report it with these lines.

**What a quiet namespace costs.** One `_ckpt` `GET` and one probe of the cursor's successor, which is the
proof that nothing was appended. When the GC process does not remember the cursor's successor, resolving it
can issue additional `GET`s: none in some cases, several when it follows links across epochs.

**Read-ahead.** The checkpoint, walk-position and manifest-edge reads and (in phase 10) the `HEAD`s of untouched
`pending` rows at zero and of spared rows are hinted ahead onto a bounded pool (`cas_gc_io_concurrency`, default
48; `1` runs the reads inline) and taken by the walk at exactly the sites, and in exactly the order, of the inline reads, so every
decision, decode, counter and event stays on the round thread. For the same completed work, the phase's metrics do
not depend on the setting, except the ones that describe the read-ahead itself. In the intake phases these are the
`*_reads_ahead`, `*_reads_ahead_used`, `*_reads_inline` and `*_wait_microseconds` keys; for each family,
`*_reads_ahead_used` plus `*_reads_inline` does not depend on it. In `ReduceBlobReferences` they are
`reduce_wait_microseconds`, `pending_head_reads_issued`, `pending_head_hinted_at_settle` and the `spare_head_*` keys. The two kinds of `HEAD`
the merge reads ahead (`pending` rows and spared rows) each keep a window of their own, so a run of one kind cannot
hold the look-ahead of the other. The `HEAD` of a blob that reached zero in the round and has no row is not read
ahead: it is sent in the blob's create job (phase 10). Two more things differ. A request read ahead counts in the
`ProfileEvents` of the phase during which it ran, which can be a later phase. A hinted key the walk never takes is a wasted request: ref logs
and manifests of later ref logs read ahead of a walk that stops at a hold, at the end of its time slice or at a stop
request.

Each round adds its read-ahead totals, summed over the families, to the profile events `CASGCReadAheadHits` (takes
whose request was started ahead), `CASGCReadAheadMisses` (takes read inline) and `CASGCReadAheadWasted` (requests
started ahead and never taken). A low `CASGCReadAheadHits` share or a high `CASGCReadAheadWasted` rate points at
`cas_gc_io_concurrency` or at walks that stop early; the per-family phase keys name the family.

## Phase 9 — intent sweep list {#phase-9-intent-sweep-list}

Lists one page of `blob-intents/` so that a [deletion intent](/antalya/cas/architecture/blob-protocol#deletion-intent)
with no row gets one. See [orphan intents](#orphan-intents).

- **Runs on:** fold path, in a round whose destruction is not suppressed. A suppressed round lists
  nothing and emits no row for this phase
- **Reads:** one `LIST` page of up to `cas_intent_sweep_list_budget_keys` keys, resuming from
  `intent_sweep_cursor` in `gc/state`. It is sent after the round's reference cut
- **Writes / deletes:** none
- **Safety:** a listed key only nominates. The state of the blob comes from a `HEAD` in phase 10,
  and nothing is deleted in the round that adopts an intent. A nomination alone does not make a shard
  merge: see [orphan intents](#orphan-intents)
- **Observability:** phase row `ListDeletionIntents`; `blobs_nominated` is at most one per blob

## Phase 10 — fold reduce {#phase-10-fold-reduce}

Recomputes the per-shard in-degree snapshot and computes the round's single destructive gate.

- **Runs on:** fold path only
- **Reads:** streaming `GET` of each referenced parent run segment; one `HEAD` per blob that needs
  the body's current token (a blob that reached zero, a `pending` row at zero, an adopted orphan). The `HEAD` of a
  blob that reached zero in the round and has no row is sent in the same job as its intent create. The `HEAD`s of
  untouched `pending` rows at zero and of spared rows are read ahead when `cas_gc_io_concurrency` is above 1. The
  `HEAD` of a touched row at zero, whatever its state, and of an orphan adoption runs inline on the round thread.
  One `GET` for an intent that already exists. When
  orphan-sweep planning runs: a `LIST` page of `cas/manifests/`, a `GET` per candidate, plus
  `gc/state`, the adopted seal, the catalog, and per-namespace `_ckpt` / tail `_log`.
- **Writes / deletes:** one `PUT` per rewritten run segment; one conditional `PUT` (`If-None-Match`)
  per [deletion intent](/antalya/cas/architecture/blob-protocol#deletion-intent) it creates, sent in the
  fold and answered before the row is written. For a blob that reached zero in the round and has no row, the `HEAD`
  and the create run as one job on the GC I/O pool: `HEAD`, then the create when the `HEAD` shows a body to
  condemn. A create for a row runs as a job too. No deletes: the decided deletes run in phase 13. The fold takes
  answers in send order, and each row is written only after its own answer. Three separate bounds apply:
  - requests in flight on the GC I/O pool: at most `cas_gc_io_concurrency`, the pool's threads, shared with the
    read-ahead. The round thread adds its open stream of the previous run and one inline request;
  - jobs sent whose answer the fold has not taken: at most `4 × cas_gc_io_concurrency`. Answers are taken in send
    order, so a window equal to the width would leave threads idle behind one slow request. At `cas_gc_io_concurrency` 1 each job runs on the round
    thread and is answered before the next one is sent;
  - run records held behind the oldest answer not taken: 16 384 per shard after each drain.
- **Safety:** [`suppress_destructive`](#suppression) is computed once, before the merge, and read at every
  destructive site of the round; a *pure carry* shard (no delta, no orphan retirement, no parent condemned rows) copies the
  parent's run references with zero run I/O
- **Fails the round if:**
  - a job failed: the store refuses an intent create for a reason a retry cannot cure (access denied, a read-only
    store), a create is cancelled, the lease fence is lost, or a `HEAD` fails. The error is the store's own. A job
    that starts after the failure sends nothing; a job already running, for example in its `HEAD`, may still send
    its create;
  - the round failed on the round thread, for example on a corrupt run record or a refused pool submission: jobs that
    have not started when the fold fails do not run, and jobs already running finish. `HEAD`s and reads already
    hinted are still sent;
  - a create has no answer in the request window: this does not fail the round, the blob stays a `candidate`
- **Fails the round if** (`CORRUPTED_DATA`): during orphan-sweep planning, a candidate manifest whose
  decoded identity disagrees with its key. Two invariant checks then run after this phase's timer
  and before phase 11's: `transactions_unapplied` (a folded transaction whose deltas reached no
  shard reducer) and `logs_accounted ≠ logs_applied` (the round sealed coverage over more logs than
  it fully folded); either is `CORRUPTED_DATA`
- **Fails the round if** (`CORRUPTED_DATA`): a source-edge run the adopted fold seal inherits does not match the
  seal's checksum, or has a row that breaks a rule: a blob of another shard, rows out of order, an active edge at the
  sentinel source id or a sentinel row at another key, a second sentinel row of one blob, or a condemned row stamped
  after the parent round; or its condemned rows differ from the seal's summary of the shard in count, pending count
  or oldest non-pending round. Every round reads the same run, so the refusal stops reclamation on the pool; the
  message names the run and the shard, and the row when a row breaks a rule
- **Ends the round with `ABORTED`** ("gc/state moved during the round") instead of `CORRUPTED_DATA` when the merge
  reports `CORRUPTED_DATA` and a `HEAD` of `gc/state` then shows another version or no object: the round cannot
  commit, and a newer leader's retention removes the parent runs a deposed leader reads
- **Observability:** phase row `ReduceBlobReferences`; the `RoundFinish` row carries `blobs_newly_condemned`,
  `blobs_scheduled_for_deletion`, `is_deletion_suppressed` and `blobs_pending_delete`. The `candidate_head_takes`,
  `pending_head_*` and `reduce_wait_microseconds` keys say how the `HEAD`s of the merge were served and how long the round
  thread waited for them. `CASGCUnmatchedRemoveDeltas` counts removal deltas that matched no source edge
  (`Gc/CasBlobInDegree.cpp`). In-degree is a set, so such a delta changes nothing and never causes a delete; a
  persistent rate means removals reach the reducer without their matching activation

**The parent check.** The last term of [suppression](#suppression) is one uncached `HEAD` of `gc/state`, sent
after the intake when the adopted state holds a `pending` or `standing` row. The seal's per-shard summary decides
that before the merge; the merge reads the whole run of every shard it merges, and refuses one whose rows differ
from the summary, before any body or intent delete of the round. A round already suppressed by the intake skips the
check. The check must show the version the round leased. Another version, an absent object or no answer
(`NETWORK_ERROR`) means a newer leader may have removed ref-log records this round read as absent, so the round
deletes no body and no intent. Such an answer does not fail the round; any other error of the `HEAD` does. The
round's `gc/state` commit fails when the state moved or is absent: it is refused with `ABORTED`. The reason is the
`is_parent_unconfirmed` metric of the `ReduceBlobReferences` row and a WARNING in the server log.

Per blob the merge decides one of the steps described in
[condemnation and deletion](#condemn-delete): create the intent (`candidate` when it cannot be
confirmed, else `pending`), delete the body (→ `standing`, the delete itself runs in phase 13),
delete the intent, move the row to a replaced body, adopt an orphan intent, `spare` (drop the row),
or `carry`. The round-wide `GcRoundWorkBudget` (one struct, fed from the `cas_gc_round_*` settings,
`0` = unbounded) caps intent creates and body deletes here — their overflow is carried unchanged —
and the other work families of phases 10 (sweep planning), 13 (outcome-log entries, whose overflow is
simply not logged), 14, 15 (one-shot, see there) and 19 (recomputed next round). Phase 17's
volume is bounded by `cas_manifest_sweep_delete_budget_keys` through phase 10's planning.

## Phase 11 — fold seal write {#phase-11-fold-seal-write}

Validates, encodes and writes the new fold seal with one write-once `PUT`.

- **Runs on:** fold path only
- **Reads:** one byte-compare `GET` only on a deterministic replay
- **Writes / deletes:** one write-once `PUT` of the new `fold_seal`; no `CAS`, no deletes
- **Safety:** the seal is deterministic — the same fold inputs produce byte-identical bytes. A
  byte-equal occupant is this leader's own crash / replay and is adopted with no rewrite; a deposed
  leader writes under its own unadopted attempt and never collides with the adopted seal.
- **Fails the round if:** a divergent-bytes occupant (impossible under correct operation)
  (`CORRUPTED_DATA`)
- **Observability:** phase row `WriteFoldSeal`

The seal's existence marks the fold complete; `snap_generation` / `snap_attempt` are advanced *in
memory* here and made durable only by phase 14's commit `CAS`.

## Phase 12 — pool statistics {#phase-12-pool-statistics}

Writes the pool statistics with one write-once `PUT` of
`gc/gen/<generation>/attempt/<attempt>/fold_stats.zst`, next to the seal (`Gc::writePoolStatistics`). No GC decision reads the object.
A failure of any statistics step, here or while the fold collects its inputs, is logged and leaves the statistics
unknown. It ends the round only when the round was asked to stop or the disk's teardown began. What the figures
count: [pool statistics](#pool-statistics).

## Phase 13 — pending deletes {#phase-13-pending-deletes}

The round's single blob-body delete site, before the commit `CAS`: sends the exact-token body
deletes the fold decided for `pending` rows, then the deletion-intent deletes, and writes the
forensic outcome logs. Body deletes, and the phase 10 `HEAD`s that decide them, are bounded by
`cas_gc_round_redelete_budget` (the excess is carried unchanged; see [condemnation and deletion](#condemn-delete)).

- **Runs on:** fold path only
- **Reads:** none here. The `HEAD` that names the body's current token was sent in phase 10, after the
  round's reference cut; it also settles the absent case without spending a conditional delete. On S3
  the delete carries the `ETag` of that `HEAD` response
- **Writes / deletes:** a `DELETE` conditional on the token that `HEAD` observed, for each body the fold
  found still at the row's token, in requests of up to the current request size; then the intent
  deletes of the round, sent only after every body delete answered; one write-once outcome log per
  shard with settled entries
- **Safety:** a body is deletable only because an earlier committed fold recorded its row `pending`,
  which means its intent was confirmed in an earlier round, and because this round's cut still shows no
  reference. Exact token means a stale leader cannot delete a fresh incarnation, and a body a writer
  republished survives; `Removed`, `Gone` and `Mismatch` each show that the incarnation the row names
  is not at the key now. An intent delete never shares a job with the delete of its body. A delete
  without a usable answer fails the round before its commit and the row keeps its state
- **Fails the round if:** a `pending` row's `HEAD` failed; a body-delete request failed for good or left
  rows unsent; an intent delete is refused or unanswered (the affected rows stay as they were); a
  backend delete marker appears in a response — object versioning on a mis-provisioned pool
  (`CAS_DELETE_MARKER`). A store that refuses the intent deletes, for example a credential without
  `DELETE` on `blob-intents/`, fails every round that must delete an intent
- **Observability:** phase row `DeleteScheduledBlobs`; metrics `blob_delete_jobs_scheduled`,
  `blob_delete_errors`, `delete_chunks` (body-delete requests sent), `delete_chunk_jobs_failed`,
  `delete_chunk_job_schedule_failures`, the `delete_blob_*` metrics and `outcome_rows_dropped`, defined in
  [`system.cas_gc_log`](/operations/system-tables/cas_gc_log#phase-metrics). The answers are the `blobs_deleted`,
  `blobs_already_absent`, `blobs_replaced`, `blob_deletes_answered` and `blob_delete_failures` columns of the
  `RoundFinish` row

### Body-delete requests {#phase-13-body-delete-requests}

Within each GC shard, `min(cas_gc_io_concurrency, rows)` workers take requests from one queue of the
shard's rows; one worker runs on the round thread. A request carries the current
[request size](#gc-blob-delete-request-size) of keys. S3 receives one `DeleteObjects` request with an `ETag` per key
for a multi-key request, or one conditional `DeleteObject` for a single key. A mount without a successful
[conditional-batch probe](#phase-13-conditional-batch-delete) uses one-key requests. GC reads the S3 disk's
`objects_chunk_size_to_delete` limit when it starts the blob deletes of a shard. If the limit falls below the keys
of a prepared request before GC sends it, the request fails with `LIMIT_EXCEEDED` and the round fails; the next
round uses the new limit.

After every body delete has answered, GC removes the deletion intents selected by the fold.
It groups their keys across all shards and sends ordinary write-once deletes in separate
requests, bounded by `cas_gc_bulk_delete_chunk_keys` and the backend's ordinary batch limit.
GC then writes one outcome log per shard with budget-admitted outcomes.

### Blob-delete request size {#gc-blob-delete-request-size}

The request size adapts to the store (`BlobChunkSize`, `Gc/CasGc.h`). A GC instance starts at
`cas_gc_blob_delete_initial_chunk_keys` keys (8 by default) with no ceiling, keeps the size and the ceiling between
rounds, and every worker of a shard uses them. `T` below is `cas_attempt_timeout_ms`. The operator view and the
settings are in the [settings reference](/antalya/cas/configuration#gc-blob-delete-request-size).

| Rule | Behaviour |
|---|---|
| Bound | No request carries more than `cas_gc_bulk_delete_chunk_keys`, the storage limit, or `max(1, cas_gc_blob_delete_max_keys_in_flight / workers)` keys (integer division). A larger size is used as that bound: 64 keys with 48 workers at the default 3072 |
| Even split | Each pass of one request per worker splits the keys not yet sent evenly: a regular request carries at most `ceil(keys left / requests left in the pass)` keys. A shard with fewer keys than one request of the current size per worker sends one smaller request per worker |
| Bad answer | The store answered after more than `T / 2`, returned a retryable error for some keys, or failed the whole request with a retryable error: a timeout, a lost connection, a 5xx such as `SlowDown` or `ServiceUnavailable`, HTTP 429, an incomplete reply, or an error for every key. A one-key request that still fails so after its retries is a bad answer too, and its key fails for this round. A failure that a retry would repeat, such as a refusal, is not a bad answer: it changes neither the size nor the ceiling |
| Trial admission | A wave runs trial rounds only when, at its start, it has at least 8 workers and at least `4 × (workers × size + larger + 1)` keys: four passes at the current size plus four requests of each tried size. The wave keeps this decision to its end. Each round also starts only when the keys left fill that amount at the current size |
| Trial round | Tries 4 times the current size, within the bound, and one key. A tried size equal to the current size or above the ceiling is skipped. At most two requests of each tried size are in flight, and only when a worker's even share and the keys waiting next fill one; the other workers send the current size |
| Verdict | A round ends when each tried size has 4 answers and 8 regular requests of the whole current size, taken during the round, were answered in time. A tried size wins when its time per key is at most 80% of the regular time per key. When both win, the lower time per key wins, the larger size on a tie. A zero sum of time or keys gives no verdict. A win moves the size and the next round starts at once; otherwise the next round starts after 256 regular requests answered in time. A win that moves the size back the other way counts only after 256 regular requests answered in time since the last win, unless a bad answer or a recovery request changed the size meanwhile |
| Ceiling | A bad answer sets a ceiling at the last size that worked below the request: the current size for a trial of the larger size or a recovery request, the size a round moved from for a request of the size it moved to, and a quarter of the request's keys (at least 1) for any other request. The ceiling only goes down. The size drops to the ceiling, a running round ends, and the ceiling holds for 256 regular requests answered in time. Each bad answer makes the next hold four times longer, up to 4096; 256 regular requests answered in time above the last removed ceiling bring it back to 256 |
| End of a hold | The ceiling goes away and a running round ends. A wave with trial rounds keeps its size and tries larger ones. A wave without them sends one recovery request of `cas_gc_blob_delete_initial_chunk_keys` keys, within the bound, while the other workers keep the lowered size; every worker uses that size once it is answered in time. A failure that a retry would repeat sets no ceiling, and the next recovery request waits as long as the next hold would last |
| Stale answers | A request taken before the last change of the size or the ceiling changes nothing, answered or failed. A regular request taken before a round started, or shorter than the current size, is no sample of the round |
| End of a wave | A running round ends without a verdict. The size, the ceiling, the hold and the pause before the next round stay |
| One-key limit | No round runs and no answer sets or lowers the ceiling. A hold from an earlier wave still counts down, and its end removes the ceiling |

Limits of the controller:

- The trial figures (4 answers per tried size, 4 times the size, 80%) are fitted to AWS S3 and RustFS. A store with
  another cost curve may keep a size that is not its best.
- `cas_gc_blob_delete_max_keys_in_flight` is a target for one wave, not a hard cap. Other traffic on the store is not
  counted, and each worker gets at least one key: a value of `1` still allows `cas_gc_io_concurrency` one-key requests
  at once.
- A store that refuses a size only when every worker sends it passes the trial requests, at most two in flight. The
  size moves up, the first bad answer brings back the size it moved from, and each such move holds four times longer,
  up to 4096 requests.
- A size that is cheap for two trial workers and dear for all of them makes the size move back and forth. Each turn
  of direction waits for 256 regular requests answered in time.
- A wave with fewer than 8 workers or too few keys runs no trial round and cannot move the size by itself.

The `delete_blob_keys_per_chunk` and `delete_blob_keys_ceiling` phase metrics show the size and the ceiling at the
end of the phase. `delete_blob_throttle_answers` counts attempts answered with `SlowDown`, `ServiceUnavailable`
(HTTP 503), HTTP 429 or `Throttling`. `delete_blob_wave_microseconds` is the wall time of the blob deletes. GC logs
each size change and each end of a hold at debug level. Per shard it logs one warning with the number of requests
whose unanswered keys went back to the queue, and one warning when bad answers lowered the ceiling, naming the first.

### Failed body-delete requests {#phase-13-failed-requests}

A multi-key request is sent once. When the store or the transport fails it, the keys it left
unanswered go back to the queue: all of them in requests of at most half its keys when no reply came, only
the keys with a retryable per-key error when the reply answered the others. A failure that a
resend cannot fix, such as a failed one-key request, a refusal (`AccessDenied`), a credential error,
`LIMIT_EXCEEDED` or a local error, is final for its rows; the other
rows are still sent. A delete marker, a stop of the round, a refused admission and an internal error
(`LOGICAL_ERROR`) end the shard's deletes: GC sends no new request and waits for the requests in flight.
GC counts every row not deleted as failed.

`Removed`, `Gone` and `Mismatch` all settle a body delete. A failed request can have partially
deleted its blobs. GC waits for every worker in that shard and records the answered rows'
outcomes in memory before propagating a failure. A body or intent delete
that fails leaves the previous state committed, so the next round rechecks those rows.
GC orders the failed requests by kind: a delete marker, then an internal error, then any other failure, and by row
within a kind. The round fails with the first failure in that order; a failed request comes before a failed worker
of the same kind. A failure to record the answered rows comes after both of the same kind, and GC logs it when it
does not fail the round.
For the body-delete requests that failed for good, GC logs one warning per shard with the round, shard,
zero-based position of the first request's first row, its key count, first key and exception, and the
number of other failed requests and their keys. A per-key
storage error can name a different key in the exception. One more warning counts the rows not
sent after a delete marker, an internal error, a stop, a refused admission or a failed worker. When the pool refuses every worker, one warning names the first key and the
number of rows left unsubmitted. When it refuses only some, the started workers send every row and the round still fails.
If a successful `DeleteObject` reports `x-amz-delete-marker: true`, GC fails the round with
`CAS_DELETE_MARKER` and names the key. The same rule applies to a `Deleted` entry with
`DeleteMarker=true` in a complete `DeleteObjects` response, even if another key reports `SlowDown`.
GC records the outcomes the response gives the other requested keys, also when the marker names a key the request did not.
With versioning enabled, S3 retains the previous version. With versioning suspended, S3 can create a marker and remove
the version whose `VersionId` is `null` in the same operation.

### Conditional batch delete {#phase-13-conditional-batch-delete}

Setting `support_batch_delete = false` on the S3 disk disables ordinary `DeleteObjects` requests.
CAS then skips the optional conditional batch probe and GC uses conditional `DeleteObject` for each blob.
The same happens when the S3 disk sets `objects_chunk_size_to_delete` below `4` at mount, because the
probe sends a batch of four keys. If the limit is later increased, GC continues using single-key deletes
until the next mount verifies conditional batch support.

The probe sends one attempt. A delete marker, an access or credentials error on the batch request, on one of its keys or on a read,
an internal error (`LOGICAL_ERROR`) and an exception that is neither a `DB::Exception` nor a `Poco::Exception` fail
the mount; [bucket requirements](/antalya/cas/bucket-requirements) lists the error names. Any other failure ends
the probe with one warning and leaves batching off, and GC uses one-key requests.
That covers a rejected request (`NotImplemented`, `InvalidRequest`, `InvalidArgument`, `MalformedXML`),
a timeout, a malformed response, a refused write of the probe's scratch keys or another failed read of them, and an
outcome or a read that contradicts the expected result (for example, the store deleted the replacement
despite the stale `ETag`). A delete marker fails the mount with `CAS_DELETE_MARKER`.

After a successful mount, a batch request error during GC does not change the pinned capability. A
`NotImplemented` answer is final for the request's rows, so every later round fails the same way until a
remount runs the probe again. Only a one-key request retries under the standard request policy, with new
attempts starting within `cas_request_window_ms` (default 120 seconds). If those retries are exhausted or
access remains denied, its row fails and so does the round. If a response that omits, repeats or adds a
key also reports a delete marker, GC fails the round with `CAS_DELETE_MARKER` and does not resend.

The batch request goes through a client that sends it once, with the adaptive timeouts of the S3 disk
off. A resent multi-key delete may already have run on the store.

When S3 returns exactly one result per requested key, CAS keeps completed outcomes. If all
remaining errors are retryable, CAS resends only those keys with their original `ETag` values.
A single remaining key uses conditional `DeleteObject`. For this operation, only the S3 error
`NoSuchKey` means `Gone`. The [Amazon S3 error code list](https://docs.aws.amazon.com/AmazonS3/latest/developerguide/ErrorResponses.html#ErrorCodeList)
maps both `NoSuchKey` and `NoSuchBucket` to HTTP `404`. AWS recommends using the
[S3 error code](https://docs.aws.amazon.com/AmazonS3/latest/developerguide/ErrorBestPractices.html#UsingErrorsIsolate).
If GC treated every `404` as `Gone`, a misdirected delete could leave the blob in its bucket
while a later GC round removes its deletion intent and drops the row that tracks it.
If the `404` response has no body and supplies no S3 error code, CAS retries that key with the
original `ETag` in `If-Match`. If the retry budget runs out, the round fails.

If a response is lost, CAS retries the keys from that attempt because their outcomes are unknown.
If a `DeleteObjects` response omits a requested key,
repeats a key or includes an unrequested key, CAS treats it as a lost response: the error is `S3_ERROR`
with the counts in its message, and CAS resends all keys of that request. The mount probe sends its
four-key batch once and requires all four expected outcomes in that one response, so a resend cannot turn
`Removed` into `Gone`.

CAS skips the optional conditional batch delete check on Google Cloud Storage in generation-token
mode. The [S3-compatible XML `DeleteObjects` API](https://docs.cloud.google.com/storage/docs/object-deletion-overview)
rejects per-object `ETag` conditions. The [GCS JSON batch API](https://docs.cloud.google.com/storage/docs/batch)
can group individual `DELETE` requests, each with its own
[`ifGenerationMatch` condition](https://docs.cloud.google.com/storage/docs/json_api/v1/objects/delete#parameters).
CAS uses the XML API. The mount verifies single-object conditional deletion and GC sends a separate
`DELETE` for each blob body with
[`x-goog-if-generation-match`](https://docs.cloud.google.com/storage/docs/xml-api/delete-object#request-headers).

### Outcome logs {#phase-13-outcome-logs}

An outcome log is written only for a shard that collected at least one budget-admitted delete or spare outcome.
Independently of `cas_gc_round_outcome_entry_budget`, a row is dropped once a conservative estimate of the log of
one shard reaches 128 MiB in a round (192 bytes plus 6 per token character, per row;
`outcomeRowEncodedBound`, `Formats/CasGcOutcomesFormat.cpp`), so the written log is smaller: about 52 MiB with
34-character S3 ETags and a 128-bit hash. A warning names the shard and the dropped count, and deletes are
unaffected. At either cap only audit rows are dropped; the decisions stay. The `RoundReport` counters `deleted`, `absent`, `replaced` and `spared` count the decisions this
attempt made, whether or not an audit row was recorded or an earlier attempt's outcome log was adopted. `bodies_deleted` counts the body deletes
answered.

## Phase 14 — round commit {#phase-14-round-commit}

The commit boundary: a pre-`CAS` retention prune of old generations, then the single commit `CAS`
over `gc/state`. One phase because the prune is only safe as a pre-`CAS` action.

- **Runs on:** fold path only
- **Reads / writes:** `LIST` + wholesale `DELETE` of pruned generation prefixes; exactly one `CAS`
  on `gc/state`
- **Safety:** the prune skips any generation still referenced by the parent seal (phase 5) or the
  new seal — this is what stops a losing leader's prune from destroying what the winner's seal still
  points at. `snap_pruned_through` still advances past a skipped generation (phase 15 reclaims it
  later). `suppress_destructive` skips the prune entirely. The commit `CAS` uses phase 1's token, so
  a stale leader's commit is rejected.
- **Fails the round if:** the commit `CAS` is not `Committed` — a precondition conflict is
  `ABORTED` ("gc/state moved during the round"; the refused write did not apply), a backend or deadline failure keeps its own code
  and can leave the write unresolved: a sent write may still land, and the row then has no `gc_generation`. A transient code ends the round `Failed`
  (`Cancelled` after a stop), keeping leadership (see [round outcomes](#round-outcomes))
- **Observability:** phase row `CommitRound`

Prune bound: keep the last `cas_gc_snapshot_generations_to_keep` generations (default 3; `1` acts as `2`, `0` is refused),
at most 64 prefixes a round. See [the one-pass commit](#gc-state) for the fold seal's
role as the coverage record.

### Post-commit failures {#post-commit-failures}

After a `Committed` result the round is committed — an exception in phases 15–19 does not un-commit
it. A stop request does not skip phases 15 and 16: nothing revisits what they reclaim. Those phases tolerate the object outcomes they name (`NotFound`, `TokenMismatch`). Phase 18 logs
any other failure and goes on, unless the round was asked to stop. A backend or decode exception in
phases 15, 16, 17 or 19 propagates. Phase 17 runs before phases 18 and 19, so its exception also skips
them for that round. A propagated exception makes `system.cas_gc_log` record a `Failed` or `Cancelled`
finish (see [round outcomes](#round-outcomes)) for a round whose new `gc/state` is already durable. A
manual round whose query is killed or timed out in these phases is recorded as `Cancelled`. Read such a
row as "committed round, failed tail": the next round starts from the committed state, and what
the tail did not delete is picked up later — by the orphan sweep for phase 16's leftovers, by
phase 19's recomputed plan, and for phase 17 only once the sweep cursor (already advanced by phase
14) wraps around the manifest keyspace — or, for phase 15 only, not reclaimed.

## Phase 15 — handoff reclaim {#phase-15-handoff-reclaim}

First phase of the post-`CAS` tail (phases 15–19 run only after a successful commit). Deletes, up to
its own object budget, a generation prefix that the retention prune already reached and skipped
(still referenced) while its cursor advanced past it, now that a ref has moved off it this round.

- **Runs on:** post-`CAS` (fold path)
- **Reads / writes:** paginated `LIST` + one `DELETE` per listed object, per handed-off generation
  prefix
- **Safety:** reclaims only when the parent seal referenced the generation, the new seal does not,
  it is already behind `snap_pruned_through`, `suppress_destructive` is false, and the phase's own
  budget (separate from phase 14's) is not exhausted
- **Fails the round if:** no protocol check of its own; a backend `LIST` / `HEAD` / `DELETE`
  exception propagates (see [post-commit failures](#post-commit-failures))
- **Observability:** phase row `ReclaimUnusedGenerations`

Unlike every other gated site, suppression here *loses* the reclaim rather than postponing it: the
ref moved off this round, nothing revisits, and nothing reclaims the prefix. A crash in this
window, or a budget that runs out before the prefix is fully drained, leaks the same way
(`generations_reclaim_attempted` counts the generation even when only part of it was deleted).

## Phase 16 — manifest deletes {#phase-16-manifest-deletes}

Deletes owner-removed manifest bodies, now that phase 14's `CAS` adopted their minus-one decrements.

- **Runs on:** post-`CAS` (fold path)
- **Reads / writes:** batch `DELETE` of the manifest keys collected by phase 8's fold of `-1` owner
  edges, in chunks of `cas_gc_bulk_delete_chunk_keys` (default 1000, the backend maximum). A manifest
  key is write-once, so the delete carries no per-key precondition; an absent key is simply gone. A
  backend without a batch-delete verb (GCS) falls back to one admitted `DELETE` per key.
- **Safety:** each body is unreachable from any live ref (its owner-removal was folded and
  committed) and is never re-derived — the intake cursor that found the `-1` edge is now committed,
  so a folded log is never revisited. Hence the phase is unbudgeted by design and drains the whole
  set each run.
- **Fails the round if:** no protocol check of its own; a chunk that exhausts its retry policy
  throws (see [post-commit failures](#post-commit-failures)). Deletion and recording are
  all-or-nothing per request: the chunks before the failing one are recorded, the failing chunk's
  keys are not, and a key one of its attempts did delete shows up as already gone in the next fold
- **Observability:** phase row `DeleteRemovedPartManifests`; the `manifests_deleted` column of the `RoundFinish` row counts keys
  recorded as deleted or absent; one `ManifestDelete` row per key in `system.cas_log`

Only a crash, `suppress_destructive` or a chunk that exhausted its retries leaves an entry — it is
then picked up by the orphan-manifest sweep (phase 17).

## Phase 17 — orphan sweep {#phase-17-orphan-sweep}

Runs right after phase 16, before the janitor and the ref object cleanup, because the committed cursor
has already moved past its nominations. Executes the [orphan-manifest sweep](/antalya/cas/architecture/manifests-and-refs#orphan-sweep)
planned in phase 10 and adopted by phase 14's `CAS`. Planning runs only when the
[schedule](#orphan-sweep-schedule) requests it and the [destructive gate](#suppression) permits it.

- **Runs on:** post-`CAS` (fold path)
- **Reads / writes:** one `HEAD` per nomination, then a `DELETE` conditional on the observed etag
  when it matches the nominated token (planning `LIST` / `GET` cost was paid in phase 10); an absent
  body sends no `DELETE`
- **Safety:** phase 10 exact-read and identity-validated each candidate and computed its source-edge
  retirements; phase 14's `CAS` adopted both those retirements and the sweep cursor, so a post-`CAS`
  body delete cannot orphan a still-reachable edge. Every nominated manifest has passed the mount-floor
  check. For a namespace in the catalog, the sealed fold cursor must also be in a strictly higher
  epoch than the build and no tail record above the cursor may name the manifest as a removal.
  For a namespace absent from the initial catalog read, the sweep verifies that it is still absent
  after the floor check. See the [nomination rules](/antalya/cas/architecture/manifests-and-refs#orphan-sweep).
- **Fails the round if:** a `TokenMismatch` — an immutable manifest identity must never change token
  (illegal ABA); stricter than every other post-`CAS` delete (`CORRUPTED_DATA`)
- **Observability:** phase row `DeleteOrphanManifests`.

Under suppression phase 10 planned nothing, so the nomination list is empty and the cursor does not move.
Physical body deletion follows adoption and is counted in `orphan_manifests_deleted`.

## Phase 18 — namespace cleanup {#phase-18-namespace-cleanup}

Pages of the perpetual namespace janitor: deletes the physical objects of namespace lives
absent from the catalog (dead-life debris). The phase takes the next page while the previous one
deleted something and published its cursor, until a 20 s soft budget: no page starts after it, the
page in progress finishes. After the last page of `cas/ns/` the next one starts from its beginning, so
a pass that began mid-stream also reaches the debris before its cursor; the first page that deletes
nothing ends the pass. A pool without debris costs one `LIST` per round.

- **Runs on:** fold path here; also on the deferred path right after phase 4 with
  `suppress_destructive` forced on
- **Reads:** per page: the durable `janitor_cursor`; one `LIST` page (≤ 999 keys) of `cas/ns/`; a
  fresh ref-catalog snapshot; `gc/state` for the fence re-check
- **Writes / deletes:** per page: batch `DELETE`s of the dead-life `_log` / `_snap` objects, which
  are write-once and need no token; one request per `cas_gc_bulk_delete_chunk_keys` keys, capped by
  the storage's batch-delete limit (`objects_chunk_size_to_delete` on S3; one key on a storage
  without a batch delete), run as jobs on the GC I/O pool (`cas_gc_io_concurrency`); exact-token `DELETE` per
  dead-life `_ckpt` / `_files` object; one `CAS` on the maintenance state when the page is decided
- **Safety:** each request is under a GC fence re-check (`lease.owner` / `lease.seq`), read once per
  page and checked again before the cursor is published; the incarnation segment in every key makes an old life's objects structurally
  unreachable from a reborn same-name namespace, so a missed key can only leak storage, never expose
  it
- **Fails the round if:** the round was asked to stop and a request of the phase fails or leaves its
  cursor write's outcome unknown. Any other failure is logged ("namespace janitor stopped this round")
  and the round goes on. A failed batch `DELETE` leaks its keys and the cursor still advances. A failed
  `LIST` resets the cursor to the stream start only on the first page of the phase; on a later page
  the cursor the previous page published stays
- **Observability:** phase row `DeleteRemovedNamespaceObjects`; `removed_namespace_objects_deleted` counts keys
  of successful batch requests, absent ones included, plus exact removals; `removed_namespace_objects_leaked`
  counts failed keys of published pages (an unpublished page is listed again). `CASGCNamespaceCleanupLeaks` counts
  the objects whose reclaim the janitor could not confirm; each is logged with its key, or the first key of the
  batch. A leak neither suppresses destructive work nor blocks the catalog lifecycle

The cursor advances only when the whole page was decided under a held fence and an unambiguous
catalog; under suppression it lists and classifies but deletes nothing and does not advance.

## Phase 19 — ref object cleanup {#phase-19-ref-object-cleanup}

Deletes the `_log` / `_snap` objects of **live** namespace lives once fold coverage and a
checkpoint-named recovery triple make them safe. Distinct from phase 18, which handles lives absent
from the catalog.

- **Runs on:** post-`CAS` (fold path)
- **Reads:** per namespace, the checkpoint-named recovery triple (same-id `_log`, predecessor seal,
  `_snap`) to validate deletion authority; then, before *every chunk*, a fresh ref catalog and
  `gc/state` (authority re-validation). No `HEAD`: `_log` / `_snap` keys are write-once, there is
  nothing to re-observe
- **Writes / deletes:** batch `DELETE` of the planned `_log` / `_snap` keys in chunks of
  `cas_gc_bulk_delete_chunk_keys` (one admitted `DELETE` per key on a backend without batch
  delete); the checkpoint-named snapshot is always retained
- **Safety:** before each chunk, re-reads the catalog and, only if the namespace's row and life check
  passes, `gc/state`. The namespace's own catalog row is unchanged from the fold's cut and resolves to
  the same life. The GC lease (owner and sequence) is the one this round adopted. Other namespaces'
  rows matter only through the ambiguity check; the catalog `etag` does not matter: the keys carry the
  life's incarnation and are never rewritten. A changed row or life skips that namespace for the rest
  of the pass; its plan is rebuilt next round. A moved lease stops the whole pass. So does an absent
  `gc/state`, a failed read of the catalog or `gc/state`, or an ambiguous catalog. A chunk that passed
  this check completes even if the row or lease moves during its delete request. The per-round
  `cas_gc_round_ref_cleanup_budget` cap counts objects
  and cuts a chunk to what remains; on exhaustion the pass returns and the same candidates are
  recomputed next round.
- **Fails the round if:** no protocol check of its own — `suppress_destructive` returns immediately
  (a clamp could leave a covered log whose delta is not yet durable). A namespace whose recovery
  triple does not validate is skipped, and the refusals in **Safety** skip a namespace or stop the
  pass without failing the round. A chunk delete that exhausts its retry policy propagates (see
  [post-commit failures](#post-commit-failures))
- **Observability:** phase row `DeleteFoldedRefObjects`;
  `ProfileEvent` `CASRefCleanupStoppedAuthorityUnverified`. `namespaces_skipped` counts licence refusals only, not
  namespaces without a plan. A skipped or undeleted key is planned again next round. A pass cut by the
  budget sets no flag: `ref_objects_planned` exceeds `ref_objects_deleted` with both `is_stopped_*` metrics
  at 0.

## GC anomalies {#gc-anomalies}

A GC round records *anomalies* and per-namespace *holds* instead of failing, unless a fail-closed
check fires. Any anomaly or hold in the seal about to be made durable [suppresses](#suppression) the
destructive work of the whole round. A hold clears only when a later
walk folds through the offending position. Each hold is recorded in `system.cas_log` as a
`NamespaceFoldHold` row whose `reason` names it; the round's aggregate anomaly count rides the
`RoundFinish` row of `system.cas_gc_log`. There are no per-anomaly rows.

**Durable per-namespace holds** — persisted in the fold seal under these wire names. The `NamespaceFoldHold` row in
`system.cas_log` carries a `reason` of its own. For a hold in this table it is `RefLogGap`, `RefLogSealUnconsumed`,
`RefLogWitnessLost`, `RefLogInvalid`, `HeldManifestMissing` or `CheckpointInvalid`. `HeldManifestMissing` is a hold carried
from an earlier round. A manifest found missing in the fold itself is reported as `ReleasedManifestMissing`,
`PrecommitManifestPending` or `ManifestMissing`. Each holds one namespace
(all phase 8):

| Hold | Meaning | Effect |
|---|---|---|
| `gap_below_witness` | the next record on the chain is absent while a same-epoch witness at or above it exists: a listed log, a carried hold position, the frontier of a generation 1 or 2 `_ckpt`, or a key of the same epoch that planning read present | held |
| `unconsumed_seal_crossing` | the chain ends below a later epoch's records, or the successor of the sealed cursor cannot be proved from the chain | held |
| `witness_disappeared` | an epoch-crossing chase resolves back to the absent position | held |
| `body_undecodable` | a ref-log record exists at the walk position but its body cannot be decoded | held at that position |
| `manifest_body_missing` | a folded owner edge's manifest body is absent | held below that record; re-read next round |
| `checkpoint_undecodable` | a live/removing life's `_ckpt` is undecodable, absent, or lacks `life_epoch` | folds nothing; held at `cursor + 1` when the life has a sealed cursor |

A `PrecommitManifestPending` hold ends in a later round once the manifest is readable again, or once the durable floor
of the writing server passes the part's build: the write has ended and no older build of that server is still in
flight. `SYSTEM CAS DROP POOL MEMBER` also ends it but drops every table of that member; see the
[decommission preconditions](/antalya/cas/operations/servers#remove-checks).

**Per-round suppression signals** — not persisted; they force `suppress_destructive` for the
round. The checkpoint, slice and discovery states are counted only in the suppression log line's frontier-deficit breakdown; a stop request is
named in that line:

| Signal | Phase | Meaning |
|---|---|---|
| `ref_folding_aborted` | 6 | a ref-object key under the stream prefix is unparseable: no ref delta, no cursor advance |
| `CheckpointUnusable` | 8 | in-memory frontier state for a `_ckpt` that could not be used, recorded even when there is no cursor position to hold at |
| `IntakeSliceCut` | 8 | the 30-minute ref-intake slice ended, or the round was asked to stop, before the namespace's walk reached its stop: namespace unproven |
| `DiscoveryIncomplete` | 8 | the walk reached a key past what planning observed, such as an epoch beyond planning's 64 seal crossings. The namespace is unproven and nothing is read there. Records applied before it are kept; nothing is deleted on its account. The round logs the first such namespace |
| `frontier_unprobed_budget` | 8 | `gc_frontier_probe_budget` ran out before every hint-less namespace was walked |
| stop request | 8 | a stop request was seen before the round's final intake poll: the round deletes nothing, even with a complete frontier |

**Fatal pre-seal checks** — `CORRUPTED_DATA`, evaluated after phase 10 and before phase 11:
`transactions_unapplied` (a folded transaction's deltas reached no shard reducer) and
`logs_accounted ≠ logs_applied` (coverage sealed over more logs than were fully folded).

## The one-pass commit {#gc-state}

`<pool_prefix>/gc/state` is the durable safety and round-adoption state: `round`, `gc_shards`,
`snap_generation`, `snap_pruned_through`, `snap_attempt`, `manifest_sweep_cursor`,
`orphan_manifest_sweep_completed_at_ms`, `intent_sweep_cursor`, and the lease. A
folding round publishes it with exactly one commit `CAS` in phase 14, `CommitRound`; the fold
itself performs no `CAS` of its own, and within a round execution phase 1's lease `CAS` over the
same object is the only other writer. The rebuild round that `SYSTEM CAS GC REBUILD` queues renews the lease
before each flush of its runs and replaces the baseline with one commit `CAS`. Over an absent or undecodable
`gc/state` it holds no lease and writes `gc/state` only at that commit.

**The fold seal *is* the coverage record**: generation, parent generation, one `ref_lives` row per
catalog-admitted opaque life (coverage plus optional cleanup evidence), references to the
source-edge run segments, and a per-shard condemned summary. It is encoded deterministically, so a
replayed round produces byte-identical bytes and adopts its own output through
`putDeterministicArtifact` (see the [blob-protocol page](/antalya/cas/architecture/blob-protocol#deterministic-artifacts)).
Condemned rows live in the source-edge runs, as sentinel rows at `source_id = 0`. The seal's references are the
only list of runs: runs are resolved *through* them, never by key construction.

### Orphan-manifest sweep schedule {#orphan-sweep-schedule}

`manifest_sweep_cursor` and `orphan_manifest_sweep_completed_at_ms` in `gc/state` pace the
[orphan-manifest sweep](/antalya/cas/architecture/manifests-and-refs#orphan-sweep). They give no deletion
authority. Phase 4 decides, before the fold (`orphanManifestSweepDecisionOf`,
`Gc/CasOrphanManifestSweepSchedule.cpp`):

| State | Decision |
|---|---|
| `cas_manifest_sweep_list_budget_keys = 0` | no page; the cursor stays |
| cursor nonempty (a traversal is active) | continue: one page, no interval wait |
| `cas_orphan_manifest_sweep_interval_sec = 0`, or completion time `0` (unknown or never recorded) | start a traversal |
| leader's clock at least one interval past the completion time | start a traversal |
| leader's clock behind the completion time by more than one interval | start a traversal |
| otherwise, including a zero clock sample while the completion time is known | wait |

- A page runs only inside an ordinary fold, so fold timing paces the sweep too. An idle pool defers eight
  invocations by default before each fold, including folds that start or continue a traversal.
- At the end of the key space the round records a completion time sampled near commit, in UTC milliseconds.
  Completion means the end of the key space, not that every nominated body was deleted.
- A zero clock sample near commit keeps the previous completion time, including an unknown `0`; the round still
  adopts the page's cursor. A traversal that ends with an unknown time lets the next one start on the next ordinary
  fold. A later end with a positive sample restores interval pacing.
- Cursor and time become authoritative only through the round's state `CAS`. Suppression, an exception (while
  planning the page, writing the seal or pruning) and a conflicting state `CAS` keep the accepted cursor and time.
  After an unknown write outcome, the next round reads `gc/state` to learn the accepted cursor.
- Lease renewal and takeover keep the cursor and time. A rebuild resets both.
- `SYSTEM CAS GC RUN` follows the same schedule.

A manifest can stay in storage longer than the interval. The sweep may pass a manifest while its writer's build is
still active. If the writer then stops before `precommitAdd` records an owner, the sweep reaches the key again only in
the next traversal, after the current one ends and the interval passes. The intent sweep (phase 9) has its own cursor
and runs while the manifest sweep waits.

## Finding orphans {#finding-orphans}

In-degree is a set of source edges, not a refcount. A blob becomes a candidate when its edge set
becomes empty and it was touched this pass: one `HEAD` captures the exact incarnation token and
size that a future delete will name. A blob merely carried from the parent run pays no `HEAD`.

**Rounds pace the deletion:** a body is deleted in a round later than the one that condemned it (see
[condemnation and deletion](#condemn-delete)). The mount lease check of phase 3 only fences; it never gates a
delete.

**The 404 rule for manifest edges.** When the fold reads a manifest for an owner edge, a body that is
present but invalid (bad encoding, or a ref / namespace that disagrees with its key) is
`CORRUPTED_DATA`, hard. A body that is missing is **never** a throw there — the fold records and
continues, and the caller decides by position: a precommit activation clamps as a barrier; a
committed or removal fold clamps only that table. Prunes and post-`CAS` deletes are likewise
fail-open on 404. Other objects have their own policy: an undecodable ref-log body or checkpoint
holds one namespace (`body_undecodable`, `checkpoint_undecodable`), an undecodable orphan-manifest
candidate is retained and counted, and a missing adopted fold seal fails the round (phases 2 and 7).

## Condemnation and deletion {#condemn-delete}

`GC` reclaims a blob over three rounds. Each round decides from a reference cut taken in that round.
Every row lives in the condemned sentinel rows of the source-edge run, at `source_id = 0`, with the
exact token, the condemn round, and the state flags `delete_pending` and `standing`.

| Round | Cut shows | `GC` sends | The row afterwards |
|---|---|---|---|
| `n` | blob reached zero | `HEAD` of the body; intent `PUT` with `If-None-Match` | `pending(t)` if the create was confirmed, else `candidate(t)`. Nothing is deleted |
| after `n` (`candidate`) | still zero | the intent `PUT` again | `pending(t)` or still `candidate(t)` |
| after `n` (`pending`) | still zero, and the round did not touch the blob | `HEAD`; `DELETE` of the body with `If-Match` on the token the `HEAD` showed, or no body request when the `HEAD` finds no body | `standing(t)` |
| after `n` (`pending`) | zero, but the round touched the blob (it folded an edge or a delta of it, or retired an orphan source edge) | `HEAD` | `pending(t)` and the intent stay when the body still has token `t`; `standing(t)` when the body is absent; a transition when it has another token |
| after the body delete (`standing`) | still zero, in a cut taken after the `standing` commit | `DELETE` of the intent | dropped |
| `candidate` | a reference | nothing | dropped; an intent stays |
| `pending` or `standing` | a reference | `HEAD`; intent `DELETE` for `t` when it shows another token `u` | dropped; the intent stays otherwise |
| any, the `HEAD` shows another token `u` | still zero | intent `PUT` for `u`, intent `DELETE` for `t` | `pending(u)` or `candidate(u)`, in one commit |

A create is **confirmed** when it answered success, or when the intent was already there with exactly
the record `GC` would write (a leader that died after the create, or a retry after an unanswered
request). A create with no answer inside the request window, or whose follow-up read found other bytes, does not
confirm: the blob stays a `candidate`, counted in `CASGCIntentCreatesUnconfirmed`, and is retried in a later round. A
store that refuses the create outright (access denied, a read-only store) does not leave a `candidate`: it fails the
round with the store's error, and the rows of the round are not committed.

The creates of one round run concurrently as jobs, at most `cas_gc_io_concurrency` at a time, and each row is written
after its own create was answered. `cas_gc_round_intent_create_budget` bounds the creates of one round (`0` is
unbounded); a blob over the budget is a `candidate` too. A blob with no row takes its slot when its `HEAD` is sent
with a create admitted, and keeps it when the `HEAD` shows no body to condemn. A row takes its slot when its create
starts, whatever the row's state. When a round uses the whole budget, the next round resumes after the last key that took a slot,
so a key that never confirms (other bytes at its intent key) cannot take every slot and starve the keys behind it.
With cap `B` and `N` candidates and one leader throughout, every candidate gets a create within `ceil(N / B) + 1` committed rounds.
A round that leaves a slot unused starts the next one from the first key. After a change of GC leader the order
starts again from the first key.

`cas_gc_round_redelete_budget` bounds the untouched `pending` rows at zero whose body `HEAD` a round sends (`0` is
unbounded). Such a row takes its slot with the `HEAD` and keeps it whether the body is deleted, moves to `standing` or
is carried (a body GC cannot decode, or a token with no canonical form). A touched `pending` row is always read and
takes a slot only when it moves to `standing`. When a round uses its whole budget, the next round resumes after the
last row that took a slot, so a row carried in every round cannot starve the rows behind it. A round that uses less
starts the next one from the first row; a round whose destructive work is suppressed takes no slot and keeps the
position. After a change of GC leader the order starts
again from the first row.

A `candidate` whose decision `HEAD` shows no body is dropped without a create: there is nothing to protect, and
an intent that an earlier attempt left over is an [orphan](#orphan-intents).

Why each step is safe against a concurrent writer is shown in
[the writer-versus-GC race](/antalya/cas/architecture/blob-protocol#writer-gc-race).

A blob referenced again loses its row. For a `pending` or `standing` row the round sends a `HEAD` of the body after
its cut, on the I/O pool, up to `cas_gc_io_concurrency` at a time:

- Another token `u`: a writer that met the intent replaced `t`, so `t` cannot come back. The intent of `t` is
  deleted with the round's other intent deletes.
- The token `t`, an absent body, a token with no canonical form, or a body `GC` cannot decode: the intent stays,
  and is handled as an [orphan](#orphan-intents) when the blob reaches zero
  again. An absent body never removes the intent: a writer that saw `t` may not have read the intent yet.

A `candidate` row, a row whose token has no canonical form, and any row in a round that suppresses destruction get
no `HEAD`. A `HEAD` or intent `DELETE` without an answer fails the round before its commit, and the row keeps its
state.

A blob whose in-degree reaches zero in round `n` gets its intent in round `n`, loses its body in round
`n+1` at the earliest, and loses its intent in round `n+2` at the earliest. A reference folded in any of
these rounds spares the blob.

**A body is deleted only on an untouched zero.** A `pending` row is carried, not deleted, when the round folded any
record of the blob, even if the cut shows zero because an addition and a removal cancel. The reason: a no-bytes
copy of a part into another table adds a reference without reading the body, and the copy's table can be read
before the copy lands and the source's table after the source part is dropped. The cut then shows zero for a blob
that a committed part names. A round
that read the catalog after its lease and folded no record of the blob shows that nothing owned it. A carried row is
decided again in the next round. A blob that is added and dropped in every round keeps its body while that lasts.

A token that has no canonical form (see [token identity](/antalya/cas/architecture/blob-protocol#token-identity))
gets no intent and no row: `GC` records nothing for it and never deletes it, and
`CASGCIntentTokenRejected` counts the observation.

### Orphan intents {#orphan-intents}

An intent can exist with no row: a leader died between the create and its commit, a blob was
referenced again after a round condemned it (the row was dropped and the intent kept), or a rebuild
cleared the state. Each round that does not suppress destruction lists one page of `blob-intents/` from
`intent_sweep_cursor` (phase 9) and gives the nominated blobs a row:

- A key is adopted only if its blob has no row in the adopted state, gets none from this round's own
  decision, and shows in-degree zero in the round's cut. A referenced blob is skipped and met again
  by a later sweep. At most one intent per blob is adopted per round.
- The adopting round sends one `HEAD` of the body, after the listing and the cut. A body showing the
  intent's token becomes `candidate(t)`: the next round creates (confirms) the intent and the usual
  three rounds follow. An absent body, or a body with another token, becomes `standing(t)`: the next
  round deletes the intent.
- Nothing is deleted in the round that adopts.
- A nomination alone does not make a shard merge. A shard with no delta, no orphan-manifest retirement and no
  condemned rows stays a pure carry and keeps the nominations of its intents for later: the sweep cursor does not
  move past them, and the next fold lists the same page again. They are consumed by a merge the shard runs anyway,
  or by the periodic forced merge: every `gc_fold_max_defer_rounds + 1`th round (9 by default; an internal
  `PoolConfig` field, not a disk setting) merges every shard that holds a nomination. An idle pool therefore does
  no run I/O in the other rounds. Each page of `cas_intent_sweep_list_budget_keys` keys waits up to that period of
  folds, and the cursor reaches page k only after the k − 1 pages before it. A page nominates only the first key of each blob,
  so the intent of a second incarnation of the same blob becomes eligible on a later visit of its page, once the
  preceding key of that blob is gone.
- The cursor is stored in the round's commit and restarts after the last key. `SYSTEM CAS GC REBUILD`
  resets it, so the sweep starts again from the first key and reaches every intent of the pool at the pace
  described above.
  `cas_intent_sweep_list_budget_keys` sets the page size; `999` fits one `LIST` response.

### A body `GC` cannot decode {#undecodable-body}

A blob body shorter than the pool's blob envelope cannot be read for its size. `GC` does not
let one such object stop every round:

- at a key with no row, it creates none and takes no decision;
- at a key with a row, it carries the row unchanged and deletes nothing; a row of a blob referenced again is
  dropped, as every such row is, and its intent stays;
- under an orphan intent, it adopts nothing, and the sweep cursor moves on.

Each one is counted in `CASGCUndecodableBlobBody`, logged as an error naming the blob's key (the first key of the
round and the count), and written to `system.cas_log` as a `BlobHeaderValidate` row with `status` `Failed`, the
body's `object_version` and its size in `stored_bytes`. At a row of a blob referenced again, the `reason` is
`BlobReferencedAgain` and the error line says the rows were dropped. `GC` never reclaims such an object: it stays
until an operator removes it, and the key is in the log line and in the row.

## Sharding {#sharding}

`cas_gc_shards` is fixed at pool creation and stored in `_pool_meta`; the first lease acquire copies
that authoritative value into `gc/state`, every later lease read throws `CORRUPTED_DATA` if the two
disagree, and decoders reject `0`. A blob routes by the **high** 64 bits of its digest, read
big-endian.

The **coordinator** — the lease holder — owns discovery, round visibility, the single global fence, and the
generation advance. A publish into *one* namespace can protect a blob owned by *any* shard, so these span the whole
universe and are not sharded. **Reducers** own only their disjoint shard, and their run keys never collide. All
shard reducers run one after another on the lease holder's fold thread; the transaction-apply ledger relies on that
order.

A shard with an empty delta bucket, no orphan-sweep retirement routed to it, and no condemned
entries in the parent summary copies the parent's run references verbatim — zero run I/O, a "pure
carry" (see [phase 10](#phase-10-fold-reduce)). A missing parent summary entry on a non-fresh pool is
`CORRUPTED_DATA`, never silently treated as zero. A pure carry shard that holds only intent nominations stays a
pure carry; see [orphan intents](#orphan-intents) for when such nominations are consumed.

## Pruning old objects {#pruning}

- **Current-life ref logs and snapshots** (phase 19) — authority comes from the namespace's
  checkpoint-named, exact-validated recovery triple. A log is deletable only when covered by the
  durable fold cursor and older than that checkpoint (and not the retained predecessor seal);
  snapshots strictly older than the checkpoint-named snapshot are deletable, that snapshot itself is
  always kept. Keys are write-once, so there is no `HEAD`: the plan is chunked, each chunk is
  preceded by a catalog and `gc/state` re-validation and sent as one batch `DELETE`.
- **Generations** (phase 14) — keep the last `cas_gc_snapshot_generations_to_keep` (default 3; `1` acts as `2`, `0` is refused).
  Pruning is wholesale: `LIST` the generation prefix and
  delete everything under it, including deposed-leader debris and attempt-scoped outcome sets. A
  generation still referenced by the live seal is skipped, but the cursor still advances past it —
  leak-freedom then rests on the post-`CAS` hand-off reclaim in phase 15.
- **Manifests** — owner-removed bodies delete in phase 16; never-precommitted bodies go through the
  [orphan-manifest sweep](/antalya/cas/architecture/manifests-and-refs#orphan-sweep) in phase 17.

## Rebuild {#rebuild}

`SYSTEM CAS GC REBUILD` replaces the `GC` reference accounting with one recounted from the ref logs, the ref
snapshots and the part manifests they name (`Gc::runRebuildRound`, `Gc/CasGc.cpp`). Where to run it, `FORCE`, the
queue, the refusals and the errors are on [`SYSTEM CAS GC REBUILD`](/antalya/cas/reference/statements#sql-gc-rebuild).

**Phases.** A rebuild round runs `AcquireLease`, `ReconcileNamespaceCatalog`, `ReplayOwners`, `CheckMountLeases`,
`WriteFoldSeal`, `WritePoolStatistics` and `CommitRound`, in this order (`kRebuildRoundPhases`). Their
`phase_number` values are 1 to 7 in this order, not the numbers of the folding-round headings on this page. It skips
`AcquireLease` when it runs without a lease.

**Lease.** On a readable `gc/state` the lease holder runs the rebuild under its own lease and heartbeat, and renews
the lease before each flush of its runs. It runs without a lease when `gc/state` does not decode, or is absent and
either this `Gc` saw it before or a key exists under `gc/gen/`. Without a lease it writes `gc/state` once, at its
commit, conditional on the object it read. Two servers that rebuild a lost state at once write the same generation
and attempt, and the slower one can fail with `CORRUPTED_DATA`.

**Where each table is counted.**

- The replay of a table ends at the stop that planning fixes, as a regular round's walk does (phase 8), so a
  writer that appends as fast as the replay reads cannot keep it going. Epoch crossings are not capped: only a stop
  or a shutdown ends the planning of a table. The next regular round folds the records after the stop.
- When `gc/state` names a fold seal, written by a regular round or by an earlier rebuild, an unheld table is counted
  at the position that seal folded it to: the parts at the end of the chain, minus the changes written after that
  position. The table keeps that position, so the next regular round folds the records after it as it would without
  the rebuild: it releases the parts removed there and counts the parts added there.
- A table created after that seal has no position. The rebuild counts none of its parts, and the next round folds
  it from its first record, removals included.
- A table is counted at the end of its chain, and its position moves there, when:
  - `gc/state` is absent, does not decode, or names no fold seal yet;
  - the last regular round held the table;
  - the table has no checkpoint;
  - a record after the table's position does not decode, or the records after it do not lead to the end the replay
    found;
  - the manifest of a part removed after that position does not decode, or is absent and the part was committed, so
    the next round could not release the part. A missing manifest of an unfinished part is skipped, as a regular
    round skips it.

  Each case logs a WARNING ``CAS GC rebuild: namespace '<ns>' is rebuilt at the end of its ref chain, so the parts
  removed after its fold cursor <epoch>-<sequence> are not reclaimed: <reason>``.
- A failed store read does not move a table to the end of its chain: the rebuild fails with the store's error. The
  same holds for a record, manifest or fold seal in a newer format.
- The rebuild reads the manifest of every committed part at the end of the chain, also one added after the
  table's position. A missing one refuses the rebuild (`committed ref '<ns>/<ref>' names a missing or invalid part
  manifest`).
- It counts a reference for every committed and unfinished part it counts, from the manifests they name. A
  manifest that no ref log names is not counted; the [orphan-manifest sweep](/antalya/cas/architecture/manifests-and-refs#orphan-sweep)
  deletes it once the table's writer epoch has moved past the manifest's build.

**What the new state holds.**

- The holds of the newest fold seal that lie past the end the replay reached. A hold at or below that end is
  resolved: the rebuild counted the table's parts after that position.
- No condemned row: no blob is pending deletion afterwards. Deletion intents stay. `intent_sweep_cursor`,
  `manifest_sweep_cursor` and the sweep's completion time are reset, so both sweeps start from the beginning and the
  intent sweep re-adopts every intent of the pool.
- `snap_pruned_through` moves back below the earliest generation that holds a run of the replaced seal. Every run
  moves to the new generation and no hand-off reclaim follows the commit, so ordinary pruning takes those generations
  once they age out.
- `gc/state`, the fold seal and the runs in the format of a regular round. Any server that opens the pool can lead
  `GC` after it.

The rebuild deletes no blob and no manifest and condemns nothing. Its `ReconcileNamespaceCatalog` phase erases the
catalog rows of finished removals, as every round does.

**What it does not reclaim.**

- A blob body that no reference names after the rebuild. `cas-fsck` counts it in `blobs_unaccounted`. A blob that still has a deletion intent is the exception: the rebuild resets the intent sweep cursor, and the sweep adopts that intent again.
- For a table counted at the end of its chain, a part removed after the table's last regular round: no later round
  sees the removal. Without a fold seal in `gc/state` this is every removal the lost state had not folded. The part's
  manifest and the blobs only it names stay, counted in `manifests_unreferenced` and `blobs_unaccounted`. The
  orphan-manifest sweep deletes such a manifest only once its build is below the watermark of its writer's mount
  lease, and keeps it while that lease is missing.
- A `candidate` row's blob. The row is dropped, and neither sweep finds a condemned blob without an intent. Its body
  stays until a later part references the blob and its references drop to zero again. Candidates exist when
  `cas_gc_round_intent_create_budget` caps the creates or a create did not confirm. Before a planned rebuild, let
  regular rounds run until `CASPoolBlobsCondemnedOldestAgeRounds` has no value.
- The body of a `blobs_with_stale_references` blob: the rebuild drops the stale edge from the accounting; the bytes
  stay.

When the first regular round after the rebuild ends its ref intake at the time slice, it is suppressed and deletes no
manifest body: a manifest whose removal it folded stays, until the orphan-manifest sweep takes it. The blobs of that
part are still reclaimed by later rounds.

**The figures.** The rebuild recounts the eight [pool statistics](#pool-statistics) sums from the parts it counts and
writes them into its seal. They do not depend on the earlier figures. When `gc/state` is readable, it compares them
with those of the adopted fold seal (`Gc::reportRebuildSumsDrift`):

- Equal cut (the same ref-log lives, each at the same last folded reference), and a figure known in both seals
  differs: one WARNING per figure, ``CAS GC rebuild: `<figure>` was <n> in the adopted fold seal and is <m> after the
  rebuild over the same ref logs``. The running sum had drifted, and the rebuild corrected it.
- Different cut, and the adopted seal has a known figure: one INFO line, `CAS GC rebuild: the figures of the adopted
  fold seal were not compared with the rebuilt ones: the pool changed since that seal`. The cut differs when a table
  was created or drained since that seal, or when the rebuild counted a table at the end of its chain past its
  position in the seal.
- A figure unknown in the adopted seal is not compared. Without a fold seal nothing is compared.

The `phase_metrics` keys of the `ReplayOwners` row are listed in
[`system.cas_gc_log`](/operations/system-tables/cas_gc_log#phase-metrics).

## What a round costs {#round-cost}

Per **folding** round, with `N` live mounts, `S` ref tables and `S_changed` tables carrying new
logs:

| Operation | Count |
|---|---|
| `LIST cas/ns/stream/` | 1 full enumeration |
| `LIST gc/server-roots/` | 1, plus 1 `GET` per mount |
| `GET` the adopted fold seal | 6 on the fold path of an established pool (phases 2, 4, 5, 7); phase 10 orphan planning adds one more. See [per-phase backend cost](#per-phase-cost) |
| `GET` ref logs | 1 per new log record, one successor probe per walked namespace, plus `_ckpt` reads |
| `GET` manifests | 1 per folded owner (manifest) edge — a manifest emits many blob edges but is read once per edge event; no manifest-body cache within a round |
| `PUT` run segments | 1 per non-pure-carry shard, plus 1 fold seal |
| `HEAD` blobs | 1 per blob that reached zero, per `pending` row at zero, per transition, per adopted orphan, and per `pending` or `standing` row of a blob referenced again |
| Intent `PUT` (`If-None-Match`) | 1 per blob condemned, per `candidate` retried and per transition, up to `cas_gc_round_intent_create_budget`; plus 1 `GET` when the intent already exists |
| Blob body `DELETE` | 1 conditional request per group of keys of the current request size in each GC shard; a failed multi-key request is resent as smaller requests. Each key comes from a `pending` row whose `HEAD` still shows its token |
| Intent `DELETE` | 1 per `standing` row at zero, per transition, and per row of a blob referenced again whose `HEAD` shows another token, in batch requests of up to `cas_gc_bulk_delete_chunk_keys` keys |
| `LIST blob-intents/` | 1 page per round whose destruction is not suppressed |
| `HEAD gc/state` | 1 when the adopted state holds a `pending` or `standing` row and the intake did not suppress destruction; 1 more when the adopted seal is missing or the merge reports `CORRUPTED_DATA` |
| Successful lease `CAS gc/state` | 1 |
| Commit `CAS gc/state` | 1 |

Phase 8's body reads are one ref-log `GET` per consumed record plus one manifest `GET` per owner
edge; that is the dominant variable term, not the whole-round `GET` total, which also includes the
state, seal, catalog, checkpoint, mount, parent-run and cleanup reads listed per phase below. An idle
folding round is one `LIST` of `cas/ns/stream/`, the mount lease check (`LIST` plus `N` `GET`s), the
seal, catalog and `gc/state` reads of phases 2, 4, 5 and 7, one successful lease `CAS`, and one
commit `CAS`. When the adopted state holds a `pending` or `standing` row and the intake did not suppress destruction,
the round also sends one `HEAD` of `gc/state`, even when nothing else changed. A deferred round execution is
cheaper: the same `LIST`, the mount lease check, phase 2's
seal / catalog / `gc/state` reads, phase 4's two seal reads and catalog read, the lease `GET`/`CAS`,
and one suppressed namespace-janitor page (its own `LIST` page and reads, no deletes) — no commit
`CAS` at all.

### Budgets by phase {#round-budgets}

The round's work is self-regulated: what a pass cannot finish within its budgets is carried and retried by the next
round's cursors. Phase 15's hand-off reclaim is the one exception: it is one-shot and leaves its remainder
unreclaimed. The budgets are disk settings; their types, defaults and ranges are in the
[settings reference](/antalya/cas/configuration#advanced-gc-pacing-settings). `0` means unbounded for every
`cas_gc_round_*` budget.

- With no cap, a phase processes its whole eligible cohort in one round. A round with a backlog then runs long and
  sends many requests, and it delays the fence of a dead member, which runs only at the start of a round.
- One round does not clear a backlog even so: a blob that gets its intent in a round loses its body in a later
  round, and the sweep and prune caps stay finite.

| Setting | Default | Phase | What it bounds; what happens at the cap |
|---|---:|---|---|
| `cas_gc_round_intent_create_budget` | 0 | 10 | Intent creates per round over every shard. A blob over the cap stays a `candidate`; resume order in [condemnation and deletion](#condemn-delete) |
| `cas_gc_round_redelete_budget` | 0 | 10, 12 | Untouched `pending` rows whose body `HEAD` is sent per round, which bounds body deletes; resume order in [condemnation and deletion](#condemn-delete) |
| `cas_intent_sweep_list_budget_keys` | 999 | 9 | Keys of `blob-intents/` listed per round; `1` to `999`, one `LIST` response |
| `cas_gc_round_outcome_entry_budget` | 0 | 12 | Outcome-log entries per round. Overflow drops only audit rows |
| `cas_gc_round_prefix_wholesale_budget` | 20000 | 13 | Listed objects the retention prune may process per round, gone ones included. The prune resumes next round |
| `cas_gc_round_handoff_prefix_wholesale_budget` | 0 | 14 | Listed objects the hand-off reclaim may process per round, reserved apart from the prune's budget. At the cap the rest of the prefix is never revisited: leave it at `0` |
| `cas_gc_round_ref_cleanup_budget` | 0 | 18 | Covered `_log` / `_snap` deletes per round. The rest is planned again next round |
| `cas_orphan_manifest_sweep_interval_sec` | 3600 | 4 | Wait after a completed traversal; see [the sweep schedule](#orphan-sweep-schedule). `0` removes the wait |
| `cas_manifest_sweep_list_budget_keys` | 1000 | 10 | Keys the orphan-manifest sweep lists per page; `0` pauses the sweep and keeps its cursor |
| `cas_manifest_sweep_delete_budget_keys` | 100 | 10, 16 | Candidates per sweep page; `0` lists without nominating |
| `cas_gc_round_sweep_namespace_budget` | 20 | 10 | Namespaces whose protection view the sweep builds per page |
| `cas_gc_round_sweep_recovery_op_budget` | 5000 | 10 | Committed-tail ref-log reads the sweep's recovery walk may spend per round |
| `cas_gc_bulk_delete_chunk_keys` | 1000 | 12, 15, 17, 18 | Keys per conditional blob-delete request (upper limit of the [adaptive size](#gc-blob-delete-request-size)) and per ordinary batch of write-once keys: intents, manifests, ref logs and snapshots. `1` to `1000`, capped by the backend limit of the operation |
| `cas_gc_io_concurrency` | 48 | 8, 10, 12, 17 | Threads of the GC I/O pool of one disk; see below |

**What runs on the GC I/O pool** (`cas_gc_io_concurrency`): the fold's read-ahead of checkpoints, ref logs,
manifests and the `HEAD`s of untouched `pending` rows at zero and of spared rows (phases 8 and 10); the `HEAD` and
intent create of each blob that reached zero and has no row, and the create of each row whose decision is a create
(phase 10); the orphan-sweep planning reads (phase 10); the rebuild read-ahead; the conditional blob deletes
(phase 13); the namespace janitor's batch deletes (phase 18). Every other GC request runs on the round thread.

- `1` runs the covered requests one at a time. Above `1` the fold keeps up to four times this value of jobs sent whose
  answers it has not taken (phase 10). The pool runs at most this many requests at once; the round thread adds its
  open stream of the previous run and one inline request.
- Each `content_addressed` disk keeps its own pool. `SYSTEM CAS GC REBUILD` runs as a GC round and uses the same pool.
  `cas-migrate-pool --concurrency` defaults to this setting.
- On a store with a network round trip the pool limits a GC round, so a larger value drains a backlog faster. On a
  store bound by its own write rate a larger value does not raise throughput. A changed value takes effect after a
  restart.

The fold-batching controls `gc_fold_threshold` (default 1), `gc_fold_max_defer_rounds` (default 8)
and `gc_frontier_probe_budget` (default unbounded) are internal `PoolConfig` fields with no disk
setting.

## Per-phase backend cost {#per-phase-cost}

Backend requests each phase issues, by key and operation. These tables expand
[what a round costs](#round-cost). Read every count as a conflict-free
lower bound: token conflicts add re-reads and retries, backends whose `LIST` returns no token add
one `HEAD` per key before each exact delete (phases 14, 15, 17, 18), and recovery paths add fan-out.
`N` is the number of items the phase acts on without conflicts; `P` is the number of paginated
`LIST` requests (up to 999 keys each).

### Phase 1 — lease {#cost-phase-1}

| Result | `gc/state` `GET` | `gc/hb` `GET` | `gc/state` `CAS` |
|---|---:|---:|---:|
| `Acquire` | 1 | 0 | 1 |
| `Renew` | 1 | 0 | 1 |
| `Follower` | 1 | 1 | 0 |
| `Steal` | 1 | 1 | 1 |

A heartbeat pulse runs outside this phase: one `gc/hb` `GET` and one `CAS`.

### Phase 2 — pre-fold ref drain {#cost-phase-2}

No requests when `snap_generation` is `0`. Otherwise, for `N` removed catalog rows:

| Key | Operation | Requests |
|---|---|---:|
| adopted `fold_seal` | `GET` | 1 |
| `<pool_prefix>/cas/ref_catalog` | `GET` | `N + 1` |
| `<pool_prefix>/gc/state` | `GET` | grows with `N` (re-read around every write) |
| `<pool_prefix>/cas/ref_catalog` | `CAS` | `N` |

### Phase 3 — mount lease check {#cost-phase-3}

`F` successful fence-outs over `M` mounts found by `P` `LIST` requests:

| Key | Operation | Requests |
|---|---|---:|
| `<pool_prefix>/gc/server-roots/` | paginated `LIST` | `P` |
| `<server_root_id>/mount` | `GET` | `M` |
| `<server_root_id>/mount` | token-guarded `PUT` | `F` (a conflicting mount is re-read and re-classified within the standard write policy) |

### Phase 4 — defer decision {#cost-phase-4}

| Key | Operation | Requests |
|---|---|---:|
| `<pool_prefix>/cas/ns/stream/` | paginated `LIST` | `P` |
| `<pool_prefix>/cas/ref_catalog` | `GET` | 1 |
| adopted `fold_seal` | `GET` | 2 with an adopted generation, otherwise 1 |

No writes.

### Phase 5 — parent seal read {#cost-phase-5}

| Key | Operation | Requests |
|---|---|---:|
| adopted `fold_seal` | `GET` | 1 |

No writes. The `blob_target_runs[].key` run objects are not read here.

### Phase 6 — fold ref group {#cost-phase-6}

No requests. The keys are already in memory from phase 4.

### Phase 7 — fold seal read {#cost-phase-7}

| Key | Operation | Requests |
|---|---|---:|
| adopted `fold_seal` | `GET` | 2 |

No writes. The second read is the redundant one noted in [phase 7](#phase-7-fold-seal-read). On the
fold path of an established pool, phases 2, 4, 5 and 7 read the adopted seal 6 times in total; when
phase 10 runs orphan planning it reads the same key once more.

### Phase 8 — fold ref intake {#cost-phase-8}

| Key | Operation | Requests |
|---|---|---:|
| `<life_id>/_ckpt` | `GET` | one per namespace life in the universe |
| `_log` record from the cursor's successor | `GET` | one per record read, plus the absent probes that fix the stop: one for a quiet namespace, up to about `1 + log2(m + 1)` for a namespace `m` records past its listed tail; with the present probes, about twice that many requests |
| `_log` record that resolves a cold cursor | `GET` | at least one more per namespace, only when the GC process does not remember the cursor's successor |
| manifest body | `GET` | one per folded owner edge |

No writes.

### Phase 9 — intent sweep list {#cost-phase-9}

| Key | Operation | Requests |
|---|---|---:|
| `<pool_prefix>/blob-intents/` | `LIST` | one page of up to `cas_intent_sweep_list_budget_keys` keys, only when destruction is not suppressed |

No writes.

### Phase 10 — fold reduce {#cost-phase-10}

| Key | Operation | Requests |
|---|---|---:|
| `<pool_prefix>/gc/state` | `HEAD` | one, before the phase, when the adopted state holds a `pending` or `standing` row and the intake did not suppress destruction; one more when the merge reports `CORRUPTED_DATA` |
| referenced parent run segments | streaming `GET` | one per referenced run |
| `<pool_prefix>/blobs/...` | `HEAD` | one per blob that reached zero, plus one per touched row at zero, per `pending` row whose body delete may run, per adopted orphan, and per `pending` or `standing` row of a blob referenced again. Under `suppress_destructive` only the `HEAD`s of blobs that reached zero and of touched rows at zero are sent |
| `<pool_prefix>/blob-intents/...` | `PUT` (`If-None-Match`) | one per intent created: a blob that reached zero, a `candidate` retried, a transition to a new token (≤ `cas_gc_round_intent_create_budget`); a `GET` follows when the key already exists |
| new run segments | `PUT` | one per written run |
| `<pool_prefix>/cas/manifests/` | `LIST` | one bounded page, only when orphan planning runs |
| manifest candidate body | `GET` | one per nominated candidate (≤ `cas_manifest_sweep_delete_budget_keys`), through the read-ahead; keys decided from their name alone are never read; only when orphan planning runs |
| `gc/state`, adopted `fold_seal` | `GET` | the page reads `gc/state` and the seal it names. After a namespace's removal walk it rereads `gc/state` and fetches the seal again if the adopted generation or attempt changed |
| `<pool_prefix>/cas/ref_catalog` | `GET` | one initial read per planned page, plus one after the floor checks if the page has tentative candidates |
| `<server_root_id>/mount` | `GET` | one memoized mount-floor lookup per namespace per page, only when orphan planning runs |
| `_ckpt`, the snapshot's same-id `_log`, the tombstone its backlink names, `_snap`, tail `_log` | `GET` | per namespace on the page (the recovery base plus the tail), only when orphan planning runs |

### Phase 11 — fold seal write {#cost-phase-11}

| Key | Operation | Requests |
|---|---|---:|
| new `fold_seal` | `PUT` | 1 conditional `PUT`; on a deterministic replay the `PUT` fails its precondition and one byte-compare `GET` follows |

No `CAS`.

### Phase 12 — pool statistics {#cost-phase-12}

| Key | Operation | Requests |
|---|---|---:|
| new `fold_stats` | `PUT` | 1 conditional `PUT`; none when the fold has no statistics to write |

No `CAS`.

### Phase 13 — pending deletes {#cost-phase-13}

| Key | Operation | Requests |
|---|---|---:|
| blob body | conditional `DELETE` | one per group of keys of the current request size per shard; the unanswered keys of a failed multi-key request are resent, using each blob's token from the phase 10 `HEAD` |
| `<pool_prefix>/blob-intents/...` | `DELETE` | one key per `standing` row at zero, per transition, and per row of a blob referenced again whose `HEAD` in phase 10 showed another token; batch requests of up to `cas_gc_bulk_delete_chunk_keys` keys |
| per-shard outcome log | `PUT` | one per shard with at least one budget-admitted delete or spare outcome; a replay adds one byte-compare `GET` |

Under `suppress_destructive` nothing is deleted.

### Phase 14 — round commit {#cost-phase-14}

| Key | Operation | Requests |
|---|---|---:|
| pruned generation prefixes | paginated `LIST` + one `DELETE` per listed object | ≤ 64 prefixes and ≤ `cas_gc_round_prefix_wholesale_budget` objects per round |
| `<pool_prefix>/gc/state` | `CAS` | exactly 1 |

### Phase 15 — handoff reclaim {#cost-phase-15}

Paginated `LIST` plus one `DELETE` per listed object for each handed-off generation prefix, within
the hand-off's own budget (`cas_gc_round_handoff_prefix_wholesale_budget`).

### Phase 16 — manifest deletes {#cost-phase-16}

One batch `DELETE` request per `cas_gc_bulk_delete_chunk_keys` entries of `mf_cleanup` (on a
backend without batch delete: the refused bulk call plus one `DELETE` per key). No writes under
`suppress_destructive`.

### Phase 17 — orphan sweep {#cost-phase-17}

One `HEAD` per nomination and a conditional `DELETE` for each nomination present at its token. The
planning `LIST` and `GET` cost is paid in phase 10.

### Phase 18 — namespace cleanup {#cost-phase-18}

Per page; the phase takes one page in a round without debris and more under its 20 s budget while
pages delete.

| Key | Operation | Requests |
|---|---|---:|
| `<pool_prefix>/gc/maintenance_state` | `GET` | 1 (durable `janitor_cursor`) |
| `<pool_prefix>/cas/ns/` | `LIST` | one page |
| `<pool_prefix>/cas/ref_catalog` | `GET` | 1 |
| `<pool_prefix>/gc/state` | `GET` | 1 (fence check) |
| dead-life `_log` / `_snap` objects | batch `DELETE` | one per `cas_gc_bulk_delete_chunk_keys` keys, capped by the storage's batch-delete limit; one per key on a storage without a batch delete |
| dead-life `_ckpt` / `_files` object | `DELETE` | one per object (plus one `HEAD` per object whose `LIST` entry carried no token) |
| `<pool_prefix>/gc/maintenance_state` | `CAS` | 1 when the page is decided |

### Phase 19 — ref object cleanup {#cost-phase-19}

| Key | Operation | Requests |
|---|---|---:|
| checkpoint-named `_log`, predecessor seal, `_snap` | `GET` | per planned namespace (recovery-triple validation before any delete) |
| `<pool_prefix>/cas/ref_catalog` and `<pool_prefix>/gc/state` | `GET` | up to one each per chunk (`gc/state` is not read when the row check skips the namespace) |
| `_log` / `_snap` keys | batch `DELETE` | one request per chunk of ≤ `cas_gc_bulk_delete_chunk_keys` keys (the refused bulk call plus one per key on a backend without batch delete) |

## Pool statistics {#pool-statistics}

The leader counts pool-wide figures while it folds and writes them in phase 12 (`WritePoolStatistics`) as
`gc/gen/<generation>/attempt/<attempt>/fold_stats.zst`, next to the fold seal (`Gc/CasGcStatistics.cpp`). The eight
byte and count sums are running sums stored in the fold seal; a rebuild recounts them. No GC decision reads the
statistics. What each figure means and how an operator reads it: [pool statistics](/antalya/cas/operations/monitoring#pool-statistics).

**How ownership changes move the manifest sums** (`manifests_owned`, `manifests_owned_stored_bytes`,
`inline_files`, `inline_payload_bytes`):

| Change the fold applies | Effect |
|---|---|
| An unfinished part is registered and its manifest is readable | The manifest is added |
| An unfinished part is registered, its manifest is missing and its build is provably dead | Nothing: the fold skips the part |
| An unfinished part becomes committed, or a part moves to another owner | Nothing: the manifest keeps its owner |
| A part is removed, committed or unfinished, and its manifest is readable | The manifest is subtracted |
| An unfinished part is removed and its manifest is missing | Nothing: an add that was counted stays counted |
| A table is dropped and its namespace removed | The manifest of every owner of the table is subtracted |
| An unfinished part is skipped as dead because its manifest was lost after it was written, the manifest reappears, and its removal then folds | The removal subtracts what was never added. The manifest sums read low by that part's share until a rebuild. The blob sums stay right |

Payload bytes exclude the blob header. Whether a file is stored inline or as a blob is fixed when the part is
written.

**Unknown sums.** The sums form two groups, blob and manifest, and a group can be unknown while the other is known.
A sum stays unknown across later folds until a rebuild: a fold adds to a figure it does not have. The causes are
listed at [unknown sums](/antalya/cas/operations/monitoring#pool-statistics-unknown-sums). The leader logs a
transition of a group once (`Gc::reportSumsTransitions`):

- known to unknown: a WARNING ``CAS GC: the <group> sums of the pool are unknown from generation <n> on, cause
  `<cause>`; `SYSTEM CAS GC REBUILD FORCE` restores them``;
- unknown to known: an INFO line ``CAS GC: the <group> sums of the pool are known again from generation <n> on``.

A `Gc` instance starts as if it had logged both groups known. A new leader over an unknown group therefore logs the
WARNING once, with the cause `parent_seal_without_sums`. A group that is already unknown logs nothing more.

What sets each cause (`SumsUnknownCause`, `Gc/CasGcStatistics.h`):

| Cause | Group | Trigger |
|---|---|---|
| `parent_seal_without_sums` | either | The parent fold seal has no value for the figure |
| `size_doubt` | blob | The reducer saw no size, or two sizes, for a blob whose references changed, or a size overflowed. Only the two byte sums turn unknown; the counts stay known |
| `matched_retirement` | manifest | The orphan-manifest sweep retired a manifest whose references the fold still counted; its release cannot be subtracted |
| `seal_over_cap` | both | The seal with the figures exceeded the 256 MiB fold-seal limit, so the fold wrote it without figures. A rebuild writes a seal of the same size and drops them again |
| `step_failed` | either | A statistics step threw; the fold goes on and logs ``CAS GC pool statistics: ... failed, the statistics of this fold are unknown``. A failed blob step makes the manifest group unknown too |
| `arithmetic` | either | A figure overflowed or fell below `0`, or a bound between figures broke: referenced blobs above references, or the payload bytes of distinct blobs above those of references. Both figures of the broken pair turn unknown |

## Checks by `fsck` {#fsck-checks}

`SYSTEM CAS FSCK` and `cas-fsck` recompute reachability from the refs, never from the `GC` state, and then check the
`GC` state against the bucket (`Tools/CasFsck.cpp`). The columns, the hard findings and the options are on
[`SYSTEM CAS FSCK`](/antalya/cas/reference/statements#sql-fsck) and [`cas-fsck`](/antalya/cas/reference/tools#cas-fsck).
This section says what the scan reads from the `GC` state and when a count is `NULL`.

**Intents.** A scan of the whole pool lists `blob-intents/` and classifies each intent from its key alone: it counts
the keys that parse (`intents_listed`) and flags the others (`intents_malformed`). It sends no request per intent,
deletes nothing, and decides nothing from an absent body: an intent outlives its body until a later round. A scan
with `--namespace` lists no intents. `cas-fsck --verify-intents` sends a `GET` for every intent and a `HEAD` of the
body for each valid record. `GC` does not accept an intent with other bytes as a confirmation, so only that mode sees
an intent whose bytes are not the intent record, or an intent over a replaced or absent body.
On `blob-intents/` the tool needs `LIST` and `GET` (`s3:ListBucket`, `s3:GetObject`) and `HEAD` of the body. It never writes or deletes there.

**`pending` rows.** A `pending` row is the one state from which `GC` deletes a body without reading the intent again
(phase 13), so the scan reads the intent of each `pending` row whose token has a canonical identity
(`checkPendingRow`):

1. `GET` of the intent. Present: the row is in the normal pipeline.
2. Absent: `HEAD` of the body. A body gone or replaced is `blobs_pending_intent_absent`, not a finding.
3. Body present with the row's token: a suspect. The scan reads the `GC` snapshot a second time, and only a complete
   second read settles it. A row still `pending` there is `blobs_pending_without_intent`; a row that moved on is not.
   A second read that is incomplete or went back to an older generation counts the row in `checks_failed` as
   `inconclusive`.

A row whose token has no canonical identity has no intent key: `blobs_pending_token_rejected`.

**Reading the snapshot.** The first read of the `GC` snapshot is repeated, up to 3 attempts, when the fold seal
`gc/state` names is absent, or when a seal or run is refused and `gc/state` moved since: a newer round may have pruned
it. Under a `gc/state` that did not move, an absent seal counts in `checks_failed` and a refused seal or run in
`gc_runs_corrupted`. A `gc/state` that moved at every read counts in `checks_failed`. A `gc/state` below
generation 4, which every round refuses, also counts there, and its `pending` rows are not checked.

**Unchecked objects.** An unreferenced blob whose shard rows were not read is not examined; under `--detail` its row
is `unchecked`. While a namespace is unchecked or chain-broken, an object that looks unreferenced is `unchecked`
too: that namespace may reference it. A referenced body is not counted in the backlog classes.

**When a count is `NULL`.**

- A scan scoped with `--namespace` lists neither `blobs/` nor the namespace tree nor the intents: their counts are
  `NULL`.
- A scan stopped by its deadline leaves the counts of every unfinished phase `NULL`. A nonzero hard finding is shown
  even from an unfinished phase, as a lower bound. `legacy_markers_deleted` and `legacy_markers_changed` count what
  the fix did before the stop.
- When the `GC` snapshot rows could not be read, the counts of the `GC` classes are `NULL`. `gc_runs_corrupted` and
  `blobs_pending_without_intent` are findings: they are `NULL` unless nonzero, and a nonzero value is a lower bound.
- When the intent of a `pending` row could not be read, or the second read did not settle every suspect,
  `blobs_unreferenced_scheduled_for_deletion`, `blobs_pending_intent_absent` and `blobs_pending_token_rejected` are
  `NULL`: such a row can belong to any of them. `blobs_pending_without_intent` is `NULL` unless nonzero. When the
  second read was inconclusive, `checks_failed` counts each such row; when the deadline stopped it, the scan is
  partial and `checks_failed` can stay `0`.
- `blobs_with_stale_references` is measured only with `--detail` over the whole pool, a snapshot read in full, every
  manifest body decoded and a conclusive second snapshot read. Otherwise it is `NULL` unless nonzero, and a nonzero
  value is a lower bound.

## Observability {#observability}

### Round outcomes {#round-outcomes}

A `RoundFinish` row of `system.cas_gc_log` carries a `status`: `Ok` (folded and committed), `TooFewChanges` (phase 4
chose not to fold), `NotLeader` (returned after phase 1), `Failed` or `Cancelled`. `Cancelled`: a round that ended with `QUERY_WAS_CANCELLED`, or with a transient error while a query stop, `SYSTEM CAS GC STOP` or
the disk's teardown was observed. `Failed`: any other exception, with its code in `error_code`, or a refused
rebuild, with the refusal in `error` (`error_code` is `0` unless the refusal threw). After a transient code (the object
storage refused or timed out, another leader moved `gc/state`, or a manual round hit its memory limit; the list is
`isTransientGcRoundError` in `CasGcScheduler.cpp`), this `Gc` keeps its leadership and heartbeat; after
any other code it drops leadership. Either way the next scheduled round folds again. A refused rebuild consumes its
request and is not retried. A failed round, repeated ones included, may
already have committed its `gc/state` (`gc_generation` is set): see [post-commit failures](#post-commit-failures).
`CASGCRoundsFailed` counts the `Failed` attempts. It does not count a rebuild refused because another server
holds the lease, or because `gc/state` is readable and the request has no `FORCE`; the second still writes a `Failed`
row.

`system.cas_gc_log` emits `RoundStart`, `PhaseFinish` and `RoundFinish` rows, correlated by `gc_round_attempt_id`.
Phase rows carry no verb columns: per-phase operation counts ride the row's own `ProfileEvents`, so grouping by
phase over an S3 event attributes the LIST/GET/PUT/DELETE budget. `phase_metrics` carries the counts no counter
can supply; see [phase metrics](/operations/system-tables/cas_gc_log#phase-metrics). Every `GC`-related
`ProfileEvent` carries the uppercase `CAS`/`CASGC` prefix — for example `CASGCFoldsSuppressed`,
`CASMountsFencedByGC`. The deletion-intent counters are `CASGCIntentCreatesUnconfirmed`,
`CASGCIntentStandingAnomaly` (a `standing` row whose body is back
under its own token; the row is carried and nothing is deleted), `CASGCUndecodableBlobBody` and
`CASGCIntentTokenRejected`. Requests on `blob-intents/` are counted with `object` `intent` in
[`cas_requests_total`](/antalya/metrics-and-events#cas-requests-total).

Alongside it, `system.cas_log` carries the audit trail: condemnation (`BlobCondemn`, `BlobDeleteSchedule`,
`BlobSpare`, `BlobDelete`), fence-outs (`MountFence`), per-namespace holds (`NamespaceFoldHold`) and manifest
deletes (`ManifestDelete`). The condemnation events of one blob keep their order and are written together. Above `1`
in `cas_gc_io_concurrency`, events of a later blob can precede those of an earlier blob whose job has not answered.
Their `event_time` is the time the round thread takes the blob's answer, and a failed job leaves no event. The
decisions on deletion intents have their own rows: `BlobIntentAdopt`,
`BlobIntentDelete`, `BlobDelete` with `status` `Skipped`, and `BlobHeaderValidate` for a body `GC` cannot decode (see
[GC decisions on deletion intents](/operations/system-tables/cas_log#gc-intent-events)).

`is_leader` in `system.cas_gc` turns `1` when phase 1 takes the lease, before the round's outcome is known, so a
leader can exist with no successful round yet.

### Log queues {#log-queues}

A CAS disk creates the queues of `system.cas_log` and `system.cas_gc_log` when it mounts, before the logs start
(`ContentAddressedLog::createLogQueueEarly`, `ContentAddressedGarbageCollectionLog::createLogQueueEarly`). Each
queue is process-wide. It takes its settings from the log's config section when first created and keeps them until
restart.

- Rows emitted before the log starts wait in the queue and enter the normal flush cycle when it starts.
- The queue holds at most `max_size_rows` rows. Rows above that are dropped. The count is written to the server log
  when the queue is next drained, so never if the log never starts.
- Rows emitted after the log shut down are dropped and not counted.
- A server whose system logs never start keeps the rows in memory until it exits. `clickhouse-disks` and
  `clickhouse-local` keep no rows emitted before their logs start.

## Operational surface {#operational-surface}

| Command | Effect |
|---|---|
| `SYSTEM CAS GC RUN [<disk>]` | One synchronous round on the contacted server, with `trigger = 'Manual'`. Only the lease holder makes progress; another server returns `status = 'NotLeader'`, zero counts and no error. It runs on a stopped scheduler too. It renews its own lease, takes a free or [never-held](#phase-1-lease) one, and never takes a lease another server holds (no steal). It creates an absent `gc/state` only when this scheduler has no earlier observation of it and no key exists under `gc/gen/`; otherwise it fails with `CORRUPTED_DATA`. A run that returns `NotLeader` records no observation. The 30-minute intake slice bounds only pass 2, so on a large backlog the intake can run longer than the client's `receive_timeout`; the round then goes on after the client disconnects and may delete. Statement: [`SYSTEM CAS GC RUN`](/antalya/cas/reference/statements#sql-gc-run) |
| `SYSTEM CAS GC STOP <disk>` / `SYSTEM CAS GC START <disk>` | Stop or resume background rounds of that disk's scheduler, which keeps its `gc_id` and lease observations. `STOP` signals the running round first, then waits for it and for the other lifecycle statements on the disk (`FSCK`, `START`, a manual `RUN`), so a running rebuild ends at its next stop check even while those wait. A background round that sees the signal by its final intake poll deletes nothing (phase 8). `STOP` does not interrupt a manual `RUN` and drops a queued rebuild. `START` does not take back leadership: the next round competes for the lease as usual. Statement, known limit and visible state: [`SYSTEM CAS GC STOP`](/antalya/cas/reference/statements#sql-gc-stop-start) |
| `SYSTEM CAS GC REBUILD [FORCE] <disk>` | Queues a [rebuild](#rebuild) and returns one row with status `Queued`. Refused with `BAD_ARGUMENTS` while the scheduler is stopped. The scheduler runs it as its next round, with `trigger = 'Rebuild'`; the pool stays in service, and no regular round runs until it ends. It has no time limit; `SYSTEM CAS GC STOP` stops it. An `ABORTED` commit conflict or `CAS_DELETE_MARKER` from a delete request is not a reason to rebuild. Statement: [`SYSTEM CAS GC REBUILD`](/antalya/cas/reference/statements#sql-gc-rebuild) |
| `clickhouse-disks --query 'cas-gc-dryrun'` | Opens the disk read-only, constructs a non-leader `GC`, and prints the condemned rows of the adopted state. It resolves runs through the seal's references and reads each shard as a round reads it: a shard a round would refuse adds no row, and its shard line is `Failed`. It sends one `HEAD` per zero marker it examines and prints an `Unreachable` row only when that body exists. It sends no `HEAD` for a condemned row, which carries its token. It can `HEAD` `gc/state` to confirm a shard refusal or a missing seal: a refusal under a `gc/state` that moved is not printed, and the newer snapshot is read instead. It does not fold new owner events, so away from quiescence it can over-report, and its keys need not be a subset of what a later round deletes. Its output must never feed a real delete. Output and failures: [`cas-gc-dryrun`](/antalya/cas/reference/tools#cas-gc-dryrun) |

`SYSTEM CAS DROP POOL MEMBER '<server_root_id>' FROM DISK '<disk>'` — removal of a dead
replica, distinct from ordinary `GC` — is covered on the
[mounts-and-leases page](/antalya/cas/architecture/mounts-and-leases#mount-lifecycle).
`SYSTEM CAS FSCK <disk>` and a `cas-fsck` scan are read-only checks, not part of the `GC` protocol. `cas-fsck --fix legacy-markers` deletes eligible legacy marker objects. See
[checks by `fsck`](#fsck-checks).
