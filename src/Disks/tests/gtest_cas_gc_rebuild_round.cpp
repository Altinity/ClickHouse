#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <optional>
#include <vector>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFoldSealFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasGcStateFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRefCkptFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasBlobInDegree.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcPhaseNames.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasRefCatalog.h>
#include "cas_sweep_test_support.h"
#include "cas_test_helpers.h"

namespace DB::ErrorCodes
{
extern const int MEMORY_LIMIT_EXCEEDED;
}

/// Pins of the CAS GC baseline rebuild (`Gc::rebuildBaseline`) against writers that run while it does. Every
/// namespace lives under the pool's own mounted server root `test`, so the build-watermark floor and the
/// orphan-manifest sweep judge it as they judge a real table.

using namespace DB::Cas;
using namespace DB::Cas::tests;

namespace
{

const UInt128 kGc = hexToU128("00000000000000000000000000000001");

std::optional<Object> readObj(Backend & backend, const String & key)
{
    OperationForTest op(backend);
    return (*op).read(key, Retry::standard());
}

/// Publishes one committed part of `ns` through the writer's own path; each payload is one blob.
ManifestId publishPart(const PoolPtr & store, const RootNamespace & ns, const String & ref_name,
                       const std::vector<String> & payloads)
{
    std::vector<ManifestEntry> entries;
    for (size_t i = 0; i < payloads.size(); ++i)
    {
        ManifestEntry entry;
        entry.path = "f" + std::to_string(i) + ".bin";
        entry.placement = EntryPlacement::Blob;
        entry.ref = idOf(payloads[i]);
        entry.blob_size = payloads[i].size();
        entries.push_back(std::move(entry));
    }
    PartWriteInfo info;
    info.intended_ref = ns.string() + "/" + ref_name;
    auto build = store->beginPartWrite(info);
    const ManifestId id = build->stageManifest(entries);
    build->precommitAdd(ns, ref_name, id);
    for (const String & payload : payloads)
        build->putBlob(idOf(payload), BlobSource::fromString(payload));
    build->promote(ns, ref_name, build->buildId(), id);
    return id;
}

void reclaimingRounds(const PoolPtr & store, Gc & gc, int rounds)
{
    for (int i = 0; i < rounds; ++i)
    {
        runRegularRoundReclaiming(gc);
        store->renewWatermarkOnce();
    }
}

String blobKeyOf(const Layout & layout, const String & payload)
{
    return layout.blobKey(idOf(payload));
}

bool bodyReads(Backend & backend, const Layout & layout, const String & payload)
{
    const auto got = readObj(backend, blobKeyOf(layout, payload));
    return got.has_value() && got->bytes.ends_with(payload);
}

CasFoldSeal adoptedSeal(Backend & backend, const Layout & layout)
{
    const GcState st = decodeGcState(readObj(backend, layout.gcStateKey())->bytes);
    return decodeFoldSeal(readObj(backend, layout.foldSealKey(st.snap_generation, st.snap_attempt))->bytes);
}

/// The source edges of every blob in the adopted baseline, keyed by blob key.
std::map<String, int64_t> adoptedEdges(Backend & backend, const Layout & layout)
{
    const CasFoldSeal seal = adoptedSeal(backend, layout);
    OperationForTest op(backend);
    std::map<String, int64_t> edges;
    for (const RunRef & run : seal.blob_target_runs)
    {
        auto reader = openSourceEdgeRun(*op, run.key);
        SourceEdgeRecord rec;
        while (reader.next(rec))
            if (rec.marker == RunMarker::Edge)
                ++edges[layout.blobKey(rec.ref)];
    }
    return edges;
}

bool hasCondemnedRowFor(Backend & backend, const Layout & layout, const String & payload)
{
    for (const RetiredEntry & row : currentRetiredSet(backend, layout, /*shard*/ 0))
        if (row.ref == idOf(payload))
            return true;
    return false;
}

/// Arms `writer` to run inside the rebuild at its first read of the mount lease of server root `test` after
/// its first read of `life`'s checkpoint. The checkpoints are read after the catalog cut, and the mount lease
/// after every life of the cut is replayed, so `writer` runs after the replay of every life.
void armWriterAfterReplay(const std::shared_ptr<SweepReadHookBackend> & backend, const PoolPtr & store,
                          const NamespaceLifeId & life, std::function<void()> writer)
{
    const String mount_key = store->layout().mountKey("test");
    backend->arm(store->layout().refCkptKey(life), 1, [backend, mount_key, writer] { backend->arm(mount_key, 1, writer); });
}

NamespaceLifeId lifeOf(Backend & backend, const Layout & layout, const RootNamespace & ns)
{
    return NamespaceLifeId::fromCatalogEntry(ns, catalogLifeIdForTest(backend, layout, ns));
}

}

