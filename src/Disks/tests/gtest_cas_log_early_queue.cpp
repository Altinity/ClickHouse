#include <gtest/gtest.h>

#include <Common/ProfileEvents.h>
#include <Common/tests/gtest_global_context.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcScheduler.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/tests/cas_test_helpers.h>
#include <Interpreters/CasSystemLogQueue.h>
#include <Interpreters/Context.h>
#include <Interpreters/ContentAddressedGarbageCollectionLog.h>
#include <Interpreters/ContentAddressedLog.h>

#include <Poco/AutoPtr.h>
#include <Poco/Util/XMLConfiguration.h>

#include <atomic>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

using namespace DB::Cas;

namespace DB::ContentAddressedSetting
{
extern const ContentAddressedSettingsBool gc_enabled;
extern const ContentAddressedSettingsUInt64 gc_interval_sec;
}

namespace ProfileEvents
{
extern const Event CASLogRowsDroppedLogNotReady;
extern const Event CASGcLogRowsDroppedLogNotReady;
}

namespace
{

using LogQueue = DB::CasSystemLogQueue<DB::ContentAddressedLogElement>;
using GcLogQueue = DB::CasSystemLogQueue<DB::ContentAddressedGarbageCollectionLogElement>;

constexpr size_t early_cap = 256;

DB::SystemLogQueueSettings smallQueueSettings()
{
    DB::SystemLogQueueSettings settings;
    settings.database = "system";
    settings.table = "cas_log";
    settings.reserved_size_rows = 16;
    settings.max_size_rows = 1024;
    settings.buffer_size_rows_flush_threshold = 512;
    settings.flush_interval_milliseconds = 100;
    return settings;
}

ProfileEvents::Count counterValue(ProfileEvents::Event event)
{
    return ProfileEvents::global_counters[event];
}

DB::ContextMutablePtr makeTestContext()
{
    return DB::Context::createCopy(getContext().context);
}

/// Only an exit-test child may call this: the config belongs to the process-wide shared context.
void setServerConfig(const DB::ContextMutablePtr & context, const std::string & inner)
{
    std::istringstream in("<clickhouse>" + inner + "</clickhouse>"); /// STYLE_CHECK_ALLOW_STD_STRING_STREAM
    context->setConfig(Poco::AutoPtr<Poco::Util::XMLConfiguration>(new Poco::Util::XMLConfiguration(in)));
}

std::shared_ptr<DB::ContentAddressedMetadataStorage> openStorage(
    const DB::ContextPtr & context, bool gc_enabled, bool startup = true)
{
    const auto scratch = std::filesystem::temp_directory_path()
        / ("cas_log_early_queue_scratch_" + std::to_string(::getpid()));
    auto settings = DB::Cas::tests::makeSettingsForTest("test", scratch);
    settings[DB::ContentAddressedSetting::gc_enabled] = gc_enabled;
    /// No scheduled round during the test; a round runs only when the test asks for one.
    settings[DB::ContentAddressedSetting::gc_interval_sec] = 3600;
    settings.validate();
    auto storage = std::make_shared<DB::ContentAddressedMetadataStorage>(
        DB::Cas::tests::makeLocalObjectStorageForTest(), "pool", "srv1", "", context, settings);
    if (startup)
        storage->startup();
    return storage;
}

/// Takes every row queued so far, as the log's flush thread would.
template <typename Element>
std::vector<Element> drain(DB::CasSystemLogQueue<Element> & log_queue)
{
    auto queue = log_queue.queue();
    if (!queue)
        return {};
    queue->notifyFlush(queue->getLastLogIndex(), /*should_prepare_tables_anyway=*/false);
    return queue->pop().logs;
}

/// Collects the failures of an exit-test child and ends it. A child prints what failed, because gtest
/// shows only the exit code and the child's stderr.
class ChildChecks
{
public:
    void expect(bool ok, const std::string & what)
    {
        if (!ok)
        {
            std::fprintf(stderr, "CHECK FAILED: %s\n", what.c_str());
            ++failures;
        }
    }

    [[noreturn]] void finish() const
    {
        std::fflush(stderr);
        std::_Exit(failures == 0 ? 0 : 1);
    }

private:
    int failures = 0;
};

template <typename Body>
[[noreturn]] void runChild(Body && body)
{
    ChildChecks checks;
    try
    {
        body(checks);
    }
    catch (...)
    {
        checks.expect(false, "unexpected exception: " + DB::getCurrentExceptionMessage(false));
    }
    checks.finish();
}

}

