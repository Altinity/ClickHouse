#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <optional>
#include <vector>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFoldSealFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasGcStateFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRefCkptFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasServerRootFormats.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasBlobInDegree.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcPhaseNames.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasRefCatalog.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasRefProtocol.h>
#include "cas_sweep_test_support.h"
#include "cas_test_helpers.h"

namespace DB::ErrorCodes
{
extern const int MEMORY_LIMIT_EXCEEDED;
extern const int NETWORK_ERROR;
}

/// Pins of the CAS GC baseline rebuild (`Gc::runRebuildRound`) against writers that run while it does. Every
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
    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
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

/// A part whose precommit lies below the end the replay of its life found and whose promote lands after it. When a
/// round folded the precommit, the baseline counts its blob; when the precommit is above the adopted cursor, the
/// baseline does not, and the next regular round folds it. Either way the blob is counted once after that round.
TEST(CASGCRebuildRound, PromoteAfterTheEndOfTheReplayIsFoldedOnceNextRound)
{
    for (const bool precommit_folded : {true, false})
    {
        SCOPED_TRACE(precommit_folded ? "a round folded the precommit" : "the precommit is above the adopted cursor");
        auto backend = std::make_shared<SweepReadHookBackend>();
        auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
        const Layout & layout = store->layout();
        const RootNamespace ns{"test/cut_build@cas@"};
        const String kept = "the blob of the committed part";
        const String built = "the blob of the part being built";
        publishPart(store, ns, "a", {kept});
        Gc gc(store, kGc);
        reclaimingRounds(store, gc, 2);

        ManifestEntry entry;
        entry.path = "f0.bin";
        entry.placement = EntryPlacement::Blob;
        entry.ref = idOf(built);
        entry.blob_size = built.size();
        PartWriteInfo info;
        info.intended_ref = ns.string() + "/b";
        auto build = store->beginPartWrite(info);
        const ManifestId manifest = build->stageManifest({entry});
        build->precommitAdd(ns, "b", manifest);
        build->putBlob(idOf(built), BlobSource::fromString(built));
        if (precommit_folded)
            reclaimingRounds(store, gc, 1);

        /// The replay reads the second record itself; planning reads the first record, the listed tail and the key after it.
        const NamespaceLifeId life = lifeOf(*backend, layout, ns);
        backend->arm(layout.refLogKey(life, RefTxnId{1, 2}), 1, [&] { build->promote(ns, "b", build->buildId(), manifest); });
        const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
        ASSERT_TRUE(backend->didFire());
        ASSERT_TRUE(rep.performed) << rep.refusal;
        EXPECT_EQ(rep.committed_refs, 1u);
        EXPECT_EQ(rep.live_precommits, precommit_folded ? 1u : 0u);
        const std::map<String, int64_t> counted{{blobKeyOf(layout, kept), 1}, {blobKeyOf(layout, built), 1}};
        const std::map<String, int64_t> kept_only{{blobKeyOf(layout, kept), 1}};
        EXPECT_EQ(adoptedEdges(*backend, layout), precommit_folded ? counted : kept_only);

        reclaimingRounds(store, gc, 1);
        EXPECT_EQ(adoptedEdges(*backend, layout), counted);

        store->dropRef(ns, "b");
        EXPECT_TRUE(runRoundsUntilAbsent(store, gc, *backend, layout, u128Of(built)));
        EXPECT_TRUE(bodyReads(*backend, layout, kept));
    }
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
    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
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
    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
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

        const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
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
/// before the rebuild, which moves the life past the remembered position, and during it. The rebuild forgets every
/// remembered position; the accessor, not the fold, is what can see the forgetting.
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
        EXPECT_EQ(rebuilder.refFoldMemoSizeForTest(), same_gc ? 1u : 0u);
        const NamespaceLifeId life = lifeOf(*backend, layout, ns);
        armWriterAfterReplay(backend, store, life, [&] { publishPart(store, ns, "third", {third}); });
        const RebuildReport rep = rebuilder.runRebuildRound(/*force*/ true, {}, nullptr, {});
        EXPECT_TRUE(backend->didFire());
        EXPECT_TRUE(rep.performed) << rep.refusal;
        EXPECT_EQ(rep.committed_refs, 1u) << "only the part folded before the rebuild is an owner at the adopted cursor";
        EXPECT_EQ(rebuilder.refFoldMemoSizeForTest(), 0u) << "the rebuild kept a remembered position";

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

    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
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
    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(backend->didFire());
    ASSERT_TRUE(rep.performed) << rep.refusal;
    ASSERT_NE(intentKeyOfCurrentBody(*backend, layout, idOf(condemned)), condemned_intent)
        << "the writer must publish a new body over the condemned one";

    reclaimingRounds(store, gc, 8);
    EXPECT_TRUE(bodyReads(*backend, layout, condemned)) << "a blob part 'again' names was deleted";
    EXPECT_EQ(adoptedEdges(*backend, layout)[blobKeyOf(layout, condemned)], 1);
}

/// A writer's unfinished part, made durable before a snapshot and alive after the ref logs below that snapshot are
/// cleaned, is in the snapshot's precommits: the rebuild counts its edges as an owner, so a blob it shares with a
/// committed part survives the removal of that part.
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

    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_EQ(rep.live_precommits, 1u);
    EXPECT_EQ(rep.committed_refs, 1u);

    store->dropRef(ns, "committed");
    reclaimingRounds(store, gc, 3);
    EXPECT_TRUE(bodyReads(*backend, layout, shared)) << "a blob the unfinished part names was deleted";
    EXPECT_EQ(adoptedEdges(*backend, layout)[blobKeyOf(layout, shared)], 1);
}

/// The counts of the `ReconcileNamespaceCatalog` row are recorded by a scope guard, where an escaping exception would
/// call `std::terminate`. A memory limit there drops the counts; the row is still emitted and the round commits.
TEST(CASGCRebuildRound, FailedReconcileCountsDoNotEndTheRound)
{
    for (const bool rebuild : {false, true})
    {
        SCOPED_TRACE(rebuild ? "rebuild round" : "regular round");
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
        if (rebuild)
        {
            RebuildReport rep;
            EXPECT_NO_THROW(rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {}));
            EXPECT_TRUE(rep.performed) << rep.refusal;
        }
        else
        {
            EXPECT_NO_THROW(runRegularRoundReclaiming(gc));
        }
        gc.setReconcileMetricsHookForTest({});
        gc.setPhaseSink({});

        EXPECT_EQ(failures, 1u) << "positive control: the counts were recorded";
        EXPECT_GT(decodeGcState(readObj(*backend, layout.gcStateKey())->bytes).round, round_before);
        ASSERT_EQ(reconcile_rows.size(), 1u);
        EXPECT_FALSE(reconcile_rows.front().failed);
        EXPECT_FALSE(reconcile_rows.front().metrics.contains(GcKey::removing_rows_erased));
    }
}

