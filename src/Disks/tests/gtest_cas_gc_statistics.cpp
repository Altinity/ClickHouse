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
