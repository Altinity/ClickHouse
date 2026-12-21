#include <gtest/gtest.h>
#include <config.h>
#if USE_PARQUET

#include <Processors/Formats/Impl/Parquet/Prefetcher.h>

#include <Common/ProfileEvents.h>
#include <IO/SeekableReadBuffer.h>
#include <IO/WithFileSize.h>

#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

namespace ProfileEvents
{
    extern const Event ParquetPrefetcherAlignmentWalkLimited;
}

using namespace DB;
using namespace DB::Parquet;

namespace
{

/// A remote-like file that remembers the reads made through it.
class RecordingFile : public SeekableReadBuffer, public WithFileSize
{
public:
    explicit RecordingFile(size_t size_) : SeekableReadBuffer(nullptr, 0), size(size_) {}

    bool nextImpl() override { return false; }
    off_t seek(off_t off, int) override { return off; }
    off_t getPosition() override { return 0; }
    std::optional<size_t> tryGetFileSize() override { return size; }
    bool supportsReadAt() override { return true; }

    size_t readBigAt(char * to, size_t n, size_t offset, const std::function<bool(size_t)> & /*progress_callback*/) const override
    {
        memset(to, 'x', n);
        std::lock_guard lock(mutex);
        reads.emplace_back(offset, n);
        return n;
    }

    std::vector<std::pair<size_t, size_t>> getReads() const
    {
        std::lock_guard lock(mutex);
        return reads;
    }

private:
    const size_t size;
    mutable std::mutex mutex;
    mutable std::vector<std::pair</*offset*/ size_t, /*length*/ size_t>> reads;
};

/// Registers three ranges: `[0, 100)`, `[150, 250)` and `[second_start, second_start + 100)`. The middle range is
/// cancelled, as the range that has been split into smaller ones is. Then the first range is read, and the last one.
/// Returns the reads made through the file.
std::vector<std::pair<size_t, size_t>> readAroundCancelledRange(size_t file_size, size_t last_start)
{
    ReadOptions options;
    options.min_bytes_for_seek = 1000;
    options.bytes_per_read_task = 4000;

    RecordingFile file(file_size);
    MemoryUsageDiff diff(ReadStage::ColumnData);
    {
        Prefetcher prefetcher;
        prefetcher.init(&file, options, /*parser_shared_resources_=*/ nullptr);

        PrefetchHandle first = prefetcher.registerRange(0, 100, /*likely_to_be_used=*/ true);
        PrefetchHandle middle = prefetcher.registerRange(150, 100, /*likely_to_be_used=*/ true);
        PrefetchHandle last = prefetcher.registerRange(last_start, 100, /*likely_to_be_used=*/ true);
        prefetcher.finalizeRanges();

        middle.reset(&diff);

        prefetcher.startPrefetch({&first}, &diff);
        EXPECT_EQ(prefetcher.getRangeData(first).size(), 100u);
        prefetcher.startPrefetch({&last}, &diff);
        EXPECT_EQ(prefetcher.getRangeData(last).size(), 100u);

        first.reset(&diff);
        last.reset(&diff);
    }
    diff.finalized = true;
    return file.getReads();
}

}

/// The scan for the ranges to read together with the requested one goes on past a cancelled range, as it does to
/// the left: the last range is within the gap that is worth reading through, and it is read with the first one.
TEST(ParquetPrefetcher, ScanToTheRightGoesPastCancelledRange)
{
    const auto reads = readAroundCancelledRange(/*file_size=*/ 1000, /*last_start=*/ 300);
    ASSERT_EQ(reads.size(), 1u);
    EXPECT_EQ(reads[0], (std::pair<size_t, size_t>{0, 400}));
}

/// The cancelled range does not hide the gap: when the range after it is too far, it is not read together.
TEST(ParquetPrefetcher, ScanToTheRightStopsAtGapAfterCancelledRange)
{
    const auto reads = readAroundCancelledRange(/*file_size=*/ 10000, /*last_start=*/ 2000);
    ASSERT_EQ(reads.size(), 2u);
    EXPECT_EQ(reads[0], (std::pair<size_t, size_t>{0, 100}));
    EXPECT_EQ(reads[1], (std::pair<size_t, size_t>{2000, 100}));
}