/// A snapshot published while the rebuild replays one life moves that life's checkpoint. Here the writer appends a part,
/// publishes a snapshot over it, the logs below the snapshot are deleted, and the writer appends another part, so a
/// replay that kept its old base would miss records. The rebuild reads that life's checkpoint again and replays it from
/// the new snapshot, up to `kRefReadOnlyRecoveryMaxRestarts` times, and reads no other life again. Its baseline counts
/// every part once, so nothing of an abandoned replay is counted. One more move fails the round with a retry-later
/// error, and the old baseline stays adopted.
TEST(CASGCRebuildRound, SnapshotDuringReplayRetriesThatLifeOnly)
{
    const RootNamespace moved_ns{"test/moved@cas@"};
    const RootNamespace still_ns{"test/still@cas@"};
    const auto moved_blob = [](const String & part) { return "the blob of moved part " + part; };
    struct Outcome
    {
        bool performed = false;
        size_t moves_done = 0;
        uint64_t committed_refs = 0;
        uint64_t edges = 0;
        std::map<String, int64_t> adopted_edges;
        String still_prefix;
        std::map<String, size_t> reads;
        GcState before;
        GcState after;
    };
    const auto run = [&](size_t moves)
    {
        Outcome out;
        auto backend = std::make_shared<SweepReadHookBackend>();
        auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
        const Layout & layout = store->layout();
        publishPart(store, moved_ns, "a", {moved_blob("a")});
        publishPart(store, still_ns, "b", {"the blob of the still table"});
        Gc gc(store, kGc);
        reclaimingRounds(store, gc, 1);
        const NamespaceLifeId moved = lifeOf(*backend, layout, moved_ns);
        const std::optional<uint64_t> life_epoch = decodeRefCkpt(readObj(*backend, layout.refCkptKey(moved))->bytes).life_epoch;
        EXPECT_TRUE(life_epoch.has_value());
        out.still_prefix = layout.namespaceStreamPrefix(lifeOf(*backend, layout, still_ns));

        std::function<void()> move_checkpoint = [&]
        {
            const String n = std::to_string(++out.moves_done);
            publishPart(store, moved_ns, "m" + n, {moved_blob("m" + n)});
            ASSERT_TRUE(store->tryPublishSnapshotAndAdvanceCheckpointOnce(moved_ns));
            const std::optional<RefTxnId> snapshot
                = decodeRefCkpt(readObj(*backend, layout.refCkptKey(moved))->bytes).checkpoint_snapshot_id;
            ASSERT_TRUE(snapshot.has_value());
            {
                OperationForTest op(*backend);
                for (uint64_t sequence = 1; sequence < snapshot->ref_sequence; ++sequence)
                {
                    const String key = layout.refLogKey(moved, RefTxnId{snapshot->writer_epoch, sequence});
                    if ((*op).head(key, Retry::once()))
                        ASSERT_EQ((*op).removeCurrent(key, Retry::once()), Removal::Removed);
                }
            }
            publishPart(store, moved_ns, "n" + n, {moved_blob("n" + n)});
            if (out.moves_done < moves)
                backend->arm(layout.refLogKey(moved, RefTxnId{snapshot->writer_epoch, snapshot->ref_sequence + 1}), 1,
                             move_checkpoint);
        };
        if (moves > 0)
            backend->arm(layout.refLogKey(moved, RefTxnId{life_epoch.value_or(1), 1}), 1, move_checkpoint);

        out.before = decodeGcState(readObj(*backend, layout.gcStateKey())->bytes);
        backend->clearJournal();
        try
        {
            const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
            EXPECT_TRUE(rep.performed) << rep.refusal;
            out.performed = rep.performed;
            out.committed_refs = rep.committed_refs;
            out.edges = rep.edges;
        }
        catch (const DB::Exception & e)
        {
            EXPECT_EQ(e.code(), DB::ErrorCodes::NETWORK_ERROR) << e.message();
        }
        for (const JournalEntry & entry : backend->journal())
            if (entry.verb == JournalVerb::Read)
                for (const String & key : entry.keys)
                    ++out.reads[key];
        out.after = decodeGcState(readObj(*backend, layout.gcStateKey())->bytes);
        if (out.performed)
            out.adopted_edges = adoptedEdges(*backend, layout);
        return out;
    };
    const auto reads_under = [](const Outcome & o, const String & prefix)
    {
        std::map<String, size_t> under;
        for (const auto & [key, count] : o.reads)
            if (key.starts_with(prefix))
                under[key.substr(prefix.size())] = count;
        return under;
    };

    const Outcome unmoved = run(0);
    ASSERT_TRUE(unmoved.performed);
    ASSERT_FALSE(reads_under(unmoved, unmoved.still_prefix).empty());

    const Outcome retried = run(kRefReadOnlyRecoveryMaxRestarts);
    EXPECT_TRUE(retried.performed);
    EXPECT_EQ(retried.moves_done, kRefReadOnlyRecoveryMaxRestarts);
    EXPECT_EQ(reads_under(retried, retried.still_prefix), reads_under(unmoved, unmoved.still_prefix))
        << "the life whose checkpoint did not move was read again";
    EXPECT_GT(retried.after.snap_generation, retried.before.snap_generation);
    const Layout layout("p");
    std::map<String, int64_t> expected{
        {blobKeyOf(layout, moved_blob("a")), 1}, {blobKeyOf(layout, "the blob of the still table"), 1}};
    for (size_t n = 1; n <= kRefReadOnlyRecoveryMaxRestarts; ++n)
    {
        expected[blobKeyOf(layout, moved_blob("m" + std::to_string(n)))] = 1;
        expected[blobKeyOf(layout, moved_blob("n" + std::to_string(n)))] = 1;
    }
    EXPECT_EQ(retried.adopted_edges, expected);
    EXPECT_EQ(retried.committed_refs, expected.size());
    EXPECT_EQ(retried.edges, expected.size());

    const Outcome failed = run(kRefReadOnlyRecoveryMaxRestarts + 1);
    EXPECT_FALSE(failed.performed);
    EXPECT_EQ(failed.moves_done, kRefReadOnlyRecoveryMaxRestarts + 1);
    EXPECT_EQ(failed.after.snap_generation, failed.before.snap_generation);
    EXPECT_EQ(failed.after.snap_attempt, failed.before.snap_attempt);
    EXPECT_EQ(failed.after.round, failed.before.round);
}

