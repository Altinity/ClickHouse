#pragma once

#include <Common/Logger.h>
#include <Common/PODArray.h>
#include <Processors/Formats/Impl/Parquet/ReadCommon.h>

#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <tuple>

namespace DB
{
class ReadBuffer;
class SeekableReadBuffer;
}

namespace DB::Parquet
{

class PrefetchHandle;

class Prefetcher
{
private:
    struct RequestState;
    struct Task;

public:
    void init(ReadBuffer * reader_, const ReadOptions & options, FormatParserSharedResourcesPtr parser_shared_resources_);

    /// Waits for in-progress reads to complete, cancels queued reads that haven't started yet.
    ~Prefetcher();

    /// Same handshake as the destructor. After this returns, no background task reads through the
    /// ReadBuffer passed to init() anymore, so that buffer may be destroyed. Idempotent.
    void shutdownTasks();

    /// Not thread safe.
    /// All ranges must be registered before any reading happens (except direct readSync).
    /// Ranges are allowed to overlap a little, but this decreases the effectiveness of range
    /// coalescing, and the overlap might be read from file multiple times.
    /// (We use overlap to simplify bloom filter header reading a little.)
    /// If likely_to_be_used is true, Prefetcher will be more eager to piggy-back this range when
    /// reading other ranges.
    /// `coalesce_group` != 0: this range may be read together with other ranges of the same group.
    /// See configureCoalescing.
    PrefetchHandle registerRange(size_t offset, size_t length, bool likely_to_be_used, uint8_t coalesce_group = 0);

    /// Subsequent ranges in one group are read in one request, up to `span_limit` bytes.
    /// `across_gaps` also merges ranges farther apart than min_bytes_for_seek (a small file, one read).
    /// `for_all_ranges` puts every range into that group, so later column reads reuse the same buffer.
    void configureCoalescing(size_t span_limit, bool across_gaps, bool for_all_ranges)
    {
        if (read_mode == ReadMode::EntireFileIsInMemory)
            return;
        coalesce_group_span_limit = span_limit;
        coalesce_group_across_gaps = across_gaps;
        coalesce_group_for_all_ranges = for_all_ranges ? 1 : 0;
    }

    /// Group id to pass to registerRange for bloom-filter ranges. 0 if coalescing is off.
    /// When every range is already in the group, this is also non-zero so bloom ranges match.
    uint8_t bloomFilterCoalesceGroup() const { return coalesce_group_span_limit > 0 ? 1 : 0; }

    /// Called at most once, after all registerRange calls and before all enqueue/getRangeData calls.
    void finalizeRanges();

    /// Replace a requested range with a set of disjoint smaller ranges contained within it.
    /// `subranges` must be sorted.
    std::vector<PrefetchHandle> splitRange(
        PrefetchHandle request, const std::vector<std::pair</*global_offset*/ size_t, /*length*/ size_t>> & subranges, bool likely_to_be_used);

    /// Drop cancelled page requests whose reads have finished. The reader calls this after it
    /// releases handles for pages that no later subgroup needs, so a long scan does not keep one
    /// request per page until the file is closed.
    void releaseFinishedRequests();

    /// Kicks off background tasks to prefetch these range, if needed (if not already started, and
    /// prefetching is enabled, and handle is valid).
    /// Adds the range's memory usage to MemoryUsageDiff. Remembers memory_usage->stage so that
    /// PrefetchHandle::reset can later subtract from MemoryUsageDiff correctly.
    void startPrefetch(const std::vector<PrefetchHandle *> & requests_to_start, MemoryUsageDiff * diff);

    /// True when `startPrefetch` of this handle will not charge any more bytes. A coalesced buffer is
    /// charged once, on the first handle; the others only pin that buffer. The scheduler uses this to
    /// keep running row groups whose reads are already in that buffer when the charge exceeds the
    /// stage budget. Called from the scheduler before `startPrefetch`, on the thread that owns the row group.
    bool prefetchChargeIsCovered(const PrefetchHandle & handle) const;

    /// If prefetched, returns prefetched data.
    /// If prefetch in progress, waits for it to complete.
    /// If prefetch not started, reads the data right here.
    /// The returned pointer is valid as long as the PrefetchHandle is alive.
    std::span<const char> getRangeData(const PrefetchHandle & request);

    /// Pass-through read from the underlying ReadBuffer.
    void readSync(char * to, size_t n, size_t offset);

    /// The most bytes that `retainTail` keeps. The retained chunk is kept for the whole lifetime of the reader, so it
    /// must not grow with the explicit `input_format_parquet_footer_read_size`. The Column Index and the Offset Index
    /// are just below the footer, so the bytes closest to the footer are the ones that matter.
    static constexpr size_t max_retained_tail_size = 2ul << 20;

