#include <gtest/gtest.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasGcStateFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasBlobInDegree.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcPhaseNames.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcStatistics.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include "cas_test_helpers.h"

#include <Common/ProfileEvents.h>

namespace ProfileEvents
{
    extern const Event CASGCUnmatchedRemoveDeltas;
}

namespace DB::ErrorCodes
{
extern const int CORRUPTED_DATA;
}

using namespace DB::Cas;
using namespace DB::Cas::tests;

namespace
{
/// Blob sizes of the candidate manifest's entries are `kBlobSizeBase + entry index`.
constexpr uint64_t kBlobSizeBase = 4000;

constexpr uint64_t kCandidateEpoch = 1;
constexpr uint64_t kCandidateBuild = 5;
const UInt128 kGcId = hexToU128("000000000000000000000000000000d8");

ManifestRef candidateRef()
{
    return ManifestRef{.writer_epoch = kCandidateEpoch, .build_sequence = kCandidateBuild, .manifest_ordinal = 1};
}

bool manifestExists(Backend & backend, const Layout & layout, const ManifestId & id)
{
    DB::Cas::tests::OperationForTest op(backend);
    return (*op).head(layout.manifestKey(id), Retry::standard()).has_value();
}

bool activeSourceExists(CasOperation & op, const Layout & layout, const UInt128 & source_id)
{
    const auto state_got = op.read(layout.gcStateKey(), Retry::standard());
    if (!state_got)
        return false;
    const GcState state = decodeGcState(state_got->bytes);
    const auto seal_got = op.read(layout.foldSealKey(state.snap_generation, state.snap_attempt), Retry::standard());
    if (!seal_got)
        return false;
    const CasFoldSeal seal = decodeFoldSeal(seal_got->bytes);
    for (const RunRef & run : seal.blob_target_runs)
    {
        SourceEdgeRunView view = openSourceEdgeRun(op, run.key);
        SourceEdgeRecord rec;
        while (view.next(rec))
            if (rec.marker == RunMarker::Edge && rec.source_id == source_id)
                return true;
        view.verifyAgainst(run.checksum);
    }
    return false;
}

size_t condemnedCount(CasOperation & op, const Layout & layout)
{
    size_t count = 0;
    const GcState state = decodeGcState(op.read(layout.gcStateKey(), Retry::standard())->bytes);
    const CasFoldSeal seal = decodeFoldSeal(
        op.read(layout.foldSealKey(state.snap_generation, state.snap_attempt), Retry::standard())->bytes);
    for (const RunRef & run : seal.blob_target_runs)
    {
        SourceEdgeRunView view = openSourceEdgeRun(op, run.key);
        SourceEdgeRecord rec;
        while (view.next(rec))
            count += rec.marker == RunMarker::Condemned;
        view.verifyAgainst(run.checksum);
    }
    return count;
}

class NominationBackend : public CountingBackend
{
public:
    /// The sweep's exact-token delete reaches the store through the keyed removal, so the fault is
    /// armed there. It runs before the base call takes the backend's lock, so probing this same
    /// backend from inside it is safe.
    RawRemoval remove(const String & key, const String & expected_value, TransportAccess & access) override
    {
        if (key == watched_manifest_key)
        {
            CasRequests probe_requests = openRequestsForTest(*this);
            CasOperation probe = probe_requests.admit();
            source_absent_when_delete_started = !activeSourceExists(probe, layout, watched_source_id);
            if (replace_manifest_before_delete)
            {
                const auto got = InMemoryBackend::read(key, access);
                if (got)
                    static_cast<void>(InMemoryBackend::write(key, got->bytes, got->value, access));
            }
        }
        return CountingBackend::remove(key, expected_value, access);
    }