/// The leader's own `Gc` remembers where the rotating intent creates and redeletes of its last round stopped. A rebuild
/// replaces the queues those positions point into, so the first regular round after it starts the new queues from their
/// first key. Here the stale position lies above the only key of the new queue, which a round resuming there skips.
TEST(CASGCRebuildRound, SameGcStartsTheNewQueuesFromTheirStartAfterItsOwnRebuild)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0};
    config.gc_round_intent_create_budget = 1;
    config.gc_round_redelete_budget = 1;
    auto store = Pool::open(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"test/queues@cas@"};

    /// Three blobs in key order: the new queue's only key sorts before both keys of the old queue.
    std::vector<String> payloads;
    for (int i = 0; i < 3; ++i)
        payloads.push_back("a blob of the queue test " + std::to_string(i));
    std::sort(payloads.begin(), payloads.end(), [](const String & l, const String & r) { return idOf(l) < idOf(r); });
    const String & fresh = payloads[0];
    publishPart(store, ns, "fresh", {fresh});
    publishPart(store, ns, "old_low", {payloads[1]});
    publishPart(store, ns, "old_high", {payloads[2]});
    Gc gc(store, kGc);
    reclaimingRounds(store, gc, 1);

    store->dropRef(ns, "old_low");
    store->dropRef(ns, "old_high");
    bool both_set = false;
    for (int round = 0; round < 4 && !both_set; ++round)
    {
        reclaimingRounds(store, gc, 1);
        const auto [creates, redeletes] = gc.resumePositionsForTest();
        both_set = creates.has_value() && redeletes.has_value();
    }
    ASSERT_TRUE(both_set) << "the old queues must leave both resume positions set";
    ASSERT_GT(gc.resumePositionsForTest().first->second, idOf(fresh));

    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_FALSE(gc.resumePositionsForTest().first.has_value());
    EXPECT_FALSE(gc.resumePositionsForTest().second.has_value());

    store->dropRef(ns, "fresh");
    reclaimingRounds(store, gc, 1);
    const std::optional<String> intent = intentKeyOfCurrentBody(*backend, layout, idOf(fresh));
    ASSERT_TRUE(intent.has_value());
    EXPECT_TRUE(objectPresent(*backend, *intent)) << "the first round after the rebuild skipped the first key of the new queue";
    EXPECT_TRUE(runRoundsUntilAbsent(store, gc, *backend, layout, u128Of(fresh)));
}

/// Pins of the owned path of the rebuild: each part below is named by a ref log, as a committed part or a precommit,
/// which the rebuild replays or the next regular round folds.

namespace
{

std::vector<ManifestEntry> blobEntriesOf(const std::vector<String> & payloads)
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
    return entries;
}

PartWriteTxnPtr beginBuild(const PoolPtr & store, const RootNamespace & ns, const String & ref_name)
{
    PartWriteInfo info;
    info.intended_ref = ns.string() + "/" + ref_name;
    return store->beginPartWrite(info);
}

/// Reads stay on the round thread, so a hook armed on a manifest read runs between two steps of the rebuild.
PoolPtr openSequentialPool(const std::shared_ptr<SweepReadHookBackend> & backend)
{
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0};
    config.gc_io_concurrency = 1;
    return Pool::open(backend, config);
}

/// The part `ns/ref_name` resolves, its manifest names exactly `payloads`, and every body reads.
bool partReadsBack(const PoolPtr & store, Backend & backend, const RootNamespace & ns, const String & ref_name,
                   const std::vector<String> & payloads)
{
    const auto resolved = store->resolveRef(ns, ref_name);
    if (!resolved)
        return false;
    const PartManifest manifest = store->readManifest(resolved->manifest_id);
    if (manifest.entries.size() != payloads.size())
        return false;
    return std::all_of(payloads.begin(), payloads.end(),
                       [&](const String & payload) { return bodyReads(backend, store->layout(), payload); });
}

std::map<String, int64_t> edgesOf(const Layout & layout, const std::map<String, int64_t> & by_payload)
{
    std::map<String, int64_t> edges;
    for (const auto & [payload, count] : by_payload)
        edges[blobKeyOf(layout, payload)] = count;
    return edges;
}

}

/// A committed part of a life no writer touches during the rebuild is counted by the replay of its ref log.
TEST(CASGCRebuildRound, CommittedPartOfAQuietLifeIsCountedByTheReplay)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const RootNamespace ns{"test/quiet@cas@"};
    const String shared = "a blob both parts of the quiet table name";
    const String only_b = "a blob only part b of the quiet table names";
    publishPart(store, ns, "a", {shared});
    publishPart(store, ns, "b", {shared, only_b});
    Gc gc(store, kGc);
    reclaimingRounds(store, gc, 2);

    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_EQ(rep.committed_refs, 2u);
    EXPECT_EQ(adoptedEdges(*backend, layout), edgesOf(layout, {{shared, 2}, {only_b, 1}}));

    store->dropRef(ns, "a");
    reclaimingRounds(store, gc, 3);
    EXPECT_TRUE(partReadsBack(store, *backend, ns, "b", {shared, only_b}));
    EXPECT_EQ(adoptedEdges(*backend, layout), edgesOf(layout, {{shared, 1}, {only_b, 1}}));
}

/// A part committed after the rebuild replayed its life, while the rebuild reads that life's manifests, is counted by
/// the regular round that folds the records above the rebuilt cursor.
TEST(CASGCRebuildRound, PartCommittedWhileTheRebuildReadsItsLifeIsCountedByTheNextRound)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openSequentialPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"test/busy@cas@"};
    const String shared = "a blob both parts of the busy table name";
    const String only_b = "a blob only the part committed during the rebuild names";
    const ManifestId a = publishPart(store, ns, "a", {shared});
    Gc gc(store, kGc);
    reclaimingRounds(store, gc, 2);

    backend->arm(layout.manifestKey(a), 1, [&] { publishPart(store, ns, "b", {shared, only_b}); });
    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(backend->didFire());
    ASSERT_TRUE(rep.performed) << rep.refusal;
    ASSERT_EQ(rep.committed_refs, 1u) << "part b must land after the replay of its life";

    reclaimingRounds(store, gc, 1);
    EXPECT_EQ(adoptedEdges(*backend, layout), edgesOf(layout, {{shared, 2}, {only_b, 1}}));
    store->dropRef(ns, "a");
    reclaimingRounds(store, gc, 3);
    EXPECT_TRUE(partReadsBack(store, *backend, ns, "b", {shared, only_b}));
    EXPECT_EQ(adoptedEdges(*backend, layout), edgesOf(layout, {{shared, 1}, {only_b, 1}}));
}

