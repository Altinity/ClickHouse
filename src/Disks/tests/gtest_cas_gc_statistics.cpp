#include <gtest/gtest.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcStatistics.h>
#include <limits>
#include <vector>

using namespace DB::Cas;

namespace
{
using Input = FoldStatsShardInput;

FoldStatsHead sampleHead()
{
    FoldStatsHead head;
    head.generation = 9;
    head.attempt = 4;
    head.seal_checksum = UInt128{0xC0FFEE};
    head.round = 31;
    head.written_at_ms = 1'700'000'000'000;
    head.gc_id = UInt128{7};
    head.server_root_id = "srv1";
    head.namespaces_live = 3;
    return head;
}

Input reduced(uint64_t blobs, uint64_t references)
{
    return Input{.source = Input::Source::Reduced, .blobs_referenced = blobs, .blob_references = references};
}

Input carried()
{
    return Input{.source = Input::Source::Carried};
}

Input noRun()
{
    return Input{.source = Input::Source::NoRun};
}

FoldStats parentWith(std::vector<FoldStatsShard> shards)
{
    FoldStats parent;
    parent.head = sampleHead();
    parent.shards = std::move(shards);
    parent.is_complete = true;
    return parent;
}
}

TEST(CASGcStatistics, IsBoundToNeedsGenerationAttemptAndChecksum)
{
    const FoldStatsHead head = sampleHead();
    EXPECT_TRUE(isBoundTo(head, 9, 4, UInt128{0xC0FFEE}));
    EXPECT_FALSE(isBoundTo(head, 10, 4, UInt128{0xC0FFEE})) << "wrong generation";
    EXPECT_FALSE(isBoundTo(head, 9, 5, UInt128{0xC0FFEE})) << "wrong attempt";
    EXPECT_FALSE(isBoundTo(head, 9, 4, UInt128{0xC0FFEF})) << "wrong seal checksum";
    EXPECT_FALSE(isBoundTo(head, 10, 5, UInt128{0xC0FFEF}));
}

TEST(CASGcStatistics, ReducedShardsTakeTheNewCountsAndSetTheTotals)
{
    const std::vector<Input> shards{reduced(10, 25), reduced(4, 6)};
    const FoldStats next = continueFrom(nullptr, sampleHead(), shards);

    EXPECT_TRUE(next.is_complete);
    ASSERT_EQ(next.shards.size(), 2u);
    EXPECT_EQ(next.shards[0], (FoldStatsShard{0, 10, 25}));
    EXPECT_EQ(next.shards[1], (FoldStatsShard{1, 4, 6}));
    EXPECT_EQ(next.head.blobs_referenced, 14u);
    EXPECT_EQ(next.head.blob_references, 31u);
}

TEST(CASGcStatistics, CarriedShardKeepsTheParentsLine)
{
    const FoldStats parent = parentWith({{0, 100, 250}, {1, 7, 9}});
    const std::vector<Input> shards{carried(), reduced(4, 6)};
    const FoldStats next = continueFrom(&parent, sampleHead(), shards);

    ASSERT_EQ(next.shards.size(), 2u);
    EXPECT_EQ(next.shards[0], (FoldStatsShard{0, 100, 250}));
    EXPECT_EQ(next.shards[1], (FoldStatsShard{1, 4, 6}));
    EXPECT_EQ(next.head.blobs_referenced, 104u);
    EXPECT_EQ(next.head.blob_references, 256u);
}

TEST(CASGcStatistics, UnknownShardHidesTheTotalsButNotTheOtherShards)
{
    /// No parent: the carried shard has no line to keep.
    {
        const std::vector<Input> shards{carried(), reduced(4, 6)};
        const FoldStats next = continueFrom(nullptr, sampleHead(), shards);
        ASSERT_EQ(next.shards.size(), 2u);
        EXPECT_EQ(next.shards[0], (FoldStatsShard{0, std::nullopt, std::nullopt}));
        EXPECT_EQ(next.shards[1], (FoldStatsShard{1, 4, 6}));
        EXPECT_FALSE(next.head.blobs_referenced.has_value());
        EXPECT_FALSE(next.head.blob_references.has_value());
    }
    /// The parent has a line for the shard, but it is itself unknown: stays unknown, not zero.
    {
        const FoldStats parent = parentWith({{0, std::nullopt, std::nullopt}, {1, 7, 9}});
        const std::vector<Input> shards{carried(), carried()};
        const FoldStats next = continueFrom(&parent, sampleHead(), shards);
        EXPECT_EQ(next.shards[0], (FoldStatsShard{0, std::nullopt, std::nullopt}));
        EXPECT_EQ(next.shards[1], (FoldStatsShard{1, 7, 9}));
        EXPECT_FALSE(next.head.blobs_referenced.has_value());
        EXPECT_FALSE(next.head.blob_references.has_value());
    }
    /// The parent has no line for a shard the pool now has (gc_shards grew).
    {
        const FoldStats parent = parentWith({{0, 1, 2}});
        const std::vector<Input> shards{carried(), carried()};
        const FoldStats next = continueFrom(&parent, sampleHead(), shards);
        EXPECT_EQ(next.shards[0], (FoldStatsShard{0, 1, 2}));
        EXPECT_FALSE(next.shards[1].blobs_referenced.has_value());
        EXPECT_FALSE(next.head.blobs_referenced.has_value());
    }
}

