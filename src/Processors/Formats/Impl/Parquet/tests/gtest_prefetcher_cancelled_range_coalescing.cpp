#include <gtest/gtest.h>
#include <config.h>
#if USE_PARQUET

#include <Processors/Formats/Impl/Parquet/Prefetcher.h>

#include <IO/SeekableReadBuffer.h>
#include <IO/WithFileSize.h>

#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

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

#endif
