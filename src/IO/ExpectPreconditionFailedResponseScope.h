#pragma once

#include <thread>

namespace DB
{

/// Inside the scope, a 412 answer to a conditional write is expected on the current thread:
/// `PocoHTTPClient` does not count it as a request error. Open it only around one synchronous SDK call
/// whose failed condition the caller handles: the state is per thread, so it must not span a suspension point.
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
