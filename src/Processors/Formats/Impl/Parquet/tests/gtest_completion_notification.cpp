#include <gtest/gtest.h>
#include <config.h>
#if USE_PARQUET

#include <Processors/Formats/Impl/Parquet/ReadCommon.h>

#include <chrono>
#include <future>
#include <limits>
#include <thread>

using namespace DB::Parquet;

/// A `wait_for` timeout so large that it can't be represented by the clock must mean "wait for the
/// notification", not "time is already up". A setting can hold such a value (the `UInt64` maximum is
/// the obvious way to say "never").
TEST(CompletionNotification, WaitForHugeTimeoutWaitsForNotify)
{
    for (UInt64 timeout_ms : {std::numeric_limits<UInt64>::max(), UInt64(std::numeric_limits<Int64>::max()), UInt64(1) << 62})
    {
        CompletionNotification notification;
        std::promise<bool> result;
        auto result_future = result.get_future();
        std::thread waiter([&] { result.set_value(notification.wait_for(timeout_ms)); });

        /// With the bug the wait ends at once with `false`. A sound wait is still going on after a while.
        EXPECT_EQ(result_future.wait_for(std::chrono::milliseconds(200)), std::future_status::timeout)
            << "wait_for(" << timeout_ms << ") returned without a notification";

        notification.notify();
        EXPECT_TRUE(result_future.get());
        waiter.join();
    }
}

TEST(CompletionNotification, WaitForTimesOutAndSeesNotify)
{
    CompletionNotification notification;
    EXPECT_FALSE(notification.wait_for(1));
    EXPECT_FALSE(notification.check());
    notification.notify();
    EXPECT_TRUE(notification.wait_for(1));
    EXPECT_TRUE(notification.wait_for(std::numeric_limits<UInt64>::max()));
}

#endif
