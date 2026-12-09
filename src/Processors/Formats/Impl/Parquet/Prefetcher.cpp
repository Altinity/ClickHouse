#include <Processors/Formats/Impl/Parquet/Prefetcher.h>

#include <Formats/FormatParserSharedResources.h>
#include <IO/copyData.h>
#include <IO/ReadBufferFromFileBase.h>
#include <IO/SeekableReadBuffer.h>
#include <IO/WithFileSize.h>
#include <IO/WriteBufferFromVector.h>
#include <Common/Exception.h>
#include <Common/FailPoint.h>
#include <Common/ProfileEvents.h>
#include <Common/logger_useful.h>
#include <base/scope_guard.h>

#include <shared_mutex>

namespace DB::ErrorCodes
{
    extern const int INCORRECT_DATA;
    extern const int LOGICAL_ERROR;
}

namespace DB::FailPoints
{
    extern const char parquet_prefetcher_primary_read_pause[];
    extern const char parquet_prefetcher_primary_read_stall_pause[];
    extern const char parquet_prefetcher_primary_after_first_byte_pause[];
    extern const char parquet_prefetcher_hedge_job_pause[];
    extern const char parquet_prefetcher_hedge_refused_pause[];
    extern const char parquet_prefetcher_hedge_skipped_pause[];
}

namespace ProfileEvents
{
    extern const Event ParquetFetchWaitTimeMicroseconds;
    extern const Event ParquetPrefetcherReadRandomRead;
    extern const Event ParquetPrefetcherReadSeekAndRead;
    extern const Event ParquetPrefetcherReadEntireFile;
    extern const Event ParquetPrefetcherHedgedReads;
    extern const Event ParquetPrefetcherHedgedWins;
    extern const Event ParquetPrefetcherHedgedFailures;
}

namespace DB::Parquet
{

void Prefetcher::init(ReadBuffer * reader_, const ReadOptions & options, FormatParserSharedResourcesPtr parser_shared_resources_)
{
    min_bytes_for_seek = options.min_bytes_for_seek;
    bytes_per_read_task = options.bytes_per_read_task;
    hedged_read_ttfb_threshold_ms = options.format.parquet.hedged_read_ttfb_threshold_ms;
    hedged_read_max_bytes = options.format.parquet.hedged_read_max_bytes;
    hedged_read_max_inflight = options.format.parquet.hedged_read_max_inflight;
    parser_shared_resources = parser_shared_resources_;
    determineReadModeAndFileSize(reader_, options);
    range_sets.resize(1);
}

void Prefetcher::shutdownTasks()
{
    shutdown->shutdown();
}

Prefetcher::~Prefetcher()
{
    shutdownTasks();

    /// Assert that all PrefetchHandle-s were destroyed.
    chassert(std::all_of(requests.begin(), requests.end(), [](const RequestState & req)
    {
        return req.state.load(std::memory_order_relaxed) == RequestState::State::Cancelled;
    }));
}

void Prefetcher::determineReadModeAndFileSize(ReadBuffer * reader_, const ReadOptions & options)
{
    /// `input_format_allow_seeks`. When seeks are disallowed we read the whole file sequentially
    /// below instead of fetching the footer and the needed column ranges.
    if (options.format.seekable_read)
    {
        bool has_file_size = isBufferWithFileSize(*reader_);
        auto * seekable = dynamic_cast<SeekableReadBuffer *>(reader_);
        if (has_file_size && seekable)
        {
            if (seekable->supportsReadAt())
            {
                reader = seekable;
                read_mode = ReadMode::RandomRead;
                supports_retain_cells = seekable->supportsReadAtRetainCells();
            }
            else if (seekable->checkIfActuallySeekable())
            {
                reader = seekable;
                read_mode = ReadMode::SeekAndRead;
            }

            if (reader)
            {
                file_size = getFileSizeFromReadBuffer(*seekable);
                if (auto * file_buf = dynamic_cast<ReadBufferFromFileBase *>(seekable))
                {
                    size_t view_offset = 0;
                    is_local_file = file_buf->isRegularLocalFile(&view_offset);
                }
            }
        }
    }

    if (!reader)
    {
        /// Avoid loading the whole file if it's clearly not a parquet file.
        constexpr std::string_view expected_prefix = "PAR1";
        if (!reader_->eof() && reader_->available() >= expected_prefix.size() &&
            memcmp(reader_->position(), expected_prefix.data(), expected_prefix.size()) != 0)
        {
            throw Exception(ErrorCodes::INCORRECT_DATA, "Not a Parquet file (wrong magic bytes at the start)");
        }

        WriteBufferFromVector<PaddedPODArray<char>> out(entire_file);
        copyData(*reader_, out);
        out.finalize();

        read_mode = ReadMode::EntireFileIsInMemory;
        file_size = entire_file.size();
    }
}

void Prefetcher::readSync(char * to, size_t n, size_t offset, const std::function<bool(size_t)> & progress_callback)
{
    if (offset > file_size || n > file_size - offset)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "File read out of bounds: offset {}, length {}, file size {}", offset, n, file_size);

