#include <gtest/gtest.h>
#include <Common/ProfileEvents.h>
#include <Common/tests/gtest_global_context.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/tests/cas_test_helpers.h>
#include <Interpreters/Context.h>
#include <Interpreters/ContentAddressedLog.h>

#include <Poco/AutoPtr.h>
#include <Poco/Util/XMLConfiguration.h>

#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>

using namespace DB::Cas;

namespace DB::ContentAddressedSetting
{
extern const ContentAddressedSettingsBool gc_enabled;
}

namespace ProfileEvents
{
extern const Event CASLogEarlyLimitReached;
extern const Event CASGCLogEarlyLimitReached;
}

namespace
{

/// The sum of the counters an event can raise when it is not delivered.
ProfileEvents::Count droppedRowCounters()
{
    return ProfileEvents::global_counters[ProfileEvents::CASLogEarlyLimitReached]
        + ProfileEvents::global_counters[ProfileEvents::CASGCLogEarlyLimitReached];
}

/// Reuse the single `ContextSharedPart` owned by the global gtest environment, exactly as the
/// interpreter tests do. Each returned `Context` is independently owned, so a test can release or
/// reset its copy without disturbing the process-global context or the other tests.
DB::ContextMutablePtr makeTestContext()
{
    return DB::Context::createCopy(getContext().context);
}

std::shared_ptr<DB::ContentAddressedMetadataStorage> openTestStorage(
    const DB::ContextPtr & context = {}, bool startup = true)
{
    auto settings = DB::Cas::tests::makeSettingsForTest(
        "test", std::filesystem::temp_directory_path() / "cas_shutdown_context_scratch");
    /// These tests exercise the event sink synchronously. Keeping the GC scheduler off avoids adding
    /// unrelated worker activity while preserving the real pool event sink installed at `startup`.
    settings[DB::ContentAddressedSetting::gc_enabled] = false;
    settings.validate();

    auto storage = std::make_shared<DB::ContentAddressedMetadataStorage>(
        DB::Cas::tests::makeLocalObjectStorageForTest(), "pool", "srv1", "", context, settings);
    if (startup)
        storage->startup();
    return storage;
}

void emitTestEvent(DB::ContentAddressedMetadataStorage & storage)
{
    auto pool = storage.poolForTest();
    if (!pool)
        throw std::runtime_error("test storage has no pool");
    EventEmitter{*pool}.emit([](CasEvent & event)
    {
        classifyEvent(event, CasLogEventType::BuildAbort, CasEventStatus::Failed);
    });
}

/// Bypasses the `hasEventSink` gate, so the delivery function itself runs.
void emitTestEventPastTheGate(DB::ContentAddressedMetadataStorage & storage)
{
    auto pool = storage.poolForTest();
    if (!pool)
        throw std::runtime_error("test storage has no pool");
    CasEvent event;
    classifyEvent(event, CasLogEventType::BuildAbort, CasEventStatus::Failed);
    pool->emitEvent(std::move(event));
}

/// Open a pool, arm one teardown phase to throw, destroy it, and report whether the clean-release
/// marker was written. Runs inside the subprocess of each exit test below.
[[noreturn]] void tearDownWithThrowingPhase(int phase)
{
    auto backend = std::make_shared<InMemoryBackend>();
    PoolConfig config;
    config.pool_prefix = "p";
    config.server_root_id = "test";
    auto thrower = [] { throw std::runtime_error("injected teardown phase failure"); };
    if (phase == 1)
        config.teardown_phase1_throw_for_test = thrower;
    else if (phase == 2)
        config.teardown_phase2_throw_for_test = thrower;
    else
        config.teardown_phase3_throw_for_test = thrower;

    {
        auto store = Pool::open(backend, config);
        (void)store;
    }   /// `~Pool` runs here.

    /// A failed ref-lane drain must not leave a clean-release marker behind. That marker lets a
    /// successor skip the observation window, so a phase-2 failure must leave it absent.
    DB::Cas::tests::OperationForTest op(backend);
    const auto mount = (*op).read(Layout(config.pool_prefix).mountKey(config.server_root_id), Retry::standard());
    const bool clean_release = mount
        && decodeMountLease(mount->bytes).min_active_build_sequence == std::numeric_limits<uint64_t>::max();
    const bool marker_must_be_absent = phase == 2;
    std::_Exit(marker_must_be_absent && clean_release ? 1 : 0);
}

}

