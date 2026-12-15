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
#include <Poco/Logger.h>
#include <Poco/Util/XMLConfiguration.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <unistd.h>

using namespace DB::Cas;

namespace DB::ContentAddressedSetting
{
extern const ContentAddressedSettingsBool gc_enabled;
extern const ContentAddressedSettingsUInt64 gc_interval_sec;
}

namespace ProfileEvents
{
extern const Event CASLogEarlyLimitReached;
extern const Event CASGCLogEarlyLimitReached;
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

enum class LogEnd : uint8_t
{
    /// Destroyed without `shutdown`, as when `SystemLogs` unwinds after its startup loop.
    Destructor,
    Shutdown,
};

/// Runs one real log object through `startup` and one end of its life, checking its process-wide queue.
/// The queue never leaves `Closed`, so each call needs its own exit-test child.
template <typename Log>
void checkLogLifecycle(ChildChecks & checks, const std::string & section, LogEnd end)
{
    auto context = makeTestContext();
    setServerConfig(context, "<" + section + "/>");
    DB::SystemLogSettings settings;
    settings.queue_settings = smallQueueSettings();
    settings.queue_settings.table = section;
    /// Long enough that the flush thread does no work during the test.
    settings.queue_settings.flush_interval_milliseconds = 7500;
    settings.engine = "ENGINE = MergeTree ORDER BY (event_date, event_time)";
    auto & log_queue = Log::logQueue();
    using State = typename std::remove_reference_t<decltype(log_queue)>::State;
    log_queue.initEarlyOnce(*context);
    const auto early_queue = log_queue.queue();
    checks.expect(early_queue != nullptr, "the section installs the early queue");
    checks.expect(log_queue.admit(), "the early queue admits a row");
    if (early_queue)
        early_queue->add([](auto &) {});
    const auto early_index = early_queue ? early_queue->getLastLogIndex() : 0;
    checks.expect(early_index > 0, "the early row moved the queue index");
    /// Taken here so that the log's final flush has nothing to write; the index survives the pop.
    checks.expect(drain(log_queue).size() == 1, "the early row is in the queue");
    {
        auto log = std::make_shared<Log>(context, settings);
        checks.expect(log->getLastLogIndex() == early_index, "the log shares the early queue and sees the early row");
        checks.expect(log_queue.queue() == early_queue, "the log did not replace the early queue");
        checks.expect(log_queue.state() == State::Early, "a log that has not started does not consume");
        log->startup();
        checks.expect(log_queue.state() == State::Consuming, "a started log consumes");
        if (end == LogEnd::Shutdown)
        {
            log->shutdown();
            checks.expect(log_queue.state() == State::Closed, "`shutdown` closes the queue");
        }
    }
    checks.expect(log_queue.state() == State::Closed, "the queue is closed once the log is gone");
    checks.expect(!log_queue.gate(), "the gate is false once the queue is closed");
    checks.expect(!log_queue.admit(), "no row is admitted once the queue is closed");
}

}

/// State tests use their own instance, never the process-wide statics.

TEST(CASLogEarlyQueue, MissingQueueRefusesWithoutCounting)
{
    GcLogQueue log_queue("cas_gc_log", ProfileEvents::CASGCLogEarlyLimitReached);
    const auto before = counterValue(ProfileEvents::CASGCLogEarlyLimitReached);

    EXPECT_FALSE(log_queue.admit());
    EXPECT_EQ(log_queue.queue(), nullptr);
    EXPECT_FALSE(log_queue.gate());
    EXPECT_EQ(counterValue(ProfileEvents::CASGCLogEarlyLimitReached) - before, 0u);

    /// The refusals reserved nothing: every slot is still free once the queue exists.
    const auto queue = log_queue.queueForLog(smallQueueSettings());
    for (size_t i = 0; i < early_cap; ++i)
        ASSERT_TRUE(log_queue.admit()) << i;
}

