---
description: 'The CAS garbage collector: the order of a round and why it matters, leadership, suppression, deletion intents, exact-token deletes, the commit, the rebuild, round cost, pool statistics and fsck.'
sidebar_label: 'Garbage collection'
sidebar_position: 8
slug: /antalya/cas/architecture/garbage-collection
title: 'CAS Architecture — Garbage Collection'
doc_type: 'reference'
---

# CAS architecture — garbage collection {#garbage-collection}

:::note
This page is for developers who change `Gc/CasGc.cpp`. To run CAS you do not need it: read [how it works](/antalya/cas/how-it-works) or the [overview](/antalya/cas).
:::

## GC model {#gc-model}

`GC` is the only code that deletes a blob body. It works in rounds (`Gc::runRegularRound`). A round reads the new ref log
records, updates the set of references of each blob, and marks a blob without references for deletion. A **later** round
deletes the body, if its own fresh view still shows no reference.

- **References are a set of source edges, not a counter.** Adding the same edge twice changes nothing.
- **Evidence is sealed in round `n` and used from round `n + 1`.** A round never deletes on what only it has seen.
- **`GC` also deletes manifests by reachability.** Two other deleters exist. A writer removes its own staged manifests
  that no precommit names. `SYSTEM CAS DROP POOL MEMBER` sweeps the manifests of a dead member, after it checked their
  owners and the fold (`sweepNamespace`).