/// A build whose precommit is durable, whose manifest is written and one of whose blobs is uploaded is counted by the
/// rebuild as a live precommit. The blob it shares with a committed part survives the removal of that part and the
/// rounds after it, the first of which runs the orphan manifest sweep, and the part the build commits reads back.
TEST(CASGCRebuildRound, BuildInProgressAcrossTheRebuildCommitsIntact)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const RootNamespace ns{"test/in_progress@cas@"};
    const String shared = "a blob the build in progress shares with a committed part";
    const String uploaded = "a blob the build in progress uploaded before the rebuild";
    const String later = "a blob the build in progress uploads after the rebuild";
    publishPart(store, ns, "x", {shared});
    Gc gc(store, kGc);
    reclaimingRounds(store, gc, 1);

    auto build = beginBuild(store, ns, "pending");
    const ManifestId id = build->stageManifest(blobEntriesOf({shared, uploaded, later}));
    build->precommitAdd(ns, "pending", id);
    build->putBlob(idOf(uploaded), BlobSource::fromString(uploaded));
    reclaimingRounds(store, gc, 1);

    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_EQ(rep.live_precommits, 1u);
    EXPECT_EQ(rep.committed_refs, 1u);
    EXPECT_EQ(adoptedEdges(*backend, layout), edgesOf(layout, {{shared, 2}, {uploaded, 1}, {later, 1}}));

    store->dropRef(ns, "x");
    reclaimingRounds(store, gc, 8);
    EXPECT_NE(decodeGcState(readObj(*backend, layout.gcStateKey())->bytes).orphan_manifest_sweep_completed_at_ms, 0u)
        << "the orphan manifest sweep must have run";
    EXPECT_TRUE(bodyReads(*backend, layout, shared)) << "a blob the build in progress names was deleted";
    EXPECT_TRUE(bodyReads(*backend, layout, uploaded)) << "a blob the build in progress uploaded was deleted";

    build->putBlob(idOf(shared), BlobSource::fromString(shared));
    build->putBlob(idOf(later), BlobSource::fromString(later));
    ASSERT_TRUE(build->promote(ns, "pending", build->buildId(), id));
    reclaimingRounds(store, gc, 8);
    EXPECT_TRUE(partReadsBack(store, *backend, ns, "pending", {shared, uploaded, later}));
    EXPECT_EQ(adoptedEdges(*backend, layout), edgesOf(layout, {{shared, 1}, {uploaded, 1}, {later, 1}}));
}

/// A build that wrote its manifest before the rebuild and appends its precommit after the rebuild replayed its life is
/// counted by the regular round that folds that precommit.
TEST(CASGCRebuildRound, ManifestWrittenBeforeTheRebuildIsCountedWhenItsPrecommitIsFolded)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openSequentialPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"test/staged@cas@"};
    const String shared = "a blob the staged build shares with a committed part";
    const String own = "a blob only the staged build names";
    const ManifestId x = publishPart(store, ns, "x", {shared});
    Gc gc(store, kGc);
    reclaimingRounds(store, gc, 2);

    auto build = beginBuild(store, ns, "staged");
    const ManifestId id = build->stageManifest(blobEntriesOf({shared, own}));
    backend->arm(layout.manifestKey(x), 1, [&] { build->precommitAdd(ns, "staged", id); });
    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(backend->didFire());
    ASSERT_TRUE(rep.performed) << rep.refusal;
    ASSERT_EQ(rep.live_precommits, 0u) << "the precommit must land after the replay of its life";

    build->putBlob(idOf(shared), BlobSource::fromString(shared));
    build->putBlob(idOf(own), BlobSource::fromString(own));
    ASSERT_TRUE(build->promote(ns, "staged", build->buildId(), id));
    reclaimingRounds(store, gc, 1);
    EXPECT_EQ(adoptedEdges(*backend, layout), edgesOf(layout, {{shared, 2}, {own, 1}}));

    store->dropRef(ns, "x");
    reclaimingRounds(store, gc, 3);
    EXPECT_TRUE(partReadsBack(store, *backend, ns, "staged", {shared, own}));
    EXPECT_EQ(adoptedEdges(*backend, layout), edgesOf(layout, {{shared, 1}, {own, 1}}));
}

/// A build that wrote its manifest before the rebuild names a blob whose only part is removed after it. The rebuild does
/// not count the manifest, so a regular round condemns the blob. The build then appends its precommit and uploads: it
/// meets the deletion intent and publishes the body again, and the part it commits reads back.
TEST(CASGCRebuildRound, ManifestWrittenBeforeTheRebuildOverABlobThatLostItsLastPart)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const RootNamespace ns{"test/staged_over_removed@cas@"};
    const String shared = "a blob whose committed part is removed before the staged build precommits";
    publishPart(store, ns, "anchor", {"the anchor's blob"});
    publishPart(store, ns, "x", {shared});
    Gc gc(store, kGc);
    reclaimingRounds(store, gc, 2);

    auto build = beginBuild(store, ns, "staged");
    const ManifestId id = build->stageManifest(blobEntriesOf({shared}));
    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;

    store->dropRef(ns, "x");
    for (int round = 0; round < 3 && !hasCondemnedRowFor(*backend, layout, shared); ++round)
        reclaimingRounds(store, gc, 1);
    ASSERT_TRUE(hasCondemnedRowFor(*backend, layout, shared)) << "the staged manifest must not keep the blob referenced";
    const auto condemned_intent = intentKeyOfCurrentBody(*backend, layout, idOf(shared));
    ASSERT_TRUE(condemned_intent.has_value());
    ASSERT_TRUE(objectPresent(*backend, *condemned_intent));

    build->precommitAdd(ns, "staged", id);
    build->putBlob(idOf(shared), BlobSource::fromString(shared));
    ASSERT_NE(intentKeyOfCurrentBody(*backend, layout, idOf(shared)), condemned_intent)
        << "the upload must publish a new body over the condemned one";
    ASSERT_TRUE(build->promote(ns, "staged", build->buildId(), id));
    reclaimingRounds(store, gc, 8);
    EXPECT_TRUE(partReadsBack(store, *backend, ns, "staged", {shared}));
    EXPECT_EQ(adoptedEdges(*backend, layout)[blobKeyOf(layout, shared)], 1);
}

