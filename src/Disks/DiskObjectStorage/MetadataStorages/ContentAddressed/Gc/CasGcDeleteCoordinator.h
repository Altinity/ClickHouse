#pragma once

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcAdaptiveDeleteChunkSize.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcDeleteTestHooks.h>
#include <base/defines.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <vector>

namespace DB::Cas
{

enum class DeleteFailureAction : uint8_t
{
    /// The keys left unanswered go back to the queue.
    Requeue,
    RequeueOneByOne,
    /// Final for the keys left unanswered; the other chunks go on.
    FailKeys,
    /// Final, and no worker takes another chunk.
    StopWave,
};

struct DeleteRequestResult
{
    /// On failure, keep each known answer at its original request position.
    std::vector<std::optional<Removal>> outcomes;
    std::exception_ptr error;
    DeleteFailureAction failure_action = DeleteFailureAction::FailKeys;
    bool failure_lowers_size = false;
    bool interrupted = false;
    ConditionalDeleteAttemptStats attempt_stats;
    uint64_t elapsed_us = 0;
};

struct DeleteSizeChange
{
    AdaptiveDeleteChunkSize::ChunkParams chunk_params;
    bool request_failed = false;
    uint64_t elapsed_us = 0;
    size_t size_before = 0;
    size_t size_after = 0;
    size_t ceiling_before = 0;
    size_t ceiling_after = 0;
};

class DeleteWave
{
public:
    virtual ~DeleteWave() = default;

    virtual DeleteRequestResult sendRequest(
        CasOperation & op, const std::vector<size_t> & key_positions, const std::function<size_t()> & shorten_request) = 0;
    /// Called under the coordinator's mutex.
    virtual void onKeyOutcome(size_t /*key_position*/, Removal /*outcome*/) {}
    virtual void onSizeChange(const DeleteSizeChange & /*size_change*/) const {}
};

struct DeleteWaveSettings
{
    size_t key_count;
    size_t workers;
    size_t max_keys_per_request;
    uint64_t attempt_timeout_ms;
    bool spread_keys_over_workers = false;
    std::function<size_t()> reread_max_keys_per_request = {};
};

struct GuardedDeleteChunkSize
{
    AdaptiveDeleteChunkSize & chunk_size;
    std::mutex & mutex;
};

struct DeleteFailure
{
    std::optional<size_t> first_key_position = {};
    size_t keys = 0;
    std::exception_ptr error;
    bool request_failed_after_stop = false;
};

enum class DeleteKeyState : uint8_t
{
    /// Includes keys in flight or queued for retry.
    Pending,
    Answered,
    Failed,
};

struct DeleteCeilingLowering
{
    AdaptiveDeleteChunkSize::ChunkParams chunk_params;
    std::exception_ptr error;
    bool partly_answered;
    size_t unanswered_keys;
    uint64_t elapsed_us;
    size_t ceiling_keys;
    size_t ceiling_hold_requests;
};

struct DeleteWaveTotals
{
    uint64_t chunks_assigned = 0;
    size_t failures = 0;
    uint64_t size_reductions = 0;
    ConditionalDeleteAttemptStats attempt_stats;
};

struct DeleteWaveResult
{
    std::vector<std::optional<Removal>> outcomes_by_position;
    std::vector<DeleteKeyState> key_states;
    std::vector<DeleteFailure> failures;
    size_t max_keys_per_request = 0;
    uint64_t chunks_requeued = 0;
    std::exception_ptr first_requeue_error;
    uint64_t ceiling_lowerings = 0;
    std::optional<DeleteCeilingLowering> first_ceiling_lowering;
};

/// Gives out the keys of one wave to its workers. The runner joins them before the round applies their answers.
/// Only one live coordinator may use a given `GuardedDeleteChunkSize`, even between requests.
class DeleteCoordinator
{
public:
    /// Borrow the references through destruction. Join all workers before consuming results.
    DeleteCoordinator(
        DeleteWave & wave_, DeleteWaveSettings settings_, const GuardedDeleteChunkSize & guarded_chunk_size,
        const DeleteTestHooks & test_hooks_);
    ~DeleteCoordinator();

    size_t workerCount() const { return settings.workers; }
    /// Request admission may check it without taking the mutex.
    bool isStopped() const noexcept { return stopped.load(std::memory_order_acquire); }
    void runWorkerLoop(CasOperation & op);
    void failWave(std::exception_ptr error);

    /// Call after the runner returns, before `takeResult` moves the failures.
    DeleteWaveTotals totals() const;
    DeleteWaveResult takeResult() &&;

private:
    /// One work item can supply several chunks. Positions refer to the keys of the wave.
    /// Only the suffix starting at `next_unassigned_index` is still available for assignment.
    struct PendingDeleteWork
    {
        std::vector<size_t> key_positions;
        size_t next_unassigned_index = 0;
        size_t max_keys_per_chunk = 0;
        bool is_retry = false;
    };

    struct InFlightDeleteChunk;
    struct UnansweredKeys;

    std::optional<InFlightDeleteChunk> waitAndTakeChunk();
    bool waitForWork(std::unique_lock<std::mutex> & lock) TSA_REQUIRES(mutex);
    InFlightDeleteChunk takeNextChunk() TSA_REQUIRES(mutex);
    size_t maxKeysPerAssignment() const TSA_REQUIRES(mutex);
    size_t shortenRequest(InFlightDeleteChunk & chunk);
    void completeChunk(InFlightDeleteChunk & chunk, const DeleteRequestResult & request_result);
    void abandonChunk(InFlightDeleteChunk & chunk);

    void recordOutcomes(const InFlightDeleteChunk & chunk, const DeleteRequestResult & request_result) TSA_REQUIRES(mutex);
    void requeueAfterFailure(InFlightDeleteChunk & chunk, const DeleteRequestResult & request_result, UnansweredKeys && unanswered)
        TSA_REQUIRES(mutex);
    void requeueKeys(std::vector<size_t> && key_positions, size_t max_keys_per_chunk) TSA_REQUIRES(mutex);
    /// Returns true only when this request calls for stopping the wave.
    bool failChunk(InFlightDeleteChunk & chunk, const DeleteRequestResult & request_result, const UnansweredKeys & unanswered)
        TSA_REQUIRES(mutex);
    void requestStop() TSA_REQUIRES(mutex) { stopped.store(true, std::memory_order_release); }
    void observeQueue(DeleteWorkerPoint point) const TSA_REQUIRES(mutex);

    DeleteWave & wave;
    const DeleteWaveSettings settings;
    const DeleteTestHooks & test_hooks;

    std::mutex & mutex;
    std::condition_variable queue_changed;
    /// Written under the mutex alongside the terminal outcome.
    std::atomic<bool> stopped{false};
    AdaptiveDeleteChunkSize & chunk_size TSA_GUARDED_BY(mutex);
    std::deque<PendingDeleteWork> pending_work TSA_GUARDED_BY(mutex);
    size_t queued_keys TSA_GUARDED_BY(mutex);
    size_t in_flight TSA_GUARDED_BY(mutex) = 0;
    bool delete_one_by_one TSA_GUARDED_BY(mutex) = false;
    DeleteWaveTotals wave_totals TSA_GUARDED_BY(mutex);
    DeleteWaveResult result TSA_GUARDED_BY(mutex);
};

}
