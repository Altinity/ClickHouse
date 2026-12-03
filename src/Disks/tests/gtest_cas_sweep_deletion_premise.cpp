#include <gtest/gtest.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFoldSealFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasOrphanManifestSweep.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include "cas_killable_query.h"
#include "cas_sweep_test_support.h"
#include "cas_test_helpers.h"
#include <Common/ThreadStatus.h>
#include <Common/tests/gtest_global_context.h>
#include <fmt/ranges.h>

#include <algorithm>
#include <functional>
#include <optional>
#include <thread>
#include <vector>

namespace DB::ErrorCodes
{
    extern const int NETWORK_ERROR;
    extern const int QUERY_WAS_CANCELLED;
    extern const int READONLY;
}

using namespace DB::Cas;
using namespace DB::Cas::tests;

/// Spec §6, the sweep deletion premise. A manifest of an epoch-`E` build is deletable only when the
/// namespace cursor has consumed epoch `E`'s seal AND no unconsumed tail record above the cursor names
/// it as a removal target; on ANY uncertainty the sweep RETAINS and says why.
///
/// WHY THE CURSOR AND NOT A LISTING. The sweep's pre-existing protection view is assembled from an
/// enumeration of the namespace's ref objects, and arithmetic ref intake demoted exactly that
/// enumeration to a hint: a store may omit a durable key from a `LIST`. A hidden `+1` above the cursor
/// therefore makes an owned manifest look unowned, and deleting it is data loss; a hidden `-1` makes a
/// removal target look unprotected, and deleting it clamps the fold forever on the missing body. The
/// premise closes the first by arithmetic (grants do not cross epochs, and an epoch is left only over
/// its consumed seal) and the second by refusing whenever the tail is not decidable.
namespace
{

/// The build's epoch. The namespace's seeded ref log lives at writer epoch 1 (`appendRefLogSeed`), so
/// naming the build's epoch 1 as well keeps the fixture coherent: a cursor at `{2, _}` is then a cursor
/// that genuinely crossed epoch 1's closing seal, not an invented number above an unrelated stream.
constexpr uint64_t kBuildEpoch = 1;
const String kServerRoot = "00";

ManifestRef ref(uint64_t seq, uint64_t ordinal)
{
    return ManifestRef{.writer_epoch = kBuildEpoch, .build_sequence = seq,
                       .manifest_ordinal = static_cast<uint32_t>(ordinal)};
}

BuildPrefix buildPrefix(uint64_t seq)
{
    return BuildPrefix{.writer_epoch = kBuildEpoch, .build_sequence = seq};
}

/// A fold cursor names a record GC read; without a snapshot above it, that record is still there.
void seedCursorAt(Backend & backend, const Layout & layout, const RootNamespace & ns, RefTxnId cursor,
                  std::optional<RefHold> hold = std::nullopt)
{
    seedFoldCursorForTest(backend, layout, ns, cursor, hold);
    fixture::writeRefLogRaw(backend, layout, RefLogTxn{ns.string(), cursor, {}, std::nullopt});
}

/// A pool with ONE eligible-but-unowned manifest body under build sequence 5: the shape the sweep is
/// meant to reclaim, so that every test below differs only in the durable fold state.
struct OrphanFixture
{
    std::shared_ptr<InMemoryBackend> backend = std::make_shared<InMemoryBackend>();
    PoolPtr store;
    RootNamespace ns{"00/aa@cas@"};
    ManifestRef orphan = ref(5, 0xAB);

    explicit OrphanFixture(uint64_t gc_fold_max_defer_rounds = 8)
    {
        store = openPoolForTest(backend, gc_fold_max_defer_rounds);
        /// This fixture has no ref transaction, but it is a normal empty catalog life rather than the
        /// deliberate missing-checkpoint corruption shape. State that empty recovery frontier before
        /// exercising the independent sweep-deletion premise.
        casAdmitRecoverableEntry(*backend, store->layout(), ns);
        writeManifestRaw(*backend, store->layout(), ns, orphan, {blobEntryFor("a", DB::UInt128(1))});
        /// min_active_build_sequence 6 > build_sequence 5: the durable watermark fact makes the prefix ELIGIBLE, which
        /// is the half the premise sits on top of.
        setWatermarkMinActive(*backend, store->layout(), kServerRoot, kBuildEpoch, /*min_active_build_sequence*/6);
    }

    String orphanKey() const { return store->layout().manifestKey(ManifestId{ns, orphan}); }
    bool orphanExists() const
    {
        OperationForTest op(*backend);
        return (*op).head(orphanKey(), Retry::once()).has_value();
    }
};

/// The same admissible orphan shape as `OrphanFixture`, but without its legal manifest write: the
/// test below must plant undecodable bytes as the key's first and only incarnation.
struct UndecodableOrphanFixture
{
    std::shared_ptr<InMemoryBackend> backend = std::make_shared<InMemoryBackend>();
    PoolPtr store;
    RootNamespace ns{"00/aa@cas@"};
    ManifestRef orphan = ref(5, 0xAB);

    UndecodableOrphanFixture()
    {
        store = openPoolForTest(backend);
        casAdmitRecoverableEntry(*backend, store->layout(), ns);
        setWatermarkMinActive(*backend, store->layout(), kServerRoot, kBuildEpoch, /*min_active_build_sequence*/6);
    }

    String orphanKey() const { return store->layout().manifestKey(ManifestId{ns, orphan}); }
    bool orphanExists() const
    {
        OperationForTest op(*backend);
        return (*op).head(orphanKey(), Retry::once()).has_value();
    }
};

}

/// Rule (1), the load-bearing case. The cursor is still INSIDE the build's own epoch, so epoch 1's
/// closing seal is not proven consumed and an unfolded `+1` naming this build may still exist above the
/// cursor. The body survives, and the sweep says so through its `warnings` out-param.
TEST(CASSweepDeletionPremise, AnUnconsumedEpochSealRetainsTheBuildsManifests)
{
    OrphanFixture f;
    seedCursorAt(*f.backend, f.store->layout(), f.ns, RefTxnId{kBuildEpoch, 3});

    std::vector<String> warnings;
    const uint64_t deleted = sweepNamespace(*f.store, f.ns, buildPrefix(5), &warnings);

    EXPECT_EQ(deleted, 0u);
    EXPECT_TRUE(f.orphanExists())
        << "the cursor sits at {1,3}, inside the build's own epoch -- epoch 1's closing seal is not "
           "consumed, so a grant naming this build may still be unfolded above the cursor";
    ASSERT_EQ(warnings.size(), 1u) << "a retained manifest is a visible decision, not a silent one";
    EXPECT_NE(warnings[0].find(f.orphanKey()), String::npos);
    EXPECT_NE(warnings[0].find("seal"), String::npos);
}

/// Rule (1) satisfied and the tail clean: the ordinary reclaim still happens, by exact token.
TEST(CASSweepDeletionPremise, AConsumedEpochSealWithACleanTailDeletes)
{
    OrphanFixture f;
    /// A cursor at `{2, 1}` is in an epoch strictly above the build's. An epoch is left ONLY over its
    /// consumed `EpochSeal`, so this cursor is durable proof that every epoch-1 record is folded.
    seedCursorAt(*f.backend, f.store->layout(), f.ns, RefTxnId{kBuildEpoch + 1, 1});

    std::vector<String> warnings;
    const uint64_t deleted = sweepNamespace(*f.store, f.ns, buildPrefix(5), &warnings);

    EXPECT_EQ(deleted, 1u);
    EXPECT_FALSE(f.orphanExists());
    EXPECT_TRUE(warnings.empty()) << "nothing was retained, so nothing is warned about";
}

