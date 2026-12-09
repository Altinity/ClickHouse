#include <gtest/gtest.h>

#include <IO/ParallelReadBuffer.h>
#include <Common/CurrentMetrics.h>
#include <Common/ThreadPool.h>
#include <Common/threadPoolCallbackRunner.h>
#include <Core/Defines.h>

#include <base/scope_guard.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <thread>

namespace CurrentMetrics
{
    extern const Metric LocalThread;
    extern const Metric LocalThreadActive;
    extern const Metric LocalThreadScheduled;
}

using namespace DB;

namespace
{

/// A remote file whose one read has its first byte at once, and then stalls until released, and then delivers the rest.
class FirstByteThenStallInput : public SeekableReadBuffer, public WithFileSize
{
public:
    FirstByteThenStallInput(size_t size_, std::shared_future<void> release_) : SeekableReadBuffer(nullptr, 0), size(size_), release(std::move(release_)) {}

    bool nextImpl() override { return false; }
    off_t seek(off_t off, int) override { return off; }
    off_t getPosition() override { return 0; }
    std::optional<size_t> tryGetFileSize() override { return size; }
    bool supportsReadAt() override { return true; }

    size_t readBigAt(char * to, size_t n, size_t /*offset*/, const std::function<bool(size_t)> & progress_callback) const override
    {
        memset(to, 'x', 1);
        progress_callback(1);
        release.wait();
        memset(to + 1, 'x', n - 1);
        progress_callback(n);
        return n;
    }

private:
    size_t size;
    std::shared_future<void> release;
};

}

/// The first byte of a read is reported as soon as it arrives, but the consumer must not be handed a working buffer of
/// a few bytes for it: a BOM or a `\N` at the start of the data can't be checked in such a buffer. The consumer waits
/// for a piece of data, and the input below has nothing more to report until it is released.
TEST(ParallelReadBuffer, FirstByteIsNotHandedOutAsWorkingBuffer)
{
    const size_t size = 2 * DBMS_DEFAULT_BUFFER_SIZE;

    std::promise<void> release_promise;
    auto release = release_promise.get_future().share();
    FirstByteThenStallInput input(size, release);

    ThreadPool pool(CurrentMetrics::LocalThread, CurrentMetrics::LocalThreadActive, CurrentMetrics::LocalThreadScheduled, /*max_threads=*/ 2);
    auto schedule = threadPoolCallbackRunnerUnsafe<void>(pool, ThreadName::UNKNOWN);

    ParallelReadBuffer buf(input, schedule, /*max_working_readers=*/ 1, /*range_step=*/ size, size);

    std::promise<size_t> first_available_promise;
    auto first_available = first_available_promise.get_future();
    std::thread consumer([&]
    {
        try
        {
            buf.next();
            first_available_promise.set_value(buf.available());
        }
        catch (...)
        {
            first_available_promise.set_exception(std::current_exception());
        }
    });

    std::atomic<bool> released{false};
    auto release_input = [&]
    {
        if (!released.exchange(true))
            release_promise.set_value();
    };

    /// Declared after `buf`, so it runs before `buf` is destroyed. Releases the input if a check below failed.
    SCOPE_EXIT({
        release_input();
        consumer.join();
    });

    EXPECT_EQ(first_available.wait_for(std::chrono::seconds(1)), std::future_status::timeout)
        << "the consumer got a working buffer while only the first byte was read";

    release_input();
    ASSERT_EQ(first_available.wait_for(std::chrono::seconds(60)), std::future_status::ready);
    EXPECT_EQ(first_available.get(), size);
}