    /// Retains a chunk of the file that was already read to parse the footer, so that a range that is
    /// registered later and lies fully inside the chunk (notably the Column Index and the Offset Index, which
    /// are just below the footer) is served from this copy instead of being read again.
    /// The first `length` bytes of `data` are the file bytes [file_offset, file_offset + length); the rest of
    /// `data` (e.g. the footer) is dropped. `data` is moved from, the bytes are not copied, so that the chunk
    /// does not take memory twice. It is left untouched if nothing is retained.
    /// `length` must not exceed `max_retained_tail_size`.
    /// Does nothing if the whole file is in memory already or `length` is 0.
    /// Must be called before `finalizeRanges`, and from one thread. A repeated call does nothing: the footer of
    /// the file may be read again, and the first retained chunk is kept.
    void retainTail(PaddedPODArray<char> && data, size_t length, size_t file_offset);

    size_t getFileSize() const { return file_size; }
    bool isLocalFile() const { return is_local_file; }

    /// The throughput is reported as unknown until this many bytes were read by completed tasks and this
    /// much time passed since init.
    static constexpr size_t throughput_estimate_min_bytes = 1ul << 20;
    static constexpr double throughput_estimate_min_seconds = 0.05;
    /// While the throughput is still unknown, the prefetch stage admits no more row groups once it
    /// buffers this many compressed bytes. Read back-pressure
    /// (input_format_parquet_prefetch_bandwidth_hide_seconds) can't tell how much is too much before the
    /// first estimate, but the memory limit alone would let the whole first scheduling pass (up to the
    /// stage's memory budget, gigabytes by default) go out as one burst. This is a threshold checked
    /// before admitting a row group, not a hard cap: a row group is always admitted when nothing is
    /// buffered, whatever its size, and the last admitted one may overshoot. Must be larger than
    /// throughput_estimate_min_bytes: the admitted reads are what produces the first estimate.
    static constexpr size_t bootstrap_prefetch_bytes = 2 * throughput_estimate_min_bytes;
    static_assert(bootstrap_prefetch_bytes > throughput_estimate_min_bytes);

    /// Average completed-read throughput (bytes/sec) since init, or 0 if not enough has been read to
    /// estimate (see throughput_estimate_min_bytes). Used for read back-pressure
    /// (input_format_parquet_prefetch_bandwidth_hide_seconds).
    double averageThroughputBytesPerSec() const;

private:
    friend class PrefetchHandle;

    /// Corresponds to PrefetchHandle.
    struct RequestState
    {
        /// State transitions:
        ///
        /// HasRange -> HasTask
        ///       |      |
        ///       v      v
        ///       Cancelled
        ///
        /// Transition to HasTask happen with `mutex` locked, after assigning `task` and `task_offset`.
        enum class State
        {
            HasRange,
            HasTask,
            Cancelled, // PrefetchHandle was reset
        };

        std::atomic<State> state {State::HasRange};

        /// Whether this range can be piggy-backed to nearby other reads.
        std::atomic<bool> allow_incidental_read {true};

        Task * task = nullptr; // if HasTask
        size_t range_set_idx = 0;
        size_t range_idx = UINT64_MAX;
        size_t request_slot = 0;
        Prefetcher * owner = nullptr;
        size_t length = 0;
        size_t task_offset = 0;
        /// Non-zero: merge with other ranges of this group. See configureCoalescing.
        uint8_t coalesce_group = 0;
    };

    /// Range that the user wants, before coalescing. Overlapping ranges are allowed, but are not
    /// handled optimally and should be avoided when possible.
    struct RangeState
    {
        /// Null after `releaseFinishedRequests` drops a cancelled request. Scans stop at that range
        /// and still use `start` and `end` for the gap checks.
        RequestState * request;

        size_t start;
        size_t end;

        size_t length() const { return end - start; }
    };

    /// A range to read from file. May cover multiple request ranges.
    /// Tasks' ranges may overlap (if requested ranges overlap).
    struct Task
    {
        enum class State : UInt8
        {
            Scheduled,
            Running,
            Done,
            Exception,
            /// This range is no longer needed, `buf` can be deallocated.
            /// Task may still be running; in this case, the runner will deallocate `buf` when done.
            Deallocated,
        };

        size_t offset{};
        size_t length{};
        double memory_amplification = 1;

        /// TODO [parquet]: If the range is long, it may make sense to have multiple subtasks reading parts of
        ///       the range in parallel (into subranges of one buffer). E.g. if there's a big column
        ///       chunk with no offset index, and we're reading over network.
        PaddedPODArray<char> buf;