    Layout layout{"p"};
    String watched_manifest_key;
    UInt128 watched_source_id{};
    bool source_absent_when_delete_started = false;
    bool replace_manifest_before_delete = false;
};

struct ReadyFixture
{
    std::shared_ptr<NominationBackend> backend;
    PoolPtr store;
    std::unique_ptr<Gc> gc;
    RootNamespace ns{"test/aa@cas@"};
    ManifestId candidate{ns, candidateRef()};
    std::vector<BlobRef> blobs;
};

ReadyFixture makeReadyFixture()
{
    ReadyFixture f;
    f.backend = std::make_shared<NominationBackend>();
    PoolConfig config;
    config.pool_prefix = "p";
    config.server_root_id = "gc-runner";
    config.manifest_sweep_list_budget_keys = 100;
    config.manifest_sweep_delete_budget_keys = 100;
    config.orphan_manifest_sweep_interval_sec = 0;
    config.gc_fold_max_defer_rounds = 0;
    f.store = Pool::open(f.backend, config);
    f.backend->layout = f.store->layout();
    f.gc = std::make_unique<Gc>(f.store, kGcId);

    /// Establish a real catalog life and fold its cursor across epoch 1 before introducing the orphan.
    publishAt(*f.backend, f.store->layout(), f.ns, RefTxnId{1, 1}, "live-a", /*build_sequence=*/7,
              UInt128(0x7001), /*birth=*/true);
    EXPECT_TRUE(runRegularRoundReclaiming(*f.gc).acquired_lease);
    writeSealAt(*f.backend, f.store->layout(), f.ns, RefTxnId{1, 2});
    publishAt(*f.backend, f.store->layout(), f.ns, RefTxnId{2, 1}, "live-b", /*build_sequence=*/7,
              UInt128(0x7002), /*birth=*/false, /*prev_epoch_seal=*/RefTxnId{1, 2});
    /// Raw log helpers intentionally do not manufacture lifecycle authority. This fixture's durable
    /// frontier includes the predecessor seal and the epoch-2 start, so nomination is exercised rather
    /// than being (correctly) skipped for a missing `_ckpt`.
    writeRecoverableCkptForRawFixture(*f.backend, f.store->layout(), f.ns, RefCkpt{
        .life_epoch = 1,
        .committed_through = RefTxnId{2, 1},
        .checkpoint_snapshot_id = std::nullopt,
        .last_epoch_seal = RefTxnId{1, 2},
    });
    EXPECT_TRUE(runRegularRoundReclaiming(*f.gc).acquired_lease);
    setWatermarkMinActive(*f.backend, f.store->layout(), "test", kCandidateEpoch, /*min_active_build_sequence=*/6);

    std::vector<ManifestEntry> entries;
    std::vector<BlobDelta> seeded_edges;
    for (uint64_t i = 0; i < 6; ++i)
    {
        const UInt128 digest = UInt128(0x8000 + i);
        const BlobRef blob = legacyMetaTestRef(digest);
        f.blobs.push_back(blob);
        writeBlobBody(*f.backend, f.store->layout(), digest);
        const String path = "blob-" + std::to_string(i);
        entries.push_back(blobEntryFor(path, digest, kBlobSizeBase + i));
        seeded_edges.push_back(BlobDelta{
            .ref = blob,
            .source_id = sourceEdgeId(f.candidate, path),
            .remove = false,
            .size = kBlobSizeBase + i});
        if (i < 4)
            seeded_edges.push_back(BlobDelta{
                .ref = blob,
                .source_id = UInt128(0x9000 + i),
                .remove = false,
                .size = kBlobSizeBase + i});
    }
    writeManifestRaw(*f.backend, f.store->layout(), f.ns, f.candidate.ref, entries);

    /// Seed the exact S42 precondition: the candidate manifest's `+1` edges are already in the adopted
    /// run, yet the recovered owner view does not name the body. Four blobs also have another source.
    CasOperation seed_op = f.store->openRequests().admit();
    const auto state_got = seed_op.read(f.store->layout().gcStateKey(), Retry::standard());
    GcState state = decodeGcState(requireValue(state_got, "gc/state").bytes);
    const auto parent_got = seed_op.read(
        f.store->layout().foldSealKey(state.snap_generation, state.snap_attempt), Retry::standard());
    CasFoldSeal seal = decodeFoldSeal(requireValue(parent_got, "fold seal of the adopted generation").bytes);
    const uint64_t new_generation = state.snap_generation + 1;
    const uint64_t new_attempt = state.snap_attempt + 1000;
    std::vector<RunRef> runs;
    RetiredMergeResult retired;
    runs.push_back(foldDeltasIntoGeneration(
        seed_op, f.store->layout(), seal.blob_target_runs, foldParent(state.round), new_generation, new_attempt, /*shard=*/0,
        std::move(seeded_edges),
        {.current_round = state.round, .condemn_round = state.round + 1, .out_retired = &retired}));
    /// The seeded edges belong to the sums too: 6 blobs, 10 references, every size `kBlobSizeBase + i`.
    if (isBlobSumsKnown(seal.payload_sums))
    {
        uint64_t distinct_bytes = 0;
        uint64_t reference_bytes = 0;
        for (uint64_t i = 0; i < 6; ++i)
        {
            distinct_bytes += kBlobSizeBase + i;
            reference_bytes += (kBlobSizeBase + i) * (i < 4 ? 2 : 1);
        }
        *seal.payload_sums.blobs_referenced += 6;
        *seal.payload_sums.blob_references += 10;
        *seal.payload_sums.blobs_referenced_payload_bytes += distinct_bytes;
        *seal.payload_sums.blob_references_payload_bytes += reference_bytes;
    }
    seal.parent_generation = state.snap_generation;
    seal.generation = new_generation;
    seal.blob_target_runs = std::move(runs);
    seal.condemned_summary[0] = CondemnedSummary{};
    putDeterministicArtifact(
        seed_op, f.store->layout().foldSealKey(new_generation, new_attempt), encodeFoldSeal(seal));
    state.snap_generation = new_generation;
    state.snap_attempt = new_attempt;
    seed_op.replace(f.store->layout().gcStateKey(), encodeGcState(state), state_got->etag, Retry::standard());

    f.backend->watched_manifest_key = f.store->layout().manifestKey(f.candidate);
    f.backend->watched_source_id = sourceEdgeId(f.candidate, "blob-0");
    return f;
}

}

