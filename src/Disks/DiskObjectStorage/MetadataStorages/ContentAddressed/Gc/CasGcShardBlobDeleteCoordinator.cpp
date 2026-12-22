#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcShardBlobDeleteCoordinator.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRetry.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasLayout.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasBlobInDegree.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>

#include <Common/Exception.h>
#include <Common/ProfileEvents.h>
#include <Common/UniqueLock.h>
#include <Common/logger_useful.h>
#include <base/defines.h>
#include <base/scope_guard.h>
#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <mutex>
#include <numeric>
#include <optional>
#include <utility>
#include <vector>

namespace ProfileEvents
{
    extern const Event CASBlobsDeleted;
    extern const Event CASBlobsDeletedBytes;
    extern const Event CASGCRetiredBodyDeleteFailed;
}

namespace DB::ErrorCodes
{
    extern const int ABORTED;
    extern const int CAS_DELETE_MARKER;
    extern const int LIMIT_EXCEEDED;
    extern const int LOGICAL_ERROR;
}

namespace DB::Cas
{

namespace
{

enum class ChunkFailure : uint8_t
{
    /// The keys left unanswered go back to the queue.
    Requeue,
    /// Final for the keys left unanswered; the other chunks go on.
    Final,
    /// A one-key chunk ran out of retries on a store or transport fault: final for its key, a bad answer for the size.
    Exhausted,
    /// Final, and no worker takes another chunk.
    StopWave,
};

/// Only a transient store or transport failure of a one-attempt request is sent again. A one-key chunk already ran out
/// of retries, and a refusal, a credential failure or a local fault would fail the same way again.
ChunkFailure classifyChunkFailure(const std::exception_ptr & error, const CasOperation & op, const size_t keys)
{
    if (ownerStopRequested() || op.lostAdmission())
        return ChunkFailure::StopWave;
    try
    {
        std::rethrow_exception(error);
    }
    catch (const Exception & e)
    {
        const int code = e.code();
        if (code == ErrorCodes::CAS_DELETE_MARKER || code == ErrorCodes::LOGICAL_ERROR || code == ErrorCodes::ABORTED)
            return ChunkFailure::StopWave;
        /// `isTransientStoreFault` accepts these, but the same request would fail the same way.
        if (code == ErrorCodes::LIMIT_EXCEEDED || isMemoryLimitExceeded(e))
            return ChunkFailure::Final;
        if (!isTransientStoreFault(e))
            return ChunkFailure::Final;
        return keys > 1 ? ChunkFailure::Requeue : ChunkFailure::Exhausted;
    }
    catch (const std::exception & e)
    {
        if (!isTransientStoreFault(e))
            return ChunkFailure::Final;
        return keys > 1 ? ChunkFailure::Requeue : ChunkFailure::Exhausted;
    }
    catch (...)
    {
        return ChunkFailure::Final;
    }
}

/// The order in which a round reports its failures. A `LOGICAL_ERROR` stops the wave, so the retries refused after the
/// stop must not hide it.
enum class ReportRank : uint8_t
{
    DeleteMarker,
    LogicalError,
    Other,
};

const char * requestKindName(const BlobChunkSize::Chunk & chunk)
{
    if (chunk.trial())
        return "trial request";
    return chunk.kind == BlobChunkSize::Kind::Recovery ? "recovery request" : "request";
}

ReportRank reportRank(const std::exception_ptr & error)
{
    try
    {
        std::rethrow_exception(error);
    }
    catch (const Exception & e)
    {
        if (e.code() == ErrorCodes::CAS_DELETE_MARKER)
            return ReportRank::DeleteMarker;
        if (e.code() == ErrorCodes::LOGICAL_ERROR)
            return ReportRank::LogicalError;
        return ReportRank::Other;
    }
    catch (...)
    {
        return ReportRank::Other;
    }
}

}

struct ShardBlobDeleteCoordinator::FailedChunk
{
    size_t first_blob_entry_position;
    size_t keys;
    std::exception_ptr error;
    ReportRank rank;
};

struct ShardBlobDeleteCoordinator::PartialDeleteResults
{
    std::vector<size_t> unanswered_blob_entry_positions;
    bool has_known_answers = false;
};

struct ShardBlobDeleteCoordinator::ChunkRequestResult
{
    std::vector<Removal> answers;
    /// On failure, keep each known answer at its original request position.
    std::vector<std::optional<Removal>> partial_answers;
    ConditionalDeleteAttemptStats stats;
    std::exception_ptr error;
    ChunkFailure failure = ChunkFailure::Final;
    uint64_t elapsed_us = 0;

