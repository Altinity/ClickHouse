#pragma once

#include <Common/Exception.h>
#include <Common/Stopwatch.h>
#include <base/defines.h>

#include <utility>

namespace DB::S3
{

/// Measure one client call. Log a request-wide failure once for the attempted keys, including
/// exceptions thrown before the SDK returns an outcome. Per-key responses are logged by the caller.
template <typename Timer = Stopwatch, typename Send, typename LogFailure>
auto measureDeleteRequest(const size_t key_count, Send && send, LogFailure && log_failure)
{
    chassert(key_count != 0);
    const Timer timer;
    auto outcome = [&]
    {
        try
        {
            return send();
        }
        catch (...)
        {
            const auto elapsed_per_key = timer.elapsedMicroseconds() / key_count;
            try
            {
                log_failure(elapsed_per_key, getCurrentExceptionCode(), getCurrentExceptionMessage(false));
            }
            catch (...)
            {
                tryLogCurrentException("S3ObjectStorage", "Could not log failed delete request");
            }
            throw;
        }
    }();
    const auto elapsed_per_key = timer.elapsedMicroseconds() / key_count;
    if (!outcome.IsSuccess())
    {
        const auto & error = outcome.GetError();
        log_failure(elapsed_per_key, static_cast<Int32>(error.GetErrorType()), error.GetMessage());
    }
    return std::pair{std::move(outcome), elapsed_per_key};
}

}