/// A part appended to a life after the rebuild replayed that life is counted by the next regular round, so a blob
/// it shares with a part the rebuild counted survives the removal of that part and is reclaimed only once no part
/// names it.
TEST(CASGCRebuildRound, RecordAppendedAfterItsLifeWasReplayedFoldsNextRound)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const RootNamespace ns{"test/appended@cas@"};
    const String shared = "a blob both parts name";
    const String only_b = "a blob only the appended part names";
    publishPart(store, ns, "a", {shared});
    Gc gc(store, kGc);
    reclaimingRounds(store, gc, 2);

    armWriterAfterReplay(backend, store, lifeOf(*backend, layout, ns), [&] { publishPart(store, ns, "b", {shared, only_b}); });
    const RebuildReport rep = gc.rebuildBaseline(/*force*/ true);
    ASSERT_TRUE(backend->didFire());
    ASSERT_TRUE(rep.performed) << rep.refusal;
    ASSERT_EQ(rep.committed_refs, 1u) << "the appended part must land after the replay of its life";

    reclaimingRounds(store, gc, 1);
    EXPECT_EQ(adoptedEdges(*backend, layout),
              (std::map<String, int64_t>{{blobKeyOf(layout, shared), 2}, {blobKeyOf(layout, only_b), 1}}));

    store->dropRef(ns, "a");
    for (int i = 0; i < 3; ++i)
    {
        reclaimingRounds(store, gc, 1);
        EXPECT_TRUE(bodyReads(*backend, layout, shared)) << "round " << i << " after the removal of part a";
        EXPECT_TRUE(bodyReads(*backend, layout, only_b)) << "round " << i << " after the removal of part a";
    }

    store->dropRef(ns, "b");
    EXPECT_TRUE(runRoundsUntilAbsent(store, gc, *backend, layout, u128Of(shared)));
    EXPECT_TRUE(runRoundsUntilAbsent(store, gc, *backend, layout, u128Of(only_b)));
}

/// A life born after the rebuild's catalog cut is not in its baseline; the next regular round folds it from its first
/// record, so both parts that name its shared blob are counted.
TEST(CASGCRebuildRound, LifeBornAfterTheCatalogCutFoldsFromItsFirstRecord)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const RootNamespace anchor{"test/anchor@cas@"};
    const RootNamespace born{"test/born@cas@"};
    const String shared = "a blob both parts of the new table name";
    publishPart(store, anchor, "p", {"the anchor's blob"});
    Gc gc(store, kGc);
    reclaimingRounds(store, gc, 2);

    armWriterAfterReplay(backend, store, lifeOf(*backend, layout, anchor), [&]
    {
        publishPart(store, born, "n1", {shared});
        publishPart(store, born, "n2", {shared});
    });
    const RebuildReport rep = gc.rebuildBaseline(/*force*/ true);
    ASSERT_TRUE(backend->didFire());
    ASSERT_TRUE(rep.performed) << rep.refusal;
    ASSERT_EQ(rep.namespaces, 1u) << "the new table must be born after the catalog cut";

    reclaimingRounds(store, gc, 1);
    EXPECT_EQ(adoptedEdges(*backend, layout)[blobKeyOf(layout, shared)], 2);

    store->dropRef(born, "n1");
    reclaimingRounds(store, gc, 3);
    EXPECT_TRUE(bodyReads(*backend, layout, shared)) << "a blob part n2 still names was deleted";
    EXPECT_EQ(adoptedEdges(*backend, layout)[blobKeyOf(layout, shared)], 1);
}