/// These exit tests run their statement in a fresh re-executed process ("threadsafe" style), not a
/// fork of the test runner. The default fork inherits a heavily multithreaded, sanitizer-instrumented
/// process, where filesystem calls made while building the storage inside the child can fail
/// spuriously (seen under TSan as `weakly_canonical: Invalid argument` from the bootstrap LIST).
/// gtest restores the flag after each test.
TEST(CASShutdownExitTest, TeardownPhase1ThrowExitsCleanly)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(tearDownWithThrowingPhase(1), ::testing::ExitedWithCode(0), "");
}

TEST(CASShutdownExitTest, TeardownPhase2ThrowExitsCleanlyAndSkipsTheMarker)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(tearDownWithThrowingPhase(2), ::testing::ExitedWithCode(0), "");
}

TEST(CASShutdownExitTest, TeardownPhase3ThrowExitsCleanly)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(tearDownWithThrowingPhase(3), ::testing::ExitedWithCode(0), "");
}

/// `Server.cpp` calls `resetSharedContext` immediately before releasing the context. An event emitted
/// in that window must not dereference a null `shared`.
TEST(CASShutdownExitTest, EmitAfterResetSharedContextExitsCleanly)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            auto context = makeTestContext();
            /// The section gives the sink a queue and opens its gate, so the emits run the real sink.
            std::istringstream config_text("<clickhouse><cas_log/></clickhouse>"); /// STYLE_CHECK_ALLOW_STD_STRING_STREAM
            context->setConfig(Poco::AutoPtr<Poco::Util::XMLConfiguration>(new Poco::Util::XMLConfiguration(config_text)));
            auto storage = openTestStorage(context);
            ASSERT_TRUE(storage->poolForTest()->hasEventSink());
            const auto queue = DB::ContentAddressedLog::logQueue().queue();
            if (!queue)
                std::_Exit(2);
            const auto before_reset = queue->getLastLogIndex();
            emitTestEvent(*storage);
            const auto after_first = queue->getLastLogIndex();
            context->resetSharedContext();
            emitTestEvent(*storage);
            const auto after_second = queue->getLastLogIndex();
            /// Each emit must reach the log's queue, on both sides of the reset.
            std::_Exit(after_first == before_reset + 1 && after_second == after_first + 1 ? 0 : 1);
        },
        ::testing::ExitedWithCode(0), "");
}

/// `nullptr` at construction means the integration is off. Nothing is emitted and NOTHING is counted --
/// several existing suites construct the storage this way.
TEST(CASShutdownContext, DisabledIntegrationCountsNothing)
{
    auto storage = openTestStorage();
    ASSERT_FALSE(storage->poolForTest()->hasEventSink());
    const auto before = droppedRowCounters();

    emitTestEvent(*storage);
    emitTestEventPastTheGate(*storage);

    EXPECT_EQ(droppedRowCounters() - before, 0u);
}

/// A live context whose system log is not configured is ordinary steady state: no event is built,
/// nothing is emitted, nothing is counted.
TEST(CASShutdownContext, MissingSystemLogBuildsNoEventAndCountsNothing)
{
    auto context = makeTestContext();
    auto storage = openTestStorage(context);
    ASSERT_FALSE(storage->poolForTest()->hasEventSink());
    const auto before = droppedRowCounters();

    EventEmitter{*storage->poolForTest()}.emit([](CasEvent &) { FAIL() << "an event was built without a `cas_log`"; });
    emitTestEventPastTheGate(*storage);

    EXPECT_EQ(droppedRowCounters() - before, 0u);
}

/// The storage must no longer keep the context alive. This is the property `Server.cpp` relies on when
/// it destroys the context explicitly.
TEST(CASShutdownContext, StorageDoesNotExtendContextLifetime)
{
    auto context = makeTestContext();
    std::weak_ptr<const DB::Context> weak_context = context;
    auto storage = openTestStorage(context);

    context.reset();

    EXPECT_EQ(weak_context.use_count(), 0L);
}

/// An expired reference supplied at `startup` is an error, not the disabled path.
TEST(CASShutdownContext, ExpiredContextAtStartupFails)
{
    auto context = makeTestContext();
    auto storage = openTestStorage(context, /*startup=*/false);
    context.reset();

    EXPECT_ANY_THROW(storage->startup());
}
