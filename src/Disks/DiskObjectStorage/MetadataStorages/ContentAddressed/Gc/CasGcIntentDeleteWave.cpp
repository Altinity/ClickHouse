#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcIntentDeleteWave.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcDeleteExecutor.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <Common/Exception.h>
#include <Common/logger_useful.h>
#include <fmt/format.h>

#include <algorithm>
#include <mutex>
#include <ranges>

namespace DB::ErrorCodes
{
    extern const int CANNOT_SCHEDULE_TASK;
    extern const int LOGICAL_ERROR;
}

namespace DB::Cas
{

IntentDeleteWave::IntentDeleteWave(
    const std::vector<WriteOnceKey> & keys_, const std::function<uint64_t()> & mono_us_fn_, const LoggerPtr & logger_)
    : keys(keys_)
    , mono_us_fn(mono_us_fn_)
    , logger(logger_)
    , confirmed_by_position(keys_.size())
{
}

DeleteRequestResult IntentDeleteWave::sendRequest(
    CasOperation & op, const std::vector<size_t> & key_positions, const std::function<size_t()> & shorten_request)
{
    using Stop = CasOperation::LeadingKeysDeleteReport::Stop;

    DeleteRequestResult result;
    CasOperation::LeadingKeysDeleteReport report;
    try
    {
        std::vector<WriteOnceKey> request;
        request.reserve(key_positions.size());
        for (const size_t key_position : key_positions)
            request.push_back(keys[key_position]);
        result.outcomes.resize(key_positions.size());
        const size_t confirmed_keys
            = op.removeLeadingWriteOnceKeys(request, Retry::standard(), report, shorten_request, mono_us_fn);
        std::fill_n(result.outcomes.begin(), confirmed_keys, Removal::Gone);
    }
    catch (...)
    {
        result.error = std::current_exception();
        result.failure_action
            = report.stop == Stop::Unsupported ? DeleteFailureAction::RequeueOneByOne : DeleteFailureAction::StopWave;
        result.failure_lowers_size = report.stop == Stop::PolicyExhausted && report.transient_failure;
        result.interrupted = report.stop == Stop::FenceLost || report.stop == Stop::Cancelled;
    }
    attempts += report.attempts;
    result.elapsed_us = report.last_attempt_us;
    return result;
}

IntentDeleteResult IntentDeleteWave::buildResult(const DeleteWaveResult & wave_result)
{
    IntentDeleteResult result;
    result.confirmed_by_position = std::move(confirmed_by_position);
    std::ranges::transform(wave_result.outcomes_by_position, result.confirmed_by_position.begin(),
        [](const std::optional<Removal> & outcome) { return static_cast<uint8_t>(outcome.has_value()); });
    const auto first_unconfirmed = std::ranges::find(result.confirmed_by_position, uint8_t{0});
    const auto keys_confirmed = static_cast<size_t>(std::ranges::count(result.confirmed_by_position, uint8_t{1}));
    if (!wave_result.failures.empty())
    {
        result.error = wave_result.failures.front().error;
        result.failed_position = wave_result.failures.front().first_key_position;
        logFailuresAfterFirst(wave_result.failures);
    }
    else if (first_unconfirmed != result.confirmed_by_position.end())
    {
        result.failed_position = static_cast<size_t>(first_unconfirmed - result.confirmed_by_position.begin());
        result.error = std::make_exception_ptr(Exception(ErrorCodes::LOGICAL_ERROR,
            "CAS gc: {} blob intents were not confirmed deleted and no failure was recorded", keys.size() - keys_confirmed));
    }
    result.stats = {
        .requests = wave_result.chunks_assigned,
        .attempts = attempts,
        .keys_confirmed = keys_confirmed,
        .size_reductions = wave_result.size_reductions,
        .microseconds = elapsed.elapsedMicroseconds()};
    return result;
}

void IntentDeleteWave::logFailuresAfterFirst(const std::vector<DeleteFailure> & failures) const
{
    for (const auto & failure : failures | std::views::drop(1))
        LOG_WARNING(logger, "CAS gc: another error while deleting blob intents{}: {}",
            failure.first_key_position ? fmt::format(" starting at '{}'", keys[*failure.first_key_position].str()) : String{},
            getExceptionMessage(failure.error, false));
}

namespace
{

size_t countIntentDeleteWorkers(size_t key_count, size_t keys_per_request, size_t concurrency)
{
    const size_t request_count = 1 + (key_count - 1) / keys_per_request;
    return std::min({std::max<size_t>(1, concurrency), kMaxIntentDeleteWorkers, request_count});
}

std::optional<size_t> tryGetMaxKeysPerRequest(const IntentDeleteDependencies & dependencies)
{
    /// Even the final request may have disabled batch deletion. If reading the current
    /// limit fails, preserve the original error and use the last limit we submitted under.
    try
    {
        return dependencies.get_max_keys_per_request();
    }
    catch (...)
    {
        tryLogCurrentException(dependencies.logger);
        return {};
    }
}

}

IntentDeleteResult runIntentDeleteJobs(
    const std::vector<WriteOnceKey> & keys, const CasOperation & op, const IntentDeleteDependencies & dependencies)
{
    if (keys.empty())
        return {};

    IntentDeleteWave wave(keys, dependencies.mono_us_fn, dependencies.logger);
    const size_t max_keys_per_request = dependencies.get_max_keys_per_request();
    std::mutex mutex;
    const DeleteTestHooks test_hooks;
    DeleteCoordinator coordinator(
        wave,
        DeleteWaveSettings{
            .key_count = keys.size(),
            .workers = countIntentDeleteWorkers(
                keys.size(), dependencies.controller.next(max_keys_per_request), dependencies.concurrency),
            .max_keys_per_request = max_keys_per_request,
            .attempt_timeout_ms = dependencies.attempt_timeout_ms,
            .reread_max_keys_per_request = dependencies.get_max_keys_per_request},
        {.chunk_size = dependencies.controller, .mutex = mutex},
        test_hooks);
    try
    {
        const auto owner_check = OwnerScope::effectiveCheck();
        (void)runDeleteJobs(dependencies.pool, ThreadName::CAS_GC_INTENT_DELETE, coordinator.workerCount(), DeleteJobCallbacks{
            .run_worker = [&](size_t index)
            {
                std::optional<OwnerScope> owner;
                if (owner_check && index + 1 < coordinator.workerCount())
                    owner.emplace(OwnerScope::background(owner_check));
                CasOperation worker_op = op.forConcurrentWorker([&] { return !coordinator.isStopped(); });
                coordinator.runWorkerLoop(worker_op);
            },
            .before_enqueue = [&](size_t index)
            {
                if (dependencies.refuse_enqueue_at_for_test == index)
                {
                    dependencies.refuse_enqueue_at_for_test.reset();
                    throw Exception(ErrorCodes::CANNOT_SCHEDULE_TASK, "Injected CAS GC intent delete enqueue refusal at index {}", index);
                }
            },
            .on_schedule_failure = [&](std::exception_ptr error) { coordinator.failWave(std::move(error)); },
            .on_worker_failure = [&](std::exception_ptr error) { coordinator.failWave(std::move(error)); },
            .worker_name = "CAS GC intent delete worker"});
    }
    catch (...)
    {
        coordinator.failWave(std::current_exception());
    }

    const DeleteWaveResult wave_result = std::move(coordinator).takeResult();
    IntentDeleteResult result = wave.buildResult(wave_result);
    const size_t last_max_keys_per_request
        = tryGetMaxKeysPerRequest(dependencies).value_or(wave_result.max_keys_per_request);
    result.stats.keys_per_chunk = dependencies.controller.next(last_max_keys_per_request);
    result.stats.keys_ceiling = dependencies.controller.ceiling();
    return result;
}

}
