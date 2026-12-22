---
description: 'What the TLA+ model corpus proves about CAS safety, the counterexamples that shaped the design, and how model-checking and soak/chaos testing complement each other.'
sidebar_label: 'Correctness'
sidebar_position: 12
slug: /antalya/cas/architecture/correctness
title: 'CAS Architecture — Correctness'
doc_type: 'reference'
---

# CAS architecture — correctness {#correctness}

:::note
This page is for developers of CAS. To run CAS you do not need it. Start at the [overview](/antalya/cas).
:::

A change to safety-relevant behavior starts only when its `TLA+` model is green. Green means two things: every safety and liveness check holds, and every deliberately sabotaged variant (`sab_*`) violates the rule it targets. A sabotage that does not reproduce its counterexample is treated like a real violation: the model does not cover the case it claims to cover. So each rule below ships with the counterexample that appears when you remove it.

The model sources are not in this repository. The table below names each model and says what it checks.

## Safety properties {#properties}

| Property | In plain words |
|---|---|
| No dangling reference | A committed ref never names a manifest or blob that is absent. |
| No loss | GC never deletes an object that a live ref still reaches, including a body a writer is adopting right now. |
| No return | A deleted incarnation is never current again. A delete names the token of the incarnation it condemned, so it cannot remove a replacement. |
| One GC publisher | Only one conditional commit can publish a GC generation. A contender takes the lease only after the lease and the heartbeat stay frozen for a full observation window. A displaced leader can still run work that durable state authorizes, but it cannot publish its stale generation or delete a newer blob incarnation. |
| One mount owner | Two servers never hold the writable mount of one server root. A reclaim trusts only a token it observed stable on its own monotonic clock. This assumes the normal reclaim path and a unique server uuid per process: `unsafe_remount_no_delay` allows overlapping owners. |
| Ref log is gap-free | Every committed ref transaction is found by reading the chain from the recovery base. A `LIST` is never the proof that an entry is durable. |

## Model → property → counterexample {#model-invariant-counterexample}

| Model | What it proves | Counterexample the model checks |
|---|---|---|
| `CaIncarnationCore` | No dangling reference, no loss and no return, under concurrent writers and GC leaders. The safety spine of the GC core. Its journal and fence structure is an abstraction, not the current code | `sab_unconddelete`: an unconditional delete instead of the exact-token delete lets a stale delete kill a replacement incarnation |
| `CaBlobPublishCore` | Blob publication: the `HEAD` is split from the unconditional write, equal content keeps one identity, every incarnation is fresh, a verbatim staged copy is made at most once, and readiness comes only after publication settles | Sabotages cover adoption of a condemned body, a stale exact delete, an ambiguous copy or `PUT` landing late, envelope reuse after a later miss, a lost fence and wrong content. The model lets the S3 client resend an identical envelope below the engine. On a content-ETag store the resend restores a condemned incarnation and a stale exact delete then removes it. For that reason blob creation is never resent |
| `CaBlobIntentProtocol` | A writer that adopts a body never sees it deleted. It adopts only when the deletion intent is missing, read after its precommit edge was durable. GC creates the intent before the body delete, and removes it only after the body is gone and a later complete cut still shows no reference | Deleting an intent because the body is absent, without a cut that sees the writer in flight, loses a blob |
| `CaRetiredInRunIntent` | The same rules over a cut that may miss edges journalled after the previous adoption, and over rounds whose destruction is suppressed | Running the body delete or the intent delete in a suppressed round loses a blob |
| `CaBlobIntentMigration` | The offline `cas-migrate-pool` steps: every crash point, a rerun, and the requests of older members that land after they stopped | Reordering the steps is red: raising the reader floor before the intents exist, or removing the markers before the floor is raised |
| `CaBuildRootPrecommit` | A committed manifest never references an absent blob | `WriteBlob → AdoptBlob → BuildDie → GcDelete → Commit` without a presence re-check publishes a manifest over a deleted blob |
| `CaGcLeaseCore` | A leader is not stolen from while it is alive in a round | Without the advisory heartbeat, a frozen `seq` during a round looks like a dead leader, and a second leader steals from the live one |
| `CaCasMountCore` | Reclaim exclusivity for an expired mount | `sab_wallclockreclaim`: trusting the wall-clock time in a foreign mount body, instead of a stable token observed on the reclaimer's monotonic clock, breaks exclusivity |
| `CaB140DangleMerge` | No loss across a GC lease handoff | A fold cursor trimmed from memory instead of the durable snapshot skips a live edge across a handoff, and the live blob is deleted |
| `CaGcRootLocalPartManifestCore` | No dangling reference in the part-manifest fold and the orphan sweep. Its separate fence and recheck phases are not in the current round | `sab_lazyfenceunsafe`: reusing a stale fence position instead of a fresh one dangles a live object |
| `CaGcShardIncarnationCore` | Namespace discovery cannot confuse a deleted namespace with one re-created at the same path | `sab_pathkeyedcursor`: a fold cursor without the per-shard incarnation reintroduces that confusion |
| `CaGcAckFloorZombie` | No dangling reference under two fully interleaved GC leaders | `sab_eagerdelete`: a leader that deletes rows it condemned in the same round, before they are `pending`, dangles when a deposed leader's pass overlaps a live one |
| `CaGcRoundDeferCore` | A deferred round skips a rebuild only when nothing destructive is due | `sab_graduate_on_stale`: dropping the guard "an unfolded delta covers this blob" lets a deferred round delete a blob that its own unread history protects |
| `CaEdgeBeforeObserve` | The writer and GC publish order is safe | `sab_late_edge`: adoption before the precommit closure is durable dangles |
| `CaRefTableSnapshotLogCore` | Ref ids are dense and per life, and recovery starts from the `_ckpt` frontier | `sab_scanistruth`: trusting a listing as the proof that an entry is acked reproduces a production incident in which a `LIST` omitted two durable, acknowledged ref entries |
| `CaRefLogOnlyAppendCore` | The ref-log protocol: an append is one create-if-absent; a tombstone with a forward link joins two writer epochs, written by the first append of the new epoch and, after a possibly unclean end, by recovery before it trusts the table; GC resumes from a cursor without trusting a key that cleanup may have emptied | Removing any one rule gives a counterexample: a tombstone that is not create-if-absent, a new epoch that appends without closing the old one, a GC cursor that reads a key below the snapshot, a recovery that does not re-read the base after its last read or after its tombstone create |