TEST(CASGcStatistics, ParentLineIsFoundByShardNumberNotPosition)
{
    const FoldStats parent = parentWith({{1, 7, 9}, {3, 20, 30}});
    const std::vector<Input> shards{carried(), carried(), carried(), carried()};
    const FoldStats next = continueFrom(&parent, sampleHead(), shards);
    EXPECT_FALSE(next.shards[0].blobs_referenced.has_value());
    EXPECT_EQ(next.shards[1], (FoldStatsShard{1, 7, 9}));
    EXPECT_FALSE(next.shards[2].blobs_referenced.has_value());
    EXPECT_EQ(next.shards[3], (FoldStatsShard{3, 20, 30}));
}

TEST(CASGcStatistics, ShardWithNoRunIsZeroWithoutAParent)
{
    const std::vector<Input> shards{noRun(), reduced(4, 6)};
    const FoldStats next = continueFrom(nullptr, sampleHead(), shards);
    EXPECT_EQ(next.shards[0], (FoldStatsShard{0, 0, 0}));
    EXPECT_EQ(next.head.blobs_referenced, 4u);
    EXPECT_EQ(next.head.blob_references, 6u);
}

TEST(CASGcStatistics, ShardWithNoRunIsZeroEvenWhenTheParentHadACount)
{
    const FoldStats parent = parentWith({{0, 100, 250}});
    const std::vector<Input> shards{noRun()};
    const FoldStats next = continueFrom(&parent, sampleHead(), shards);
    EXPECT_EQ(next.shards[0], (FoldStatsShard{0, 0, 0}));
    EXPECT_EQ(next.head.blobs_referenced, 0u);
}

TEST(CASGcStatistics, HeadOnlySnapshotIsNotCompleteAndIsRefusedAsAParent)
{
    const FoldStats head_only = headOnlySnapshot(sampleHead());
    EXPECT_FALSE(head_only.is_complete);
    EXPECT_TRUE(head_only.shards.empty());
    EXPECT_EQ(head_only.head, sampleHead());

    /// Even one that carries totals and a shard line must not continue a fold while it is not complete.
    FoldStats incomplete = parentWith({{0, 100, 250}});
    incomplete.is_complete = false;
    const std::vector<Input> shards{carried()};
    const FoldStats next = continueFrom(&incomplete, sampleHead(), shards);
    EXPECT_FALSE(next.shards[0].blobs_referenced.has_value());
    EXPECT_FALSE(next.head.blobs_referenced.has_value());
    EXPECT_TRUE(next.is_complete);

    const FoldStats from_head_only = continueFrom(&head_only, sampleHead(), shards);
    EXPECT_FALSE(from_head_only.shards[0].blobs_referenced.has_value());
}

TEST(CASGcStatistics, CallerTotalsAreOverwritten)
{
    FoldStatsHead head = sampleHead();
    head.blobs_referenced = 999;
    head.blob_references = 999;

    const std::vector<Input> unknown_shard{carried()};
    const FoldStats hidden = continueFrom(nullptr, head, unknown_shard);
    EXPECT_FALSE(hidden.head.blobs_referenced.has_value());
    EXPECT_FALSE(hidden.head.blob_references.has_value());

    const std::vector<Input> known_shard{reduced(1, 2)};
    const FoldStats shown = continueFrom(nullptr, head, known_shard);
    EXPECT_EQ(shown.head.blobs_referenced, 1u);
    EXPECT_EQ(shown.head.blob_references, 2u);
}

