#include <Processors/Formats/Impl/Parquet/Prefetcher.h>

#include <Formats/FormatParserSharedResources.h>
#include <IO/copyData.h>
#include <IO/ReadBufferFromFileBase.h>
#include <IO/SeekableReadBuffer.h>
#include <IO/WithFileSize.h>
#include <IO/WriteBufferFromVector.h>
#include <Common/Exception.h>
#include <Common/ProfileEvents.h>
#include <Common/logger_useful.h>

#include <optional>
#include <shared_mutex>

namespace DB::ErrorCodes
{
    extern const int INCORRECT_DATA;
    extern const int LOGICAL_ERROR;
}

namespace ProfileEvents
{
    extern const Event ParquetFetchWaitTimeMicroseconds;
    extern const Event ParquetPrefetcherReadRandomRead;
    extern const Event ParquetPrefetcherReadSeekAndRead;
    extern const Event ParquetPrefetcherReadEntireFile;
    extern const Event ParquetPrefetcherPartAlignedTasks;
    extern const Event ParquetPrefetcherAlignmentSkippedSmall;
    extern const Event ParquetPrefetcherAlignmentWalkLimited;
    extern const Event ParquetPrefetcherServedFromRetainedTail;
}

namespace DB::Parquet
{

void Prefetcher::init(ReadBuffer * reader_, const ReadOptions & options, FormatParserSharedResourcesPtr parser_shared_resources_)
{
    min_bytes_for_seek = options.min_bytes_for_seek;
    bytes_per_read_task = options.bytes_per_read_task;
    read_alignment_stride = options.format.parquet.read_alignment_bytes;
    read_alignment_min_bytes = options.format.parquet.read_alignment_min_bytes;
    parser_shared_resources = parser_shared_resources_;
    determineReadModeAndFileSize(reader_, options);
    range_sets.resize(1);
    read_start_time = std::chrono::steady_clock::now();
}

double Prefetcher::averageThroughputBytesPerSec() const
{
    double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - read_start_time).count();
    size_t bytes = total_bytes_read.load(std::memory_order_relaxed);
    /// Too little read / too little time elapsed to estimate: report "unknown". The caller then bounds
    /// the prefetch by `bootstrap_prefetch_bytes` instead of by the throughput.
    if (seconds < throughput_estimate_min_seconds || bytes < throughput_estimate_min_bytes)
        return 0;
    return static_cast<double>(bytes) / seconds;
}

void Prefetcher::shutdownTasks()
{
    shutdown->shutdown();
}

Prefetcher::~Prefetcher()
{
    shutdownTasks();

    /// Assert that all PrefetchHandle-s were destroyed.
    chassert(std::all_of(requests.begin(), requests.end(), [](const std::unique_ptr<RequestState> & req)
    {
        return !req || req->state.load(std::memory_order_relaxed) == RequestState::State::Cancelled;
    }));
}

Prefetcher::RequestState & Prefetcher::allocateRequest()
{
    requests.push_back(std::make_unique<RequestState>());
    RequestState & req = *requests.back();
    req.request_slot = requests.size() - 1;
    req.owner = this;
    return req;
}

void Prefetcher::noteCancelledRequest(size_t slot)
{
    std::lock_guard lock(cancelled_mutex);
    cancelled_request_slots.push_back(slot);
}

