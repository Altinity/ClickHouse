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

struct IntentRequestCounts
{
    uint64_t requests = 0;
    uint64_t attempts = 0;
};

struct IntentDeleteRange : DeleteAssignment
{
    size_t first_unconfirmed = 0;
    size_t end = 0;
    size_t max_keys_per_request = 0;
};

class IntentDeleteWave
{
public:
    IntentDeleteWave(IntentDeleteResult & result_, const std::vector<WriteOnceKey> & keys_, AdaptiveDeleteChunkSize & controller_,
                     size_t initial_max_keys_per_request_, const std::function<size_t()> & get_max_keys_per_request_,
                     const std::function<uint64_t()> & mono_us_fn_, uint64_t attempt_timeout_ms_)
        : result(result_), keys(keys_), controller(controller_), get_max_keys_per_request(get_max_keys_per_request_)
        , mono_us_fn(mono_us_fn_), attempt_timeout_ms(attempt_timeout_ms_), queue{.queued_keys = keys.size()}
        , wave_max_keys_per_request(initial_max_keys_per_request_)
    {
        result.confirmed_by_position.resize(keys.size());
    }

    bool isStopped() const { return stop_state.isStopped(); }

    void stop(std::exception_ptr error, std::optional<size_t> failed_position = {})
    {
        std::lock_guard lock(mutex);
        stopLocked(std::move(error), failed_position);
    }

    size_t maxKeysPerRequest()
    {
        std::lock_guard lock(mutex);
        return wave_max_keys_per_request;
    }

    void runWorkerLoop(CasOperation & op, IntentRequestCounts & counts)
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
                        stop(std::current_exception(), range.first_unconfirmed);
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
        /// A completed wave needs no additional capability probe.
        {
            std::lock_guard lock(mutex);
            if (isStopped() || !queue.queued_keys)
                return {};
            if (!queue.chunks_assigned)
                return assignRange();
        }
        const size_t current_max_keys_per_request = get_max_keys_per_request();
        std::lock_guard lock(mutex);
        if (isStopped() || !queue.queued_keys)
            return {};
        wave_max_keys_per_request = std::min(wave_max_keys_per_request, current_max_keys_per_request);
        return assignRange();
    }

    IntentDeleteRange assignRange() TSA_REQUIRES(mutex)
    {
        IntentDeleteRange range;
        range.first_unconfirmed = keys.size() - queue.queued_keys;
        range.max_keys_per_request = wave_max_keys_per_request;
        const size_t allowed = std::min(range.max_keys_per_request, queue.queued_keys);
        queue.beginAssignment(range, controller, allowed, allowed);
        range.end = range.first_unconfirmed + range.chunk_params.keys;
        return range;
    }

    size_t sendWithRetries(
        CasOperation & op, std::vector<WriteOnceKey> & request, CasOperation::LeadingKeysDeleteReport & report,
        const std::function<size_t()> & reduce_key_count, IntentRequestCounts & counts)
    {
        ++counts.requests;
        SCOPE_EXIT({ counts.attempts += report.attempts; });
        return op.removeLeadingWriteOnceKeys(request, Retry::standard(), report, reduce_key_count, mono_us_fn);
    }

    size_t recordTransientFailure(IntentDeleteRange & range) TSA_REQUIRES(mutex)
    {
        const size_t before = controller.next(range.max_keys_per_request);
        const size_t retry_max_keys = range.onFailed(controller);
        result.stats.size_reductions += controller.next(range.max_keys_per_request) < before;
        return retry_max_keys;
    }

    void confirm(IntentDeleteRange & range, size_t count) TSA_REQUIRES(mutex)
    {
        chassert(count <= range.end - range.first_unconfirmed);
        std::fill_n(result.confirmed_by_position.begin() + range.first_unconfirmed, count, 1);
        range.first_unconfirmed += count;
    }

    void sendRequest(CasOperation & op, IntentDeleteRange & range, IntentRequestCounts & counts)
    {
        using Stop = CasOperation::LeadingKeysDeleteReport::Stop;
        CasOperation::LeadingKeysDeleteReport report;
        auto first = keys.begin() + static_cast<std::ptrdiff_t>(range.first_unconfirmed);
        std::vector<WriteOnceKey> request(first, first + static_cast<std::ptrdiff_t>(range.chunk_params.keys));
        size_t confirmed;
        try
        {
            confirmed = sendWithRetries(op, request, report, [&]
            {
                std::lock_guard lock(mutex);
                const size_t retry_max_keys = std::min(recordTransientFailure(range), wave_max_keys_per_request);
                range.takeChunkParams(controller, retry_max_keys, retry_max_keys, range.end - range.first_unconfirmed);
                return range.chunk_params.keys;
            }, counts);
        }
        catch (...)
        {
            {
                std::lock_guard lock(mutex);
                /// Publish the initiating error before releasing its slot or admitting more work.
                /// Unsupported still has the singleton fallback in this assignment.
                if (report.stop != Stop::Unsupported)
                    stopLocked(std::current_exception(), range.first_unconfirmed);
                if (report.stop == Stop::PolicyExhausted && report.transient_failure)
                    recordTransientFailure(range);
                else
                    range.onAbandoned(controller);
                if (report.stop == Stop::Unsupported)
                    wave_max_keys_per_request = 1;
            }
            if (report.stop != Stop::Unsupported)
                throw;
            for (const auto & key : request)
            {
                if (isStopped())
                    return;
                std::vector<WriteOnceKey> single{key};
                const size_t count = sendWithRetries(op, single, report, {}, counts);
                std::lock_guard lock(mutex);
                confirm(range, count);
            }
            return;
        }
        std::lock_guard lock(mutex);
        confirm(range, confirmed);
        const size_t before = controller.next(range.max_keys_per_request);
        range.onAnswered(controller, report.last_attempt_us, attempt_timeout_ms);
        result.stats.size_reductions += controller.next(range.max_keys_per_request) < before;
    }

    void executeRange(CasOperation & op, IntentDeleteRange & range, IntentRequestCounts & counts)
    {
        while (true)
        {
            sendRequest(op, range, counts);
            if (range.first_unconfirmed == range.end || isStopped())
                break;
            const size_t current_max_keys_per_request = get_max_keys_per_request();
            std::lock_guard lock(mutex);
            if (isStopped())
                break;
            const size_t remaining = range.end - range.first_unconfirmed;
            wave_max_keys_per_request = std::min(wave_max_keys_per_request, current_max_keys_per_request);
            range.max_keys_per_request = wave_max_keys_per_request;
            const size_t allowed = std::min(remaining, range.max_keys_per_request);
            range.takeChunkParams(controller, allowed, allowed, remaining);
        }
        std::lock_guard lock(mutex);
        queue.settleAssignment(range);
    }

    std::mutex mutex;
    IntentDeleteResult & result TSA_GUARDED_BY(mutex);
    const std::vector<WriteOnceKey> & keys;
    AdaptiveDeleteChunkSize & controller TSA_GUARDED_BY(mutex);
    const std::function<size_t()> & get_max_keys_per_request;
    const std::function<uint64_t()> & mono_us_fn;
    const uint64_t attempt_timeout_ms;
    DeleteQueueCounters queue TSA_GUARDED_BY(mutex);
    size_t wave_max_keys_per_request TSA_GUARDED_BY(mutex);
    DeleteWaveStop stop_state;
};

}