/// A life that is `Creating` at the rebuild's catalog cut, and whose writer finishes the creation and appends after
/// the cut, is folded from its first record by the next regular round.
TEST(CASGCRebuildRound, CreatingLifeAtTheCutFoldsFromItsFirstRecord)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const RootNamespace anchor{"test/anchor@cas@"};
    const RootNamespace creating{"test/creating@cas@"};
    const String shared = "a blob both parts of the created table name";
    publishPart(store, anchor, "p", {"the anchor's blob"});
    Gc gc(store, kGc);
    reclaimingRounds(store, gc, 2);

    /// Step 1 of the writer's own creation, under its live fence; the writer resumes it on its first append.
    {
        OperationForTest op(*backend);
        CasRefCatalog::casAdmitEntry(*op, layout, store->poolConfig().gc_shards, CatalogEntry{
            .ns = creating, .state = NsState::Creating, .incarnation = hexToU128("000000000000000000000000000c7ea7"),
            .creator = CreatorFence{"test", store->writerEpoch(), store->fenceGeneration()}});
    }

    armWriterAfterReplay(backend, store, lifeOf(*backend, layout, anchor), [&]
    {
        publishPart(store, creating, "c1", {shared});
        publishPart(store, creating, "c2", {shared});
    });
    const RebuildReport rep = gc.rebuildBaseline(/*force*/ true);
    ASSERT_TRUE(backend->didFire());
    ASSERT_TRUE(rep.performed) << rep.refusal;
    ASSERT_EQ(rep.namespaces, 1u) << "a Creating life is not in the rebuild's universe";
    ASSERT_EQ(catalogLifeIdForTest(*backend, layout, creating), hexToU128("000000000000000000000000000c7ea7"))
        << "the writer must resume the creation it started rather than birth another life";

    reclaimingRounds(store, gc, 1);
    EXPECT_EQ(adoptedEdges(*backend, layout)[blobKeyOf(layout, shared)], 2);

    store->dropRef(creating, "c1");
    reclaimingRounds(store, gc, 3);
    EXPECT_TRUE(bodyReads(*backend, layout, shared)) << "a blob part c2 still names was deleted";
    EXPECT_EQ(adoptedEdges(*backend, layout)[blobKeyOf(layout, shared)], 1);
}

/// The checkpoint snapshot still names a part whose removal an earlier round folded, and whose manifest that round
/// deleted. The rebuild replays the chain past the snapshot: it neither names the part as committed nor refuses, and
/// its baseline equals that of a pool where the part never existed.
TEST(CASGCRebuildRound, PartRemovedAndItsManifestDeletedBeforeTheRebuild)
{
    const RootNamespace ns{"test/removed@cas@"};
    const String kept = "the blob of the surviving part";
    const String gone = "the blob of the removed part";
    const auto run = [&](bool with_history)
    {
        auto backend = std::make_shared<SweepReadHookBackend>();
        auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
        const Layout & layout = store->layout();
        publishPart(store, ns, "kept", {kept});
        Gc gc(store, kGc);
        if (with_history)
        {
            const ManifestId gone_manifest = publishPart(store, ns, "gone", {gone});
            reclaimingRounds(store, gc, 1);
            EXPECT_TRUE(store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns));
            const NamespaceLifeId life = lifeOf(*backend, layout, ns);
            const std::optional<RefTxnId> snapshot = decodeRefCkpt(readObj(*backend, layout.refCkptKey(life))->bytes).checkpoint_snapshot_id;
            EXPECT_TRUE(snapshot.has_value());
            store->dropRef(ns, "gone");
            reclaimingRounds(store, gc, 3);
            EXPECT_FALSE(readObj(*backend, layout.manifestKey(gone_manifest)).has_value())
                << "a round must have deleted the manifest of the removed part";
            EXPECT_EQ(decodeRefCkpt(readObj(*backend, layout.refCkptKey(life))->bytes).checkpoint_snapshot_id, snapshot)
                << "the snapshot must stay older than the removal";
        }
        else
            reclaimingRounds(store, gc, 1);

        const RebuildReport rep = gc.rebuildBaseline(/*force*/ true);
        EXPECT_TRUE(rep.performed) << rep.refusal;
        EXPECT_EQ(rep.committed_refs, 1u);
        return adoptedEdges(*backend, layout);
    };

    const std::map<String, int64_t> without_history = run(false);
    const std::map<String, int64_t> with_history = run(true);
    EXPECT_EQ(with_history, without_history);
}

