#pragma once

#include <thread>

namespace DB
{

/// Inside the scope, a 404 answer of remote storage is expected on the current thread:
/// `PocoHTTPClient` writes no error log for it and does not count it as a request error.
/// A `ReadBufferFromS3` GET answered by an HTTP 404 (`NoSuchKey` or no error document) throws an exception
/// not recorded in `system.errors`; a caller that rethrows it as a failure must call `recordToSystemErrors`.
/// Unlike `ExpectPreconditionFailedResponseScope`, it also mutes the SDK log line and changes the disk error sentence.
/// The state is per thread, so it also covers any auxiliary request the client makes on that thread inside the call,
/// such as region discovery, credentials refresh or a redirect.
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
