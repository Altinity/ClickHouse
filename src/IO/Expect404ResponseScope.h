#pragma once

#include <cstdint>
#include <thread>

namespace DB
{

/// Inside the scope, a 404 answer of remote storage is expected on the current thread: `PocoHTTPClient` and the
/// SDK logger write no error log for it, and the disk client words its error as expected for a missing object.
/// `ErrorCounters` chooses what else the scope changes:
/// - `Count` (default): the 404 is still counted in the S3 request error counters, in `ReadBufferFromS3RequestsErrors`
///   and in `system.errors`, as for a 404 outside any scope.
/// - `Skip`: for a 404 of a missing object the caller handles as an ordinary answer, none of those counts it.
///   A `ReadBufferFromS3` GET answered by an HTTP 404 (`NoSuchKey` or no error document) then throws an exception
///   not recorded in `system.errors`; a caller that rethrows it as a failure must call `recordToSystemErrors`.
/// `Skip` applies to every scope nested in or around the one that asks for it. The state is per thread, so it also
/// covers any auxiliary request the client makes on that thread inside the call, such as region discovery,
/// credentials refresh or a redirect.
class Expect404ResponseScope
{
public:
    enum class ErrorCounters : uint8_t
    {
        Count,
        Skip,
    };

    explicit Expect404ResponseScope(ErrorCounters error_counters_ = ErrorCounters::Count);
    ~Expect404ResponseScope();

    Expect404ResponseScope(const Expect404ResponseScope &) = delete;
    Expect404ResponseScope & operator=(const Expect404ResponseScope &) = delete;

    /// True inside any scope: governs logging.
    static bool is404Expected();

    /// True inside a scope opened with `Skip`, also when a `Count` scope is nested in it: governs error counters.
    static bool is404SkippedInErrorCounters();

private:
    std::thread::id initial_thread_id;
    ErrorCounters error_counters;
};

}