TEST(CASGcStatistics, TotalsAreHiddenWhenTheSumOverflows)
{
    constexpr uint64_t max = std::numeric_limits<uint64_t>::max();
    const std::vector<Input> shards{reduced(max, 1), reduced(1, 1)};
    const FoldStats next = continueFrom(nullptr, sampleHead(), shards);
    EXPECT_FALSE(next.head.blobs_referenced.has_value());
    EXPECT_EQ(next.head.blob_references, 2u) << "an overflow of one total does not hide the other";
}

TEST(CASGcStatistics, KeepsIdentityAndTierACountsOfTheCallersHead)
{
    FoldStatsHead head = sampleHead();
    head.blobs_condemned = 12;
    const std::vector<Input> shards{reduced(1, 1)};
    const FoldStats next = continueFrom(nullptr, head, shards);
    EXPECT_EQ(next.head.generation, 9u);
    EXPECT_EQ(next.head.attempt, 4u);
    EXPECT_EQ(next.head.seal_checksum, UInt128{0xC0FFEE});
    EXPECT_EQ(next.head.gc_id, UInt128{7});
    EXPECT_EQ(next.head.server_root_id, "srv1");
    EXPECT_EQ(next.head.blobs_condemned, 12u);
    EXPECT_EQ(next.head.namespaces_live, 3u);
}

namespace
{
constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();

PoolPayloadSums allFigures(uint64_t value)
{
    return PoolPayloadSums{value, value, value, value, value, value, value, value};
}

BlobSumsDelta sampleBlobDelta()
{
    BlobSumsDelta blobs;
    blobs.blobs_referenced = 3;
    blobs.prior_blobs_referenced = 1;
    blobs.blob_references = 5;
    blobs.prior_blob_references = 2;
    blobs.reference_bytes_added = 50;
    blobs.reference_bytes_removed = 20;
    blobs.distinct_bytes_added = 30;
    blobs.distinct_bytes_removed = 10;
    return blobs;
}

ManifestSumsDelta sampleManifestDelta()
{
    ManifestSumsDelta manifests;
    manifests.added = ManifestFigures{2, 200, 3, 30};
    manifests.removed = ManifestFigures{1, 100, 1, 10};
    return manifests;
}

ManifestEntry blobEntry(String path, uint64_t size)
{
    ManifestEntry entry;
    entry.path = std::move(path);
    entry.placement = EntryPlacement::Blob;
    entry.blob_size = size;
    return entry;
}

ManifestEntry inlineEntry(String path, String bytes)
{
    ManifestEntry entry;
    entry.path = std::move(path);
    entry.placement = EntryPlacement::Inline;
    entry.inline_bytes = std::move(bytes);
    return entry;
}
}

TEST(CASGcStatistics, ComposeAddsDeltasToTheParent)
{
    const ComposedSums composed = composeSealSums(allFigures(100), sampleBlobDelta(), sampleManifestDelta());
    EXPECT_EQ(composed.sums.blobs_referenced, std::optional<uint64_t>(102));
    EXPECT_EQ(composed.sums.blob_references, std::optional<uint64_t>(103));
    EXPECT_EQ(composed.sums.blob_references_payload_bytes, std::optional<uint64_t>(130));
    EXPECT_EQ(composed.sums.blobs_referenced_payload_bytes, std::optional<uint64_t>(120));
    EXPECT_EQ(composed.sums.manifests_owned, std::optional<uint64_t>(101));
    EXPECT_EQ(composed.sums.manifests_owned_stored_bytes, std::optional<uint64_t>(200));
    EXPECT_EQ(composed.sums.inline_files, std::optional<uint64_t>(102));
    EXPECT_EQ(composed.sums.inline_payload_bytes, std::optional<uint64_t>(120));
    EXPECT_FALSE(composed.blob_cause);
    EXPECT_FALSE(composed.manifest_cause);
}

TEST(CASGcStatistics, ComposeKeepsAnUnsetParentFigureUnset)
{
    PoolPayloadSums parent = allFigures(100);
    parent.manifests_owned.reset();
    const ComposedSums composed = composeSealSums(parent, sampleBlobDelta(), sampleManifestDelta());
    EXPECT_FALSE(composed.sums.manifests_owned);
    EXPECT_EQ(composed.sums.manifests_owned_stored_bytes, std::optional<uint64_t>(200));
    EXPECT_EQ(composed.sums.inline_files, std::optional<uint64_t>(102));
    EXPECT_EQ(composed.sums.inline_payload_bytes, std::optional<uint64_t>(120));
    EXPECT_EQ(composed.manifest_cause, std::optional<SumsUnknownCause>(SumsUnknownCause::ParentSealWithoutSums));
    EXPECT_FALSE(composed.blob_cause);
}