        /// When the underlying read buffer supports zero-copy cached reads, and the Task's range
        /// happens to fit in one retained cache cell, we reference that cell here and don't use `buf`.
        /// Lightweight mirror of SeekableReadBuffer::CachedRegion to avoid the heavy include.
        struct CachedReadRegion
        {
            std::shared_ptr<void> handle;
            const char * data = nullptr;
            size_t size = 0;
            size_t file_offset = 0;
        };
        std::optional<CachedReadRegion> cached_region;

        std::atomic<State> state {State::Scheduled};
        /// How many RequestState-s in HasTask state point to this Task.
        std::atomic<size_t> refcount {};
        /// Coalesced reads charge `length` once, for as long as `buf` stays pinned by any handle.
        /// 0 = not charged, 1 = `coalesce_memory` is published.
        std::atomic<uint8_t> coalesce_memory_state {0};
        MemoryUsageToken coalesce_memory;
        /// Notified when the state changes from Running to Done or Exception.
        CompletionNotification completion;
        std::exception_ptr exception;
    };

    enum class ReadMode
    {
        /// The normal mode: use reader->readBigAt, no read_mutex.
        RandomRead,
        /// Slow mode: use reader->seek and reader->next with read_mutex.
        SeekAndRead,
        /// The whole file was read into `entire_file`, no further reading required.
        EntireFileIsInMemory,
    };

    struct RangeSet
    {
        /// Pre-registered ranges. Sorted and immutable after finalizeRanges().
        std::vector<RangeState> ranges;
        /// Ranges whose `request` is still set. `releaseFinishedRequests` clears the set when this
        /// reaches zero, without rescanning the ranges once per released page.
        size_t live_requests = 0;
    };

    FormatParserSharedResourcesPtr parser_shared_resources;

    std::mutex read_mutex;
    ReadMode read_mode{};
    SeekableReadBuffer * reader = nullptr;
    PaddedPODArray<char> entire_file;

    size_t file_size{};
    bool is_local_file = false;
    size_t min_bytes_for_seek{};
    size_t bytes_per_read_task{};
    size_t coalesce_group_span_limit = 0;
    bool coalesce_group_across_gaps = false;
    uint8_t coalesce_group_for_all_ranges = 0;

    /// Total bytes read by completed tasks, and when reading started, for throughput estimation.
    std::atomic<size_t> total_bytes_read{0};
    std::chrono::steady_clock::time_point read_start_time{};

    /// Read alignment: ranges are not merged into one task across a multiple of read_alignment_stride
    /// (0 = off), unless the piece of neighbouring ranges that the cut would leave before the last
    /// multiple inside the merge is smaller than read_alignment_min_bytes. A single requested range that crosses a
    /// multiple is still read as one task. Set in init(), read-only after.
    size_t read_alignment_stride = 0;
    size_t read_alignment_min_bytes = 0;

    /// Looking a logger up by name takes a global lock, so it is done once, not for each task.
    LoggerPtr log = getLogger("ParquetPrefetcher");

    std::shared_ptr<ShutdownHelper> shutdown = std::make_shared<ShutdownHelper>();

    /// Locked when creating a Task.
    std::mutex mutex;

    /// Arenas.
    std::deque<std::unique_ptr<RequestState>> requests;
    RequestState & allocateRequest();
    /// Slots cancelled since the last release. Scanning every historical request on each page
    /// release made a long constant-page scan quadratic.
    /// `splitRange` resets the parent handle while `mutex` is held, so the cancelled-slot list
    /// uses its own mutex. Lock order is `mutex` then `cancelled_mutex`.
    std::mutex cancelled_mutex;
    std::vector<size_t> cancelled_request_slots;
    void noteCancelledRequest(size_t slot);
    std::deque<Task> tasks;
    std::deque<RangeSet> range_sets;

    std::atomic<bool> ranges_finalized {false};

    /// The chunk retained by `retainTail`: file bytes [retained_tail_start, retained_tail_end), empty if nothing
    /// is retained. Written once before any range is finalized, read-only afterwards, so needs no locking.
    PaddedPODArray<char> retained_tail;
    size_t retained_tail_start = 0;
    size_t retained_tail_end = 0;

    /// (One mutex for all tasks because it's not used frequently.)
    std::mutex exception_mutex;