/// The `Gc` that ran regular rounds, and so remembers where each life's walk ended, folds right after its own rebuild
/// as a `Gc` with no memory does: the same edges, the same cursor and the same ref-log reads. A writer appends both
/// before the rebuild, which moves the life past the remembered position, and during it. A remembered position
/// behind the rebuilt cursor costs only re-reads, because a re-folded record adds an edge that is already counted;
/// the comparison of reads is what sees it.
TEST(CASGCRebuildRound, SameGcFoldsAfterItsOwnRebuild)
{
    const RootNamespace ns{"test/memo@cas@"};
    const String first = "the blob of the part folded before the rebuild";
    const String second = "the blob of the part appended before the rebuild";
    const String third = "the blob of the part appended during the rebuild";
    struct Outcome
    {
        std::map<String, int64_t> edges;
        RefTxnId cursor;
        RefTxnId chain_end;
        std::vector<String> ref_log_reads;
    };
    const auto run = [&](bool same_gc)
    {
        auto backend = std::make_shared<SweepReadHookBackend>();
        auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
        const Layout & layout = store->layout();
        publishPart(store, ns, "first", {first});
        Gc gc(store, kGc);
        /// The second round finds nothing new, so it remembers where the walk of the life ended.
        reclaimingRounds(store, gc, 2);
        publishPart(store, ns, "second", {second});

        std::optional<Gc> fresh;
        if (!same_gc)
            fresh.emplace(store, kGc);
        Gc & rebuilder = same_gc ? gc : *fresh;
        const NamespaceLifeId life = lifeOf(*backend, layout, ns);
        armWriterAfterReplay(backend, store, life, [&] { publishPart(store, ns, "third", {third}); });
        const RebuildReport rep = rebuilder.rebuildBaseline(/*force*/ true);
        EXPECT_TRUE(backend->didFire());
        EXPECT_TRUE(rep.performed) << rep.refusal;
        EXPECT_EQ(rep.committed_refs, 2u);

        backend->clearJournal();
        reclaimingRounds(store, rebuilder, 1);
        const String stream_prefix = layout.namespaceStreamPrefix(life);
        std::vector<String> ref_log_reads;
        for (const JournalEntry & entry : backend->journal())
            if (entry.verb == JournalVerb::Read || entry.verb == JournalVerb::Head)
                for (const String & key : entry.keys)
                    if (key.starts_with(stream_prefix))
                        ref_log_reads.push_back(key.substr(stream_prefix.size()));
        std::sort(ref_log_reads.begin(), ref_log_reads.end());
        const CasFoldSeal seal = adoptedSeal(*backend, layout);
        const CasRefCatalog::Snapshot catalog_cut = [&]
        {
            OperationForTest op(*backend);
            return CasRefCatalog::read(*op, layout);
        }();
        const RecoveredRefTable recovered = recoverRefTableDetailedAtCatalogCutForTest(*backend, layout, catalog_cut, ns);
        return Outcome{
            .edges = adoptedEdges(*backend, layout),
            .cursor = seal.ref_lives.at(life.incarnation).coverage.last_folded_ref_id,
            .chain_end = recovered.state.getGreatestApplied(),
            .ref_log_reads = std::move(ref_log_reads)};
    };

    const Outcome fresh = run(false);
    const Outcome same = run(true);
    const Layout layout("p");
    const std::map<String, int64_t> expected{
        {blobKeyOf(layout, first), 1}, {blobKeyOf(layout, second), 1}, {blobKeyOf(layout, third), 1}};
    EXPECT_EQ(fresh.edges, expected);
    EXPECT_EQ(fresh.cursor, fresh.chain_end);
    EXPECT_EQ(same.edges, expected);
    EXPECT_EQ(same.cursor, same.chain_end);
    EXPECT_FALSE(fresh.ref_log_reads.empty());
    EXPECT_EQ(same.ref_log_reads, fresh.ref_log_reads);
}