/// State tests use their own instance, never the process-wide statics.

TEST(CASLogEarlyQueue, MissingQueueRefusesWithoutCounting)
{
    GcLogQueue log_queue("cas_gc_log", ProfileEvents::CASGcLogRowsDroppedLogNotReady);
    const auto before = counterValue(ProfileEvents::CASGcLogRowsDroppedLogNotReady);

    EXPECT_FALSE(log_queue.admit(getContext().context));
    EXPECT_EQ(log_queue.queue(), nullptr);
    EXPECT_FALSE(log_queue.gate(getContext().context));
    EXPECT_EQ(counterValue(ProfileEvents::CASGcLogRowsDroppedLogNotReady) - before, 0u);

    /// The refusals reserved nothing: every slot is still free once the queue exists.
    log_queue.queueForLog(smallQueueSettings());
    for (size_t i = 0; i < early_cap; ++i)
        ASSERT_TRUE(log_queue.admit(getContext().context)) << i;
}

TEST(CASLogEarlyQueue, ConcurrentAdmitsTakeExactlyTheCap)
{
    GcLogQueue log_queue("cas_gc_log", ProfileEvents::CASGcLogRowsDroppedLogNotReady);
    log_queue.queueForLog(smallQueueSettings());
    const auto before = counterValue(ProfileEvents::CASGcLogRowsDroppedLogNotReady);

    constexpr size_t threads = 16;
    constexpr size_t calls_per_thread = 32;
    std::atomic<size_t> admitted{0};
    std::vector<std::thread> workers;
    for (size_t t = 0; t < threads; ++t)
        workers.emplace_back([&]
        {
            for (size_t i = 0; i < calls_per_thread; ++i)
                if (log_queue.admit(getContext().context))
                    admitted.fetch_add(1);
        });
    for (auto & worker : workers)
        worker.join();

    EXPECT_EQ(admitted.load(), early_cap);
    EXPECT_EQ(counterValue(ProfileEvents::CASGcLogRowsDroppedLogNotReady) - before, threads * calls_per_thread - early_cap);
    EXPECT_EQ(log_queue.state(), GcLogQueue::State::Early);
}

TEST(CASLogEarlyQueue, NeverStartedLogKeepsTheCap)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogRowsDroppedLogNotReady);
    /// A log constructed on the queue but never started.
    const auto first = log_queue.queueForLog(smallQueueSettings());
    log_queue.queueForLog(smallQueueSettings());
    for (size_t i = 0; i < early_cap; ++i)
        ASSERT_TRUE(log_queue.admit(getContext().context)) << i;
    const auto before = counterValue(ProfileEvents::CASLogRowsDroppedLogNotReady);

    EXPECT_FALSE(log_queue.admit(getContext().context));
    EXPECT_EQ(counterValue(ProfileEvents::CASLogRowsDroppedLogNotReady) - before, 1u);
    EXPECT_EQ(log_queue.queue(), first);
}

TEST(CASLogEarlyQueue, GateCountsItsFirstRefusalAtTheLimitOnce)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogRowsDroppedLogNotReady);
    log_queue.queueForLog(smallQueueSettings());
    for (size_t i = 0; i < early_cap; ++i)
        ASSERT_TRUE(log_queue.admit(getContext().context)) << i;
    const auto before = counterValue(ProfileEvents::CASLogRowsDroppedLogNotReady);

    for (size_t i = 0; i < 3; ++i)
        EXPECT_FALSE(log_queue.gate(getContext().context));

    EXPECT_EQ(counterValue(ProfileEvents::CASLogRowsDroppedLogNotReady) - before, 1u);
}

/// A producer that read `Early` is paused while the log starts, or closes, before it reserves a slot.
TEST(CASLogEarlyQueue, AdmitAcrossAStartTakesNoEarlySlot)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogRowsDroppedLogNotReady);
    log_queue.queueForLog(smallQueueSettings());
    for (size_t i = 0; i + 1 < early_cap; ++i)
        ASSERT_TRUE(log_queue.admit(getContext().context)) << i;
    DB::Cas::tests::ScopedLogCapture capture("CasSystemLogQueue", "warning");
    bool started = false;
    log_queue.setEarlyPathHookForTest([&]
    {
        if (!std::exchange(started, true))
            log_queue.markConsuming();
    });

    EXPECT_TRUE(log_queue.admit(getContext().context));
    EXPECT_EQ(capture.count("reached the limit"), 0u) << capture.captured();
}