    size_t nread = 0;
    switch (read_mode)
    {
        case ReadMode::RandomRead:
            nread = reader->readBigAt(to, n, offset, progress_callback);
            ProfileEvents::increment(ProfileEvents::ParquetPrefetcherReadRandomRead);
            break;
        case ReadMode::SeekAndRead:
        {
            std::lock_guard lock(read_mutex);
            // Seeking to a position above a previous setReadUntilPosition() confuses some of the
            // ReadBuffer implementations.
            reader->setReadUntilEnd();
            reader->seek(offset, SEEK_SET);
            reader->setReadUntilPosition(offset + n);
            nread = reader->readBig(to, n);
            ProfileEvents::increment(ProfileEvents::ParquetPrefetcherReadSeekAndRead);
            break;
        }
        case ReadMode::EntireFileIsInMemory:
            memcpy(to, entire_file.data() + offset, n);
            nread = n;
            ProfileEvents::increment(ProfileEvents::ParquetPrefetcherReadEntireFile);
            break;
    }
    if (nread != n)
        throw Exception(ErrorCodes::INCORRECT_DATA, "Unexpected eof: offset {}, length {}, bytes read {}, expected file size {}", offset, n, nread, file_size);
}

PrefetchHandle Prefetcher::registerRange(size_t offset, size_t length, bool likely_to_be_used)
{
    chassert(!ranges_finalized.load(std::memory_order_relaxed));
    if (offset > file_size || length > file_size - offset)
        throw Exception(ErrorCodes::INCORRECT_DATA, "Range out of bounds: offset {}, length {}, file size {}", offset, length, file_size);
    RequestState & req = requests.emplace_back();
    req.length = length;
    req.allow_incidental_read.store(likely_to_be_used || length < min_bytes_for_seek, std::memory_order_relaxed);
    range_sets[0].ranges.push_back(RangeState {.request = &req, .start = offset, .end = offset + length});
    return PrefetchHandle(&req);
}

void Prefetcher::finalizeRanges()
{
    bool already_finalized = ranges_finalized.exchange(true);  /// NOLINT(clang-analyzer-deadcode.DeadStores)
    chassert(!already_finalized);
    auto & ranges = range_sets[0].ranges;
    std::sort(ranges.begin(), ranges.end(), [](const RangeState & a, const RangeState & b)
        {
            return a.start < b.start;
        });
    for (size_t i = 0; i < ranges.size(); ++i)
    {
        RequestState * req = ranges[i].request;
        const auto s = req->state.load(std::memory_order_relaxed);
        if (s == RequestState::State::HasRange)
            req->range_idx = i;
        else
            chassert(s == RequestState::State::Cancelled);
    }
}

void Prefetcher::startPrefetch(const std::vector<PrefetchHandle *> & requests_to_start, MemoryUsageDiff * diff)
{
    chassert(ranges_finalized.load(std::memory_order_relaxed));

    /// Allow the requested ranges can be coalesced with each other even if they're longer than
    /// min_bytes_for_seek.
    for (const PrefetchHandle * handle : requests_to_start)
        if (*handle)
            handle->request->allow_incidental_read.store(true, std::memory_order_relaxed);

    for (PrefetchHandle * handle : requests_to_start)
    {
        if (!*handle)
            continue;
        RequestState * req = handle->request;
        chassert(req);
        pickRangesAndCreateTaskIfNotExists(req, *handle, /*splitting=*/ false, 0, 0, std::unique_lock(mutex));
        chassert(req->state.load(std::memory_order_relaxed) == RequestState::State::HasTask);
        const Task * task = req->task;

        if (!handle->memory)
        {
            size_t memory_usage = static_cast<size_t>(static_cast<double>(req->length) * task->memory_amplification);
            handle->memory = MemoryUsageToken(memory_usage, diff);
        }
    }
}