/// A read of a split range is measured from the subrange it reads, not from the whole range it was split from. The
/// parent is shorter than `min_bytes_for_seek`, so it is split without being cut. The subrange is the last 124 KiB of it,
/// so the 892 KiB before the boundary at 8192 KiB are below the minimum of the anti-fragmentation guard, and the ranges
/// after the parent must be read together with it, as they are when the same subrange is requested as a plain range.
TEST(ParquetPrefetcher, SplitParentIsMeasuredFromSubrange)
{
    ReadOptions options;
    options.min_bytes_for_seek = 4096 * KiB;
    options.bytes_per_read_task = 16384 * KiB;
    options.format.parquet.read_alignment_bytes = 8192 * KiB;
    options.format.parquet.read_alignment_min_bytes = 1024 * KiB;

    RecordingFile file(16384 * KiB);
    MemoryUsageDiff diff(ReadStage::ColumnData);
    {
        Prefetcher prefetcher;
        prefetcher.init(&file, options, /*parser_shared_resources_=*/ nullptr);

        PrefetchHandle parent = prefetcher.registerRange(6656 * KiB, 768 * KiB, /*likely_to_be_used=*/ true);
        PrefetchHandle first = prefetcher.registerRange(7800 * KiB, 904 * KiB, /*likely_to_be_used=*/ true);
        PrefetchHandle second = prefetcher.registerRange(8704 * KiB, 512 * KiB, /*likely_to_be_used=*/ true);
        prefetcher.finalizeRanges();

        auto children = prefetcher.splitRange(std::move(parent), {{7300 * KiB, 124 * KiB}}, /*likely_to_be_used=*/ false);
        ASSERT_EQ(children.size(), 1u);
        EXPECT_EQ(prefetcher.getRangeData(children[0]).size(), 124 * KiB);

        children[0].reset(&diff);
        first.reset(&diff);
        second.reset(&diff);
    }
    diff.finalized = true;

    const auto reads = file.getReads();
    ASSERT_EQ(reads.size(), 1u);
    EXPECT_EQ(reads[0], (std::pair<size_t, size_t>{7300 * KiB, 1916 * KiB}));
}

/// Many ranges that all overlap make the walk over the neighbouring ranges as long as their number, and the nested
/// decisions as deep. Both are limited, so this must neither overflow the stack nor take long. The walk gives up
/// without a cut, so the requested range is read in one piece. The limit is reported once for the task, not once for
/// each of the decisions that were abandoned.
TEST(ParquetPrefetcher, ManyOverlappingRangesDoNotExhaustTheStack)
{
    const size_t n = 200000;
    const auto walk_limited_before = ProfileEvents::global_counters[ProfileEvents::ParquetPrefetcherAlignmentWalkLimited];

    ReadOptions options;
    options.min_bytes_for_seek = 64 * KiB;
    options.bytes_per_read_task = 4 * MiB;
    options.format.parquet.read_alignment_bytes = 10 * MiB;
    options.format.parquet.read_alignment_min_bytes = 1 * MiB;

    RecordingFile file(20 * MiB);
    MemoryUsageDiff diff(ReadStage::ColumnData);
    {
        Prefetcher prefetcher;
        prefetcher.init(&file, options, /*parser_shared_resources_=*/ nullptr);

        std::vector<PrefetchHandle> handles;
        handles.reserve(n);
        for (size_t i = 0; i < n; ++i)
            handles.push_back(prefetcher.registerRange(9 * MiB + MiB / 2, MiB, /*likely_to_be_used=*/ true));
        prefetcher.finalizeRanges();

        prefetcher.startPrefetch({&handles.back()}, &diff);
        EXPECT_EQ(prefetcher.getRangeData(handles.back()).size(), MiB);

        for (auto & handle : handles)
            handle.reset(&diff);
    }
    diff.finalized = true;

    const auto reads = file.getReads();
    ASSERT_EQ(reads.size(), 1u);
    EXPECT_EQ(reads[0], (std::pair<size_t, size_t>{9 * MiB + MiB / 2, MiB}));
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::ParquetPrefetcherAlignmentWalkLimited] - walk_limited_before, 1u);
}

