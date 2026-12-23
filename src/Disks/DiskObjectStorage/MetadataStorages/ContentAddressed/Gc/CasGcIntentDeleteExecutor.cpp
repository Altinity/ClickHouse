#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcIntentDeleteExecutor.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcDeleteExecutor.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <Common/Exception.h>
#include <base/scope_guard.h>

#include <algorithm>
#include <array>
#include <mutex>

namespace DB::ErrorCodes
{
    extern const int CANNOT_SCHEDULE_TASK;
}

namespace DB::Cas
{
namespace
{

using Observation = CasOperation::PrefixDeleteObservation;

struct IntentRequestCounts
{
    uint64_t requests = 0;
    uint64_t attempts = 0;
};

struct IntentDeleteRange : DeleteAssignment
{
    size_t first = 0;
    size_t end = 0;
    size_t request_limit = 0;
};

class IntentDeleteGroup
{
public:
    IntentDeleteGroup(WriteOnceDeleteResult & result_, const std::vector<WriteOnceKey> & keys_, AdaptiveDeleteChunkSize & controller_,
                      size_t initial_limit_, const std::function<size_t()> & read_limit_,
                      const std::function<uint64_t()> & mono_us_fn_, uint64_t attempt_timeout_ms_)
        : result(result_), keys(keys_), controller(controller_), read_limit(read_limit_)
        , mono_us_fn(mono_us_fn_), attempt_timeout_ms(attempt_timeout_ms_), queue{.queued_keys = keys.size()}, group_limit(initial_limit_)
    {
        result.confirmed_by_position.resize(keys.size());
    }

    bool running() const { return !stop_state.isStopped(); }

    void stop(std::exception_ptr error, std::optional<size_t> failed_position = {})
    {
        std::lock_guard lock(mutex);
        stopLocked(std::move(error), failed_position);
    }

    size_t lastRequestLimit()
    {
        std::lock_guard lock(mutex);
        return group_limit;
    }

    void run(CasOperation & op, IntentRequestCounts & counts)
    {
        try
        {
            runDeleteWorkerLoop(
                [&] { return takeRange(); },
                [&](IntentDeleteRange & range)
                {
                    try
                    {
                        executeRange(op, range, counts);
                    }
                    catch (...)
                    {
                        stop(std::current_exception(), range.first);
                        throw;
                    }
                },
                [&](IntentDeleteRange & range)
                {
                    std::lock_guard lock(mutex);
                    if (!range.controller_slot_released)
                        range.onAbandoned(controller);
                    queue.settleAssignment(range);
                });
        }
        catch (...)
        {
            stop(std::current_exception());
        }
    }

private:
    void stopLocked(std::exception_ptr error, std::optional<size_t> failed_position) TSA_REQUIRES(mutex)
    {
        if (!result.error)
        {
            result.error = std::move(error);
            result.failed_position = failed_position;
            stop_state.requestStop();
        }
    }

    std::optional<IntentDeleteRange> takeRange()
    {
        /// A completed group needs no additional capability probe.
        {
            std::lock_guard lock(mutex);
            if (!running() || !queue.queued_keys)
                return {};
            if (!queue.chunks_assigned)
                return assignRange();
        }
        const size_t live_limit = read_limit();
        std::lock_guard lock(mutex);
        if (!running() || !queue.queued_keys)
            return {};
        group_limit = std::min(group_limit, live_limit);
        return assignRange();
    }

    IntentDeleteRange assignRange() TSA_REQUIRES(mutex)
    {
        IntentDeleteRange range;
        range.first = keys.size() - queue.queued_keys;
        range.request_limit = group_limit;
        const size_t allowed = std::min(range.request_limit, queue.queued_keys);
        queue.beginAssignment(range, controller, allowed, allowed);
        range.end = range.first + range.chunk_params.keys;
        return range;
    }

    size_t submit(CasOperation & op, std::vector<WriteOnceKey> & request, Observation & observation,
                  const std::function<size_t()> & shorten, IntentRequestCounts & counts)
    {
        ++counts.requests;
        SCOPE_EXIT({ counts.attempts += observation.attempts; });
        return op.removeWriteOncePrefix(request, Retry::standard(), observation, shorten, mono_us_fn);
    }

    size_t recordTransientFailure(IntentDeleteRange & range) TSA_REQUIRES(mutex)
    {
        const size_t before = controller.next(range.request_limit);
        const size_t retry_limit = range.onFailed(controller);
        result.stats.size_reductions += controller.next(range.request_limit) < before;
        return retry_limit;
    }

    void confirm(IntentDeleteRange & range, size_t count) TSA_REQUIRES(mutex)
    {
        chassert(count <= range.end - range.first);
        std::fill_n(result.confirmed_by_position.begin() + range.first, count, 1);
        range.first += count;
    }

