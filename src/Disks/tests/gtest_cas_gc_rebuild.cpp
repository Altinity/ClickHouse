#include <gtest/gtest.h>

#include <atomic>
#include <expected>
#include <stdexcept>
#include <optional>
#include <set>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasBlobInDegree.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcShardPlan.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRefCkptFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasGcStateFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasServerRootFormats.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasServerRoot.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Tools/CasFsck.h>
#include "cas_killable_query.h"
#include "cas_sweep_test_support.h"
#include "cas_test_helpers.h"
#include <Common/ThreadStatus.h>
#include <Common/tests/gtest_global_context.h>
#include <thread>

using namespace DB::Cas;
using namespace DB::Cas::tests;

namespace DB::ErrorCodes
{
extern const int CORRUPTED_DATA;
extern const int NETWORK_ERROR;
extern const int NOT_IMPLEMENTED;
extern const int QUERY_WAS_CANCELLED;
extern const int UNKNOWN_FORMAT_VERSION;
}

namespace
{
const UInt128 kGc = hexToU128("00000000000000000000000000000001");
ManifestRef ref(uint64_t seq, uint64_t inst)
{
    return ManifestRef{.writer_epoch = 1, .build_sequence = seq, .manifest_ordinal = static_cast<uint32_t>(inst)};
}

/// An exact read (mirrors the retired `backend->get(key)`).
std::optional<Object> readObj(Backend & backend, const String & key)
{
    OperationForTest op(backend);
    return (*op).read(key, Retry::standard());
}

/// A HEAD (mirrors the retired `backend->head(key)`).
std::optional<Meta> headObj(Backend & backend, const String & key)
{
    OperationForTest op(backend);
    return (*op).head(key, Retry::standard());
}

/// A one-shot `create`, asserting it committed (mirrors the retired `backend->putIfAbsent(key, bytes)`).
void createObj(Backend & backend, const String & key, const String & bytes)
{
    OperationForTest op(backend);
    ASSERT_TRUE(std::holds_alternative<Committed>((*op).create(key, bytes, Retry::once())));
}

/// A delete-exact against `key`/`expected` (mirrors the retired `backend->deleteExact(key, token)`);
/// the caller decides whether to assert the outcome.
Removal removeExact(Backend & backend, const String & key, const Etag & expected)
{
    OperationForTest op(backend);
    return (*op).remove(key, expected, Retry::once());
}
}

/// (`CASGCBaselineGuard.FreshStateOverTrimmedJournalsFailsClosed` was removed with the snapshot+log ref
/// model. It asserted that a fresh GC over a MUTABLE shard journal whose folded history had been TRIMMED
/// must refuse, lest it fold only the surviving tails and mass-delete live data. Immutable `_log`/`_snap`
/// objects are never trimmed in place: a fresh GC always reconstructs the FULL ref state via the recovery
/// equation (newest snapshot + later log tail), so the "trimmed history" hazard cannot arise. The
/// vanished-`gc/state` disaster-recovery path is covered by `CASGCRebuild.RecoversLostStateAndConverges`,
/// and the corrupt-bookkeeping guard by `CASGCBaselineGuard.AbsentAdoptedSealFailsClosed`.)

/// A genuinely fresh pool (journals start at version 1) passes the guard — rounds run as today.
TEST(CASGCBaselineGuard, GenuinelyFreshPoolIsUnaffected)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend);
    const RootNamespace ns{"00/aa@cas@"};
    const ManifestRef r = ref(1, 0xAA);
    writeBlobBody(*backend, store->layout(), DB::UInt128(1));
    writeManifestRaw(*backend, store->layout(), ns, r, {blobEntryFor("a", DB::UInt128(1))});
    publishCommittedTransition(*backend, store->layout(), ns, "tbl", std::nullopt, r);
    Gc gc(store, kGc);
    EXPECT_NO_THROW(gc.runRegularRound());
    EXPECT_NO_THROW(gc.runRegularRound());
}

/// (б) audit: snap_generation > 0 whose adopted fold seal is ABSENT must be CORRUPTED_DATA,
/// never silently treated as an empty baseline.
TEST(CASGCBaselineGuard, AbsentAdoptedSealFailsClosed)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend);
    const RootNamespace ns{"00/aa@cas@"};
    const ManifestRef r = ref(1, 0xAA);
    writeBlobBody(*backend, store->layout(), DB::UInt128(1));
    writeManifestRaw(*backend, store->layout(), ns, r, {blobEntryFor("a", DB::UInt128(1))});
    publishCommittedTransition(*backend, store->layout(), ns, "tbl", std::nullopt, r);
    Gc gc(store, kGc);
    gc.runRegularRound();

    /// Corrupt (б): delete the adopted fold seal out from under a healthy gc/state.
    const GcState st = decodeGcState(readObj(*backend, store->layout().gcStateKey())->bytes);
    ASSERT_GT(st.snap_generation, 0u);
    const String seal_key = store->layout().foldSealKey(st.snap_generation, st.snap_attempt);
    const auto sh = headObj(*backend, seal_key);
    ASSERT_TRUE(sh.has_value());
    ASSERT_EQ(removeExact(*backend, seal_key, sh->etag), Removal::Removed);

    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { gc.runRegularRound(); });
}

/// (а): lose gc/state on a lived-in pool -> guard blocks rounds -> rebuild -> rounds converge: the
/// live blob intact, the round minted strictly above the last one seen, and the REBUILT baseline is a
/// working one — a ref dropped AFTER it is still reclaimed by ordinary rounds.
///
/// A blob dropped BEFORE the rebuild gets no row from the rebuilt baseline, and a rebuild condemns nothing. Here
/// the drop was condemned before the rebuild, so its deletion intent stands; the intent sweep adopts it and
/// ordinary rounds reclaim the body.
TEST(CASGCRebuild, RecoversLostStateAndConverges)
{
    auto backend = std::make_shared<InMemoryBackend>();
    /// gc_fold_max_defer_rounds=0: this test drives MANY consecutive rounds via runRoundsUntilAbsent
    /// expecting every one to fold (Phase-4 Lever A would otherwise defer once the pool quiesces,
    /// stalling the reclaim loop below the 8-round budget); force fold-every-round.
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const RootNamespace ns{"00/aa@cas@"};
    const ManifestRef live_r = ref(1, 0xA1);
    const ManifestRef dead_r = ref(2, 0xA2);
    writeBlobBody(*backend, store->layout(), DB::UInt128(1));
    writeBlobBody(*backend, store->layout(), DB::UInt128(2));
    writeManifestRaw(*backend, store->layout(), ns, live_r, {blobEntryFor("a", DB::UInt128(1))});
    writeManifestRaw(*backend, store->layout(), ns, dead_r, {blobEntryFor("b", DB::UInt128(2))});
    publishCommittedTransition(*backend, store->layout(), ns, "tbl_live", std::nullopt, live_r);
    publishCommittedTransition(*backend, store->layout(), ns, "tbl_dead", std::nullopt, dead_r);
    Gc gc(store, kGc);
    runRegularRoundReclaiming(gc);
    dropRefTransition(*backend, store->layout(), ns, "tbl_dead", dead_r);
    runRegularRoundReclaiming(gc);   /// -1 folds; eager trim cuts the journal
    store->renewWatermarkOnce();   /// renews the lease + build-watermark floor

    /// Capture the round reached before gc/state is destroyed (the rebuild must mint strictly above it).
    const auto pre_rebuild_got = readObj(*backend, store->layout().gcStateKey());
    ASSERT_TRUE(pre_rebuild_got.has_value());
    const uint64_t pre_rebuild_round = decodeGcState(pre_rebuild_got->bytes).round;
    ASSERT_EQ(removeExact(*backend, store->layout().gcStateKey(), pre_rebuild_got->etag), Removal::Removed);

    Gc gc2(store, hexToU128("00000000000000000000000000000003"));
    /// A fresh GC does not create `gc/state` over the generations of the lost one: it fails closed and writes nothing.
    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { runRegularRoundReclaiming(gc2); });
    ASSERT_FALSE(readObj(*backend, store->layout().gcStateKey()).has_value());

    const RebuildReport rep = gc2.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_EQ(rep.committed_refs, 1u);
    EXPECT_EQ(rep.namespaces, 1u);

    /// Round strictly above the fence/state/generation numbers seen so far.
    EXPECT_GT(rep.round, pre_rebuild_round);

    /// The live blob is intact, and blob 2, whose intent stood through the rebuild, is reclaimed.
    for (int i = 0; i < 4; ++i)
    {
        runRegularRoundReclaiming(gc2);
        store->renewWatermarkOnce();
    }
    EXPECT_TRUE(headObj(*backend, store->layout().blobKey(BlobRef{BlobHashAlgo::CityHash128, BlobDigest::fromU128(DB::UInt128(1))})).has_value());
    EXPECT_FALSE(headObj(*backend, store->layout().blobKey(BlobRef{BlobHashAlgo::CityHash128, BlobDigest::fromU128(DB::UInt128(2))})).has_value())
        << "the intent of the pre-rebuild drop was not adopted";

    /// The rebuilt baseline is a WORKING one: a ref published over it and then dropped still folds to
    /// zero and is reclaimed by ordinary rounds. Without this the test would prove only that the
    /// pipeline stopped deleting.
    const ManifestRef post_r = ref(3, 0xA3);
    writeBlobBody(*backend, store->layout(), DB::UInt128(3));
    writeManifestRaw(*backend, store->layout(), ns, post_r, {blobEntryFor("c", DB::UInt128(3))});
    publishCommittedTransition(*backend, store->layout(), ns, "tbl_post", std::nullopt, post_r);
    runRegularRoundReclaiming(gc2);
    dropRefTransition(*backend, store->layout(), ns, "tbl_post", post_r);
    EXPECT_TRUE(runRoundsUntilAbsent(store, gc2, *backend, store->layout(), DB::UInt128(3)))
        << "the rebuilt baseline must still reclaim what it can actually see";
}

/// A part removed after the last fold, before a `FORCE` rebuild: the rebuild counts only the owners at the chain end,
/// so the removal's `-1` must still reach the rounds after it. Its blob and its manifest are reclaimed, as without the
/// rebuild. A blob a live part shares stays.
TEST(CASGCRebuild, RemovalAboveTheParentCursorIsReclaimedAfterTheRebuild)
{
    for (const bool rebuild : {false, true})
    {
        SCOPED_TRACE(rebuild ? "rebuild" : "control without a rebuild");
        auto backend = std::make_shared<InMemoryBackend>();
        auto store = openPoolForTest(backend);
        const Layout & layout = store->layout();
        const RootNamespace ns{"00/aa@cas@"};
        const ManifestRef kept = ref(1, 0xA1);
        const ManifestRef removed = ref(2, 0xA2);
        writeBlobBody(*backend, layout, DB::UInt128(1));
        writeBlobBody(*backend, layout, DB::UInt128(2));
        writeManifestRaw(*backend, layout, ns, kept, {blobEntryFor("a", DB::UInt128(1))});
        writeManifestRaw(*backend, layout, ns, removed, {blobEntryFor("a", DB::UInt128(1)), blobEntryFor("b", DB::UInt128(2))});
        publishCommittedTransition(*backend, layout, ns, "kept", std::nullopt, kept);
        publishCommittedTransition(*backend, layout, ns, "removed", std::nullopt, removed);
        Gc gc(store, kGc);
        runRegularRoundReclaiming(gc);
        store->renewWatermarkOnce();

        dropRefTransition(*backend, layout, ns, "removed", removed);
        if (rebuild)
        {
            const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
            ASSERT_TRUE(rep.performed) << rep.refusal;
        }

        EXPECT_TRUE(runRoundsUntilAbsent(store, gc, *backend, layout, DB::UInt128(2)))
            << "the blob only the removed part named is never reclaimed";
        EXPECT_FALSE(headObj(*backend, layout.manifestKey(ManifestId{ns, removed})).has_value())
            << "the removed part's manifest is never deleted";
        EXPECT_FALSE(blobAbsent(*backend, layout, DB::UInt128(1)));
        EXPECT_TRUE(headObj(*backend, layout.manifestKey(ManifestId{ns, kept})).has_value());
    }
}