/// The round commits its orphan cursor before the namespace janitor runs, so the bodies that commit nominated are
/// deleted even when the janitor then ends a killed round with its failure; a live round treats the same janitor
/// failure as a leak and succeeds.
TEST(CASSweepDeletionPremise, AKilledJanitorAfterTheCommitLeavesNoNominatedBody)
{
    for (const bool killed : {false, true})
    {
        SCOPED_TRACE(killed ? "killed query" : "live query");
        OrphanFixture f(/*gc_fold_max_defer_rounds*/0);
        const Layout & layout = f.store->layout();
        seedCursorAt(*f.backend, layout, f.ns, RefTxnId{kBuildEpoch + 1, 1});
        const String dead_log = layout.refLogKey(
            NamespaceLifeId::fromCatalogEntry(RootNamespace{"dead/janitor-kill"}, UInt128{0xDB}), RefTxnId{1, 1});
        {
            OperationForTest op(*f.backend);
            ASSERT_TRUE(std::holds_alternative<Committed>((*op).create(dead_log, "dead residue", Retry::once())));
        }

        int code = 0;
        String message;
        uint64_t nominations_deleted = 0;
        std::atomic<bool> fired{false};
        onKillableQueryThread([&](CasKillableQuery & query)
        {
            f.backend->onBeforeBulkRemove([&]
            {
                if (fired.exchange(true))
                    return;
                if (killed)
                    query.kill();
                throw DB::Exception(DB::ErrorCodes::READONLY, "injected janitor batch delete refusal");
            });
            Gc gc(f.store, hexToU128("00000000000000000000000000000001"));
            gc.setPhaseSink([&](const GcPhaseRecord & phase)
            {
                if (phase.phase == "orphan_sweep")
                    nominations_deleted = phase.metrics.at("deleted");
            });
            try
            {
                ASSERT_TRUE(runRegularRoundReclaiming(gc).acquired_lease);
            }
            catch (const DB::Exception & e)
            {
                code = e.code();
                message = e.message();
            }
            f.backend->onBeforeBulkRemove({});
        });

        ASSERT_TRUE(fired.load()) << "the round sent no janitor batch delete";
        EXPECT_EQ(code, killed ? DB::ErrorCodes::READONLY : 0) << message;
        EXPECT_EQ(nominations_deleted, 1u);
        EXPECT_FALSE(f.orphanExists()) << "the nominated body outlived the commit that nominated it";
    }
}

/// Uncertainty rule, hold arm. The cursor HAS consumed epoch 1's seal, so rule (1) alone would let the
/// body go -- but the namespace is held, which means the fold could not account for everything at or
/// above the held position. A held namespace retains everything under it.
TEST(CASSweepDeletionPremise, AHeldNamespaceRetainsEvenAboveAConsumedSeal)
{
    OrphanFixture f;
    const RefHold hold{.reason = HoldReason::GapBelowWitness,
                       .offending_position = RefTxnId{kBuildEpoch + 1, 4},
                       .retry_count = 2, .next_retry_round = 9};
    seedCursorAt(*f.backend, f.store->layout(), f.ns, RefTxnId{kBuildEpoch + 1, 3}, hold);

    std::vector<String> warnings;
    const uint64_t deleted = sweepNamespace(*f.store, f.ns, buildPrefix(5), &warnings);

    EXPECT_EQ(deleted, 0u);
    EXPECT_TRUE(f.orphanExists());
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0].find("held"), String::npos);
    EXPECT_NE(warnings[0].find(String{holdReasonToWord(HoldReason::GapBelowWitness)}), String::npos)
        << "the retain reason names WHAT stopped the namespace, not just that something did";
}

/// Uncertainty rule, unreached-frontier arm in its most complete form: the adopted seal carries no row
/// for this namespace at all, so no round has ever sealed a cursor for it and nothing about its ref
/// stream is proven. This is also the state of a pool whose GC has never run.
TEST(CASSweepDeletionPremise, ANamespaceWithNoSealedCursorRetains)
{
    OrphanFixture f;
    /// A seal exists and is adopted, but it covers a DIFFERENT namespace.
    seedFoldCursorForTest(*f.backend, f.store->layout(), RootNamespace{"00/zz@cas@"},
                          RefTxnId{kBuildEpoch + 1, 1});

    std::vector<String> warnings;
    const uint64_t deleted = sweepNamespace(*f.store, f.ns, buildPrefix(5), &warnings);

    EXPECT_EQ(deleted, 0u);
    EXPECT_TRUE(f.orphanExists());
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0].find("coverage"), String::npos);
}

/// Rule (2). Removals cross epochs, so a record in a LATER epoch can name an earlier epoch's build as a
/// removal target; deleting the body before that `-1` folds clamps the fold forever on the missing body.
/// The predicate is exercised directly here because the sweep's own protection view already spares a
/// listed tail removal before the premise is ever consulted -- the point of the rule is that the SAME
/// answer is reached by the predicate both paths share, so neither path can lose it.
TEST(CASSweepDeletionPremise, AnUnconsumedTailRemovalRetainsItsTarget)
{
    OrphanFixture f;
    const String key = f.orphanKey();

    NamespaceFoldView view;
    RefCoverage cov;
    cov.classification = CoverageClass::Folded;
    cov.last_folded_ref_id = RefTxnId{kBuildEpoch + 1, 1};   /// rule (1) satisfied
    view.coverage = cov;
    view.tail_removal_targets.insert(key);

    String reason;
    EXPECT_FALSE(manifestDeletionPremise(view, ManifestKey{key, buildPrefix(5)}, &reason));
    EXPECT_NE(reason.find("removal"), String::npos);

    /// The same view without the removal target admits the deletion, so the retention above is the
    /// removal target's doing and nothing else's.
    view.tail_removal_targets.clear();
    reason.clear();
    EXPECT_TRUE(manifestDeletionPremise(view, ManifestKey{key, buildPrefix(5)}, &reason));
    EXPECT_TRUE(reason.empty());
}

/// `{0, 0}` is a legal sealed cursor: the namespace is live and its ref log is still empty. The premise
/// retains, and its message must say there is no position instead of rendering one.
TEST(CASSweepDeletionPremise, AnEmptyRefStreamCursorRetainsWithoutAPosition)
{
    OrphanFixture f;
    NamespaceFoldView view;
    RefCoverage cov;
    cov.classification = CoverageClass::Unchanged;
    cov.last_folded_ref_id = RefTxnId{};
    view.coverage = cov;

    String reason;
    SweepRetainClass retain_class = SweepRetainClass::None;
    EXPECT_FALSE(manifestDeletionPremise(view, ManifestKey{f.orphanKey(), buildPrefix(5)}, &reason, &retain_class));
    EXPECT_EQ(retain_class, SweepRetainClass::UnconsumedSeal);
    EXPECT_NE(reason.find("sealed cursor is at none"), String::npos) << reason;
}

