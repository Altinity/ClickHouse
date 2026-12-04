#include <Common/threadPoolCallbackRunner.h>
#include <Common/ThreadPool.h>
#include <Common/CurrentMetrics.h>
#include <Common/Exception.h>

#include <base/scope_guard.h>
#include <gtest/gtest.h>

namespace CurrentMetrics
{
    extern const Metric LocalThread;
    extern const Metric LocalThreadActive;
    extern const Metric LocalThreadScheduled;
}

using namespace DB;

/// `ThreadPoolCallbackRunnerFast::operator()` queues the task before it asks the pool for a thread. If the pool
/// refuses, the exception must not leave the task in the queue: no thread counts it in `queue_size`, so nothing
/// would ever run it, and `active_tasks` would never get back to zero.
TEST(ThreadPoolCallbackRunnerFast, FailedThreadStartDoesNotLeaveTaskInQueue)
{
    ThreadPool pool(CurrentMetrics::LocalThread, CurrentMetrics::LocalThreadActive, CurrentMetrics::LocalThreadScheduled, /*max_threads=*/ 1);

    ThreadPoolCallbackRunnerFast runner;
    runner.initThreadPool(pool, /*max_threads_=*/ 2, ThreadName::UNKNOWN, nullptr);

    /// Every attempt of the pool to start a thread fails from now on.
    CannotAllocateThreadFaultInjector::setFaultProbability(1.0);
    SCOPE_EXIT({ CannotAllocateThreadFaultInjector::setFaultProbability(0.0); });

    bool ran = false;
    EXPECT_THROW(runner([&ran] { ran = true; }), Exception);

    /// The failed task is not left behind: nothing to run inline, and the runner is idle.
    EXPECT_FALSE(runner.runTaskInline());
    EXPECT_TRUE(runner.isIdle());
    EXPECT_FALSE(ran);
}