TEST(CASGcStatistics, ComposeDoubtHidesTheTwoBlobByteFigures)
{
    BlobSumsDelta blobs = sampleBlobDelta();
    blobs.doubt = true;
    const ComposedSums composed = composeSealSums(allFigures(100), blobs, sampleManifestDelta());
    EXPECT_FALSE(composed.sums.blobs_referenced_payload_bytes);
    EXPECT_FALSE(composed.sums.blob_references_payload_bytes);
    EXPECT_EQ(composed.sums.blobs_referenced, std::optional<uint64_t>(102));
    EXPECT_EQ(composed.sums.blob_references, std::optional<uint64_t>(103));
    EXPECT_EQ(composed.blob_cause, std::optional<SumsUnknownCause>(SumsUnknownCause::SizeDoubt));
    EXPECT_FALSE(composed.manifest_cause);
}

TEST(CASGcStatistics, ComposeMatchedRetirementHidesTheManifestFigures)
{
    BlobSumsDelta blobs = sampleBlobDelta();
    blobs.retirements_matched = 1;
    const ComposedSums composed = composeSealSums(allFigures(100), blobs, sampleManifestDelta());
    EXPECT_FALSE(composed.sums.manifests_owned);
    EXPECT_FALSE(composed.sums.manifests_owned_stored_bytes);
    EXPECT_FALSE(composed.sums.inline_files);
    EXPECT_FALSE(composed.sums.inline_payload_bytes);
    EXPECT_EQ(composed.manifest_cause, std::optional<SumsUnknownCause>(SumsUnknownCause::MatchedRetirement));
    EXPECT_TRUE(isBlobSumsKnown(composed.sums));
    EXPECT_FALSE(composed.blob_cause);
}

TEST(CASGcStatistics, ComposeUnderflowAndOverflowAreArithmetic)
{
    PoolPayloadSums parent = allFigures(100);
    parent.manifests_owned = 0;
    ManifestSumsDelta removing;
    removing.removed = ManifestFigures{1, 0, 0, 0};
    const ComposedSums underflow = composeSealSums(parent, sampleBlobDelta(), removing);
    EXPECT_FALSE(underflow.sums.manifests_owned);
    EXPECT_EQ(underflow.manifest_cause, std::optional<SumsUnknownCause>(SumsUnknownCause::Arithmetic));

    parent = allFigures(100);
    parent.blob_references = kMax;
    const ComposedSums overflow = composeSealSums(parent, sampleBlobDelta(), sampleManifestDelta());
    EXPECT_FALSE(overflow.sums.blob_references);
    EXPECT_EQ(overflow.blob_cause, std::optional<SumsUnknownCause>(SumsUnknownCause::Arithmetic));
}

TEST(CASGcStatistics, ComposeAddThenSubtractDoesNotOverflowWhenTheResultFits)
{
    PoolPayloadSums parent = allFigures(100);
    parent.blob_references = kMax;
    BlobSumsDelta blobs = sampleBlobDelta();
    blobs.blob_references = 5;
    blobs.prior_blob_references = 7;
    blobs.blobs_referenced = blobs.prior_blobs_referenced;
    const ComposedSums composed = composeSealSums(parent, blobs, sampleManifestDelta());
    EXPECT_EQ(composed.sums.blob_references, std::optional<uint64_t>(kMax - 2));
}

TEST(CASGcStatistics, ComposeDeltaFlagOverflowIsArithmetic)
{
    BlobSumsDelta blobs = sampleBlobDelta();
    blobs.overflow = true;
    ManifestSumsDelta manifests = sampleManifestDelta();
    manifests.overflow = true;
    const ComposedSums composed = composeSealSums(allFigures(100), blobs, manifests);
    EXPECT_EQ(composed.sums, PoolPayloadSums{});
    EXPECT_EQ(composed.blob_cause, std::optional<SumsUnknownCause>(SumsUnknownCause::Arithmetic));
    EXPECT_EQ(composed.manifest_cause, std::optional<SumsUnknownCause>(SumsUnknownCause::Arithmetic));
}

