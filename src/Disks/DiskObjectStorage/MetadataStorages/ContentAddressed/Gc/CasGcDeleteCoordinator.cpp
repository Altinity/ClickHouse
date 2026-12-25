#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcDeleteCoordinator.h>
#include <Common/UniqueLock.h>
#include <base/scope_guard.h>

#include <algorithm>
#include <chrono>
#include <numeric>
#include <utility>

namespace DB::Cas
{

/// The worker loop owns exceptional cleanup. Moving a chunk or destroying the moved-from object cannot release a slot.
/// A shortened request obtains new parameters within the same assignment.
struct DeleteCoordinator::InFlightDeleteChunk
{
    std::vector<size_t> key_positions;
    AdaptiveDeleteChunkSize::ChunkParams chunk_params;
    size_t max_keys_per_chunk = 0;
    size_t max_keys_per_request = 0;
    bool one_by_one = false;
    bool size_slot_released = true;
    bool settled = false;

    void takeParams(AdaptiveDeleteChunkSize & controller, size_t allowed, size_t max_per_assignment, size_t remaining)
    {
        chassert(size_slot_released);
        chunk_params = controller.take(allowed, max_per_assignment, remaining);
        size_slot_released = false;
    }

    void onAnswered(AdaptiveDeleteChunkSize & controller, uint64_t elapsed_us, uint64_t attempt_timeout_ms)
    {
        controller.onAnswered(chunk_params, std::chrono::microseconds(static_cast<int64_t>(elapsed_us)), attempt_timeout_ms);
        size_slot_released = true;
    }

    void onPartlyAnswered(AdaptiveDeleteChunkSize & controller)
    {
        controller.onPartlyAnswered(chunk_params);
        size_slot_released = true;
    }

    size_t onFailed(AdaptiveDeleteChunkSize & controller)
    {
        const size_t max_keys = controller.onFailed(chunk_params);
        size_slot_released = true;
        return max_keys;
    }

    void onAbandoned(AdaptiveDeleteChunkSize & controller)
    {
        controller.onAbandoned(chunk_params);
        size_slot_released = true;
    }
};

struct DeleteCoordinator::UnansweredKeys
{
    std::vector<size_t> key_positions;
    bool has_known_answers = false;

