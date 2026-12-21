#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcBlobDeleteWave.h>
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

struct BlobDeleteWave::FailedChunk
{
    size_t first_row;
    size_t keys;
    std::exception_ptr error;
    ReportRank rank;
};

struct BlobDeleteWave::ChunkRequestResult
{
    std::vector<Removal> answers;
    /// On failure, keep each known answer at its original request position.
    std::vector<std::optional<Removal>> partial_answers;
    ConditionalDeleteAttemptStats stats;
    std::exception_ptr error;
    ChunkFailure failure = ChunkFailure::Final;
    uint64_t elapsed_us = 0;
};

/// The worker owns exceptional cleanup. Moving a chunk or destroying the moved-from object cannot release a slot.
struct BlobDeleteWave::InFlightDeleteChunk
{
    InFlightDeleteChunk(BlobChunkSize & controller_, const Batch & batch, size_t max_keys_per_assignment, size_t total_queued_keys);
    InFlightDeleteChunk(InFlightDeleteChunk &&) noexcept = default;

    void onAnswered(uint64_t elapsed_us, uint64_t request_attempt_timeout_ms)
    {
        controller.onAnswered(plan, std::chrono::microseconds(static_cast<int64_t>(elapsed_us)), request_attempt_timeout_ms);
        controller_slot_released = true;
    }

    void onPartlyAnswered()
    {
        controller.onPartlyAnswered(plan);
        controller_slot_released = true;
    }

    size_t onFailed()
    {
        const size_t max_keys = controller.onFailed(plan);
        controller_slot_released = true;
        return max_keys;
    }

    void onAbandoned()
    {
        controller.onAbandoned(plan);
        controller_slot_released = true;
    }

    BlobChunkSize & controller;
    BlobChunkSize::Chunk plan;
    std::vector<size_t> rows;
    bool controller_slot_released = false;
    bool settled = false;
};

size_t BlobDeleteWave::failedRequestCount() const
{
    return failed_chunks.size();
}

bool BlobDeleteWave::hasHigherErrorPriority(const std::exception_ptr & candidate, const std::exception_ptr & previous)
{
    return reportRank(candidate) < reportRank(previous);
}

BlobDeleteWave::BlobDeleteWave(
    Gc & gc, const Gc::RedeleteRoundContext & ctx, const std::vector<BodyDelete> & entries_, size_t concurrency, const Layout & layout_)
    : entries(entries_)
    , layout(layout_)
    , round_number(ctx.event_round.round_number)
    , shard(ctx.shard)
    , answer_counters{ctx.report.bodies_deleted, ctx.report.deleted, ctx.report.absent, ctx.report.replaced}
    , limit(gc.conditionalDeleteKeyLimit())
    , attempt_timeout_ms(gc.store->poolConfig().cas_request_budget.attempt_timeout_ms)
    , workers(std::min(std::max<size_t>(concurrency, 1), entries.size()))
    , blob_chunk_size(gc.blob_chunk_size)
    , blob_chunk_mutex(gc.blob_chunk_mutex)
    , logger(gc.logger)
    , mono_us_fn(gc.mono_us_fn)
    , blob_chunk_hook(gc.blob_chunk_hook)
    , wave_stopped_hook(gc.store->poolConfig().gc_blob_wave_stopped_hook_for_test)
    , blob_delete_wave_fault_hook(gc.blob_delete_wave_fault_hook)
    , blob_delete_worker_hook(gc.blob_delete_worker_hook)
    , queued_keys(entries.size())
    , rows(entries.size(), Row::Unsent)
    , outcomes_by_row(entries.size())
{
    std::vector<size_t> all_rows(entries.size());
    std::iota(all_rows.begin(), all_rows.end(), size_t{0});
    pending_delete_batches.push_back(Batch{.rows = std::move(all_rows), .max_keys = limit});

    std::lock_guard lock(blob_chunk_mutex);
    blob_chunk_size.configureForWave(limit, workers, entries.size());
}

BlobDeleteWave::~BlobDeleteWave()
{
    std::lock_guard lock(blob_chunk_mutex);
    blob_chunk_size.endWave();
}

bool BlobDeleteWave::isStopped() const
{
    std::lock_guard lock(blob_chunk_mutex);
    return stopped;
}

