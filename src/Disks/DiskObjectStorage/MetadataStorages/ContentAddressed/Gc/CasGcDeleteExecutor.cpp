#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcDeleteExecutor.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Common/CurrentThread.h>
#include <Common/scope_guard_safe.h>
#include <Common/threadPoolCallbackRunner.h>
#include <base/defines.h>

namespace DB::Cas
{

DeleteJobsResult runDeleteJobs(ThreadPool & pool, ThreadName thread_name, size_t count_workers, const DeleteJobCallbacks & callbacks)
{
    chassert(count_workers);
    DeleteJobsResult result;
    ThreadPoolCallbackRunnerLocal<void> runner(pool, thread_name);
    std::vector<std::shared_ptr<ThreadPoolCallbackRunnerLocal<void>::Task>> handles;
    handles.reserve(count_workers);
    SCOPE_EXIT_SAFE({ ThreadPoolCallbackRunnerLocal<void>::waitForAllToFinish(handles); });

    bool run_inline = true;
    try
    {
        for (; result.scheduled + 1 < count_workers; ++result.scheduled)
        {
            if (callbacks.before_enqueue)
                callbacks.before_enqueue(result.scheduled);
            handles.emplace_back(runner.enqueueAndGiveOwnership(
                [&callbacks, index = result.scheduled, group = CurrentThread::getGroup()]
                {
                    try
                    {
                        throwUnlessInThreadGroup(group, callbacks.worker_name);
                        callbacks.run_worker(index);
                    }
                    catch (...)
                    {
                        if (callbacks.on_worker_failure)
                            callbacks.on_worker_failure(std::current_exception());
                        throw;
                    }
                }));
        }
    }
    catch (...)
    {
        auto error = std::current_exception();
        result.job_schedule_error = DeleteJobsResult::SchedulingFailure{result.scheduled, error};
        if (callbacks.on_schedule_failure)
            callbacks.on_schedule_failure(error);
        run_inline = result.scheduled > 0 && callbacks.run_inline_after_partial_schedule;
    }

    std::exception_ptr inline_error;
    if (run_inline)
    {
        result.ran_inline = true;
        try
        {
            callbacks.run_worker(count_workers - 1);
        }
        catch (...)
        {
            inline_error = std::current_exception();
            if (callbacks.on_worker_failure)
                callbacks.on_worker_failure(inline_error);
        }
    }

    ThreadPoolCallbackRunnerLocal<void>::waitForAllToFinish(handles);
    if (callbacks.after_join)
        callbacks.after_join();
    for (const auto & handle : handles)
    {
        try
        {
            handle->future.get();
        }
        catch (...)
        {
            result.job_errors.push_back(std::current_exception());
        }
    }
    if (inline_error)
        result.job_errors.push_back(inline_error);
    return result;
}

void DeleteAssignment::takeChunkParams(AdaptiveDeleteChunkSize & controller, size_t allowed, size_t max_per_assignment, size_t remaining)
{
    chassert(controller_slot_released);
    chunk_params = controller.take(allowed, max_per_assignment, remaining);
    controller_slot_released = false;
}

void DeleteAssignment::onAnswered(AdaptiveDeleteChunkSize & controller, uint64_t elapsed_us, uint64_t attempt_timeout_ms)
{
    controller.onAnswered(chunk_params, std::chrono::microseconds(static_cast<int64_t>(elapsed_us)), attempt_timeout_ms);
    controller_slot_released = true;
}

void DeleteAssignment::onPartlyAnswered(AdaptiveDeleteChunkSize & controller)
{
    controller.onPartlyAnswered(chunk_params);
    controller_slot_released = true;
}

size_t DeleteAssignment::onFailed(AdaptiveDeleteChunkSize & controller)
{
    const size_t max_keys = controller.onFailed(chunk_params);
    controller_slot_released = true;
    return max_keys;
}

void DeleteAssignment::onAbandoned(AdaptiveDeleteChunkSize & controller)
{
    controller.onAbandoned(chunk_params);
    controller_slot_released = true;
}

void DeleteQueueCounters::beginAssignment(
    DeleteAssignment & assignment, AdaptiveDeleteChunkSize & controller, size_t allowed, size_t max_per_assignment)
{
    assignment.takeChunkParams(controller, allowed, max_per_assignment, queued_keys);
    queued_keys -= assignment.chunk_params.keys;
    ++chunks_assigned;
    ++in_flight;
}

void DeleteQueueCounters::settleAssignment(DeleteAssignment & assignment)
{
    chassert(in_flight > 0 && !assignment.settled);
    --in_flight;
    assignment.settled = true;
}

}