TEST(CASGcStatistics, ComposeManifestOverflowFlagLeavesTheBlobFiguresKnown)
{
    ManifestSumsDelta manifests = sampleManifestDelta();
    manifests.overflow = true;
    const ComposedSums composed = composeSealSums(allFigures(100), sampleBlobDelta(), manifests);
    EXPECT_TRUE(isBlobSumsKnown(composed.sums));
    EXPECT_FALSE(isManifestSumsKnown(composed.sums));
    EXPECT_FALSE(composed.blob_cause);
    EXPECT_EQ(composed.manifest_cause, std::optional<SumsUnknownCause>(SumsUnknownCause::Arithmetic));
}

TEST(CASGcStatistics, ComposeDistinctAboveReferencesHidesBoth)
{
    BlobSumsDelta bytes = sampleBlobDelta();
    bytes.distinct_bytes_added = 10;
    bytes.distinct_bytes_removed = 0;
    bytes.reference_bytes_added = 5;
    bytes.reference_bytes_removed = 0;
    const ComposedSums by_bytes = composeSealSums(allFigures(0), bytes, sampleManifestDelta());
    EXPECT_FALSE(by_bytes.sums.blobs_referenced_payload_bytes);
    EXPECT_FALSE(by_bytes.sums.blob_references_payload_bytes);
    EXPECT_TRUE(by_bytes.sums.blobs_referenced);
    EXPECT_EQ(by_bytes.blob_cause, std::optional<SumsUnknownCause>(SumsUnknownCause::Arithmetic));

    BlobSumsDelta counts = sampleBlobDelta();
    counts.blobs_referenced = 9;
    counts.prior_blobs_referenced = 0;
    counts.blob_references = 4;
    counts.prior_blob_references = 0;
    const ComposedSums by_counts = composeSealSums(allFigures(0), counts, sampleManifestDelta());
    EXPECT_FALSE(by_counts.sums.blobs_referenced);
    EXPECT_FALSE(by_counts.sums.blob_references);
    EXPECT_TRUE(by_counts.sums.blobs_referenced_payload_bytes);
    EXPECT_EQ(by_counts.blob_cause, std::optional<SumsUnknownCause>(SumsUnknownCause::Arithmetic));
}

TEST(CASGcStatistics, ComposeFailedStepHidesItsGroup)
{
    const ComposedSums no_blobs = composeSealSums(allFigures(100), std::nullopt, sampleManifestDelta());
    EXPECT_EQ(no_blobs.sums, PoolPayloadSums{});
    EXPECT_EQ(no_blobs.blob_cause, std::optional<SumsUnknownCause>(SumsUnknownCause::StepFailed));
    EXPECT_EQ(no_blobs.manifest_cause, std::optional<SumsUnknownCause>(SumsUnknownCause::StepFailed));

    const ComposedSums no_manifests = composeSealSums(allFigures(100), sampleBlobDelta(), std::nullopt);
    EXPECT_TRUE(isBlobSumsKnown(no_manifests.sums));
    EXPECT_FALSE(no_manifests.sums.manifests_owned);
    EXPECT_FALSE(no_manifests.sums.manifests_owned_stored_bytes);
    EXPECT_FALSE(no_manifests.sums.inline_files);
    EXPECT_FALSE(no_manifests.sums.inline_payload_bytes);
    EXPECT_EQ(no_manifests.manifest_cause, std::optional<SumsUnknownCause>(SumsUnknownCause::StepFailed));
    EXPECT_FALSE(no_manifests.blob_cause);
}

TEST(CASGcStatistics, ComposeCauseOrderFollowsTheGroupRule)
{
    PoolPayloadSums parent = allFigures(100);
    parent.blob_references_payload_bytes.reset();
    BlobSumsDelta blobs = sampleBlobDelta();
    blobs.doubt = true;
    EXPECT_EQ(composeSealSums(parent, blobs, sampleManifestDelta()).blob_cause,
              std::optional<SumsUnknownCause>(SumsUnknownCause::ParentSealWithoutSums));
    blobs.overflow = true;
    EXPECT_EQ(composeSealSums(allFigures(100), blobs, sampleManifestDelta()).blob_cause,
              std::optional<SumsUnknownCause>(SumsUnknownCause::SizeDoubt));
}

TEST(CASGcStatistics, ZeroParentComposesToKnownFigures)
{
    const ComposedSums composed = composeSealSums(zeroPoolPayloadSums(), sampleBlobDelta(), sampleManifestDelta());
    EXPECT_EQ(composed.sums.blobs_referenced, std::optional<uint64_t>(2));
    EXPECT_EQ(composed.sums.manifests_owned, std::optional<uint64_t>(1));
    EXPECT_TRUE(isBlobSumsKnown(composed.sums));
    EXPECT_TRUE(isManifestSumsKnown(composed.sums));
    EXPECT_EQ(zeroPoolPayloadSums(), allFigures(0));
}