    PartialDeleteResults collectUnansweredBlobEntryPositions(const std::vector<size_t> & blob_entry_positions) const
    {
        PartialDeleteResults result;
        result.unanswered_blob_entry_positions.reserve(blob_entry_positions.size());
        for (size_t blob_entry_position_in_chunk = 0;
             blob_entry_position_in_chunk < blob_entry_positions.size();
             ++blob_entry_position_in_chunk)
        {
            if (blob_entry_position_in_chunk < partial_answers.size() && partial_answers[blob_entry_position_in_chunk])
                result.has_known_answers = true;
            else
                result.unanswered_blob_entry_positions.push_back(blob_entry_positions[blob_entry_position_in_chunk]);
        }
        return result;
    }
};

/// The worker owns exceptional cleanup. Moving a chunk or destroying the moved-from object cannot release a slot.
struct ShardBlobDeleteCoordinator::InFlightDeleteChunk
{
    InFlightDeleteChunk(BlobChunkSize & controller, const Batch & batch, size_t max_keys_per_assignment, size_t total_queued_keys);
    InFlightDeleteChunk(InFlightDeleteChunk &&) noexcept = default;

    void onAnswered(BlobChunkSize & controller, uint64_t elapsed_us, uint64_t request_attempt_timeout_ms)
    {
        controller.onAnswered(plan, std::chrono::microseconds(static_cast<int64_t>(elapsed_us)), request_attempt_timeout_ms);
        controller_slot_released = true;
    }

    void onPartlyAnswered(BlobChunkSize & controller)
    {
        controller.onPartlyAnswered(plan);
        controller_slot_released = true;
    }

    size_t onFailed(BlobChunkSize & controller)
    {
        const size_t max_keys = controller.onFailed(plan);
        controller_slot_released = true;
        return max_keys;
    }

    void onAbandoned(BlobChunkSize & controller)
    {
        controller.onAbandoned(plan);
        controller_slot_released = true;
    }