/// S42: sweeping an aborted precommit must retire that manifest's exact source edges before deleting
/// the body. Other sources stay intact, and only the two uniquely-owned blobs enter retirement.
TEST(CASOrphanNomination, RetiresExactManifestSourcesBeforeDelete)
{
    ReadyFixture f = makeReadyFixture();

    /// Proves the orphan-sourced retirement accounting-neutral on the real end-to-end path, not only on the
    /// synthetic `foldDeltasIntoGeneration` call `SourceRetirementIsAccountingNeutral` drives below.
    const uint64_t unmatched_before = ProfileEvents::global_counters[ProfileEvents::CASGCUnmatchedRemoveDeltas];

    ASSERT_TRUE(runRegularRoundReclaiming(*f.gc).acquired_lease);

    EXPECT_FALSE(manifestExists(*f.backend, f.store->layout(), f.candidate));
    EXPECT_TRUE(f.backend->source_absent_when_delete_started)
        << "the adopted in-degree run must retire the manifest source before exact deletion begins";
    CasOperation op = f.store->openRequests().admit();
    for (size_t i = 0; i < f.blobs.size(); ++i)
    {
        EXPECT_FALSE(activeSourceExists(
            op, f.store->layout(), sourceEdgeId(f.candidate, "blob-" + std::to_string(i))));
        EXPECT_EQ(inDegreeInRuns(*f.backend, runsForShard(*f.backend, f.store->layout(), 0), f.blobs[i]),
                  i < 4 ? 1 : 0);
    }
    EXPECT_EQ(condemnedCount(op, f.store->layout()), 2u);

    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASGCUnmatchedRemoveDeltas] - unmatched_before, 0u)
        << "the orphan source retirements are exact removes against a present edge, never an unmatched one";
}

/// The sweep retires edges the adopted run holds: the manifest figures of the pool cannot be kept exact across that,
/// the blob figures can.
TEST(CASGCPoolStatistics, MatchedRetirementMakesManifestFiguresNull)
{
    ReadyFixture f = makeReadyFixture();
    const auto adopted_sums = [&]
    {
        CasOperation op = f.store->openRequests().admit();
        const GcState state = decodeGcState(op.read(f.store->layout().gcStateKey(), Retry::standard())->bytes);
        return decodeFoldSeal(op.read(f.store->layout().foldSealKey(state.snap_generation, state.snap_attempt), Retry::standard())->bytes)
            .payload_sums;
    };
    const PoolPayloadSums seeded = adopted_sums();
    ASSERT_TRUE(isBlobSumsKnown(seeded)) << "the earlier rounds of the fixture keep the figures known";

    std::map<String, std::map<String, UInt64>> rows;
    f.gc->setPhaseSink([&](const GcPhaseRecord & record) { rows[record.phase] = record.metrics; });
    ScopedLogCapture capture("CasGc", "warning");
    ASSERT_TRUE(runRegularRoundReclaiming(*f.gc).acquired_lease);

    const PoolPayloadSums sums = adopted_sums();
    /// All six sources go; blobs 4 and 5 had no other source and leave the pool.
    uint64_t retired_reference_bytes = 0;
    for (uint64_t i = 0; i < 6; ++i)
        retired_reference_bytes += kBlobSizeBase + i;
    const uint64_t left_pool_bytes = (kBlobSizeBase + 4) + (kBlobSizeBase + 5);
    EXPECT_EQ(sums.blobs_referenced, *seeded.blobs_referenced - 2);
    EXPECT_EQ(sums.blob_references, *seeded.blob_references - 6);
    EXPECT_EQ(sums.blobs_referenced_payload_bytes, *seeded.blobs_referenced_payload_bytes - left_pool_bytes);
    EXPECT_EQ(sums.blob_references_payload_bytes, *seeded.blob_references_payload_bytes - retired_reference_bytes);
    EXPECT_EQ(sums.manifests_owned, std::nullopt);
    EXPECT_EQ(sums.manifests_owned_stored_bytes, std::nullopt);
    EXPECT_EQ(sums.inline_files, std::nullopt);
    EXPECT_EQ(sums.inline_payload_bytes, std::nullopt);
    EXPECT_EQ(rows.at(String(gcPhaseName(GcPhase::ReduceBlobReferences))).at(GcKey::retirements_matched), 6u);
    EXPECT_EQ(rows.at(String(gcPhaseName(GcPhase::WritePoolStatistics))).at(GcKey::is_manifest_sums_known), 0u);
    EXPECT_EQ(rows.at(String(gcPhaseName(GcPhase::WritePoolStatistics))).at(GcKey::is_blob_sums_known), 1u);
    EXPECT_EQ(capture.count("`matched_retirement`"), 1u) << capture.captured();
}

