#include <gtest/gtest.h>
#include <config.h>
#if USE_PARQUET

#include <Processors/Formats/Impl/Parquet/Prefetcher.h>

#include <Core/Settings.h>
#include <Formats/FormatParserSharedResources.h>
#include <IO/SeekableReadBuffer.h>
#include <IO/WithFileSize.h>
#include <Common/CurrentMetrics.h>
#include <Common/Exception.h>
#include <Common/FailPoint.h>
#include <Common/ThreadPool.h>
#include <Common/ThreadStatus.h>
#include <Common/setThreadName.h>
#include <Common/tests/gtest_global_context.h>
#include <base/scope_guard.h>
#include <Interpreters/Context.h>

#include <atomic>
#include <chrono>
#include <future>
#include <thread>

namespace CurrentMetrics
{
    extern const Metric LocalThread;
    extern const Metric LocalThreadActive;
    extern const Metric LocalThreadScheduled;
}

namespace ProfileEvents
{
    extern const Event ParquetPrefetcherHedgedReads;
    extern const Event ParquetPrefetcherHedgedFailures;
}

namespace DB::FailPoints
{
    extern const char parquet_prefetcher_hedge_refused_pause[];
}

namespace DB::ErrorCodes
{
    extern const int CANNOT_READ_FROM_ISTREAM;
}

using namespace DB;
using namespace DB::Parquet;

namespace
{

/// A remote file whose first `readBigAt` (the primary read of the task) stalls until released, and whose second
/// one (the hedge) is a slow transfer: it has received its first byte, and keeps calling the progress callback
/// until the callback asks it to stop. It never ends on its own within `max_transfer_ms`, which is far longer than
/// a test is supposed to take.
class StalledRemoteFile : public SeekableReadBuffer, public WithFileSize
{
public:
    explicit StalledRemoteFile(size_t size_) : SeekableReadBuffer(nullptr, 0), size(size_) {}

    bool nextImpl() override { return false; }
    off_t seek(off_t off, int) override { return off; }
    off_t getPosition() override { return 0; }
    std::optional<size_t> tryGetFileSize() override { return size; }
    bool supportsReadAt() override { return true; }

    size_t readBigAt(char * to, size_t n, size_t /*offset*/, const std::function<bool(size_t)> & progress_callback) const override
    {
        if (calls.fetch_add(1) == 0)
        {
            primary_started.set_value();
            primary_release.get_future().wait();
            throw Exception(ErrorCodes::CANNOT_READ_FROM_ISTREAM, "The primary read failed");
        }

        /// The hedge.
        memset(to, 'x', n);
        hedge_started.set_value();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(max_transfer_ms);
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (progress_callback && progress_callback(1))
            {
                hedge_cancelled = true;
                hedge_finished.set_value();
                return 1;
            }
            std::this_thread::yield();
        }
        hedge_finished.set_value();
        return n;
    }

    const size_t size;
    const size_t max_transfer_ms = 10000;
    mutable std::atomic<size_t> calls{0};
    mutable std::promise<void> primary_started;
    mutable std::promise<void> primary_release;
    mutable std::promise<void> hedge_started;
    mutable std::promise<void> hedge_finished;
    mutable std::atomic<bool> hedge_cancelled{false};
};

}