/// A namespace born after the last fold has no row in the adopted seal. The rebuild gives it no cursor, so the next
/// fold reads its whole chain, the removal included.
TEST(CASGCRebuild, LifeWithoutAParentRowIsLeftToTheNextFold)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend);
    const Layout & layout = store->layout();
    const RootNamespace folded_ns{"00/aa@cas@"};
    const RootNamespace born_ns{"00/bb@cas@"};
    const ManifestRef kept = ref(1, 0xA1);
    const ManifestRef removed = ref(2, 0xB2);
    writeBlobBody(*backend, layout, DB::UInt128(1));
    writeBlobBody(*backend, layout, DB::UInt128(2));
    writeManifestRaw(*backend, layout, folded_ns, kept, {blobEntryFor("a", DB::UInt128(1))});
    publishCommittedTransition(*backend, layout, folded_ns, "kept", std::nullopt, kept);
    Gc gc(store, kGc);
    runRegularRoundReclaiming(gc);
    store->renewWatermarkOnce();

    writeManifestRaw(*backend, layout, born_ns, removed, {blobEntryFor("a", DB::UInt128(1)), blobEntryFor("b", DB::UInt128(2))});
    publishCommittedTransition(*backend, layout, born_ns, "removed", std::nullopt, removed);
    dropRefTransition(*backend, layout, born_ns, "removed", removed);
    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;

    const GcState st = decodeGcState(readObj(*backend, layout.gcStateKey())->bytes);
    const CasFoldSeal seal = decodeFoldSeal(readObj(*backend, layout.foldSealKey(st.snap_generation, st.snap_attempt))->bytes);
    const auto row = seal.ref_lives.find(catalogLifeIdForTest(*backend, layout, born_ns));
    ASSERT_NE(row, seal.ref_lives.end());
    EXPECT_EQ(row->second.coverage.last_folded_ref_id, RefTxnId{}) << "the rebuilt row has a cursor";

    EXPECT_TRUE(runRoundsUntilAbsent(store, gc, *backend, layout, DB::UInt128(2)))
        << "the blob only the removed part named is never reclaimed";
    EXPECT_FALSE(headObj(*backend, layout.manifestKey(ManifestId{born_ns, removed})).has_value());
    EXPECT_FALSE(blobAbsent(*backend, layout, DB::UInt128(1)));
}

/// A round that commits between the rebuild's read of the adopted seal and its lease makes that seal's cursors stale:
/// the round already deleted manifests of records below its own cursor. The rebuild answers retry-later and commits
/// nothing, and the next rebuild succeeds. The blob the competing round condemned keeps its deletion intent through
/// the rebuild, so the rounds after it reclaim the blob, with the default number of deferred rounds.
TEST(CASGCRebuild, StaleSealIsNotUsedAsTheParentCut)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openPoolForTest(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"00/aa@cas@"};
    const ManifestRef kept = ref(1, 0xA1);
    const ManifestRef removed = ref(2, 0xA2);
    writeBlobBody(*backend, layout, DB::UInt128(1));
    writeBlobBody(*backend, layout, DB::UInt128(2));
    writeManifestRaw(*backend, layout, ns, kept, {blobEntryFor("a", DB::UInt128(1))});
    writeManifestRaw(*backend, layout, ns, removed, {blobEntryFor("a", DB::UInt128(1)), blobEntryFor("b", DB::UInt128(2))});
    publishCommittedTransition(*backend, layout, ns, "kept", std::nullopt, kept);
    publishCommittedTransition(*backend, layout, ns, "removed", std::nullopt, removed);
    Gc gc(store, kGc);
    runRegularRoundReclaiming(gc);
    store->renewWatermarkOnce();
    dropRefTransition(*backend, layout, ns, "removed", removed);

    const GcState read_state = decodeGcState(readObj(*backend, layout.gcStateKey())->bytes);
    backend->arm(layout.foldSealKey(read_state.snap_generation, read_state.snap_attempt), 1, [&]
    {
        Gc other(store, kGc);
        runRegularRoundReclaiming(other);
    });
    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "retrying later",
        [&] { (void)gc.runRebuildRound(/*force*/ true, {}, nullptr, {}); });
    ASSERT_TRUE(backend->didFire());
    const GcState after = decodeGcState(readObj(*backend, layout.gcStateKey())->bytes);
    EXPECT_EQ(after.snap_generation, read_state.snap_generation + 1) << "only the competing round committed";
    EXPECT_FALSE(headObj(*backend, layout.manifestKey(ManifestId{ns, removed})).has_value())
        << "positive control: the competing round folded the removal and deleted its manifest";
    const BlobRef condemned{BlobHashAlgo::CityHash128, BlobDigest::fromU128(DB::UInt128(2))};
    const std::optional<String> intent = intentKeyOfCurrentBody(*backend, layout, condemned);
    ASSERT_TRUE(intent.has_value());
    ASSERT_TRUE(objectPresent(*backend, *intent)) << "the competing round condemned blob 2 without a deletion intent";

    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_TRUE(objectPresent(*backend, *intent)) << "the rebuild removed the deletion intent";
    const RoundReport next = runRegularRoundReclaiming(gc);
    EXPECT_EQ(next.namespaces_held, 0u) << "the fold after the rebuild holds the namespace";
    /// Idle rounds defer, so reclaiming the intent's blob takes many invocations; the bound only ends a test that fails.
    EXPECT_TRUE(runRoundsUntilAbsent(store, gc, *backend, layout, DB::UInt128(2), /*max_rounds*/ 100));
    EXPECT_FALSE(blobAbsent(*backend, layout, DB::UInt128(1)));
}

/// (б): a run object named by a readable state is lost -> the regular round fails closed -> the
/// `FORCE` rebuild recovers, and rounds converge afterwards.
TEST(CASGCRebuild, RecoversLostGenerationArtifact)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend);
    const RootNamespace ns{"00/aa@cas@"};
    const ManifestRef r = ref(1, 0xA1);
    writeBlobBody(*backend, store->layout(), DB::UInt128(1));
    writeManifestRaw(*backend, store->layout(), ns, r, {blobEntryFor("a", DB::UInt128(1))});
    publishCommittedTransition(*backend, store->layout(), ns, "tbl", std::nullopt, r);
    Gc gc(store, kGc);
    gc.runRegularRound();

    /// Lose one snapshot run object out from under the readable state.
    const GcState st = decodeGcState(readObj(*backend, store->layout().gcStateKey())->bytes);
    const auto seal = decodeFoldSeal(readObj(*backend, store->layout().foldSealKey(st.snap_generation, st.snap_attempt))->bytes);
    ASSERT_FALSE(seal.blob_target_runs.empty());
    const String run_key = seal.blob_target_runs.front().key;
    const auto rh = headObj(*backend, run_key);
    ASSERT_TRUE(rh.has_value());
    ASSERT_EQ(removeExact(*backend, run_key, rh->etag), Removal::Removed);

    /// A pure ref-carry round would not read the lost run; land a REAL delta so the fold's
    /// three-cursor merge must stream the prior run — and fails closed on its absence.
    const ManifestRef r2 = ref(2, 0xB7);
    writeBlobBody(*backend, store->layout(), DB::UInt128(3));
    writeManifestRaw(*backend, store->layout(), ns, r2, {blobEntryFor("c", DB::UInt128(3))});
    publishCommittedTransition(*backend, store->layout(), ns, "tbl2", std::nullopt, r2);
    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { gc.runRegularRound(); });

    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_NO_THROW(gc.runRegularRound());
    EXPECT_TRUE(headObj(*backend, store->layout().blobKey(BlobRef{BlobHashAlgo::CityHash128, BlobDigest::fromU128(DB::UInt128(1))})).has_value());
}

namespace
{

/// Fails every `HEAD` of a key in `failing` with a network error, as a store that times out on it does.
class FailingHeadBackend final : public CountingBackend
{
public:
    std::set<String> failing;

    std::optional<DB::Cas::Backend::RawMeta> head(const String & key, DB::Cas::TransportAccess & access) override
    {
        if (failing.contains(key))
            throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "HEAD of '{}' timed out", key);
        return CountingBackend::head(key, access);
    }
};

}

/// A `FORCE` rebuild replaces a readable baseline whatever its runs are, so it sends no request about them: a store
/// that cannot answer a `HEAD` of a run of the replaced seal does not fail it.
TEST(CASGCRebuild, ForcedRebuildSendsNoRequestAboutTheReplacedRuns)
{
    auto backend = std::make_shared<FailingHeadBackend>();
    auto store = openPoolForTest(backend);
    const RootNamespace ns{"00/aa@cas@"};
    const ManifestRef r = ref(1, 0xA1);
    writeBlobBody(*backend, store->layout(), DB::UInt128(1));
    writeManifestRaw(*backend, store->layout(), ns, r, {blobEntryFor("a", DB::UInt128(1))});
    publishCommittedTransition(*backend, store->layout(), ns, "tbl", std::nullopt, r);
    Gc gc(store, kGc);
    gc.runRegularRound();
    const GcState st = decodeGcState(readObj(*backend, store->layout().gcStateKey())->bytes);
    const auto seal = decodeFoldSeal(readObj(*backend, store->layout().foldSealKey(st.snap_generation, st.snap_attempt))->bytes);
    ASSERT_FALSE(seal.blob_target_runs.empty());
    for (const RunRef & run : seal.blob_target_runs)
        backend->failing.insert(run.key);

    std::optional<RebuildReport> rep;
    EXPECT_NO_THROW(rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {}));
    ASSERT_TRUE(rep.has_value());
    EXPECT_TRUE(rep->performed) << rep->refusal;
}

/// FORCE: a readable state refuses the plain rebuild; FORCE rebuilds; rounds run clean after.
TEST(CASGCRebuild, HealthyStateRequiresForce)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const RootNamespace ns{"00/aa@cas@"};
    const ManifestRef r = ref(1, 0xA1);
    writeBlobBody(*backend, store->layout(), DB::UInt128(1));
    writeManifestRaw(*backend, store->layout(), ns, r, {blobEntryFor("a", DB::UInt128(1))});
    publishCommittedTransition(*backend, store->layout(), ns, "tbl", std::nullopt, r);
    Gc gc(store, kGc);
    gc.runRegularRound();

    const RebuildReport refused = gc.runRebuildRound(/*force*/ false, {}, nullptr, {});
    EXPECT_FALSE(refused.performed);
    EXPECT_NE(refused.refusal.find("FORCE"), String::npos);

    backend->resetCounts();
    const RebuildReport forced = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(forced.performed) << forced.refusal;
    EXPECT_EQ(backend->getCount(store->layout().refCatalogKey()), 2u)
        << "healthy FORCE REBUILD may read the catalog for the conclusive drain and the one post-LIST cut only";
    EXPECT_EQ(backend->listCount(store->layout().namespaceStreamRootPrefix()), 1u);
    EXPECT_NO_THROW(gc.runRegularRound());
}

namespace
{

/// The `phase_metrics` of the rebuild's `ReplayOwners` row, which carries its counts and flags.
std::shared_ptr<std::optional<std::map<String, UInt64>>> captureReplayOwnersMetrics(Gc & gc)
{
    auto captured = std::make_shared<std::optional<std::map<String, UInt64>>>();
    gc.setPhaseSink([captured](const GcPhaseRecord & phase)
    {
        if (phase.phase == gcPhaseName(GcPhase::ReplayOwners))
            *captured = phase.metrics;
    });
    return captured;
}

}