TEST(CASLogEarlyQueue, ConcurrentAdmitsTakeExactlyTheCap)
{
    GcLogQueue log_queue("cas_gc_log", ProfileEvents::CASGCLogEarlyLimitReached);
    const auto queue = log_queue.queueForLog(smallQueueSettings());
    const auto before = counterValue(ProfileEvents::CASGCLogEarlyLimitReached);

    constexpr size_t threads = 16;
    constexpr size_t calls_per_thread = 32;
    std::atomic<size_t> admitted{0};
    std::vector<std::thread> workers;
    for (size_t t = 0; t < threads; ++t)
        workers.emplace_back([&]
        {
            for (size_t i = 0; i < calls_per_thread; ++i)
                if (log_queue.admit())
                    admitted.fetch_add(1);
        });
    for (auto & worker : workers)
        worker.join();

    EXPECT_EQ(admitted.load(), early_cap);
    /// Every refusal past the cap reports the same fact, so the event moves once.
    EXPECT_EQ(counterValue(ProfileEvents::CASGCLogEarlyLimitReached) - before, 1u);
    EXPECT_EQ(log_queue.state(), GcLogQueue::State::Early);
}

TEST(CASLogEarlyQueue, NeverStartedLogKeepsTheCap)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogEarlyLimitReached);
    /// A log constructed on the queue but never started.
    const auto first = log_queue.queueForLog(smallQueueSettings());
    log_queue.queueForLog(smallQueueSettings());
    for (size_t i = 0; i < early_cap; ++i)
        ASSERT_TRUE(log_queue.admit()) << i;
    const auto before = counterValue(ProfileEvents::CASLogEarlyLimitReached);

    EXPECT_FALSE(log_queue.admit());
    EXPECT_EQ(counterValue(ProfileEvents::CASLogEarlyLimitReached) - before, 1u);
    EXPECT_EQ(log_queue.queue(), first);
}

TEST(CASLogEarlyQueue, GateCountsItsFirstRefusalAtTheLimitOnce)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogEarlyLimitReached);
    const auto queue = log_queue.queueForLog(smallQueueSettings());
    for (size_t i = 0; i < early_cap; ++i)
        ASSERT_TRUE(log_queue.admit()) << i;
    const auto before = counterValue(ProfileEvents::CASLogEarlyLimitReached);

    for (size_t i = 0; i < 3; ++i)
        EXPECT_FALSE(log_queue.gate());
    EXPECT_FALSE(log_queue.admit());

    EXPECT_EQ(counterValue(ProfileEvents::CASLogEarlyLimitReached) - before, 1u);
}

/// A producer that read `Early` is paused while the log starts, or closes, before it reserves a slot.
TEST(CASLogEarlyQueue, AdmitAcrossAStartTakesNoEarlySlot)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogEarlyLimitReached);
    const auto queue = log_queue.queueForLog(smallQueueSettings());
    for (size_t i = 0; i + 1 < early_cap; ++i)
        ASSERT_TRUE(log_queue.admit()) << i;
    DB::Cas::tests::ScopedLogCapture capture("CasSystemLogQueue", "warning");
    bool started = false;
    log_queue.setEarlyPathHookForTest([&]
    {
        if (!std::exchange(started, true))
            log_queue.markConsuming();
    });

    EXPECT_TRUE(log_queue.admit());
    EXPECT_TRUE(started) << "the log started between the read of the state and the reservation";
    EXPECT_EQ(log_queue.state(), LogQueue::State::Consuming);
    EXPECT_EQ(capture.count("reached the limit"), 0u) << capture.captured();
}

TEST(CASLogEarlyQueue, AdmitAcrossACloseIsRefusedWithoutCounting)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogEarlyLimitReached);
    const auto queue = log_queue.queueForLog(smallQueueSettings());
    for (size_t i = 0; i + 1 < early_cap; ++i)
        ASSERT_TRUE(log_queue.admit()) << i;
    DB::Cas::tests::ScopedLogCapture capture("CasSystemLogQueue", "warning");
    log_queue.setEarlyPathHookForTest([&]
    {
        log_queue.markClosed();
    });
    const auto before = counterValue(ProfileEvents::CASLogEarlyLimitReached);

    EXPECT_FALSE(log_queue.admit());
    EXPECT_EQ(capture.count("reached the limit"), 0u) << capture.captured();
    EXPECT_EQ(counterValue(ProfileEvents::CASLogEarlyLimitReached) - before, 0u);
}