[`cas_gc_interval_sec`](/antalya/cas/configuration#disk-settings) is the pause between background rounds, not a limit on
the duration of one.

This page uses the names of the code. The user pages use the terms of the [glossary](/antalya/cas/how-it-works#glossary):

| Code name | User term |
|---|---|
| `CAS` on an object (`gc/state`, the catalog, a mount slot) | conditional write (compare-and-swap) |
| fold | read the new ref log records and update the references |
| life, `incarnation` | one namespace from its creation to its removal; a re-created table is a new life |
| mount, mount slot, server root | mount lease, its object `gc/server-roots/<server id>/mount`, server id |
| body | blob |
| `candidate`, `pending`, `standing` row | condemned blob in each state |
| fence-out | fence |

Terms of this page:

| Term | Meaning |
|---|---|
| run | A sorted file with the source edges and the condemned rows of one shard |
| seal | The object that ends a fold. It lists the runs, and the cursor and the hold of each namespace |
| generation, attempt | The number of the fold, and the lease `seq` of the leader that wrote it |
| adopted, parent | The seal and the generation that `gc/state` names. A new fold builds on them |
| cut | The catalog and the ref logs as one round read them. The round decides only from its cut |
| stop | The key where the walk of one namespace ends in this round |
| terminal record | The last record of a removed namespace |

What `GC` folds is on [manifests and refs](/antalya/cas/architecture/manifests-and-refs). Why its deletes are safe against
a concurrent writer is on [the writer-versus-GC race](/antalya/cas/architecture/blob-protocol#writer-gc-race).

## The round {#the-round}

The phases run in this order (`kFoldingRoundPhases`, `Gc/CasGcPhaseNames.h`). A folding round publishes its result with
exactly one conditional write of `gc/state`, in `CommitRound`.

| # | Phase | Runs on | What it does |
|---|---|---|---|
| 1 | `AcquireLease` | always | Creates, renews, observes or steals the lease in `gc/state`. The only phase of a round that does not lead |
| 2 | `ReconcileNamespaceCatalog` | leader | Erases catalog rows of removals that the adopted seal proves complete. Cancels `Creating` rows whose creator cannot finish |
| 3 | `CheckMountLeases` | leader | Fences every mount whose token has not moved for the threshold |
| 4 | `PlanFold` | leader | Lists `cas/ns/stream/` once, reads the catalog, and decides: fold or defer |
| 5 | `LoadParentRuns` | fold | Remembers the runs that the adopted seal references |
| 6 | `GroupRefObjects` | fold | Groups the listed keys by namespace. No request |
| 7 | `LoadFoldState` | fold | Reads the adopted seal: the base of this fold |
| 8 | `ReadRefChanges` | fold | Reads every new ref log record and the manifests it names |
| 9 | `ListDeletionIntents` | fold, not suppressed | Lists one page of `blob-intents/` to find intents without a row |
| 10 | `ReduceBlobReferences` | fold | Merges the changes per shard. Creates intents and decides every delete |
| 11 | `WriteFoldSeal` | fold | Writes the new seal once |
| 12 | `WritePoolStatistics` | fold | Writes `fold_stats` next to the seal. A failure never fails the round |
| 13 | `DeleteScheduledBlobs` | fold | Deletes bodies, then intents. Writes the outcome logs |
| 14 | `CommitRound` | fold | Prunes old generations, then writes `gc/state` |
| 15 | `ReclaimUnusedGenerations` | after the commit | Deletes a generation that a run left in this round |
| 16 | `DeleteRemovedPartManifests` | after the commit | Deletes the manifests of removed parts |
| 17 | `DeleteOrphanManifests` | after the commit | Deletes the manifests that the orphan sweep nominated |
| 18 | `DeleteRemovedNamespaceObjects` | leader | Deletes objects of removed namespaces, page by page |
| 19 | `DeleteFoldedRefObjects` | after the commit | Deletes ref logs and snapshots that nobody needs |

The number is `phase_number` in `system.cas_gc_log` and `system.cas_gc`. A [rebuild](#rebuild) numbers its own, shorter
list. The metrics of each phase are in [phase metrics](/operations/system-tables/cas_gc_log#phase-metrics).

A deferred round runs `DeleteRemovedNamespaceObjects` right after `PlanFold`, with deletes off, and ends. It writes no
fold artifact and no commit.

**Orders that must not change:**

- **`AcquireLease` before the catalog is read.** A body is deleted because nothing owned the blob when this leader read
  the catalog. An older read proves nothing.
- **`ReconcileNamespaceCatalog` before `PlanFold`.** A removal that the adopted seal proves complete is settled before the
  round takes its catalog cut, and before it can defer.
- **`PlanFold` lists the stream first and reads the catalog after it.** A listed life that the later catalog does not name
  is dead: it gives no work.
- **The stop of every namespace is fixed before any manifest is read.** Otherwise a busy writer keeps the round going.
- **Suppression is computed after the whole intake and before the merge.** Every destructive step comes later and reads
  that one value.
- **Body deletes answer before intent deletes are sent.** The intent must outlive the body.
- **The prune comes before the commit, so it may use only published state.** It spares what the adopted seal references: if
  this commit loses, the winner still needs those runs.
- **Manifests are deleted after the commit.** The commit adopts their minus-one edges. A manifest deleted earlier would be
  missing when a lost round is folded again.
- **`DeleteOrphanManifests` comes before the last two phases.** The commit has moved the sweep cursor past its nominations.
  The last two phases resume by themselves in the next round.

### When a round deletes nothing {#suppression}

A round whose view of the references may be incomplete still folds and commits, but it deletes nothing. The fold computes
one value, once, and every destructive site reads it. So the sites cannot disagree:

```text
suppress_destructive = !anomalies.empty() || !carried_holds.empty() || !frontier_complete
                       || stop_seen || parent_unconfirmed
```

| Term | True when |
|---|---|
| `anomalies` | The round recorded an [anomaly](#gc-anomalies) |
| `carried_holds` | The new seal carries a hold: a position where the fold of one namespace stopped |
| `!frontier_complete` | The walk of a namespace did not reach its stop or a terminal record. Or no namespace exists to prove and the catalog is not empty, for example it has only `Creating` rows. Or the caller did not say which namespaces to prove |
| `stop_seen` | The intake saw a stop request |
| `parent_unconfirmed` | `gc/state` did not show the leased version after the intake: see [the parent check](#parent-check) |

The namespaces to prove are the `Live` and `Removing` rows of the round's catalog cut. An **empty** catalog is a proof by
itself: no namespace can hold a reference.

A suppressed round does not:

- delete a body, an intent, a manifest, a ref object or a generation;
- create the intent of a `candidate` row from an earlier round;
- list `blob-intents/` or plan the orphan-manifest sweep;
- move the cursors of the two sweeps, of the prune or of the namespace janitor.

It still creates the intents of blobs that reach zero or got a new body in this round, and writes, spares and carries
rows. None of this removes a thing that a writer relies on.

**Suppression postpones the work, with one exception.** `ReclaimUnusedGenerations` compares the old seal with the new one.
The fold has already moved the run, so no later round sees the difference, and the generation stays in the bucket.

The manifests of parts whose removal a suppressed round folds stay for the orphan-manifest sweep. No later round finds
them by their removal.

`is_deletion_suppressed` on the `RoundFinish` row and `CASGCFoldsSuppressed` show it. The fold logs one line with the
cause: a WARNING for a cause in the pool, INFO for a stop request alone or a caller that did not name the namespaces.

### Fail-closed checks {#fail-closed-aborts}

An exception before the commit adopts nothing. Deletes that already ran were justified by published state and are safe to
repeat. These checks throw `CORRUPTED_DATA`:

- the adopted seal is missing, or its summary does not cover every shard;
- `gc/state` is absent on a pool with `GC` history, does not decode, or has another `gc_shards` than `_pool_meta`;
- a namespace has a snapshot, no log at or below it, no checkpoint and no cursor: `gc/state` was lost after a cleanup;
- a manifest that a ref log record names does not decode, or a manifest does not match its key;
- a folded transaction reached no shard (`transactions_unapplied`), or the sealed cursors cover more logs than the round
  applied;
- a terminal record belongs to a namespace that the catalog cut does not name;
- a run that the adopted seal references fails its checksum, breaks a row rule or differs from the summary of its shard;
- another body is already at the key of the new seal.

What an operator does about damaged records is on
[`GC` refuses its bookkeeping](/antalya/cas/operations/debugging#gc-bookkeeping-corrupt). A delete marker in a response
throws `CAS_DELETE_MARKER`: the bucket breaks the [versioning rule](/antalya/cas/bucket-requirements#checklist), and a
rebuild does not help.

**`ABORTED` instead of `CORRUPTED_DATA`.** When the seal is missing, or a parent run is missing or wrong, the round
sends a `HEAD` of `gc/state`. Another version or no object means that a newer leader may have pruned what this round
reads. The error is then "gc/state moved during the round": a lost leadership, not damage.

## Leadership {#acquire-lease}

The lease lives inside `gc/state` as `{owner, seq}` (`Gc::acquireOrRenewLease`). `seq` grows with every acquire, renew and
steal, and is the attempt number under which the round writes its artifacts.

**The lease removes double work. It does not give mutual exclusion, and safety does not depend on it.** A leader that lost
the lease may still run:

1. Its commit is conditional on the `gc/state` version of its own `AcquireLease`, so the commit fails.
2. It writes under its own attempt number. No reader sees those objects, and the prune removes them later.
3. Its deletes before the commit rest on published state, so a repeat is safe.
4. Its deletes name an exact token, so they cannot remove a newer body.

| `gc/state` | Result |
|---|---|
| Absent, never seen by this `Gc`, and no key under `gc/gen/` | Create it. The value of `gc_shards` is fixed here |
| Absent otherwise | `CORRUPTED_DATA`: the state was lost, and a fresh one would drop its holds |
| Owned by this `gc_id` | Renew |
| Owner `0`, `seq` `0` | Take it at once. `cas-migrate-pool` creates it so, and no incumbent can be alive |
| Owned by another `gc_id` | Follow, or steal |

A `LIST` of `gc/gen/` that misses a key only creates a fresh state. It never invents a key, so it never refuses a new pool.

**A steal needs two signals that do not move between two looks.** The signals are the lease `{owner, seq}` and the
heartbeat object `gc/hb`, which the leader updates between its writes of `gc/state`. The candidate compares both with what
it recorded on its *previous scheduled* round:

- If one of them moved, the leader is alive. The candidate records the new values and returns `NotLeader`.
- A new process has no record, so it never steals on first sight.
- A pool therefore has no leader for one to two `cas_gc_interval_sec` after its leader stops. A restarted server that
  finds another owner also waits at least one interval.
- The heartbeat gives no authority. It only covers a round that is longer than the interval, so it starts right after
  `AcquireLease` and before the fold.

A manual `SYSTEM CAS GC RUN` never steals. It also does not record what it saw. Otherwise a manual run just before a
scheduled one would count as the first of the two observations, without the interval between them.

## Start of a round {#round-start}

### Finished removals {#reconcile-namespace-catalog}

`ReconcileNamespaceCatalog` erases the `Removing` rows of removed tables from the catalog. The removal is split over two
rounds: a fold writes `cleanup_evidence` into its seal, and a **later** round erases the row.

- A row goes only when the *adopted* seal has the evidence for the same `incarnation`, without a hold.
- When the leader finds an eligible row, it joins the same local queue for `cas/ref_catalog` as DDL writers. At its turn
  it reads the catalog again, checks its lease in `gc/state`, and removes all eligible rows from that version in one
  conditional write. After the write succeeds, it reads the catalog once to check the whole batch and select any further work.
- The lease check holds the queue. While the leader reads `gc/state`, the catalog writes of `CREATE` and `DROP` on the
  same server wait. A check made before the wait could be out of date when the write is sent, so the leader accepts this
  cost. A waiting writer has one `cas_request_window_ms` for its place in the queue, counted from the moment it joins. The
  catalog read, the `gc/state` read and the catalog write of the leader each have a window of their own. With a slow store
  a waiting writer can therefore fail first, with `NETWORK_ERROR` and the message
  `gave up at the policy deadline after zero attempt(s)`. The write that waited was not sent.
- The leader waits in the same queue and has the same limit. If its turn does not come within one
  `cas_request_window_ms`, the round fails with the same error before `CheckMountLeases` and the fold. This attempt sent
  nothing. The rows stay in the catalog, and the next round tries again.
- If the lease check fails, the leader stops issuing catalog writes. A batch already sent can still commit against the
  catalog version it read. The leader checks its lease again before reporting the drain complete.
- On a retryable conflict the leader releases its place in the queue before any backoff, then rejoins and selects the
  batch again from the fresh catalog. A write that lands during the pause cannot refuse the next attempt. The pauses are
  those of [any lost race](/antalya/cas/architecture/backend#retries). If the batch still needs a retry after 100
  attempts, the round fails with `NETWORK_ERROR`.
- It also cancels a `Creating` row whose [creator cannot finish](/antalya/cas/architecture/namespaces#creation).
- Before the first fold of a pool there is no seal, and the phase does nothing.

The objects of the removed table go later, in [`DeleteRemovedNamespaceObjects`](#delete-removed-namespace-objects).

### Dead mounts {#check-mount-leases}

`CheckMountLeases` fences a server that stopped renewing its mount lease. It lists `gc/server-roots/` and reads every
slot. It fences with a conditional write (`gc_fenced = true`, `seq + 1`).

- **Only the leader's own clock counts.** The token must stay unchanged for the
  [observation threshold](/antalya/cas/architecture/mounts-and-leases#observation). `expires_at_ms` comes from another
  host's clock and is never trusted.
- The first observation of a mount is always "live".
- A conflict means that the server is alive, or changed: the slot is read and classified again.
- A fence stays valid when this leader loses the lease later.
- No delete waits for this phase, and `PlanFold` takes nothing from it.

### Fold or defer {#plan-fold}

`PlanFold` builds one plan: a row per `Live` or `Removing` life, with its cursor and its greatest listed log. A row is
*changed* when that log is above the cursor. The round folds when one of these holds (`shouldDeferRound`):

- a shard has a `pending` or `standing` row, or a `candidate` from an earlier round;
- at least `gc_fold_threshold` rows are changed (1 by default);
- `gc_fold_max_defer_rounds` rounds in a row were deferred (8 by default). The count is in the memory of the `Gc` instance.

Otherwise it defers, because a fold of an idle pool only rewrites the same state. A seal that is missing, does not decode
or does not cover every shard never defers: the round must fail on it, not hide it.

`gc_fold_threshold`, `gc_fold_max_defer_rounds`, `gc_frontier_probe_budget` and `gc_stuck_removal_rounds` are fields of
`PoolConfig`, not disk settings.

The phase also decides whether the [orphan-manifest sweep](#orphan-sweep-schedule) takes a page in this round, and counts
removals without `cleanup_evidence` for `gc_stuck_removal_rounds` rounds (10 by default) in `CASGCStuckRemovals`. The count
changes no decision.

## Parent state {#parent-state}

"Parent" is the adopted state that the new one builds on. `LoadParentRuns`, `GroupRefObjects` and `LoadFoldState` prepare
it.

- **The runs of the parent seal are remembered before the fold changes the state in memory.** The seal can reference a run
  in an older generation, and the new fold may replace that run. `CommitRound` needs the old list to spare those
  generations. `ReclaimUnusedGenerations` needs it to find the ones that became free.
- The new seal is `snap_generation + 1`, under the attempt `lease.seq`. Reads of the parent use `snap_attempt`.
- **The catalog decides which namespaces exist.** The `LIST` is only a hint about each of them.
- A key under the stream prefix that does not parse belongs to no namespace. It stops the whole ref walk: no cursor moves,
  the round records `ref_folding_aborted` and is suppressed. It does not throw, because `GC` is the only code that could
  remove the key, and every later round would fail on it.

## Ref intake {#read-ref-changes}

`ReadRefChanges` reads every new ref log record and one manifest per folded owner edge. It is usually the most expensive
phase.

**The walk reads exact keys, never the listing.** It starts after the cursor, or at `{life_epoch, 1}` in a new namespace,
and each record names the next key. A record that a `LIST` left out is still found. The listing helps in two ways: planning
starts its probes there, and a listed key above an absent one proves that a record was lost.

**The stop is fixed before any manifest is read** (`planRefStops`). Without it, a writer that appends as fast as `GC` reads
would keep the round going.

1. Read the first key. If it is absent, it is the stop: the namespace is quiet.
2. Read the greatest listed key of that epoch.
3. Probe above it in doubling steps until a key is absent, then bisect.
4. The stop is the absent key right after the last present one. A record that lands there later belongs to the next round.
5. At a seal, continue in the epoch it names, up to 64 times.

A terminal record, a malformed record or the 64 seals leave the namespace without a stop. Planning keeps up to 64 MiB of
the bodies it read, so the walk does not read them again.

**A namespace is proven when its walk reaches the stop or a terminal record.** Any other exit leaves it unproven, and the
round is [suppressed](#suppression). A quiet table costs two `GET`s here: its `_ckpt` and one absent probe. The absent probe
*is* the proof. A key that planning saw present, or one below it in the same epoch, must have a record: if the walk reads
it absent, the namespace is held.

**A record is applied completely or not at all.** The cursor moves over a record only after all its manifests are folded. A
failure of one namespace holds only that namespace, and the others go on.

**The time slice is 30 minutes** (`kRefIntakeBudgetMs`), planning included.

- Pass 1 gives every namespace one window of reads. The slice never cuts it, so every quiet namespace is proven, unless
  the round was asked to stop.
- Pass 2 continues the others, from a start that rotates with the round number. It starts no read after the slice.
- A namespace that is cut keeps the cursor it reached. The round folds and commits, but deletes nothing. The next round
  goes on from there.
- Pass 1 can be longer than the slice on a large backlog. A client's `receive_timeout` can then end a manual
  [`SYSTEM CAS GC RUN`](/antalya/cas/reference/statements#sql-gc-run) while the round goes on.

**A stop request** (`SYSTEM CAS GC STOP`, `SYSTEM CAS FORGET`) is seen before each planning probe and before each record.
What is not finished stays unproven.

- The intake polls once more at its end. A stop seen there suppresses the round, even when every namespace is proven.
- After that poll the round finishes, deletes included.
- Before the intake, a stop ends the round as `Cancelled` at the next step.
- It does not interrupt a request already sent, the checkpoint reads at the start of the intake, or a manual round:
  `STOP` waits for a manual round.

**Reads are hinted ahead, decisions are not.** A [bounded pool](#round-budgets) fetches checkpoints, walk positions and
manifests early. The walk takes each answer where the inline read would be, in the same order. So every decision stays on
the round thread, and does not depend on which request answers first. A hint that nobody takes is a wasted request: see
`CASGCReadAheadHits`, `CASGCReadAheadMisses` and `CASGCReadAheadWasted` in [events](/antalya/metrics-and-events).

Each folding round logs `CAS GC ref intake planned` after planning, and in pass 2 at most one
`CAS GC ref intake progress` line per minute.

## Intents and reduce {#reduce-blob-references}

`ReduceBlobReferences` merges the previous run of each shard with the new edges, and decides what happens to each blob.
The rules are pure functions in `Gc/CasIntentRules.h`; the outcome of each is in
[condemnation and deletion](#condemn-delete).

A round that is not suppressed first runs `ListDeletionIntents`: one page of `blob-intents/`, listed after the reference
cut. A listed key only nominates a blob; see [orphan intents](#orphan-intents). `ReduceBlobReferences` also plans one
page of the [orphan-manifest sweep](/antalya/cas/architecture/manifests-and-refs#orphan-sweep) when the schedule asks
for it.

**A shard without work is a pure carry.** The new seal copies the run references of the parent, and nothing is read or
written. A shard has work when it has a new edge, a retired orphan edge or a condemned row. With one shard, any folded
record is work. In some rounds a nominated intent is work too: see [orphan intents](#orphan-intents).

**A row is written only after its own requests answered.** A blob that reached zero needs a `HEAD` and an intent create.
Both run as one job on the I/O pool. The row can say `pending` only if the create was confirmed. Three limits apply:

| Limit | Value | Why |
|---|---|---|
| Requests in flight | `cas_gc_io_concurrency` | The threads of the pool, shared with the read-ahead. The round thread adds the stream of the previous run and one inline request |
| Jobs whose answer is not taken | `4 × cas_gc_io_concurrency` | Answers are taken in send order. A window equal to the pool would leave threads idle behind one slow request |
| Run records held behind an answer | 16 384 per shard | Memory |

With `cas_gc_io_concurrency = 1` each job runs on the round thread, and the next one starts after its answer.

**A failed request fails the round before its commit**, and every row keeps its state. That is a failed `HEAD`, a refused
create (access denied, a read-only store) or a lost fence. Jobs that have not started send nothing. A create that gets
**no answer** in its window does not fail the round: the blob stays a `candidate`.

A removal edge that matches no source edge changes nothing, because references are a set. `CASGCUnmatchedRemoveDeltas`
counts them. A steady rate means that removals arrive without their additions.

### The parent check {#parent-check}

After the intake, a round with a `pending` or `standing` row in its parent sends one `HEAD` of `gc/state`. It must show the
version that the round leased.

**Why:** a newer leader may have cleaned ref logs that this round then read as absent. The round would see a false zero,
and a `pending` row on a false zero is a delete of a live body. Ref logs are cleaned only after a commit, so an unchanged
`gc/state` proves that no newer leader did it.

Another version, no object or no answer (`NETWORK_ERROR`) suppresses the round; any other error fails it. The check is
skipped when the intake already suppressed the round. `is_parent_unconfirmed` on the `ReduceBlobReferences` row and a
WARNING show it.

## Fold seal and statistics {#write-fold-seal}

`WriteFoldSeal` writes the seal once, under the attempt of this leader. The seal is deterministic. If the same bytes are
already there, this leader wrote them before, and they are adopted. Other bytes are `CORRUPTED_DATA`. The seal means that
the fold is complete; only `CommitRound` makes it current.

`WritePoolStatistics` writes `gc/gen/<generation>/attempt/<attempt>/fold_stats.zst` next to it. A failure of a
statistics step is logged, and the figures become unknown. It ends the round only for a killed query, a stopped rebuild
or the shutdown of the disk. See [pool statistics](#pool-statistics).

## Body deletes {#delete-scheduled-blobs}

`DeleteScheduledBlobs` is the only place that deletes blob bodies. It runs before the commit, because it acts only on rows
that an earlier round committed as `pending`.

**A body is deleted only when all of this is true:**

- an earlier commit made the row `pending`, so its intent was confirmed before;
- this round's cut shows no reference, and the round folded no record of the blob;
- a `HEAD` sent after the cut, in `ReduceBlobReferences`, showed the token of the row;
- the round is not suppressed.

**The delete names the exact token of that `HEAD`.** So a leader that lost the lease cannot remove a newer body, and a body
that a writer published again survives. Three answers settle a row: `Removed`, `Gone` (nothing at the key) and `Mismatch`
(another body). Each shows that the old body is not there any more.

Then the phase deletes the intents that the fold selected, and writes one outcome log per shard. The delete of an intent
never shares a job with the delete of its body.

**A delete without a usable answer fails the round before its commit.** The rows keep their state, and the next round
reads them again. So a credential without `DELETE` on `blob-intents/` fails every round that must delete an intent.

### Batch requests {#conditional-batch-delete}

Per shard, up to `cas_gc_io_concurrency` workers take keys from one queue. On S3, a request with several keys is one
`DeleteObjects` with an `ETag` per key; a request with one key is a conditional `DeleteObject`. `GC` sends batches only
when the [mount probe](/antalya/cas/architecture/backend#probe-batch-delete) passed. The result holds until the next mount.
On Google Cloud Storage every body is a request of its own with `x-goog-if-generation-match`, because the XML
`DeleteObjects` has no condition per object.

**A request with several keys is sent once, by a client without retries.** The store may already have run a request whose
reply was lost. What then happens to its keys:

| The request got | Keys |
|---|---|
| No reply | All go back to the queue, in requests of at most half the size |
| A complete reply with retryable errors on some keys | Only these keys go back, with their original `ETag` |
| A reply that omits, repeats or adds a key | **It counts as a lost reply** (`S3_ERROR`). All go back |
| A failure that a resend cannot fix: access denied, credentials, `NotImplemented`, `LIMIT_EXCEEDED`, a local error | Final for these keys. The other requests go on |
| A delete marker, a killed query, the shutdown of the disk or a `LOGICAL_ERROR` | Final. No new request is sent |

A request with one key is retried within `cas_request_window_ms`. After that its row fails, and so does the round.

**Only the S3 error `NoSuchKey` means `Gone`.** `NoSuchBucket` is a `404` too
([S3 error codes](https://docs.aws.amazon.com/AmazonS3/latest/developerguide/ErrorResponses.html#ErrorCodeList)). If every
`404` meant `Gone`, a request to a wrong bucket would leave the body in place, while a later round removes its intent and
its row. A `404` without an S3 error code is retried with the same `ETag`.

**A delete marker fails the round with `CAS_DELETE_MARKER`**, also when only one key of a batch reports it. With versioning
on, the store keeps the old version. With versioning suspended, it can write a marker and remove the version `null` in one
operation.

The round waits for every worker, records the answered rows, and only then fails. A delete marker is reported before a
`LOGICAL_ERROR`, and that before any other failure. For the failed requests the log has one warning per shard with the
first key and the counts.

`GC` reads the disk setting `objects_chunk_size_to_delete` again for each shard. A lower value fails a request that was
already prepared with `LIMIT_EXCEEDED`, and the next round uses it.

### Blob-delete request size {#gc-blob-delete-request-size}

The request size adapts to the store. A slow, partly failed or throttled answer lowers it and sets a ceiling that holds for
a while; each further bad answer holds longer, up to a limit. With enough workers and keys, `GC` tries a larger size and
one key beside the current size, and moves only on a clear win per key. A failure that a retry would repeat is not a bad
answer. A `Gc` instance keeps the size between rounds.

- `cas_gc_blob_delete_max_keys_in_flight` is a target for one wave, not a hard cap: each worker gets at least one key.
- The trial figures are fitted to AWS S3 and RustFS. Another store may keep a size that is not its best.

The rules and figures are at `AdaptiveDeleteChunkSize` in `Gc/CasGcAdaptiveDeleteChunkSize.h`. The settings are in
[blob-delete size](/antalya/cas/configuration#gc-blob-delete-request-size).

### Outcome logs {#outcome-logs}

An outcome log is an audit record of the deletes and spares of one shard. `cas_gc_round_outcome_entry_budget` caps its rows
in a round, and `kDefaultMaxOutcomeLogBytes` the size of one log. At a cap only audit rows are dropped, with a warning for
the size; the deletes go on.

## The commit and after it {#commit-round}

`CommitRound` first prunes old generations, then writes `gc/state` once, conditional on the version from `AcquireLease`.

**The prune** keeps the last `cas_gc_snapshot_generations_to_keep` generations. It deletes everything under the prefix of an
older one, objects of leaders that lost included. It is limited to 64 generations and
`cas_gc_round_prefix_wholesale_budget` objects per round.

- It spares a generation that the adopted seal or the new seal references. Its cursor `snap_pruned_through` moves past it.
- The cursor does not move past a generation that the budget cut. The next round goes on there.

**A failed commit:** a conflict is `ABORTED` ("gc/state moved during the round"), and nothing was written. After a store
failure or a timeout the write may still land. The round then fails without a `gc_generation`, and the next round reads
the state again.

### Failures after the commit {#post-commit-failures}

**An exception in a later phase does not undo the round.** `system.cas_gc_log` then shows `Failed` or `Cancelled`, with
`gc_generation` set: read it as "committed round, failed tail". A killed manual query gives the same `Cancelled`.

| Phase that did not finish | What picks up the rest |
|---|---|
| `ReclaimUnusedGenerations` | **Nothing.** The rest stays in the bucket |
| `DeleteRemovedPartManifests` | The orphan-manifest sweep |
| `DeleteOrphanManifests` | The sweep, when its cursor comes round to the same keys again |
| `DeleteRemovedNamespaceObjects` | The same phase of a later round, page by page |
| `DeleteFoldedRefObjects` | The same phase of a later round, with a new plan |

- A killed query does not skip the first two phases, because nothing repeats their work.
- `DeleteRemovedNamespaceObjects` logs its failures and the round goes on, unless its query was killed. An
  exception in another phase also skips the phases after it.

### Unused generations {#reclaim-unused-generations}

The prune passed a generation that a seal still referenced. In the round where the last run leaves it,
`ReclaimUnusedGenerations` deletes the whole prefix. It acts when the old seal references the generation, the new one does
not, and the prune cursor is past it.

This is a one-time event. Suppression, a crash or an exhausted
`cas_gc_round_handoff_prefix_wholesale_budget` leaves the rest for good. So this budget is separate from the prune, and its
default is `0`, no limit.

### Manifests of removed parts {#delete-removed-part-manifests}

`DeleteRemovedPartManifests` deletes the manifests whose minus-one edge the commit adopted. The keys are write-once, so a
batch needs no token per key. On Google Cloud Storage it sends one request per key.

**The phase has no budget, on purpose.** The commit moved the cursor past the removal record, so no later round finds these
manifests again. A cap would leave the rest to the slow orphan sweep.

### Orphan manifests {#delete-orphan-manifests}

`DeleteOrphanManifests` deletes the manifests that the sweep nominated in `ReduceBlobReferences`. The
[rules](/antalya/cas/architecture/manifests-and-refs#orphan-sweep) are checked there. The commit has adopted the removal of
their source edges together with the new cursor, so no edge points to a deleted manifest.

It sends a `HEAD` per manifest and deletes it only with the nominated token. Another token fails the round with
`CORRUPTED_DATA`: a manifest never changes, so this is damage.

### Objects of removed namespaces {#delete-removed-namespace-objects}

The namespace janitor lists `cas/ns/` in pages of at most 999 keys. It deletes the objects of each life that a **fresh**
catalog does not name.

- It takes the next page as long as pages find something to delete, for up to 20 s. A pool without such objects costs one
  page per round.
- It reads `gc/state` once per page. A lost lease ends the phase, and the cursor stays.
- The key of each object contains the `incarnation`. So the objects of an old life cannot be mistaken for those of a new
  table with the same name. A missed key only leaks storage.
- A failed delete is logged and counted in `CASGCNamespaceCleanupLeaks`, and the cursor moves on.
- With deletes off it lists one page and the cursor stays.

### Ref logs and snapshots {#delete-folded-ref-objects}

`DeleteFoldedRefObjects` cleans the ref objects of **live** namespaces.

- A log goes only when the durable cursor covers it and it is older than the snapshot that the checkpoint names. The seal
  record that this snapshot names as its predecessor also stays. A snapshot goes only when it is older than the named one.
- The phase first checks that the named snapshot and its logs can be read. If not, it skips the namespace: recovery needs
  them.
- **Before every chunk of keys it reads the catalog, then `gc/state`.** A changed row skips the namespace. A lost lease,
  an absent `gc/state`, a failed read or an ambiguous catalog stops the phase. None of them fails the round.
- `cas_gc_round_ref_cleanup_budget` caps the objects per round. The next round plans the rest again.

## GC anomalies {#gc-anomalies}

A problem with one namespace does not fail the round. The round records an *anomaly* and usually a *hold*. Both
[suppress](#suppression) every delete in the pool.

**A hold** is a position in the ref log where the fold of a namespace stopped. It is kept in the seal. Each round tries the
position again. A hold ends only when a walk folds through its position. An absent key never ends it: a store that hides a
record looks the same.

| Hold | Meaning |
|---|---|
| `gap_below_witness` | A record is absent, but something of the same epoch proves that it existed: a listed log, a record that planning saw, an older hold, or the checkpoint |
| `unconsumed_seal_crossing` | The chain ends below records of a later epoch, or the record after the cursor cannot be proved |
| `body_undecodable` | A record exists but does not decode, or does not link to the one before it |
| `manifest_body_missing` | A manifest that a record names is absent |
| `checkpoint_undecodable` | The `_ckpt` is absent, does not decode, or has no `life_epoch`. Nothing of the namespace is folded |
| `witness_disappeared` | No round creates it. A round only carries it from an existing seal |

Every held round writes a `NamespaceFoldHold` row to [`system.cas_log`](/operations/system-tables/cas_log). Its `reason`
is `RefLogGap`, `RefLogSealUnconsumed`, `RefLogInvalid`, `CheckpointInvalid` or `RefLogWitnessLost`. For a missing manifest
it is `ReleasedManifestMissing`, `PrecommitManifestPending` or `ManifestMissing` in a round that reads the record, and
`HeldManifestMissing` when a round only carries the hold.

**When a `PrecommitManifestPending` hold ends.** The manifest of an unfinished part was written and then lost. The hold
ends when the manifest can be read again, or when the watermark in the mount lease of the writing server passes this
build: the write has ended. `SYSTEM CAS DROP POOL MEMBER` ends it too, but it drops every table of that member: see
[the checks before a removal](/antalya/cas/operations/servers#remove-checks).

**Signals of one round.** They suppress the round and are not kept:

| Signal | Meaning |
|---|---|
| `ref_folding_aborted` | A key under the stream prefix does not parse. No cursor moves |
| `CheckpointUnusable` | As `checkpoint_undecodable`, but also for a namespace without a cursor, which has no position to hold |
| `IntakeSliceCut` | The time slice or a stop request ended the intake before the walk reached its stop |
| `DiscoveryIncomplete` | The walk came to a key that planning had not seen, for example after 64 seals. The records before it count |
| `frontier_unprobed_budget` | `gc_frontier_probe_budget` ran out. It has no limit by default |
| A stop request | Seen before the end of the intake |

The number of anomalies is in the `RoundFinish` row. The line `destructive work SUPPRESSED` counts the unproven namespaces
by cause.

## `gc/state` and the fold seal {#gc-state}

`gc/state` has the round number, `gc_shards`, the adopted generation and attempt, the prune cursor, the cursors of both
sweeps, the completion time of the manifest sweep, and the lease. In a round only two steps write it: `AcquireLease` and
`CommitRound`.

**The fold seal is the record of what was folded.** It has a row per life (cursor, hold, cleanup evidence), the references
to the runs, and a summary of the condemned rows per shard.

- **The seal is the only list of runs.** A pure carry keeps a run in the generation where it was written. So never build
  the key of a run: take it from the seal.
- The condemned rows are part of the runs, at `source_id = 0`.
- The seal is deterministic: see [deterministic artifacts](/antalya/cas/architecture/blob-protocol#deterministic-artifacts).

### Orphan-manifest sweep schedule {#orphan-sweep-schedule}

The sweep walks `cas/manifests/` in pages, one page per folding round (`Gc/CasOrphanManifestSweepSchedule.cpp`). The cursor
and the completion time in `gc/state` only pace it. **They give no right to delete.**

- With a cursor, the next fold takes the next page. At the end of the key space the round records the completion time. The
  next traversal starts `cas_orphan_manifest_sweep_interval_sec` later.
- A time that is missing, or lies more than one interval in the future, starts a traversal at once.
- An idle pool defers, so it takes a page only once per `gc_fold_max_defer_rounds + 1` rounds.
- The page counts only when the round commits. Suppression or a lost commit keeps the old cursor.
- A [rebuild](#rebuild) resets both values.

A manifest can stay much longer than the interval. When the sweep passes a manifest whose writer is still active, and that
writer dies before its precommit, the manifest waits for the next traversal.

## Finding orphans {#finding-orphans}

A blob is a candidate when its set of source edges becomes empty **and** the round touched it. One `HEAD` then reads the
token that a later delete will name. A blob that the round only carries costs no request.

**A `404` on a manifest is recorded, and the round goes on.** The missing manifest holds one namespace, or is skipped when
its unfinished part is provably dead. If a `404` threw, one lost object would stop `GC` for the whole pool. A manifest that
is present but wrong is `CORRUPTED_DATA`, and the round fails. A missing object is also fine in the prune and in the
deletes after the commit.

## Condemnation and deletion {#condemn-delete}

`GC` needs at least three rounds to reclaim a blob, and each round decides from its own fresh cut. A blob that reaches zero
in round `n` gets its intent in round `n`, loses its body in round `n + 1` at the earliest, and loses the intent in round
`n + 2` at the earliest. A reference that is folded in between spares it.

| Row | The cut shows | `GC` sends | The row afterwards |
|---|---|---|---|
| none | The blob reached zero | `HEAD`, then the intent `PUT` with `If-None-Match` | `pending(t)` if the create was confirmed, else `candidate(t)` |
| `candidate(t)` | Zero | The intent `PUT` again | `pending(t)`, or still `candidate(t)` |
| `pending(t)` | Zero, and the round did **not** touch the blob | `HEAD`; if it shows `t`, `DELETE` of the body | `standing(t)` |
| `pending(t)` | Zero, but the round touched the blob | `HEAD` | Unchanged if it shows `t`; `standing(t)` if the body is absent |
| `standing(t)` | Zero, in a cut after the commit of `standing` | `DELETE` of the intent | Dropped |
| any | Zero, and the `HEAD` shows another token `u` | Intent `PUT` for `u`, intent `DELETE` for `t` | `pending(u)` or `candidate(u)` |
| `candidate(t)` | A reference | Nothing | Dropped. An intent stays |
| `pending(t)`, `standing(t)` | A reference | `HEAD`; if it shows another token, `DELETE` of the intent for `t` | Dropped. Otherwise the intent stays |

A round *touches* a blob when it folds a record of it or retires an orphan edge of it. The proof against a concurrent
writer is on [the writer-versus-GC race](/antalya/cas/architecture/blob-protocol#writer-gc-race).

**A body is deleted only on an untouched zero.** When the round folded any record of the blob, the row waits, even if the
additions and removals give zero. The reason is a copy of a part into another table, which adds a reference without reading
the body:

1. `GC` reads the target table before the copy lands there.
2. `GC` reads the source table after the source part was dropped.
3. The cut shows zero, but a committed part uses the blob.

A round that folded no record of the blob cannot be in this case. A blob that is added and dropped in every round keeps its
body as long as that goes on.

**The intent outlives the body, and an absent body never removes the intent.** A writer may have seen the body before the
delete and not have read the intent yet. Without the intent, it would adopt a body that is gone. The intent goes only after
a later cut still shows zero, or after a `HEAD` shows another token: a token never comes back, so `t` is gone for good.

**A create is confirmed** when the store answered success, or when the intent already has exactly the bytes that `GC` would
write, for example from a leader that died. No answer, or other bytes, leaves a `candidate` for a later round
(`CASGCIntentCreatesUnconfirmed`). A `candidate` whose `HEAD` shows no body is dropped: there is nothing to protect.

**Both budgets rotate.** `cas_gc_round_intent_create_budget` caps the creates, and `cas_gc_round_redelete_budget` the
`HEAD`s before a body delete. When a round uses a whole budget, the next round starts after the last row that took a slot.
So rows that never succeed cannot block the rows behind them: with a cap `B`, `N` candidates and one leader, each gets a
create within `ceil(N / B) + 1` committed rounds. The position is in memory; a new leader starts from the first row. A
blob over the create budget becomes a `candidate`.

**A token that names no version** ([token identity](/antalya/cas/architecture/blob-protocol#token-identity)) gets no intent
and no row. `GC` never deletes such a body, and counts it in `CASGCIntentTokenRejected`. An existing row waits, unchanged,
while its blob is at zero and the body shows such a token.

### Orphan intents {#orphan-intents}

An intent can exist without a row: a leader died before its commit, a referenced blob dropped its row and kept the intent,
or a rebuild cleared the rows. Every round that is not suppressed lists one page of `blob-intents/`
(`cas_intent_sweep_list_budget_keys` keys) and can give these blobs a row again.

- An intent is adopted only when its blob has no row and the cut shows zero. A referenced blob is skipped.
- The round sends one `HEAD`. When the body has the token of the intent, the row is `candidate(t)`, and the usual rounds
  follow. When the body is absent or has another token, the row is `standing(t)`, and the next round deletes the intent.
- **The round that adopts an intent deletes neither that intent nor its blob.** Other blobs follow the usual rules.
- A page takes only the first intent of each blob. The next one waits for a later visit.

**A listed intent alone does not make a shard merge.** Otherwise an idle pool with one old intent would rewrite a run in
every round. The nominations wait for a merge that the shard needs anyway, or for a round whose number is a multiple of
`gc_fold_max_defer_rounds + 1`. Until then the cursor stays on the page. So a full pass over many intents can take long, for
example after a rebuild, which resets the cursor.

### A body `GC` cannot decode {#undecodable-body}

A body that is shorter than the blob header of the pool cannot be a blob. One such object must not stop every round, so
`GC` takes no decision on it:

- without a row, it creates none;
- with a row, it keeps the row unchanged and deletes nothing. When the blob is referenced again, the row is dropped as
  always, and the intent stays;
- under an orphan intent, it adopts nothing.

**`GC` never reclaims such an object.** It stays until an operator removes it. It is counted in `CASGCUndecodableBlobBody`,
logged as an error with the first key and the count, and written to `system.cas_log` as `BlobHeaderValidate` with `status`
`Failed`.

## Sharding {#sharding}

`cas_gc_shards` is fixed when the pool is created. A blob belongs to the shard given by the high 64 bits of its digest, read
as big-endian.

**Shards split the reduce, never the checks.** The lease, the intake, suppression, the fences and the commit are for the
whole pool: a change in one namespace can protect a blob of any shard. One round thread reduces the shards one after
another, and the check that every folded transaction was applied relies on that.

The summary in the seal covers every shard. A missing entry is `CORRUPTED_DATA`, never zero.

## Rebuild {#rebuild}

A rebuild replaces the reference accounting with a new count from the ref logs, the snapshots and the manifests they name
(`Gc::runRebuildRound`). How to run it, `FORCE`, the refusals and the errors are on
[`SYSTEM CAS GC REBUILD`](/antalya/cas/reference/statements#sql-gc-rebuild).

Its phases are `AcquireLease`, `ReconcileNamespaceCatalog`, `ReplayOwners`, `CheckMountLeases`, `WriteFoldSeal`,
`WritePoolStatistics` and `CommitRound` (`kRebuildRoundPhases`). Their `phase_number` is the position in this list.

**It deletes no blob and no manifest, and it condemns nothing.** A part that is added after its table was read looks like
garbage to the rebuild. So it cannot tell which unreferenced body is safe to delete. It erases the catalog
rows of finished removals only when `gc/state` names an adopted seal.

**The lease.** On a readable `gc/state` the lease holder runs it, and renews the lease before each write of a run. When
`gc/state` does not decode, or is absent on a pool with history, no lease exists. The rebuild then writes `gc/state` once,
at its commit, conditional on what it read. Two servers that do this at once write the same generation, and the slower one
can fail with `CORRUPTED_DATA`.

**Where a table is counted:**

| Table | Counted at | Its cursor |
|---|---|---|
| Has a position in the adopted seal, no hold | That position: the parts at the end of the chain, minus the changes after the position | Stays. The next round folds these changes as usual |
| Created after that seal | Nothing is counted | None. The next round folds it from its first record |
| Any other case, see below | The end of its chain | Moves to the end |

The end of the chain is used when:

- `gc/state` is lost or names no seal;
- the last round held the table;
- a record after the position does not decode, or these records do not lead to the end that the replay found;
- the manifest of a part removed after the position does not decode, or is absent and the part was committed. The next
  round could not release that part.

**This has a cost: a part removed between the old position and the end is never released**, because no round reads its removal
again. For each table with a known position the log has a WARNING with the reason:
``CAS GC rebuild: namespace '<ns>' is rebuilt at the end of its ref chain``.

- The end of each chain is fixed first, as in the [intake](#read-ref-changes), so a busy writer does not keep the replay
  going. But the number of seals has no limit here: only a stop or a shutdown ends the planning.
- **The rebuild needs the end of every chain**, also for a table that keeps its position: the owners at the position are
  computed back from the owners at the end. It reads the manifest of every committed part at the end, and of every
  unfinished part that it counts. A missing one means lost data, and the rebuild refuses: a new count would hide the loss.
- A failed read, an object in a newer format, or a `_ckpt` that is absent or does not decode fails the rebuild. It does
  not move a table to the end of its chain.

**The new state:**

- Holds that lie past the end of the replay stay. The others are resolved, because the parts after them were counted.
  When `gc/state` is lost or names no seal, and the listing shows none, the rebuild carries no hold (`PROCEEDING AS NEVER-SEALED`): an
  incomplete listing then leaves live blobs without protection.
- There are no condemned rows. The intents stay, and both sweep cursors start again.
- `snap_pruned_through` goes back below the oldest generation that holds a run of the replaced seal. So the prune
  removes the old runs.

**What it does not reclaim:**

- A body that no reference names, except when its intent is still there: the sweep adopts that one again. `cas-fsck` counts
  the others in `blobs_unaccounted`. A blob of `blobs_with_stale_references` is one of these: the rebuild drops its stale edge.
- The parts removed before the end of the chain, as above: their blobs and manifests, counted in `blobs_unaccounted` and
  `manifests_unreferenced`. The orphan sweep deletes such a manifest only when its build is below the watermark in the
  mount lease of its writer. A missing lease keeps it.
- The blob of a `candidate` row: the row is gone, and no intent leads to the blob. **Before a planned rebuild,
  [wait until no candidate is left](/antalya/cas/operations/monitoring#pool-statistics-unknown-sums).**

**The figures.** The rebuild recounts the eight sums of the [pool statistics](#pool-statistics). It compares them with the
adopted seal when both end at the same ref logs (`Gc::reportRebuildSumsDrift`). A difference is a WARNING: the running sum
had drifted, and the rebuild corrected it.

## What a round costs {#round-cost}

A **folding** round without conflicts:

| Operation | Count |
|---|---|
| Lease, by result | `Acquire` and `Renew`: 1 `GET` and 1 `CAS` of `gc/state`. `Follower`: 1 `GET` of `gc/state` and 1 of `gc/hb`. `Steal`: the same 2 `GET`s and 1 `CAS`. An absent `gc/state` adds a one-key `LIST` |
| `LIST cas/ns/stream/` | 1 full enumeration |
| `LIST gc/server-roots/` | 1, plus 1 `GET` per mount and 1 `PUT` per fence |
| `GET` of the adopted seal | 6: 1 in `ReconcileNamespaceCatalog`, 2 in `PlanFold`, 1 in `LoadParentRuns`, 2 in `LoadFoldState`. The planning of the orphan sweep adds 1 |
| `cas/ref_catalog` | With an adopted seal, `ReconcileNamespaceCatalog` uses 1 initial `GET`. Each batch of confirmed removals adds 1 fresh `GET` in the queue, 1 `CAS` and 1 verification `GET` (3 `GET`s and 1 `CAS` in total for a single batch). `PlanFold` reads the catalog once. The sweep planning, the janitor and `DeleteFoldedRefObjects` read it too |
| `GET` of `gc/state` for the lease checks | With an adopted seal, `ReconcileNamespaceCatalog` sends 2, plus 1 for each batch of confirmed removals |
| `GET` of ref logs | 1 per new record and 1 absent probe per namespace, plus 1 `_ckpt` per namespace |
| `GET` for the check of a checkpoint snapshot | 2 or 3 per namespace that has one, in `DeleteFoldedRefObjects`: the snapshot, its log and, when that log names one, the seal of the previous epoch |
| `GET` of manifests | 1 per folded owner edge. No cache within a round |
| `PUT` of runs | 1 per shard that is not a pure carry, plus 1 seal and 1 `fold_stats` |
| `HEAD` of blobs | 1 per blob that reached zero, per touched row at zero, per `pending` row that may lose its body, per adopted orphan, and per `pending` or `standing` row of a blob referenced again. A suppressed round sends only the first two |
| Intent `PUT` | 1 per condemned blob, per `candidate` retried and per change of token, up to `cas_gc_round_intent_create_budget`. Plus 1 `GET` when the intent exists |
| Body `DELETE` | 1 request per group of keys of the current [request size](#gc-blob-delete-request-size) |
| Intent `DELETE` | Batches of up to `cas_gc_bulk_delete_chunk_keys` keys |
| `LIST blob-intents/` | 1 page |
| `HEAD gc/state` | 1 for the [parent check](#parent-check) |
| Commit `CAS gc/state` | 1 |
| Namespace janitor, per page | 1 `LIST`, 3 `GET`s (cursor, catalog, `gc/state`), the deletes, and 1 `CAS` of the cursor |

- A `LIST` counts as one here and sends one request per 999 keys. A store whose `LIST` returns no token adds one `HEAD` per
  key before an exact-token delete.
- The stop of a namespace costs one absent probe when it is quiet, and up to about `2 × (1 + log2(m + 1))` requests when it
  is `m` records past the listed tail. After a change of leader, finding the record after the cursor can add `GET`s.
- The heartbeat adds 1 `GET` and 1 `CAS` of `gc/hb` per pulse.

**An idle folding round costs 2 `GET`s per table** (its `_ckpt` and one absent probe), 2 or 3 more for a table with a
checkpoint snapshot when destruction is not suppressed (`DeleteFoldedRefObjects`), and a fixed part: the listings, one
`GET` per mount, the seal, catalog and `gc/state` reads, the lease `CAS`, the `PUT`s of the seal and of the statistics,
one page of `blob-intents/`, one janitor page and the commit `CAS`. The parent check adds its `HEAD` when a `pending` or
`standing` row exists.

**A deferred round** sends the lease requests, the listings of the stream and of the mounts, the reads of
`ReconcileNamespaceCatalog` and `PlanFold`, and one janitor page without deletes. It sends no `GET` per table and no commit.

**On a busy pool** the ref logs and the manifests are the largest part.

### Budgets and the I/O pool {#round-budgets}

The [budgets](/antalya/cas/configuration#advanced-gc-pacing-settings) are disk settings. A cap carries the rest to the next
round, with one exception: **keep `cas_gc_round_handoff_prefix_wholesale_budget` at `0`**, because
[no later round](#reclaim-unused-generations) reclaims what it cuts. Without caps, a round with a backlog is long. It then
delays the fence of a dead server, which happens only at the start of a round.

These requests run on the I/O pool of the disk (`cas_gc_io_concurrency` threads):

- the read-ahead: checkpoints, ref logs, manifests, and the `HEAD`s of untouched `pending` rows and of rows referenced
  again;
- the `HEAD` and the create of a blob that reached zero, and the create for a row;
- the body deletes, and the batch deletes of the janitor;
- the reads of the orphan-sweep planning and of a rebuild.

Everything else runs on the round thread. With `1` the requests run one at a time.

## Pool statistics {#pool-statistics}

The leader counts figures of the whole pool while it folds (`Gc/CasGcStatistics.cpp`). Eight sums are running sums in the
fold seal; a rebuild recounts them. **No `GC` decision reads the statistics.** What each figure means:
[`system.cas_gc`](/operations/system-tables/cas_gc#pool-statistics). How an operator reads it:
[pool statistics](/antalya/cas/operations/monitoring#pool-statistics).

**How the manifest sums move** (`manifests_owned`, `manifests_owned_stored_bytes`, `inline_files`, `inline_payload_bytes`):

| Change the fold applies | Effect |
|---|---|
| An unfinished part is registered, its manifest is readable | Added |
| An unfinished part is registered, its manifest is missing and its build is provably dead | Nothing |
| An unfinished part becomes committed, or a part moves to another owner | Nothing: the manifest keeps an owner |
| A part is removed, its manifest is readable | Subtracted |
| An unfinished part is removed, its manifest is missing | Nothing: an add that was counted stays counted |
| A table is dropped | The manifest of every owner is subtracted |
| A part was skipped as dead, then its manifest reappears and its removal folds | Subtracted, although never added. The manifest sums read low by that part until a rebuild |

**Unknown sums.** The sums form two groups, blob and manifest. One can be unknown while the other is known. An unknown sum
stays unknown until a rebuild, because a fold only adds to it. The leader logs each change of a group once
(`Gc::reportSumsTransitions`). A new `Gc` instance starts as if both groups were known, so a new leader logs an unknown group
again, with the cause `parent_seal_without_sums`.

All causes (`SumsUnknownCause`, `Gc/CasGcStatistics.h`):

| Cause | Group | Trigger |
|---|---|---|
| `parent_seal_without_sums` | either | The parent seal has no value for the figure |
| `size_doubt` | blob | No size, or two sizes, for a blob whose references changed, or a size overflowed. Only the two byte sums turn unknown |
| `matched_retirement` | manifest | The orphan sweep retired a manifest whose references the fold still counted |
| `seal_over_cap` | both | The seal with the figures exceeded 256 MiB, so it was written without them. A rebuild writes a seal of the same size and drops them again |
| `step_failed` | either | A statistics step threw, and the fold went on. The log has ``CAS GC pool statistics: ... failed``. A failed blob step makes the manifest group unknown too |
| `arithmetic` | either | A figure overflowed or fell below `0`, or two figures contradict each other: more referenced blobs than references, or more payload bytes in distinct blobs than in references |

## Checks by `fsck` {#fsck-checks}

`SYSTEM CAS FSCK` and `cas-fsck` compute reachability from the refs, never from the `GC` state. Then they compare the `GC`
state with the bucket (`Tools/CasFsck.cpp`). The columns are on
[`SYSTEM CAS FSCK`](/antalya/cas/reference/statements#sql-fsck), the options on
[`cas-fsck`](/antalya/cas/reference/tools#cas-fsck).

**`pending` rows.** `GC` deletes the body of a `pending` row without reading the intent again. So the scan checks the intent of
each such row (`checkPendingRow`):

1. The intent is present: normal.
2. The intent is absent, and the body is gone or replaced: `blobs_pending_intent_absent`, not a finding.
3. The intent is absent, and the body has the token of the row: a suspect. The scan reads the `GC` snapshot a second time.
   Still `pending` there: `blobs_pending_without_intent`. An incomplete second read, or one of an older generation, counts
   in `checks_failed`.

A row whose token names no version has no intent key: `blobs_pending_token_rejected`.

**Intents.** The scan classifies an intent from its key alone and sends no request for it. It decides nothing from an absent
body, because an intent outlives its body. Only `--verify-intents` reads each intent and its body. `GC` does not accept an
intent with other bytes as a confirmation, so only this mode finds one.

**The snapshot is read up to 3 times.** A newer round may have pruned the seal or a run meanwhile. When `gc/state` did not
move, an absent seal counts in `checks_failed`, and a refused seal or run in `gc_runs_corrupted`. A `gc/state` that
moved at every read, or one below generation 4, which every round refuses, counts in `checks_failed`. The `pending` rows
are then not checked.

**When a count is `NULL`.** `NULL` means "not measured", never `0`. A nonzero finding of an unfinished phase is shown as a
lower bound.

| Case | `NULL` counts |
|---|---|
| `--namespace` | Everything from the listings of `blobs/`, of the namespace tree and of the intents |
| The deadline stopped the scan | Every unfinished phase |
| The rows of the snapshot could not be read | The `GC` classes |
| The intent of a `pending` row was not read, or a suspect was not settled | `blobs_unreferenced_scheduled_for_deletion`, `blobs_pending_intent_absent`, `blobs_pending_token_rejected`: the row can belong to any of them |
| `blobs_with_stale_references` | Unless `--detail` scanned the whole pool, decoded every manifest and read the snapshot twice |

While a namespace is unchecked, an object that looks unreferenced is reported as `unchecked`: that namespace may use it.

## Round outcomes {#round-outcomes}

The statuses are in [`system.cas_gc_log`](/operations/system-tables/cas_gc_log#statuses). What the code does:

- **A failed round can be a committed one.** `gc_generation` is then set: see
  [failures after the commit](#post-commit-failures).
- After a transient error (`isTransientGcRoundError`) the scheduler keeps its leadership and heartbeat. After any other
  error it drops them. The next scheduled round folds again in both cases.
- A rebuild request is one attempt: a refused or failed rebuild is not retried.
- `Cancelled` needs a stop that was seen: a killed query, `SYSTEM CAS GC STOP` or the shutdown of the disk.

**Requests per phase** are in the `ProfileEvents` of each phase row. A request read ahead counts in the phase during which it
ran, which can be a later one.

**Events of single blobs** are in `system.cas_log`, see
[GC decisions on deletion intents](/operations/system-tables/cas_log#gc-intent-events). The events of one blob keep their
order. With a pool of more than one thread, events of a later blob can come before those of an earlier one. The time of an
event is when the round thread took the answer.

Each log queue is process-wide and is created when the first `CAS` disk mounts.

## Operational surface {#operational-surface}

The commands are described in [statements](/antalya/cas/reference/statements) and
[offline tools](/antalya/cas/reference/tools). What matters for the code:

- `SYSTEM CAS GC RUN` never steals a lease, and also runs when the scheduler is stopped.
- `SYSTEM CAS GC STOP` keeps the scheduler, its `gc_id` and what it observed of the lease. It signals the running round
  first and waits afterwards, so a running rebuild ends even while other statements wait.
- **Known race of `STOP`.** It signals twice: at once, and again under `lifecycle_mutex`, for a round that a `START` let
  in after the first signal. Another lifecycle statement in front, `FSCK` included, delays the second signal. Another
  `STOP` cancels the round. A manual round that waits behind a rebuild is not cancelled.
- `SYSTEM CAS GC REBUILD` only queues a request. The scheduler runs it as its next round.
- `cas-gc-dryrun` (`Gc::previewDeletes`) shows the adopted state and folds nothing new. **Never use its output for a real
  delete.**

### Bookkeeping refusals {#bookkeeping-refusals}

These refusals fail a round with `CORRUPTED_DATA`. A later round reads the same state and refuses again, so `GC` reclaims
nothing on this pool. Every message except the pre-fold drain one ends with `GC bookkeeping is corrupt: GC stops reclaiming on this pool;
stored data is not affected`, and a pointer to [what to do](/antalya/cas/operations/debugging#gc-bookkeeping-corrupt).

| Message starts with | What `GC` found |
|---|---|
| `CAS GC: the adopted fold seal (generation <g>, attempt <a>) is missing under a live gc/state` | `gc/state` names a fold seal that is absent. `cas-gc-dryrun` fails with the same start. `cas-fsck` counts it in `checks_failed` |
| `CAS GC pre-fold drain: adopted parent seal (generation <g>, attempt <a>) is missing` | The same absent seal, found before the fold. A round normally stops here |
| `CAS GC baseline guard: table <ns> has snapshot <id> but no surviving log` | A table has no sealed fold cursor, and its logs at or below its snapshot are gone |
| `CAS GC fold: namespace <ns> sealed a cursor at <id> that does not close the run it walked` | A sealed cursor disagrees with the logs the round walked |
| `CAS GC fold: <n> ref transaction(s) folded and merged into the round buffers but NONE of their blob deltas reached a shard reducer` | A folded transaction reached no shard |
| `CAS GC fold: the round sealed coverage over <n> ref log(s) but only <m> fully folded` | The round would seal more than it folded |
| ``CAS source-edge run `<key>` of GC shard <n>: the row of blob <b> source <s>`` | A run that the adopted seal references breaks a row rule. The key, shard and row name what to inspect with [`cas-inspect`](/antalya/cas/reference/tools#cas-inspect) |
| ``CAS GC shard <n> (source-edge run `<key>`): its rows hold``, ``CAS GC shard <n> (no source-edge run): its rows hold`` | The condemned rows of a shard differ from the summary of that shard in the seal. The message gives both counts |