TEST(CASSweepDeletionPremise, TheCursorPageRetainsDebrisOfANamespaceThatFoldedNothing)
{
    OrphanFixture f;
    seedFoldCursorForTest(*f.backend, f.store->layout(), f.ns, RefTxnId{});

    const ManifestSweepResult page = sweepManifestCursorPageForTest(*f.store, "", /*list_budget*/100, /*delete_budget*/10);
    EXPECT_EQ(page.deleted, 0u);
    EXPECT_EQ(page.retained_before_view, 1u);
    EXPECT_TRUE(f.orphanExists());

    std::vector<String> warnings;
    EXPECT_EQ(sweepNamespace(*f.store, f.ns, buildPrefix(5), &warnings), 0u);
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0].find("not consumed"), String::npos) << warnings[0];
    EXPECT_TRUE(f.orphanExists());
}

/// The shape a crash between staging a manifest and the table's first precommit leaves: debris under a
/// live namespace whose ref log is empty. Every round must complete, not only the first.
TEST(CASSweepDeletionPremise, ConsecutiveRoundsSurviveAnOrphanOfAnEmptyRefStream)
{
    OrphanFixture f(/*gc_fold_max_defer_rounds*/0);
    uint64_t now_ms = 1000;
    Gc gc(f.store, hexToU128("00000000000000000000000000000001"), [&] { return now_ms; });
    uint64_t pages_listed = 0;
    uint64_t retained_before_view = 0;
    gc.setPhaseSink([&](const GcPhaseRecord & phase)
    {
        if (phase.phase == "orphan_sweep")
        {
            pages_listed += phase.metrics.at("orphan_manifest_sweep_page_listed");
            retained_before_view += phase.metrics.at("retained_before_view");
        }
    });

    const RoundReport first = runRegularRoundReclaiming(gc);
    ASSERT_TRUE(first.acquired_lease);
    ASSERT_FALSE(first.deferred);
    for (int i = 0; i < 2; ++i)
    {
        now_ms += f.store->poolConfig().orphan_manifest_sweep_interval_sec * 1000;
        EXPECT_NO_THROW(runRegularRoundReclaiming(gc)) << "round " << i + 2;
    }
    EXPECT_EQ(pages_listed, 3u);
    EXPECT_EQ(retained_before_view, 3u) << "each page refuses the orphan before building a view";
    EXPECT_TRUE(f.orphanExists());

    /// Positive control: the adopted seal carries a zero cursor and the manifest is eligible, so the
    /// rounds above reached the premise rather than skipping the sweep.
    const ManifestSweepResult page = sweepManifestCursorPageForTest(*f.store, "", /*list_budget*/100, /*delete_budget*/10);
    EXPECT_EQ(page.retained_before_view, 1u);
}

/// The retention summary's total covers every class the "most of them" figure ranks, the work-budget class
/// included (otherwise the line reads "2 of 1"), and the `orphan_sweep` phase row reports that class too.
TEST(CASSweepDeletionPremise, TheRetentionSummaryAndPhaseRowCountTheWorkBudgetClass)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test",
                                                .gc_round_sweep_namespace_budget = 1, .gc_fold_max_defer_rounds = 0});
    const Layout & layout = store->layout();
    setWatermarkMinActive(*backend, layout, kServerRoot, kBuildEpoch + 1, /*min_active_build_sequence*/6);
    /// Each chain crosses into the next epoch, so the first round seals a cursor there and the debris of
    /// the build epoch passes the `UnconsumedSeal` check in the second round, which is the one that needs a view.
    for (const char * name : {"00/aa@cas@", "00/bb@cas@", "00/cc@cas@"})
    {
        const RootNamespace ns{name};
        casAdmitEntry(*backend, layout, ns);
        publishAt(*backend, layout, ns, RefTxnId{kBuildEpoch, 1}, "live", /*build_sequence=*/100, DB::UInt128(0x7001), /*birth=*/true);
        writeSealAt(*backend, layout, ns, RefTxnId{kBuildEpoch, 2});
        publishAt(*backend, layout, ns, RefTxnId{kBuildEpoch + 1, 1}, "live2", /*build_sequence=*/200, DB::UInt128(0x7002),
                  /*birth=*/false, /*prev_epoch_seal=*/RefTxnId{kBuildEpoch, 2});
        writeRecoverableCkptForRawFixture(*backend, layout, ns, RefCkpt{
            .life_epoch = kBuildEpoch, .committed_through = RefTxnId{kBuildEpoch + 1, 1},
            .checkpoint_snapshot_id = std::nullopt, .last_epoch_seal = RefTxnId{kBuildEpoch, 2}});
        writeManifestRaw(*backend, layout, ns, ref(5, 0xAB), {blobEntryFor("a", DB::UInt128(1))});
    }
    /// Retained after the view, by the `UnconsumedSeal` check: an unowned build of the cursor's own epoch.
    writeManifestRaw(*backend, layout, RootNamespace{"00/aa@cas@"},
                     ManifestRef{.writer_epoch = kBuildEpoch + 1, .build_sequence = 5, .manifest_ordinal = 0xAC},
                     {blobEntryFor("a", DB::UInt128(2))});

    uint64_t now_ms = 1000;
    Gc gc(store, hexToU128("00000000000000000000000000000001"), [&] { return now_ms; });
    ASSERT_TRUE(runRegularRoundReclaiming(gc).acquired_lease);
    now_ms += store->poolConfig().orphan_manifest_sweep_interval_sec * 1000;

    ScopedLogCapture capture("CasGc", "information");
    std::vector<GcPhaseRecord> phases;
    gc.setPhaseSink([&](const GcPhaseRecord & phase) { phases.push_back(phase); });
    const RoundReport report = runRegularRoundReclaiming(gc);
    ASSERT_TRUE(report.acquired_lease);
    ASSERT_FALSE(report.deferred);

    /// One namespace gets the view, deletes its older debris and retains the build of the cursor's epoch;
    /// the two beyond the cap are retained on the work budget, and the phase row carries both counts.
    const auto sweep_phase = std::find_if(phases.begin(), phases.end(),
        [](const GcPhaseRecord & phase) { return phase.phase == "orphan_sweep"; });
    ASSERT_NE(sweep_phase, phases.end());
    ASSERT_TRUE(sweep_phase->metrics.contains("retained_work_budget"));
    EXPECT_EQ(sweep_phase->metrics.at("retained_work_budget"), 2u);
    EXPECT_EQ(sweep_phase->metrics.at("retained_unconsumed_seal"), 1u);
    EXPECT_EQ(sweep_phase->metrics.at("retained_before_view"), 0u);
    EXPECT_EQ(capture.count("retained 3 manifest body(ies) this pass, most of them (2 of 3) for 'work_budget_exhausted'"), 1u)
        << capture.captured();
}

/// Both sweep paths call the ONE predicate: the cursor-paced page must refuse the same body the
/// per-namespace sweep refuses, for the same reason.
TEST(CASSweepDeletionPremise, TheCursorPagePathHonoursTheSamePremise)
{
    OrphanFixture f;
    seedCursorAt(*f.backend, f.store->layout(), f.ns, RefTxnId{kBuildEpoch, 3});

    const ManifestSweepResult held = sweepManifestCursorPageForTest(*f.store, "", /*list_budget*/100, /*delete_budget*/10);
    EXPECT_EQ(held.deleted, 0u);
    EXPECT_GE(held.skipped, 1u);
    EXPECT_TRUE(f.orphanExists());

    /// Consume the seal and the very same page deletes it.
    seedCursorAt(*f.backend, f.store->layout(), f.ns, RefTxnId{kBuildEpoch + 1, 1});
    const ManifestSweepResult freed = sweepManifestCursorPageForTest(*f.store, "", /*list_budget*/100, /*delete_budget*/10);
    EXPECT_EQ(freed.deleted, 1u);
    EXPECT_FALSE(f.orphanExists());
}