    static UnansweredKeys collect(const std::vector<size_t> & chunk_key_positions, const std::vector<std::optional<Removal>> & outcomes)
    {
        UnansweredKeys unanswered;
        unanswered.key_positions.reserve(chunk_key_positions.size());
        for (size_t position_in_chunk = 0; position_in_chunk < chunk_key_positions.size(); ++position_in_chunk)
        {
            if (position_in_chunk < outcomes.size() && outcomes[position_in_chunk])
                unanswered.has_known_answers = true;
            else
                unanswered.key_positions.push_back(chunk_key_positions[position_in_chunk]);
        }
        return unanswered;
    }
};

DeleteCoordinator::DeleteCoordinator(
    DeleteWave & wave_, DeleteWaveSettings settings_, const GuardedDeleteChunkSize & guarded_chunk_size,
    const DeleteTestHooks & test_hooks_)
    : wave(wave_)
    , settings(std::move(settings_))
    , test_hooks(test_hooks_)
    , mutex(guarded_chunk_size.mutex)
    , chunk_size(guarded_chunk_size.chunk_size)
    , queued_keys(settings.key_count)
{
    chassert(settings.key_count > 0 && settings.workers > 0);
    chassert(settings.max_keys_per_request > 0 && settings.max_keys_per_request <= kBulkDeleteMaxKeys);

    std::vector<size_t> all_key_positions(settings.key_count);
    std::iota(all_key_positions.begin(), all_key_positions.end(), size_t{0});

    std::lock_guard lock(mutex);
    result.outcomes_by_position.resize(settings.key_count);
    result.key_states.resize(settings.key_count, DeleteKeyState::Pending);
    result.failures.reserve(settings.workers + 2);
    result.max_keys_per_request = settings.max_keys_per_request;
    pending_work.push_back(
        PendingDeleteWork{.key_positions = std::move(all_key_positions), .max_keys_per_chunk = settings.max_keys_per_request});
    chunk_size.configureForWave(settings.max_keys_per_request, settings.workers, settings.key_count);
}

DeleteCoordinator::~DeleteCoordinator()
{
    std::lock_guard lock(mutex);
    chunk_size.discardIncompleteChunkSizeComparison();
}

void DeleteCoordinator::runWorkerLoop(CasOperation & op)
{
    while (auto chunk = waitAndTakeChunk())
    {
        SCOPE_EXIT({
            if (!chunk->settled)
                abandonChunk(*chunk);
        });
        completeChunk(*chunk, wave.sendRequest(op, chunk->key_positions, [&] { return shortenRequest(*chunk); }));
    }
}

void DeleteCoordinator::failWave(std::exception_ptr error)
{
    {
        std::lock_guard lock(mutex);
        result.failures.push_back(DeleteFailure{.error = std::move(error)});
        requestStop();
    }
    queue_changed.notify_all();
}

DeleteWaveTotals DeleteCoordinator::totals() const
{
    std::lock_guard lock(mutex);
    DeleteWaveTotals joined_totals = wave_totals;
    joined_totals.failures = result.failures.size();
    return joined_totals;
}

DeleteWaveResult DeleteCoordinator::takeResult() &&
{
    std::lock_guard lock(mutex);
    return std::move(result);
}

void DeleteCoordinator::observeQueue(DeleteWorkerPoint point) const
{
    if (test_hooks.worker_hook)
        test_hooks.worker_hook(point, DeleteQueueSnapshot{.in_flight = in_flight, .queued_keys = queued_keys});
}

bool DeleteCoordinator::waitForWork(std::unique_lock<std::mutex> & lock)
{
    queue_changed.wait(lock, [&]() TSA_REQUIRES(mutex)
    {
        /// An in-flight request can put unanswered keys back into an empty queue.
        const bool should_wait = !isStopped() && pending_work.empty() && in_flight != 0;
        if (should_wait)
            observeQueue(DeleteWorkerPoint::WaitForWork);
        return !should_wait;
    });
    return !isStopped() && !pending_work.empty();
}

std::optional<DeleteCoordinator::InFlightDeleteChunk> DeleteCoordinator::waitAndTakeChunk()
{
    while (true)
    {
        {
            UniqueLock lock(mutex);
            if (!waitForWork(lock.getUnderlyingLock()))
            {
                observeQueue(DeleteWorkerPoint::ExitWorker);
                return std::nullopt;
            }
            if (!settings.reread_max_keys_per_request || !wave_totals.chunks_assigned)
                return takeNextChunk();
        }
        const size_t max_keys_per_request = settings.reread_max_keys_per_request();
        std::lock_guard lock(mutex);
        result.max_keys_per_request = std::min(result.max_keys_per_request, max_keys_per_request);
        if (!isStopped() && !pending_work.empty())
            return takeNextChunk();
    }
}

size_t DeleteCoordinator::maxKeysPerAssignment() const
{
    /// A pass spans one assignment per worker. Split the remaining keys evenly across
    /// the rest of the pass so a small wave can keep all workers busy.
    const size_t assignments_left_in_pass = settings.workers - wave_totals.chunks_assigned % settings.workers;
    return (queued_keys + assignments_left_in_pass - 1) / assignments_left_in_pass;
}

DeleteCoordinator::InFlightDeleteChunk DeleteCoordinator::takeNextChunk()
{
    PendingDeleteWork & work_item = pending_work.front();
    const size_t allowed = std::min(
        {work_item.max_keys_per_chunk, result.max_keys_per_request, work_item.key_positions.size() - work_item.next_unassigned_index});
    InFlightDeleteChunk chunk;
    chunk.max_keys_per_chunk = work_item.max_keys_per_chunk;
    chunk.max_keys_per_request = result.max_keys_per_request;
    chunk.one_by_one = delete_one_by_one;
    /// Allocate before taking a trial or recovery slot. Copying the selected positions into this vector cannot throw.
    chunk.key_positions.reserve(allowed);
    chunk.takeParams(chunk_size, allowed, settings.spread_keys_over_workers ? maxKeysPerAssignment() : allowed, queued_keys);
    queued_keys -= chunk.chunk_params.keys;
    ++wave_totals.chunks_assigned;
    ++in_flight;

    const auto first = work_item.key_positions.begin() + static_cast<std::ptrdiff_t>(work_item.next_unassigned_index);
    chunk.key_positions.assign(first, first + static_cast<std::ptrdiff_t>(chunk.chunk_params.keys));
    work_item.next_unassigned_index += chunk.chunk_params.keys;
    if (work_item.is_retry)
        wave_totals.attempt_stats.keys_resent += chunk.chunk_params.keys;
    if (work_item.next_unassigned_index == work_item.key_positions.size())
        pending_work.pop_front();
    if (test_hooks.chunk_hook)
        test_hooks.chunk_hook(chunk.chunk_params, false);
    return chunk;
}

size_t DeleteCoordinator::shortenRequest(InFlightDeleteChunk & chunk)
{
    std::lock_guard lock(mutex);
    const size_t size_before = chunk_size.next(chunk.max_keys_per_request);
    const size_t max_keys = std::min(chunk.onFailed(chunk_size), result.max_keys_per_request);
    wave_totals.size_reductions += chunk_size.next(chunk.max_keys_per_request) < size_before;
    chunk.takeParams(chunk_size, max_keys, max_keys, chunk.key_positions.size());
    return chunk.chunk_params.keys;
}

void DeleteCoordinator::abandonChunk(InFlightDeleteChunk & chunk)
{
    {
        std::lock_guard lock(mutex);
        chassert(in_flight > 0);
        --in_flight;
        chunk.settled = true;
        if (!chunk.size_slot_released)
            chunk.onAbandoned(chunk_size);
        if (test_hooks.chunk_hook)
            test_hooks.chunk_hook(chunk.chunk_params, true);
        requestStop();
    }
    queue_changed.notify_all();
}

/// Record each answer under the queue lock before later bookkeeping can fail the round.
void DeleteCoordinator::recordOutcomes(const InFlightDeleteChunk & chunk, const DeleteRequestResult & request_result)
{
    chassert(request_result.outcomes.size() <= chunk.key_positions.size());
    for (size_t position_in_chunk = 0; position_in_chunk < request_result.outcomes.size(); ++position_in_chunk)
    {
        if (const auto & outcome = request_result.outcomes[position_in_chunk])
        {
            const size_t key_position = chunk.key_positions[position_in_chunk];
            result.key_states[key_position] = DeleteKeyState::Answered;
            result.outcomes_by_position[key_position] = outcome;
            wave.onKeyOutcome(key_position, *outcome);
        }
    }
}

void DeleteCoordinator::requeueKeys(std::vector<size_t> && key_positions, size_t max_keys_per_chunk)
{
    const size_t keys_to_requeue = key_positions.size();
    if (test_hooks.worker_hook)
        test_hooks.worker_hook(DeleteWorkerPoint::BeforeRetryInsert, std::nullopt);
    pending_work.push_front(PendingDeleteWork{
        .key_positions = std::move(key_positions), .max_keys_per_chunk = max_keys_per_chunk, .is_retry = true});
    queued_keys += keys_to_requeue;
}

void DeleteCoordinator::requeueAfterFailure(
    InFlightDeleteChunk & chunk, const DeleteRequestResult & request_result, UnansweredKeys && unanswered)
{
    /// A partial answer keeps the original chunk size as the limit for this retry.
    /// The controller can still choose a smaller chunk for the unanswered keys.
    size_t max_keys_per_chunk = chunk.chunk_params.keys;
    if (request_result.failure_action == DeleteFailureAction::RequeueOneByOne)
    {
        chunk.onAbandoned(chunk_size);
        delete_one_by_one = true;
        result.max_keys_per_request = 1;
    }
    else if (unanswered.has_known_answers)
        chunk.onPartlyAnswered(chunk_size);
    else
        max_keys_per_chunk = chunk.onFailed(chunk_size);

    requeueKeys(std::move(unanswered.key_positions), max_keys_per_chunk);
    if (!result.first_requeue_error)
        result.first_requeue_error = request_result.error;
    ++result.chunks_requeued;
}

bool DeleteCoordinator::failChunk(
    InFlightDeleteChunk & chunk, const DeleteRequestResult & request_result, const UnansweredKeys & unanswered)
{
    if (request_result.failure_lowers_size)
        chunk.onFailed(chunk_size);
    else
        chunk.onAbandoned(chunk_size);

    if (request_result.interrupted && isStopped())
        return false;

    /// A delete marker on another key can fail the request even when every key has an answer.
    const size_t first_key_position
        = unanswered.key_positions.empty() ? chunk.key_positions.front() : unanswered.key_positions.front();
    result.failures.push_back(DeleteFailure{
        .first_key_position = first_key_position,
        .keys = unanswered.key_positions.size(),
        .error = request_result.error,
        .request_failed_after_stop = isStopped()});
    for (const size_t key_position : unanswered.key_positions)
        result.key_states[key_position] = DeleteKeyState::Failed;

    if (request_result.failure_action != DeleteFailureAction::StopWave
        && request_result.failure_action != DeleteFailureAction::RequeueOneByOne)
        return false;
    requestStop();
    return true;
}

void DeleteCoordinator::completeChunk(InFlightDeleteChunk & chunk, const DeleteRequestResult & request_result)
{
    UnansweredKeys unanswered;
    if (request_result.error || chunk.chunk_params.keys < chunk.key_positions.size())
    {
        if (test_hooks.worker_hook)
            test_hooks.worker_hook(DeleteWorkerPoint::BeforeUnansweredReserve, std::nullopt);
        unanswered = UnansweredKeys::collect(chunk.key_positions, request_result.outcomes);
    }
    const size_t unanswered_keys = unanswered.key_positions.size();
    const bool partly_answered = unanswered.has_known_answers;
    const bool can_requeue = request_result.failure_action == DeleteFailureAction::Requeue
        || (request_result.failure_action == DeleteFailureAction::RequeueOneByOne && !chunk.one_by_one);

    bool stopped_wave = false;
    DeleteSizeChange size_change{
        .chunk_params = chunk.chunk_params, .request_failed = request_result.error != nullptr, .elapsed_us = request_result.elapsed_us};
    {
        std::lock_guard lock(mutex);
        size_change.size_before = chunk_size.next(chunk.max_keys_per_request);
        size_change.ceiling_before = chunk_size.ceiling();
        const uint64_t lowerings_before = chunk_size.lowerings();

        recordOutcomes(chunk, request_result);
        if (!request_result.error)
        {
            chunk.onAnswered(chunk_size, request_result.elapsed_us, settings.attempt_timeout_ms);
            if (unanswered_keys)
                requeueKeys(std::move(unanswered.key_positions), chunk.max_keys_per_chunk);
        }
        else if (can_requeue && unanswered_keys)
            requeueAfterFailure(chunk, request_result, std::move(unanswered));
        else
            stopped_wave = failChunk(chunk, request_result, unanswered);

        wave_totals.attempt_stats.attempts_no_response += request_result.attempt_stats.attempts_no_response;
        wave_totals.attempt_stats.keys_resent += request_result.attempt_stats.keys_resent;
        wave_totals.attempt_stats.throttle_answers += request_result.attempt_stats.throttle_answers;
        size_change.size_after = chunk_size.next(chunk.max_keys_per_request);
        size_change.ceiling_after = chunk_size.ceiling();
        wave_totals.size_reductions += size_change.size_after < size_change.size_before;
        if (chunk_size.lowerings() != lowerings_before && ++result.ceiling_lowerings == 1)
            result.first_ceiling_lowering = DeleteCeilingLowering{
                .chunk_params = chunk.chunk_params,
                .error = request_result.error,
                .partly_answered = partly_answered,
                .unanswered_keys = unanswered_keys,
                .elapsed_us = request_result.elapsed_us,
                .ceiling_keys = size_change.ceiling_after,
                .ceiling_hold_requests = chunk_size.ceilingHold()};
        if (test_hooks.chunk_hook)
            test_hooks.chunk_hook(chunk.chunk_params, true);
        chassert(in_flight > 0);
        --in_flight;
        chunk.settled = true;
    }
    queue_changed.notify_all();
    if (stopped_wave && test_hooks.wave_stopped_hook)
        test_hooks.wave_stopped_hook();
    if (size_change.size_after != size_change.size_before || size_change.ceiling_after != size_change.ceiling_before)
        wave.onSizeChange(size_change);
}

}