    void determineReadModeAndFileSize(ReadBuffer * reader_, const ReadOptions & options);
    /// Creates and starts a Task covering this request and possibly other nearby ranges.
    ///
    /// If splitting, the request is being cancelled and replaced by a smaller range
    /// (splitAndPrefetchRange), and only subrange [subrange_start, subrange_end) needs to be read.
    void pickRangesAndCreateTaskIfNotExists(RequestState *, const PrefetchHandle &, bool splitting, size_t start_offset, size_t end_offset, std::unique_lock<std::mutex> lock);
    /// Read alignment, called with the mutex held.
    ///
    /// The results of shouldCutForAlignment for the pairs met by the walks in alignmentPieceStart, during one
    /// pickRangesAndCreateTaskIfNotExists. The key is the earlier range and the extent of the later one
    /// (the extent of the later one is not always its RangeState, because the range that starts a splitting
    /// task is smaller than its RangeState).
    using AlignmentDecisionKey = std::tuple<size_t, size_t, size_t>;
    using AlignmentDecisions = std::map<AlignmentDecisionKey, bool>;
    /// The range that starts the task, with the extents it is read with: the subrange when splitting, which is
    /// smaller than its RangeState. The read alignment has to measure the initial range with these extents.
    struct AlignmentInitialRange
    {
        size_t idx;
        size_t start;
        size_t end;
    };
    /// Limits of the read alignment decisions of one pickRangesAndCreateTaskIfNotExists. The walks and the decisions
    /// they need call each other, so the nesting is bounded by `max_depth`. The steps of all the walks of the pick are
    /// bounded by `steps_per_range` times the number of ranges of the range set that the pick works on (all the
    /// ranges of the file, or the subranges of one split): a walk over a guard window of small ranges takes a step per
    /// range, so this is not a fixed count of steps. When a limit is reached, the pick stops making
    /// cuts, so the read stays merged, as when the guard holds a merge. Without the limits, ranges that overlap a lot
    /// make the recursion as deep as their number, and the walks as long.
    struct AlignmentWalkBudget
    {
        static constexpr size_t steps_per_range = 16;
        static constexpr size_t max_depth = 64;

        explicit AlignmentWalkBudget(size_t ranges_count) : steps_left(steps_per_range * ranges_count) {}

        size_t steps_left;
        size_t depth = 0;
        bool exhausted = false;
    };
    /// Whether the task has to be cut between a pair of neighbouring ranges, see
    /// pickRangesAndCreateTaskIfNotExists. `ranges` is the sorted range set, `earlier_idx` is the index of the
    /// earlier range of the pair. The extents of the pair are passed explicitly, because the range that starts
    /// a splitting task is smaller than its RangeState.
    bool shouldCutForAlignment(const std::vector<RangeState> & ranges, const AlignmentInitialRange & initial, size_t earlier_idx, size_t earlier_start, size_t earlier_end, size_t later_start, size_t later_end, bool * skipped_small, AlignmentDecisions & decisions, AlignmentWalkBudget & budget) const;
    /// The start of the piece of neighbouring ranges that ends with the range `idx` and that would be one read
    /// if the pair after it was cut. The walk stops as soon as the start is at or before `lower_bound`, or when it
    /// meets a pair that is cut, or a range beyond the limit on the size of a task (see alignmentPieceStart in the .cpp).
    size_t alignmentPieceStart(const std::vector<RangeState> & ranges, const AlignmentInitialRange & initial, size_t idx, size_t start, size_t end, size_t lower_bound, AlignmentDecisions & decisions, AlignmentWalkBudget & budget) const;
    /// `diff` records the release of a coalesced-buffer charge when the last reference drops.
    /// Nullptr on shutdown, where that accounting is abandoned with the reader.
    static void decreaseTaskRefcount(Task * task, size_t amount, MemoryUsageDiff * diff);
    void scheduleTask(Task * task);
    Task::State runTask(Task * task);
    [[noreturn]] void rethrowException(Task * task);
};

/// Pins a pre-registered range that we may want to read.
/// Call reset to mark the range as no longer needed and subtract its memory usage from MemoryUsageDiff.
/// All handles must be destroyed before Prefetcher is destroyed.
class PrefetchHandle
{
public:
    PrefetchHandle() = default;
    PrefetchHandle(PrefetchHandle &&) noexcept;
    PrefetchHandle & operator=(PrefetchHandle &&) noexcept;

    /// Doesn't record deallocated memory in MemoryUsageDiff. Should only be called on shutdown,
    /// otherwise use reset(diff).
    ~PrefetchHandle();

    explicit operator bool() const { return request != nullptr; }

    void reset(MemoryUsageDiff * diff);

private:
    friend class Prefetcher;
    using RequestState = Prefetcher::RequestState;

    RequestState * request = nullptr;
    MemoryUsageToken memory;

    explicit PrefetchHandle(RequestState * request_);
};

}
