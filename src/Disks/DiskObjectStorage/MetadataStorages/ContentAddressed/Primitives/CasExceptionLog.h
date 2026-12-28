#pragma once

#include <Common/Exception.h>
#include <Common/LockMemoryExceptionInThread.h>
#include <fmt/format.h>

#include <utility>

namespace DB::Cas
{

/// Logs the current exception from a handler that must not throw. The arguments of `tryLogCurrentException`
/// allocate in the caller, outside its own memory-limit lock, so a direct call can throw out of the handler.
/// `logger` is a logger name or a `LoggerPtr`. Pass values, not strings built for the call: a string built at the
/// call site allocates before this function runs.
template <typename Logger, typename... Args>
void logCurrentExceptionNoThrow(const Logger & logger, fmt::format_string<Args...> message, Args &&... args) noexcept
{
    try
    {
        LockMemoryExceptionInThread lock_memory_tracker(VariableContext::Global);
        tryLogCurrentException(logger, fmt::format(message, std::forward<Args>(args)...));
    }
    catch (...)   // NOLINT(bugprone-empty-catch)
    {
    }
}

}