/// A rebuild re-derives the baseline from every live manifest without activating any of them: it writes no row to
/// `system.cas_log`, and its counts and flags are `phase_metrics` of its `ReplayOwners` phase.
TEST(CASGCRebuild, RebuildWritesNoEventRowAndReportsItsCountsInReplayOwners)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend);
    const RootNamespace ns{"00/aa@cas@"};
    const ManifestRef r = ref(1, 0xA1);
    writeBlobBody(*backend, store->layout(), DB::UInt128(1));
    writeManifestRaw(*backend, store->layout(), ns, r, {blobEntryFor("a", DB::UInt128(1))});
    publishCommittedTransition(*backend, store->layout(), ns, "tbl", std::nullopt, r);
    Gc gc(store, kGc);
    gc.runRegularRound();

    auto sink = std::make_shared<SharedEventLog>();
    store->setEventSink([sink](CasEvent e) { sink->push(std::move(e)); });
    const auto metrics = captureReplayOwnersMetrics(gc);
    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    store->setEventSink(nullptr);
    ASSERT_TRUE(rep.performed) << rep.refusal;
    ASSERT_EQ(rep.committed_refs, 1u) << "positive control: the rebuild read the live manifest";

    EXPECT_TRUE(sink->snapshot().empty());
    ASSERT_TRUE(metrics->has_value());
    EXPECT_EQ((*metrics)->at("is_forced"), 1u);
    EXPECT_EQ((*metrics)->at("refs_committed"), 1u);
    EXPECT_EQ((*metrics)->at("blob_references"), rep.edges);
}

/// The rebuild's `ReplayOwners` metrics: `gc_shards` is the pool's GC shard count, not the number of tables read,
/// and `adopted_seal_generation` names the fold seal whose holds the rebuild carried. The key is absent when the
/// rebuild adopted no seal.
TEST(CASGCRebuild, RebuildRowCountsShardsAndNamesTheSealOfTheHolds)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_shards = 3,
                                                .gc_fold_max_defer_rounds = 8});
    const RootNamespace ns{"00/aa@cas@"};
    for (uint64_t part = 1; part <= 2; ++part)
    {
        const ManifestRef r = ref(part, 0xA0 + part);
        writeBlobBody(*backend, store->layout(), DB::UInt128(part));
        writeManifestRaw(*backend, store->layout(), ns, r, {blobEntryFor("a", DB::UInt128(part))});
        publishCommittedTransition(*backend, store->layout(), ns, "tbl" + std::to_string(part), std::nullopt, r);
    }
    Gc gc(store, kGc);
    gc.runRegularRound();
    const uint64_t adopted_generation = decodeGcState(readObj(*backend, store->layout().gcStateKey())->bytes).snap_generation;
    ASSERT_GT(adopted_generation, 0u);

    const auto metrics = captureReplayOwnersMetrics(gc);
    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_EQ(rep.gc_shards, 3u);

    ASSERT_TRUE(metrics->has_value());
    const std::map<String, UInt64> expected{{"namespaces_read", 1}, {"gc_shards", 3}, {"refs_committed", 2},
                                              {"precommits_live", 0}, {"blob_references", 2},
                                              {"adopted_seal_generation", adopted_generation}, {"is_forced", 1},
                                              {"is_baseline_absent", 0}};
    EXPECT_EQ(**metrics, expected);
}

TEST(CASGCRebuild, RebuildRowOmitsTheSealGenerationWhenNoSealWasAdopted)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_shards = 3,
                                                .gc_fold_max_defer_rounds = 8});
    const RootNamespace ns{"00/aa@cas@"};
    const ManifestRef r = ref(1, 0xA1);
    writeBlobBody(*backend, store->layout(), DB::UInt128(1));
    writeManifestRaw(*backend, store->layout(), ns, r, {blobEntryFor("a", DB::UInt128(1))});
    publishCommittedTransition(*backend, store->layout(), ns, "tbl", std::nullopt, r);
    Gc gc(store, kGc);

    const auto metrics = captureReplayOwnersMetrics(gc);
    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    ASSERT_EQ(rep.adopted_seal_generation, 0u);

    ASSERT_TRUE(metrics->has_value());
    const std::map<String, UInt64> expected{{"namespaces_read", 1}, {"gc_shards", 3}, {"refs_committed", 1},
                                              {"precommits_live", 0}, {"blob_references", 1}, {"is_forced", 1},
                                              {"is_baseline_absent", 1}};
    EXPECT_EQ(**metrics, expected);
}

/// A durable log on the chain is history: REBUILD walks past the frontier of a generation 1 `_ckpt` to
/// the first absent key and protects the owner the later log adds.
TEST(CASGCRebuild, CheckpointFrontierAdmitsAVisibleLogAboveIt)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend);
    CasRequests requests = openRequestsForTest(backend);
    CasOperation op = requests.admit();
    const Layout & layout = store->layout();
    const RootNamespace ns{"00/rebuild-frozen-frontier@cas@"};
    const UInt128 life_id{0xF001};
    const NamespaceLifeId life = NamespaceLifeId::fromCatalogEntry(ns, life_id);
    CasRefCatalog::casAdmitEntry(op, layout, store->poolConfig().gc_shards,
        CatalogEntry{.ns = ns, .state = NsState::Live, .incarnation = life_id});

    const ManifestRef admitted = ref(1, 0xA1);
    writeBlobBody(*backend, layout, DB::UInt128(1));
    writeManifestRaw(*backend, layout, ns, admitted, {blobEntryFor("a", DB::UInt128(1))});

    std::vector<RefOp> first_ops{namespaceBirthOp()};
    const auto admitted_ops = publishCommittedOps("admitted", admitted);
    first_ops.insert(first_ops.end(), admitted_ops.begin(), admitted_ops.end());
    fixture::writeRefLogRaw(*backend, layout,
        RefLogTxn{.ns = ns.string(), .txn_id = RefTxnId{1, 1}, .ops = std::move(first_ops), .prev_epoch_seal = std::nullopt});

    /// The writer never published this record through `_ckpt`, but it is on the chain.
    const ManifestRef unfrontiered = ref(2, 0xB2);
    writeBlobBody(*backend, layout, DB::UInt128(2));
    writeManifestRaw(*backend, layout, ns, unfrontiered, {blobEntryFor("b", DB::UInt128(2))});
    fixture::writeRefLogRaw(*backend, layout,
        RefLogTxn{.ns = ns.string(), .txn_id = RefTxnId{1, 2}, .ops = publishCommittedOps("unfrontiered", unfrontiered),
                  .prev_epoch_seal = std::nullopt});
    ASSERT_TRUE(headObj(*backend, layout.refLogKey(life, RefTxnId{1, 2})).has_value());
    createObj(*backend, layout.refCkptKey(life), encodeRefCkptAtGeneration(RefCkpt{
        .life_epoch = 1,
        .committed_through = RefTxnId{1, 1},
        .checkpoint_snapshot_id = std::nullopt,
        .last_epoch_seal = std::nullopt}, 1));

    Gc gc(store, kGc);
    const RebuildReport report = gc.runRebuildRound(/*force=*/false, {}, nullptr, {});

    ASSERT_TRUE(report.performed) << report.refusal;
    EXPECT_EQ(report.committed_refs, 2u);
}

/// A catalog-admitted life without its exact checkpoint has no bounded recovery frontier. REBUILD
/// must refuse rather than falling back to a list-derived history and publishing a baseline it cannot
/// prove complete.
TEST(CASGCRebuild, LiveCatalogLifeWithoutCheckpointFailsClosed)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend);
    CasRequests requests = openRequestsForTest(backend);
    CasOperation op = requests.admit();
    const Layout & layout = store->layout();
    const RootNamespace ns{"00/rebuild-missing-checkpoint@cas@"};
    const UInt128 life_id{0xF002};
    CasRefCatalog::casAdmitEntry(op, layout, store->poolConfig().gc_shards,
        CatalogEntry{.ns = ns, .state = NsState::Live, .incarnation = life_id});

    const ManifestRef admitted = ref(1, 0xA2);
    writeBlobBody(*backend, layout, DB::UInt128(2));
    writeManifestRaw(*backend, layout, ns, admitted, {blobEntryFor("a", DB::UInt128(2))});
    std::vector<RefOp> ops{namespaceBirthOp()};
    const auto admitted_ops = publishCommittedOps("admitted", admitted);
    ops.insert(ops.end(), admitted_ops.begin(), admitted_ops.end());
    fixture::writeRefLogRaw(*backend, layout,
        RefLogTxn{.ns = ns.string(), .txn_id = RefTxnId{1, 1}, .ops = std::move(ops), .prev_epoch_seal = std::nullopt});

    Gc gc(store, kGc);
    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { (void)gc.runRebuildRound(/*force=*/false, {}, nullptr, {}); });

    const auto state = readObj(*backend, layout.gcStateKey());
    ASSERT_TRUE(state);
    EXPECT_EQ(decodeGcState(state->bytes).snap_generation, 0u)
        << "a rejected recovery must not adopt a new baseline";
}

/// A syntactically valid snapshot at an OLDER `EpochSeal` id must not let REBUILD synthesize a
/// baseline. The forged base differs from `last_epoch_seal`, so metadata equality cannot reject it;
/// REBUILD must use the retained same-id log witness.
TEST(CASGCRebuild, CheckpointSnapshotAtOlderEpochSealFailsClosed)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend);
    CasRequests requests = openRequestsForTest(backend);
    CasOperation op = requests.admit();
    const Layout & layout = store->layout();
    const RootNamespace ns{"00/rebuild-checkpoint-base-seal@cas@"};
    const UInt128 life_id{0xF003};
    CasRefCatalog::casAdmitEntry(op, layout, store->poolConfig().gc_shards,
        CatalogEntry{.ns = ns, .state = NsState::Live, .incarnation = life_id});
    const NamespaceLifeId life = NamespaceLifeId::fromCatalogEntry(ns, life_id);

    const RefLogTxn birth{
        .ns = ns.string(), .txn_id = RefTxnId{1, 1}, .ops = {namespaceBirthOp()},
        .prev_epoch_seal = std::nullopt};
    fixture::writeRefLogRaw(*backend, layout, birth);
    RefOp seal;
    seal.kind = RefOpKind::EpochSeal;
    const RefLogTxn seal_txn{
        .ns = ns.string(), .txn_id = RefTxnId{1, 2}, .ops = {seal},
        .prev_epoch_seal = std::nullopt};
    fixture::writeRefLogRaw(*backend, layout, seal_txn);
    RefOp later_seal;
    later_seal.kind = RefOpKind::EpochSeal;
    fixture::writeRefLogRaw(*backend, layout, RefLogTxn{
        .ns = ns.string(), .txn_id = RefTxnId{2, 1}, .ops = {later_seal},
        .prev_epoch_seal = RefTxnId{1, 2}});
    RefTableState through_seal;
    applyRefLogTxn(through_seal, birth);
    applyRefLogTxn(through_seal, seal_txn);
    writeRefSnapshotRaw(*backend, layout, snapshotOf(through_seal, ns.string()));

    createObj(*backend, layout.refCkptKey(life), encodeRefCkptAtGeneration(RefCkpt{
        .life_epoch = 1,
        .committed_through = RefTxnId{2, 1},
        .checkpoint_snapshot_id = RefTxnId{1, 2},
        .last_epoch_seal = RefTxnId{2, 1}}, 1));

    Gc gc(store, kGc);
    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { (void)gc.runRebuildRound(/*force=*/false, {}, nullptr, {}); });

    const auto state = readObj(*backend, layout.gcStateKey());
    ASSERT_TRUE(state);
    EXPECT_EQ(decodeGcState(state->bytes).snap_generation, 0u)
        << "a rejected checkpoint base must not publish a REBUILD baseline";
}