/// A hedge read that is in progress when its reader is shut down must stop: `shutdown` waits for the job, and
/// the result is of no use. The primary read is still stalled, so nothing else ends the hedge: it is not the
/// case of the primary that has succeeded, which stops the hedge anyway.
TEST(ParquetPrefetcher, HedgeIsCancelledByShutdown)
{
    std::thread test_thread([]
    {
        ThreadStatus thread_status;
        auto thread_group = std::make_shared<ThreadGroup>(getContext().context, 0);

        ThreadPool pool(
            CurrentMetrics::LocalThread, CurrentMetrics::LocalThreadActive, CurrentMetrics::LocalThreadScheduled,
            /*max_threads=*/ 4, /*max_free_threads=*/ 4, /*queue_size=*/ 100);

        Settings settings;
        auto shared_resources = std::make_shared<FormatParserSharedResources>(settings, 1);
        shared_resources->io_runner.initThreadPool(pool, 4, ThreadName::PARQUET_PREFETCH, thread_group);
        auto ext = std::make_shared<SharedResourcesExt>();
        shared_resources->opaque = ext;

        ReadOptions options;
        options.format.parquet.hedged_read_ttfb_threshold_ms = 1;
        options.format.parquet.hedged_read_max_bytes = 0;
        options.format.parquet.hedged_read_max_inflight = 4;

        StalledRemoteFile file(1000);
        auto primary_started = file.primary_started.get_future();
        auto hedge_started = file.hedge_started.get_future();
        auto hedge_finished = file.hedge_finished.get_future();

        MemoryUsageDiff diff(ReadStage::ColumnData);
        {
            Prefetcher prefetcher;
            prefetcher.init(&file, options, shared_resources);
            PrefetchHandle handle = prefetcher.registerRange(0, 100, /*likely_to_be_used=*/ true);
            prefetcher.finalizeRanges();
            prefetcher.startPrefetch({&handle}, &diff);

            std::atomic<bool> consumer_got_data{false};
            std::atomic<bool> consumer_got_exception{false};
            std::atomic<bool> primary_released{false};
            std::thread consumer;
            std::thread shutdown_thread;

            /// A failed assertion returns from this scope. A joinable `std::thread` would then terminate the whole
            /// test binary, and the primary read, which is parked, would block the destructor of the `Prefetcher`
            /// forever. So whatever happens, let the primary read go, join the threads, and shut the reader down.
            /// The consumer goes first: a hedge job that the shutdown has skipped, because it had not started,
            /// never finishes, and a consumer that waits for it after a failed primary read would wait forever.
            SCOPE_EXIT({
                if (!primary_released.exchange(true))
                    file.primary_release.set_value();
                if (consumer.joinable())
                    consumer.join();
                if (shutdown_thread.joinable())
                    shutdown_thread.join();
                prefetcher.shutdownTasks();
            });

            /// The primary read is in the IO thread pool, so a consumer that waits for it can hedge.
            ASSERT_EQ(primary_started.wait_for(std::chrono::seconds(60)), std::future_status::ready);

            consumer = std::thread([&]
            {
                try
                {
                    consumer_got_data = !prefetcher.getRangeData(handle).empty();
                }
                catch (...)
                {
                    consumer_got_exception = true;
                }
            });

            /// The consumer has waited for the threshold and started the hedge, which is in progress now.
            ASSERT_EQ(hedge_started.wait_for(std::chrono::seconds(60)), std::future_status::ready);

            /// Blocks until the primary and the hedge are over. The hedge ends because of the shutdown.
            shutdown_thread = std::thread([&] { prefetcher.shutdownTasks(); });

            EXPECT_EQ(hedge_finished.wait_for(std::chrono::seconds(60)), std::future_status::ready);
            EXPECT_TRUE(file.hedge_cancelled) << "The hedge read went on after the shutdown was requested";

            /// Let the primary read go. It fails, and so the consumer has no data: the hedge was cancelled.
            if (!primary_released.exchange(true))
                file.primary_release.set_value();
            shutdown_thread.join();
            consumer.join();

            EXPECT_TRUE(consumer_got_exception);
            EXPECT_FALSE(consumer_got_data);
            EXPECT_EQ(file.calls.load(), 2u);
            /// A hedge that was cancelled is not a failed one.
            EXPECT_EQ(thread_group->performance_counters[ProfileEvents::ParquetPrefetcherHedgedFailures], 0u);
            /// And it has given its slot of the cap back.
            EXPECT_EQ(ext->hedges_inflight.load(), 0u);

            handle.reset(&diff);
        }
        diff.finalized = true;
    });
    test_thread.join();
}