TEST(CASLogEarlyQueue, ConsumingLiftsTheCap)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogEarlyLimitReached);
    const auto queue = log_queue.queueForLog(smallQueueSettings());
    for (size_t i = 0; i < early_cap; ++i)
        ASSERT_TRUE(log_queue.admit()) << i;
    const auto before = counterValue(ProfileEvents::CASLogEarlyLimitReached);

    log_queue.markConsuming();

    EXPECT_EQ(log_queue.state(), LogQueue::State::Consuming);
    EXPECT_TRUE(log_queue.gate());
    for (size_t i = 0; i < early_cap; ++i)
        ASSERT_TRUE(log_queue.admit()) << i;
    EXPECT_EQ(counterValue(ProfileEvents::CASLogEarlyLimitReached) - before, 0u);
}

TEST(CASLogEarlyQueue, ClosedRefusesWithoutCountingAndStaysClosed)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogEarlyLimitReached);
    const auto queue = log_queue.queueForLog(smallQueueSettings());
    log_queue.markConsuming();
    const auto before = counterValue(ProfileEvents::CASLogEarlyLimitReached);

    log_queue.markClosed();
    log_queue.markClosed();
    log_queue.markConsuming();

    EXPECT_EQ(log_queue.state(), LogQueue::State::Closed);
    EXPECT_FALSE(log_queue.gate());
    EXPECT_FALSE(log_queue.admit());
    EXPECT_EQ(counterValue(ProfileEvents::CASLogEarlyLimitReached) - before, 0u);
}

TEST(CASLogEarlyQueue, EarlyGateOpensWithAQueueAndCapacity)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogEarlyLimitReached);
    ASSERT_FALSE(log_queue.gate());

    const auto queue = log_queue.queueForLog(smallQueueSettings());

    EXPECT_TRUE(log_queue.gate());
}

TEST(CASLogEarlyQueue, QueueForLogNamesDifferingKeysAndKeepsTheQueue)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogEarlyLimitReached);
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

TEST(CASLogEarlyQueue, QueueForLogNamesEachDifferingKey)
{
    using Change = std::function<void(DB::SystemLogQueueSettings &)>;
    const std::vector<std::pair<std::string, Change>> changes = {
        {"database", [](auto & settings) { settings.database = "other"; }},
        {"table", [](auto & settings) { settings.table = "other"; }},
        {"flush_interval_milliseconds", [](auto & settings) { settings.flush_interval_milliseconds += 1; }},
        {"max_size_rows", [](auto & settings) { settings.max_size_rows += 1; }},
        {"reserved_size_rows", [](auto & settings) { settings.reserved_size_rows += 1; }},
        {"buffer_size_rows_flush_threshold", [](auto & settings) { settings.buffer_size_rows_flush_threshold += 1; }},
        {"flush_on_crash", [](auto & settings) { settings.notify_flush_on_crash = !settings.notify_flush_on_crash; }},
        {"turn_off_logger", [](auto & settings) { settings.turn_off_logger = !settings.turn_off_logger; }},
    };
    for (const auto & [key, change] : changes)
    {
        LogQueue log_queue("cas_log", ProfileEvents::CASLogEarlyLimitReached);
        DB::Cas::tests::ScopedLogCapture capture("CasSystemLogQueue", "warning");
        const auto first = log_queue.queueForLog(smallQueueSettings());
        auto later = smallQueueSettings();
        change(later);
        log_queue.queueForLog(later);

        EXPECT_EQ(capture.count("differ"), 1u) << key << ": " << capture.captured();
        EXPECT_EQ(capture.count(key), 1u) << key << ": " << capture.captured();
    }
}

