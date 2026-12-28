#include <gtest/gtest.h>

#include <Common/tests/gtest_global_context.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/tests/cas_test_helpers.h>
#include <Interpreters/Context.h>
#include <Interpreters/ContentAddressedGarbageCollectionLog.h>
#include <Interpreters/ContentAddressedLog.h>

#include <Poco/AutoPtr.h>
#include <Poco/Util/XMLConfiguration.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <sstream>
#include <string>

#include <unistd.h>

/// The queues are process-wide and are never removed once created, so every test runs in an exit-test child.

namespace DB::ContentAddressedSetting
{
extern const ContentAddressedSettingsBool gc_enabled;
extern const ContentAddressedSettingsUInt64 gc_interval_sec;
}

namespace
{

using AppType = DB::Context::ApplicationType;

/// Sets the config and the application type of the shared context; only an exit-test child may call it.
DB::ContextMutablePtr makeContext(AppType type, const std::string & inner)
{
    auto context = DB::Context::createCopy(getContext().context);
    std::istringstream in("<clickhouse>" + inner + "</clickhouse>"); /// STYLE_CHECK_ALLOW_STD_STRING_STREAM
    context->setConfig(Poco::AutoPtr<Poco::Util::XMLConfiguration>(new Poco::Util::XMLConfiguration(in)));
    context->setApplicationType(type);
    return context;
}

/// Settings that construct a log object without starting it, so its table is never created.
DB::SystemLogSettings makeLogSettings(const std::string & table)
{
    DB::SystemLogSettings settings;
    settings.queue_settings.database = "system";
    settings.queue_settings.table = table;
    settings.queue_settings.max_size_rows = 1024;
    settings.queue_settings.reserved_size_rows = 16;
    settings.queue_settings.buffer_size_rows_flush_threshold = 512;
    settings.queue_settings.flush_interval_milliseconds = 1000;
    settings.engine = "ENGINE = MergeTree ORDER BY tuple()";
    return settings;
}

std::shared_ptr<DB::ContentAddressedMetadataStorage> openStorage(const DB::ContextPtr & context, bool gc_enabled = false)
{
    const auto scratch = std::filesystem::temp_directory_path() / ("cas_log_early_queue_scratch_" + std::to_string(::getpid()));
    auto settings = DB::Cas::tests::makeSettingsForTest("test", scratch);
    /// A manual round needs GC enabled, as `SYSTEM CAS GC RUN` does.
    settings[DB::ContentAddressedSetting::gc_enabled] = gc_enabled;
    /// No scheduled round; a round runs only when the test asks for one.
    settings[DB::ContentAddressedSetting::gc_interval_sec] = 3600;
    settings.validate();
    auto storage = std::make_shared<DB::ContentAddressedMetadataStorage>(
        DB::Cas::tests::makeLocalObjectStorageForTest(), "pool", "srv1", "", context, settings);
    storage->startup();
    return storage;
}

/// An exit-test child prints each failed check, because gtest shows only its exit code and stderr.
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

/// The checks run in one child, in this order, because none of them may find a queue made by another.
TEST(CASLogEarlyQueueExitTest, OnlyAServerWithAValidSectionCreatesTheQueue)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        const auto no_queue = []
        {
            return !DB::ContentAddressedLog::tryGetLogQueue() && !DB::ContentAddressedGarbageCollectionLog::tryGetLogQueue();
        };
        const std::string sections = "<cas_log/><cas_gc_log/>";