TEST(CASLogEarlyQueue, AdmitAcrossACloseIsRefusedWithoutCounting)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogRowsDroppedLogNotReady);
    log_queue.queueForLog(smallQueueSettings());
    for (size_t i = 0; i + 1 < early_cap; ++i)
        ASSERT_TRUE(log_queue.admit(getContext().context)) << i;
    DB::Cas::tests::ScopedLogCapture capture("CasSystemLogQueue", "warning");
    log_queue.setEarlyPathHookForTest([&]
    {
        log_queue.markClosed();
    });
    const auto before = counterValue(ProfileEvents::CASLogRowsDroppedLogNotReady);

    EXPECT_FALSE(log_queue.admit(getContext().context));
    EXPECT_EQ(capture.count("reached the limit"), 0u) << capture.captured();
    EXPECT_EQ(counterValue(ProfileEvents::CASLogRowsDroppedLogNotReady) - before, 0u);
}

TEST(CASLogEarlyQueue, ConsumingLiftsTheCap)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogRowsDroppedLogNotReady);
    log_queue.queueForLog(smallQueueSettings());
    for (size_t i = 0; i < early_cap; ++i)
        ASSERT_TRUE(log_queue.admit(getContext().context)) << i;
    const auto before = counterValue(ProfileEvents::CASLogRowsDroppedLogNotReady);

    log_queue.markConsuming();

    EXPECT_EQ(log_queue.state(), LogQueue::State::Consuming);
    EXPECT_TRUE(log_queue.gate(getContext().context));
    for (size_t i = 0; i < early_cap; ++i)
        ASSERT_TRUE(log_queue.admit(getContext().context)) << i;
    EXPECT_EQ(counterValue(ProfileEvents::CASLogRowsDroppedLogNotReady) - before, 0u);
}

TEST(CASLogEarlyQueue, ClosedRefusesWithoutCountingAndStaysClosed)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogRowsDroppedLogNotReady);
    log_queue.queueForLog(smallQueueSettings());
    log_queue.markConsuming();
    const auto before = counterValue(ProfileEvents::CASLogRowsDroppedLogNotReady);

    log_queue.markClosed();
    log_queue.markClosed();
    log_queue.markConsuming();

    EXPECT_EQ(log_queue.state(), LogQueue::State::Closed);
    EXPECT_FALSE(log_queue.gate(getContext().context));
    EXPECT_FALSE(log_queue.admit(getContext().context));
    EXPECT_EQ(counterValue(ProfileEvents::CASLogRowsDroppedLogNotReady) - before, 0u);
}

TEST(CASLogEarlyQueue, GateIsFalseForAnExpiredContext)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogRowsDroppedLogNotReady);
    log_queue.queueForLog(smallQueueSettings());
    log_queue.markConsuming();
    DB::ContextWeakPtr weak_context;
    {
        auto context = makeTestContext();
        weak_context = context;
        ASSERT_TRUE(log_queue.gate(weak_context));
    }

    EXPECT_FALSE(log_queue.gate(weak_context));
}

TEST(CASLogEarlyQueue, EarlyGateOpensWithAQueueAndCapacity)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogRowsDroppedLogNotReady);
    ASSERT_FALSE(log_queue.gate(getContext().context));

    log_queue.queueForLog(smallQueueSettings());

    EXPECT_TRUE(log_queue.gate(getContext().context));
}

