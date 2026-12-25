#pragma once

#include <Common/ThreadPool_fwd.h>
#include <Common/setThreadName.h>

#include <cstddef>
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

    size_t requested_workers = 0;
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

}