/// A part moved between two tables after the rebuild replayed the destination and before it replayed the source. Over
/// a lost state both lives are counted at their chain ends: the source's replay sees the removal, and the destination's
/// new part is counted by the next regular round. Over the adopted seal the part is counted in its source at the
/// adopted cursor, and the next round folds the move. Either way it is counted once after that round.
TEST(CASGCRebuildRound, PartMovedBetweenTheReplaysOfItsTwoTablesIsCountedByTheNextRound)
{
    for (const bool lose_state : {true, false})
    {
        SCOPED_TRACE(lose_state ? "gc/state lost" : "gc/state adopted");
        auto backend = std::make_shared<SweepReadHookBackend>();
        auto store = openSequentialPool(backend);
        const Layout & layout = store->layout();
        const RootNamespace one{"test/move_one@cas@"};
        const RootNamespace two{"test/move_two@cas@"};
        const String moved = "the blob of the moved part";
        publishPart(store, one, "anchor", {"the blob of table one's own part"});
        publishPart(store, two, "anchor", {"the blob of table two's own part"});
        /// The rebuild replays lives in the order of their ids: the destination is the one replayed first.
        const bool one_first = lifeOf(*backend, layout, one).incarnation < lifeOf(*backend, layout, two).incarnation;
        const RootNamespace & destination = one_first ? one : two;
        const RootNamespace & source = one_first ? two : one;
        publishPart(store, source, "p", {moved});
        Gc gc(store, kGc);
        reclaimingRounds(store, gc, 2);
        if (lose_state)
        {
            OperationForTest op(*backend);
            ASSERT_EQ((*op).removeCurrent(layout.gcStateKey(), Retry::standard()), Removal::Removed);
        }

        /// The order of a move: the destination publishes its part, then the source drops its own.
        const NamespaceLifeId source_life = lifeOf(*backend, layout, source);
        const std::optional<uint64_t> source_epoch = decodeRefCkpt(readObj(*backend, layout.refCkptKey(source_life))->bytes).life_epoch;
        ASSERT_TRUE(source_epoch.has_value());
        backend->arm(layout.refLogKey(source_life, RefTxnId{*source_epoch, 1}), 1, [&]
        {
            publishPart(store, destination, "p", {moved});
            store->dropRef(source, "p");
        });
        const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
        ASSERT_TRUE(backend->didFire());
        ASSERT_TRUE(rep.performed) << rep.refusal;
        if (lose_state)
            ASSERT_EQ(rep.committed_refs, 2u) << "the move must fall between the replay of the destination and of the source";
        else
            EXPECT_EQ(rep.committed_refs, 3u) << "the moved part is not counted once, in its source at the adopted cursor";

        reclaimingRounds(store, gc, 1);
        EXPECT_EQ(adoptedEdges(*backend, layout), edgesOf(layout, {{"the blob of table one's own part", 1},
                                                                   {"the blob of table two's own part", 1}, {moved, 1}}));
        reclaimingRounds(store, gc, 3);
        EXPECT_TRUE(partReadsBack(store, *backend, destination, "p", {moved}));

        store->dropRef(destination, "p");
        EXPECT_TRUE(runRoundsUntilAbsent(store, gc, *backend, layout, u128Of(moved)));
    }
}

namespace
{

/// Fences the mount lease of `server_root`, as GC fences an expired one, so the pool's next remount takes a new epoch.
void fenceOutMount(Backend & backend, const Layout & layout, const String & server_root)
{
    OperationForTest op(backend);
    const String key = layout.mountKey(server_root);
    const auto got = (*op).read(key, Retry::standard());
    ASSERT_TRUE(got.has_value());
    MountLease lease = decodeMountLease(got->bytes);
    lease.gc_fenced = true;
    lease.seq += 1;
    ASSERT_TRUE(std::holds_alternative<Committed>((*op).replace(key, encodeMountLease(lease), got->etag, Retry::standard())));
}

}

/// A build in progress across the rebuild whose server loses its mount and remounts under a new epoch never commits.
/// The next write to its table removes its precommit; regular rounds then reclaim the blob only it named and its
/// manifest, and keep the blob a committed part shares with it.
TEST(CASGCRebuildRound, BuildOfAWriterThatLostItsMountIsReclaimedAfterTheRebuild)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const RootNamespace ns{"test/lost_writer@cas@"};
    const String shared = "a blob the lost build shares with a committed part";
    const String own = "a blob only the lost build names";
    publishPart(store, ns, "x", {shared});
    auto build = beginBuild(store, ns, "lost");
    const ManifestId id = build->stageManifest(blobEntriesOf({shared, own}));
    build->precommitAdd(ns, "lost", id);
    build->putBlob(idOf(own), BlobSource::fromString(own));
    build->putBlob(idOf(shared), BlobSource::fromString(shared));
    Gc gc(store, kGc);
    reclaimingRounds(store, gc, 1);

    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_EQ(rep.live_precommits, 1u);
    EXPECT_EQ(adoptedEdges(*backend, layout), edgesOf(layout, {{shared, 2}, {own, 1}}));

    fenceOutMount(*backend, layout, "test");
    ASSERT_TRUE(store->tryRemountOnce());
    try
    {
        build->promote(ns, "lost", build->buildId(), id);
        ADD_FAILURE() << "the build of the superseded mount committed";
    }
    catch (const DB::Exception & e)
    {
        EXPECT_EQ(e.code(), DB::ErrorCodes::NETWORK_ERROR) << e.message();
        EXPECT_NE(e.message().find("belongs to a superseded mount incarnation"), String::npos) << e.message();
    }
    build.reset();
    const String after = "the blob of a part written after the remount";
    publishPart(store, ns, "y", {after});

    EXPECT_TRUE(runRoundsUntilAbsent(store, gc, *backend, layout, u128Of(own)));
    reclaimingRounds(store, gc, 3);
    EXPECT_FALSE(readObj(*backend, layout.manifestKey(id)).has_value()) << "the lost build's manifest was not reclaimed";
    EXPECT_TRUE(partReadsBack(store, *backend, ns, "x", {shared}));
    EXPECT_TRUE(partReadsBack(store, *backend, ns, "y", {after}));
    EXPECT_EQ(adoptedEdges(*backend, layout), edgesOf(layout, {{shared, 1}, {after, 1}}));
}

namespace
{

RefTxnId adoptedCursorOf(Backend & backend, const Layout & layout, const NamespaceLifeId & life)
{
    return adoptedSeal(backend, layout).ref_lives.at(life.incarnation).coverage.last_folded_ref_id;
}

}

