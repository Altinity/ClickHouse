#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcShardBlobDeleteWave.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRetry.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasLayout.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasBlobInDegree.h>

#include <Common/Exception.h>
#include <Common/ProfileEvents.h>
#include <Common/logger_useful.h>
#include <base/defines.h>
#include <fmt/format.h>

#include <algorithm>
#include <tuple>
#include <utility>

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

/// Only a transient store or transport failure of a one-attempt request is sent again. A one-key chunk already ran out
/// of retries, and a refusal, a credential failure or a local fault would fail the same way again.
bool isWorthSendingAgain(const std::exception_ptr & error)
{
    try
    {
        std::rethrow_exception(error);
    }
    catch (const std::exception & e)
    {
        /// `isTransientStoreFault` accepts these, but the same request would fail the same way.
        if (getExceptionErrorCode(error) == ErrorCodes::LIMIT_EXCEEDED || isMemoryLimitExceeded(e))
            return false;
        return isTransientStoreFault(e);
    }
    catch (...)
    {
        return false;
    }
}

void classifyFailure(DeleteRequestResult & result, const CasOperation & op, const size_t keys)
{
    const int code = getExceptionErrorCode(result.error);
    if (ownerStopRequested() || op.lostAdmission()
        || code == ErrorCodes::CAS_DELETE_MARKER || code == ErrorCodes::LOGICAL_ERROR || code == ErrorCodes::ABORTED)
        result.failure_action = DeleteFailureAction::StopWave;
    else if (isWorthSendingAgain(result.error))
    {
        result.failure_action = keys > 1 ? DeleteFailureAction::Requeue : DeleteFailureAction::FailKeys;
        result.failure_lowers_size = true;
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

const char * requestKindName(const AdaptiveDeleteChunkSize::ChunkParams & chunk)
{
    if (chunk.trial())
        return "trial request";
    return chunk.kind == AdaptiveDeleteChunkSize::Kind::Recovery ? "recovery request" : "request";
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

ShardBlobDeleteWave::ShardBlobDeleteWave(
    const BlobDeleteDependencies & dependencies, const std::vector<BodyDelete> & entries_, BlobDeleteStats & stats_)
    : entries(entries_)
    , stats(stats_)
    , layout(dependencies.layout)
    , round_number(dependencies.round_number)
    , shard(dependencies.shard)
    , logger(dependencies.logger)
    , mono_us_fn(dependencies.mono_us_fn)
    , test_hooks(dependencies.test_hooks)
{
}

DeleteRequestResult ShardBlobDeleteWave::sendRequest(
    CasOperation & op, const std::vector<size_t> & key_positions, const std::function<size_t()> & /*shorten_request*/)
{
    DeleteRequestResult result;
    try
    {
        std::vector<ConditionalRemove> request;
        request.reserve(key_positions.size());
        for (const size_t blob_entry_position : key_positions)
        {
            /// The fold authorized this incarnation using this exact raw token.
            const auto & blob_entry = entries[blob_entry_position];
            chassert(blob_entry.observed);
            request.push_back({layout.blobKey(blob_entry.entry.ref), blob_entry.observed->etag});
        }
        /// One attempt for a multi-key chunk: what it left unanswered comes back through the queue.
        const uint64_t started_us = mono_us_fn();
        (void)op.removeManyByConditional(
            request, key_positions.size() == 1 ? Retry::standard() : Retry::once(), &result.attempt_stats, &result.outcomes);
        const uint64_t answered_us = mono_us_fn();
        result.elapsed_us = answered_us > started_us ? answered_us - started_us : 0;
    }
    catch (...)
    {
        result.error = std::current_exception();
        if (const ReportRank rank = reportRank(result.error); rank != ReportRank::Other)
        {
            std::lock_guard lock(ranked_error_mutex);
            if (!ranked_error || rank < reportRank(ranked_error))
                ranked_error = result.error;
        }
        classifyFailure(result, op, key_positions.size());
    }
    return result;
}

/// Update the event and report together so `CASBlobsDeleted` and `system.cas_gc_log.blobs_deleted` count the same deletes.
void ShardBlobDeleteWave::onKeyOutcome(size_t key_position, Removal outcome)
{
    ++stats.bodies_deleted;
    switch (outcome)
    {
        case Removal::Removed:
            break;
        case Removal::Gone:
            ++stats.absent;
            break;
        case Removal::Mismatch:
            ++stats.replaced;
            return;
    }
    ++stats.deleted;
    ProfileEvents::increment(ProfileEvents::CASBlobsDeleted);
    ProfileEvents::increment(ProfileEvents::CASBlobsDeletedBytes, entries[key_position].entry.size);
}

void ShardBlobDeleteWave::onSizeChange(const DeleteSizeChange & size_change) const
{
    if (size_change.size_after != size_change.size_before)
        LOG_DEBUG(logger, "CAS gc: blob delete requests go from {} to {} keys after a {} {} (round {}, shard {})", size_change.size_before,
            size_change.size_after, requestKindName(size_change.chunk_params),
            size_change.request_failed ? "that failed" : fmt::format("answered in {} ms", size_change.elapsed_us / 1000),
            round_number, shard);
    /// Only a hold that ends removes the ceiling; a bad answer sets or lowers it.
    if (size_change.ceiling_before && size_change.ceiling_after == 0)
        LOG_DEBUG(logger, "CAS gc: the blob delete request ceiling of {} keys ended (round {}, shard {})", size_change.ceiling_before,
            round_number, shard);
}

std::exception_ptr ShardBlobDeleteWave::rankedRequestError() const noexcept
{
    std::lock_guard lock(ranked_error_mutex);
    return ranked_error;
}

bool ShardBlobDeleteWave::hasHigherErrorPriority(const std::exception_ptr & candidate, const std::exception_ptr & previous)
{
    return reportRank(candidate) < reportRank(previous);
}

void ShardBlobDeleteWave::logRequestWarnings(const DeleteWaveResult & wave_result) const
{
    if (const auto & lowering = wave_result.first_ceiling_lowering)
    {
        const String answer_text = !lowering->error ? fmt::format("was answered after {} ms", lowering->elapsed_us / 1000)
            : lowering->partly_answered
                ? fmt::format("left {} keys unanswered: {}", lowering->unanswered_keys, getExceptionMessage(lowering->error, false))
                : fmt::format("failed: {}", getExceptionMessage(lowering->error, false));
        LOG_WARNING(logger, "CAS gc: {} slow or failed blob delete requests lowered the request ceiling (round {}, shard {}); "
            "the first: a {} of {} keys {}; the ceiling is {} keys for {} answered requests", wave_result.ceiling_lowerings,
            round_number, shard, requestKindName(lowering->chunk_params), lowering->chunk_params.keys, answer_text,
            lowering->ceiling_keys, lowering->ceiling_hold_requests);
    }
    if (wave_result.chunks_requeued)
        LOG_WARNING(logger, "CAS gc: {} blob delete requests failed and their unanswered keys went back to the queue "
            "(round {}, shard {}): {}", wave_result.chunks_requeued, round_number, shard,
            getExceptionMessage(wave_result.first_requeue_error, false));
}

void ShardBlobDeleteWave::logFailedRequests(const std::vector<DeleteFailure> & failures, uint64_t failed_entries) const
{
    if (failures.empty())
        return;

    /// A refusal such as `AccessDenied` repeats for every request of the wave: one warning names the first.
    const DeleteFailure & first = failures.front();
    const size_t first_position = first.first_key_position.value();
    const String others = failures.size() == 1 ? ""
        : fmt::format("; {} more requests failed for good with {} keys", failures.size() - 1, failed_entries - first.keys);
    LOG_WARNING(logger, "CAS gc: delete chunk job failed (round {}, shard {}, row {}, {} keys, first key '{}'): {}{}",
        round_number, shard, first_position, first.keys,
        layout.blobKey(entries[first_position].entry.ref), getExceptionMessage(first.error, false), others);
}

void ShardBlobDeleteWave::collectWorkerErrors(const DeleteJobsResult & jobs, std::vector<std::exception_ptr> & errors) const
{
    for (const auto & error : jobs.job_errors)
    {
        LOG_WARNING(logger, "CAS gc: a blob delete worker failed (round {}, shard {}): {}", round_number, shard,
            getExceptionMessage(error, false));
        errors.push_back(error);
    }
}

void ShardBlobDeleteWave::recordSchedulingFailure(
    const DeleteJobsResult & jobs, size_t workers, uint64_t pending_blob_entries, std::vector<std::exception_ptr> & errors)
{
    ++stats.scheduling_failures;
    const String reason = getExceptionMessage(jobs.job_schedule_error->exception, false);
    if (jobs.ran_inline)
        LOG_WARNING(logger, "CAS gc: scheduling delete chunk job failed (round {}, shard {}, worker {}): {} of {} workers "
            "delete the shard: {}", round_number, shard, jobs.job_schedule_error->worker_index, jobs.scheduled + 1, workers, reason);
    else
        LOG_WARNING(logger, "CAS gc: scheduling delete chunk job failed (round {}, shard {}, worker {}, first key '{}'): "
            "{} re-delete entries were not submitted: {}", round_number, shard, jobs.job_schedule_error->worker_index,
            layout.blobKey(entries.front().entry.ref), pending_blob_entries, reason);
    errors.push_back(jobs.job_schedule_error->exception);
}

void ShardBlobDeleteWave::logPendingBlobEntries(const std::vector<DeleteKeyState> & entry_states, uint64_t pending_blob_entries) const
{
    const auto first_pending_state = std::ranges::find(entry_states, DeleteKeyState::Pending);
    LOG_WARNING(logger, "CAS gc: {} re-delete entries remained pending after a failure (round {}, shard {}, first key '{}')",
        pending_blob_entries, round_number, shard, layout.blobKey(entries[first_pending_state - entry_states.begin()].entry.ref));
}

std::exception_ptr ShardBlobDeleteWave::selectWaveError(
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

BlobDeleteResult ShardBlobDeleteWave::takeResult(DeleteCoordinator && coordinator, const DeleteJobsResult & jobs)
{
    if (test_hooks.wave_fault_hook)
        test_hooks.wave_fault_hook(DeleteWaveFaultPoint::FinishWave);
    const size_t workers = coordinator.workerCount();
    DeleteWaveResult wave_result = std::move(coordinator).takeResult();
    if (test_hooks.wave_fault_hook)
        test_hooks.wave_fault_hook(DeleteWaveFaultPoint::AfterResultStateTransfer);

    logRequestWarnings(wave_result);
    /// The rank decides which failure the round reports, then whether the request failed before the wave stopped, then
    /// fold order.
    auto & failures = wave_result.failures;
    std::ranges::sort(failures, {}, [](const DeleteFailure & failure)
    {
        return std::tuple{reportRank(failure.error), failure.request_failed_after_stop, failure.first_key_position};
    });
    std::vector<std::exception_ptr> errors;
    std::vector<std::exception_ptr> errors_after_stop;
    uint64_t failed_entries = 0;
    for (const DeleteFailure & failure : failures)
    {
        /// The store may already have removed some blobs. The next round rechecks every pending entry.
        failed_entries += failure.keys;
        (failure.request_failed_after_stop ? errors_after_stop : errors).push_back(failure.error);
    }
    logFailedRequests(failures, failed_entries);
    collectWorkerErrors(jobs, errors);

    const uint64_t pending_blob_entries = static_cast<uint64_t>(std::ranges::count(wave_result.key_states, DeleteKeyState::Pending));
    if (jobs.job_schedule_error)
        recordSchedulingFailure(jobs, workers, pending_blob_entries, errors);
    errors.insert(errors.end(), errors_after_stop.begin(), errors_after_stop.end());
    if (pending_blob_entries && jobs.ran_inline)
        logPendingBlobEntries(wave_result.key_states, pending_blob_entries);

    const uint64_t entries_without_delete_outcome = failed_entries + pending_blob_entries;
    if (entries_without_delete_outcome)
    {
        ProfileEvents::increment(ProfileEvents::CASGCRetiredBodyDeleteFailed, entries_without_delete_outcome);
        stats.failed_blob_entries += entries_without_delete_outcome;
    }

    BlobDeleteResult result{
        .outcomes_by_blob_entry = std::move(wave_result.outcomes_by_position),
        .error = selectWaveError(errors, rankedRequestError())};
    /// A pending entry must fail the round before commit, or the commit would settle it without a delete outcome.
    if (entries_without_delete_outcome && !result.error)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS gc: {} blob delete rows were not deleted and no failure was recorded",
            entries_without_delete_outcome);

    return result;
}

}
