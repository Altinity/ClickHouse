#pragma once

#include <Common/PODArray.h>
#include <Processors/Formats/Impl/Parquet/ReadCommon.h>

#include <functional>
#include <optional>
#include <span>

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
    PrefetchHandle registerRange(size_t offset, size_t length, bool likely_to_be_used);

    /// Called at most once, after all registerRange calls and before all enqueue/getRangeData calls.
    void finalizeRanges();

    /// Replace a requested range with a set of disjoint smaller ranges contained within it.
    /// `subranges` must be sorted.
    std::vector<PrefetchHandle> splitRange(
        PrefetchHandle request, const std::vector<std::pair</*global_offset*/ size_t, /*length*/ size_t>> & subranges, bool likely_to_be_used);

    /// Kicks off background tasks to prefetch these range, if needed (if not already started, and
    /// prefetching is enabled, and handle is valid).
    /// Adds the range's memory usage to MemoryUsageDiff. Remembers memory_usage->stage so that
    /// PrefetchHandle::reset can later subtract from MemoryUsageDiff correctly.
    void startPrefetch(const std::vector<PrefetchHandle *> & requests_to_start, MemoryUsageDiff * diff);

    /// If prefetched, returns prefetched data.
    /// If prefetch in progress, waits for it to complete.
    /// If prefetch not started, reads the data right here.
    /// The returned pointer is valid as long as the PrefetchHandle is alive.
    std::span<const char> getRangeData(const PrefetchHandle & request);

    /// Pass-through read from the underlying ReadBuffer.
    /// `progress_callback` is passed to `readBigAt`: it is called as the read makes progress, and
    /// returning true cancels the read (which then fails with an "unexpected eof" exception).
    /// It is ignored by the read modes that can't report progress.
    void readSync(char * to, size_t n, size_t offset, const std::function<bool(size_t)> & progress_callback = {});

    size_t getFileSize() const { return file_size; }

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
        size_t length = 0;
        size_t task_offset = 0;
    };

    /// Range that the user wants, before coalescing. Overlapping ranges are allowed, but are not
    /// handled optimally and should be avoided when possible.
    struct RangeState
    {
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
        /// Notified when the primary read finishes (Done or Exception), or when a hedge read
        /// succeeds, whichever happens first. A waiter must check `state` and `hedge_state` to
        /// find out which one it was.
        CompletionNotification completion;
        /// Notified when the primary read receives its first byte (from the readBigAt progress
        /// callback), and unconditionally when the primary read finishes - so a waiter is always
        /// released even if the read produced no progress callback. Used by TTFB-triggered hedging
        /// (hedged_read_ttfb_threshold_ms): a hedge fires only if no first byte arrives in time.
        CompletionNotification first_byte;
        /// Set by the primary read in an IO thread while it is at the failpoint that stands for a transfer that
        /// has stalled after its first byte (`parquet_prefetcher_primary_after_first_byte_pause`). It lets a test
        /// tell the stalled task from the healthy ones (see `maybeStartHedge`). Always false in production.
        std::atomic<bool> primary_at_stall_point {false};
        std::exception_ptr exception;

        /// Hedging (tail-latency mitigation): a second read of the same range, raced against the
        /// primary. It runs in the background (see runHedge), at most once per task, and holds
        /// one reference in `refcount` until it is over, so `hedge_buf` is never freed under it.
        /// Both reads read the same bytes, so a consumer just takes the primary's `buf` if the
        /// primary succeeded, and `hedge_buf` otherwise (if the hedge succeeded).
        enum class HedgeState : UInt8
        {
            /// No hedge is running. A hedge job that the cap refused goes back here, so that a consumer that asks
            /// later can start the hedge again.
            NotStarted,
            /// The hedge job is scheduled or running. It leaves this state, and notifies `hedge_state`, when it is over.
            /// A job that is skipped by the shutdown of the reader does neither: it must not touch the task, because the
            /// prefetcher may be gone by the time it runs. No consumer waits for a hedge during a shutdown, since the
            /// shutdown is requested by the thread that reads (see `ParquetV3BlockInputFormat::resetReadBuffer`).
            Running,
            /// `hedge_buf` holds the whole range. It's immutable from now on.
            Succeeded,
            /// The hedge job is over and didn't produce data (skipped, cancelled or failed).
            NoResult,
        };
        /// Every change from Running is followed by `hedge_state.notify_all()`. A consumer that waits for the hedge
        /// waits while the state is Running, so it is woken by any outcome, and it doesn't miss a notification.
        std::atomic<HedgeState> hedge_state {HedgeState::NotStarted};
        /// Written only by the hedge job, before it sets `hedge_state` to Succeeded (release).
        /// Read by consumers only after they observe Succeeded (acquire).
        PaddedPODArray<char> hedge_buf;
        /// Set when a consumer takes data from `hedge_buf` for the first time: the hedge won, counted once.
        std::atomic<bool> hedge_win_counted {false};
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
    };

    FormatParserSharedResourcesPtr parser_shared_resources;

    std::mutex read_mutex;
    ReadMode read_mode{};
    /// Set once in determineReadModeAndFileSize(): true when `reader` reads through the in-memory
    /// page cache (`supportsReadAtRetainCells()`). Checked instead of `task->cached_region` when
    /// deciding whether to hedge, so consumers never touch `task->cached_region` while the IO
    /// thread is populating it, and page-cache reads (which deduplicate misses internally) are
    /// never hedged.
    bool supports_retain_cells = false;
    SeekableReadBuffer * reader = nullptr;
    PaddedPODArray<char> entire_file;

    size_t file_size{};
    size_t min_bytes_for_seek{};
    size_t bytes_per_read_task{};

    /// Hedged reads (tail-latency mitigation). Set in init(), read-only after. The live count of hedges
    /// is `SharedResourcesExt::hedges_inflight`, shared by the file readers of the scan and bounded by
    /// hedged_read_max_inflight (0 = no limit).
    size_t hedged_read_threshold_ms = 0;
    size_t hedged_read_ttfb_threshold_ms = 0;
    size_t hedged_read_max_bytes = 0;
    size_t hedged_read_max_inflight = 0;

    std::shared_ptr<ShutdownHelper> shutdown = std::make_shared<ShutdownHelper>();

    /// Locked when creating a Task.
    std::mutex mutex;

    /// Arenas.
    std::deque<RequestState> requests;
    std::deque<Task> tasks;
    std::deque<RangeSet> range_sets;

    std::atomic<bool> ranges_finalized {false};

    /// (One mutex for all tasks because it's not used frequently.)
    std::mutex exception_mutex;

    void determineReadModeAndFileSize(ReadBuffer * reader_, const ReadOptions & options);
    /// Creates and starts a Task covering this request and possibly other nearby ranges.
    ///
    /// If splitting, the request is being cancelled and replaced by a smaller range
    /// (splitAndPrefetchRange), and only subrange [subrange_start, subrange_end) needs to be read.
    void pickRangesAndCreateTaskIfNotExists(RequestState *, const PrefetchHandle &, bool splitting, size_t start_offset, size_t end_offset, std::unique_lock<std::mutex> lock);
    static void decreaseTaskRefcount(Task * task, size_t amount);
    void scheduleTask(Task * task);
    /// `in_io_thread` is true when called from the IO thread pool rather than inline by a consumer.
    Task::State runTask(Task * task, bool in_io_thread = false);
    [[noreturn]] void rethrowException(Task * task);

    /// Whether a slow `task` may be hedged: hedging is on, the read goes to a real (non-cached)
    /// remote file, is small enough, and there is an IO thread pool to run the hedge in.
    bool canHedge(const Task * task) const;

    /// The counter of the running hedges of the scan (the file readers that share the parser resources). Only valid if canHedge is true. The pointer keeps
    /// the counter alive, so the slots (see HedgeSlot) can outlive this Prefetcher.
    std::shared_ptr<std::atomic<size_t>> hedgeInflightCounter() const;

    /// Called by a consumer that is about to block on a running `task`. Waits for the primary
    /// read (for its first byte if hedged_read_ttfb_threshold_ms is set, to finish otherwise) for
    /// the threshold time; if it is still slow, starts a duplicate (hedged) read of the same range
    /// in the IO thread pool, to cut the tail latency. Doesn't wait for the hedge: the consumer
    /// then waits on `task->completion`, which is notified by whichever read finishes first.
    /// At most one hedge per task, at most hedged_read_max_inflight reading at a time (see runHedge).
    void maybeStartHedge(Task * task);

    /// The body of the hedge job. Takes a slot of the cap (see HedgeSlot) if the primary has not succeeded
    /// yet, and if there is one, reads the task's range into `task->hedge_buf`, and cancels the read as soon
    /// as the primary succeeds or the reader is shut down (the shutdown waits for the job). If there is
    /// no slot, the task is left to its primary read. The slot is held only while the hedge reads, not while
    /// the job waits in the queue.
    /// Releases the reference to the task that maybeStartHedge took.
    void runHedge(Task * task);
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