namespace
{

/// A part whose removal the last round folded: its blob has a pending condemned row and a deletion intent.
void seedCondemnedBlob(const std::shared_ptr<SweepReadHookBackend> & backend, const PoolPtr & store, Gc & gc,
                       const RootNamespace & ns, const String & payload)
{
    const Layout & layout = store->layout();
    publishPart(store, ns, "dropped", {payload});
    reclaimingRounds(store, gc, 1);
    store->dropRef(ns, "dropped");
    reclaimingRounds(store, gc, 1);
    ASSERT_TRUE(bodyReads(*backend, layout, payload));
    ASSERT_TRUE(hasCondemnedRowFor(*backend, layout, payload));
    const auto intent = intentKeyOfCurrentBody(*backend, layout, idOf(payload));
    ASSERT_TRUE(intent.has_value());
    ASSERT_TRUE(objectPresent(*backend, *intent));
}

}

/// The rebuild drops the condemned row of a blob whose part was removed; its deletion intent stands, and the intent
/// sweep of the regular rounds after the rebuild reclaims the blob.
TEST(CASGCRebuildRound, PendingRowWithIntentIsReclaimed)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const RootNamespace ns{"test/condemned@cas@"};
    const String condemned = "the blob of the removed part";
    publishPart(store, ns, "anchor", {"the anchor's blob"});
    Gc gc(store, kGc);
    seedCondemnedBlob(backend, store, gc, ns, condemned);

    const RebuildReport rep = gc.rebuildBaseline(/*force*/ true);
    ASSERT_TRUE(rep.performed) << rep.refusal;
    ASSERT_FALSE(hasCondemnedRowFor(*backend, layout, condemned)) << "a rebuilt baseline carries no condemned row";

    EXPECT_TRUE(runRoundsUntilAbsent(store, gc, *backend, layout, u128Of(condemned)));
    EXPECT_TRUE(bodyReads(*backend, layout, "the anchor's blob"));
}

/// The same blob, referenced again by a writer after the rebuild replayed its life, is not deleted: the writer meets
/// the deletion intent and publishes a new body, and the new part counts an edge.
TEST(CASGCRebuildRound, ReferencedAgainIsNotDeleted)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const RootNamespace ns{"test/condemned@cas@"};
    const String condemned = "the blob of the removed part";
    publishPart(store, ns, "anchor", {"the anchor's blob"});
    Gc gc(store, kGc);
    seedCondemnedBlob(backend, store, gc, ns, condemned);
    const auto condemned_intent = intentKeyOfCurrentBody(*backend, layout, idOf(condemned));

    armWriterAfterReplay(backend, store, lifeOf(*backend, layout, ns), [&] { publishPart(store, ns, "again", {condemned}); });
    const RebuildReport rep = gc.rebuildBaseline(/*force*/ true);
    ASSERT_TRUE(backend->didFire());
    ASSERT_TRUE(rep.performed) << rep.refusal;
    ASSERT_NE(intentKeyOfCurrentBody(*backend, layout, idOf(condemned)), condemned_intent)
        << "the writer must publish a new body over the condemned one";

    reclaimingRounds(store, gc, 8);
    EXPECT_TRUE(bodyReads(*backend, layout, condemned)) << "a blob part 'again' names was deleted";
    EXPECT_EQ(adoptedEdges(*backend, layout)[blobKeyOf(layout, condemned)], 1);
}