TEST(CASLogEarlyQueue, TheLogAloneOwnsTheQueueItTook)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogEarlyLimitReached);
    auto taken = log_queue.queueForLog(smallQueueSettings());
    const std::weak_ptr<LogQueue::Queue> watch = taken;
    ASSERT_EQ(log_queue.queue(), taken);

    taken.reset();

    EXPECT_TRUE(watch.expired()) << "the holder still owns the queue of a destroyed log";
    EXPECT_EQ(log_queue.queue(), nullptr);
}

TEST(CASLogEarlyQueue, ALaterLogGetsALiveQueue)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogEarlyLimitReached);
    log_queue.queueForLog(smallQueueSettings());

    const auto second = log_queue.queueForLog(smallQueueSettings());

    ASSERT_NE(second, nullptr);
    EXPECT_EQ(log_queue.queue(), second);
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
        checkLogLifecycle<DB::ContentAddressedLog>(checks, "cas_log", LogEnd::Destructor);
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, ShutdownClosesTheQueue)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        checkLogLifecycle<DB::ContentAddressedLog>(checks, "cas_log", LogEnd::Shutdown);
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, GcLogUnwindAfterStartupBeforePublication)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        checkLogLifecycle<DB::ContentAddressedGarbageCollectionLog>(checks, "cas_gc_log", LogEnd::Destructor);
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, GcLogShutdownClosesTheQueue)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        checkLogLifecycle<DB::ContentAddressedGarbageCollectionLog>(checks, "cas_gc_log", LogEnd::Shutdown);
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, SerialOverflowThroughTheRealGate)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        DB::Cas::tests::ScopedLogCapture capture("CasSystemLogQueue", "warning");
        const auto before = counterValue(ProfileEvents::CASLogEarlyLimitReached);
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

        /// Read before any probe: the gate itself can report the limit.
        const auto reported = counterValue(ProfileEvents::CASLogEarlyLimitReached) - before;
        const auto rows = drain(DB::ContentAddressedLog::logQueue());
        checks.expect(rows.size() == early_cap, "the cap holds the queue at 256 rows, got " + std::to_string(rows.size()));
        checks.expect(!pool->hasEventSink(), "the gate is false once the cap is spent");
        checks.expect(capture.count("reached the limit") == 1, "one saturation warning, got:\n" + capture.captured());
        checks.expect(reported == 1, "the limit is reported once, got " + std::to_string(reported));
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
        /// Declared before the storage, so it outlives any round the storage still runs.
        std::atomic<size_t> hook_rows{0};
        /// With `gc_enabled` false no scheduler thread exists; the manual round creates its scheduler on demand.
        auto storage = openStorage(context, /*gc_enabled=*/false, /*startup=*/false);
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
        const auto before = counterValue(ProfileEvents::CASGCLogEarlyLimitReached);
        auto storage = openStorage(context, /*gc_enabled=*/true);
        storage->runOneGcRoundForTest();

        checks.expect(DB::ContentAddressedGarbageCollectionLog::logQueue().queue() == nullptr, "no queue without a consumer");
        checks.expect(counterValue(ProfileEvents::CASGCLogEarlyLimitReached) == before, "nothing is counted");
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, MountAfterTheLogQueueAllocatesNoSecondReserve)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        DB::Cas::tests::ScopedLogCapture capture("CasSystemLogQueue", "error");
        auto context = makeTestContext();
        LogQueue log_queue("cas_log", ProfileEvents::CASLogEarlyLimitReached);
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

TEST(CASLogEarlyQueueExitTest, FirstUseOnAResetContextInstallsNothing)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        auto context = makeTestContext();
        setServerConfig(context, "<cas_log/><cas_gc_log/>");
        context->resetSharedContext();

        DB::ContentAddressedLog::logQueue().initEarlyOnce(*context);
        DB::ContentAddressedGarbageCollectionLog::logQueue().initEarlyOnce(*context);

        checks.expect(DB::ContentAddressedLog::logQueue().queue() == nullptr, "no `cas_log` queue without a config");
        checks.expect(DB::ContentAddressedGarbageCollectionLog::logQueue().queue() == nullptr, "no `cas_gc_log` queue without a config");
    }), ::testing::ExitedWithCode(0), "");
}