/// A part removed after the last fold, with a snapshot published above the removal: the state at the adopted cursor
/// has no base, so the rebuild derives it backwards from the chain end. The life keeps its cursor and the next folds
/// reclaim the removed part, as without a rebuild.
TEST(CASGCRebuildRound, RemovalAboveTheParentCursorIsReclaimedWhenTheSnapshotIsAboveIt)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const RootNamespace ns{"test/snapshot_above@cas@"};
    const String shared = "a blob both parts name";
    const String gone = "a blob only the removed part names";
    publishPart(store, ns, "kept", {shared});
    const ManifestId removed = publishPart(store, ns, "removed", {shared, gone});
    Gc gc(store, kGc);
    reclaimingRounds(store, gc, 1);
    const NamespaceLifeId life = lifeOf(*backend, layout, ns);
    const RefTxnId cursor = adoptedCursorOf(*backend, layout, life);

    store->dropRef(ns, "removed");
    ASSERT_TRUE(store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns));
    const RefCkpt ckpt = decodeRefCkpt(readObj(*backend, layout.refCkptKey(life))->bytes);
    ASSERT_TRUE(ckpt.checkpoint_snapshot_id.has_value());
    ASSERT_LT(cursor, *ckpt.checkpoint_snapshot_id) << "positive control: the snapshot is above the adopted cursor";

    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_EQ(adoptedCursorOf(*backend, layout, life), cursor);
    EXPECT_EQ(adoptedEdges(*backend, layout), edgesOf(layout, {{shared, 2}, {gone, 1}}))
        << "the rebuilt baseline does not describe the owners at the adopted cursor";

    EXPECT_TRUE(runRoundsUntilAbsent(store, gc, *backend, layout, u128Of(gone)));
    EXPECT_FALSE(readObj(*backend, layout.manifestKey(removed)).has_value()) << "the removed part's manifest is never deleted";
    EXPECT_TRUE(partReadsBack(store, *backend, ns, "kept", {shared}));
    EXPECT_EQ(adoptedEdges(*backend, layout), edgesOf(layout, {{shared, 1}}));
}

/// The record right after one life's adopted cursor does not decode. A snapshot above it lets the replay of that life
/// succeed, but the records after the cursor cannot be read, so that life is rebuilt at the end of its chain. Another
/// life of the same rebuild keeps its adopted cursor, and its removed part is still reclaimed.
TEST(CASGCRebuildRound, UnreadableRecordAboveTheCursorRebuildsThatLifeAtTheChainEnd)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const RootNamespace bad_ns{"test/unreadable@cas@"};
    const RootNamespace good_ns{"test/readable@cas@"};
    const String bad_kept = "the blob of the kept part of the unreadable table";
    const String later = "the blob of a part the unreadable table commits after the removal";
    const String good_shared = "a blob both parts of the readable table name";
    const String good_gone = "a blob only the removed part of the readable table names";
    publishPart(store, bad_ns, "kept", {bad_kept});
    publishPart(store, bad_ns, "removed", {"the blob of the removed part of the unreadable table"});
    publishPart(store, good_ns, "kept", {good_shared});
    const ManifestId good_removed = publishPart(store, good_ns, "removed", {good_shared, good_gone});
    Gc gc(store, kGc);
    reclaimingRounds(store, gc, 1);
    const NamespaceLifeId bad_life = lifeOf(*backend, layout, bad_ns);
    const NamespaceLifeId good_life = lifeOf(*backend, layout, good_ns);
    const RefTxnId bad_cursor = adoptedCursorOf(*backend, layout, bad_life);
    const RefTxnId good_cursor = adoptedCursorOf(*backend, layout, good_life);

    store->dropRef(bad_ns, "removed");
    publishPart(store, bad_ns, "later", {later});
    ASSERT_TRUE(store->tryPublishSnapshotAndAdvanceCheckpointOnce(bad_ns));
    store->dropRef(good_ns, "removed");
    const RefTxnId unreadable{bad_cursor.writer_epoch, bad_cursor.ref_sequence + 1};
    {
        OperationForTest op(*backend);
        const auto record = (*op).read(layout.refLogKey(bad_life, unreadable), Retry::standard());
        ASSERT_TRUE(record.has_value()) << "positive control: the removal is the record after the cursor";
        ASSERT_TRUE(std::holds_alternative<Committed>(
            (*op).replace(layout.refLogKey(bad_life, unreadable), "not a ref log record", record->etag, Retry::once())));
    }
    const RefCkpt ckpt = decodeRefCkpt(readObj(*backend, layout.refCkptKey(bad_life))->bytes);
    ASSERT_TRUE(ckpt.checkpoint_snapshot_id.has_value());
    ASSERT_LT(unreadable, *ckpt.checkpoint_snapshot_id) << "positive control: the replay starts above the unreadable record";

    ScopedLogCapture capture("CasGc", "information");
    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_EQ(capture.count("namespace 'test/unreadable@cas@' is rebuilt at the end of its ref chain"), 1u) << capture.captured();
    EXPECT_EQ(capture.count("not compared"), 1u) << "the two lives are counted at different cuts: " << capture.captured();
    EXPECT_LT(bad_cursor, adoptedCursorOf(*backend, layout, bad_life)) << "the unreadable life was not rebuilt at its chain end";
    EXPECT_EQ(adoptedCursorOf(*backend, layout, good_life), good_cursor) << "the readable life left its adopted cursor";

    const RoundReport next = runRegularRoundReclaiming(gc);
    EXPECT_EQ(next.namespaces_held, 0u);
    EXPECT_TRUE(runRoundsUntilAbsent(store, gc, *backend, layout, u128Of(good_gone)));
    EXPECT_FALSE(readObj(*backend, layout.manifestKey(good_removed)).has_value());
    EXPECT_TRUE(partReadsBack(store, *backend, good_ns, "kept", {good_shared}));
    EXPECT_TRUE(partReadsBack(store, *backend, bad_ns, "kept", {bad_kept}));
    EXPECT_TRUE(partReadsBack(store, *backend, bad_ns, "later", {later}));
}

namespace
{

void spoilRecord(Backend & backend, const Layout & layout, const NamespaceLifeId & life, const RefTxnId & id)
{
    OperationForTest op(backend);
    const auto record = (*op).read(layout.refLogKey(life, id), Retry::standard());
    ASSERT_TRUE(record.has_value()) << "no record at " << layout.refLogKey(life, id);
    ASSERT_TRUE(std::holds_alternative<Committed>(
        (*op).replace(layout.refLogKey(life, id), "not a ref log record", record->etag, Retry::once())));
}

bool objectAt(Backend & backend, const String & key)
{
    return readObj(backend, key).has_value();
}

}