std::vector<PrefetchHandle> Prefetcher::splitRange(
    PrefetchHandle request, const std::vector<std::pair</*global_offset*/ size_t, /*length*/ size_t>> & subranges, bool likely_to_be_used)
{
    chassert(ranges_finalized.load(std::memory_order_relaxed));
    chassert(std::is_sorted(subranges.begin(), subranges.end()));
    chassert(!subranges.empty());
    chassert(!request.memory); // prefetch not requested

    RequestState * parent_req = request.request;
    std::vector<PrefetchHandle> out_handles;

    {
        std::unique_lock lock(mutex);

        /// Allocate RequestState-s.
        out_handles.reserve(subranges.size());
        for (size_t i = 0; i < subranges.size(); ++i)
            out_handles.push_back(PrefetchHandle(&requests.emplace_back()));

        if (parent_req->state.load(std::memory_order_relaxed) == RequestState::State::HasRange)
        {
            auto & ranges = range_sets[parent_req->range_set_idx].ranges;
            const auto & range = ranges.at(parent_req->range_idx);

            size_t subrange_start = UINT64_MAX;
            size_t subrange_end = 0;
            for (const auto & [start, length] : subranges)
            {
                /// `start > range.end` has to be checked separately: `range.end - start` would
                /// underflow and let a subrange past the end of the range through.
                if (start < range.start || start > range.end || length > range.end - start)
                    throw Exception(ErrorCodes::INCORRECT_DATA, "Subrange out of bounds: [{}, {}) not in [{}, {})", start, start + length, range.start, range.end);
                subrange_start = std::min(subrange_start, start);
                subrange_end = std::max(subrange_end, start + length);
            }

            /// If the request is already short, don't split it, and try to coalesce with other ranges.
            if (range.length() < min_bytes_for_seek)
            {
                pickRangesAndCreateTaskIfNotExists(parent_req, request, /*splitting=*/ true, subrange_start, subrange_end, std::move(lock));
            }
            else
            {
                /// Normal case: actually split the range.
                ///
                /// We put the split ranges into a new universe instead of inserting into the middle
                /// of the existing RangeSet. This allows us to use a sorted array instead of a slow
                /// tree (e.g. std::map), but introduces a limitation: ranges produced by a split can only
                /// be coalesced among each other, not with other ranges (non-split ranges or ranges from
                /// other splits). (I just guessed that this would be a better tradeoff, didn't benchmark it.)
                size_t new_range_set_idx = range_sets.size();
                auto & new_ranges = range_sets.emplace_back().ranges;
                new_ranges.reserve(subranges.size());
                for (size_t i = 0; i < subranges.size(); ++i)
                {
                    const auto [start, length] = subranges[i];
                    RequestState * req = out_handles[i].request;
                    req->state.store(RequestState::State::HasRange, std::memory_order_relaxed);
                    req->allow_incidental_read.store(likely_to_be_used || length < min_bytes_for_seek);
                    req->range_set_idx = new_range_set_idx;
                    req->range_idx = i;
                    req->length = length;

                    RangeState & r = new_ranges.emplace_back();
                    r.start = start;
                    r.end = start + length;
                    r.request = req;
                }

                request.reset(/*diff=*/ nullptr);
                return out_handles;
            }
        }
    } // unlock mutex

    chassert(parent_req->state.load(std::memory_order_relaxed) == RequestState::State::HasTask);
    Task * task = parent_req->task;

    /// The parent range was already coalesced into a task, so the check above was skipped. Validate
    /// against the task instead, before touching refcount or RequestState-s: `task_offset` below is
    /// otherwise unchecked and getRangeData would hand out a span outside the task's buffer.
    size_t task_end = task->offset + task->length;
    for (const auto & [start, length] : subranges)
        if (start < task->offset || start > task_end || length > task_end - start)
            throw Exception(ErrorCodes::INCORRECT_DATA, "Subrange out of bounds: [{}, {}) not in read task [{}, {})", start, start + length, task->offset, task_end);

    task->refcount.fetch_add(subranges.size());

    for (size_t i = 0; i < subranges.size(); ++i)
    {
        RequestState * req = out_handles[i].request;
        req->state.store(RequestState::State::HasTask, std::memory_order_relaxed);
        req->task = task;
        req->length = subranges[i].second;
        req->task_offset = subranges[i].first - task->offset;
    }

    request.reset(/*diff=*/ nullptr);
    return out_handles;
}

