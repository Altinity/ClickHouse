#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>

#include <gtest/gtest.h>

namespace DB::Cas::tests
{

/// How long a `WatchedThread` may take to join.
inline constexpr std::chrono::seconds WATCHED_THREAD_WATCHDOG{30};

/// Runs `body` on its own thread; the result or the exception is stored in the object and read only after the join.
///
/// The watchdog covers the native join itself, because a worker can still be running after its result is
/// known (a ready future does not bound `join`). On expiry the process aborts: a blocked thread cannot be
/// stopped from outside, and a hang would use up the rest of the unit-test job. Other CAS tests bound a wait with
/// `future::wait_for`; use this where a worker can block in `join`.
template <typename T>
class WatchedThread
{
public:
    WatchedThread(std::string what_, std::function<T()> body)
        : what(std::move(what_)), test_name(currentTestName())
    {
        /// `result` and `error` are initialized above: the worker captures `this`.
        worker = std::thread([this, run = std::move(body)]
        {
            try
            {
                result.emplace(run());
            }
            catch (...)
            {
                error = std::current_exception();
            }
        });
    }

    WatchedThread(const WatchedThread &) = delete;
    WatchedThread & operator=(const WatchedThread &) = delete;

    /// Joins under the watchdog, then returns the stored result or rethrows what `body` threw.
    T get()
    {
        join();
        if (error)
            std::rethrow_exception(error);
        return std::move(*result);
    }

    /// On an assertion exit the worker is joined under the same watchdog, and the stored result is not consumed.
    ~WatchedThread() { join(); }

private:
    void join()
    {
        if (!worker.joinable())
            return;
        /// Declared before the watchdog thread so they outlive it.
        std::mutex mutex;
        std::condition_variable_any wake;
        {
            std::jthread dog([&](std::stop_token stop)
            {
                std::unique_lock lock(mutex);
                wake.wait_for(lock, stop, WATCHED_THREAD_WATCHDOG, [] { return false; });
                if (stop.stop_requested())
                    return;
                std::fprintf(stderr, "WATCHDOG: %s in %s did not finish within %lld s\n", what.c_str(), test_name.c_str(),
                             static_cast<long long>(WATCHED_THREAD_WATCHDOG.count()));
                std::fflush(stderr);
                std::abort();
            });
            worker.join();
        }
    }

    static std::string currentTestName()
    {
        const ::testing::TestInfo * info = ::testing::UnitTest::GetInstance()->current_test_info();
        return info ? std::string(info->test_suite_name()) + "." + info->name() : std::string("no test");
    }

    const std::string what;
    const std::string test_name;
    std::optional<T> result;
    std::exception_ptr error;
    std::thread worker;
};

}