/// One blob is named by two tables, and both change it after the last fold. The record after one table's cursor does
/// not decode, so that table is counted at the end of its chain while the other keeps its adopted cursor. The blob's
/// edges follow each table's own cut, it survives every round while a part names it, and it is reclaimed once none does.
TEST(CASGCRebuildRound, BlobSharedByTablesAtDifferentCutsIsKeptWhileAPartNamesIt)
{
    for (const bool chain_end_table_adds : {true, false})
    {
        SCOPED_TRACE(chain_end_table_adds ? "the chain-end table adds the blob, the other removes it"
                                          : "the chain-end table removes the blob, the other adds it");
        auto backend = std::make_shared<SweepReadHookBackend>();
        auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
        const Layout & layout = store->layout();
        const RootNamespace end_ns{"test/chain_end@cas@"};
        const RootNamespace cursor_ns{"test/at_cursor@cas@"};
        const String shared = "the blob both tables name";
        const String end_kept = "the blob of the kept part of the chain-end table";
        const String end_filler = "the blob of the first part after the cursor of the chain-end table";
        const String cursor_kept = "the blob of the kept part of the table at its cursor";
        const RootNamespace & adder = chain_end_table_adds ? end_ns : cursor_ns;
        const RootNamespace & remover = chain_end_table_adds ? cursor_ns : end_ns;
        publishPart(store, end_ns, "kept", {end_kept});
        publishPart(store, cursor_ns, "kept", {cursor_kept});
        publishPart(store, remover, "shared", {shared});
        Gc gc(store, kGc);
        reclaimingRounds(store, gc, 1);
        const NamespaceLifeId end_life = lifeOf(*backend, layout, end_ns);
        const NamespaceLifeId cursor_life = lifeOf(*backend, layout, cursor_ns);
        const RefTxnId end_cursor = adoptedCursorOf(*backend, layout, end_life);
        const RefTxnId cursor_cursor = adoptedCursorOf(*backend, layout, cursor_life);

        publishPart(store, end_ns, "filler", {end_filler});
        publishPart(store, adder, "shared", {shared});
        store->dropRef(remover, "shared");
        ASSERT_TRUE(store->tryPublishSnapshotAndAdvanceCheckpointOnce(end_ns));
        const RefTxnId unreadable{end_cursor.writer_epoch, end_cursor.ref_sequence + 1};
        spoilRecord(*backend, layout, end_life, unreadable);
        const RefCkpt ckpt = decodeRefCkpt(readObj(*backend, layout.refCkptKey(end_life))->bytes);
        ASSERT_TRUE(ckpt.checkpoint_snapshot_id.has_value());
        ASSERT_LT(unreadable, *ckpt.checkpoint_snapshot_id) << "positive control: the replay starts above the unreadable record";

        ScopedLogCapture capture("CasGc", "information");
        const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
        ASSERT_TRUE(rep.performed) << rep.refusal;
        EXPECT_EQ(capture.count("namespace 'test/chain_end@cas@' is rebuilt at the end of its ref chain"), 1u) << capture.captured();
        EXPECT_EQ(capture.count("is rebuilt at the end of its ref chain"), 1u) << capture.captured();
        EXPECT_LT(end_cursor, adoptedCursorOf(*backend, layout, end_life));
        EXPECT_EQ(adoptedCursorOf(*backend, layout, cursor_life), cursor_cursor);
        /// The adding table's cut names the blob only when it is the chain end; the removing table's only at its cursor.
        std::map<String, int64_t> rebuilt = {{end_kept, 1}, {end_filler, 1}, {cursor_kept, 1}};
        if (chain_end_table_adds)
            rebuilt[shared] = 2;
        EXPECT_EQ(adoptedEdges(*backend, layout), edgesOf(layout, rebuilt));

        reclaimingRounds(store, gc, 1);
        EXPECT_EQ(adoptedEdges(*backend, layout), edgesOf(layout, {{end_kept, 1}, {end_filler, 1}, {cursor_kept, 1}, {shared, 1}}));
        reclaimingRounds(store, gc, 8);
        EXPECT_TRUE(partReadsBack(store, *backend, adder, "shared", {shared})) << "a blob a live part names was deleted";

        store->dropRef(adder, "shared");
        EXPECT_TRUE(runRoundsUntilAbsent(store, gc, *backend, layout, u128Of(shared)));
        EXPECT_TRUE(partReadsBack(store, *backend, end_ns, "kept", {end_kept}));
        EXPECT_TRUE(partReadsBack(store, *backend, end_ns, "filler", {end_filler}));
        EXPECT_TRUE(partReadsBack(store, *backend, cursor_ns, "kept", {cursor_kept}));
    }
}

/// The writer remounts after the last fold, so the records after the adopted cursor start a new epoch. The rebuild
/// keeps the table at its cursor, and the part written and removed in the new epoch is reclaimed.
TEST(CASGCRebuildRound, EpochChangeAfterTheCursorKeepsTheTableAtItsCursor)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const RootNamespace ns{"test/remounted@cas@"};
    const String kept = "the blob of the part kept across the remount";
    const String gone = "the blob of the part written and removed after the remount";
    publishPart(store, ns, "kept", {kept});
    Gc gc(store, kGc);
    reclaimingRounds(store, gc, 1);
    const NamespaceLifeId life = lifeOf(*backend, layout, ns);
    const RefTxnId cursor = adoptedCursorOf(*backend, layout, life);

    fenceOutMount(*backend, layout, "test");
    ASSERT_TRUE(store->tryRemountOnce());
    const ManifestId removed = publishPart(store, ns, "removed", {kept, gone});
    store->dropRef(ns, "removed");
    bool later_epoch = false;
    {
        OperationForTest op(*backend);
        (*op).forEachListedKey(layout.namespaceStreamRootPrefix(), [&](const ListedKey & k)
        {
            if (const auto parsed = layout.parseRefObjectKey(k.key); parsed && parsed->kind == RefObjectKind::Log
                && parsed->life_id == life.incarnation && parsed->txn_id.writer_epoch > cursor.writer_epoch)
                later_epoch = true;
            return true;
        }, Retry::standard());
    }
    ASSERT_TRUE(later_epoch) << "positive control: the records after the cursor are in a later epoch";

    ScopedLogCapture capture("CasGc", "information");
    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_EQ(capture.count("is rebuilt at the end of its ref chain"), 0u) << capture.captured();
    EXPECT_EQ(adoptedCursorOf(*backend, layout, life), cursor);
    EXPECT_EQ(adoptedEdges(*backend, layout), edgesOf(layout, {{kept, 1}}));

    EXPECT_TRUE(runRoundsUntilAbsent(store, gc, *backend, layout, u128Of(gone)));
    EXPECT_FALSE(objectAt(*backend, layout.manifestKey(removed))) << "the removed part's manifest is never deleted";
    EXPECT_TRUE(partReadsBack(store, *backend, ns, "kept", {kept}));
}