TEST(CASGCRebuild, DamagedGenerationZeroStatePerformsNoCatalogDrainMutation)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    CasRequests requests = openRequestsForTest(backend);
    CasOperation op = requests.admit();
    const Layout & layout = store->layout();
    const RootNamespace ns{"00/removing-without-parent@cas@"};
    const UInt128 life_id{91};
    CasRefCatalog::casAdmitEntry(op, layout, 1, CatalogEntry{
        .ns = ns, .state = NsState::Live, .incarnation = life_id});
    CasRefCatalog::casUpdate(op, layout, [](const RefCatalog & current)
    {
        RefCatalog next = current;
        next.entries[0].state = NsState::Removing;
        next.entries[0].removal_started_round = 1;
        return next;
    });
    createObj(*backend, layout.refCkptKey(NamespaceLifeId::fromCatalogEntry(ns, life_id)), encodeRefCkptAtGeneration(RefCkpt{
        .life_epoch = 1,
        .committed_through = std::nullopt,
        .checkpoint_snapshot_id = std::nullopt,
        .last_epoch_seal = std::nullopt}, 1));
    Gc gc(store, kGc);
    backend->resetCounts();
    const RebuildReport report = gc.runRebuildRound(/*force*/ false, {}, nullptr, {});
    ASSERT_TRUE(report.performed) << report.refusal;
    EXPECT_EQ(backend->putOverwriteCount(layout.refCatalogKey()), 0u);
    /// A rebuild that finds no seal lists the namespace streams once and reads the catalog once.
    EXPECT_EQ(backend->listCount(layout.namespaceStreamRootPrefix()), 1u);
    EXPECT_EQ(backend->getCount(layout.refCatalogKey()), 1u);
    const CasRefCatalog::Snapshot catalog = CasRefCatalog::read(op, layout);
    ASSERT_EQ(catalog.catalog.entries.size(), 1u);
    EXPECT_EQ(catalog.catalog.entries[0].state, NsState::Removing);
    EXPECT_EQ(catalog.catalog.entries[0].incarnation, life_id);
}

/// Refusal: a committed owner with a MISSING manifest body is data loss — the rebuild refuses,
/// names the owner, and writes nothing (gc/state stays absent).
TEST(CASGCRebuild, MissingCommittedManifestRefuses)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend);
    const RootNamespace ns{"00/aa@cas@"};
    const ManifestRef a = ref(1, 0xA1);
    const ManifestRef b = ref(2, 0xB2);
    writeBlobBody(*backend, store->layout(), DB::UInt128(1));
    writeManifestRaw(*backend, store->layout(), ns, a, {blobEntryFor("a", DB::UInt128(1))});
    writeManifestRaw(*backend, store->layout(), ns, b, {blobEntryFor("b", DB::UInt128(1))});
    publishCommittedTransition(*backend, store->layout(), ns, "tbl_a", std::nullopt, a);
    publishCommittedTransition(*backend, store->layout(), ns, "tbl_b", std::nullopt, b);
    Gc gc(store, kGc);
    gc.runRegularRound();
    gc.runRegularRound();   /// trim

    /// Disaster pair: gc/state lost AND tbl_b's manifest body lost.
    const auto st = headObj(*backend, store->layout().gcStateKey());
    ASSERT_TRUE(st.has_value());
    removeExact(*backend, store->layout().gcStateKey(), st->etag);
    const String mkey = store->layout().manifestKey(ManifestId{ns, b});
    const auto mh = headObj(*backend, mkey);
    ASSERT_TRUE(mh.has_value());
    removeExact(*backend, mkey, mh->etag);

    Gc gc2(store, hexToU128("00000000000000000000000000000004"));
    const RebuildReport rep = gc2.runRebuildRound(/*force*/ false, {}, nullptr, {});
    EXPECT_FALSE(rep.performed);
    EXPECT_NE(rep.refusal.find("tbl_b"), String::npos) << rep.refusal;
    EXPECT_FALSE(readObj(*backend, store->layout().gcStateKey()).has_value()) << "a refused rebuild must not adopt a baseline";
}

/// A live precommit with a durable body contributes edges (no clamp); the rebuilt baseline
/// protects its blob from condemnation.
TEST(CASGCRebuild, LivePrecommitEdgesIncluded)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend);
    const RootNamespace ns{"00/aa@cas@"};
    const ManifestRef pre = ref(7, 0xC1);
    writeBlobBody(*backend, store->layout(), DB::UInt128(9));
    writeManifestRaw(*backend, store->layout(), ns, pre, {blobEntryFor("p", DB::UInt128(9))});
    addPrecommitTransition(
        *backend, store->layout(), ns, /*build_id*/ DB::UInt128(0x77), "part_pre", std::nullopt, pre);

    /// No round before the rebuild: the journal still carries the create-precommit event (a round's
    /// eager trim would cut it — the trimmed-but-live case is the next test). gc/state absent =>
    /// the plain rebuild is allowed.
    Gc gc2(store, hexToU128("00000000000000000000000000000005"));
    const RebuildReport rep = gc2.runRebuildRound(/*force*/ false, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_EQ(rep.live_precommits, 1u);
    EXPECT_FALSE(rep.is_forced);

    /// The precommit's blob is edge-protected: rounds never reclaim it while the precommit lives.
    for (int i = 0; i < 4; ++i)
    {
        gc2.runRegularRound();
        store->renewWatermarkOnce();
    }
    EXPECT_TRUE(headObj(*backend, store->layout().blobKey(BlobRef{BlobHashAlgo::CityHash128, BlobDigest::fromU128(DB::UInt128(9))})).has_value());
}

/// O(budget) attempt iteration: a tiny edge budget forces multi-batch folding; the rebuilt
/// baseline still protects every committed blob (same convergence as the single-batch path).
TEST(CASGCRebuild, BatchedRebuildProtectsAllRefs)
{
    auto backend = std::make_shared<InMemoryBackend>();
    constexpr uint64_t gc_shards = 2;
    auto store = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_shards = gc_shards});
    const RootNamespace ns{"00/aa@cas@"};
    constexpr uint64_t edge_budget = 2;
    constexpr uint64_t refs_per_shard = edge_budget + 1;
    std::vector<UInt128> blobs;
    for (uint64_t shard = 0; shard < gc_shards; ++shard)
    {
        for (uint64_t i = 0; i < refs_per_shard; ++i)
        {
            const uint64_t sequence = blobs.size() + 1;
            const UInt128 blob = (UInt128{shard + gc_shards * i} << 64) | UInt128{sequence};
            ASSERT_EQ(blobShard(legacyMetaTestRef(blob), gc_shards), shard);
            blobs.push_back(blob);
            writeBlobBody(*backend, store->layout(), blob);
            const ManifestRef r = ref(sequence, 0xA0 + sequence);
            writeManifestRaw(*backend, store->layout(), ns, r, {blobEntryFor("f", blob)});
            publishCommittedTransition(
                *backend, store->layout(), ns, "tbl_" + std::to_string(sequence), std::nullopt, r);
        }
    }
    Gc gc(store, kGc);
    gc.runRegularRound();
    gc.runRegularRound();
    const auto st = headObj(*backend, store->layout().gcStateKey());
    ASSERT_TRUE(st.has_value());
    removeExact(*backend, store->layout().gcStateKey(), st->etag);

    Gc gc2(store, hexToU128("00000000000000000000000000000006"));
    /// Every shard has `edge_budget + 1` live edges, so each independently crosses the flush budget;
    /// a test with only a pool-wide excess would not prove multiple batches for every non-empty shard.
    gc2.setRebuildEdgeBudgetForTest(edge_budget);
    const RebuildReport rep = gc2.runRebuildRound(/*force*/ false, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_EQ(rep.committed_refs, blobs.size());

    /// Multiple rebuild flushes still converge to one authoritative row domain: no more than one
    /// canonical seq-0 `blob_run` per shard and exactly one `condemned` per shard. These are the cardinalities the
    /// catalog admission reservation over-covers independently of catalog-entry count.
    const GcState rebuilt_state = decodeGcState(readObj(*backend, store->layout().gcStateKey())->bytes);
    const CasFoldSeal rebuilt_seal = decodeFoldSeal(
        readObj(*backend, store->layout().foldSealKey(
            rebuilt_state.snap_generation, rebuilt_state.snap_attempt))->bytes,
        store->layout(), gc_shards);
    ASSERT_EQ(rebuilt_seal.condemned_summary.size(), gc_shards);
    bool run_seen[gc_shards] = {false, false};
    ASSERT_EQ(rebuilt_seal.blob_target_runs.size(), gc_shards);
    for (const RunRef & run : rebuilt_seal.blob_target_runs)
    {
        ASSERT_LT(run.shard, gc_shards);
        EXPECT_FALSE(run_seen[run.shard]);
        run_seen[run.shard] = true;
        const auto parsed = store->layout().parseBlobTargetRunKey(run.key);
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(parsed->shard, run.shard);
        EXPECT_EQ(parsed->generation, run.key_generation);
        EXPECT_EQ(parsed->seq, 0u);
    }
    EXPECT_TRUE(run_seen[0]);
    EXPECT_TRUE(run_seen[1]);

    for (int i = 0; i < 5; ++i)
    {
        gc2.runRegularRound();
        store->renewWatermarkOnce();
    }
    for (const UInt128 blob : blobs)
        EXPECT_TRUE(headObj(*backend, store->layout().blobKey(legacyMetaTestRef(blob))).has_value())
            << "blob " << u128ToHex(blob);
}

/// A manifest no ref log names is not counted by the rebuild, even while a live build holds the build watermark below
/// it: `cas-fsck` then counts the manifest in `manifests_unreferenced` and its blob in `blobs_unaccounted`. Once a
/// remount retires its epoch and a round folds a record of the new epoch, the orphan manifest sweep retires the
/// manifest's edges and deletes it; the retirement touches its blob, which no other part names, so the blob is
/// condemned and deleted.
TEST(CASGCRebuild, ManifestNoRefLogNamesIsNotCountedAndIsLeftToTheOrphanSweep)
{
    auto backend = std::make_shared<InMemoryBackend>();
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0};
    config.orphan_manifest_sweep_interval_sec = 0;
    auto store = Pool::open(backend, config);
    const Layout & layout = store->layout();
    const RootNamespace ns{"test/unowned@cas@"};
    const BlobRef unowned_blob{BlobHashAlgo::CityHash128, BlobDigest::fromU128(DB::UInt128(9))};

    auto live_build = store->beginPartWrite({});
    store->renewWatermarkOnce();
    const ManifestRef unowned = ref(7, 0xC1);
    writeBlobBody(*backend, layout, DB::UInt128(9));
    writeManifestRaw(*backend, layout, ns, unowned, {blobEntryFor("p", DB::UInt128(9))});
    const ManifestRef anchor = ref(1, 0xA1);
    writeBlobBody(*backend, layout, DB::UInt128(1));
    writeManifestRaw(*backend, layout, ns, anchor, {blobEntryFor("a", DB::UInt128(1))});
    publishCommittedTransition(*backend, layout, ns, "tbl", std::nullopt, anchor);

    Gc gc(store, hexToU128("00000000000000000000000000000007"));
    const RebuildReport rep = gc.runRebuildRound(/*force*/ false, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_EQ(rep.committed_refs, 1u);
    EXPECT_EQ(rep.edges, 1u) << "only the committed part's blob is counted";

    for (int i = 0; i < 4; ++i)
    {
        runRegularRoundReclaiming(gc);
        store->renewWatermarkOnce();
    }
    EXPECT_TRUE(headObj(*backend, layout.manifestKey(ManifestId{ns, unowned})).has_value())
        << "the sweep must keep a manifest of a build the watermark does not retire";
    EXPECT_TRUE(headObj(*backend, layout.blobKey(unowned_blob)).has_value());
    {
        const FsckReport fsck = runFsck(*store, /*detail*/ true);
        EXPECT_EQ(fsck.manifests_unreferenced, 1u) << formatFsckSummary(fsck);
        EXPECT_EQ(fsck.unaccounted, 1u) << formatFsckSummary(fsck);
    }

    live_build.reset();
    {
        OperationForTest op(*backend);
        const auto mount = (*op).read(layout.mountKey("test"), Retry::standard());
        ASSERT_TRUE(mount.has_value());
        MountLease fenced = decodeMountLease(mount->bytes);
        fenced.gc_fenced = true;
        fenced.seq += 1;
        ASSERT_TRUE(std::holds_alternative<Committed>(
            (*op).replace(layout.mountKey("test"), encodeMountLease(fenced), mount->etag, Retry::standard())));
    }
    ASSERT_TRUE(store->tryRemountOnce());
    const String after = "the blob of a part written after the remount";
    {
        ManifestEntry entry;
        entry.path = "data.bin";
        entry.placement = EntryPlacement::Blob;
        entry.ref = idOf(after);
        entry.blob_size = after.size();
        PartWriteInfo info;
        info.intended_ref = ns.string() + "/after";
        auto build = store->beginPartWrite(info);
        const ManifestId id = build->stageManifest({entry});
        build->precommitAdd(ns, "after", id);
        build->putBlob(idOf(after), BlobSource::fromString(after));
        build->promote(ns, "after", build->buildId(), id);
    }
    for (int i = 0; i < 4; ++i)
    {
        runRegularRoundReclaiming(gc);
        store->renewWatermarkOnce();
    }
    EXPECT_FALSE(headObj(*backend, layout.manifestKey(ManifestId{ns, unowned})).has_value())
        << "the orphan manifest sweep must remove the manifest once its epoch is retired";
    EXPECT_FALSE(headObj(*backend, layout.blobKey(unowned_blob)).has_value())
        << "the blob only the swept manifest named must be reclaimed";
    const FsckReport fsck = runFsck(*store, /*detail*/ true);
    EXPECT_EQ(fsck.manifests_unreferenced, 0u) << formatFsckSummary(fsck);
    EXPECT_EQ(fsck.unaccounted, 0u) << formatFsckSummary(fsck);
}