TEST(CASLogEarlyQueue, QueueForLogNamesDifferingKeysAndKeepsTheQueue)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogRowsDroppedLogNotReady);
    DB::Cas::tests::ScopedLogCapture capture("CasSystemLogQueue", "warning");
    const auto early = smallQueueSettings();
    const auto first = log_queue.queueForLog(early);
    ASSERT_EQ(capture.captured(), "");

    auto later = early;
    later.max_size_rows = 2048;
    later.flush_interval_milliseconds = 200;
    const auto second = log_queue.queueForLog(later);

    EXPECT_EQ(second, first);
    const auto warnings = capture.captured();
    EXPECT_NE(warnings.find("max_size_rows"), std::string::npos) << warnings;
    EXPECT_NE(warnings.find("flush_interval_milliseconds"), std::string::npos) << warnings;
    EXPECT_EQ(warnings.find("reserved_size_rows"), std::string::npos) << warnings;
    EXPECT_EQ(capture.count("differ"), 1u) << warnings;

    log_queue.queueForLog(early);
    EXPECT_EQ(capture.count("differ"), 1u) << capture.captured();
}

/// Wiring tests touch the process-wide queues and set the shared context's config, so each runs in a
/// fresh re-executed child ("threadsafe" style) that ends with `std::_Exit`.