namespace
{

/// The section is present at the first use and absent when the system logs are published, so the log never
/// starts. The early queue keeps admitting up to its limit, and the limit is reported once.
template <typename Log>
void checkPublishedWithoutTheLog(
    ChildChecks & checks, const std::string & section, ProfileEvents::Event event, const std::function<bool(const DB::ContextPtr &)> & log_exists)
{
    auto context = makeTestContext();
    setServerConfig(context, "<" + section + "><flush_interval_milliseconds>100</flush_interval_milliseconds></" + section + ">");
    auto & log_queue = Log::logQueue();
    log_queue.initEarlyOnce(*context);
    const auto early_queue = log_queue.queue();
    checks.expect(early_queue != nullptr, "the section installs the early queue");

    setServerConfig(context, "");
    context->initializeSystemLogs();
    checks.expect(!log_exists(context), "the published set has no such log");

    const auto before = counterValue(event);
    size_t admitted = 0;
    for (size_t i = 0; i + 1 < early_cap; ++i)
        admitted += log_queue.admit();
    checks.expect(admitted + 1 == early_cap, "admission continues after publication, got " + std::to_string(admitted));
    checks.expect(counterValue(event) == before, "the event is 0 below the limit");
    checks.expect(log_queue.queue() == early_queue, "the same queue keeps admitting");

    checks.expect(log_queue.admit(), "the last slot is admitted");
    checks.expect(counterValue(event) == before, "the event is 0 until the limit refuses a row");
    checks.expect(!log_queue.admit(), "the next row is refused");
    checks.expect(counterValue(event) - before == 1, "the first refusal sets the event");
    checks.expect(!log_queue.admit(), "later rows are refused");
    checks.expect(counterValue(event) - before == 1, "later refusals do not add to the event");
}

}

TEST(CASLogEarlyQueueExitTest, CasLogPublishedWithoutTheLogKeepsAdmittingToTheLimit)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        checkPublishedWithoutTheLog<DB::ContentAddressedLog>(
            checks, "cas_log", ProfileEvents::CASLogEarlyLimitReached,
            [](const DB::ContextPtr & context) { return context->getContentAddressedLog() != nullptr; });
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, CasGcLogPublishedWithoutTheLogKeepsAdmittingToTheLimit)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        checkPublishedWithoutTheLog<DB::ContentAddressedGarbageCollectionLog>(
            checks, "cas_gc_log", ProfileEvents::CASGCLogEarlyLimitReached,
            [](const DB::ContextPtr & context) { return context->getContentAddressedGarbageCollectionLog() != nullptr; });
    }), ::testing::ExitedWithCode(0), "");
}