std::optional<BlobDeleteWave::InFlightDeleteChunk> BlobDeleteWave::waitAndTakeChunk()
{
    UniqueLock lock(blob_chunk_mutex);
    /// An empty queue is not the end while chunks are in flight: a failed one puts its keys back.
    queue_changed.wait(lock.getUnderlyingLock(), [&]() TSA_REQUIRES(blob_chunk_mutex)
    {
        const bool ready = stopped || !pending_delete_batches.empty() || in_flight == 0;
        if (!ready && blob_delete_worker_hook)
            blob_delete_worker_hook(Gc::BlobDeleteWorkerPoint::WaitForWork, in_flight);
        return ready;
    });
    if (stopped || pending_delete_batches.empty())
    {
        if (blob_delete_worker_hook)
            blob_delete_worker_hook(Gc::BlobDeleteWorkerPoint::ExitWorker, in_flight);
        return std::nullopt;
    }

    return takeNextChunk();
}

BlobDeleteWave::InFlightDeleteChunk BlobDeleteWave::takeNextChunk()
{
    Batch & batch = pending_delete_batches.front();
    /// A pass spans `workers` consecutive chunk assignments. Split the remaining keys evenly across
    /// the rest of the pass so a small wave can keep all workers busy.
    const size_t assignments_left_in_pass = workers - chunks_assigned % workers;
    const size_t max_keys_per_assignment = (queued_keys + assignments_left_in_pass - 1) / assignments_left_in_pass;

    InFlightDeleteChunk chunk(blob_chunk_size, batch, max_keys_per_assignment, queued_keys);
    batch.next += chunk.plan.keys;
    queued_keys -= chunk.plan.keys;
    ++chunks_assigned;
    if (batch.resend)
        attempt_stats.keys_resent += chunk.plan.keys;
    if (batch.next == batch.rows.size())
        pending_delete_batches.pop_front();
    ++in_flight;
    if (blob_chunk_hook)
        blob_chunk_hook(chunk.plan, false);
    return chunk;
}

BlobDeleteWave::InFlightDeleteChunk::InFlightDeleteChunk(
    BlobChunkSize & controller_, const Batch & batch, const size_t max_keys_per_assignment, const size_t total_queued_keys)
    : controller(controller_)
{
    const size_t max_keys_from_batch = std::min(batch.max_keys, batch.rows.size() - batch.next);
    /// Reserve before `take` can claim a trial or recovery slot. The worker installs its cleanup guard after construction.
    rows.reserve(max_keys_from_batch);
    plan = controller.take(max_keys_from_batch, max_keys_per_assignment, total_queued_keys);
    const auto first = batch.rows.begin() + static_cast<std::ptrdiff_t>(batch.next);
    rows.assign(first, first + static_cast<std::ptrdiff_t>(plan.keys));
}

BlobDeleteWave::ChunkRequestResult BlobDeleteWave::send(const InFlightDeleteChunk & chunk, CasOperation & job_op)
{
    ChunkRequestResult result;
    try
    {
        std::vector<ConditionalRemove> request;
        request.reserve(chunk.rows.size());
        for (const size_t row : chunk.rows)
        {
            /// The fold authorized this incarnation using this exact raw token.
            chassert(entries[row].observed);
            request.push_back({layout.blobKey(entries[row].entry.ref), entries[row].observed->etag});
        }
        /// One attempt for a multi-key chunk: what it left unanswered comes back through the queue.
        const uint64_t started_us = mono_us_fn();
        result.answers = job_op.removeManyByConditional(
            request, chunk.rows.size() == 1 ? Retry::standard() : Retry::once(), &result.stats, &result.partial_answers);
        const uint64_t answered_us = mono_us_fn();
        result.elapsed_us = answered_us > started_us ? answered_us - started_us : 0;
    }
    catch (...)
    {
        result.error = std::current_exception();
        if (const ReportRank rank = reportRank(result.error); rank != ReportRank::Other)
        {
            std::lock_guard lock(blob_chunk_mutex);
            if (!ranked_error || rank < reportRank(ranked_error))
                ranked_error = result.error;
        }
        /// Classification can call the liveness callback, which locks `blob_chunk_mutex`.
        result.failure = classifyChunkFailure(result.error, job_op, chunk.rows.size());
    }
    return result;
}

void BlobDeleteWave::runWorkerLoop(CasOperation & job_op)
{
    while (auto chunk = waitAndTakeChunk())
    {
        /// Stop the wave and wake workers waiting for this chunk if it fails before normal settlement.
        SCOPE_EXIT({
            if (chunk->settled)
                return;
            {
                std::lock_guard lock(blob_chunk_mutex);
                --in_flight;
                if (!chunk->controller_slot_released)
                    chunk->onAbandoned();
                if (blob_chunk_hook)
                    blob_chunk_hook(chunk->plan, true);
                stopped = true;
            }
            queue_changed.notify_all();
        });
        const auto request_result = send(*chunk, job_op);
        complete(*chunk, request_result);
    }
}