TEST(CASLogEarlyQueueExitTest, MountRowQueuedBeforeLogs)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        auto context = makeTestContext();
        setServerConfig(context, "<cas_log><flush_interval_milliseconds>100</flush_interval_milliseconds></cas_log>");
        auto storage = openStorage(context, /*gc_enabled=*/false);

        checks.expect(storage->poolForTest()->hasEventSink(), "the sink is installed before the system logs exist");
        size_t claims = 0;
        for (const auto & row : drain(DB::ContentAddressedLog::logQueue()))
            if (row.event_type == "mount_claim" && row.outcome == "mint" && row.reason == "fresh mount slot minted")
                ++claims;
        checks.expect(claims == 1, "one `mount_claim` `mint` row of the claim is queued, got " + std::to_string(claims));
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, UnwindAfterStartupBeforePublication)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        auto context = makeTestContext();
        setServerConfig(context, "<cas_log/>");
        DB::SystemLogSettings settings;
        settings.queue_settings = smallQueueSettings();
        settings.queue_settings.flush_interval_milliseconds = 7500;
        settings.engine = "ENGINE = MergeTree ORDER BY (event_date, event_time)";
        auto & log_queue = DB::ContentAddressedLog::logQueue();
        {
            auto log = std::make_shared<DB::ContentAddressedLog>(context, settings);
            log->startup();
            checks.expect(log_queue.state() == LogQueue::State::Consuming, "a started log consumes");
            /// Destroyed without `shutdown`, as when `SystemLogs` unwinds after its startup loop.
        }
        checks.expect(log_queue.state() == LogQueue::State::Closed, "the destroyed log closes the queue");
        checks.expect(!log_queue.gate(context), "the gate is false after the log is gone");
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, SerialOverflowThroughTheRealGate)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        DB::Cas::tests::ScopedLogCapture capture("CasSystemLogQueue", "warning");
        auto context = makeTestContext();
        setServerConfig(context, "<cas_log><flush_interval_milliseconds>100</flush_interval_milliseconds></cas_log>");
        auto storage = openStorage(context, /*gc_enabled=*/false);
        auto pool = storage->poolForTest();

        for (size_t i = 0; i < 300; ++i)
            EventEmitter{*pool}.emit([](CasEvent & event)
            {
                event.type = CasEventType::MountClaim;
                event.outcome = "mint";
                event.reason = "test event";
            });

        const auto rows = drain(DB::ContentAddressedLog::logQueue());
        checks.expect(rows.size() == early_cap, "the cap holds the queue at 256 rows, got " + std::to_string(rows.size()));
        checks.expect(!pool->hasEventSink(), "the gate is false once the cap is spent");
        checks.expect(capture.count("reached the limit") == 1, "one saturation warning, got:\n" + capture.captured());
        checks.expect(counterValue(ProfileEvents::CASLogRowsDroppedLogNotReady) > 0, "the lost early rows are counted");
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, InvalidSectionStillMounts)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        DB::Cas::tests::ScopedLogCapture capture("CasSystemLogQueue", "error");
        auto context = makeTestContext();
        setServerConfig(context, "<cas_log><max_size_rows>0</max_size_rows></cas_log>");
        auto storage = openStorage(context, /*gc_enabled=*/false);

        checks.expect(storage->poolForTest() != nullptr, "the disk mounts");
        checks.expect(!storage->poolForTest()->hasEventSink(), "no sink without a valid early queue");
        checks.expect(DB::ContentAddressedLog::logQueue().queue() == nullptr, "no early queue");
        const auto errors = capture.prioritiesOf("cas_log");
        checks.expect(errors.size() == 1 && errors.front() == Poco::Message::PRIO_ERROR,
            "one error naming the section, got:\n" + capture.captured());
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, GcRoundQueuedBeforeLogs)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        auto context = makeTestContext();
        setServerConfig(context, "<cas_gc_log><flush_interval_milliseconds>100</flush_interval_milliseconds></cas_gc_log>");
        auto storage = openStorage(context, /*gc_enabled=*/true, /*startup=*/false);
        std::atomic<size_t> hook_rows{0};
        storage->setGcRoundRowHookForTest([&](const GcRoundLogRecord &)
        {
            hook_rows.fetch_add(1);
        });
        storage->startup();

        storage->runOneGcRoundForTest();

        size_t starts = 0;
        size_t phases = 0;
        size_t finishes = 0;
        const auto rows = drain(DB::ContentAddressedGarbageCollectionLog::logQueue());
        for (const auto & row : rows)
        {
            starts += row.event_type == DB::ContentAddressedGarbageCollectionLogElement::START;
            phases += row.event_type == DB::ContentAddressedGarbageCollectionLogElement::PHASE;
            finishes += row.event_type == DB::ContentAddressedGarbageCollectionLogElement::FINISH;
        }
        checks.expect(starts == 1 && phases >= 1 && finishes == 1,
            "start, phase and finish rows are queued, got " + std::to_string(starts) + "/" + std::to_string(phases) + "/"
                + std::to_string(finishes));
        checks.expect(hook_rows.load() == rows.size(),
            "the test hook saw every queued row: " + std::to_string(hook_rows.load()) + " vs " + std::to_string(rows.size()));
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, GateAcrossPublicationStaysOpen)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        auto context = makeTestContext();
        setServerConfig(context, "");
        LogQueue log_queue("cas_log", ProfileEvents::CASLogRowsDroppedLogNotReady);
        log_queue.queueForLog(smallQueueSettings());
        bool published = false;
        /// The log starts and the system logs are published between the producer's reads.
        log_queue.setEarlyPathHookForTest([&]
        {
            if (!std::exchange(published, true))
            {
                log_queue.markConsuming();
                context->initializeSystemLogs();
            }
        });

        checks.expect(log_queue.gate(context), "the gate stays open for a log that started meanwhile");
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, AdmitAfterPublicationWithoutTheLogIsRefusedWithoutCounting)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        auto context = makeTestContext();
        setServerConfig(context, "");
        GcLogQueue log_queue("cas_gc_log", ProfileEvents::CASGcLogRowsDroppedLogNotReady);
        log_queue.queueForLog(smallQueueSettings());
        context->initializeSystemLogs();
        const auto before = counterValue(ProfileEvents::CASGcLogRowsDroppedLogNotReady);

        size_t admitted = 0;
        for (size_t i = 0; i < early_cap + 1; ++i)
            admitted += log_queue.admit(context);

        checks.expect(admitted == 0, "no row is kept for a log that will never start, got " + std::to_string(admitted));
        checks.expect(counterValue(ProfileEvents::CASGcLogRowsDroppedLogNotReady) == before, "nothing is counted");
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, OversizedReserveIsRejectedAndReadOnce)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        DB::Cas::tests::ScopedLogCapture capture("CasSystemLogQueue", "error");
        auto context = makeTestContext();
        setServerConfig(context,
            "<cas_log><max_size_rows>1000000000000000000</max_size_rows>"
            "<reserved_size_rows>1000000000000000000</reserved_size_rows></cas_log>");
        auto storage = openStorage(context, /*gc_enabled=*/false);
        checks.expect(storage->poolForTest() != nullptr, "the disk mounts");

        /// A later call must not read the config again, even once it is valid.
        setServerConfig(context, "<cas_log><flush_interval_milliseconds>100</flush_interval_milliseconds></cas_log>");
        DB::ContentAddressedLog::logQueue().initEarlyOnce(*context);

        checks.expect(DB::ContentAddressedLog::logQueue().queue() == nullptr, "no early queue");
        checks.expect(capture.prioritiesOf("Cannot read section `cas_log`").size() == 1, "one error, got:\n" + capture.captured());
        checks.expect(capture.count("reserved_size_rows") == 1, "the error names the key, got:\n" + capture.captured());
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, FailedReadThenStartedLogDelivers)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        auto context = makeTestContext();
        setServerConfig(context, "<cas_log><max_size_rows>0</max_size_rows></cas_log>");
        auto storage = openStorage(context, /*gc_enabled=*/false);
        auto pool = storage->poolForTest();
        checks.expect(!pool->hasEventSink(), "no sink after the failed read");

        DB::SystemLogSettings settings;
        settings.queue_settings = smallQueueSettings();
        /// The flush thread must not take the row before the test counts it.
        settings.queue_settings.flush_interval_milliseconds = 3600 * 1000;
        settings.engine = "ENGINE = MergeTree ORDER BY (event_date, event_time)";
        auto log = std::make_shared<DB::ContentAddressedLog>(context, settings);
        log->startup();
        const auto queue = DB::ContentAddressedLog::logQueue().queue();
        checks.expect(queue != nullptr, "the log installed its queue");
        checks.expect(pool->hasEventSink(), "the sink is on once the log consumes");
        const auto before = queue ? queue->getLastLogIndex() : 0;
        EventEmitter{*pool}.emit([](CasEvent & event)
        {
            event.type = CasEventType::MountClaim;
            event.outcome = "mint";
            event.reason = "test event";
        });
        checks.expect(queue && queue->getLastLogIndex() == before + 1, "the row reached the log's queue");
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, GcSectionAddedAfterPublicationQueuesNothing)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        auto context = makeTestContext();
        setServerConfig(context, "");
        context->initializeSystemLogs();
        /// A reload adds the section and the first GC disk after the system logs are published.
        setServerConfig(context, "<cas_gc_log><flush_interval_milliseconds>100</flush_interval_milliseconds></cas_gc_log>");
        const auto before = counterValue(ProfileEvents::CASGcLogRowsDroppedLogNotReady);
        auto storage = openStorage(context, /*gc_enabled=*/true);
        storage->runOneGcRoundForTest();

        checks.expect(DB::ContentAddressedGarbageCollectionLog::logQueue().queue() == nullptr, "no queue without a consumer");
        checks.expect(counterValue(ProfileEvents::CASGcLogRowsDroppedLogNotReady) == before, "nothing is counted");
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, GcSectionRemovedBeforePublicationCountsNothing)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        auto context = makeTestContext();
        setServerConfig(context, "<cas_gc_log><flush_interval_milliseconds>100</flush_interval_milliseconds></cas_gc_log>");
        auto storage = openStorage(context, /*gc_enabled=*/true);
        auto & log_queue = DB::ContentAddressedGarbageCollectionLog::logQueue();
        const auto queue = log_queue.queue();
        checks.expect(queue != nullptr, "the early queue exists");
        /// A reload removes the section before the system logs are published.
        setServerConfig(context, "");
        context->initializeSystemLogs();
        const auto before_rows = queue ? queue->getLastLogIndex() : 0;
        const auto before = counterValue(ProfileEvents::CASGcLogRowsDroppedLogNotReady);

        storage->runOneGcRoundForTest();

        checks.expect(!queue || queue->getLastLogIndex() == before_rows, "no row goes to a queue nobody drains");
        checks.expect(counterValue(ProfileEvents::CASGcLogRowsDroppedLogNotReady) == before, "nothing is counted");
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, MountAfterTheLogQueueAllocatesNoSecondReserve)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        DB::Cas::tests::ScopedLogCapture capture("CasSystemLogQueue", "error");
        auto context = makeTestContext();
        LogQueue log_queue("cas_log", ProfileEvents::CASLogRowsDroppedLogNotReady);
        const auto first = log_queue.queueForLog(smallQueueSettings());

        /// A reserve this large cannot be allocated, so reading it into a second queue would fail loudly.
        setServerConfig(context,
            "<cas_log><max_size_rows>1099511627776</max_size_rows>"
            "<reserved_size_rows>1099511627776</reserved_size_rows></cas_log>");
        log_queue.initEarlyOnce(*context);

        checks.expect(log_queue.queue() == first, "the queue of the log stays");
        checks.expect(capture.captured().empty(), "no error, got:\n" + capture.captured());
    }), ::testing::ExitedWithCode(0), "");
}