/// Task 4 (SYSTEM CAS GC REBUILD): a rebuild refuses when ANOTHER Gc instance holds
/// the lease, even under FORCE (FORCE bypasses the "healthy state" refusal, not the lease). Gc A's
/// runRegularRound freshly acquires/renews the lease; Gc B (a different gc_id) must see it as live.
TEST(CASGCRebuild, LeaseConflictRefuses)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend);
    const RootNamespace ns{"00/aa@cas@"};
    const ManifestRef r = ref(1, 0xA1);
    writeBlobBody(*backend, store->layout(), DB::UInt128(1));
    writeManifestRaw(*backend, store->layout(), ns, r, {blobEntryFor("a", DB::UInt128(1))});
    publishCommittedTransition(*backend, store->layout(), ns, "tbl", std::nullopt, r);

    Gc gc_a(store, kGc);
    gc_a.runRegularRound();   /// Gc A acquires/renews the lease.

    Gc gc_b(store, hexToU128("00000000000000000000000000000002"));
    const RebuildReport rep = gc_b.runRebuildRound(/*force*/ true, {}, nullptr, {});
    EXPECT_FALSE(rep.performed);
    EXPECT_NE(rep.refusal.find("lease"), String::npos) << rep.refusal;
    EXPECT_NE(rep.refusal.find("leader"), String::npos) << rep.refusal;
}

namespace
{

/// A pool with one committed part and one finished round, so `gc/state` names a seal.
PoolPtr openPoolWithOneRound(const std::shared_ptr<Backend> & backend)
{
    auto store = openPoolForTest(backend);
    const RootNamespace ns{"00/aa@cas@"};
    const ManifestRef r = ref(1, 0xA1);
    writeBlobBody(*backend, store->layout(), DB::UInt128(1));
    writeManifestRaw(*backend, store->layout(), ns, r, {blobEntryFor("a", DB::UInt128(1))});
    publishCommittedTransition(*backend, store->layout(), ns, "tbl", std::nullopt, r);
    Gc gc(store, kGc);
    gc.runRegularRound();
    return store;
}

void overwriteGcState(Backend & backend, const Layout & layout, const String & bytes)
{
    OperationForTest op(backend);
    const auto current = (*op).read(layout.gcStateKey(), Retry::once());
    ASSERT_TRUE(current.has_value());
    ASSERT_TRUE(std::holds_alternative<Committed>((*op).replace(layout.gcStateKey(), bytes, current->etag, Retry::once())));
}

String decodeErrorOf(const String & bytes)
{
    try
    {
        (void)decodeGcState(bytes);
    }
    catch (const DB::Exception & e)
    {
        EXPECT_EQ(e.code(), DB::ErrorCodes::CORRUPTED_DATA) << e.message();
        return e.message();
    }
    ADD_FAILURE() << "the bytes decode";
    return {};
}

/// Runs a rebuild with a fresh identity and returns the exception it threw and the rows it wrote.
struct ThrownRebuild
{
    int code = 0;
    String message;
    std::vector<CasEvent> rows;
};

ThrownRebuild rebuildExpectingThrow(const PoolPtr & store, bool force)
{
    auto sink = std::make_shared<SharedEventLog>();
    store->setEventSink([sink](CasEvent e) { sink->push(std::move(e)); });
    ThrownRebuild result;
    try
    {
        Gc rebuild(store, hexToU128("00000000000000000000000000000031"));
        const RebuildReport rep = rebuild.runRebuildRound(force, {}, nullptr, {});
        ADD_FAILURE() << "the rebuild returned, refusal: " << rep.refusal;
    }
    catch (const DB::Exception & e)
    {
        result.code = e.code();
        result.message = e.message();
    }
    store->setEventSink(nullptr);
    result.rows = sink->snapshot();
    return result;
}

}

/// A rebuild over an undecodable `gc/state` that fails throws an exception that names the decode error, and writes no
/// `system.cas_log` row.
/// Here it fails because the newest fold seal, the source of the holds, does not decode either.
TEST(CASGCRebuild, FailedRebuildOverAnUndecodableStateNamesTheDecodeError)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolWithOneRound(backend);
    const GcState adopted = decodeGcState(readObj(*backend, store->layout().gcStateKey())->bytes);
    {
        const String seal_key = store->layout().foldSealKey(adopted.snap_generation, adopted.snap_attempt);
        OperationForTest op(*backend);
        const auto seal = (*op).read(seal_key, Retry::once());
        ASSERT_TRUE(seal.has_value());
        ASSERT_TRUE(std::holds_alternative<Committed>((*op).replace(seal_key, "not a fold seal\n", seal->etag, Retry::once())));
    }
    const String garbage = "not a gc state\n";
    overwriteGcState(*backend, store->layout(), garbage);
    const String decode_error = decodeErrorOf(garbage);
    ASSERT_FALSE(decode_error.empty());

    for (const bool force : {false, true})
    {
        SCOPED_TRACE(force ? "FORCE" : "no FORCE");
        const ThrownRebuild thrown = rebuildExpectingThrow(store, force);
        EXPECT_EQ(thrown.code, DB::ErrorCodes::CORRUPTED_DATA) << thrown.message;
        EXPECT_NE(thrown.message.find("newest fold seal"), String::npos) << thrown.message;
        EXPECT_NE(thrown.message.find(decode_error), String::npos) << thrown.message;
        EXPECT_TRUE(thrown.rows.empty());
    }
    EXPECT_EQ(readObj(*backend, store->layout().gcStateKey())->bytes, garbage);
}

/// A store error on the `GET` of `gc/state` propagates as itself; the exception does not call the state undecodable.
TEST(CASGCRebuild, StoreErrorOnTheStateReadIsNotUndecodable)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openPoolWithOneRound(backend);
    overwriteGcState(*backend, store->layout(), "not a gc state\n");
    backend->arm(store->layout().gcStateKey(), 1, []
    {
        throw DB::Exception(DB::ErrorCodes::NOT_IMPLEMENTED, "injected refusal of the gc/state read");
    });

    const ThrownRebuild thrown = rebuildExpectingThrow(store, /*force*/ true);
    ASSERT_TRUE(backend->didFire());
    EXPECT_EQ(thrown.code, DB::ErrorCodes::NOT_IMPLEMENTED) << thrown.message;
    EXPECT_NE(thrown.message.find("injected refusal of the gc/state read"), String::npos) << thrown.message;
    EXPECT_EQ(thrown.message.find("did not decode"), String::npos) << thrown.message;
    EXPECT_TRUE(thrown.rows.empty());
}

/// A `gc/state` written by a newer build is a version refusal, not undecodable bytes.
TEST(CASGCRebuild, NewerStateVersionIsNotUndecodable)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolWithOneRound(backend);
    GcState newer = decodeGcState(readObj(*backend, store->layout().gcStateKey())->bytes);
    newer.header_generation = G_BUILD + 1;
    overwriteGcState(*backend, store->layout(), encodeGcState(newer));

    const ThrownRebuild thrown = rebuildExpectingThrow(store, /*force*/ true);
    EXPECT_EQ(thrown.code, DB::ErrorCodes::UNKNOWN_FORMAT_VERSION) << thrown.message;
    EXPECT_EQ(thrown.message.find("did not decode"), String::npos) << thrown.message;
    EXPECT_TRUE(thrown.rows.empty());
}

/// A forced rebuild that refuses inside `ReplayOwners`, here over a committed ref whose manifest is gone, still reports
/// the flags it knew before the replay. The counts are written only when the replay finishes.
TEST(CASGCRebuild, RefusalInsideReplayOwnersReportsItsFlags)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolWithOneRound(backend);
    {
        OperationForTest op(*backend);
        std::vector<String> manifests;
        (*op).forEachListedKey(store->layout().manifestNamespacePrefix(RootNamespace{"00/aa@cas@"}),
            [&](const ListedKey & k) { manifests.push_back(k.key); return true; }, Retry::standard());
        ASSERT_FALSE(manifests.empty());
        for (const String & key : manifests)
            ASSERT_EQ((*op).removeCurrent(key, Retry::standard()), Removal::Removed);
    }
    Gc rebuild(store, kGc);
    const auto metrics = captureReplayOwnersMetrics(rebuild);
    const RebuildReport rep = rebuild.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_FALSE(rep.performed);
    ASSERT_NE(rep.refusal.find("names a missing or invalid part manifest"), String::npos) << rep.refusal;

    ASSERT_TRUE(metrics->has_value());
    EXPECT_EQ((*metrics)->at("is_forced"), 1u);
    EXPECT_EQ((*metrics)->at("is_baseline_absent"), 0u);
    EXPECT_GT((*metrics)->at("adopted_seal_generation"), 0u);
    EXPECT_FALSE((*metrics)->contains("refs_committed"));
}

/// The two refusals a healthy pool meets return the refusal text and write no `system.cas_log` row.
TEST(CASGCRebuild, ReturnedRefusalsWriteNoRow)
{
    struct Case
    {
        const char * name;
        bool second_identity;
        bool force;
    };
    for (const Case & c : {Case{"lease held", true, true}, Case{"healthy, no FORCE", false, false}})
    {
        SCOPED_TRACE(c.name);
        auto backend = std::make_shared<InMemoryBackend>();
        auto store = openPoolWithOneRound(backend);
        auto sink = std::make_shared<SharedEventLog>();
        store->setEventSink([sink](CasEvent e) { sink->push(std::move(e)); });
        Gc rebuild(store, c.second_identity ? hexToU128("00000000000000000000000000000002") : kGc);
        const RebuildReport rep = rebuild.runRebuildRound(c.force, {}, nullptr, {});
        store->setEventSink(nullptr);
        EXPECT_FALSE(rep.performed);
        EXPECT_FALSE(rep.refusal.empty());
        EXPECT_TRUE(sink->snapshot().empty());
    }
}

/// A rebuild CONDEMNS NOTHING (spec §7). The zero-edge condemnation that used to live here — a
/// `blobs/` LIST whose every unreached body was condemned into the rebuilt run — was the
/// r5-finding-4 data-loss vector: the rebuild's own traversal is listing-driven, so a hidden
/// durable owner made this pass condemn acked data. Its removal, the NAMED residual it leaves
/// (manifest-less orphans are retained until register R4's build/upload registry), and the
/// hold-carry that had to survive the removal are all covered by
/// `gtest_cas_rebuild_condemn_nothing.cpp`.