/// Record each answer under the queue lock before later bookkeeping can fail the round.
/// Update the event and report together so `CASBlobsDeleted` and `system.cas_gc_log.blobs_deleted` count the same deletes.
void BlobDeleteWave::recordRowDeleteOutcome(size_t row, Removal delete_outcome)
{
    rows[row] = Row::Answered;
    outcomes_by_row[row] = delete_outcome;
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
    ProfileEvents::increment(ProfileEvents::CASBlobsDeletedBytes, entries[row].entry.size);
}

void BlobDeleteWave::recordFailedRequest(
    size_t first_row, const std::vector<size_t> & unanswered, const std::exception_ptr & error)
{
    failed_chunks.push_back(FailedChunk{first_row, unanswered.size(), error, reportRank(error)});
    for (const size_t row : unanswered)
        rows[row] = Row::Failed;
}

void BlobDeleteWave::complete(InFlightDeleteChunk & chunk, const ChunkRequestResult & request_result)
{
    const auto & request_error = request_result.error;
    std::vector<size_t> unanswered;
    bool partly_answered = false;
    if (request_error)
    {
        if (blob_delete_worker_hook)
            blob_delete_worker_hook(Gc::BlobDeleteWorkerPoint::BeforeUnansweredReserve, std::nullopt);
        unanswered.reserve(chunk.rows.size());
        for (size_t i = 0; i < chunk.rows.size(); ++i)
        {
            if (i < request_result.partial_answers.size() && request_result.partial_answers[i])
                partly_answered = true;
            else
                unanswered.push_back(chunk.rows[i]);
        }
    }
    const size_t unanswered_keys = unanswered.size();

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
        if (!request_error)
        {
            chassert(request_result.answers.size() == chunk.rows.size());
            for (size_t i = 0; i < chunk.rows.size(); ++i)
                recordRowDeleteOutcome(chunk.rows[i], request_result.answers[i]);
            chunk.onAnswered(request_result.elapsed_us, attempt_timeout_ms);
        }
        else
        {
            for (size_t i = 0; i < request_result.partial_answers.size(); ++i)
                if (request_result.partial_answers[i])
                    recordRowDeleteOutcome(chunk.rows[i], *request_result.partial_answers[i]);
            if (request_result.failure == ChunkFailure::Requeue && !unanswered.empty())
            {
                /// A partial answer says the store is up: only its unanswered keys go back, at the same size.
                size_t max_keys = chunk.plan.keys;
                if (partly_answered)
                    chunk.onPartlyAnswered();
                else
                    max_keys = chunk.onFailed();
                queued_keys += unanswered.size();
                if (blob_delete_worker_hook)
                    blob_delete_worker_hook(Gc::BlobDeleteWorkerPoint::BeforeRetryInsert, std::nullopt);
                pending_delete_batches.push_front(Batch{.rows = std::move(unanswered), .max_keys = max_keys, .resend = true});
                if (!first_requeue_error)
                    first_requeue_error = request_error;
                ++chunks_requeued;
            }
            else
            {
                if (request_result.failure == ChunkFailure::Exhausted)
                    chunk.onFailed();
                else
                    chunk.onAbandoned();
                const size_t first_row = unanswered.empty() ? chunk.rows.front() : unanswered.front();
                recordFailedRequest(first_row, unanswered, request_error);
                if (request_result.failure == ChunkFailure::StopWave)
                    stopped = stopped_wave = true;
            }
        }
        attempt_stats.attempts_no_response += request_result.stats.attempts_no_response;
        attempt_stats.keys_resent += request_result.stats.keys_resent;
        attempt_stats.throttle_answers += request_result.stats.throttle_answers;
        size_after = blob_chunk_size.next(limit);
        ceiling_after = blob_chunk_size.ceiling();
        if (blob_chunk_size.lowerings() != lowerings_before && !ceiling_lowerings++)
        {
            const String answer_text = !request_error ? fmt::format("was answered after {} ms", request_result.elapsed_us / 1000)
                : partly_answered ? fmt::format("left {} keys unanswered: {}", unanswered_keys, getExceptionMessage(request_error, false))
                                  : fmt::format("failed: {}", getExceptionMessage(request_error, false));
            first_ceiling_lowering = fmt::format("a {} of {} keys {}; the ceiling is {} keys for {} answered requests",
                requestKindName(chunk.plan), chunk.plan.keys, answer_text, ceiling_after, blob_chunk_size.ceilingHold());
        }
        if (blob_chunk_hook)
            blob_chunk_hook(chunk.plan, true);
        --in_flight;
        chunk.settled = true;
    }
    queue_changed.notify_all();
    if (stopped_wave && wave_stopped_hook)
        wave_stopped_hook();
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