void Prefetcher::pickRangesAndCreateTaskIfNotExists(RequestState * initial_req, const PrefetchHandle &, bool splitting, size_t start_offset, size_t end_offset, std::unique_lock<std::mutex> lock)
{
    chassert(lock.owns_lock());

    /// Re-check state after locking mutex.
    switch (initial_req->state.load(std::memory_order_acquire))
    {
        case RequestState::State::Cancelled: // impossible, we hold a PrefetchHandle
            chassert(false);
            break;
        case RequestState::State::HasRange:
            break;
        case RequestState::State::HasTask:
            /// Another thread created a task while we were locking the mutex.
            return;
    }
    size_t range_set_idx = initial_req->range_set_idx;
    size_t range_idx = initial_req->range_idx;
    auto & ranges = range_sets.at(range_set_idx).ranges;
    chassert(ranges.at(range_idx).request == initial_req);
    if (!splitting)
    {
        start_offset = ranges[range_idx].start;
        end_offset = ranges[range_idx].end;
    }

    /// Try to extend the task's range in both directions to cover more request ranges, as long
    /// as gaps between them are shorter than min_bytes_for_seek.

    size_t start_idx = range_idx;
    size_t end_idx = range_idx + 1;
    size_t total_length_of_covered_ranges = end_offset - start_offset;

    /// Go left.
    size_t initial_offset = start_offset;
    for (size_t idx = range_idx; idx > 0; --idx)
    {
        const RangeState & r = ranges[idx - 1];
        if (r.end + min_bytes_for_seek <= start_offset || // short gap
            r.start + bytes_per_read_task <= initial_offset || // task not too big
            !r.request->allow_incidental_read.load(std::memory_order_relaxed)) // range wants to be coalesced
            break;

        const auto s = r.request->state.load(std::memory_order_relaxed);
        if (s == RequestState::State::HasRange)
        {
            /// Include this range in the task.
            start_idx = idx - 1;
            total_length_of_covered_ranges += r.length();
            start_offset = std::min(start_offset, r.start);
            /// A range found to the left may extend past the current end (e.g. when ranges
            /// share the same start offset but have different lengths, and the sort placed
            /// the longer range first). We must extend end_offset to cover it.
            end_offset = std::max(end_offset, r.end);
        }
        else if (s != RequestState::State::Cancelled)
        {
            /// Range already has a task. No need to scan further, the other task already did that.
            chassert(s == RequestState::State::HasTask);
            break;
        }
        else
        {
            /// Keep going past a cancelled range, but don't update start_idx/start_offset until we
            /// hit a non-cancelled range.
        }
    }

    /// Go right.
    initial_offset = end_offset;
    for (size_t idx = range_idx + 1; idx < ranges.size(); ++idx)
    {
        const RangeState & r = ranges[end_idx];
        if (end_offset + min_bytes_for_seek <= r.start ||
            initial_offset + bytes_per_read_task <= r.end ||
            !r.request->allow_incidental_read.load(std::memory_order_relaxed))
            break;

        const auto s = r.request->state.load(std::memory_order_relaxed);
        if (s == RequestState::State::HasRange)
        {
            end_idx = idx + 1;
            total_length_of_covered_ranges += r.length();
            end_offset = std::max(end_offset, r.end);
            /// (This currently doesn't do anything because ranges are sorted by `start`, but why not.)
            start_offset = std::min(start_offset, r.start);
        }
        else if (s != RequestState::State::Cancelled)
        {
            chassert(s == RequestState::State::HasTask);
            break;
        }
    }

    /// Create task.
    Task & task = tasks.emplace_back();
    task.offset = start_offset;
    task.length = end_offset - task.offset;
    task.memory_amplification = 1. * static_cast<double>(task.length) / static_cast<double>(total_length_of_covered_ranges);
    size_t initial_refcount = end_idx - start_idx + 1;
    task.refcount.store(initial_refcount);

    size_t actual_refcount = 0;
    for (size_t idx = start_idx; idx < end_idx; ++idx)
    {
        const RangeState & range = ranges[idx];
        RequestState * req = range.request;
        req->task = &task;
        req->task_offset = range.start - task.offset;

        RequestState::State s = RequestState::State::HasRange;
        if (req->state.compare_exchange_strong(s, RequestState::State::HasTask))
            actual_refcount += 1;
        else
            chassert(s == RequestState::State::Cancelled);
    }

    chassert(actual_refcount > 0);
    decreaseTaskRefcount(&task, initial_refcount - actual_refcount);

    lock.unlock();

    scheduleTask(&task);
}

void Prefetcher::decreaseTaskRefcount(Task * task, size_t amount)
{
    size_t c = task->refcount.fetch_sub(amount, std::memory_order_acq_rel);
    chassert(c >= amount);
    if (c != amount)
        return;

    if (task->state.exchange(Task::State::Deallocated) != Task::State::Running)
    {
        task->buf = {};
        task->cached_region.reset();
        task->hedge_buf = {}; // the hedge job (if any) holds a reference too, so it's over by now
    }
}