/// CLAMP SUPPRESSION regression (2026-07-03 night soak: 31 dangling blobs). A committed +1 for
/// blob X lands on a shard whose fold cursor is CLAMPED (behind a bodiless precommit — the fold
/// barrier), while X's only FOLDED edge (a committed ref on ANOTHER shard) drops. Without
/// suppression the pipeline condemns, graduates and DELETES X while its landed +1 sits unfolded
/// behind the clamp; the clamp release then folds the +1 into a DANGLING reference (the model's
/// SabotageSkipChangedShard, realized). With suppression a clamped pass neither graduates nor
/// redeletes; X survives until the clamp clears, after which the +1 folds and X is SPARED.
TEST(CASGCClampSuppression, LandedEdgeBehindClampNeverDeleted)
{
    auto backend = std::make_shared<InMemoryBackend>();
    /// Heap-owned, not a plain local: declaring it before the Pool (ASan 2026-07-09) only protects
    /// against an ordinary same-thread unwind, not a detached background completion holding an extra
    /// `shared_from_this()` that can still be running on another thread after this frame returns.
    auto seen = std::make_shared<DB::Cas::tests::SharedEventLog>();
    auto store = openPoolForTest(backend);
    const RootNamespace ns{"00/aa@cas@"};

    /// Folded baseline: blob X referenced by committed tbl_a (manifest m1) on shard 1.
    const ManifestRef m1 = ref(1, 0xA1);
    writeBlobBody(*backend, store->layout(), DB::UInt128(1));
    writeManifestRaw(*backend, store->layout(), ns, m1, {blobEntryFor("a", DB::UInt128(1))});
    publishCommittedTransition(*backend, store->layout(), ns, "tbl_a", std::nullopt, m1, /*shard*/1);
    Gc gc(store, kGc);
    gc.runRegularRound();
    store->renewWatermarkOnce();

    /// The CLAMP on shard 0: a bodiless precommit (fold barrier — its manifest body never written).
    const ManifestRef pre = ref(9, 0xEE);
    addPrecommitTransition(*backend, store->layout(), ns, /*build_id*/ DB::UInt128(0x99), "part_pre",
                           std::nullopt, pre, /*shard*/0);

    /// BEHIND the clamp: a committed +1 for X (manifest m2, tbl_b) on shard 0 — landed, unfoldable
    /// until the barrier clears. Then tbl_a drops on shard 1 — X's only FOLDED edge disappears.
    const ManifestRef m2 = ref(2, 0xB2);
    writeManifestRaw(*backend, store->layout(), ns, m2, {blobEntryFor("b", DB::UInt128(1))});
    publishCommittedTransition(*backend, store->layout(), ns, "tbl_b", std::nullopt, m2, /*shard*/0);
    dropRefTransition(*backend, store->layout(), ns, "tbl_a", m1, /*shard*/1);

    /// Rounds with acks current: X reaches folded in-degree 0 and is condemned, but every pass is
    /// CLAMPED (the bodiless precommit persists), so nothing may graduate or delete.
    /// Every clamped pass writes a hold row naming the manifest it waits for.
    store->setEventSink([seen](const CasEvent & e)
    {
        if (e.event_type == CasLogEventType::NamespaceFoldHold)
            seen->push(e);
    });
    const String blob_key = store->layout().blobKey(BlobRef{BlobHashAlgo::CityHash128, BlobDigest::fromU128(DB::UInt128(1))});
    for (int i = 0; i < 6; ++i)
    {
        gc.runRegularRound();
        store->renewWatermarkOnce();
        ASSERT_TRUE(headObj(*backend, blob_key).has_value())
            << "round " << i << ": X was deleted while its landed +1 sat unfolded behind the clamp";
    }

    const std::vector<CasEvent> observed_events = seen->snapshot();
    ASSERT_EQ(observed_events.size(), 6u) << "each clamped pass must write one hold row";
    const CasEvent & first = observed_events.front();
    EXPECT_EQ(first.status, CasEventStatus::Deferred);
    EXPECT_EQ(first.reason, CasReasonCode::PrecommitManifestPending);
    EXPECT_EQ(first.namespace_, ns.string());
    EXPECT_EQ(first.manifest_id, manifestRefDebugString(pre));
    /// The clamp is per namespace: the row names the clamped log, and the cursor it resolved through is in `error`.
    EXPECT_TRUE(parseRefTxnId(first.ref_log_id).has_value()) << first.ref_log_id;
    EXPECT_NE(first.error.find("resolved through"), String::npos) << first.error;
    EXPECT_EQ(first.attempts, 1u);
    EXPECT_EQ(observed_events.back().attempts, observed_events.size()) << "the same clamp is counted across rounds";
    EXPECT_EQ(first.ref_log_id, observed_events.back().ref_log_id);
    store->setEventSink(nullptr);

    /// Release the clamp: the precommit's lost body is restored. The next rounds
    /// fold through the barrier, m2's +1 lands, and X is SPARED (entry dropped, blob intact).
    writeManifestRaw(*backend, store->layout(), ns, pre, {blobEntryFor("p", DB::UInt128(1))});
    for (int i = 0; i < 4; ++i)
    {
        gc.runRegularRound();
        store->renewWatermarkOnce();
    }
    EXPECT_TRUE(headObj(*backend, blob_key).has_value());
    /// And the pipeline is unwedged: a genuinely-unreferenced blob still gets reclaimed.
    const ManifestRef m3 = ref(3, 0xC3);
    writeBlobBody(*backend, store->layout(), DB::UInt128(5));
    writeManifestRaw(*backend, store->layout(), ns, m3, {blobEntryFor("c", DB::UInt128(5))});
    publishCommittedTransition(*backend, store->layout(), ns, "tbl_c", std::nullopt, m3, /*shard*/1);
    gc.runRegularRound();
    store->renewWatermarkOnce();
    dropRefTransition(*backend, store->layout(), ns, "tbl_c", m3, /*shard*/1);
    EXPECT_TRUE(runRoundsUntilAbsent(store, gc, *backend, store->layout(), DB::UInt128(5)));
}

namespace
{

/// A catalog-admitted life whose chain is `{1,1}` birth, `T{1,2}->5`, `H{5,1}<-{1,2}`, under a
/// generation 3 `_ckpt`.
NamespaceLifeId seedSkippedEpochChain(Backend & backend, const Layout & layout, const RootNamespace & ns,
                                      const UInt128 & life_id, uint64_t gc_shards)
{
    OperationForTest op(backend);
    CasRefCatalog::casAdmitEntry(*op, layout, gc_shards, CatalogEntry{.ns = ns, .state = NsState::Live, .incarnation = life_id});
    const NamespaceLifeId life = NamespaceLifeId::fromCatalogEntry(ns, life_id);
    const auto put = [&](const RefLogTxn & txn, uint32_t generation)
    {
        createObj(backend, layout.refLogKey(life, txn.txn_id),
            sealObject(FormatId::RefLog, encodeRefLogTxnAtGeneration(txn, generation)));
    };
    put(RefLogTxn{ns.string(), RefTxnId{1, 1}, {namespaceBirthOp()}, std::nullopt}, 1);
    put(tombstoneTxn(ns.string(), RefTxnId{1, 2}, 5), 3);
    put(RefLogTxn{ns.string(), RefTxnId{5, 1}, {}, RefTxnId{1, 2}}, 3);
    RefCkpt ckpt = refCkptOf(1);
    createObj(backend, layout.refCkptKey(life), encodeRefCkptAtGeneration(ckpt, 3));
    return life;
}

}

TEST(CASGCRebuild, RebuildFollowsASkippedEpoch)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend);
    const Layout & layout = store->layout();
    const UInt128 life_id{0xF101};
    seedSkippedEpochChain(*backend, layout, RootNamespace{"00/rebuild-skipped-epoch@cas@"}, life_id,
                          store->poolConfig().gc_shards);

    Gc gc(store, kGc);
    const RebuildReport report = gc.runRebuildRound(/*force=*/false, {}, nullptr, {});
    ASSERT_TRUE(report.performed) << report.refusal;

    const GcState st = decodeGcState(readObj(*backend, layout.gcStateKey())->bytes);
    const CasFoldSeal seal = decodeFoldSeal(readObj(*backend, layout.foldSealKey(st.snap_generation, st.snap_attempt))->bytes);
    const auto row = seal.ref_lives.find(life_id);
    ASSERT_NE(row, seal.ref_lives.end());
    EXPECT_EQ(row->second.coverage.last_folded_ref_id, (RefTxnId{5, 1}));
}

/// A checkpoint that moves while the life's chain is replayed is read again, and the life is replayed from it.
TEST(CASGCRebuild, RebuildReplaysTheLifeAgainWhenItsBaseMoves)
{
    auto backend = std::make_shared<SweepReadHookBackend>();
    auto store = openPoolForTest(backend);
    const Layout & layout = store->layout();
    const NamespaceLifeId life = seedSkippedEpochChain(
        *backend, layout, RootNamespace{"00/rebuild-base-moves@cas@"}, UInt128{0xF102}, store->poolConfig().gc_shards);
    backend->arm(layout.refLogKey(life, RefTxnId{1, 1}), 1, [&]
    {
        OperationForTest op(*backend);
        const auto current = (*op).read(layout.refCkptKey(life), Retry::once());
        ASSERT_TRUE(current.has_value());
        ASSERT_TRUE(std::holds_alternative<Committed>(
            (*op).replace(layout.refCkptKey(life), current->bytes, current->etag, Retry::once())));
    });

    Gc gc(store, kGc);
    const RebuildReport report = gc.runRebuildRound(/*force=*/false, {}, nullptr, {});
    EXPECT_TRUE(backend->didFire());
    ASSERT_TRUE(report.performed) << report.refusal;
    const GcState st = decodeGcState(readObj(*backend, layout.gcStateKey())->bytes);
    const CasFoldSeal seal = decodeFoldSeal(readObj(*backend, layout.foldSealKey(st.snap_generation, st.snap_attempt))->bytes);
    EXPECT_EQ(seal.ref_lives.at(life.incarnation).coverage.last_folded_ref_id, (RefTxnId{5, 1}));
}

namespace
{

bool isWriteRequest(JournalVerb verb)
{
    return verb == JournalVerb::Write || verb == JournalVerb::Remove || verb == JournalVerb::RemoveMany
        || verb == JournalVerb::Publish;
}

/// The keys written after the last read or `HEAD` of `probed_key`, which must have been read.
std::vector<String> writesAfterLastProbeOf(const std::vector<JournalEntry> & journal, const String & probed_key)
{
    std::optional<size_t> last_probe;
    for (size_t i = 0; i < journal.size(); ++i)
        if (!journal[i].keys.empty() && journal[i].keys.front() == probed_key
            && (journal[i].verb == JournalVerb::Read || journal[i].verb == JournalVerb::Head))
            last_probe = i;
    EXPECT_TRUE(last_probe.has_value()) << "the rebuild never read " << probed_key;
    std::vector<String> written;
    for (size_t i = last_probe.value_or(journal.size()); i < journal.size(); ++i)
        if (isWriteRequest(journal[i].verb))
            written.insert(written.end(), journal[i].keys.begin(), journal[i].keys.end());
    return written;
}

}

namespace
{

const RootNamespace kWriterNs{"00/aa@cas@"};
const UInt128 kReusedBody{7};

/// Writer X has a durable precommit of `part_x` whose manifest body is missing, and it reused body `kReusedBody`, which
/// no committed part names. No writer appends a precommit before its manifest, so the test appends the record directly
/// to model a body the store lost.
ManifestRef seedBodilessPrecommitOverReusedBody(Backend & backend, const Layout & layout)
{
    writeBlobBody(backend, layout, kReusedBody);
    const ManifestRef pre = ref(5, 0xC5);
    addPrecommitTransition(backend, layout, kWriterNs, /*build_id*/ DB::UInt128(0x55), "part_x", std::nullopt, pre);
    return pre;
}

}