/// One undecodable body must be retained without preventing the same page from deciding a later key.
TEST(CASSweepDeletionPremise, AnUndecodableManifestDoesNotWedgeTheCursorPage)
{
    UndecodableOrphanFixture f;
    seedCursorAt(*f.backend, f.store->layout(), f.ns, RefTxnId{kBuildEpoch + 1, 1});

    /// A payload-zone banner that no longer matches its entry path: the exact shape the reproducer
    /// produced -- built by hand, because a correct encoder never emits a banner that disagrees with
    /// its own entry record.
    ManifestEntry inline_entry;
    inline_entry.path = "a.txt";
    inline_entry.placement = EntryPlacement::Inline;
    inline_entry.inline_bytes = "payload";
    PartManifest good;
    good.ref = f.orphan;
    good.root_namespace_id = f.ns;
    good.entries = {inline_entry};
    good.payload_digest = computePayloadDigest(good);
    String bytes = encodePartManifest(good);
    /// The canonical banner quotes the path. Searching for the former unquoted spelling would fail
    /// before the sweep is called.
    const size_t at = bytes.find("==> \"a.txt\"");
    ASSERT_NE(at, String::npos) << "no banner line to corrupt -- the entry must be Inline, not Blob";
    bytes[at + 5] = 'X';   /// Inside the quoted path, same length, so no other offset shifts.
    OperationForTest poison_op(*f.backend);
    const WriteResult put = (*poison_op).create(f.orphanKey(), sealObject(FormatId::PartManifest, bytes), Retry::once());
    /// `create` over an existing key writes nothing and reports a `Conflict`, so a silently legal body
    /// would make every assertion below pass against the wrong object.
    ASSERT_TRUE(std::holds_alternative<Committed>(put)) << "the poison body was not the one planted";

    const ManifestId legal = writeManifestRaw(
        *f.backend, f.store->layout(), f.ns, ref(5, 0xCD), {blobEntryFor("b", DB::UInt128(2))});
    const String legal_key = f.store->layout().manifestKey(legal);
    /// Both keys have the same epoch/build prefix; fixed-width ordinal `0xCD` sorts after poison
    /// ordinal `0xAB`, so reaching `legal_key` proves that the page walked beyond the poison key.
    ASSERT_LT(f.orphanKey(), legal_key);

    ManifestSweepResult result;
    ASSERT_NO_THROW(result = sweepManifestCursorPageForTest(*f.store, "", /*list_budget*/8, /*delete_budget*/8));

    EXPECT_EQ(result.undecodable, 1u) << "the anomaly must be recorded, not silently swallowed";
    EXPECT_GE(result.skipped, 1u) << "a key the sweep declined to nominate counts as skipped";
    EXPECT_TRUE(f.orphanExists()) << "an undecodable body is retained, never deleted on a guess";
    /// The page reached the end of the keyspace, so the cursor did not stall on the poison key. Assert
    /// `wrapped` rather than a moved `next_cursor`: `InMemoryBackend` leaves `next_cursor` empty when no
    /// keys remain, so a moved-cursor assertion fails after a correct fix, not before it.
    EXPECT_TRUE(result.wrapped);
    /// And the strong form: the object beyond the poison key was still decided this page.
    EXPECT_FALSE((*poison_op).head(legal_key, Retry::once()).has_value())
        << "the sweep stopped at the poison key instead of walking past it";
}

/// WHAT THE PREMISE COSTS, pinned so it is a stated behaviour rather than something a later reader
/// discovers. The pure pre-precommit orphan -- a manifest body staged by a writer that crashed before
/// appending any ref record for it -- lives under a namespace whose ref stream may not exist at all.
/// Such a namespace never enters the fold's universe, so no round ever seals a cursor for it, so no
/// epoch's closing seal is ever consumed for it, so the premise retains its debris INDEFINITELY. That
/// is the safe direction and it is deliberate, but it is not "delay": reclaiming this class needs the
/// sweep's own rework (registers R2/R3, Stage B) -- the writer duty queue that knows what it staged, and
/// the nomination path. The premise ships as the safety floor, not as the reclaim policy.
TEST(CASSweepDeletionPremise, DebrisUnderANamespaceTheFoldNeverWalksIsRetainedIndefinitely)
{
    OrphanFixture f;
    /// No ref stream, no coverage row -- repeated passes change nothing.
    std::vector<String> warnings;
    for (int pass = 0; pass < 3; ++pass)
        EXPECT_EQ(sweepNamespace(*f.store, f.ns, buildPrefix(5), &warnings), 0u) << "pass " << pass;

    EXPECT_TRUE(f.orphanExists());
    EXPECT_EQ(warnings.size(), 3u) << "every pass reports the retention rather than going quiet";
}

/// RETENTION IS VISIBLE ON THE PATH THAT ACTUALLY SWEEPS. `planManifestCursorPage` has no `warnings`
/// out-param -- the background sweep answers to nobody but its phase row -- so the premise's refusals
/// have to leave the process as COUNTERS or not at all. In Stage A that is nearly the whole story of
/// the sweep, because rule (1) is satisfiable only for a closed-and-folded epoch.
///
/// Non-vacuous by construction: three namespaces on ONE page are retained for DIFFERENT reasons, so a
/// counter wired to the wrong class, or one bucket catching everything, changes the answer.
TEST(CASSweepDeletionPremise, DistinctRetainReasonsLandInDistinctCounters)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend);
    const Layout & layout = store->layout();
    const ManifestRef current_epoch_ref{.writer_epoch = kBuildEpoch + 1, .build_sequence = 5, .manifest_ordinal = 0xA2};

    /// Namespace A: an older build passes the `UnconsumedSeal` check and builds the view, which then retains an unowned
    /// build of the cursor's own epoch -> `unconsumed_seal`. The older build is deleted.
    const RootNamespace ns_a{"00/aa@cas@"};
    casAdmitRecoverableEntry(*backend, layout, ns_a);
    writeManifestRaw(*backend, layout, ns_a, ref(5, 0xA1), {blobEntryFor("a", DB::UInt128(1))});
    writeManifestRaw(*backend, layout, ns_a, current_epoch_ref, {blobEntryFor("a2", DB::UInt128(3))});
    seedCursorAt(*backend, layout, ns_a, RefTxnId{kBuildEpoch + 1, 1});

    /// Namespace B: a HELD row whose cursor is above the build's epoch. The hold is decidable without
    /// the view, so the key is refused before it and counts in no class.
    const RootNamespace ns_b{"00/bb@cas@"};
    casAdmitRecoverableEntry(*backend, layout, ns_b);
    writeManifestRaw(*backend, layout, ns_b, ref(5, 0xB1), {blobEntryFor("b", DB::UInt128(2))});
    const RefHold hold{.reason = HoldReason::BodyUndecodable,
                       .offending_position = RefTxnId{kBuildEpoch + 1, 9},
                       .retry_count = 1, .next_retry_round = 4};
    seedCursorAt(*backend, layout, ns_b, RefTxnId{kBuildEpoch + 1, 8}, hold);

    /// Namespace C: passes the `UnconsumedSeal` check, but namespace A spent the page's only view -> `work_budget`.
    const RootNamespace ns_c{"00/cc@cas@"};
    casAdmitRecoverableEntry(*backend, layout, ns_c);
    writeManifestRaw(*backend, layout, ns_c, ref(5, 0xC1), {blobEntryFor("c", DB::UInt128(4))});
    seedCursorAt(*backend, layout, ns_c, RefTxnId{kBuildEpoch + 1, 1});

    setWatermarkMinActive(*backend, layout, kServerRoot, kBuildEpoch + 1, /*min_active_build_sequence*/6);

    GcRoundWorkBudget budget;
    budget.max_sweep_namespaces = 1;
    const ManifestSweepResult result
        = sweepManifestCursorPageForTest(*store, "", /*list_budget*/100, /*delete_budget*/10, &budget);

    EXPECT_EQ(result.deleted, 1u) << "namespace A's older build";
    EXPECT_EQ(result.retained_unconsumed_seal, 1u) << "namespace A's build of the cursor's epoch";
    EXPECT_EQ(result.retained_before_view, 1u) << "namespace B is held";
    EXPECT_EQ(result.retained_work_budget, 1u) << "namespace C got no view";
    EXPECT_EQ(result.retained_hold, 0u);
    EXPECT_EQ(result.retained_no_coverage, 0u);
    EXPECT_EQ(result.retained_tail_removal, 0u);
    EXPECT_EQ(result.skipped, 3u) << "every retention is also an ordinary skip";
    EXPECT_EQ(budget.sweep_namespaces_used, 1u) << "namespace B was refused before it could spend the budget";

    /// The rollup an operator reads. The two classes tie at one each and the tie resolves by enum
    /// order, which is what keeps an unchanged pool reporting an unchanged verdict pass after pass.
    const auto top = result.topRetainReason();
    EXPECT_EQ(top.second, 1u);
    EXPECT_EQ(top.first, SweepRetainClass::UnconsumedSeal);
    EXPECT_EQ(String{sweepRetainClassName(SweepRetainClass::UnconsumedSeal)}, "unconsumed_seal");

    /// A page with no candidates reports nothing: the counters carry the premise's own refusals, not
    /// ordinary skips.
    auto empty_backend = std::make_shared<InMemoryBackend>();
    auto empty_store = openPoolForTest(empty_backend);
    const ManifestSweepResult nothing =
        sweepManifestCursorPageForTest(*empty_store, "", /*list_budget*/100, /*delete_budget*/10);
    EXPECT_EQ(nothing.topRetainReason().first, SweepRetainClass::None);
    EXPECT_EQ(nothing.topRetainReason().second, 0u);
}