BlobDeleteWave::WaveResult BlobDeleteWave::buildWaveResult(
    const Gc::IoJobsResult & jobs, uint64_t & schedule_failures, size_t & failed_rows)
{
    if (blob_delete_wave_fault_hook)
        blob_delete_wave_fault_hook(Gc::BlobDeleteWaveFaultPoint::FinishWave);
    if (ceiling_lowerings)
        LOG_WARNING(logger, "CAS gc: {} slow or failed blob delete requests lowered the request ceiling (round {}, shard {}); "
            "the first: {}", ceiling_lowerings, round_number, shard, first_ceiling_lowering);
    if (chunks_requeued)
        LOG_WARNING(logger, "CAS gc: {} blob delete requests failed and their unanswered keys went back to the queue "
            "(round {}, shard {}): {}", chunks_requeued, round_number, shard, getExceptionMessage(first_requeue_error, false));

    /// The rank decides which failure the round reports, then fold order.
    std::ranges::sort(failed_chunks, {}, [](const FailedChunk & chunk) { return std::pair{chunk.rank, chunk.first_row}; });
    std::vector<std::exception_ptr> errors;
    uint64_t rows_not_deleted = 0;
    for (const FailedChunk & chunk : failed_chunks)
    {
        /// The store may already have removed some bodies. The next round rechecks every pending row.
        rows_not_deleted += chunk.keys;
        errors.push_back(chunk.error);
    }
    /// A refusal such as `AccessDenied` repeats for every request of the wave: one warning names the first.
    if (!failed_chunks.empty())
    {
        const FailedChunk & first = failed_chunks.front();
        const String others = failed_chunks.size() == 1 ? ""
            : fmt::format("; {} more requests failed for good with {} keys", failed_chunks.size() - 1, rows_not_deleted - first.keys);
        LOG_WARNING(logger, "CAS gc: delete chunk job failed (round {}, shard {}, row {}, {} keys, first key '{}'): {}{}",
            round_number, shard, first.first_row, first.keys, layout.blobKey(entries[first.first_row].entry.ref),
            getExceptionMessage(first.error, false), others);
    }
    for (const auto & error : jobs.job_errors)
    {
        LOG_WARNING(logger, "CAS gc: a blob delete worker failed (round {}, shard {}): {}", round_number, shard,
            getExceptionMessage(error, false));
        errors.push_back(error);
    }
    const auto first_unsent = std::ranges::find(rows, Row::Unsent);
    const uint64_t unsent = static_cast<uint64_t>(std::ranges::count(rows, Row::Unsent));
    if (jobs.job_schedule_error)
    {
        ++schedule_failures;
        const String reason = getExceptionMessage(jobs.job_schedule_error->exception, false);
        if (jobs.ran_inline)
            LOG_WARNING(logger, "CAS gc: scheduling delete chunk job failed (round {}, shard {}, worker {}): {} of {} workers "
                "delete the shard: {}", round_number, shard, jobs.job_schedule_error->index, jobs.scheduled + 1, workers, reason);
        else
            LOG_WARNING(logger, "CAS gc: scheduling delete chunk job failed (round {}, shard {}, worker {}, first key '{}'): "
                "{} re-delete entries were not submitted: {}", round_number, shard, jobs.job_schedule_error->index,
                layout.blobKey(entries.front().entry.ref), unsent, reason);
        errors.push_back(jobs.job_schedule_error->exception);
    }
    if (unsent && jobs.ran_inline)
        LOG_WARNING(logger, "CAS gc: {} re-delete entries were not sent after a failure (round {}, shard {}, first key '{}')",
            unsent, round_number, shard, layout.blobKey(entries[first_unsent - rows.begin()].entry.ref));
    rows_not_deleted += unsent;
    if (rows_not_deleted)
    {
        ProfileEvents::increment(ProfileEvents::CASGCRetiredBodyDeleteFailed, rows_not_deleted);
        failed_rows += rows_not_deleted;
    }

    std::exception_ptr first_error;
    for (const auto & error : errors)
        if (!first_error || hasHigherErrorPriority(error, first_error))
            first_error = error;
    /// Missing from `errors` when recording its request failed.
    if (ranked_error && (!first_error || hasHigherErrorPriority(ranked_error, first_error)))
        first_error = ranked_error;
    /// A row left unsent must fail the round before its commit, or the commit would settle it without a delete.
    if (rows_not_deleted && !first_error)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS gc: {} blob delete rows were not deleted and no failure was recorded",
            rows_not_deleted);

    return {std::move(outcomes_by_row), std::move(first_error)};
}

}