/// A rebuild derives edges from owner state, so a live precommit whose manifest it cannot read leaves
/// blobs uncounted; installing that baseline lets a later zero transition delete a body X still uses.
/// The last fold held the namespace on that precommit, so the rebuild counts the owners at the chain end.
TEST(CASGCRebuild, RefusesABaselineThatCannotCountALivePrecommit)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    const Layout & layout = store->layout();
    const ManifestRef anchor = ref(1, 0xA1);
    writeBlobBody(*backend, layout, DB::UInt128(1));
    writeManifestRaw(*backend, layout, kWriterNs, anchor, {blobEntryFor("a", DB::UInt128(1))});
    publishCommittedTransition(*backend, layout, kWriterNs, "tbl", std::nullopt, anchor);
    const ManifestRef pre = seedBodilessPrecommitOverReusedBody(*backend, layout);
    {
        Gc gc(store, kGc);
        gc.runRegularRound();
    }
    /// An adopted baseline under a lease nobody holds, which a rebuild with a fresh identity can claim.
    {
        const auto current = readObj(*backend, layout.gcStateKey());
        ASSERT_TRUE(current.has_value());
        GcState freed = decodeGcState(current->bytes);
        ASSERT_GT(freed.snap_generation, 0u);
        freed.lease = GcLease{};
        OperationForTest op(*backend);
        ASSERT_TRUE(std::holds_alternative<Committed>(
            (*op).replace(layout.gcStateKey(), encodeGcState(freed), current->etag, Retry::once())));
        const CasFoldSeal folded = decodeFoldSeal(readObj(*backend, layout.foldSealKey(freed.snap_generation, freed.snap_attempt))->bytes);
        ASSERT_TRUE(folded.ref_lives.at(catalogLifeIdForTest(*backend, layout, kWriterNs)).coverage.hold.has_value())
            << "positive control: the fold held the namespace on the precommit";
    }

    const auto before = readObj(*backend, layout.gcStateKey());
    ASSERT_TRUE(before.has_value());

    backend->clearJournal();
    Gc rebuild(store, hexToU128("00000000000000000000000000000021"));
    const RebuildReport refused = rebuild.runRebuildRound(/*force*/ true, {}, nullptr, {});
    EXPECT_FALSE(refused.performed);
    EXPECT_NE(refused.refusal.find("live precommit '00/aa@cas@/part_x'"), String::npos) << refused.refusal;
    EXPECT_NE(refused.refusal.find("stale-precommit sweep"), String::npos) << refused.refusal;

    const auto after = readObj(*backend, layout.gcStateKey());
    ASSERT_TRUE(after.has_value());
    GcState after_state = decodeGcState(after->bytes);
    EXPECT_EQ(after_state.lease.owner, hexToU128("00000000000000000000000000000021")) << "the claim stays";
    EXPECT_EQ(after_state.lease.seq, 1u);
    after_state.lease = GcLease{};
    EXPECT_EQ(encodeGcState(after_state), before->bytes) << "a refused rebuild changed gc/state beyond its lease claim";
    EXPECT_TRUE(writesAfterLastProbeOf(backend->journal(), layout.manifestKey(ManifestId{kWriterNs, pre})).empty())
        << "a refused rebuild wrote after the refusal";
}

/// The same precommit appended after the last fold: the rebuild counts the owners at the adopted cursor, so it does not
/// read the precommit. The next fold holds the namespace on it, as without the rebuild, and the reused body survives.
TEST(CASGCRebuild, BodilessPrecommitAboveTheParentCursorIsLeftToTheNextFold)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const ManifestRef anchor = ref(1, 0xA1);
    writeBlobBody(*backend, layout, DB::UInt128(1));
    writeManifestRaw(*backend, layout, kWriterNs, anchor, {blobEntryFor("a", DB::UInt128(1))});
    publishCommittedTransition(*backend, layout, kWriterNs, "tbl", std::nullopt, anchor);
    Gc gc(store, kGc);
    runRegularRoundReclaiming(gc);
    store->renewWatermarkOnce();
    seedBodilessPrecommitOverReusedBody(*backend, layout);

    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_EQ(rep.live_precommits, 0u);
    const RoundReport next = runRegularRoundReclaiming(gc);
    EXPECT_EQ(next.namespaces_held, 1u) << "the fold after the rebuild did not hold on the precommit";
    EXPECT_FALSE(runRoundsUntilAbsent(store, gc, *backend, layout, kReusedBody)) << "the body the precommit names was deleted";
}

/// The loss sequence behind the refusal: the lost manifest is restored, X promotes, and another part adds and drops the
/// reused body. The body must survive every round that follows.
TEST(CASGCRebuild, LivePrecommitWithoutAManifestKeepsItsBodyThroughARebuild)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const ManifestRef pre = seedBodilessPrecommitOverReusedBody(*backend, layout);

    Gc gc(store, kGc);
    const RebuildReport refused = gc.runRebuildRound(/*force*/ false, {}, nullptr, {});
    ASSERT_FALSE(refused.performed);
    ASSERT_NE(refused.refusal.find("live precommit '00/aa@cas@/part_x'"), String::npos) << refused.refusal;

    writeManifestRaw(*backend, layout, kWriterNs, pre, {blobEntryFor("x", kReusedBody)});
    promoteTransition(*backend, layout, kWriterNs, /*build_id*/ DB::UInt128(0x55), "part_x", pre);
    const ManifestRef other = ref(6, 0xD6);
    writeManifestRaw(*backend, layout, kWriterNs, other, {blobEntryFor("o", kReusedBody)});
    publishCommittedTransition(*backend, layout, kWriterNs, "part_other", std::nullopt, other);
    runRegularRoundReclaiming(gc);
    store->renewWatermarkOnce();
    dropRefTransition(*backend, layout, kWriterNs, "part_other", other);

    EXPECT_FALSE(runRoundsUntilAbsent(store, gc, *backend, layout, kReusedBody))
        << "the body committed part_x names was deleted";
}

/// A rebuild whose query is killed while it reads a fold seal reports the read's own failure, not an undecodable
/// seal that tells the operator to recreate the pool: for the adopted seal, and for the newest one found by
/// listing when `gc/state` is gone.
TEST(CASGCRebuild, KilledRebuildIsNotUndecodableSeal)
{
    for (const bool state_lost : {false, true})
    {
        SCOPED_TRACE(state_lost ? "newest listed seal" : "adopted seal");
        auto backend = std::make_shared<SweepReadHookBackend>();
        auto store = openPoolForTest(backend);
        const Layout & layout = store->layout();
        const RootNamespace ns{"00/aa@cas@"};
        writeBlobBody(*backend, layout, DB::UInt128(1));
        writeManifestRaw(*backend, layout, ns, ref(1, 0xAA), {blobEntryFor("a", DB::UInt128(1))});
        publishCommittedTransition(*backend, layout, ns, "tbl", std::nullopt, ref(1, 0xAA));
        Gc gc(store, kGc);
        gc.runRegularRound();
        const GcState st = decodeGcState(readObj(*backend, layout.gcStateKey())->bytes);
        ASSERT_GT(st.snap_generation, 0u);
        if (state_lost)
        {
            const auto state_meta = headObj(*backend, layout.gcStateKey());
            ASSERT_TRUE(state_meta);
            ASSERT_EQ(removeExact(*backend, layout.gcStateKey(), state_meta->etag), Removal::Removed);
        }

        std::optional<int> code;
        String message;
        std::thread rebuild_thread([&]
        {
            std::optional<DB::ThreadStatus> thread_status;
            thread_status.emplace();
            CasKillableQuery query(getContext().context);
            backend->arm(layout.foldSealKey(st.snap_generation, st.snap_attempt), 1, [&]
            {
                query.kill();
                throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "injected fold seal read failure");
            });
            try
            {
                Gc rebuild(store, hexToU128("00000000000000000000000000000028"));
                (void)rebuild.runRebuildRound(/*force*/ true, {}, nullptr, {});
            }
            catch (const DB::Exception & e)
            {
                code = e.code();
                message = e.message();
            }
        });
        rebuild_thread.join();

        ASSERT_TRUE(backend->didFire()) << "the rebuild never read the fold seal";
        ASSERT_TRUE(code) << "the killed rebuild returned normally";
        EXPECT_EQ(*code, DB::ErrorCodes::NETWORK_ERROR) << message;
        EXPECT_NE(message.find("injected fold seal read failure"), String::npos) << message;
        EXPECT_EQ(message.find("UNDECODABLE"), String::npos) << message;
    }
}

/// The refusal is a wait, not a verdict: once the manifest is readable, a second rebuild by the same `Gc` counts the
/// precommit.
TEST(CASGCRebuild, RebuildRefusedForAnUnreadableManifestSucceedsOnceItIsReadable)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend);
    const Layout & layout = store->layout();
    const ManifestRef pre = seedBodilessPrecommitOverReusedBody(*backend, layout);

    Gc refused(store, hexToU128("00000000000000000000000000000022"));
    const RebuildReport refusal = refused.runRebuildRound(/*force*/ false, {}, nullptr, {});
    ASSERT_FALSE(refusal.performed);
    ASSERT_NE(refusal.refusal.find("live precommit '00/aa@cas@/part_x'"), String::npos) << refusal.refusal;

    writeManifestRaw(*backend, layout, kWriterNs, pre, {blobEntryFor("x", kReusedBody)});
    /// The refused attempt left a generation-0 `gc/state` under its own lease, which looks healthy; the same
    /// identity retries.
    const RebuildReport rep = refused.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_EQ(rep.live_precommits, 1u);
    EXPECT_TRUE(rep.is_forced);
}

namespace
{

const RootNamespace kDroppedNs{"00/dropped@cas@"};

void publishBlobPart(const PoolPtr & store, const RootNamespace & ns, const String & ref_name, const String & payload)
{
    ManifestEntry entry;
    entry.path = "data.bin";
    entry.placement = EntryPlacement::Blob;
    entry.ref = idOf(payload);
    entry.blob_size = payload.size();
    PartWriteInfo info;
    info.intended_ref = ns.string() + "/" + ref_name;
    auto build = store->beginPartWrite(info);
    const ManifestId id = build->stageManifest({entry});
    build->precommitAdd(ns, ref_name, id);
    build->putBlob(idOf(payload), BlobSource::fromString(payload));
    build->promote(ns, ref_name, build->buildId(), id);
}

void runReclaimingRounds(const PoolPtr & store, Gc & gc, int rounds)
{
    for (int i = 0; i < rounds; ++i)
    {
        runRegularRoundReclaiming(gc);
        store->renewWatermarkOnce();
    }
}

/// Every key except those of the GC plane, of the manifests of `ns` and of the blobs.
std::set<String> keysOutsideGcPlaneManifestsAndBlobs(Backend & backend, const Layout & layout, const RootNamespace & ns)
{
    const String gc_prefix = layout.gcHbKey().substr(0, layout.gcHbKey().size() - String("hb").size());
    const String manifest_prefix = layout.manifestNamespacePrefix(ns);
    const String blob_prefix = layout.blobsPrefix();
    std::set<String> keys;
    OperationForTest op(backend);
    (*op).forEachListedKey("", [&](const ListedKey & k)
    {
        if (!k.key.starts_with(gc_prefix) && !k.key.starts_with(manifest_prefix) && !k.key.starts_with(blob_prefix))
            keys.insert(k.key);
        return true;
    }, Retry::standard());
    return keys;
}

bool anyKeyUnder(Backend & backend, const String & prefix)
{
    OperationForTest op(backend);
    return !(*op).list(prefix, "", /*limit=*/1, Retry::standard()).keys.empty();
}

/// The adopted seal's row of `life_id`.
std::optional<RefLifeFoldState> adoptedSealRow(Backend & backend, const Layout & layout, const UInt128 & life_id)
{
    const GcState st = decodeGcState(readObj(backend, layout.gcStateKey())->bytes);
    const CasFoldSeal seal = decodeFoldSeal(readObj(backend, layout.foldSealKey(st.snap_generation, st.snap_attempt))->bytes);
    const auto it = seal.ref_lives.find(life_id);
    if (it == seal.ref_lives.end())
        return std::nullopt;
    return it->second;
}

std::optional<CatalogEntry> catalogRowOf(Backend & backend, const Layout & layout, const RootNamespace & ns)
{
    OperationForTest op(backend);
    for (const CatalogEntry & entry : CasRefCatalog::read(*op, layout).catalog.entries)
        if (entry.ns == ns)
            return entry;
    return std::nullopt;
}

}

