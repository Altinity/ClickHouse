#include <gtest/gtest.h>
#include <Common/ProfileEvents.h>
#include <Common/tests/gtest_global_context.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/tests/cas_test_helpers.h>
#include <Interpreters/Context.h>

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
extern const Event CASLogRowsDroppedLogNotReady;
extern const Event CASGcLogRowsDroppedLogNotReady;
}

namespace
{

/// The sum of the counters an event can raise when it is not delivered.
ProfileEvents::Count droppedRowCounters()
{
    return ProfileEvents::global_counters[ProfileEvents::CASLogRowsDroppedLogNotReady]
        + ProfileEvents::global_counters[ProfileEvents::CASGcLogRowsDroppedLogNotReady];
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
        event.type = CasEventType::Exception;
        event.reason = "test event";
    });
}

/// Bypasses the `hasEventSink` gate, so the delivery function itself runs.
void emitTestEventPastTheGate(DB::ContentAddressedMetadataStorage & storage)
{
    auto pool = storage.poolForTest();
    if (!pool)
        throw std::runtime_error("test storage has no pool");
    CasEvent event;
    event.type = CasEventType::Exception;
    event.reason = "test event";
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
/// in that window must be skipped safely, not dereference a null `shared`.
TEST(CASShutdownExitTest, EmitAfterResetSharedContextExitsCleanly)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            auto context = makeTestContext();
            auto storage = openTestStorage(context);
            emitTestEventPastTheGate(*storage);
            context->resetSharedContext();
            emitTestEventPastTheGate(*storage);
            std::_Exit(0);
        },
        ::testing::ExitedWithCode(0), "");
}

/// An expired context disables a sink that was on: no event is built, and one delivered past the gate is
/// dropped without counting. The section makes the sink live before the reset, so the context check decides.
TEST(CASShutdownExitTest, ExpiredContextDisablesTheSink)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            auto context = makeTestContext();
            std::istringstream config_text("<clickhouse><cas_log/></clickhouse>"); /// STYLE_CHECK_ALLOW_STD_STRING_STREAM
            context->setConfig(Poco::AutoPtr<Poco::Util::XMLConfiguration>(new Poco::Util::XMLConfiguration(config_text)));
            auto storage = openTestStorage(context);
            const bool on_before = storage->poolForTest()->hasEventSink();
            const auto before = droppedRowCounters();

            context.reset();
            const bool on_after = storage->poolForTest()->hasEventSink();
            bool built = false;
            EventEmitter{*storage->poolForTest()}.emit([&](CasEvent &)
            {
                built = true;
            });
            emitTestEventPastTheGate(*storage);

            std::_Exit(on_before && !on_after && !built && droppedRowCounters() == before ? 0 : 1);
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