    BlobChunkSize::Chunk plan;
    std::vector<size_t> blob_entry_positions;
    bool controller_slot_released = false;
    bool settled = false;
};

void ShardBlobDeleteCoordinator::WaveDiagnostics::recordRequeue(const std::exception_ptr & request_error)
{
    if (!first_requeue_error)
        first_requeue_error = request_error;
    ++chunks_requeued;
}

void ShardBlobDeleteCoordinator::WaveDiagnostics::recordCeilingLowering(
    const BlobChunkSize::Chunk & plan,
    const ChunkRequestResult & request_result,
    bool partly_answered,
    size_t unanswered_keys,
    size_t ceiling_keys,
    size_t ceiling_hold_requests)
{
    ++ceiling_lowerings;
    if (ceiling_lowerings != 1)
        return;

    const auto & request_error = request_result.error;
    const String answer_text = !request_error ? fmt::format("was answered after {} ms", request_result.elapsed_us / 1000)
        : partly_answered ? fmt::format("left {} keys unanswered: {}", unanswered_keys, getExceptionMessage(request_error, false))
                          : fmt::format("failed: {}", getExceptionMessage(request_error, false));
    first_ceiling_lowering = fmt::format("a {} of {} keys {}; the ceiling is {} keys for {} answered requests",
        requestKindName(plan), plan.keys, answer_text, ceiling_keys, ceiling_hold_requests);
}

void ShardBlobDeleteCoordinator::WaveDiagnostics::logWarnings(
    const LoggerPtr & wave_logger, uint64_t gc_round_number, uint64_t shard_id) const
{
    if (ceiling_lowerings)
        LOG_WARNING(wave_logger, "CAS gc: {} slow or failed blob delete requests lowered the request ceiling (round {}, shard {}); "
            "the first: {}", ceiling_lowerings, gc_round_number, shard_id, first_ceiling_lowering);
    if (chunks_requeued)
        LOG_WARNING(wave_logger, "CAS gc: {} blob delete requests failed and their unanswered keys went back to the queue "
            "(round {}, shard {}): {}", chunks_requeued, gc_round_number, shard_id, getExceptionMessage(first_requeue_error, false));
}

std::exception_ptr ShardBlobDeleteCoordinator::rankedRequestError() const noexcept
{
    std::lock_guard lock(blob_chunk_mutex);
    return request_failures.ranked_error;
}

uint64_t ShardBlobDeleteCoordinator::chunksAssigned() const
{
    std::lock_guard lock(blob_chunk_mutex);
    return delete_queue.chunks_assigned;
}

size_t ShardBlobDeleteCoordinator::failedRequestCount() const
{
    std::lock_guard lock(blob_chunk_mutex);
    return request_failures.failed_chunks.size();
}

ConditionalDeleteAttemptStats ShardBlobDeleteCoordinator::attemptStats() const
{
    std::lock_guard lock(blob_chunk_mutex);
    return attempt_stats;
}

bool ShardBlobDeleteCoordinator::hasHigherErrorPriority(const std::exception_ptr & candidate, const std::exception_ptr & previous)
{
    return reportRank(candidate) < reportRank(previous);
}

ShardBlobDeleteCoordinator::ShardBlobDeleteCoordinator(
    Gc & gc, const Gc::RedeleteRoundContext & ctx, const std::vector<BodyDelete> & entries_, size_t concurrency, const Layout & layout_)
    : entries(entries_)
    , layout(layout_)
    , round_number(ctx.event_round.round_number)
    , shard(ctx.shard)
    , limit(gc.conditionalDeleteKeyLimit())
    , attempt_timeout_ms(gc.store->poolConfig().cas_request_budget.attempt_timeout_ms)
    , workers(std::min(std::max<size_t>(concurrency, 1), entries.size()))
    , blob_chunk_size(gc.blob_chunk_size)
    , blob_chunk_mutex(gc.blob_chunk_mutex)
    , delete_queue{.pending_batches = {}, .queued_keys = entries.size()}
    , answer_counters{ctx.report.bodies_deleted, ctx.report.deleted, ctx.report.absent, ctx.report.replaced}
    , blob_entry_states(entries.size(), BlobEntryState::Pending)
    , outcomes_by_blob_entry(entries.size())
    , logger(gc.logger)
    , mono_us_fn(gc.mono_us_fn)
    , test_hooks{
          .blob_chunk_hook = gc.blob_chunk_hook,
          .wave_stopped_hook = gc.store->poolConfig().gc_blob_wave_stopped_hook_for_test,
          .wave_fault_hook = gc.blob_delete_wave_fault_hook,
          .worker_hook = gc.blob_delete_worker_hook}
{
    chassert(!entries.empty());
    chassert(limit > 0 && limit <= kBulkDeleteMaxKeys);

    std::vector<size_t> all_blob_entry_positions(entries.size());
    std::iota(all_blob_entry_positions.begin(), all_blob_entry_positions.end(), size_t{0});
    delete_queue.pending_batches.push_back(Batch{.blob_entry_positions = std::move(all_blob_entry_positions), .max_keys = limit});

    std::lock_guard lock(blob_chunk_mutex);
    blob_chunk_size.configureForWave(limit, workers, entries.size());
}

ShardBlobDeleteCoordinator::~ShardBlobDeleteCoordinator()
{
    std::lock_guard lock(blob_chunk_mutex);
    blob_chunk_size.discardIncompleteChunkSizeComparison();
}

bool ShardBlobDeleteCoordinator::isStopped() const
{
    std::lock_guard lock(blob_chunk_mutex);
    return delete_queue.stopped;
}

std::optional<ShardBlobDeleteCoordinator::InFlightDeleteChunk> ShardBlobDeleteCoordinator::waitAndTakeChunk()
{
    UniqueLock lock(blob_chunk_mutex);
    queue_changed.wait(lock.getUnderlyingLock(), [&]() TSA_REQUIRES(blob_chunk_mutex)
    {
        const bool should_wait = delete_queue.shouldWaitForWork();
        if (should_wait && test_hooks.worker_hook)
            test_hooks.worker_hook(Gc::BlobDeleteWorkerPoint::WaitForWork,
                Gc::BlobDeleteQueueSnapshot{.in_flight = delete_queue.in_flight, .queued_keys = delete_queue.queued_keys});
        return !should_wait;
    });
    if (delete_queue.stopped || delete_queue.pending_batches.empty())
    {
        if (test_hooks.worker_hook)
            test_hooks.worker_hook(Gc::BlobDeleteWorkerPoint::ExitWorker,
                Gc::BlobDeleteQueueSnapshot{.in_flight = delete_queue.in_flight, .queued_keys = delete_queue.queued_keys});
        return std::nullopt;
    }

    return takeNextChunk();
}

ShardBlobDeleteCoordinator::InFlightDeleteChunk ShardBlobDeleteCoordinator::takeNextChunk()
{
    Batch & batch = delete_queue.pending_batches.front();
    InFlightDeleteChunk chunk(blob_chunk_size, batch, delete_queue.maxKeysPerAssignment(workers), delete_queue.queued_keys);
    batch.next += chunk.plan.keys;
    delete_queue.queued_keys -= chunk.plan.keys;
    ++delete_queue.chunks_assigned;
    if (batch.resend)
        attempt_stats.keys_resent += chunk.plan.keys;
    if (batch.next == batch.blob_entry_positions.size())
        delete_queue.pending_batches.pop_front();
    ++delete_queue.in_flight;
    if (test_hooks.blob_chunk_hook)
        test_hooks.blob_chunk_hook(chunk.plan, false);
    return chunk;
}

ShardBlobDeleteCoordinator::InFlightDeleteChunk::InFlightDeleteChunk(
    BlobChunkSize & controller, const Batch & batch, const size_t max_keys_per_assignment, const size_t total_queued_keys)
{
    const size_t max_keys_from_batch = std::min(batch.max_keys, batch.blob_entry_positions.size() - batch.next);
    /// Reserve before `take` can claim a trial or recovery slot. The worker installs its cleanup guard after construction.
    blob_entry_positions.reserve(max_keys_from_batch);
    plan = controller.take(max_keys_from_batch, max_keys_per_assignment, total_queued_keys);
    const auto first = batch.blob_entry_positions.begin() + static_cast<std::ptrdiff_t>(batch.next);
    blob_entry_positions.assign(first, first + static_cast<std::ptrdiff_t>(plan.keys));
}

ShardBlobDeleteCoordinator::ChunkRequestResult ShardBlobDeleteCoordinator::sendChunk(
    const InFlightDeleteChunk & chunk, CasOperation & job_op)
{
    ChunkRequestResult result;
    try
    {
        std::vector<ConditionalRemove> request;
        request.reserve(chunk.blob_entry_positions.size());
        for (const size_t blob_entry_position_in_wave : chunk.blob_entry_positions)
        {
            /// The fold authorized this incarnation using this exact raw token.
            const auto & blob_entry = entries[blob_entry_position_in_wave];
            chassert(blob_entry.observed);
            request.push_back({layout.blobKey(blob_entry.entry.ref), blob_entry.observed->etag});
        }
        /// One attempt for a multi-key chunk: what it left unanswered comes back through the queue.
        const uint64_t started_us = mono_us_fn();
        result.answers = job_op.removeManyByConditional(
            request, chunk.blob_entry_positions.size() == 1 ? Retry::standard() : Retry::once(), &result.stats, &result.partial_answers);
        const uint64_t answered_us = mono_us_fn();
        result.elapsed_us = answered_us > started_us ? answered_us - started_us : 0;
    }
    catch (...)
    {
        result.error = std::current_exception();
        if (const ReportRank rank = reportRank(result.error); rank != ReportRank::Other)
        {
            std::lock_guard lock(blob_chunk_mutex);
            if (!request_failures.ranked_error || rank < reportRank(request_failures.ranked_error))
                request_failures.ranked_error = result.error;
        }
        /// Classification can call the liveness callback, which locks `blob_chunk_mutex`.
        result.failure = classifyChunkFailure(result.error, job_op, chunk.blob_entry_positions.size());
    }
    return result;
}

void ShardBlobDeleteCoordinator::runWorkerLoop(CasOperation & job_op)
{
    while (auto chunk = waitAndTakeChunk())
    {
        /// Stop the wave and wake workers waiting for this chunk if it fails before normal settlement.
        SCOPE_EXIT({
            if (chunk->settled)
                return;
            {
                std::lock_guard lock(blob_chunk_mutex);
                --delete_queue.in_flight;
                if (!chunk->controller_slot_released)
                    chunk->onAbandoned(blob_chunk_size);
                if (test_hooks.blob_chunk_hook)
                    test_hooks.blob_chunk_hook(chunk->plan, true);
                delete_queue.stopped = true;
            }
            queue_changed.notify_all();
        });
        const auto request_result = sendChunk(*chunk, job_op);
        completeChunk(*chunk, request_result);
    }
}

/// Record each answer under the queue lock before later bookkeeping can fail the round.
/// Update the event and report together so `CASBlobsDeleted` and `system.cas_gc_log.blobs_deleted` count the same deletes.
void ShardBlobDeleteCoordinator::recordBlobEntryDeleteOutcome(size_t blob_entry_position_in_wave, Removal delete_outcome)
{
    blob_entry_states[blob_entry_position_in_wave] = BlobEntryState::Answered;
    outcomes_by_blob_entry[blob_entry_position_in_wave] = delete_outcome;
    ++answer_counters.bodies_deleted;
    switch (delete_outcome)
    {
        case Removal::Removed:
            break;
        case Removal::Gone:
            ++answer_counters.absent;
            break;
        case Removal::Mismatch:
            ++answer_counters.replaced;
            return;
    }
    ++answer_counters.deleted;
    ProfileEvents::increment(ProfileEvents::CASBlobsDeleted);
    ProfileEvents::increment(ProfileEvents::CASBlobsDeletedBytes, entries[blob_entry_position_in_wave].entry.size);
}

void ShardBlobDeleteCoordinator::recordFailedRequest(
    size_t first_blob_entry_position, const std::vector<size_t> & unanswered_blob_entry_positions, const std::exception_ptr & error)
{
    request_failures.failed_chunks.push_back(
        FailedChunk{first_blob_entry_position, unanswered_blob_entry_positions.size(), error, reportRank(error)});
    for (const size_t blob_entry_position_in_wave : unanswered_blob_entry_positions)
        blob_entry_states[blob_entry_position_in_wave] = BlobEntryState::Failed;
}

void ShardBlobDeleteCoordinator::recordKnownDeleteOutcomes(const InFlightDeleteChunk & chunk, const ChunkRequestResult & request_result)
{
    if (!request_result.error)
    {
        chassert(request_result.answers.size() == chunk.blob_entry_positions.size());
        for (size_t blob_entry_position_in_chunk = 0;
             blob_entry_position_in_chunk < chunk.blob_entry_positions.size();
             ++blob_entry_position_in_chunk)
        {
            const size_t blob_entry_position_in_wave = chunk.blob_entry_positions[blob_entry_position_in_chunk];
            recordBlobEntryDeleteOutcome(blob_entry_position_in_wave, request_result.answers[blob_entry_position_in_chunk]);
        }
        return;
    }

    for (size_t blob_entry_position_in_chunk = 0;
         blob_entry_position_in_chunk < request_result.partial_answers.size();
         ++blob_entry_position_in_chunk)
    {
        if (const auto & answer = request_result.partial_answers[blob_entry_position_in_chunk])
        {
            const size_t blob_entry_position_in_wave = chunk.blob_entry_positions[blob_entry_position_in_chunk];
            recordBlobEntryDeleteOutcome(blob_entry_position_in_wave, *answer);
        }
    }
}

bool ShardBlobDeleteCoordinator::requeueOrRecordFailure(
    InFlightDeleteChunk & chunk, const ChunkRequestResult & request_result, PartialDeleteResults && partial_results)
{
    auto & unanswered_blob_entry_positions = partial_results.unanswered_blob_entry_positions;
    if (request_result.failure == ChunkFailure::Requeue && !unanswered_blob_entry_positions.empty())
    {
        /// A partial answer says the store is up: only its unanswered keys go back, at the same size.
        size_t max_keys = chunk.plan.keys;
        if (partial_results.has_known_answers)
            chunk.onPartlyAnswered(blob_chunk_size);
        else
            max_keys = chunk.onFailed(blob_chunk_size);
        const size_t keys_to_requeue = unanswered_blob_entry_positions.size();
        if (test_hooks.worker_hook)
            test_hooks.worker_hook(Gc::BlobDeleteWorkerPoint::BeforeRetryInsert, std::nullopt);
        delete_queue.pending_batches.push_front(
            Batch{.blob_entry_positions = std::move(unanswered_blob_entry_positions), .max_keys = max_keys, .resend = true});
        delete_queue.queued_keys += keys_to_requeue;
        diagnostics.recordRequeue(request_result.error);
        return false;
    }

    if (request_result.failure == ChunkFailure::Exhausted)
        chunk.onFailed(blob_chunk_size);
    else
        chunk.onAbandoned(blob_chunk_size);
    /// A delete marker on another key can fail the request even when every key has an answer.
    const size_t first_blob_entry_position = unanswered_blob_entry_positions.empty()
        ? chunk.blob_entry_positions.front()
        : unanswered_blob_entry_positions.front();
    recordFailedRequest(first_blob_entry_position, unanswered_blob_entry_positions, request_result.error);
    if (request_result.failure != ChunkFailure::StopWave)
        return false;

    delete_queue.stopped = true;
    return true;
}

void ShardBlobDeleteCoordinator::completeChunk(InFlightDeleteChunk & chunk, const ChunkRequestResult & request_result)
{
    const auto & request_error = request_result.error;
    PartialDeleteResults partial_results;
    if (request_error)
    {
        if (test_hooks.worker_hook)
            test_hooks.worker_hook(Gc::BlobDeleteWorkerPoint::BeforeUnansweredReserve, std::nullopt);
        partial_results = request_result.collectUnansweredBlobEntryPositions(chunk.blob_entry_positions);
    }
    const size_t unanswered_keys = partial_results.unanswered_blob_entry_positions.size();
    const bool has_known_answers = partial_results.has_known_answers;

    bool stopped_wave = false;
    size_t size_before = 0;
    size_t size_after = 0;
    size_t ceiling_before = 0;
    size_t ceiling_after = 0;
    {
        std::lock_guard lock(blob_chunk_mutex);
        size_before = blob_chunk_size.next(limit);
        ceiling_before = blob_chunk_size.ceiling();
        const uint64_t lowerings_before = blob_chunk_size.lowerings();

        recordKnownDeleteOutcomes(chunk, request_result);
        if (request_error)
            stopped_wave = requeueOrRecordFailure(chunk, request_result, std::move(partial_results));
        else
            chunk.onAnswered(blob_chunk_size, request_result.elapsed_us, attempt_timeout_ms);

        attempt_stats.attempts_no_response += request_result.stats.attempts_no_response;
        attempt_stats.keys_resent += request_result.stats.keys_resent;
        attempt_stats.throttle_answers += request_result.stats.throttle_answers;
        size_after = blob_chunk_size.next(limit);
        ceiling_after = blob_chunk_size.ceiling();
        if (blob_chunk_size.lowerings() != lowerings_before)
            diagnostics.recordCeilingLowering(
                chunk.plan, request_result, has_known_answers, unanswered_keys, ceiling_after, blob_chunk_size.ceilingHold());
        if (test_hooks.blob_chunk_hook)
            test_hooks.blob_chunk_hook(chunk.plan, true);
        --delete_queue.in_flight;
        chunk.settled = true;
    }
    queue_changed.notify_all();
    if (stopped_wave && test_hooks.wave_stopped_hook)
        test_hooks.wave_stopped_hook();
    if (size_after != size_before)
        LOG_DEBUG(logger, "CAS gc: blob delete requests go from {} to {} keys after a {} {} (round {}, shard {})", size_before,
            size_after, requestKindName(chunk.plan),
            request_error ? "that failed" : fmt::format("answered in {} ms", request_result.elapsed_us / 1000),
            round_number, shard);
    /// Only a hold that ends removes the ceiling; a bad answer sets or lowers it.
    if (ceiling_before && ceiling_after == 0)
        LOG_DEBUG(logger, "CAS gc: the blob delete request ceiling of {} keys ended (round {}, shard {})", ceiling_before,
            round_number, shard);
}

uint64_t ShardBlobDeleteCoordinator::RequestFailures::collectFailedChunkErrors(std::vector<std::exception_ptr> & errors)
{
    /// The rank decides which failure the round reports, then fold order.
    std::ranges::sort(failed_chunks, {}, [](const FailedChunk & chunk) { return std::pair{chunk.rank, chunk.first_blob_entry_position}; });
    uint64_t failed_chunk_entries = 0;
    for (const FailedChunk & chunk : failed_chunks)
    {
        /// The store may already have removed some blobs. The next round rechecks every pending entry.
        failed_chunk_entries += chunk.keys;
        errors.push_back(chunk.error);
    }
    return failed_chunk_entries;
}

void ShardBlobDeleteCoordinator::logFailedChunks(const std::vector<FailedChunk> & failed_chunks, uint64_t failed_chunk_entries) const
{
    if (failed_chunks.empty())
        return;

    /// A refusal such as `AccessDenied` repeats for every request of the wave: one warning names the first.
    const FailedChunk & first = failed_chunks.front();
    const String others = failed_chunks.size() == 1 ? ""
        : fmt::format(
            "; {} more requests failed for good with {} keys", failed_chunks.size() - 1, failed_chunk_entries - first.keys);
    LOG_WARNING(logger, "CAS gc: delete chunk job failed (round {}, shard {}, row {}, {} keys, first key '{}'): {}{}",
        round_number, shard, first.first_blob_entry_position, first.keys,
        layout.blobKey(entries[first.first_blob_entry_position].entry.ref), getExceptionMessage(first.error, false), others);
}

void ShardBlobDeleteCoordinator::collectWorkerErrors(const Gc::IoJobsResult & jobs, std::vector<std::exception_ptr> & errors) const
{
    for (const auto & error : jobs.job_errors)
    {
        LOG_WARNING(logger, "CAS gc: a blob delete worker failed (round {}, shard {}): {}", round_number, shard,
            getExceptionMessage(error, false));
        errors.push_back(error);
    }
}

void ShardBlobDeleteCoordinator::recordSchedulingFailure(
    const Gc::IoJobsResult & jobs,
    uint64_t pending_blob_entries,
    uint64_t & schedule_failures,
    std::vector<std::exception_ptr> & errors) const
{
    ++schedule_failures;
    const String reason = getExceptionMessage(jobs.job_schedule_error->exception, false);
    if (jobs.ran_inline)
        LOG_WARNING(logger, "CAS gc: scheduling delete chunk job failed (round {}, shard {}, worker {}): {} of {} workers "
            "delete the shard: {}", round_number, shard, jobs.job_schedule_error->index, jobs.scheduled + 1, workers, reason);
    else
        LOG_WARNING(logger, "CAS gc: scheduling delete chunk job failed (round {}, shard {}, worker {}, first key '{}'): "
            "{} re-delete entries were not submitted: {}", round_number, shard, jobs.job_schedule_error->index,
            layout.blobKey(entries.front().entry.ref), pending_blob_entries, reason);
    errors.push_back(jobs.job_schedule_error->exception);
}

void ShardBlobDeleteCoordinator::logPendingBlobEntries(
    const std::vector<BlobEntryState> & entry_states, uint64_t pending_blob_entries) const
{
    const auto first_pending_state = std::ranges::find(entry_states, BlobEntryState::Pending);
    LOG_WARNING(logger, "CAS gc: {} re-delete entries were not sent after a failure (round {}, shard {}, first key '{}')",
        pending_blob_entries, round_number, shard, layout.blobKey(entries[first_pending_state - entry_states.begin()].entry.ref));
}

std::exception_ptr ShardBlobDeleteCoordinator::selectWaveError(
    const std::vector<std::exception_ptr> & errors, const std::exception_ptr & ranked_error)
{
    std::exception_ptr first_error;
    for (const auto & error : errors)
        if (!first_error || hasHigherErrorPriority(error, first_error))
            first_error = error;
    /// Missing from `errors` when recording its request failed.
    if (ranked_error && (!first_error || hasHigherErrorPriority(ranked_error, first_error)))
        first_error = ranked_error;
    return first_error;
}

ShardBlobDeleteCoordinator::WaveResult ShardBlobDeleteCoordinator::takeWaveResult(
    const Gc::IoJobsResult & jobs, uint64_t & schedule_failures, size_t & failed_blob_entries) &&
{
    if (test_hooks.wave_fault_hook)
        test_hooks.wave_fault_hook(Gc::BlobDeleteWaveFaultPoint::FinishWave);

    WaveResult result;
    std::vector<BlobEntryState> joined_entry_states;
    RequestFailures joined_failures;
    WaveDiagnostics joined_diagnostics;
    {
        std::lock_guard lock(blob_chunk_mutex);
        result.outcomes_by_blob_entry = std::move(outcomes_by_blob_entry);
        joined_entry_states = std::move(blob_entry_states);
        joined_failures.failed_chunks = std::move(request_failures.failed_chunks);
        /// Keep the original for `rankedRequestError` if any of the remaining bookkeeping throws.
        joined_failures.ranked_error = request_failures.ranked_error;
        joined_diagnostics = std::move(diagnostics);
    }
    if (test_hooks.wave_fault_hook)
        test_hooks.wave_fault_hook(Gc::BlobDeleteWaveFaultPoint::AfterResultStateTransfer);

    joined_diagnostics.logWarnings(logger, round_number, shard);
    std::vector<std::exception_ptr> errors;
    const uint64_t failed_chunk_entries = joined_failures.collectFailedChunkErrors(errors);
    logFailedChunks(joined_failures.failed_chunks, failed_chunk_entries);
    collectWorkerErrors(jobs, errors);

    const uint64_t pending_blob_entries = static_cast<uint64_t>(std::ranges::count(joined_entry_states, BlobEntryState::Pending));
    if (jobs.job_schedule_error)
        recordSchedulingFailure(jobs, pending_blob_entries, schedule_failures, errors);
    if (pending_blob_entries && jobs.ran_inline)
        logPendingBlobEntries(joined_entry_states, pending_blob_entries);

    const uint64_t entries_without_delete_outcome = failed_chunk_entries + pending_blob_entries;
    if (entries_without_delete_outcome)
    {
        ProfileEvents::increment(ProfileEvents::CASGCRetiredBodyDeleteFailed, entries_without_delete_outcome);
        failed_blob_entries += entries_without_delete_outcome;
    }

    result.error = selectWaveError(errors, joined_failures.ranked_error);
    /// A pending entry must fail the round before commit, or the commit would settle it without a delete outcome.
    if (entries_without_delete_outcome && !result.error)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS gc: {} blob delete rows were not deleted and no failure was recorded",
            entries_without_delete_outcome);

    return result;
}

}