void Prefetcher::scheduleTask(Task * task)
{
    if (parser_shared_resources && !parser_shared_resources->io_runner.isDisabled())
        parser_shared_resources->io_runner([this, task, _shutdown = shutdown]
            {
                std::shared_lock shutdown_lock(*_shutdown, std::try_to_lock);
                if (!shutdown_lock.owns_lock())
                    return;
                runTask(task, /*in_io_thread=*/ true);
            });
}

bool Prefetcher::canHedge(const Task * task) const
{
    /// The hedge runs in the IO thread pool, so it can't be started without one. In Manual mode
    /// nobody would pick it up, and with no runner there's no concurrency at all.
    /// Page-cache reads (`supports_retain_cells`) are excluded up front: checking
    /// `task->cached_region` here would race with `runTask` writing it on the IO thread, and a
    /// duplicate `readBigAt` through `PageCache::getOrSet` would block on the primary's insert
    /// token instead of racing S3.
    return hedged_read_ttfb_threshold_ms > 0
        && read_mode == ReadMode::RandomRead && !supports_retain_cells
        && parser_shared_resources && parser_shared_resources->io_runner.getMode() == ThreadPoolCallbackRunnerFast::Mode::ThreadPool
        && parser_shared_resources->opaque
        && task->length > 0
        && (hedged_read_max_bytes == 0 || task->length <= hedged_read_max_bytes);
}

void Prefetcher::maybeStartHedge(Task * task)
{
    /// A task serves many ranges, so many consumers may come here. Only one of them hedges it, and the others
    /// have nothing to do: they must not wait for the threshold once more.
    if (task->hedge_state.load(std::memory_order_acquire) != Task::HedgeState::NotStarted)
        return;

    /// Wait for the primary's FIRST BYTE (`first_byte` is also notified on completion, so a finished primary releases
    /// us too). This hedges a stalled connection without hedging a slow-but-progressing large transfer.
    if (task->first_byte.wait_for(hedged_read_ttfb_threshold_ms))
    {
        /// The first byte has arrived, and the transfer goes on (or has stalled): this is a decision not to hedge.
        /// It is visible from here on, so a test needs no wait to know that the decision was made.
        if (task->primary_at_stall_point.load(std::memory_order_acquire))
            FailPointInjection::pauseFailPoint(FailPoints::parquet_prefetcher_hedge_skipped_pause);
        return;
    }

    /// Another consumer of the task may have started the hedge while we were waiting.
    if (task->hedge_state.load(std::memory_order_acquire) != Task::HedgeState::NotStarted)
        return;

    /// Primary is slow. Only one consumer hedges a given task. (Checked above too, to avoid a useless job; this
    /// is the check that decides, when two consumers get here together.)
    /// The cost cap (`SharedResourcesExt::hedges_inflight`) is applied by the job, when it is about to read: a job that sits in the
    /// queue behind other jobs, and finds that its primary has finished by the time it runs, must not hold
    /// a slot meanwhile and make the hedges of other tasks wait for nothing.
    auto expected = Task::HedgeState::NotStarted;
    if (!task->hedge_state.compare_exchange_strong(expected, Task::HedgeState::Running))
        return;

    /// The job keeps the task alive. Taking the reference here is safe because the calling consumer
    /// owns a PrefetchHandle for this task.
    task->refcount.fetch_add(1, std::memory_order_acq_rel);

    try
    {
        parser_shared_resources->io_runner([this, task, _shutdown = shutdown]
            {
                /// Skipped by the shutdown: the job returns without touching the task (see `Task::HedgeState`).
                std::shared_lock shutdown_lock(*_shutdown, std::try_to_lock);
                if (!shutdown_lock.owns_lock())
                    return;
                runHedge(task);
            });
    }
    catch (...)
    {
        /// The job will never run. Undo everything, so that nobody waits for it, and let the error out.
        task->hedge_state.store(Task::HedgeState::NoResult, std::memory_order_release);
        task->hedge_state.notify_all();
        decreaseTaskRefcount(task, 1);
        throw;
    }
}

