#pragma once

#include <thread>

namespace DB
{

/// Inside the scope, a 412 answer to a conditional write is expected on the current thread:
/// `PocoHTTPClient` does not count it as a request error. Unlike `Expect404ResponseScope`, it has no mode and
/// affects only the request error counters: no log line is muted and no message is changed.
/// Open it only around one synchronous SDK call whose failed condition the caller handles. The state is per thread,
/// so it must not span a suspension point, and it also covers any auxiliary request the client makes on that thread
/// inside the call, such as region discovery, credentials refresh or a redirect.
class ExpectPreconditionFailedResponseScope
{
public:
    ExpectPreconditionFailedResponseScope();
    ~ExpectPreconditionFailedResponseScope();

    ExpectPreconditionFailedResponseScope(const ExpectPreconditionFailedResponseScope &) = delete;
    ExpectPreconditionFailedResponseScope & operator=(const ExpectPreconditionFailedResponseScope &) = delete;

    static bool isPreconditionFailedExpected();

private:
    std::thread::id initial_thread_id;
};

}