/// STAGE B SEAM (registers R2/R3). The premise is the per-manifest SAFETY floor and nothing else: it
/// says when a body may go, never who nominates it or when. The sweep's own rework -- the writer duty
/// queue that reclaims its own live epoch's debris, and the nomination path -- attaches here, and must
/// satisfy this predicate rather than replace it.

/// Uncertainty rule, budget arm. A candidate the page never DECIDED on -- the delete budget ran out
/// before it -- is retained, and the cursor must not step over it: the sweep's cursor is a
/// cleanup-progress hint whose skipped range is not revisited until a full wrap, so advancing past an
/// undecided candidate converts "retained this round" into "unexamined for a whole cycle".
TEST(CASSweepDeletionPremise, AnExhaustedDeleteBudgetRetainsAndDoesNotStepOverTheRest)
{
    OrphanFixture f;
    const ManifestRef second = ref(5, 0xAC);
    const ManifestRef third = ref(5, 0xAD);
    writeManifestRaw(*f.backend, f.store->layout(), f.ns, second, {blobEntryFor("b", DB::UInt128(2))});
    writeManifestRaw(*f.backend, f.store->layout(), f.ns, third, {blobEntryFor("c", DB::UInt128(3))});
    seedCursorAt(*f.backend, f.store->layout(), f.ns, RefTxnId{kBuildEpoch + 1, 1});

    const ManifestSweepResult first = sweepManifestCursorPageForTest(*f.store, "", /*list_budget*/100, /*delete_budget*/1);
    EXPECT_EQ(first.deleted, 1u);
    EXPECT_FALSE(first.wrapped)
        << "the page stopped on an exhausted budget with candidates left, so it did not reach the end";
    ASSERT_FALSE(first.next_cursor.empty());

    /// Resume: the two survivors are still ahead of the cursor, so a budgeted continuation reaches them.
    const ManifestSweepResult second_page =
        sweepManifestCursorPageForTest(*f.store, first.next_cursor, /*list_budget*/100, /*delete_budget*/10);
    EXPECT_EQ(second_page.deleted, 2u)
        << "the cursor must not have stepped over the candidates the exhausted budget left undecided";

    size_t surviving = 0;
    OperationForTest survive_op(*f.backend);
    for (const ManifestRef & r : {f.orphan, second, third})
        if ((*survive_op).head(f.store->layout().manifestKey(ManifestId{f.ns, r}), Retry::once()).has_value())
            ++surviving;
    EXPECT_EQ(surviving, 0u);
}

/// MANDATORY liveness proof: a namespace whose committed-tail recovery walk
/// can never finish within one round's `sweep_recovery_op_budget` must not wedge the cursor page for
/// every subsequent round. Six eligible candidates share ONE namespace whose tail is ~200 unrelated
/// committed transactions above the fold cursor -- far more than the tiny per-round recovery-op budget
/// can traverse -- so `activeManifestKeys` reports `recovery_incomplete` on every attempt, every one of
/// this namespace's candidates is retained (never nominated, never deleted), yet the page still DECIDES
/// them (a retained candidate is a decision) and the cursor advances across pages until the whole
/// keyspace is covered.
TEST(CASSweepDeletionPremise, RecoveryWorkBudgetRetainsAndConvergesWithoutWedgingTheCursor)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"00/aa@cas@"};
    /// `casAdmitEntry` (bare, no `_ckpt`) rather than `casAdmitRecoverableEntry` (which pre-seeds an
    /// EMPTY `_ckpt`, `committed_through = nullopt`): the tail below is built entirely from real
    /// `publishCommittedTransition` calls, whose first call needs `readCkpt` to see NOTHING yet so it
    /// takes the fresh-`_ckpt` `putIfAbsent` path instead of `advanceRecoverableCkptForRawFixture`'s
    /// monotonic-advance-from-existing-value path (which throws on a null `committed_through`).
    casAdmitEntry(*backend, layout, ns);
    setWatermarkMinActive(*backend, layout, kServerRoot, kBuildEpoch, /*min_active_build_sequence*/1000);

    /// Six orphan candidates, all eligible (build_sequence << min_active_build_sequence), none owned by any ref.
    constexpr int kCandidates = 6;
    for (int i = 1; i <= kCandidates; ++i)
        writeManifestRaw(*backend, layout, ns, ref(i, 1),
                         {blobEntryFor("c" + std::to_string(i), DB::UInt128(static_cast<uint64_t>(i)))});

    /// A committed tail of ~200 UNRELATED transactions above the fold cursor. None of these need a
    /// manifest body of their own -- the recovery walk only GETs and decodes the ref-log transactions,
    /// never the bodies they name.
    constexpr int kTailSize = 200;
    for (int i = 0; i < kTailSize; ++i)
        publishCommittedTransition(*backend, layout, ns, "tail" + std::to_string(i), std::nullopt, ref(2000 + i, 1));
    /// A cursor in the next epoch lets the candidates pass the `UnconsumedSeal` check, so the page starts the owner
    /// recovery, which runs out of budget before the cursor is ever resolved.
    seedFoldCursorForTest(*backend, layout, ns, RefTxnId{kBuildEpoch + 1, 1});

    uint64_t total_retained_work_budget = 0;
    uint64_t total_skipped = 0;
    uint64_t total_deleted = 0;
    String cursor;
    bool wrapped = false;
    int pages = 0;
    for (; pages < 10 && !wrapped; ++pages)
    {
        /// A FRESH budget every page, exactly like production's one-instance-per-round contract --
        /// the same namespace's recovery walk re-attempts and re-exhausts every time, by design (a
        /// pathological namespace does not get to starve every OTHER page of budget forever).
        GcRoundWorkBudget budget;
        budget.max_sweep_recovery_ops = 5;   /// far below the ~200-record tail
        const ManifestSweepResult result = sweepManifestCursorPageForTest(*store, cursor, /*list_budget*/3, /*delete_budget*/10, &budget);

        /// LIVENESS: every page decides at least one candidate (a retained one counts) or wraps.
        EXPECT_TRUE(result.skipped > 0 || result.deleted > 0 || result.wrapped)
            << "page " << pages << " decided nothing and did not wrap -- a wedge";
        /// Every namespace this page touches hits the recovery-op-exhausted cause AT LEAST once --
        /// only the FIRST candidate of an errored namespace on a page carries the specific retain-class
        /// counter (the SAME pre-existing convention `retained_no_coverage`/`retained_hold` already
        /// use); every other candidate of that namespace still lands in the generic `skipped` tally.
        EXPECT_GE(result.retained_work_budget, 1u)
            << "page " << pages << " never attributed a candidate to the recovery-budget cause";

        total_retained_work_budget += result.retained_work_budget;
        total_skipped += result.skipped;
        total_deleted += result.deleted;
        wrapped = result.wrapped;
        ASSERT_NE(cursor, result.next_cursor) << "page " << pages << " made no cursor progress";
        cursor = result.next_cursor;
    }

    EXPECT_TRUE(wrapped) << "the whole small keyspace must be fully covered well within 10 pages";
    EXPECT_EQ(total_deleted, 0u) << "the pathological namespace's candidates are never safe to nominate";
    EXPECT_EQ(total_skipped, static_cast<uint64_t>(kCandidates))
        << "every one of the six candidates was decided (skipped), none silently dropped from the page";
    EXPECT_GE(total_retained_work_budget, 1u);
    OperationForTest survive_op(*backend);
    for (int i = 1; i <= kCandidates; ++i)
        EXPECT_TRUE((*survive_op).head(layout.manifestKey(ManifestId{ns, ref(i, 1)}), Retry::once()).has_value())
            << "candidate " << i << " must survive: it was never proven safe to delete";
}