    void sendRequest(CasOperation & op, IntentDeleteRange & range, IntentRequestCounts & counts)
    {
        Observation observation;
        auto first = keys.begin() + static_cast<std::ptrdiff_t>(range.first);
        std::vector<WriteOnceKey> request(first, first + static_cast<std::ptrdiff_t>(range.chunk_params.keys));
        size_t confirmed;
        try
        {
            confirmed = submit(op, request, observation, [&]
            {
                std::lock_guard lock(mutex);
                const size_t retry_limit = std::min(recordTransientFailure(range), group_limit);
                range.takeRequest(controller, retry_limit, retry_limit, range.end - range.first);
                return range.chunk_params.keys;
            }, counts);
        }
        catch (...)
        {
            {
                std::lock_guard lock(mutex);
                /// Publish the initiating error before releasing its slot or admitting more work.
                /// Unsupported still has the singleton fallback in this assignment.
                if (observation.stop != Observation::Stop::Unsupported)
                    stopLocked(std::current_exception(), range.first);
                if (observation.stop == Observation::Stop::PolicyExhausted && observation.transient_failure)
                    recordTransientFailure(range);
                else
                    range.onAbandoned(controller);
                if (observation.stop == Observation::Stop::Unsupported)
                    group_limit = 1;
            }
            if (observation.stop != Observation::Stop::Unsupported)
                throw;
            for (const auto & key : request)
            {
                if (!running())
                    return;
                std::vector<WriteOnceKey> single{key};
                const size_t count = submit(op, single, observation, {}, counts);
                std::lock_guard lock(mutex);
                confirm(range, count);
            }
            return;
        }
        std::lock_guard lock(mutex);
        confirm(range, confirmed);
        const size_t before = controller.next(range.request_limit);
        range.onAnswered(controller, observation.last_attempt_us, attempt_timeout_ms);
        result.stats.size_reductions += controller.next(range.request_limit) < before;
    }

    void executeRange(CasOperation & op, IntentDeleteRange & range, IntentRequestCounts & counts)
    {
        while (true)
        {
            sendRequest(op, range, counts);
            if (range.first == range.end || !running())
                break;
            const size_t live_limit = read_limit();
            std::lock_guard lock(mutex);
            if (!running())
                break;
            const size_t remaining = range.end - range.first;
            group_limit = std::min(group_limit, live_limit);
            range.request_limit = group_limit;
            const size_t allowed = std::min(remaining, range.request_limit);
            range.takeRequest(controller, allowed, allowed, remaining);
        }
        std::lock_guard lock(mutex);
        queue.settleAssignment(range);
    }

    std::mutex mutex;
    WriteOnceDeleteResult & result TSA_GUARDED_BY(mutex);
    const std::vector<WriteOnceKey> & keys;
    AdaptiveDeleteChunkSize & controller TSA_GUARDED_BY(mutex);
    const std::function<size_t()> & read_limit;
    const std::function<uint64_t()> & mono_us_fn;
    const uint64_t attempt_timeout_ms;
    DeleteQueueCounters queue TSA_GUARDED_BY(mutex);
    size_t group_limit TSA_GUARDED_BY(mutex);
    DeleteGroupStop stop_state;
};

}

void executeIntentDeletes(
    WriteOnceDeleteResult & result, const std::vector<WriteOnceKey> & keys, CasOperation & op,
    size_t & last_request_limit, const IntentDeleteDependencies & dependencies)
{
    if (keys.empty())
        return;
    const size_t initial_limit = last_request_limit;
    const size_t hint = dependencies.controller.next(initial_limit);
    const size_t workers = std::min({std::max<size_t>(1, dependencies.concurrency), kMaxIntentDeleteWorkers, 1 + (keys.size() - 1) / hint});
    dependencies.controller.configureForWave(initial_limit, workers, keys.size());
    IntentDeleteGroup group(result, keys, dependencies.controller, initial_limit, dependencies.read_limit,
                            dependencies.mono_us_fn, dependencies.attempt_timeout_ms);
    std::array<IntentRequestCounts, kMaxIntentDeleteWorkers> counts{};
    SCOPE_EXIT({
        last_request_limit = group.lastRequestLimit();
        result.stats.keys_confirmed = static_cast<size_t>(std::count(
            result.confirmed_by_position.begin(), result.confirmed_by_position.end(), uint8_t{1}));
        for (const auto & worker : counts)
        {
            result.stats.requests += worker.requests;
            result.stats.attempts += worker.attempts;
        }
    });
    if (workers == 1)
    {
        group.run(op, counts[0]);
        return;
    }

    try
    {
        std::vector<CasOperation> operations;
        operations.reserve(workers);
        for (size_t index = 0; index < workers; ++index)
            operations.emplace_back(op.forConcurrentWorker([&] { return group.running(); }));
        const auto owner_check = OwnerScope::effectiveCheck();
        const auto jobs = runDeleteJobs(dependencies.pool, workers, DeleteJobCallbacks{
            .run_worker = [&](size_t index)
            {
                std::optional<OwnerScope> owner;
                if (owner_check && index + 1 < workers)
                    owner.emplace(OwnerScope::background(owner_check));
                group.run(operations[index], counts[index]);
            },
            .before_enqueue = [&](size_t index)
            {
                if (dependencies.refuse_enqueue_at == index)
                {
                    dependencies.refuse_enqueue_at.reset();
                    throw Exception(ErrorCodes::CANNOT_SCHEDULE_TASK, "Injected CAS GC intent delete enqueue refusal at index {}", index);
                }
            },
            .on_schedule_failure = [&](std::exception_ptr error)
            {
                group.stop(std::move(error));
                return false;
            },
            .on_worker_failure = [&](std::exception_ptr error) { group.stop(std::move(error)); },
            .worker_name = "CAS GC intent delete worker"});
        for (const auto & error : jobs.job_errors)
            group.stop(error);
    }
    catch (...)
    {
        group.stop(std::current_exception());
    }
}

}