void Prefetcher::runHedge(Task * task)
{
    bool ok = false;
    /// The cap was reached while the primary was still running. Then no hedge runs, and the state goes back to
    /// NotStarted, so that a consumer that asks later can start one.
    bool refused_by_cap = false;
    try
    {
        /// If the primary has succeeded while the job was waiting for a thread, there's nothing to hedge.
        /// Cost cap: bound concurrent hedges so a slow region can't double all traffic. The cap is for all the
        /// file readers that share the resources of the scan, 0 means no limit. The slot is held for as long as
        /// the hedge reads, and released wherever this block is left. When the cap is reached, the primary read
        /// is left to finish alone for now.
        std::atomic<size_t> & inflight = static_cast<SharedResourcesExt *>(parser_shared_resources->opaque.get())->hedges_inflight;
        bool slot = false;
        SCOPE_EXIT(
            if (slot)
                inflight.fetch_sub(1, std::memory_order_acq_rel);
        );
        if (task->state.load(std::memory_order_acquire) != Task::State::Done)
        {
            /// Count first and check after, so that two concurrent jobs can't both take the last slot.
            /// A job that is over the cap gives its count back at once.
            const size_t previous = inflight.fetch_add(1, std::memory_order_acq_rel);
            refused_by_cap = hedged_read_max_inflight > 0 && previous >= hedged_read_max_inflight;
            if (refused_by_cap)
                inflight.fetch_sub(1, std::memory_order_acq_rel);
            else
                slot = true;
        }

        if (slot)
        {
            ProfileEvents::increment(ProfileEvents::ParquetPrefetcherHedgedReads);

            /// Stands for a hedge that is slow to start: it holds its slot, but has not read anything yet.
            FailPointInjection::pauseFailPoint(FailPoints::parquet_prefetcher_hedge_job_pause);
        }

        /// (The primary may have succeeded while the hedge was paused.)
        if (slot && task->state.load(std::memory_order_acquire) != Task::State::Done)
        {
            /// Memory: not charged to the reader's `MemoryUsageToken` (it belongs to a batch and can only be
            /// charged by the thread that owns the batch, not from here). The cap limits the hedges that read at once,
            /// not this buffer: it is kept until the task is released, which is after its last consumer. So the buffers
            /// of the finished hedges of the tasks that are still alive are not bounded by the cap.
            task->hedge_buf.resize(task->length);
            /// Give up as soon as the primary succeeds, nobody needs this read anymore. (If the primary failed,
            /// we are the only hope, so keep going. The state can't be Deallocated: we hold a reference.)
            /// Give up when the reader is being shut down too: `shutdown` waits for this job, and nobody is
            /// going to use the result.
            readSync(task->hedge_buf.data(), task->length, task->offset, [this, task](size_t)
                {
                    return task->state.load(std::memory_order_acquire) == Task::State::Done || shutdown->shutdown_requested();
                });
            ok = true;
        }
    }
    catch (...)
    {
        /// A hedge is best effort, the primary read decides how the task ends. It's expected to fail
        /// when cancelled because the primary succeeded or the reader is shut down; that is not a failure.
        /// Anything else is one, and it must be visible: count it, and log it.
        if (task->state.load(std::memory_order_acquire) != Task::State::Done && !shutdown->shutdown_requested())
        {
            ProfileEvents::increment(ProfileEvents::ParquetPrefetcherHedgedFailures);
            tryLogCurrentException(getLogger("ParquetPrefetcher"), "Hedged read failed, relying on the primary read");
        }
    }

    if (ok)
    {
        /// (Whether the hedge was useful is not known yet: the primary may be finishing right now, and a
        /// consumer that prefers its result never looks at `hedge_buf`. The win is counted in `getRangeData`,
        /// where a consumer actually takes the hedge's data.)
        task->hedge_state.store(Task::HedgeState::Succeeded, std::memory_order_release);
        task->hedge_state.notify_all();
        /// Wake the consumers that wait for the primary. If the primary has finished already, they
        /// are awake and prefer its result; if it fails later, they'll find the hedge result.
        task->completion.notify();
    }
    else
    {
        task->hedge_buf = {};
        task->hedge_state.store(refused_by_cap ? Task::HedgeState::NotStarted : Task::HedgeState::NoResult, std::memory_order_release);
        task->hedge_state.notify_all();
        /// The refusal is visible from here on, so a test can start the next consumer at a known point.
        if (refused_by_cap)
            FailPointInjection::pauseFailPoint(FailPoints::parquet_prefetcher_hedge_refused_pause);
    }

    /// Must be the last access to the task. May free the buffers if all consumers are gone.
    decreaseTaskRefcount(task, 1);
}