void runIntentDeleteWave(
    IntentDeleteResult & result, const std::vector<WriteOnceKey> & keys, CasOperation & op,
    size_t & max_keys_per_request, const IntentDeleteDependencies & dependencies)
{
    if (keys.empty())
        return;
    const size_t initial_max_keys_per_request = max_keys_per_request;
    const size_t keys_per_request = dependencies.controller.next(initial_max_keys_per_request);
    const size_t request_count = 1 + (keys.size() - 1) / keys_per_request;
    const size_t workers = std::min({std::max<size_t>(1, dependencies.concurrency), kMaxIntentDeleteWorkers, request_count});
    dependencies.controller.configureForWave(initial_max_keys_per_request, workers, keys.size());
    IntentDeleteWave wave(result, keys, dependencies.controller, initial_max_keys_per_request, dependencies.get_max_keys_per_request,
                          dependencies.mono_us_fn, dependencies.attempt_timeout_ms);
    std::array<IntentRequestCounts, kMaxIntentDeleteWorkers> counts{};
    SCOPE_EXIT({
        max_keys_per_request = wave.maxKeysPerRequest();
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
        wave.runWorkerLoop(op, counts[0]);
        return;
    }

    try
    {
        std::vector<CasOperation> operations;
        operations.reserve(workers);
        for (size_t index = 0; index < workers; ++index)
            operations.emplace_back(op.forConcurrentWorker([&] { return !wave.isStopped(); }));
        const auto owner_check = OwnerScope::effectiveCheck();
        const auto jobs = runDeleteJobs(dependencies.pool, ThreadName::CAS_GC_INTENT_DELETE, workers, DeleteJobCallbacks{
            .run_worker = [&](size_t index)
            {
                std::optional<OwnerScope> owner;
                if (owner_check && index + 1 < workers)
                    owner.emplace(OwnerScope::background(owner_check));
                wave.runWorkerLoop(operations[index], counts[index]);
            },
            .before_enqueue = [&](size_t index)
            {
                if (dependencies.refuse_enqueue_at_for_test == index)
                {
                    dependencies.refuse_enqueue_at_for_test.reset();
                    throw Exception(ErrorCodes::CANNOT_SCHEDULE_TASK, "Injected CAS GC intent delete enqueue refusal at index {}", index);
                }
            },
            .on_schedule_failure = [&](std::exception_ptr error) { wave.stop(std::move(error)); },
            .on_worker_failure = [&](std::exception_ptr error) { wave.stop(std::move(error)); },
            .worker_name = "CAS GC intent delete worker"});
        for (const auto & error : jobs.job_errors)
            wave.stop(error);
    }
    catch (...)
    {
        wave.stop(std::current_exception());
    }
}

}