/// The cap on the running hedges is applied by the hedge job. A job that finds the cap reached leaves the task to its
/// primary read, and does not hold the consumers back: the primary read fails here, and a consumer must not wait for
/// the hedge that the job has dropped.
TEST(ParquetPrefetcher, HedgeAtTheCapIsLeftToThePrimary)
{
    std::thread test_thread([]
    {
        ThreadStatus thread_status;
        auto thread_group = std::make_shared<ThreadGroup>(getContext().context, 0);

        ThreadPool pool(
            CurrentMetrics::LocalThread, CurrentMetrics::LocalThreadActive, CurrentMetrics::LocalThreadScheduled,
            /*max_threads=*/ 4, /*max_free_threads=*/ 4, /*queue_size=*/ 100);

        Settings settings;
        auto shared_resources = std::make_shared<FormatParserSharedResources>(settings, 1);
        shared_resources->io_runner.initThreadPool(pool, 4, ThreadName::PARQUET_PREFETCH, thread_group);
        auto ext = std::make_shared<SharedResourcesExt>();
        /// Another hedge of the scan is running, and the cap is 1.
        ext->hedges_inflight = 1;
        shared_resources->opaque = ext;

        ReadOptions options;
        options.format.parquet.hedged_read_ttfb_threshold_ms = 1;
        options.format.parquet.hedged_read_max_bytes = 0;
        options.format.parquet.hedged_read_max_inflight = 1;

        StalledRemoteFile file(1000);
        auto primary_started = file.primary_started.get_future();
        auto hedge_started = file.hedge_started.get_future();

        MemoryUsageDiff diff(ReadStage::ColumnData);
        {
            Prefetcher prefetcher;
            prefetcher.init(&file, options, shared_resources);
            PrefetchHandle handle = prefetcher.registerRange(0, 100, /*likely_to_be_used=*/ true);
            prefetcher.finalizeRanges();
            prefetcher.startPrefetch({&handle}, &diff);

            std::atomic<bool> consumer_got_exception{false};
            std::atomic<bool> primary_released{false};
            std::thread consumer;
            /// Declared before `SCOPE_EXIT`, so that the cleanup, which disables the failpoint and so ends the wait,
            /// runs before this is destroyed (the destructor waits for the task).
            std::future<void> refused_pause;

            /// See `HedgeIsCancelledByShutdown`: a failed assertion must not leave the primary read parked. The paused
            /// job of the refused hedge is released too.
            SCOPE_EXIT({
                FailPointInjection::disableFailPoint(FailPoints::parquet_prefetcher_hedge_refused_pause);
                if (!primary_released.exchange(true))
                    file.primary_release.set_value();
                if (consumer.joinable())
                    consumer.join();
                prefetcher.shutdownTasks();
            });

            ASSERT_EQ(primary_started.wait_for(std::chrono::seconds(60)), std::future_status::ready);

            /// The job of the refused hedge pauses right after the refusal, which is the event that the test waits
            /// for: it is not a time that has to pass for a hedge to show up.
            FailPointInjection::enableFailPoint(FailPoints::parquet_prefetcher_hedge_refused_pause);
            consumer = std::thread([&]
            {
                try
                {
                    prefetcher.getRangeData(handle);
                }
                catch (...)
                {
                    consumer_got_exception = true;
                }
            });

            /// The consumer waits for the threshold, and starts the job, which finds no slot. The refused job has
            /// not read anything. The wait is bounded: if the cap does not refuse, the test fails instead of hanging.
            refused_pause = std::async(std::launch::async, []
            {
                FailPointInjection::waitForPause(FailPoints::parquet_prefetcher_hedge_refused_pause);
            });
            ASSERT_EQ(refused_pause.wait_for(std::chrono::seconds(60)), std::future_status::ready);
            EXPECT_EQ(hedge_started.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
            FailPointInjection::notifyFailPoint(FailPoints::parquet_prefetcher_hedge_refused_pause);

            /// The primary read fails. The consumer must not wait for the hedge that the job has dropped.
            if (!primary_released.exchange(true))
                file.primary_release.set_value();
            consumer.join();

            EXPECT_TRUE(consumer_got_exception);
            EXPECT_EQ(file.calls.load(), 1u);
            /// The slot that was refused is given back, and the one of the other hedge is not touched.
            EXPECT_EQ(ext->hedges_inflight.load(), 1u);

            handle.reset(&diff);
        }
        diff.finalized = true;
    });
    test_thread.join();
}

namespace
{

/// A file whose primary read (the first `readBigAt`) is parked until released, and then succeeds, and whose
/// hedge (the second one) fails at once.
class FailingHedgeFile : public SeekableReadBuffer, public WithFileSize
{
public:
    explicit FailingHedgeFile(size_t size_) : SeekableReadBuffer(nullptr, 0), size(size_) {}

    bool nextImpl() override { return false; }
    off_t seek(off_t off, int) override { return off; }
    off_t getPosition() override { return 0; }
    std::optional<size_t> tryGetFileSize() override { return size; }
    bool supportsReadAt() override { return true; }

    size_t readBigAt(char * to, size_t n, size_t /*offset*/, const std::function<bool(size_t)> & /*progress_callback*/) const override
    {
        if (calls.fetch_add(1) == 0)
        {
            primary_started.set_value();
            primary_release.get_future().wait();
            memset(to, 'p', n);
            return n;
        }

        hedge_called.set_value();
        throw Exception(ErrorCodes::CANNOT_READ_FROM_ISTREAM, "The hedged read failed");
    }

    const size_t size;
    mutable std::atomic<size_t> calls{0};
    mutable std::promise<void> primary_started;
    mutable std::promise<void> primary_release;
    mutable std::promise<void> hedge_called;
};

}

/// A hedge that fails with an error (not because it was cancelled) is counted, and the consumer still gets the
/// data of the primary read.
TEST(ParquetPrefetcher, FailedHedgeIsCounted)
{
    std::thread test_thread([]
    {
        ThreadStatus thread_status;
        auto thread_group = std::make_shared<ThreadGroup>(getContext().context, 0);

        ThreadPool pool(
            CurrentMetrics::LocalThread, CurrentMetrics::LocalThreadActive, CurrentMetrics::LocalThreadScheduled,
            /*max_threads=*/ 4, /*max_free_threads=*/ 4, /*queue_size=*/ 100);

        Settings settings;
        auto shared_resources = std::make_shared<FormatParserSharedResources>(settings, 1);
        shared_resources->io_runner.initThreadPool(pool, 4, ThreadName::PARQUET_PREFETCH, thread_group);
        shared_resources->opaque = std::make_shared<SharedResourcesExt>();

        ReadOptions options;
        options.format.parquet.hedged_read_ttfb_threshold_ms = 1;
        options.format.parquet.hedged_read_max_bytes = 0;
        options.format.parquet.hedged_read_max_inflight = 4;

        FailingHedgeFile file(1000);
        auto primary_started = file.primary_started.get_future();
        auto hedge_called = file.hedge_called.get_future();

        MemoryUsageDiff diff(ReadStage::ColumnData);
        {
            Prefetcher prefetcher;
            prefetcher.init(&file, options, shared_resources);
            PrefetchHandle handle = prefetcher.registerRange(0, 100, /*likely_to_be_used=*/ true);
            prefetcher.finalizeRanges();
            prefetcher.startPrefetch({&handle}, &diff);

            std::atomic<bool> consumer_got_primary_data{false};
            std::atomic<bool> primary_released{false};
            std::thread consumer;

            /// See `HedgeIsCancelledByShutdown`: a failed assertion must not leave the primary read parked.
            SCOPE_EXIT({
                if (!primary_released.exchange(true))
                    file.primary_release.set_value();
                if (consumer.joinable())
                    consumer.join();
                prefetcher.shutdownTasks();
            });

            ASSERT_EQ(primary_started.wait_for(std::chrono::seconds(60)), std::future_status::ready);

            consumer = std::thread([&]
            {
                /// An exception must not escape the thread, which would terminate the whole test binary. The check
                /// below fails then, since the flag is not set.
                try
                {
                    auto data = prefetcher.getRangeData(handle);
                    consumer_got_primary_data = !data.empty() && data[0] == 'p';
                }
                catch (...)
                {
                }
            });

            /// The consumer has waited for the threshold and started the hedge, which fails at once, while the
            /// primary read is still parked. The failure is counted by the hedge job, a little later.
            ASSERT_EQ(hedge_called.wait_for(std::chrono::seconds(60)), std::future_status::ready);
            const auto count_by = std::chrono::steady_clock::now() + std::chrono::seconds(60);
            while (thread_group->performance_counters[ProfileEvents::ParquetPrefetcherHedgedFailures] == 0
                   && std::chrono::steady_clock::now() < count_by)
                std::this_thread::yield();
            EXPECT_EQ(thread_group->performance_counters[ProfileEvents::ParquetPrefetcherHedgedFailures], 1u);

            if (!primary_released.exchange(true))
                file.primary_release.set_value();
            consumer.join();

            EXPECT_TRUE(consumer_got_primary_data);
            EXPECT_EQ(file.calls.load(), 2u);

            handle.reset(&diff);
        }
        diff.finalized = true;
    });
    test_thread.join();
}

namespace
{

/// A file that answers at once, and remembers whether the read got a progress callback.
class RecordingFile : public SeekableReadBuffer, public WithFileSize
{
public:
    explicit RecordingFile(size_t size_) : SeekableReadBuffer(nullptr, 0), size(size_) {}

    bool nextImpl() override { return false; }
    off_t seek(off_t off, int) override { return off; }
    off_t getPosition() override { return 0; }
    std::optional<size_t> tryGetFileSize() override { return size; }
    bool supportsReadAt() override { return true; }

    size_t readBigAt(char * to, size_t n, size_t /*offset*/, const std::function<bool(size_t)> & progress_callback) const override
    {
        had_callback = bool(progress_callback);
        memset(to, 'x', n);
        return n;
    }

    const size_t size;
    mutable std::atomic<bool> had_callback{false};
};

/// Reads one range of 100 bytes with these options, and tells whether the read was given a progress callback.
bool readGetsProgressCallback(const ReadOptions & options)
{
    bool had_callback = false;
    std::thread test_thread([&]
    {
        ThreadStatus thread_status;
        auto thread_group = std::make_shared<ThreadGroup>(getContext().context, 0);

        ThreadPool pool(
            CurrentMetrics::LocalThread, CurrentMetrics::LocalThreadActive, CurrentMetrics::LocalThreadScheduled,
            /*max_threads=*/ 4, /*max_free_threads=*/ 4, /*queue_size=*/ 100);

        Settings settings;
        auto shared_resources = std::make_shared<FormatParserSharedResources>(settings, 1);
        shared_resources->io_runner.initThreadPool(pool, 4, ThreadName::PARQUET_PREFETCH, thread_group);
        shared_resources->opaque = std::make_shared<SharedResourcesExt>();

        RecordingFile file(1000);
        MemoryUsageDiff diff(ReadStage::ColumnData);
        {
            Prefetcher prefetcher;
            prefetcher.init(&file, options, shared_resources);
            PrefetchHandle handle = prefetcher.registerRange(0, 100, /*likely_to_be_used=*/ true);
            prefetcher.finalizeRanges();
            prefetcher.startPrefetch({&handle}, &diff);
            EXPECT_EQ(prefetcher.getRangeData(handle).size(), 100u);
            had_callback = file.had_callback;
            handle.reset(&diff);
        }
        diff.finalized = true;
    });
    test_thread.join();
    return had_callback;
}

}

/// A reader that gets a progress callback splits off the first byte of the read, so only the reads that can be
/// hedged are given one.
TEST(ParquetPrefetcher, ProgressCallbackOnlyForReadsThatCanBeHedged)
{
    ReadOptions options;
    options.format.parquet.hedged_read_max_bytes = 0;
    options.format.parquet.hedged_read_max_inflight = 4;

    /// Hedging is off.
    EXPECT_FALSE(readGetsProgressCallback(options));

    options.format.parquet.hedged_read_ttfb_threshold_ms = 1000;
    EXPECT_TRUE(readGetsProgressCallback(options));

    /// The read is larger than the limit of the size of a hedged read.
    options.format.parquet.hedged_read_max_bytes = 10;
    EXPECT_FALSE(readGetsProgressCallback(options));
}

namespace
{

/// A remote file whose primary read (the first `readBigAt`) stalls until released, and then reads 'p'. Every later
/// read (a hedge) answers at once with 'x', and reports that it has started.
class StalledPrimaryFile : public SeekableReadBuffer, public WithFileSize
{
public:
    explicit StalledPrimaryFile(size_t size_) : SeekableReadBuffer(nullptr, 0), size(size_) {}

    bool nextImpl() override { return false; }
    off_t seek(off_t off, int) override { return off; }
    off_t getPosition() override { return 0; }
    std::optional<size_t> tryGetFileSize() override { return size; }
    bool supportsReadAt() override { return true; }

    size_t readBigAt(char * to, size_t n, size_t /*offset*/, const std::function<bool(size_t)> & /*progress_callback*/) const override
    {
        const size_t call = calls.fetch_add(1);
        if (call == 0)
        {
            primary_started.set_value();
            primary_release.get_future().wait();
            memset(to, 'p', n);
            return n;
        }

        /// The hedge.
        memset(to, 'x', n);
        if (call == 1)
            hedge_started.set_value();
        return n;
    }

    const size_t size;
    mutable std::atomic<size_t> calls{0};
    mutable std::promise<void> primary_started;
    mutable std::promise<void> primary_release;
    mutable std::promise<void> hedge_started;
};

}

/// A hedge that the cap refused is not lost: when the cap has room again, the next consumer of the task starts it.
TEST(ParquetPrefetcher, RefusedHedgeIsStartedByALaterConsumer)
{
    std::thread test_thread([]
    {
        ThreadStatus thread_status;
        auto thread_group = std::make_shared<ThreadGroup>(getContext().context, 0);

        ThreadPool pool(
            CurrentMetrics::LocalThread, CurrentMetrics::LocalThreadActive, CurrentMetrics::LocalThreadScheduled,
            /*max_threads=*/ 4, /*max_free_threads=*/ 4, /*queue_size=*/ 100);

        Settings settings;
        auto shared_resources = std::make_shared<FormatParserSharedResources>(settings, 1);
        shared_resources->io_runner.initThreadPool(pool, 4, ThreadName::PARQUET_PREFETCH, thread_group);
        auto ext = std::make_shared<SharedResourcesExt>();
        /// Another hedge of the scan holds the only slot.
        ext->hedges_inflight = 1;
        shared_resources->opaque = ext;

        ReadOptions options;
        options.format.parquet.hedged_read_ttfb_threshold_ms = 1;
        options.format.parquet.hedged_read_max_bytes = 0;
        options.format.parquet.hedged_read_max_inflight = 1;

        StalledPrimaryFile file(1000);
        auto primary_started = file.primary_started.get_future();
        auto hedge_started = file.hedge_started.get_future();

        MemoryUsageDiff diff(ReadStage::ColumnData);
        {
            Prefetcher prefetcher;
            prefetcher.init(&file, options, shared_resources);
            PrefetchHandle handle = prefetcher.registerRange(0, 100, /*likely_to_be_used=*/ true);
            prefetcher.finalizeRanges();
            prefetcher.startPrefetch({&handle}, &diff);

            /// Declared before `SCOPE_EXIT`, so that the threads are joined before these are destroyed.
            std::atomic<bool> primary_released{false};
            std::atomic<bool> second_consumer_got_exception{false};
            std::atomic<char> second_consumer_first_byte{0};
            std::promise<void> second_returned;
            auto second_returned_future = second_returned.get_future();
            std::thread first_consumer;
            std::thread second_consumer;
            /// Declared before `SCOPE_EXIT`, so that the cleanup, which disables the failpoint and so ends the wait,
            /// runs before this is destroyed (the destructor waits for the task).
            std::future<void> refused_pause;

            /// See `HedgeIsCancelledByShutdown`: a failed assertion must not leave the primary read parked. The paused
            /// job of the refused hedge is released too.
            SCOPE_EXIT({
                FailPointInjection::disableFailPoint(FailPoints::parquet_prefetcher_hedge_refused_pause);
                if (!primary_released.exchange(true))
                    file.primary_release.set_value();
                if (first_consumer.joinable())
                    first_consumer.join();
                if (second_consumer.joinable())
                    second_consumer.join();
                prefetcher.shutdownTasks();
            });

            ASSERT_EQ(primary_started.wait_for(std::chrono::seconds(60)), std::future_status::ready);

            /// The first consumer waits for the threshold, and asks for a hedge, which the cap refuses. The job of the
            /// refused hedge pauses right after it has set the state back to NotStarted, which is known to the test.
            FailPointInjection::enableFailPoint(FailPoints::parquet_prefetcher_hedge_refused_pause);
            first_consumer = std::thread([&]
            {
                try
                {
                    prefetcher.getRangeData(handle);
                }
                catch (...)
                {
                    /// Not expected: the primary read succeeds when it is released.
                }
            });

            /// The refused job has not read anything, and the state is NotStarted now. The wait is bounded: if the
            /// cap does not refuse, the test fails instead of hanging.
            refused_pause = std::async(std::launch::async, []
            {
                FailPointInjection::waitForPause(FailPoints::parquet_prefetcher_hedge_refused_pause);
            });
            ASSERT_EQ(refused_pause.wait_for(std::chrono::seconds(60)), std::future_status::ready);
            EXPECT_EQ(hedge_started.wait_for(std::chrono::seconds(0)), std::future_status::timeout);

            /// The cap has room again. The second consumer of the same task asks for the data: it starts the hedge, and
            /// gets the data of the hedge while the primary read is still parked. Without a hedge it would wait for the
            /// primary read, and the check below would fail; the cleanup releases the primary read then.
            ext->hedges_inflight = 0;
            FailPointInjection::notifyFailPoint(FailPoints::parquet_prefetcher_hedge_refused_pause);
            second_consumer = std::thread([&]
            {
                try
                {
                    auto data = prefetcher.getRangeData(handle);
                    second_consumer_first_byte = data.empty() ? 0 : data[0];
                }
                catch (...)
                {
                    second_consumer_got_exception = true;
                }
                second_returned.set_value();
            });
            ASSERT_EQ(second_returned_future.wait_for(std::chrono::seconds(60)), std::future_status::ready);

            EXPECT_FALSE(second_consumer_got_exception);
            EXPECT_EQ(second_consumer_first_byte.load(), 'x');
            EXPECT_EQ(thread_group->performance_counters[ProfileEvents::ParquetPrefetcherHedgedReads], 1u);

            handle.reset(&diff);
        }
        diff.finalized = true;
    });
    test_thread.join();
}

namespace
{

/// A remote file whose primary read is stalled before its first byte until it is released, and whose hedge delivers the
/// data at once. When the primary read is released, its first byte arrives, and the progress callback tells whether the
/// read is to stop.
class LateFirstByteFile : public SeekableReadBuffer, public WithFileSize
{
public:
    explicit LateFirstByteFile(size_t size_) : SeekableReadBuffer(nullptr, 0), size(size_) {}

    bool nextImpl() override { return false; }
    off_t seek(off_t off, int) override { return off; }
    off_t getPosition() override { return 0; }
    std::optional<size_t> tryGetFileSize() override { return size; }
    bool supportsReadAt() override { return true; }

    size_t readBigAt(char * to, size_t n, size_t /*offset*/, const std::function<bool(size_t)> & progress_callback) const override
    {
        if (calls.fetch_add(1) == 0)
        {
            primary_started.set_value();
            primary_release.get_future().wait();
            /// The first byte arrives.
            primary_cancelled = progress_callback && progress_callback(1);
            primary_finished.set_value();
            if (primary_cancelled)
                return 1;
            memset(to, 'p', n);
            return n;
        }

        /// The hedge.
        memset(to, 'x', n);
        return n;
    }

    const size_t size;
    mutable std::atomic<size_t> calls{0};
    mutable std::promise<void> primary_started;
    mutable std::promise<void> primary_release;
    mutable std::promise<void> primary_finished;
    mutable std::atomic<bool> primary_cancelled{false};
};

}

/// The read that has lost is not left to finish: when a hedge has delivered the data, the primary read, which gets
/// its first byte only now, is told to stop. (Before its first byte it has no progress step, so nothing can stop it.)
TEST(ParquetPrefetcher, PrimaryIsCancelledOnceTheHedgeHasWon)
{
    std::thread test_thread([]
    {
        ThreadStatus thread_status;
        auto thread_group = std::make_shared<ThreadGroup>(getContext().context, 0);

        ThreadPool pool(
            CurrentMetrics::LocalThread, CurrentMetrics::LocalThreadActive, CurrentMetrics::LocalThreadScheduled,
            /*max_threads=*/ 4, /*max_free_threads=*/ 4, /*queue_size=*/ 100);

        Settings settings;
        auto shared_resources = std::make_shared<FormatParserSharedResources>(settings, 1);
        shared_resources->io_runner.initThreadPool(pool, 4, ThreadName::PARQUET_PREFETCH, thread_group);
        auto ext = std::make_shared<SharedResourcesExt>();
        shared_resources->opaque = ext;

        ReadOptions options;
        options.format.parquet.hedged_read_ttfb_threshold_ms = 1;
        options.format.parquet.hedged_read_max_bytes = 0;
        options.format.parquet.hedged_read_max_inflight = 4;

        LateFirstByteFile file(1000);
        auto primary_started = file.primary_started.get_future();
        auto primary_finished = file.primary_finished.get_future();

        MemoryUsageDiff diff(ReadStage::ColumnData);
        {
            Prefetcher prefetcher;
            prefetcher.init(&file, options, shared_resources);
            PrefetchHandle handle = prefetcher.registerRange(0, 100, /*likely_to_be_used=*/ true);
            prefetcher.finalizeRanges();
            prefetcher.startPrefetch({&handle}, &diff);

            /// Declared before `SCOPE_EXIT`, so that the thread is joined before these are destroyed.
            std::atomic<bool> primary_released{false};
            std::atomic<bool> consumer_got_exception{false};
            std::atomic<char> consumer_first_byte{0};
            std::promise<void> consumer_returned;
            auto consumer_returned_future = consumer_returned.get_future();
            std::thread consumer;

            /// See `HedgeIsCancelledByShutdown`: a failed assertion must not leave the primary read parked.
            SCOPE_EXIT({
                if (!primary_released.exchange(true))
                    file.primary_release.set_value();
                if (consumer.joinable())
                    consumer.join();
                prefetcher.shutdownTasks();
            });

            ASSERT_EQ(primary_started.wait_for(std::chrono::seconds(60)), std::future_status::ready);

            /// The consumer waits for the threshold, starts the hedge, and gets its data while the primary read is
            /// still stalled.
            consumer = std::thread([&]
            {
                try
                {
                    auto data = prefetcher.getRangeData(handle);
                    consumer_first_byte = data.empty() ? 0 : data[0];
                }
                catch (...)
                {
                    consumer_got_exception = true;
                }
                consumer_returned.set_value();
            });
            ASSERT_EQ(consumer_returned_future.wait_for(std::chrono::seconds(60)), std::future_status::ready);
            EXPECT_FALSE(consumer_got_exception);
            EXPECT_EQ(consumer_first_byte.load(), 'x');

            /// The first byte of the primary read arrives: the read must be told to stop.
            if (!primary_released.exchange(true))
                file.primary_release.set_value();
            ASSERT_EQ(primary_finished.wait_for(std::chrono::seconds(60)), std::future_status::ready);
            EXPECT_TRUE(file.primary_cancelled) << "The primary read was not told to stop after the hedge had delivered the data";

            /// The consumers still get the data of the hedge, whatever the end of the primary read is. (Not a bare call:
            /// an exception that leaves this thread would end the whole test binary instead of failing the test.)
            char later_consumer_first_byte = 0;
            EXPECT_NO_THROW({
                auto data = prefetcher.getRangeData(handle);
                later_consumer_first_byte = data.empty() ? 0 : data[0];
            });
            EXPECT_EQ(later_consumer_first_byte, 'x');

            handle.reset(&diff);
        }
        diff.finalized = true;
    });
    test_thread.join();
}

#endif