void Prefetcher::releaseFinishedRequests()
{
    std::lock_guard lock(mutex);
    std::vector<size_t> cancelled;
    {
        std::lock_guard cancelled_lock(cancelled_mutex);
        cancelled.swap(cancelled_request_slots);
    }

    std::vector<size_t> still_running;
    for (size_t slot_idx : cancelled)
    {
        if (slot_idx >= requests.size() || !requests[slot_idx])
            continue;
        RequestState & req = *requests[slot_idx];
        if (req.state.load(std::memory_order_relaxed) != RequestState::State::Cancelled)
            continue;
        if (req.task)
        {
            const auto task_state = req.task->state.load(std::memory_order_acquire);
            if (task_state == Task::State::Scheduled || task_state == Task::State::Running)
            {
                still_running.push_back(slot_idx);
                continue;
            }
        }
        const size_t range_set_idx = req.range_set_idx;
        bool range_released = false;
        if (range_set_idx < range_sets.size() && req.range_idx < range_sets[range_set_idx].ranges.size())
        {
            RangeState & range = range_sets[range_set_idx].ranges[req.range_idx];
            if (range.request == requests[slot_idx].get())
            {
                range.request = nullptr;
                range_released = true;
            }
        }
        requests[slot_idx].reset();

        /// Each split adds a range set. Once every request in a set has been released, the ranges
        /// are unused. Clear them so a long scan does not keep one set per page. The live count
        /// replaces a scan of the whole set on every released page, which made `clearColumnChunk`
        /// quadratic in the number of pages.
        if (range_set_idx < range_sets.size() && range_released)
        {
            RangeSet & range_set = range_sets[range_set_idx];
            chassert(range_set.live_requests > 0);
            --range_set.live_requests;
            if (range_set.live_requests == 0)
            {
                range_set.ranges.clear();
                range_set.ranges.shrink_to_fit();
            }
        }
    }

    if (!still_running.empty())
    {
        std::lock_guard cancelled_lock(cancelled_mutex);
        cancelled_request_slots.insert(cancelled_request_slots.end(), still_running.begin(), still_running.end());
    }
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

void Prefetcher::readSync(char * to, size_t n, size_t offset)
{
    if (offset > file_size || n > file_size - offset)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "File read out of bounds: offset {}, length {}, file size {}", offset, n, file_size);

    size_t nread = 0;
    switch (read_mode)
    {
        case ReadMode::RandomRead:
            nread = reader->readBigAt(to, n, offset, /*progress_callback*/ nullptr);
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

void Prefetcher::retainTail(PaddedPODArray<char> && data, size_t length, size_t file_offset)
{
    chassert(!ranges_finalized.load(std::memory_order_relaxed));

    /// With the whole file in memory there is nothing to save.
    if (read_mode == ReadMode::EntireFileIsInMemory || length == 0)
        return;

    /// The footer of the same file can be read more than once: `ReadManager::init` reads it again if the
    /// metadata that it was given has an empty schema (such a file is rejected later, when the schema is
    /// converted). The bytes at the same offsets of the same file are the same, so keep the first chunk.
    if (retained_tail_end > retained_tail_start)
        return;
    if (file_offset > file_size || length > file_size - file_offset)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Retained tail out of bounds: offset {}, length {}, file size {}", file_offset, length, file_size);

    if (length > data.size())
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Retained tail is longer than the buffer: length {}, buffer size {}", length, data.size());
    if (length > max_retained_tail_size)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Retained tail is longer than the maximum: length {}, maximum {}", length, max_retained_tail_size);

    /// Keep only the requested part, and give the memory of the rest back before keeping the buffer.
    data.resize(length);
    data.shrink_to_fit();
    retained_tail = std::move(data);
    retained_tail_start = file_offset;
    retained_tail_end = file_offset + length;
}

PrefetchHandle Prefetcher::registerRange(size_t offset, size_t length, bool likely_to_be_used, uint8_t coalesce_group)
{
    chassert(!ranges_finalized.load(std::memory_order_relaxed));
    if (offset > file_size || length > file_size - offset)
        throw Exception(ErrorCodes::INCORRECT_DATA, "Range out of bounds: offset {}, length {}, file size {}", offset, length, file_size);
    RequestState & req = allocateRequest();
    req.length = length;
    req.coalesce_group = coalesce_group_for_all_ranges ? coalesce_group_for_all_ranges : coalesce_group;
    req.allow_incidental_read.store(likely_to_be_used || length < min_bytes_for_seek, std::memory_order_relaxed);
    range_sets[0].ranges.push_back(RangeState {.request = &req, .start = offset, .end = offset + length});
    ++range_sets[0].live_requests;
    return PrefetchHandle(&req);
}

void Prefetcher::finalizeRanges()
{
    bool already_finalized = ranges_finalized.exchange(true);  /// NOLINT(clang-analyzer-deadcode.DeadStores)
    chassert(!already_finalized);
    auto & ranges = range_sets[0].ranges;
    std::sort(ranges.begin(), ranges.end(), [](const RangeState & a, const RangeState & b)
        {
            if (a.start != b.start)
                return a.start < b.start;
            /// Longer range first. A bloom-filter data range and its header share `start`, and
            /// `std::sort` would otherwise leave that order unspecified.
            return a.end > b.end;
        });
    for (size_t i = 0; i < ranges.size(); ++i)
    {
        RequestState * req = ranges[i].request;
        if (!req)
            continue;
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
        Task * task = req->task;

        if (!handle->memory)
        {
            size_t memory_usage = static_cast<size_t>(static_cast<double>(req->length) * task->memory_amplification);
            /// A coalesced buffer outlives the handle that started it: the bloom-filter header is reset
            /// as soon as it is parsed, while the other headers and block handles still pin `buf`.
            /// Charge the buffer on the task until the last of those handles drops it.
            if (req->coalesce_group != 0 || task->coalesce_memory_state.load(std::memory_order_acquire) == 1)
            {
                if (req->coalesce_group != 0 && task->length > 0)
                {
                    uint8_t expected = 0;
                    if (task->coalesce_memory_state.compare_exchange_strong(expected, 2, std::memory_order_acq_rel))
                    {
                        task->coalesce_memory = MemoryUsageToken(task->length, diff);
                        task->coalesce_memory_state.store(1, std::memory_order_release);
                    }
                }
                memory_usage = 0;
            }
            if (memory_usage != 0)
                handle->memory = MemoryUsageToken(memory_usage, diff);
        }
    }
}

bool Prefetcher::prefetchChargeIsCovered(const PrefetchHandle & handle) const
{
    if (!handle.request || handle.memory)
        return true;
    const RequestState * req = handle.request;
    if (req->state.load(std::memory_order_acquire) != RequestState::State::HasTask)
        return false;
    /// `startPrefetch` publishes `task->length` once. After `coalesce_memory_state` is 1 every
    /// handle of that task adds nothing, whichever coalesce group it was registered in.
    const Task * task = req->task;
    return task->coalesce_memory_state.load(std::memory_order_acquire) == 1;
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
            out_handles.push_back(PrefetchHandle(&allocateRequest()));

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
                range_sets[new_range_set_idx].live_requests = new_ranges.size();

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

/// A zero-length range has no extent to carry a crossing, so for the read alignment it takes one byte:
/// otherwise an empty range at a multiple of the stride would hide the boundary from both of the pairs
/// it belongs to, and the ranges on its sides would be joined across the boundary.
static size_t extentEnd(size_t start, size_t end)
{
    return std::max(end, start + 1);
}

/// The joint span [earlier_start, joint_end) of a pair crosses a multiple of the stride iff its first and last
/// bytes are in different windows of the grid. This includes the case when one of the ranges crosses the multiple
/// on its own. Returns the last multiple of the stride inside the joint span (it is after the start of the joint span), or
/// nullopt if the span does not cross any.
static std::optional<size_t> lastCrossedBoundary(
    size_t stride, size_t earlier_start, size_t earlier_end, size_t later_start, size_t later_end)
{
    /// The later range can start before the earlier one, when the earlier one is a split subrange that starts after
    /// the neighbour (see AlignmentInitialRange), so the joint span starts at the smaller of the two starts.
    const size_t joint_start = std::min(earlier_start, later_start);
    const size_t joint_end = std::max(extentEnd(earlier_start, earlier_end), extentEnd(later_start, later_end));
    const size_t last_window = (joint_end - 1) / stride;
    if (joint_start / stride == last_window)
        return std::nullopt;
    return last_window * stride;
}

bool Prefetcher::shouldCutForAlignment(
    const std::vector<RangeState> & ranges, const AlignmentInitialRange & initial, size_t earlier_idx, size_t earlier_start, size_t earlier_end,
    size_t later_start, size_t later_end, bool * skipped_small, AlignmentDecisions & decisions, AlignmentWalkBudget & budget) const
{
    chassert(read_alignment_stride > 0);

    const auto crossed_boundary = lastCrossedBoundary(read_alignment_stride, earlier_start, earlier_end, later_start, later_end);
    if (!crossed_boundary)
        return false;

    if (read_alignment_min_bytes == 0)
        return true;

    /// When the later range starts before the earlier one, the earlier one is a split subrange that starts after the
    /// neighbour. The piece below is measured from the earlier range, and the neighbour is not in it, so the guard
    /// cannot measure the part before the boundary here. The read is kept merged: the guard skips the cut, as it does
    /// when the part is small, so a cut never leaves a fragment below the minimum.
    if (later_start < earlier_start)
        return false;

    /// Cutting leaves the piece of neighbouring ranges that ends with the earlier range as a separate read.
    /// The part of the piece that the guard measures is the part inside one window of the grid, up to the
    /// boundary or up to the end of the earlier range, whichever comes first: the later range, which may
    /// span many windows, is not left in the piece, so the bytes after the earlier range do not count. (The
    /// piece can end after the earlier range if some range before it overlaps it. This is not counted,
    /// which makes the guard skip the cut more often, never less.) Among the boundaries inside the joint span
    /// the last one leaves the largest part, because the part does not decrease in the boundary.
    const size_t last_boundary = *crossed_boundary;
    const size_t part_end = std::min(last_boundary, earlier_end);

    /// The piece may be longer than the earlier range, so measure it from its start: the part is at least
    /// read_alignment_min_bytes iff the piece starts at or before part_end - read_alignment_min_bytes.
    bool small = true;
    if (read_alignment_min_bytes <= read_alignment_stride)
    {
        const size_t lower_bound = part_end >= read_alignment_min_bytes ? part_end - read_alignment_min_bytes : 0;
        const size_t piece_start = alignmentPieceStart(ranges, initial, earlier_idx, earlier_start, earlier_end, lower_bound, decisions, budget);
        if (budget.exhausted)
            return false;
        small = std::min(read_alignment_stride, part_end - piece_start) < read_alignment_min_bytes;
    }
    if (small)
    {
        if (skipped_small)
            *skipped_small = true;
        return false;
    }
    return true;
}

size_t Prefetcher::alignmentPieceStart(
    const std::vector<RangeState> & ranges, const AlignmentInitialRange & initial, size_t idx, size_t start, size_t end, size_t lower_bound,
    AlignmentDecisions & decisions, AlignmentWalkBudget & budget) const
{
    /// Walk to the left over the ranges that the scan in pickRangesAndCreateTaskIfNotExists would join into one
    /// task with the range `start`, with the same checks in the same order: stop at a range that does not want to be
    /// read incidentally, at a gap of min_bytes_for_seek, and at the size limit of a task, also when the range is
    /// cancelled; skip a cancelled range that passes these; stop at a range that already has a task, and at a pair
    /// that is cut. The scan also stops at the limit on the size of a task, measured from the range that
    /// starts the task: it does not take a range that starts at or before that range minus bytes_per_read_task.
    /// The walk applies the same limit measured from `start`. A scan that starts the task at a range before `start`
    /// takes at least the ranges that the walk takes, so the piece found here is never longer than the part that
    /// the cut leaves, whichever range starts the task.
    ///
    /// Whether the pair on the way is cut is decided by the recursion into shouldCutForAlignment. Its result
    /// depends only on the pair, so it is remembered in `decisions` for the whole scan: otherwise ranges that
    /// overlap (a malformed file) make the recursion exponential in their number.
    ///
    /// The steps of the walk and the depth of the nested decisions are limited by `budget`. When a limit is reached,
    /// the walk returns with `budget.exhausted` set, and the callers return without a decision.
    ///
    size_t piece_start = start;
    size_t later_start = start;
    size_t later_end = end;
    size_t later_idx = idx;
    while (piece_start > lower_bound)
    {
        size_t earlier_idx = later_idx;
        RequestState::State s;
        size_t earlier_start = 0;
        size_t earlier_end = 0;
        do
        {
            if (earlier_idx == 0)
                return piece_start;
            --earlier_idx;
            if (budget.steps_left == 0)
            {
                budget.exhausted = true;
                return piece_start;
            }
            --budget.steps_left;

            /// The initial range is read with its subrange, see AlignmentInitialRange.
            const RangeState & earlier = ranges[earlier_idx];
            const bool is_initial = earlier_idx == initial.idx;
            earlier_start = is_initial ? initial.start : earlier.start;
            earlier_end = is_initial ? initial.end : earlier.end;

            /// The scans check these barriers before they look at the state of a range, so a cancelled range stops them
            /// as well when it does not allow incidental reads or is too far. The walk checks them in the same order: if it
            /// skipped a cancelled range first, it would go past a range that the scan stops at, and count bytes that the
            /// task does not read.
            /// A released range is a finished page. Stop here so a later read does not walk back
            /// across it and download those bytes again.
            const bool earlier_allows_incidental = earlier.request
                && earlier.request->allow_incidental_read.load(std::memory_order_relaxed);
            if (!earlier_allows_incidental
                || earlier_end + min_bytes_for_seek <= piece_start
                || earlier_start + bytes_per_read_task <= start)
                return piece_start;

            s = earlier.request ? earlier.request->state.load(std::memory_order_relaxed) : RequestState::State::Cancelled;
        } while (s == RequestState::State::Cancelled);
        if (s != RequestState::State::HasRange)
            return piece_start;

        /// The scans never include such a range into the task of another range, and a range that starts a task
        /// always allows it (see startPrefetch), so a task never continues over it. Counting it into the piece
        /// would make the piece longer than the task that is left before the boundary, and the guard would let
        /// a cut leave a part smaller than read_alignment_min_bytes.

        const auto crossed_boundary = lastCrossedBoundary(read_alignment_stride, earlier_start, earlier_end, later_start, later_end);

        bool cut = false;
        if (crossed_boundary)
        {
            const AlignmentDecisionKey key{earlier_idx, later_start, later_end};
            auto it = decisions.find(key);
            if (it == decisions.end())
            {
                if (budget.depth == AlignmentWalkBudget::max_depth)
                {
                    budget.exhausted = true;
                    return piece_start;
                }
                ++budget.depth;
                cut = shouldCutForAlignment(
                    ranges, initial, earlier_idx, earlier_start, earlier_end, later_start, later_end, /*skipped_small=*/ nullptr, decisions, budget);
                --budget.depth;
                if (budget.exhausted)
                    return piece_start;
                decisions.emplace(key, cut);
            }
            else
                cut = it->second;
        }
        if (cut)
            return piece_start;

        piece_start = std::min(piece_start, earlier_start);
        later_idx = earlier_idx;
        later_start = earlier_start;
        later_end = earlier_end;
    }
    return piece_start;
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

    /// A range that lies fully inside the retained tail (e.g. a Column Index or an Offset Index) needs no read:
    /// attach it to a task that is Done from the start and refers to the retained bytes. It is not coalesced
    /// with other ranges, that would only make them read the bytes that we already have.
    if (retained_tail_end > retained_tail_start && start_offset >= retained_tail_start && end_offset <= retained_tail_end)
    {
        Task & task = tasks.emplace_back();
        task.offset = start_offset;
        task.length = end_offset - start_offset;
        task.refcount.store(1);
        task.state.store(Task::State::Done);
        /// `retained_tail` outlives all handles, so the region needs no keep-alive `handle`.
        task.cached_region = Task::CachedReadRegion{
            .handle = {},
            .data = retained_tail.data() + (start_offset - retained_tail_start),
            .size = end_offset - start_offset,
            .file_offset = start_offset};

        initial_req->task = &task;
        initial_req->task_offset = 0;
        RequestState::State s = RequestState::State::HasRange;
        bool changed = initial_req->state.compare_exchange_strong(s, RequestState::State::HasTask);
        chassert(changed); /// the state was checked above under `mutex`, and the handle is alive
        if (!changed)
            throw Exception(ErrorCodes::LOGICAL_ERROR, "Unexpected state of a range with a retained task: {}", static_cast<int>(s));

        ProfileEvents::increment(ProfileEvents::ParquetPrefetcherServedFromRetainedTail);
        return;
    }

    /// Try to extend the task's range in both directions to cover more request ranges, as long
    /// as gaps between them are shorter than min_bytes_for_seek.

    size_t start_idx = range_idx;
    size_t end_idx = range_idx + 1;
    size_t total_length_of_covered_ranges = end_offset - start_offset;

    /// EXPERIMENTAL read alignment: when coalescing, don't make a task cross a multiple of a fixed grid
    /// (read_alignment_stride). With the stride set to the writer's multipart part size, no read straddles
    /// two parts (an AWS best practice for multipart-uploaded objects). This only limits *coalescing*
    /// across a boundary; a single requested range that crosses a boundary is left as is (it would require
    /// splitting).
    ///
    /// The decision is made for each pair of neighbouring ranges (in the order of their start offsets)
    /// that would be joined in the task. It depends on the pair and on the ranges before it, but not on which
    /// range starts the task, so the scan going left and the scan going right cut at the same places. The
    /// other limits of a task still depend on the range that starts it (the gap of min_bytes_for_seek, the
    /// size of bytes_per_read_task, allow_incidental_read), so the tasks can differ with the order in which
    /// the ranges are requested, with or without the alignment.
    ///
    /// The pair is cut when a multiple of the stride lies strictly inside the pair's joint span, including
    /// when one of the ranges crosses it on its own: the ranges of a file are usually contiguous, so then
    /// every multiple of the stride lies inside some range, and a rule that looks only at boundaries
    /// between the ranges would never cut.
    ///
    /// Anti-fragmentation: cutting leaves the piece of neighbouring ranges that ends with the earlier range
    /// as a separate read. If the part of that piece before the last boundary inside the joint span (and before
    /// the end of the earlier range) is smaller than read_alignment_min_bytes, don't cut, allow the straddle
    /// instead. See shouldCutForAlignment.
    const bool alignment_active = read_alignment_stride > 0;
    bool part_boundary_constrained = false;
    bool skipped_small = false;
    AlignmentDecisions alignment_decisions;
    /// Shared by the decisions of this pick, see AlignmentWalkBudget.
    AlignmentWalkBudget alignment_budget(ranges.size());
    bool walk_limited = false;
    /// Taken before the scans change start_offset and end_offset.
    const AlignmentInitialRange alignment_initial{range_idx, start_offset, end_offset};

    auto shouldCutBetween = [&](size_t earlier_idx, size_t earlier_start, size_t earlier_end, size_t later_start, size_t later_end)
    {
        if (!alignment_active)
            return false;
        /// Once the budget is exhausted, the pick does not cut any more, as when the guard holds.
        if (alignment_budget.exhausted)
        {
            walk_limited = true;
            return false;
        }
        const bool cut = shouldCutForAlignment(
            ranges, alignment_initial, earlier_idx, earlier_start, earlier_end, later_start, later_end,
            &skipped_small, alignment_decisions, alignment_budget);
        if (alignment_budget.exhausted)
        {
            walk_limited = true;
            return false;
        }
        if (!cut)
            return false;
        part_boundary_constrained = true;
        return true;
    };

    /// The range at the edge of the task on each side, for shouldCutBetween. They are the initial range, and
    /// later the ranges included by the scans. In the splitting mode the initial range is only the subrange.
    size_t left_edge_start = start_offset;
    size_t left_edge_end = end_offset;
    size_t right_edge_idx = range_idx;
    size_t right_edge_start = start_offset;
    size_t right_edge_end = end_offset;

    /// A dictionary-filter fallback body (coalesce group 0) starts at the same offset as its header
    /// (coalesce group 1), and sorts before it because it is longer. The body is never attached to a task
    /// of the header's group, so a task that covers it downloads bytes that no request reads.
    /// `bodyEndBeforeHeader` returns the end of such a body in front of range `header_idx`, or 0 if there is none.
    auto bodyEndBeforeHeader = [&](size_t header_idx) -> size_t
    {
        if (header_idx == 0)
            return 0;
        const RangeState & body = ranges[header_idx - 1];
        const RangeState & header = ranges[header_idx];
        if (!body.request || !header.request)
            return 0;
        const bool other_group = initial_req->coalesce_group != body.request->coalesce_group
            && (initial_req->coalesce_group != 0 || body.request->coalesce_group != 0);
        if (other_group && body.start == header.start && body.end > header.end)
            return body.end;
        return 0;
    };
    /// The initial range is a header: extending it to the right would cover its own body.
    const size_t body_end_before_initial = bodyEndBeforeHeader(range_idx);

    /// Go left.
    size_t initial_offset = start_offset;
    for (size_t idx = range_idx; idx > 0; --idx)
    {
        const RangeState & r = ranges[idx - 1];
        const uint8_t range_group = r.request ? r.request->coalesce_group : 0;
        /// A released range stops the scan. Walking past it would pull an already finished page into this read.
        const bool range_allows_incidental = r.request && r.request->allow_incidental_read.load(std::memory_order_relaxed);
        const bool same_group = initial_req->coalesce_group != 0 && range_group == initial_req->coalesce_group;
        /// A bloom-filter group stays inside itself. Column data must not merge with a filter, whichever range starts the read.
        /// `across_gaps` is the small-file path: one read covers the whole object.
        /// The same-group span is the configured cap, even when that cap is below `bytes_per_read_task`.
        /// The cap is the whole task. A bloom body included on the left must share it with later filters.
        const size_t gap_limit = (same_group && coalesce_group_across_gaps) ? coalesce_group_span_limit : min_bytes_for_seek;
        const size_t span_limit = same_group ? coalesce_group_span_limit : bytes_per_read_task;
        const size_t prospective_start = std::min(start_offset, r.start);
        const size_t prospective_end = std::max(end_offset, r.end);
        const bool end_past_cap = same_group && prospective_end - prospective_start > span_limit;
        const bool group_boundary = initial_req->coalesce_group != range_group
            && (initial_req->coalesce_group != 0 || range_group != 0);
        /// A zero-byte gap is contiguous. `min_bytes_for_seek` of 0 must not split filters written back-to-back.
        const bool positive_gap = same_group ? r.end < start_offset : true;
        if (group_boundary ||
            bodyEndBeforeHeader(idx - 1) != 0 || // taking that header would cover its body
            (positive_gap && r.end + gap_limit <= start_offset) || // short gap
            /// `end_past_cap` is the same-group cap. This addition wraps when the cap is `UInt64` max.
            (!same_group && r.start + span_limit <= initial_offset) || // task not too big
            end_past_cap ||
            (!same_group && !range_allows_incidental)) // range wants to be coalesced
            break;

        const auto s = r.request ? r.request->state.load(std::memory_order_relaxed) : RequestState::State::Cancelled;
        if (s == RequestState::State::HasRange)
        {
            /// The alignment is checked only for a range that would actually be included: a cancelled
            /// range, or one that already has a task, must not stop the scan or count as a cut.
            if (shouldCutBetween(idx - 1, r.start, r.end, left_edge_start, left_edge_end))
                break;
            left_edge_start = r.start;
            left_edge_end = r.end;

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
        const RangeState & r = ranges[idx];
        const uint8_t range_group = r.request ? r.request->coalesce_group : 0;
        /// Same released-range barrier as the scan to the left.
        const bool range_allows_incidental = r.request && r.request->allow_incidental_read.load(std::memory_order_relaxed);
        const bool same_group = initial_req->coalesce_group != 0 && range_group == initial_req->coalesce_group;
        const size_t gap_limit = (same_group && coalesce_group_across_gaps) ? coalesce_group_span_limit : min_bytes_for_seek;
        const size_t span_limit = same_group ? coalesce_group_span_limit : bytes_per_read_task;
        const size_t prospective_start = std::min(start_offset, r.start);
        const size_t prospective_end = std::max(end_offset, r.end);
        const bool end_past_cap = same_group && prospective_end - prospective_start > span_limit;
        const bool group_boundary = initial_req->coalesce_group != range_group
            && (initial_req->coalesce_group != 0 || range_group != 0);
        /// Same zero-gap rule as the left scan.
        const bool positive_gap = same_group ? end_offset < r.start : true;
        if (group_boundary ||
            (body_end_before_initial != 0 && end_offset < body_end_before_initial) || // would cover the body
            (positive_gap && end_offset + gap_limit <= r.start) ||
            (!same_group && initial_offset + span_limit <= r.end) ||
            end_past_cap ||
            (!same_group && !range_allows_incidental))
            break;

        const auto s = r.request ? r.request->state.load(std::memory_order_relaxed) : RequestState::State::Cancelled;
        if (s == RequestState::State::HasRange)
        {
            if (shouldCutBetween(right_edge_idx, right_edge_start, right_edge_end, r.start, r.end))
                break;
            right_edge_idx = idx;
            right_edge_start = r.start;
            right_edge_end = r.end;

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
        /// A cancelled range is skipped, as in the scan to the left, and the scan goes on past it.
    }

    if (part_boundary_constrained)
        ProfileEvents::increment(ProfileEvents::ParquetPrefetcherPartAlignedTasks);
    if (skipped_small)
        ProfileEvents::increment(ProfileEvents::ParquetPrefetcherAlignmentSkippedSmall);
    if (walk_limited)
        ProfileEvents::increment(ProfileEvents::ParquetPrefetcherAlignmentWalkLimited);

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
        if (!req)
            continue;
        req->task = &task;
        req->task_offset = range.start - task.offset;

        RequestState::State s = RequestState::State::HasRange;
        if (req->state.compare_exchange_strong(s, RequestState::State::HasTask))
            actual_refcount += 1;
        else
            chassert(s == RequestState::State::Cancelled);
    }

    chassert(actual_refcount > 0);
    decreaseTaskRefcount(&task, initial_refcount - actual_refcount, nullptr);

    lock.unlock();

    LOG_TEST(log, "Read task: offset={} length={} ranges={} alignment_bytes={}",
        task.offset, task.length, actual_refcount, read_alignment_stride);

    scheduleTask(&task);
}

void Prefetcher::decreaseTaskRefcount(Task * task, size_t amount, MemoryUsageDiff * diff)
{
    size_t c = task->refcount.fetch_sub(amount, std::memory_order_acq_rel);
    chassert(c >= amount);
    if (c != amount)
        return;

    /// Last handle. Drop the coalesced-buffer charge together with the buffer itself.
    if (task->coalesce_memory_state.load(std::memory_order_acquire) == 1)
    {
        if (diff)
            task->coalesce_memory.reset(diff);
        else
        {
            /// Shutdown abandons per-stage accounting; drop the token without recording it.
            MemoryUsageToken dropped(std::move(task->coalesce_memory));
            (void)dropped;
        }
    }

    if (task->state.exchange(Task::State::Deallocated) != Task::State::Running)
    {
        task->buf = {};
        task->cached_region.reset();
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
                runTask(task);
            });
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
            task->completion.wait();
            s = task->state.load();
        }

        ProfileEvents::increment(ProfileEvents::ParquetFetchWaitTimeMicroseconds, wait_time.elapsedMicroseconds());
    }
    if (s == Task::State::Exception)
        rethrowException(task);
    chassert(s == Task::State::Done);

    /// Both `buf` and `cached_region` below cover at least [task->offset, task->offset + task->length).
    /// Checked instead of asserted: handing out a span past the end would be a segfault in release builds.
    if (req->task_offset > task->length || req->length > task->length - req->task_offset)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Prefetched range [{}, {}) is outside its read task [{}, {})",
            task->offset + req->task_offset, task->offset + req->task_offset + req->length, task->offset, task->offset + task->length);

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

Prefetcher::Task::State Prefetcher::runTask(Task * task)
{
    auto s = Task::State::Scheduled;
    if (!task->state.compare_exchange_strong(s, Task::State::Running))
        return s;
    auto final_state = Task::State::Done;
    try
    {
        /// When the reader supports zero-copy cached reads, get retained cache cells
        /// instead of allocating a buffer and copying data into it.
        if (read_mode == ReadMode::RandomRead && reader->supportsReadAtRetainCells() && task->length > 0)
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
            readSync(task->buf.data(), task->length, task->offset);
        }
        total_bytes_read.fetch_add(task->length, std::memory_order_relaxed);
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
    }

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
    /// `data_pages` moves live handles when the vector grows and when finished pages are erased.
    /// The memory charge has to move with the request. Leaving it on the moved-from handle drops
    /// the charge without recording the deallocation, and the stage counter stays above zero.
    chassert(!request);
    chassert(!memory);

    request = std::exchange(rhs.request, nullptr);
    memory = std::move(rhs.memory);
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
        Prefetcher::decreaseTaskRefcount(request->task, 1, diff);

    if (request->owner)
        request->owner->noteCancelledRequest(request->request_slot);

    request = nullptr;
}

}