        {
            const auto context = makeContext(AppType::DISKS, sections);
            DB::ContentAddressedGarbageCollectionLog::createLogQueueEarly(*context);
            const auto storage = openStorage(context);
            checks.expect(no_queue(), "`clickhouse-disks` creates no queue");
            checks.expect(!storage->poolForTest()->hasEventSink(), "the sink is not enabled in `clickhouse-disks`");
        }
        {
            const auto context = makeContext(AppType::SERVER, "");
            DB::ContentAddressedGarbageCollectionLog::createLogQueueEarly(*context);
            const auto storage = openStorage(context);
            checks.expect(no_queue(), "a server without the sections creates no queue");
            checks.expect(!storage->poolForTest()->hasEventSink(), "the sink is not enabled without the section");
        }
        {
            const auto context = makeContext(
                AppType::SERVER, "<cas_log><max_size_rows>0</max_size_rows></cas_log><cas_gc_log><max_size_rows>0</max_size_rows></cas_gc_log>");
            DB::ContentAddressedLog::createLogQueueEarly(*context);
            DB::ContentAddressedGarbageCollectionLog::createLogQueueEarly(*context);
            checks.expect(no_queue(), "a section that fails to read creates no queue");
        }
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, MountRowWaitsInTheQueueTheLogTakes)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        const auto context = makeContext(AppType::SERVER, "<cas_log/><cas_gc_log/>");
        const auto storage = openStorage(context);
        DB::ContentAddressedGarbageCollectionLog::createLogQueueEarly(*context);

        const auto queue = DB::ContentAddressedLog::tryGetLogQueue();
        checks.expect(queue != nullptr, "the mount creates the `cas_log` queue");
        checks.expect(DB::ContentAddressedGarbageCollectionLog::tryGetLogQueue() != nullptr, "the `cas_gc_log` queue is created");
        checks.expect(storage->poolForTest()->hasEventSink(), "the sink is enabled before the system logs exist");
        if (!queue)
            return;

        /// The log constructor takes the queue through `getLogQueue`, here with settings that differ.
        DB::SystemLogQueueSettings log_settings;
        log_settings.max_size_rows = 1;
        checks.expect(DB::ContentAddressedLog::getLogQueue(log_settings) == queue, "the log takes the early queue");

        /// The constructed log, not the accessor, must see the queued rows.
        const auto queued_index = queue->getLastLogIndex();
        checks.expect(queued_index > 0, "the mount queued a row");
        DB::ContentAddressedLog log(context, makeLogSettings("cas_log"));
        checks.expect(log.getLastLogIndex() == queued_index, "the `cas_log` object takes the early queue");

        queue->notifyFlush(queue->getLastLogIndex(), /*should_prepare_tables_anyway=*/false);
        size_t claims = 0;
        for (const auto & row : queue->pop().logs)
            if (row.event.event_type == DB::Cas::CasLogEventType::MountClaim && row.event.status == DB::Cas::CasEventStatus::Ok
                && row.event.reason == DB::Cas::CasReasonCode::SlotAbsent)
                ++claims;
        checks.expect(claims == 1, "the `MountClaim` `Ok` `SlotAbsent` row of the mount is in the queue, got " + std::to_string(claims));
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, SectionAddedAfterTheLogsArePublishedQueuesNothing)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        const auto context = makeContext(AppType::SERVER, "");
        context->initializeSystemLogs();
        checks.expect(context->hasSystemLogs(), "the system logs are published");

        /// A config reload adds the sections and a CAS disk mounts after the logs exist.
        const auto reloaded = makeContext(AppType::SERVER, "<cas_log/><cas_gc_log/>");
        DB::ContentAddressedLog::createLogQueueEarly(*reloaded);
        DB::ContentAddressedGarbageCollectionLog::createLogQueueEarly(*reloaded);
        checks.expect(!DB::ContentAddressedLog::hasLogQueue(), "no `cas_log` queue without a log to drain it");
        checks.expect(!DB::ContentAddressedGarbageCollectionLog::hasLogQueue(), "no `cas_gc_log` queue without a log to drain it");
    }), ::testing::ExitedWithCode(0), "");
}

TEST(CASLogEarlyQueueExitTest, GcRoundRowsReachTheQueue)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(runChild([](ChildChecks & checks)
    {
        const auto context = makeContext(AppType::SERVER, "<cas_log/><cas_gc_log/>");
        const auto storage = openStorage(context, /*gc_enabled=*/true);
        storage->runOneGcRoundForTest();

        const auto queue = DB::ContentAddressedGarbageCollectionLog::tryGetLogQueue();
        checks.expect(queue != nullptr, "the GC round creates the `cas_gc_log` queue");
        if (!queue)
            return;

        /// The constructed log, not the accessor, must see the queued rows.
        const auto queued_index = queue->getLastLogIndex();
        checks.expect(queued_index > 0, "the round queued rows");
        DB::ContentAddressedGarbageCollectionLog log(context, makeLogSettings("cas_gc_log"));
        checks.expect(log.getLastLogIndex() == queued_index, "the `cas_gc_log` object takes the early queue");

        queue->notifyFlush(queue->getLastLogIndex(), /*should_prepare_tables_anyway=*/false);
        size_t starts = 0;
        size_t finishes = 0;
        for (const auto & row : queue->pop().logs)
        {
            starts += row.record.event_type == DB::Cas::GcRoundLogRecord::EventType::RoundStart;
            finishes += row.record.event_type == DB::Cas::GcRoundLogRecord::EventType::RoundFinish;
        }
        checks.expect(starts == 1 && finishes == 1, "a start and a finish row are queued, got " + std::to_string(starts) + "/" + std::to_string(finishes));
    }), ::testing::ExitedWithCode(0), "");
}