/// Many small contiguous ranges inside one guard window: the walk over them to the left is as long as the number of
/// them, and it is not a nested decision, so it must not turn the cut off. The task is cut at the boundary.
TEST(ParquetPrefetcher, ManyTinyContiguousRangesAreCutAtBoundary)
{
    const size_t chunk = 250;
    const size_t before_count = (MiB + chunk - 1) / chunk + 2;
    const size_t after_count = 100;

    ReadOptions options;
    options.min_bytes_for_seek = 4 * MiB;
    options.bytes_per_read_task = 16 * MiB;
    options.format.parquet.read_alignment_bytes = 10 * MiB;
    options.format.parquet.read_alignment_min_bytes = 1 * MiB;

    RecordingFile file(20 * MiB);
    MemoryUsageDiff diff(ReadStage::ColumnData);
    const size_t start = 10 * MiB - before_count * chunk;
    {
        Prefetcher prefetcher;
        prefetcher.init(&file, options, /*parser_shared_resources_=*/ nullptr);

        std::vector<PrefetchHandle> handles;
        for (size_t i = 0; i < before_count + after_count; ++i)
            handles.push_back(prefetcher.registerRange(start + i * chunk, chunk, /*likely_to_be_used=*/ true));
        prefetcher.finalizeRanges();

        prefetcher.startPrefetch({&handles[0]}, &diff);
        EXPECT_EQ(prefetcher.getRangeData(handles[0]).size(), chunk);

        for (auto & handle : handles)
            handle.reset(&diff);
    }
    diff.finalized = true;

    const auto reads = file.getReads();
    ASSERT_EQ(reads.size(), 1u);
    EXPECT_EQ(reads[0].first, start);
    EXPECT_EQ(reads[0].first + reads[0].second, 10 * MiB);
}

/// Ranges in bytes, the same layout as in MiB with the stride 10, the minimum 1, the gap 0.5 and the task limit 2 (scaled by 1000):
/// `A = [8500, 9000)` and `C = [9400, 9600)` are requested with `B = [8800, 9400)` cancelled between them, and `D = [9700, 10100)`
/// follows `C` across the boundary at 10000. The scan to the left stops at `B`, because `B` does not allow incidental reads,
/// so the cut between `C` and `D` leaves 200 bytes before the boundary, below the minimum. The alignment walk must stop at `B`
/// as the scan does, and must not count `A` into the piece: then the guard does not cut, and `C` is read together with `D`.
TEST(ParquetPrefetcher, CancelledNonIncidentalRangeStopsAlignmentWalk)
{
    ReadOptions options;
    options.min_bytes_for_seek = 500;
    options.bytes_per_read_task = 2000;
    options.format.parquet.read_alignment_bytes = 10000;
    options.format.parquet.read_alignment_min_bytes = 1000;

    RecordingFile file(20000);
    MemoryUsageDiff diff(ReadStage::ColumnData);
    {
        Prefetcher prefetcher;
        prefetcher.init(&file, options, /*parser_shared_resources_=*/ nullptr);

        PrefetchHandle a = prefetcher.registerRange(8500, 500, /*likely_to_be_used=*/ true);
        PrefetchHandle b = prefetcher.registerRange(8800, 600, /*likely_to_be_used=*/ false);
        PrefetchHandle c = prefetcher.registerRange(9400, 200, /*likely_to_be_used=*/ true);
        PrefetchHandle d = prefetcher.registerRange(9700, 400, /*likely_to_be_used=*/ true);
        prefetcher.finalizeRanges();
        b.reset(&diff);

        prefetcher.startPrefetch({&c}, &diff);
        /// Waits for the task, which makes the read. The size is the requested range; the task is checked by the reads.
        EXPECT_EQ(prefetcher.getRangeData(c).size(), 200u);

        c.reset(&diff);
        d.reset(&diff);
        a.reset(&diff);
    }
    diff.finalized = true;

    const auto reads = file.getReads();
    ASSERT_EQ(reads.size(), 1u);
    EXPECT_EQ(reads[0], (std::pair<size_t, size_t>{9400, 700}));
}

/// A split short range whose subrange starts after the neighbour that sorts after it: the neighbour `[8000, 9000)` starts
/// before the subrange `[12000, 13000)`. The joint span `[8000, 13000)` crosses the multiple 10000, although neither
/// requested range does. With no minimum the cut is made, so the subrange is read alone.
TEST(ParquetPrefetcher, SplitSubrangeAfterNeighbourCutsAtBoundary)
{
    ReadOptions options;
    options.min_bytes_for_seek = 20000;
    options.bytes_per_read_task = 100000;
    options.format.parquet.read_alignment_bytes = 10000;
    options.format.parquet.read_alignment_min_bytes = 0;

    RecordingFile file(20000);
    MemoryUsageDiff diff(ReadStage::ColumnData);
    {
        Prefetcher prefetcher;
        prefetcher.init(&file, options, /*parser_shared_resources_=*/ nullptr);
        PrefetchHandle parent = prefetcher.registerRange(5000, 10000, /*likely_to_be_used=*/ true);
        PrefetchHandle neighbour = prefetcher.registerRange(8000, 1000, /*likely_to_be_used=*/ true);
        prefetcher.finalizeRanges();

        auto children = prefetcher.splitRange(std::move(parent), {{12000, 1000}}, /*likely_to_be_used=*/ false);
        ASSERT_EQ(children.size(), 1u);
        EXPECT_EQ(prefetcher.getRangeData(children[0]).size(), 1000u);

        children[0].reset(&diff);
        neighbour.reset(&diff);
    }
    diff.finalized = true;

    const auto reads = file.getReads();
    ASSERT_EQ(reads.size(), 1u);
    EXPECT_EQ(reads[0], (std::pair<size_t, size_t>{12000, 1000}));
}