TEST(CASOrphanNomination, RetirementCarriesTheBlobSizeOfItsEntry)
{
    ReadyFixture f = makeReadyFixture();
    const ManifestSweepResult result = planManifestCursorPage(
        *f.store, "", /*list_budget=*/100, /*nomination_budget=*/100, /*catalog_recovery_authoritative=*/true, nullptr);

    ASSERT_EQ(result.nominations.size(), 1u);
    const auto & retirements = result.nominations[0].source_retirements;
    ASSERT_EQ(retirements.size(), 6u);
    for (size_t i = 0; i < retirements.size(); ++i)
        EXPECT_EQ(retirements[i].size, kBlobSizeBase + i) << i;
}

/// A page reads the body of a candidate only. Five live manifests share the namespace with the one
/// orphan candidate; they are active under the floor, are retained from their keys alone, and cost no
/// GET. The candidate costs exactly one.
TEST(CASOrphanNomination, OnlyCandidatesCostABodyRead)
{
    ReadyFixture f = makeReadyFixture();
    const Layout & layout = f.store->layout();
    std::vector<String> live_keys;
    for (uint32_t ordinal = 1; ordinal <= 5; ++ordinal)
    {
        const ManifestRef live{.writer_epoch = kCandidateEpoch, .build_sequence = 7, .manifest_ordinal = ordinal};
        writeManifestRaw(*f.backend, layout, f.ns, live, {blobEntryFor("live", DB::UInt128(0xA000 + ordinal))});
        live_keys.push_back(layout.manifestKey(ManifestId{f.ns, live}));
    }
    f.backend->resetCounts();

    const ManifestSweepResult result = planManifestCursorPage(
        *f.store, "", /*list_budget=*/100, /*nomination_budget=*/100, /*catalog_recovery_authoritative=*/true, nullptr);

    ASSERT_EQ(result.nominations.size(), 1u);
    EXPECT_EQ(f.backend->getCount(layout.manifestKey(f.candidate)), 1u);
    for (const String & key : live_keys)
        EXPECT_EQ(f.backend->getCount(key), 0u) << key;
}

/// A nomination must exact-GET and decode the manifest before it can derive any source-edge identity.
/// An undecodable body is retained and surfaced without aborting the rest of the round.
TEST(CASOrphanNomination, CorruptManifestIsRetainedAndSurfaced)
{
    ReadyFixture f = makeReadyFixture();
    DB::Cas::tests::OperationForTest op(f.backend);
    const auto got = (*op).read(f.backend->watched_manifest_key, Retry::standard());
    ASSERT_TRUE(got.has_value());
    (*op).replace(f.backend->watched_manifest_key, "not a sealed manifest", got->etag, Retry::standard());

    std::optional<GcPhaseRecord> orphan_sweep;
    f.gc->setPhaseSink([&](const GcPhaseRecord & rec) { if (rec.phase == gcPhaseName(GcPhase::DeleteOrphanManifests)) orphan_sweep = rec; });

    RoundReport report;
    ASSERT_NO_THROW(report = runRegularRoundReclaiming(*f.gc));
    EXPECT_TRUE(report.acquired_lease);
    ASSERT_TRUE(orphan_sweep.has_value());
    EXPECT_EQ(orphan_sweep->metrics.at(GcKey::manifests_undecodable), 1u);
    {
        DB::Cas::tests::OperationForTest head_op(f.backend);
        EXPECT_TRUE((*head_op).head(f.backend->watched_manifest_key, Retry::standard()).has_value());
    }
}