namespace
{

/// A writer that stays ahead of the reader: every GET of a ref log under `log_prefix` first appends the
/// next record of epoch 1, until `max_appends`.
class AppendOnRefLogReadBackend final : public CountingBackend
{
public:
    void arm(Layout layout_, RootNamespace ns_, String log_prefix_, uint64_t next_sequence_, uint64_t max_appends_)
    {
        std::lock_guard lock(append_mutex);
        layout = std::move(layout_);
        ns = std::move(ns_);
        log_prefix = std::move(log_prefix_);
        next_sequence = next_sequence_;
        max_appends = max_appends_;
    }

    void disarm()
    {
        std::lock_guard lock(append_mutex);
        log_prefix.clear();
    }

    uint64_t appends() const
    {
        std::lock_guard lock(append_mutex);
        return appended;
    }

    std::optional<Raw> read(const String & key, TransportAccess & access) override
    {
        /// The append itself reads through this backend; those reads must not append or re-lock.
        static thread_local bool appending = false;
        if (!appending)
        {
            std::lock_guard lock(append_mutex);
            if (!log_prefix.empty() && key.starts_with(log_prefix) && appended < max_appends)
            {
                const uint64_t sequence = next_sequence++;
                appending = true;
                try
                {
                    fixture::writeRefLogRaw(*this, *layout, RefLogTxn{ns.string(), RefTxnId{kBuildEpoch, sequence},
                        publishCommittedOps("live" + std::to_string(sequence), ref(10000 + sequence, 1)), std::nullopt});
                }
                catch (...)
                {
                    appending = false;
                    throw;
                }
                appending = false;
                ++appended;
            }
        }
        return CountingBackend::read(key, access);
    }

private:
    mutable std::mutex append_mutex;
    std::optional<Layout> layout;
    RootNamespace ns{"unset"};
    String log_prefix;
    uint64_t next_sequence = 0;
    uint64_t max_appends = 0;
    uint64_t appended = 0;
};

}

/// The owner replay of a generation 3 chain has no stored end and follows records appended while it runs.
/// The round's recovery budget stops it: the namespace is retained, nothing of it is deleted, and a later
/// round over a quiet writer completes it.
TEST(CASSweepDeletionPremise, OwnerReplayRacingAWriterStopsAtTheRecoveryBudget)
{
    auto backend = std::make_shared<AppendOnRefLogReadBackend>();
    auto store = openPoolForTest(backend);
    const Layout & layout = store->layout();
    const RootNamespace ns{"00/aa@cas@"};
    const ManifestRef orphan = ref(5, 0xAB);
    casAdmitEntry(*backend, layout, ns);
    const NamespaceLifeId life = fixture::fixtureLife(ns);

    /// A tail longer than the read-ahead window, so a hinted GET never runs past the end.
    constexpr uint64_t kInitialTail = 16;
    for (uint64_t sequence = 1; sequence <= kInitialTail; ++sequence)
    {
        std::vector<RefOp> ops = publishCommittedOps("seed" + std::to_string(sequence), ref(1000 + sequence, 1));
        if (sequence == 1)
            ops.insert(ops.begin(), namespaceBirthOp());
        fixture::writeRefLogRaw(*backend, layout, RefLogTxn{ns.string(), RefTxnId{kBuildEpoch, sequence}, ops, std::nullopt});
    }
    {
        OperationForTest op(*backend);
        ASSERT_TRUE(std::holds_alternative<Committed>((*op).create(
            layout.refCkptKey(life), encodeRefCkptAtGeneration(refCkptOf(kBuildEpoch), G_REF_CHAIN), Retry::standard())));
    }
    writeManifestRaw(*backend, layout, ns, orphan, {blobEntryFor("a", DB::UInt128(1))});
    /// Past epoch 1's seal, so the orphan is deletable once the namespace's view is complete.
    seedCursorAt(*backend, layout, ns, RefTxnId{kBuildEpoch + 1, 1});
    setWatermarkMinActive(*backend, layout, kServerRoot, kBuildEpoch, /*min_active_build_sequence*/6);
    const String orphan_key = layout.manifestKey(ManifestId{ns, orphan});
    const auto orphan_exists = [&]
    {
        OperationForTest op(*backend);
        return (*op).head(orphan_key, Retry::once()).has_value();
    };

    /// Far above the budget plus the read-ahead window: reaching it means the walk was not stopped.
    constexpr uint64_t kMaxAppends = 2000;
    constexpr uint64_t kRecoveryOps = 50;
    /// The hinted GETs the reader sends ahead of the record the budget charged.
    constexpr uint64_t kReadAheadSlack = 8;
    backend->arm(layout, ns, layout.namespaceStreamPrefix(life) + "_log/", kInitialTail + 1, kMaxAppends);
    {
        GcRoundWorkBudget budget;
        budget.max_sweep_recovery_ops = kRecoveryOps;
        const ManifestSweepResult result = sweepManifestCursorPageForTest(*store, "", /*list_budget*/100, /*delete_budget*/10, &budget);
        EXPECT_LE(backend->appends(), kRecoveryOps + kReadAheadSlack) << "the owner replay read past the round's recovery budget";
        EXPECT_EQ(result.deleted, 0u);
        EXPECT_EQ(result.retained_work_budget, 1u);
        EXPECT_TRUE(orphan_exists());
    }

    backend->disarm();
    {
        GcRoundWorkBudget budget;
        budget.max_sweep_recovery_ops = kMaxAppends;
        const ManifestSweepResult result = sweepManifestCursorPageForTest(*store, "", /*list_budget*/100, /*delete_budget*/10, &budget);
        EXPECT_EQ(result.retained_work_budget, 0u);
        EXPECT_EQ(result.deleted, 1u);
        EXPECT_FALSE(orphan_exists());
    }
}