std::span<const char> Prefetcher::getRangeData(const PrefetchHandle & request)
{
    const RequestState * req = request.request;
    chassert(req->state == RequestState::State::HasTask);
    Task * task = req->task;
    Task::State s = task->state.load(std::memory_order_acquire);
    if (s == Task::State::Scheduled || s == Task::State::Running)
    {
        Stopwatch wait_time;

        if (s == Task::State::Scheduled)
        {
            s = runTask(task);
            chassert(s != Task::State::Scheduled);
        }

        if (s == Task::State::Running) // (not `else`, the runTask above may return Running)
        {
            /// Hedging: if the primary read hasn't finished within the threshold, start a duplicate
            /// read in the background to cut the S3 GET tail. We keep waiting for whichever read
            /// finishes first, so a slow hedge can't hold us back once the primary is done.
            if (canHedge(task))
                maybeStartHedge(task);

            task->completion.wait();
            s = task->state.load(std::memory_order_acquire);
        }

        ProfileEvents::increment(ProfileEvents::ParquetFetchWaitTimeMicroseconds, wait_time.elapsedMicroseconds());
    }

    /// The primary's result is preferred. Otherwise the hedge may have delivered the data: either the
    /// primary is still running, or it has failed (then wait for the hedge, it's the last hope).
    bool use_hedge = false;
    if (s != Task::State::Done)
    {
        if (s == Task::State::Exception)
        {
            /// The primary failed, so a hedge that is running is the last hope: wait for its outcome. A hedge refused by
            /// the cap goes back to NotStarted, which ends the wait too: there is no data to wait for then.
            while (task->hedge_state.load(std::memory_order_acquire) == Task::HedgeState::Running)
                task->hedge_state.wait(Task::HedgeState::Running, std::memory_order_acquire);
        }
        use_hedge = task->hedge_state.load(std::memory_order_acquire) == Task::HedgeState::Succeeded;
        if (!use_hedge)
        {
            if (s == Task::State::Exception)
                rethrowException(task);
            throw Exception(ErrorCodes::LOGICAL_ERROR, "Read task [{}, {}) woke up its consumer in state {} without a result",
                task->offset, task->offset + task->length, static_cast<int>(s));
        }
    }

    /// Both `buf` and `cached_region` below cover at least [task->offset, task->offset + task->length).
    /// Checked instead of asserted: handing out a span past the end would be a segfault in release builds.
    if (req->task_offset > task->length || req->length > task->length - req->task_offset)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Prefetched range [{}, {}) is outside its read task [{}, {})",
            task->offset + req->task_offset, task->offset + req->task_offset + req->length, task->offset, task->offset + task->length);

    if (use_hedge)
    {
        chassert(task->hedge_buf.size() == task->length);
        /// A win is a hedge whose data a consumer used. Once per task, however many ranges it serves.
        if (!task->hedge_win_counted.exchange(true, std::memory_order_relaxed))
            ProfileEvents::increment(ProfileEvents::ParquetPrefetcherHedgedWins);
        return std::span(task->hedge_buf.data() + req->task_offset, req->length);
    }

    if (task->cached_region.has_value())
    {
        /// Zero-copy path: serve data directly from cache cells.
        size_t req_file_offset = task->offset + req->task_offset;

        const auto & r = task->cached_region.value();
        chassert(r.file_offset <= req_file_offset);
        chassert(r.file_offset + r.size >= req_file_offset + req->length);

        size_t offset_in_region = req_file_offset - r.file_offset;

        return std::span(r.data + offset_in_region, req->length);
    }

    chassert(req->task_offset + req->length <= task->buf.size());
    return std::span(task->buf.data() + req->task_offset, req->length);
}