/// Manifest identities are immutable. A changed token at the same key is illegal ABA, not an ordinary
/// exact-delete race that may be silently treated as spared.
TEST(CASOrphanNomination, TokenAbaIsRetainedAndSurfaced)
{
    ReadyFixture f = makeReadyFixture();
    f.backend->replace_manifest_before_delete = true;

    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { runRegularRoundReclaiming(*f.gc); });
    {
        DB::Cas::tests::OperationForTest head_op(f.backend);
        EXPECT_TRUE((*head_op).head(f.backend->watched_manifest_key, Retry::standard()).has_value());
    }
}

/// Nomination PLANNING itself is gated on `!suppress_destructive`
/// (`Gc::fold`'s orphan_sweep call site), not merely its eventual delete -- a suppressed pass must
/// never even LIST candidates. The suppressed universe is selected explicitly, because that is the
/// subject: a round on the production default would open the gate and sweep.
TEST(CASOrphanNomination, SuppressedRoundNominatesNothing)
{
    ReadyFixture f = makeReadyFixture();

    std::optional<GcPhaseRecord> orphan_sweep;
    f.gc->setPhaseSink([&](const GcPhaseRecord & rec) { if (rec.phase == gcPhaseName(GcPhase::DeleteOrphanManifests)) orphan_sweep = rec; });

    const RoundReport round = f.gc->runRegularRound({}, /*allow_steal*/true, UniversePolicy::StageA_Suppressed);
    ASSERT_TRUE(round.acquired_lease);

    ASSERT_TRUE(orphan_sweep.has_value());
    EXPECT_TRUE(round.deletion_suppressed);
    EXPECT_EQ(orphan_sweep->metrics.at(GcKey::is_deletion_suppressed), 1u) << "the sweep phase must report the suppression";
    EXPECT_EQ(orphan_sweep->metrics.at(GcKey::manifest_keys_listed), 0u)
        << "planning is gated on !suppress_destructive; a suppressed pass must not even LIST candidates";
    EXPECT_EQ(orphan_sweep->metrics.at(GcKey::orphan_manifests_deleted), 0u);
    EXPECT_TRUE(manifestExists(*f.backend, f.store->layout(), f.candidate))
        << "the orphan body must survive a suppressed round";
}

/// The retirement input is deliberately outside both ref-transaction accounting mechanisms: a
/// matching edge disappears, an already-absent one stays an idempotent no-op, and neither can alter the apply ledger.
TEST(CASOrphanNomination, SourceRetirementIsAccountingNeutral)
{
    InMemoryBackend backend;
    CasRequests requests = openRequestsForTest(backend);
    CasOperation op = requests.admit();
    const Layout layout{"p"};
    const BlobRef blob = legacyMetaTestRef(UInt128(0xA001));
    const UInt128 source = UInt128(0xA002);
    std::vector<RunRef> parent_runs;
    parent_runs.push_back(foldDeltasIntoGeneration(
        op, layout, {}, foldParent(0), /*new_generation=*/1, /*attempt=*/1, /*shard=*/0,
        {BlobDelta{.ref = blob, .source_id = source, .remove = false}}));

    std::vector<RunRef> next_runs;
    RetiredMergeResult retired;
    std::vector<uint8_t> applied{0x5A};
    next_runs.push_back(foldDeltasIntoGeneration(
        op, layout, parent_runs, foldParent(0), /*new_generation=*/2, /*attempt=*/2, /*shard=*/0, {},
        ShardFoldOptions{
            .current_round = 1,
            .condemn_round = 1,
            .out_retired = &retired,
            .out_applied_by_txn_ordinal = &applied,
            .source_retirements = {BlobSourceRetirement{.ref = blob, .source_id = source},
                                   BlobSourceRetirement{.ref = blob, .source_id = UInt128(0xA003)}}}));

    EXPECT_EQ(inDegreeInRuns(backend, next_runs, blob), 0);
    EXPECT_EQ(retired.unmatched_removes, 0u);
    EXPECT_EQ(applied, (std::vector<uint8_t>{0x5A}));
}