/// The per-page NAMESPACE cap. Two otherwise-independently-deletable
/// namespaces share one page; with `max_sweep_namespaces = 1`, only the first namespace this page
/// touches gets a protection view built at all -- the second is retained under the work-budget cause,
/// never given a partial or best-effort view.
TEST(CASSweepDeletionPremise, NamespaceWorkBudgetCapsDistinctViewsPerPage)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend);
    const Layout & layout = store->layout();

    const RootNamespace ns_a{"00/aa@cas@"};
    const RootNamespace ns_b{"00/bb@cas@"};
    const ManifestRef ref_a = ref(5, 0xA1);
    const ManifestRef ref_b = ref(5, 0xB1);
    casAdmitRecoverableEntry(*backend, layout, ns_a);
    casAdmitRecoverableEntry(*backend, layout, ns_b);
    writeManifestRaw(*backend, layout, ns_a, ref_a, {blobEntryFor("a", DB::UInt128(1))});
    writeManifestRaw(*backend, layout, ns_b, ref_b, {blobEntryFor("b", DB::UInt128(2))});
    /// Both namespaces satisfy rule (1) (cursor past the build's own epoch) and have no committed tail
    /// at all (`_ckpt.committed_through` unset), so absent the namespace cap BOTH would delete.
    seedCursorAt(*backend, layout, ns_a, RefTxnId{kBuildEpoch + 1, 1});
    seedCursorAt(*backend, layout, ns_b, RefTxnId{kBuildEpoch + 1, 1});
    setWatermarkMinActive(*backend, layout, kServerRoot, kBuildEpoch, /*min_active_build_sequence*/6);

    GcRoundWorkBudget budget;
    budget.max_sweep_namespaces = 1;

    const ManifestSweepResult result = sweepManifestCursorPageForTest(*store, "", /*list_budget*/100, /*delete_budget*/10, &budget);

    EXPECT_EQ(result.deleted, 1u) << "exactly one namespace's view could be built this page";
    EXPECT_EQ(result.retained_work_budget, 1u)
        << "the other namespace's candidate is retained, never decided from a missing view";
    EXPECT_EQ(budget.sweep_namespaces_used, 1u);

    size_t surviving = 0;
    OperationForTest survive_op(*backend);
    for (const auto & p : std::vector<std::pair<RootNamespace, ManifestRef>>{{ns_a, ref_a}, {ns_b, ref_b}})
        if ((*survive_op).head(layout.manifestKey(ManifestId{p.first, p.second}), Retry::once()).has_value())
            ++surviving;
    EXPECT_EQ(surviving, 1u) << "exactly one candidate remains -- the one whose namespace had no budget left";
}

/// The namespace budget is charged where a view is built. A first namespace whose keys are all refused
/// before the view takes no slot, so the second namespace gets the only view and its orphan is deleted.
TEST(CASSweepDeletionPremise, NamespaceRefusedBeforeTheViewSpendsNoBudget)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolForTest(backend);
    const Layout & layout = store->layout();

    const RootNamespace ns_a{"00/aa@cas@"};
    const RootNamespace ns_b{"00/bb@cas@"};
    casAdmitRecoverableEntry(*backend, layout, ns_a);
    casAdmitRecoverableEntry(*backend, layout, ns_b);
    writeManifestRaw(*backend, layout, ns_a, ref(5, 0xA1), {blobEntryFor("a", DB::UInt128(1))});
    writeManifestRaw(*backend, layout, ns_b, ref(5, 0xB1), {blobEntryFor("b", DB::UInt128(2))});
    /// A's cursor is inside the build's epoch, so the `UnconsumedSeal` check refuses its key before any view.
    seedCursorAt(*backend, layout, ns_a, RefTxnId{kBuildEpoch, 3});
    seedCursorAt(*backend, layout, ns_b, RefTxnId{kBuildEpoch + 1, 1});
    setWatermarkMinActive(*backend, layout, kServerRoot, kBuildEpoch, /*min_active_build_sequence*/6);

    GcRoundWorkBudget budget;
    budget.max_sweep_namespaces = 1;
    const ManifestSweepResult result
        = sweepManifestCursorPageForTest(*store, "", /*list_budget*/100, /*delete_budget*/10, &budget);

    EXPECT_EQ(result.retained_before_view, 1u);
    EXPECT_EQ(result.retained_work_budget, 0u);
    EXPECT_EQ(result.deleted, 1u) << "namespace B got the page's only view";
    EXPECT_EQ(budget.sweep_namespaces_used, 1u);
    OperationForTest op(*backend);
    EXPECT_TRUE((*op).head(layout.manifestKey(ManifestId{ns_a, ref(5, 0xA1)}), Retry::once()).has_value());
    EXPECT_FALSE((*op).head(layout.manifestKey(ManifestId{ns_b, ref(5, 0xB1)}), Retry::once()).has_value());
}

/// An uncatalogued namespace has no premise and no view, and is charged the namespace budget at its first
/// key, as before: ahead of a catalogued namespace it takes the slot, and behind one it finds none.
TEST(CASSweepDeletionPremise, UncataloguedNamespaceIsChargedTheBudgetAtItsFirstKey)
{
    const RootNamespace catalogued{"00/bb@cas@"};
    const auto run = [&](const RootNamespace & uncatalogued)
    {
        auto backend = std::make_shared<InMemoryBackend>();
        auto store = openPoolForTest(backend);
        const Layout & layout = store->layout();
        casAdmitRecoverableEntry(*backend, layout, catalogued);
        writeManifestRaw(*backend, layout, catalogued, ref(5, 0xB1), {blobEntryFor("b", DB::UInt128(2))});
        seedCursorAt(*backend, layout, catalogued, RefTxnId{kBuildEpoch + 1, 1});
        writeManifestRaw(*backend, layout, uncatalogued, ref(5, 0xC1), {blobEntryFor("c", DB::UInt128(3))});
        setWatermarkMinActive(*backend, layout, kServerRoot, kBuildEpoch, /*min_active_build_sequence*/6);

        GcRoundWorkBudget budget;
        budget.max_sweep_namespaces = 1;
        const ManifestSweepResult result
            = sweepManifestCursorPageForTest(*store, "", /*list_budget*/100, /*delete_budget*/10, &budget);
        EXPECT_EQ(budget.sweep_namespaces_used, 1u);
        EXPECT_EQ(result.retained_before_view, 0u);
        EXPECT_EQ(result.retained_work_budget, 1u);
        EXPECT_EQ(result.deleted, 1u);
        OperationForTest op(*backend);
        return std::pair{
            (*op).head(layout.manifestKey(ManifestId{uncatalogued, ref(5, 0xC1)}), Retry::once()).has_value(),
            (*op).head(layout.manifestKey(ManifestId{catalogued, ref(5, 0xB1)}), Retry::once()).has_value()};
    };

    const auto [first_uncatalogued_kept, first_catalogued_kept] = run(RootNamespace{"00/aa@cas@"});
    EXPECT_FALSE(first_uncatalogued_kept) << "the uncatalogued namespace listed first takes the slot and is decided";
    EXPECT_TRUE(first_catalogued_kept) << "the catalogued namespace finds the budget spent";

    const auto [second_uncatalogued_kept, second_catalogued_kept] = run(RootNamespace{"00/cc@cas@"});
    EXPECT_TRUE(second_uncatalogued_kept) << "the uncatalogued namespace listed after the budget is spent is retained";
    EXPECT_FALSE(second_catalogued_kept);
}

