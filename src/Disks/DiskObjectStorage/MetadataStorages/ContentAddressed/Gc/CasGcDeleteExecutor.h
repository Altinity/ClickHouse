#pragma once

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcAdaptiveDeleteChunkSize.h>
#include <Common/ThreadPool_fwd.h>
#include <Common/setThreadName.h>
#include <base/scope_guard.h>

#include <atomic>
#include <exception>
#include <functional>
#include <optional>
#include <string_view>
#include <vector>

namespace DB::Cas
{

struct DeleteJobsResult
{
    struct SchedulingFailure
    {
        size_t worker_index;
        std::exception_ptr exception;
    };

    size_t scheduled = 0;
    bool ran_inline = false;
    /// Pool errors in submission order followed by the inline worker's error, if any.
    std::vector<std::exception_ptr> job_errors = {};
    std::optional<SchedulingFailure> job_schedule_error = std::nullopt;
};

struct DeleteJobCallbacks
{
    std::function<void(size_t)> run_worker;
    std::function<void(size_t)> before_enqueue = {};
    /// Called on every enqueue refusal, even the first.
    std::function<void(std::exception_ptr)> on_schedule_failure = {};
    /// After a refusal the calling thread still runs its worker if the pool accepted at least one job.
    bool run_inline_after_partial_schedule = false;
    /// May be called concurrently. Failure observers must preserve the initiating exception.
    std::function<void(std::exception_ptr)> on_worker_failure = {};
    std::function<void()> after_join = {};
    std::string_view worker_name = "CAS GC delete worker";
};

/// Pool jobs use indices [0, count_workers - 1). The round thread owns the last index.
/// All accepted jobs finish before any borrowed callbacks or inputs are released.
DeleteJobsResult runDeleteJobs(ThreadPool & pool, ThreadName thread_name, size_t count_workers, const DeleteJobCallbacks & callbacks);

/// The worker guard owns cleanup. A shortened retry obtains new parameters within the same assignment.
struct DeleteAssignment
{
    AdaptiveDeleteChunkSize::ChunkParams chunk_params;
    bool controller_slot_released = true;
    bool settled = false;

    void takeChunkParams(AdaptiveDeleteChunkSize & controller, size_t allowed, size_t max_per_assignment, size_t remaining);
    void onAnswered(AdaptiveDeleteChunkSize & controller, uint64_t elapsed_us, uint64_t attempt_timeout_ms);
    void onPartlyAnswered(AdaptiveDeleteChunkSize & controller);
    size_t onFailed(AdaptiveDeleteChunkSize & controller);
    void onAbandoned(AdaptiveDeleteChunkSize & controller);
};

/// Stop is published under the wave mutex alongside the terminal outcome. Request admission
/// may check it without taking that mutex.
class DeleteWaveStop
{
public:
    bool isStopped() const noexcept { return stopped.load(std::memory_order_acquire); }
    void requestStop() noexcept { stopped.store(true, std::memory_order_release); }

private:
    std::atomic<bool> stopped{false};
};

/// Protected by the caller's queue mutex. Allocate all fallible selection storage before beginAssignment.
struct DeleteQueueCounters
{
    size_t queued_keys = 0;
    uint64_t chunks_assigned = 0;
    size_t in_flight = 0;

    void beginAssignment(DeleteAssignment & assignment, AdaptiveDeleteChunkSize & controller, size_t allowed, size_t max_per_assignment);
    void settleAssignment(DeleteAssignment & assignment);
};

/// Each typed queue chooses whether a worker waits for retries or exits after assigning the last range.
void runDeleteWorkerLoop(auto && take_assignment, auto && execute_assignment, auto && abandon_assignment)
{
    while (auto assignment = take_assignment())
    {
        SCOPE_EXIT({
            if (!assignment->settled)
                abandon_assignment(*assignment);
        });
        execute_assignment(*assignment);
    }
}

}