namespace
{

std::string queueLoggerName(const std::string & section)
{
    return "SystemLogQueue (system." + section + ")";
}

enum class LogFate : uint8_t
{
    /// Constructed and destroyed in `Early`, as when `SystemLogs` throws before its startup loop.
    NeverStarted,
    DestroyedAfterStartup,
    ShutDown,
};

/// An early row reaches the log, and once the log is gone nothing keeps its queue or the queue's logger.
template <typename Log>
void checkQueueDiesWithTheLog(ChildChecks & checks, const std::string & section, LogFate fate)
{
    auto context = makeTestContext();
    setServerConfig(context, "<" + section + "/>");
    DB::SystemLogSettings settings;
    settings.queue_settings = smallQueueSettings();
    settings.queue_settings.table = section;
    settings.queue_settings.flush_interval_milliseconds = 7500;
    settings.engine = "ENGINE = MergeTree ORDER BY (event_date, event_time)";
    auto & log_queue = Log::logQueue();
    log_queue.initEarlyOnce(*context);

    size_t early_index = 0;
    {
        const auto early_queue = log_queue.queue();
        checks.expect(early_queue != nullptr, "the section installs the early queue");
        if (!early_queue)
            return;
        checks.expect(log_queue.admit(), "the early queue admits a row");
        early_queue->add([](auto &) {});
        early_index = early_queue->getLastLogIndex();
    }
    checks.expect(Poco::Logger::has(queueLoggerName(section)) != nullptr, "the early queue owns its logger");
    /// Taken here so that the log's final flush has nothing to write; the index survives the pop.
    checks.expect(drain(log_queue).size() == 1, "the early row is in the queue");

    std::weak_ptr<typename std::remove_reference_t<decltype(log_queue)>::Queue> watch;
    {
        auto log = std::make_shared<Log>(context, settings);
        checks.expect(log->getLastLogIndex() == early_index, "the log took the early queue with its row");
        watch = log_queue.queue();
        checks.expect(!watch.expired(), "the queue is reachable while the log lives");
        if (fate != LogFate::NeverStarted)
            log->startup();
        if (fate == LogFate::ShutDown)
            log->shutdown();
    }

    checks.expect(watch.expired(), "the queue died with the log");
    checks.expect(log_queue.queue() == nullptr, "the holder has no queue once the log is gone");
    checks.expect(Poco::Logger::has(queueLoggerName(section)) == nullptr, "no logger of the queue outlives the log");
}

}

TEST(CASLogEarlyQueueExitTest, QueueDiesWithANeverStartedLog)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        checkQueueDiesWithTheLog<DB::ContentAddressedLog>(checks, "cas_log", LogFate::NeverStarted);
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, QueueDiesWithALogDestroyedAfterStartup)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        checkQueueDiesWithTheLog<DB::ContentAddressedLog>(checks, "cas_log", LogFate::DestroyedAfterStartup);
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, QueueDiesWithAShutDownLog)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        checkQueueDiesWithTheLog<DB::ContentAddressedLog>(checks, "cas_log", LogFate::ShutDown);
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, GcQueueDiesWithANeverStartedLog)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        checkQueueDiesWithTheLog<DB::ContentAddressedGarbageCollectionLog>(checks, "cas_gc_log", LogFate::NeverStarted);
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, GcQueueDiesWithAShutDownLog)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        checkQueueDiesWithTheLog<DB::ContentAddressedGarbageCollectionLog>(checks, "cas_gc_log", LogFate::ShutDown);
    }), ::testing::ExitedWithCode(0), "");
}

