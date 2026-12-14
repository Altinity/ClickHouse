#pragma once

#include <thread>

namespace DB
{

/// Inside the scope, a 404 answer of remote storage is expected on the current thread:
/// `PocoHTTPClient` writes no error log for it and does not count it as a request error.
/// A `ReadBufferFromS3` GET answered by an HTTP 404 (`NoSuchKey` or no error document) throws an exception
/// not recorded in `system.errors`; a caller that rethrows it as a failure must call `recordToSystemErrors`.
class Expect404ResponseScope
{
public:
    Expect404ResponseScope();
    ~Expect404ResponseScope();

    static bool is404Expected();

private:
    std::thread::id initial_thread_id;
};

}