Prefetcher::Task::State Prefetcher::runTask(Task * task, bool in_io_thread)
{
    auto s = Task::State::Scheduled;
    if (!task->state.compare_exchange_strong(s, Task::State::Running))
        return s;
    auto final_state = Task::State::Done;
    try
    {
        /// Stands for a stalled primary read. Not for the reads that a consumer runs inline: it would
        /// block the consumer itself, and there would be nobody to hedge.
        if (in_io_thread)
        {
            /// (The names are made once: the function takes a `String`, and this is called for every read.)
            static const String pause_failpoint_name = FailPoints::parquet_prefetcher_primary_read_pause;
            static const String stall_failpoint_name = FailPoints::parquet_prefetcher_primary_read_stall_pause;
            FailPointInjection::pauseFailPoint(pause_failpoint_name);
            /// The same, for every such read, not only for the first one: a test that needs several consumers to
            /// want a hedge at once cannot count on the reads of the other files being slow by themselves.
            FailPointInjection::pauseFailPoint(stall_failpoint_name);
        }

        /// When the reader supports zero-copy cached reads, get retained cache cells
        /// instead of allocating a buffer and copying data into it.
        if (supports_retain_cells && task->length > 0)
        {
            auto cached_regions = reader->readBigAtRetainCells(task->length, task->offset);
            chassert(!cached_regions.empty());

            if (cached_regions.size() == 1)
            {
                /// We got lucky and the Task's range is all in one cache cell. Zero-copy it.
                auto & cr = cached_regions[0];
                task->cached_region = Task::CachedReadRegion{
                    .handle = std::move(cr.handle),
                    .data = cr.data,
                    .size = cr.size,
                    .file_offset = cr.file_offset,
                };
            }
            else
            {
                /// If the data spans multiple cache blocks, pre-assemble it into task->buf now
                /// (on the single-threaded producer side) to avoid a data race in getRangeData,
                /// where multiple consumer threads could try to lazily populate task->buf concurrently.
                if (cached_regions.size() > 1)
                {
                    task->buf.resize(task->length);
                    size_t copied = 0;
                    for (const auto & region : cached_regions)
                    {
                        memcpy(task->buf.data() + copied, region.data, region.size);
                        copied += region.size;
                    }
                    chassert(copied == task->length);
                }
            }

            ProfileEvents::increment(ProfileEvents::ParquetPrefetcherReadRandomRead);
        }
        else
        {
            task->buf.resize(task->length);
            /// First-byte signal for TTFB-triggered hedging: the underlying read reports the first byte as
            /// soon as it arrives (readers that don't report progress leave it to the end of the read).
            /// notify() is idempotent, so firing on every progress step is fine.
            /// The return value is a cancel flag: once a hedge has delivered the data, nobody needs this read, so it
            /// stops at its next progress step (it is over with an exception then, which nobody sees: the consumers
            /// use the hedge, and `Succeeded` is final). A read that is stalled before its first byte has no
            /// progress step, and runs until the request ends.
            /// Only a read that can be hedged needs it. For the others it would be a cost for nothing: a
            /// reader that gets a callback splits off the first byte as a read of its own.
            std::function<bool(size_t)> progress_callback;
            if (canHedge(task))
            {
                progress_callback = [task, in_io_thread](size_t)
                {
                    /// Stands for a transfer that has started and then stalls. (The name is made once: the
                    /// function takes a `String`, and this is called for every chunk of every read.)
                    if (in_io_thread)
                    {
                        /// Set before the first byte is reported, so that a consumer released by it sees the flag.
                        task->primary_at_stall_point.store(true, std::memory_order_release);
                        task->first_byte.notify();
                        static const String failpoint_name = FailPoints::parquet_prefetcher_primary_after_first_byte_pause;
                        FailPointInjection::pauseFailPoint(failpoint_name);
                        task->primary_at_stall_point.store(false, std::memory_order_release);
                    }
                    else
                    {
                        task->first_byte.notify();
                    }
                    return task->hedge_state.load(std::memory_order_acquire) == Task::HedgeState::Succeeded;
                };
            }
            readSync(task->buf.data(), task->length, task->offset, progress_callback);
        }
    }
    catch (...)
    {
        final_state = Task::State::Exception;
        std::lock_guard lock(exception_mutex);
        task->exception = std::current_exception();
    }

    s = Task::State::Running;
    if (task->state.compare_exchange_strong(s, final_state))
    {
        s = final_state;
    }
    else
    {
        chassert(s == Task::State::Deallocated);
        task->buf = {};
        task->cached_region.reset();
        task->hedge_buf = {};
    }

    /// Release TTFB waiters too, in case the read produced no progress callback (or took the cached
    /// / split path): a finished primary must never leave a hedge waiting on first_byte.
    task->first_byte.notify();
    task->completion.notify();

    return s;
}

void Prefetcher::rethrowException(Task * task)
{
    std::lock_guard lock(exception_mutex);
    /// Each waiter gets a private copy so callers can safely mutate it (addMessage())
    std::rethrow_exception(copyMutableException(task->exception));
}

PrefetchHandle::PrefetchHandle(RequestState * request_) : request(request_) {}

PrefetchHandle::PrefetchHandle(PrefetchHandle && rhs) noexcept
{
    *this = std::move(rhs);
}

PrefetchHandle & PrefetchHandle::operator=(PrefetchHandle && rhs) noexcept
{
    // Shouldn't assign to nonempty handles because deallocation wouldn't be recorded in MemoryUsageDiff.
    chassert(!memory);

    reset(nullptr);
    request = std::exchange(rhs.request, nullptr);
    return *this;
}

PrefetchHandle::~PrefetchHandle()
{
    reset(nullptr);
}

void PrefetchHandle::reset(MemoryUsageDiff * diff)
{
    if (!request)
        return;

    if (diff)
        memory.reset(diff);

    if (request->state.exchange(RequestState::State::Cancelled) == RequestState::State::HasTask)
        Prefetcher::decreaseTaskRefcount(request->task, 1);

    request = nullptr;
}

}