namespace
{

/// Runs `on_read` once, before the first read of a key containing `read_substring`, and `on_remove` once, before
/// the remove of `remove_key`. A hook that throws replaces that request's answer.
class SweepFaultBackend final : public InMemoryBackend
{
public:
    String read_substring;
    std::function<void()> on_read;
    String remove_key;
    std::function<void()> on_remove;

    std::optional<Raw> read(const String & key, TransportAccess & access) override
    {
        if (on_read && key.find(read_substring) != String::npos)
            std::exchange(on_read, {})();
        return InMemoryBackend::read(key, access);
    }

    RawRemoval remove(const String & key, const String & expected_value, TransportAccess & access) override
    {
        if (on_remove && key == remove_key)
            std::exchange(on_remove, {})();
        return InMemoryBackend::remove(key, expected_value, access);
    }
};

/// `OrphanFixture` with three eligible, unowned manifests in build 5 and a cursor past their epoch's seal, so a live
/// sweep deletes all three.
struct KilledSweepFixture
{
    std::shared_ptr<SweepFaultBackend> backend = std::make_shared<SweepFaultBackend>();
    PoolPtr store;
    RootNamespace ns{"00/aa@cas@"};
    std::vector<String> orphan_keys;

    KilledSweepFixture()
    {
        store = openPoolForTest(backend);
        casAdmitRecoverableEntry(*backend, store->layout(), ns);
        for (const uint64_t ordinal : {0xABu, 0xACu, 0xADu})
        {
            const ManifestRef orphan = ref(5, ordinal);
            writeManifestRaw(*backend, store->layout(), ns, orphan, {blobEntryFor("a", DB::UInt128(ordinal))});
            orphan_keys.push_back(store->layout().manifestKey(ManifestId{ns, orphan}));
        }
        std::sort(orphan_keys.begin(), orphan_keys.end());
        setWatermarkMinActive(*backend, store->layout(), kServerRoot, kBuildEpoch, /*min_active_build_sequence*/6);
        seedCursorAt(*backend, store->layout(), ns, RefTxnId{kBuildEpoch + 1, 1});
    }

    bool exists(const String & key) const
    {
        OperationForTest op(*backend);
        return (*op).head(key, Retry::once()).has_value();
    }
};

struct SweepRun
{
    int code = 0;
    uint64_t deleted = 0;
    std::vector<String> warnings;
};

/// The decommission drain's call, on a thread of a query; `arm` runs on that thread first.
SweepRun sweepOnQueryThread(KilledSweepFixture & f, const std::function<void(CasKillableQuery &)> & arm)
{
    SweepRun out;
    std::thread caller([&]
    {
        std::optional<DB::ThreadStatus> thread_status;
        thread_status.emplace();
        CasKillableQuery query(getContext().context);
        arm(query);
        try
        {
            out.deleted = sweepNamespace(*f.store, f.ns, buildPrefix(5), &out.warnings);
        }
        catch (const DB::Exception & e)
        {
            out.code = e.code();
        }
    });
    caller.join();
    return out;
}

}

/// A killed query's sweep stops at the next key with the query's own error, also inside one build prefix: no key of
/// the prefix is deleted after the kill.
TEST(CASSweepDeletionPremise, KilledQueryEndsTheSweepAtTheNextKey)
{
    KilledSweepFixture f;
    const SweepRun run = sweepOnQueryThread(f, [](CasKillableQuery & query) { query.kill(); });

    EXPECT_EQ(run.code, DB::ErrorCodes::QUERY_WAS_CANCELLED);
    for (const String & key : f.orphan_keys)
        EXPECT_TRUE(f.exists(key)) << key;

    const SweepRun live = sweepOnQueryThread(f, [](CasKillableQuery &) {});
    EXPECT_EQ(live.code, 0);
    EXPECT_EQ(live.deleted, f.orphan_keys.size()) << "positive control: a live sweep deletes every key";
}

/// A query killed while the first key's delete is in flight: that delete lands, and the sweep ends at the next key
/// with the query's error, so the other keys of the prefix stay.
TEST(CASSweepDeletionPremise, KilledQueryEndsTheSweepAtTheKeyAfterTheKill)
{
    KilledSweepFixture f;
    const SweepRun run = sweepOnQueryThread(f, [&](CasKillableQuery & query)
    {
        f.backend->remove_key = f.orphan_keys.front();
        f.backend->on_remove = [&query] { query.kill(); };
    });

    EXPECT_EQ(run.code, DB::ErrorCodes::QUERY_WAS_CANCELLED);
    EXPECT_FALSE(f.exists(f.orphan_keys.front())) << "the delete in flight at the kill";
    for (size_t i = 1; i < f.orphan_keys.size(); ++i)
        EXPECT_TRUE(f.exists(f.orphan_keys[i])) << "a key after the kill was deleted: " << f.orphan_keys[i];
}

/// A delete of the last key that fails after the kill ends the sweep with that failure, not with a warning.
TEST(CASSweepDeletionPremise, KilledQuerysFailedDeleteOfTheLastKeyPropagates)
{
    KilledSweepFixture f;
    const SweepRun run = sweepOnQueryThread(f, [&](CasKillableQuery & query)
    {
        f.backend->remove_key = f.orphan_keys.back();
        f.backend->on_remove = [&query]
        {
            query.kill();
            throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "injected delete failure");
        };
    });

    EXPECT_EQ(run.code, DB::ErrorCodes::NETWORK_ERROR);
    EXPECT_TRUE(f.exists(f.orphan_keys.back()));
    for (size_t i = 0; i + 1 < f.orphan_keys.size(); ++i)
        EXPECT_FALSE(f.exists(f.orphan_keys[i])) << "the keys before the kill were deleted: " << f.orphan_keys[i];
    EXPECT_TRUE(run.warnings.empty()) << fmt::format("{}", fmt::join(run.warnings, "; "));
}

/// A protection-view read that fails after the kill ends the sweep with that failure, not with a skipped namespace.
TEST(CASSweepDeletionPremise, KilledQuerysFailedProtectionReadPropagates)
{
    KilledSweepFixture f;
    const SweepRun run = sweepOnQueryThread(f, [&](CasKillableQuery & query)
    {
        f.backend->read_substring = "_ckpt";
        f.backend->on_read = [&query]
        {
            query.kill();
            throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "injected checkpoint read failure");
        };
    });

    EXPECT_EQ(run.code, DB::ErrorCodes::NETWORK_ERROR);
    for (const String & key : f.orphan_keys)
        EXPECT_TRUE(f.exists(key)) << key;
    EXPECT_TRUE(run.warnings.empty()) << fmt::format("{}", fmt::join(run.warnings, "; "));
}