TEST(CASGcStatistics, KnownFlagsNeedAllFourFigures)
{
    PoolPayloadSums sums = allFigures(1);
    EXPECT_TRUE(isBlobSumsKnown(sums));
    EXPECT_TRUE(isManifestSumsKnown(sums));
    sums.blob_references_payload_bytes.reset();
    EXPECT_FALSE(isBlobSumsKnown(sums));
    EXPECT_TRUE(isManifestSumsKnown(sums));
    sums.inline_payload_bytes.reset();
    EXPECT_FALSE(isManifestSumsKnown(sums));
}

TEST(CASGcStatistics, ManifestFiguresCountInlineEntriesAndAnEmptyOne)
{
    PartManifest body;
    body.entries = {blobEntry("a.bin", 1000), blobEntry("b.bin", 2000), inlineEntry("c.txt", "abc"), inlineEntry("d.txt", "")};
    const ManifestFigures figures = manifestFiguresOf(body, 777);
    EXPECT_EQ(figures.manifests, 1u);
    EXPECT_EQ(figures.stored_bytes, 777u);
    EXPECT_EQ(figures.inline_files, 2u);
    EXPECT_EQ(figures.inline_bytes, 3u);
}

TEST(CASGcStatistics, ManifestDeltaKeepsAddedAndRemovedApartAndMerges)
{
    ManifestSumsDelta first;
    first.add(1, ManifestFigures{1, 10, 2, 3});
    first.add(-1, ManifestFigures{1, 4, 1, 1});
    ManifestSumsDelta second;
    second.add(1, ManifestFigures{1, 5, 0, 0});
    first.merge(second);
    EXPECT_EQ(first.added.manifests, 2u);
    EXPECT_EQ(first.added.stored_bytes, 15u);
    EXPECT_EQ(first.removed.stored_bytes, 4u);
    EXPECT_EQ(first.removed.inline_files, 1u);
    EXPECT_FALSE(first.overflow);

    ManifestSumsDelta big;
    big.add(1, ManifestFigures{0, kMax, 0, 0});
    big.add(1, ManifestFigures{0, 1, 0, 0});
    EXPECT_TRUE(big.overflow);
    ManifestSumsDelta clean;
    clean.merge(big);
    EXPECT_TRUE(clean.overflow);
}

TEST(CASGcStatistics, BlobDeltaAddsShardsAndFlagsOverflowAndDoubt)
{
    RetiredMergeResult shard;
    shard.blobs_referenced = 4;
    shard.prior_blobs_referenced = 1;
    shard.blob_references = 6;
    shard.prior_blob_references = 2;
    shard.reference_bytes_added = 10;
    shard.reference_bytes_removed = 1;
    shard.distinct_bytes_added = 7;
    shard.distinct_bytes_removed = 2;
    shard.retirements_matched = 1;
    BlobSumsDelta delta;
    delta.addShard(shard);
    delta.addShard(shard);
    EXPECT_EQ(delta.blobs_referenced, 8u);
    EXPECT_EQ(delta.prior_blob_references, 4u);
    EXPECT_EQ(delta.reference_bytes_added, 20u);
    EXPECT_EQ(delta.distinct_bytes_removed, 4u);
    EXPECT_EQ(delta.retirements_matched, 2u);
    EXPECT_FALSE(delta.doubt);
    EXPECT_FALSE(delta.overflow);

    shard.doubt = true;
    shard.blobs_referenced = kMax;
    delta.addShard(shard);
    EXPECT_TRUE(delta.doubt);
    EXPECT_TRUE(delta.overflow);
}

TEST(CASGcStatistics, CauseNamesAreTheLogWords)
{
    EXPECT_EQ(sumsUnknownCauseName(SumsUnknownCause::ParentSealWithoutSums), "parent_seal_without_sums");
    EXPECT_EQ(sumsUnknownCauseName(SumsUnknownCause::SizeDoubt), "size_doubt");
    EXPECT_EQ(sumsUnknownCauseName(SumsUnknownCause::MatchedRetirement), "matched_retirement");
    EXPECT_EQ(sumsUnknownCauseName(SumsUnknownCause::SealOverCap), "seal_over_cap");
    EXPECT_EQ(sumsUnknownCauseName(SumsUnknownCause::StepFailed), "step_failed");
    EXPECT_EQ(sumsUnknownCauseName(SumsUnknownCause::Arithmetic), "arithmetic");
}