## Residual risks {#residual-risks}

These cases are known and accepted. `cas-fsck` reports a committed ref with no body.

- **Recovery without the unclean-end rule.** A late request can delete a blob that the new writer serves.
- **A superseded writer.** A writer whose lease check passes wrongly loses its own acknowledgement.
- **A delete still in flight across a migration.** A blob delete that a stopped server sent, applied by the store after the tool's grace interval, can remove a body that a server of this build has just reused. A copy that repeats an old incarnation, sent by an older writer and applied after the migration, can do the same without any older delete.
- **A suspended server.** The migration tool checks renewals, not processes. A server that was paused instead of stopped can send requests after the migration, or claim its slot again if it was paused inside its mount.
- **An older reference.** A ref committed by an older server while a delete of its body was outstanding stays exposed, and so does a copy of that ref made later without a read of the body. Intents protect the reuse of a body, not refs that already name it.
- **A server started during the migration.** A server that reads `_pool_meta` before step M8 and claims its slot after step M7 is reported by the recheck after M8. A claim after that recheck is reported only by the check after M9, which `--keep-markers` skips. A recheck sees only changes that already happened, so a late start can go unreported. Keep every other pool client stopped during admission and conversion, and keep servers whose build reads only below generation 4 stopped after it.

## Soak and chaos {#soak-and-chaos}

Model-checking and the soak harness catch different classes of error. `TLA+` proves a protocol's constraints before the `C++` exists. The soak runs two `ReplicatedMergeTree` replicas against one shared pool under a seeded workload and a seeded fault injector. It finds what an idealized model abstracts away. Each quiesced soak checkpoint compares `SQL` results with a model oracle and runs `clickhouse-disks --query 'cas-fsck'` and `cas-gc-dryrun` (see [offline tools](/antalya/cas/operations/debugging#offline-tools)). It asserts `blobs_missing=0` and `manifests_missing_or_mismatched=0`.

A model's proven shape becomes the thing a soak scenario stresses. A scenario whose bug is cheap to catch in a deterministic `gtest` moves there: `CASGCLeak.ResurrectReplacedIncarnationReclaimed` covers the resurrect-reupload orphan for less ongoing cost than a model.

## Limits of the proofs {#what-this-buys}

A model proves properties of its abstraction. It does not prove the `C++` is bug-free, and the `C++` can change after the model was checked. The corpus is audited against the code from time to time. A model whose guarantee the code does not need is deleted.

## Test coverage {#test-coverage}

| Layer | Volume |
|---|---|
| Unit tests (`gtest`, `gtest_cas*` and `gtest_content*` files) | about 5,100 test declarations in 215 files: formats, the write and read paths, the ref machinery, `GC`, recovery, the backend contract |
| Integration tests | 23 `test_cas_*` suites (shared pools, `GC` on S3, sharded `GC`, relink replication, fault-injected `INSERT` recovery, member decommission, and more) |
| Stateless tests | More than 300 test files with `cas` in the name (pool integrity, leftovers, fsck, GC), plus the whole standard suite on a `CAS`-default server (next section) |

## The whole test suite, on CAS by default {#stateless-suite-on-cas}

The standard stateless suite runs with `CAS` as the default `MergeTree` storage. The `cas storage` and `cas s3 storage` CI job families run every stateless test against a server whose default disk is a `CAS` pool. The second family covers ASan, TSan, MSan, UBSan and ARM against a real S3-compatible store. A few tests carry the `no-cas-storage` tag and are skipped there. They exercise a mechanism a content-addressed disk does not have, such as `s3_plain` layouts or deliberately corrupted on-disk part chains.