/// A log destroyed in `Early` leaves the producers admitted, so `deliver` reaches the missing queue.
TEST(CASLogEarlyQueueExitTest, EventAfterTheLogIsGoneIsDropped)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        auto context = makeTestContext();
        setServerConfig(context, "<cas_log/>");
        auto storage = openStorage(context, /*gc_enabled=*/false);
        auto pool = storage->poolForTest();
        drain(DB::ContentAddressedLog::logQueue());
        {
            DB::SystemLogSettings settings;
            settings.queue_settings = smallQueueSettings();
            settings.engine = "ENGINE = MergeTree ORDER BY (event_date, event_time)";
            DB::ContentAddressedLog log(context, settings);
        }
        checks.expect(pool->hasEventSink(), "the gate still lets the producer through");

        EventEmitter{*pool}.emit([](CasEvent & event)
        {
            event.type = CasEventType::MountClaim;
            event.outcome = "mint";
            event.reason = "test event";
        });

        checks.expect(DB::ContentAddressedLog::logQueue().queue() == nullptr, "the producer recreated no queue");
        checks.expect(Poco::Logger::has(queueLoggerName("cas_log")) == nullptr, "no logger of the queue is left");
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, GcRoundAfterTheLogIsGoneIsDropped)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        auto context = makeTestContext();
        setServerConfig(context, "<cas_gc_log/>");
        std::atomic<size_t> hook_rows{0};
        auto storage = openStorage(context, /*gc_enabled=*/false, /*startup=*/false);
        storage->setGcRoundRowHookForTest([&](const GcRoundLogRecord &)
        {
            hook_rows.fetch_add(1);
        });
        storage->startup();
        /// The first round installs the early queue; its rows are taken so that the log has none to flush.
        storage->runOneGcRoundForTest();
        drain(DB::ContentAddressedGarbageCollectionLog::logQueue());
        {
            DB::SystemLogSettings settings;
            settings.queue_settings = smallQueueSettings();
            settings.queue_settings.table = "cas_gc_log";
            settings.engine = "ENGINE = MergeTree ORDER BY (event_date, event_time)";
            DB::ContentAddressedGarbageCollectionLog log(context, settings);
        }
        const auto rows_before = hook_rows.load();

        storage->runOneGcRoundForTest();

        checks.expect(hook_rows.load() > rows_before, "the round reached the producer");
        checks.expect(DB::ContentAddressedGarbageCollectionLog::logQueue().queue() == nullptr, "the producer recreated no queue");
        checks.expect(Poco::Logger::has(queueLoggerName("cas_gc_log")) == nullptr, "no logger of the queue is left");
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, MountAfterTheLogIsGoneInstallsNothing)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        auto context = makeTestContext();
        LogQueue log_queue("cas_log", ProfileEvents::CASLogEarlyLimitReached);
        log_queue.queueForLog(smallQueueSettings());

        /// After shutdown the shared context has no system logs, so only the holder can refuse this.
        setServerConfig(context, "<cas_log/>");
        log_queue.initEarlyOnce(*context);

        checks.expect(log_queue.queue() == nullptr, "no queue is installed after a log took one");
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, ReleaseDropsAnUntakenQueueAndItsLogger)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        auto context = makeTestContext();
        setServerConfig(context, "<cas_log/>");
        LogQueue log_queue("cas_log", ProfileEvents::CASLogEarlyLimitReached);
        log_queue.initEarlyOnce(*context);
        const std::weak_ptr<LogQueue::Queue> watch = log_queue.queue();
        checks.expect(!watch.expired(), "the section installs the early queue");
        checks.expect(Poco::Logger::has(queueLoggerName("cas_log")) != nullptr, "the early queue owns its logger");

        log_queue.releaseUntakenQueue();

        checks.expect(watch.expired(), "the release drops the queue");
        checks.expect(Poco::Logger::has(queueLoggerName("cas_log")) == nullptr, "and its logger");
        checks.expect(!log_queue.gate() && !log_queue.admit(), "no row is built or admitted after the release");

        /// A release before the first mount is final too.
        LogQueue released_first("cas_log", ProfileEvents::CASLogEarlyLimitReached);
        released_first.releaseUntakenQueue();
        released_first.initEarlyOnce(*context);
        checks.expect(released_first.queue() == nullptr, "no queue is installed after the release");
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, ReleaseAtExitDropsAnUntakenQueueWhenItsScopeEnds)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        auto context = makeTestContext();
        setServerConfig(context, "<cas_log/>");
        LogQueue log_queue("cas_log", ProfileEvents::CASLogEarlyLimitReached);
        log_queue.initEarlyOnce(*context);
        const std::weak_ptr<LogQueue::Queue> watch = log_queue.queue();
        {
            const LogQueue::ReleaseAtExit release_at_exit(log_queue);
            checks.expect(!watch.expired(), "the queue lives until the guard is destroyed");
        }
        checks.expect(watch.expired(), "destroying the guard drops the untaken queue");
    }), ::testing::ExitedWithCode(0), "");
}

/// A log took the queue; the release at exit leaves it to the log.
TEST(CASLogEarlyQueue, ReleaseKeepsATakenQueue)
{
    LogQueue log_queue("cas_log", ProfileEvents::CASLogEarlyLimitReached);
    const auto taken = log_queue.queueForLog(smallQueueSettings());
    log_queue.markConsuming();

    log_queue.releaseUntakenQueue();

    EXPECT_EQ(log_queue.queue(), taken);
    EXPECT_TRUE(log_queue.admit());
}