/// The record at the adopted cursor is absent and a snapshot lies above that cursor. The rebuild finds the cursor's
/// successor through the snapshot, as the fold does, so it keeps the table at its cursor, and the part removed after
/// the cursor is reclaimed.
TEST(CASGCRebuildRound, AbsentRecordAtTheCursorBelowASnapshotKeepsTheTableAtItsCursor)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const RootNamespace ns{"test/cleaned@cas@"};
    const String kept = "the blob of the kept part of the cleaned table";
    const String gone = "the blob only the removed part of the cleaned table names";
    publishPart(store, ns, "kept", {kept});
    const ManifestId removed = publishPart(store, ns, "removed", {kept, gone});
    Gc gc(store, kGc);
    reclaimingRounds(store, gc, 1);
    const NamespaceLifeId life = lifeOf(*backend, layout, ns);
    const RefTxnId cursor = adoptedCursorOf(*backend, layout, life);

    store->dropRef(ns, "removed");
    ASSERT_TRUE(store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns));
    const RefCkpt ckpt = decodeRefCkpt(readObj(*backend, layout.refCkptKey(life))->bytes);
    ASSERT_TRUE(ckpt.checkpoint_snapshot_id.has_value());
    ASSERT_LT(cursor, *ckpt.checkpoint_snapshot_id) << "positive control: the snapshot is above the adopted cursor";
    {
        OperationForTest op(*backend);
        ASSERT_EQ((*op).removeCurrent(layout.refLogKey(life, cursor), Retry::standard()), Removal::Removed);
    }

    ScopedLogCapture capture("CasGc", "information");
    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_EQ(capture.count("is rebuilt at the end of its ref chain"), 0u) << capture.captured();
    EXPECT_EQ(adoptedCursorOf(*backend, layout, life), cursor);
    EXPECT_EQ(adoptedEdges(*backend, layout), edgesOf(layout, {{kept, 2}, {gone, 1}}));

    EXPECT_TRUE(runRoundsUntilAbsent(store, gc, *backend, layout, u128Of(gone)));
    EXPECT_FALSE(objectAt(*backend, layout.manifestKey(removed))) << "the removed part's manifest is never deleted";
    EXPECT_TRUE(partReadsBack(store, *backend, ns, "kept", {kept}));
    EXPECT_EQ(adoptedEdges(*backend, layout), edgesOf(layout, {{kept, 1}}));
}

/// A writer publishes a snapshot after the rebuild replayed its table and before the rebuild walks the records after
/// the adopted cursor. Its logs stay, so the walk reaches the replay's end: the table keeps its cursor, and the part
/// removed after it is reclaimed.
TEST(CASGCRebuildRound, CheckpointAdvancedBetweenTheReplayAndTheWindowWalkKeepsTheTableAtItsCursor)
{
    const RootNamespace ns{"test/advanced@cas@"};
    const String kept = "the blob of the kept part of the advanced table";
    const String gone = "the blob only the removed part of the advanced table names";
    struct Seeded
    {
        std::shared_ptr<SweepReadHookBackend> backend = std::make_shared<SweepReadHookBackend>();
        PoolPtr store;
        std::unique_ptr<Gc> gc;
        std::optional<NamespaceLifeId> life;
        RefTxnId cursor;
        std::optional<ManifestId> removed;
    };
    const auto seed = [&]
    {
        Seeded s;
        s.store = openSequentialPool(s.backend);
        publishPart(s.store, ns, "kept", {kept});
        s.removed = publishPart(s.store, ns, "removed", {kept, gone});
        s.gc = std::make_unique<Gc>(s.store, kGc);
        reclaimingRounds(s.store, *s.gc, 1);
        s.life = lifeOf(*s.backend, s.store->layout(), ns);
        s.cursor = adoptedCursorOf(*s.backend, s.store->layout(), *s.life);
        s.store->dropRef(ns, "removed");
        return s;
    };
    /// The walk's first read is the record at the cursor, and it is the last read of that key: count them on a twin pool.
    const auto reads_of = [](const std::vector<JournalEntry> & journal, const String & key)
    {
        size_t n = 0;
        for (const JournalEntry & entry : journal)
            if (entry.verb == JournalVerb::Read)
                n += std::count(entry.keys.begin(), entry.keys.end(), key);
        return n;
    };
    size_t cursor_reads = 0;
    size_t checkpoint_reads = 0;
    {
        Seeded twin = seed();
        const Layout & layout = twin.store->layout();
        twin.backend->clearJournal();
        ASSERT_TRUE(twin.gc->runRebuildRound(/*force*/ true, {}, nullptr, {}).performed);
        cursor_reads = reads_of(twin.backend->journal(), layout.refLogKey(*twin.life, twin.cursor));
        checkpoint_reads = reads_of(twin.backend->journal(), layout.refCkptKey(*twin.life));
    }
    ASSERT_GT(cursor_reads, 0u);

    Seeded s = seed();
    const Layout & layout = s.store->layout();
    const RefCkpt before = decodeRefCkpt(readObj(*s.backend, layout.refCkptKey(*s.life))->bytes);
    size_t checkpoint_reads_before_the_advance = 0;
    s.backend->arm(layout.refLogKey(*s.life, s.cursor), cursor_reads, [&]
    {
        checkpoint_reads_before_the_advance = reads_of(s.backend->journal(), layout.refCkptKey(*s.life));
        EXPECT_TRUE(s.store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns));
    });
    s.backend->clearJournal();
    ScopedLogCapture capture("CasGc", "information");
    const RebuildReport rep = s.gc->runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(s.backend->didFire());
    ASSERT_TRUE(rep.performed) << rep.refusal;
    const RefCkpt after = decodeRefCkpt(readObj(*s.backend, layout.refCkptKey(*s.life))->bytes);
    ASSERT_NE(after.checkpoint_snapshot_id, before.checkpoint_snapshot_id) << "positive control: the checkpoint did not advance";
    EXPECT_EQ(checkpoint_reads_before_the_advance, checkpoint_reads)
        << "the advance landed before the rebuild's last read of the checkpoint, so before the replay ended";
    EXPECT_EQ(capture.count("is rebuilt at the end of its ref chain"), 0u) << capture.captured();
    EXPECT_EQ(adoptedCursorOf(*s.backend, layout, *s.life), s.cursor);
    EXPECT_EQ(adoptedEdges(*s.backend, layout), edgesOf(layout, {{kept, 2}, {gone, 1}}));

    EXPECT_TRUE(runRoundsUntilAbsent(s.store, *s.gc, *s.backend, layout, u128Of(gone)));
    EXPECT_FALSE(objectAt(*s.backend, layout.manifestKey(*s.removed))) << "the removed part's manifest is never deleted";
    EXPECT_TRUE(partReadsBack(s.store, *s.backend, ns, "kept", {kept}));
}