/// The same layout with a minimum of 1000. The guard cannot measure the part before the boundary for this pair, so it does
/// not cut, and the read stays merged across the boundary. This keeps the guard from leaving a fragment below the minimum.
TEST(ParquetPrefetcher, SplitSubrangeAfterNeighbourStaysMergedWithMinimum)
{
    ReadOptions options;
    options.min_bytes_for_seek = 20000;
    options.bytes_per_read_task = 100000;
    options.format.parquet.read_alignment_bytes = 10000;
    options.format.parquet.read_alignment_min_bytes = 1000;

    RecordingFile file(20000);
    MemoryUsageDiff diff(ReadStage::ColumnData);
    {
        Prefetcher prefetcher;
        prefetcher.init(&file, options, /*parser_shared_resources_=*/ nullptr);
        PrefetchHandle parent = prefetcher.registerRange(5000, 10000, /*likely_to_be_used=*/ true);
        PrefetchHandle neighbour = prefetcher.registerRange(8000, 1000, /*likely_to_be_used=*/ true);
        prefetcher.finalizeRanges();

        auto children = prefetcher.splitRange(std::move(parent), {{12000, 1000}}, /*likely_to_be_used=*/ false);
        ASSERT_EQ(children.size(), 1u);
        EXPECT_EQ(prefetcher.getRangeData(children[0]).size(), 1000u);

        children[0].reset(&diff);
        neighbour.reset(&diff);
    }
    diff.finalized = true;

    const auto reads = file.getReads();
    ASSERT_EQ(reads.size(), 1u);
    EXPECT_EQ(reads[0], (std::pair<size_t, size_t>{8000, 5000}));
}

/// The same layout, but `B` allows incidental reads. The scan skips the cancelled `B` and includes `A`. The piece that
/// the cut would leave is `[8500, 9600)`, 1100 bytes before the boundary, which is at least the minimum, so the cut is
/// made and the task is `A`, `C`. The walk must skip `B` here as well. This checks that the barriers of a cancelled
/// range do not stop the walk when they do not apply.
TEST(ParquetPrefetcher, CancelledIncidentalRangeIsSkippedByAlignmentWalk)
{
    ReadOptions options;
    options.min_bytes_for_seek = 500;
    options.bytes_per_read_task = 2000;
    options.format.parquet.read_alignment_bytes = 10000;
    options.format.parquet.read_alignment_min_bytes = 1000;

    RecordingFile file(20000);
    MemoryUsageDiff diff(ReadStage::ColumnData);
    {
        Prefetcher prefetcher;
        prefetcher.init(&file, options, /*parser_shared_resources_=*/ nullptr);

        PrefetchHandle a = prefetcher.registerRange(8500, 500, /*likely_to_be_used=*/ true);
        PrefetchHandle b = prefetcher.registerRange(8800, 600, /*likely_to_be_used=*/ true);
        PrefetchHandle c = prefetcher.registerRange(9400, 200, /*likely_to_be_used=*/ true);
        PrefetchHandle d = prefetcher.registerRange(9700, 400, /*likely_to_be_used=*/ true);
        prefetcher.finalizeRanges();
        b.reset(&diff);

        prefetcher.startPrefetch({&c}, &diff);
        /// Waits for the task, which makes the read. The size is the requested range; the task is checked by the reads.
        EXPECT_EQ(prefetcher.getRangeData(c).size(), 200u);

        c.reset(&diff);
        d.reset(&diff);
        a.reset(&diff);
    }
    diff.finalized = true;

    const auto reads = file.getReads();
    ASSERT_EQ(reads.size(), 1u);
    EXPECT_EQ(reads[0], (std::pair<size_t, size_t>{8500, 1100}));
}

#endif