/// A writer's unfinished part, made durable before a snapshot and alive after the ref logs below that snapshot are
/// cleaned, is in the snapshot's precommits: the rebuild counts its edges as an owner, not as an unowned manifest, so
/// a blob it shares with a committed part survives the removal of that part.
TEST(CASGCRebuildRound, UnfinishedPartAliveAcrossASnapshotAndRefLogCleanupIsCountedAsOwned)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const RootNamespace ns{"test/unfinished@cas@"};
    const String shared = "a blob the unfinished part and the committed part name";

    ManifestEntry entry;
    entry.path = "f0.bin";
    entry.placement = EntryPlacement::Blob;
    entry.ref = idOf(shared);
    entry.blob_size = shared.size();
    PartWriteInfo info;
    info.intended_ref = ns.string() + "/unfinished";
    auto unfinished = store->beginPartWrite(info);
    const ManifestId unfinished_manifest = unfinished->stageManifest({entry});
    unfinished->precommitAdd(ns, "unfinished", unfinished_manifest);
    unfinished->putBlob(idOf(shared), BlobSource::fromString(shared));
    publishPart(store, ns, "committed", {shared});

    Gc gc(store, kGc);
    reclaimingRounds(store, gc, 1);
    ASSERT_TRUE(store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns));
    const NamespaceLifeId life = lifeOf(*backend, layout, ns);
    const std::optional<RefTxnId> snapshot = decodeRefCkpt(readObj(*backend, layout.refCkptKey(life))->bytes).checkpoint_snapshot_id;
    ASSERT_TRUE(snapshot.has_value());
    reclaimingRounds(store, gc, 3);
    for (uint64_t sequence = 1; sequence < snapshot->ref_sequence; ++sequence)
        ASSERT_FALSE(readObj(*backend, layout.refLogKey(life, RefTxnId{snapshot->writer_epoch, sequence})).has_value())
            << "GC must have cleaned the ref log " << sequence << " below the snapshot";
    ASSERT_TRUE(readObj(*backend, layout.manifestKey(unfinished_manifest)).has_value());

    const RebuildReport rep = gc.rebuildBaseline(/*force*/ true);
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_EQ(rep.live_precommits, 1u);
    EXPECT_EQ(rep.committed_refs, 1u);
    EXPECT_EQ(rep.unowned_alive_manifests, 0u);

    store->dropRef(ns, "committed");
    reclaimingRounds(store, gc, 3);
    EXPECT_TRUE(bodyReads(*backend, layout, shared)) << "a blob the unfinished part names was deleted";
    EXPECT_EQ(adoptedEdges(*backend, layout)[blobKeyOf(layout, shared)], 1);
}

/// The counts of the `ReconcileNamespaceCatalog` row are recorded by a scope guard, where an escaping exception would
/// call `std::terminate`. A memory limit there drops the counts; the row is still emitted and the round commits.
TEST(CASGCRegularRound, FailedReconcileCountsDoNotEndTheRound)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const RootNamespace ns{"test/reconcile_counts@cas@"};
    publishPart(store, ns, "a", {"the blob of part a"});
    Gc gc(store, kGc);
    reclaimingRounds(store, gc, 1);
    publishPart(store, ns, "b", {"the blob of part b"});
    const uint64_t round_before = decodeGcState(readObj(*backend, layout.gcStateKey())->bytes).round;

    std::vector<GcPhaseRecord> reconcile_rows;
    gc.setPhaseSink([&](const GcPhaseRecord & r)
    {
        if (r.phase == gcPhaseName(GcPhase::ReconcileNamespaceCatalog))
            reconcile_rows.push_back(r);
    });
    size_t failures = 0;
    gc.setReconcileMetricsHookForTest([&]
    {
        ++failures;
        throw DB::Exception(DB::ErrorCodes::MEMORY_LIMIT_EXCEEDED, "injected by the test");
    });
    EXPECT_NO_THROW(runRegularRoundReclaiming(gc));
    gc.setReconcileMetricsHookForTest({});
    gc.setPhaseSink({});

    EXPECT_EQ(failures, 1u) << "positive control: the counts were recorded";
    EXPECT_GT(decodeGcState(readObj(*backend, layout.gcStateKey())->bytes).round, round_before);
    ASSERT_EQ(reconcile_rows.size(), 1u);
    EXPECT_FALSE(reconcile_rows.front().failed);
    EXPECT_FALSE(reconcile_rows.front().metrics.contains(GcKey::removing_rows_erased));
}