/// A rebuild after a table is dropped leaves the removal to finish as it does without a rebuild: the catalog row is
/// drained, and the table's ref objects, its part's manifest and its blob are reclaimed.
TEST(CASGCRebuild, RebuildFinishesTheRemovalOfADroppedTable)
{
    enum class Script
    {
        NoRebuild,
        RebuildAfterDrop,
        RebuildTwiceAfterDrop,
        RebuildAfterTheRemovalFolded,
    };
    struct Outcome
    {
        std::set<String> keys;
        std::optional<CatalogEntry> row;
        bool blob_present = false;
        bool manifest_listed = false;
        bool stream_listed = false;
    };
    const String payload = "the only blob of the dropped table";
    const auto run = [&](Script script) -> Outcome
    {
        auto backend = std::make_shared<InMemoryBackend>();
        auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
        const Layout & layout = store->layout();
        publishBlobPart(store, kDroppedNs, "p", payload);
        Gc gc(store, kGc);
        runReclaimingRounds(store, gc, 1);
        store->dropNamespace(kDroppedNs);
        if (script == Script::RebuildAfterTheRemovalFolded)
            runReclaimingRounds(store, gc, 1);
        const int rebuilds = script == Script::NoRebuild ? 0 : (script == Script::RebuildTwiceAfterDrop ? 2 : 1);
        for (int i = 0; i < rebuilds; ++i)
        {
            const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
            EXPECT_TRUE(rep.performed) << rep.refusal;
        }
        runReclaimingRounds(store, gc, 12);
        return Outcome{
            .keys = keysOutsideGcPlaneManifestsAndBlobs(*backend, layout, kDroppedNs),
            .row = catalogRowOf(*backend, layout, kDroppedNs),
            .blob_present = !blobAbsent(*backend, layout, u128Of(payload)),
            .manifest_listed = anyKeyUnder(*backend, layout.manifestNamespacePrefix(kDroppedNs)),
            .stream_listed = anyKeyUnder(*backend, layout.namespaceStreamRootPrefix())};
    };

    const Outcome oracle = run(Script::NoRebuild);
    ASSERT_FALSE(oracle.row.has_value()) << "positive control: without a rebuild the removal drains its catalog row";
    ASSERT_FALSE(oracle.blob_present) << "positive control: without a rebuild the dropped table's blob is reclaimed";
    ASSERT_FALSE(oracle.manifest_listed) << "positive control: without a rebuild the dropped table's manifest is reclaimed";
    ASSERT_FALSE(oracle.stream_listed) << "positive control: without a rebuild the dropped table's ref log is reclaimed";

    for (const Script script : {Script::RebuildAfterDrop, Script::RebuildTwiceAfterDrop, Script::RebuildAfterTheRemovalFolded})
    {
        SCOPED_TRACE(static_cast<int>(script));
        const Outcome rebuilt = run(script);
        EXPECT_FALSE(rebuilt.row.has_value()) << "the catalog row stayed in state "
            << (rebuilt.row ? static_cast<int>(rebuilt.row->state) : -1);
        EXPECT_FALSE(rebuilt.stream_listed);
        EXPECT_FALSE(rebuilt.blob_present);
        EXPECT_FALSE(rebuilt.manifest_listed);
        std::vector<String> only_rebuilt;
        std::vector<String> only_oracle;
        std::set_difference(rebuilt.keys.begin(), rebuilt.keys.end(), oracle.keys.begin(), oracle.keys.end(),
                            std::back_inserter(only_rebuilt));
        std::set_difference(oracle.keys.begin(), oracle.keys.end(), rebuilt.keys.begin(), rebuilt.keys.end(),
                            std::back_inserter(only_oracle));
        EXPECT_TRUE(only_rebuilt.empty()) << fmt::format("left only after the rebuild: {}", fmt::join(only_rebuilt, ", "));
        EXPECT_TRUE(only_oracle.empty()) << fmt::format("left only without the rebuild: {}", fmt::join(only_oracle, ", "));
    }
}

namespace
{

/// A table dropped after the last fold, then a `FORCE` rebuild: the life keeps its adopted row, without cleanup
/// evidence. The next fold folds the removal record and records the evidence, and the rounds reclaim the part's
/// manifest and blob and drain the catalog row, as without a rebuild.
void expectDropAboveTheParentCursorReclaimedAfterARebuild(const RootNamespace & ns)
{
    const String payload = "the only blob of the dropped table";
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishBlobPart(store, ns, "p", payload);
    Gc gc(store, kGc);
    runReclaimingRounds(store, gc, 1);
    const UInt128 life_id = catalogLifeIdForTest(*backend, layout, ns);
    const std::optional<RefLifeFoldState> folded = adoptedSealRow(*backend, layout, life_id);
    ASSERT_TRUE(folded.has_value());
    store->dropNamespace(ns);

    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    const std::optional<RefLifeFoldState> rebuilt = adoptedSealRow(*backend, layout, life_id);
    ASSERT_TRUE(rebuilt.has_value());
    EXPECT_EQ(rebuilt->coverage, folded->coverage) << "the rebuild moved the cursor of the dropped life";
    EXPECT_FALSE(rebuilt->cleanup_evidence.has_value());

    runReclaimingRounds(store, gc, 1);
    const std::optional<RefLifeFoldState> after_fold = adoptedSealRow(*backend, layout, life_id);
    ASSERT_TRUE(after_fold.has_value());
    EXPECT_TRUE(after_fold->cleanup_evidence.has_value()) << "the fold after the rebuild recorded no cleanup evidence";

    runReclaimingRounds(store, gc, 12);
    EXPECT_FALSE(catalogRowOf(*backend, layout, ns).has_value());
    EXPECT_TRUE(blobAbsent(*backend, layout, u128Of(payload)));
    EXPECT_FALSE(anyKeyUnder(*backend, layout.manifestNamespacePrefix(ns)));
    EXPECT_FALSE(anyKeyUnder(*backend, layout.namespaceStreamRootPrefix()));
}

}

TEST(CASGCRebuild, DroppedTableAboveTheParentCursorIsReclaimedAfterTheRebuild)
{
    expectDropAboveTheParentCursorReclaimedAfterARebuild(kDroppedNs);
}

/// `UNFREEZE` drops a shadow namespace: the same removal as a dropped table.
TEST(CASGCRebuild, UnfrozenShadowAboveTheParentCursorIsReclaimedAfterTheRebuild)
{
    expectDropAboveTheParentCursorReclaimedAfterARebuild(RootNamespace{"00/shadow/bk1/dropped@cas@"});
}

/// Under the pool's own mounted server root the orphan-manifest sweep has a floor to judge by, so a rebuild after
/// a drop leaves nothing behind: the whole listing outside the GC plane, manifest and blob included, equals the one
/// without a rebuild. The sweep runs once per simulated interval.
TEST(CASGCRebuild, RebuildLeavesNoResidueOfADroppedTableUnderTheMountedRoot)
{
    enum class Script
    {
        NoRebuild,
        RebuildAfterDrop,
        RebuildAfterTheRemovalFolded,
    };
    const RootNamespace mounted_ns{"test/dropped@cas@"};
    const String payload = "the only blob of the dropped table";
    const auto run = [&](Script script) -> std::set<String>
    {
        auto backend = std::make_shared<InMemoryBackend>();
        auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
        const Layout & layout = store->layout();
        uint64_t now_ms = 1000;
        Gc gc(store, kGc, [&now_ms] { return now_ms; });
        const uint64_t interval_ms = store->poolConfig().orphan_manifest_sweep_interval_sec * 1000 + 1;
        const auto reclaiming_rounds = [&](int rounds)
        {
            for (int i = 0; i < rounds; ++i)
            {
                now_ms += interval_ms;
                runRegularRoundReclaiming(gc);
                store->renewWatermarkOnce();
            }
        };
        publishBlobPart(store, mounted_ns, "p", payload);
        reclaiming_rounds(1);
        store->dropNamespace(mounted_ns);
        if (script == Script::RebuildAfterTheRemovalFolded)
            reclaiming_rounds(1);
        if (script != Script::NoRebuild)
        {
            const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
            EXPECT_TRUE(rep.performed) << rep.refusal;
        }
        reclaiming_rounds(12);

        const String gc_prefix = layout.gcHbKey().substr(0, layout.gcHbKey().size() - String("hb").size());
        std::set<String> keys;
        OperationForTest op(*backend);
        (*op).forEachListedKey("", [&](const ListedKey & k)
        {
            if (!k.key.starts_with(gc_prefix))
                keys.insert(k.key);
            return true;
        }, Retry::standard());
        return keys;
    };

    const std::set<String> oracle = run(Script::NoRebuild);
    for (const Script script : {Script::RebuildAfterDrop, Script::RebuildAfterTheRemovalFolded})
    {
        SCOPED_TRACE(static_cast<int>(script));
        const std::set<String> rebuilt = run(script);
        std::vector<String> only_rebuilt;
        std::vector<String> only_oracle;
        std::set_difference(rebuilt.begin(), rebuilt.end(), oracle.begin(), oracle.end(), std::back_inserter(only_rebuilt));
        std::set_difference(oracle.begin(), oracle.end(), rebuilt.begin(), rebuilt.end(), std::back_inserter(only_oracle));
        EXPECT_TRUE(only_rebuilt.empty()) << fmt::format("left only after the rebuild: {}", fmt::join(only_rebuilt, ", "));
        EXPECT_TRUE(only_oracle.empty()) << fmt::format("left only without the rebuild: {}", fmt::join(only_oracle, ", "));
    }
}

/// A `Removing` row whose removal record is not in the log yet gets no cleanup evidence from a rebuild, so it
/// stays `Removing`.
TEST(CASGCRebuild, RemovingLifeWithoutItsRemovalRecordStaysRemoving)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishBlobPart(store, kDroppedNs, "p", "a blob of a table whose removal has not logged");
    Gc gc(store, kGc);
    runReclaimingRounds(store, gc, 1);
    {
        OperationForTest op(*backend);
        CasRefCatalog::casUpdate(*op, layout, [](const RefCatalog & current)
        {
            RefCatalog next = current;
            for (CatalogEntry & entry : next.entries)
                if (entry.ns == kDroppedNs)
                {
                    entry.state = NsState::Removing;
                    entry.removal_started_round = 1;
                }
            return next;
        });
    }
    const UInt128 life_id = catalogRowOf(*backend, layout, kDroppedNs)->incarnation;

    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    const auto row = adoptedSealRow(*backend, layout, life_id);
    ASSERT_TRUE(row.has_value());
    EXPECT_FALSE(row->cleanup_evidence.has_value());

    runReclaimingRounds(store, gc, 3);
    const auto catalog_row = catalogRowOf(*backend, layout, kDroppedNs);
    ASSERT_TRUE(catalog_row.has_value());
    EXPECT_EQ(catalog_row->state, NsState::Removing);
    EXPECT_EQ(catalog_row->incarnation, life_id);
}

/// A table created again under a dropped table's name is a new life: a rebuild gives it no cleanup evidence and
/// keeps its blob.
TEST(CASGCRebuild, RebornNamespaceGetsNoCleanupEvidence)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishBlobPart(store, kDroppedNs, "p", "a blob of the first life");
    Gc gc(store, kGc);
    runReclaimingRounds(store, gc, 1);
    store->dropNamespace(kDroppedNs);
    ASSERT_TRUE(gc.runRebuildRound(/*force*/ true, {}, nullptr, {}).performed);
    runReclaimingRounds(store, gc, 3);
    ASSERT_FALSE(catalogRowOf(*backend, layout, kDroppedNs).has_value());

    const String reborn_payload = "a blob of the second life";
    publishBlobPart(store, kDroppedNs, "p", reborn_payload);
    runReclaimingRounds(store, gc, 1);
    const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    const auto reborn = catalogRowOf(*backend, layout, kDroppedNs);
    ASSERT_TRUE(reborn.has_value());
    const auto row = adoptedSealRow(*backend, layout, reborn->incarnation);
    ASSERT_TRUE(row.has_value());
    EXPECT_FALSE(row->cleanup_evidence.has_value());

    runReclaimingRounds(store, gc, 6);
    const auto after = catalogRowOf(*backend, layout, kDroppedNs);
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->state, NsState::Live);
    EXPECT_FALSE(blobAbsent(*backend, layout, u128Of(reborn_payload)));
}
