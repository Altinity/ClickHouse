#include <gtest/gtest.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequestMetrics.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcLiveState.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcPhaseTimer.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcScheduler.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/tests/cas_enum_column_check.h>
#include <Disks/tests/cas_killable_query.h>
#include <Disks/tests/cas_test_helpers.h>
#include <Storages/System/StorageSystemCasGc.h>

#include <Common/CurrentThread.h>
#include <Common/Exception.h>
#include <Common/ProfileEvents.h>
#include <Common/tests/gtest_global_context.h>
#include <base/scope_guard.h>
#include <magic_enum.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <vector>

namespace DB::ErrorCodes
{
    extern const int BAD_ARGUMENTS;
}

namespace ProfileEvents
{
    extern const Event S3HeadObject;
    extern const Event CASGCRoundsFailed;
}

using namespace DB::Cas;
using DB::Cas::tests::idOf;
using DB::Cas::tests::u128Of;
using Rec = DB::Cas::GcRoundLogRecord;
using State = DB::Cas::GcLiveState::State;

namespace
{

/// An interval no test reaches, so a scheduler runs only the rounds a test requests.
constexpr std::chrono::seconds kRequestedRoundsOnly{3600};
constexpr size_t kSeededBlobs = 64;

void publishPart(const PoolPtr & s, const String & ns, const String & ref, const String & payload)
{
    const RootNamespace nsr{ns};
    PartWriteInfo info;
    info.intended_ref = ns + "/" + ref;
    auto build = s->beginPartWrite(info);

    ManifestEntry e;
    e.path = "data.bin";
    e.placement = EntryPlacement::Blob;
    e.ref = BlobRef{BlobHashAlgo::CityHash128, BlobDigest::fromU128(u128Of(payload))};
    e.blob_size = payload.size();

    const ManifestId id = build->stageManifest({e});
    build->precommitAdd(nsr, ref, id);
    build->putBlob(idOf(payload), BlobSource::fromString(payload));
    build->promote(nsr, ref, build->buildId(), id);
}

/// `count` parts of one blob each, all dropped, so the next round condemns every blob.
void seedGarbageBlobs(const PoolPtr & store, size_t count, const String & prefix = "live-state-blob")
{
    const RootNamespace ns{"srv1/tbl"};
    for (size_t i = 0; i < count; ++i)
    {
        const String ref = fmt::format("{}_{}_{}_0", prefix, i, i);
        publishPart(store, ns.string(), ref, fmt::format("{}-{}", prefix, i));
        store->dropRef(ns, ref);
    }
    store->renewWatermarkOnce();
}

/// Adds `S3HeadObject` for each blob `HEAD` on the thread that sends it, so a test can check
/// that the attempt's counters include a `HEAD` sent from an I/O worker.
class BlobHeadEventBackend : public InMemoryBackend
{
public:
    std::optional<RawMeta> head(const String & key, TransportAccess & access) override
    {
        if (classifyCasObject(key, "p") == CasObject::Blob)
            ProfileEvents::increment(ProfileEvents::S3HeadObject);
        return InMemoryBackend::head(key, access);
    }
};

/// Folds every round, so a round with garbage reaches the reduce and its blob `HEAD`s.
PoolPtr openFoldingPool(const std::shared_ptr<DB::Cas::Backend> & backend)
{
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0};
    config.gc_io_concurrency = 8;
    return Pool::open(backend, config);
}

bool isManifestKey(const String & key)
{
    return key.find("/cas/manifests/") != String::npos;
}

bool isGcStateKey(const String & key)
{
    return key.ends_with("/gc/state");
}

UInt64 eventOf(const std::map<String, UInt64> & events, const String & name)
{
    const auto it = events.find(name);
    return it == events.end() ? 0 : it->second;
}

/// Collects the rows a scheduler emits, on any thread, and waits for them.
struct RowSink
{
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<Rec> rows;
    /// A `Phase` row of this name holds the round's thread inside the logger until `releaseRow`.
    String hold_phase;
    bool row_held = false;
    bool row_released = false;

    DB::Cas::GcRoundLogger logger()
    {
        return [this](const Rec & r)
        {
            std::unique_lock lock(mutex);
            rows.push_back(r);
            cv.notify_all();
            if (r.event_type != Rec::EventType::PhaseFinish || hold_phase.empty() || r.phase != hold_phase)
                return;
            hold_phase.clear();
            row_held = true;
            cv.notify_all();
            /// The bound only turns a hang into a failure.
            cv.wait_for(lock, std::chrono::seconds(60), [&] { return row_released; });
        };
    }

    void holdAtPhaseRow(const String & phase)
    {
        std::lock_guard lock(mutex);
        hold_phase = phase;
        row_held = false;
        row_released = false;
    }

    bool waitForHeldRow()
    {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, std::chrono::seconds(60), [&] { return row_held; });
    }

    void releaseRow()
    {
        {
            std::lock_guard lock(mutex);
            row_released = true;
        }
        cv.notify_all();
    }

    size_t phaseRows()
    {
        std::lock_guard lock(mutex);
        return static_cast<size_t>(std::count_if(rows.begin(), rows.end(),
            [](const Rec & r) { return r.event_type == Rec::EventType::PhaseFinish; }));
    }

    std::vector<Rec> snapshot()
    {
        std::lock_guard lock(mutex);
        return rows;
    }

    size_t finishRows()
    {
        return static_cast<size_t>(std::count_if(rows.begin(), rows.end(),
            [](const Rec & r) { return r.event_type == Rec::EventType::RoundFinish; }));
    }

    /// The bound only turns a hang into a failure.
    bool waitForFinishRows(size_t count)
    {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, std::chrono::seconds(60), [&] { return finishRows() >= count; });
    }

    std::optional<Rec> lastOf(Rec::EventType type)
    {
        std::lock_guard lock(mutex);
        for (auto it = rows.rbegin(); it != rows.rend(); ++it)
            if (it->event_type == type)
                return *it;
        return std::nullopt;
    }
};

/// Throws a non-transient error from every `LIST` while armed.
class ListThrowingBackend : public InMemoryBackend
{
public:
    using InMemoryBackend::list;

    RawListPage list(const String & prefix, const String & cursor, size_t limit, TransportAccess & access) override
    {
        if (arm)
            throw DB::Exception(DB::ErrorCodes::BAD_ARGUMENTS, "injected list failure");
        return InMemoryBackend::list(prefix, cursor, limit, access);
    }

    std::atomic<bool> arm{false};
};

std::map<String, DB::Field> tableRow(const String & disk_name, const std::optional<GcLiveState> & state,
    const std::optional<DB::Cas::FoldStatsHead> & statistics = std::nullopt);

}

/// A started scheduler follows until its first tick; after a led round it is idle and shows how the round ended.
TEST(CASGCLiveState, IdleLeaderBeforeAndAfterARound)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openFoldingPool(backend);
    seedGarbageBlobs(store, 4);

    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger(), getContext().context);
    sched.start();

    const GcLiveState before = sched.liveState();
    EXPECT_EQ(before.state, State::Follower);
    EXPECT_FALSE(before.is_leader);
    EXPECT_FALSE(before.last_tick_time.has_value());
    EXPECT_FALSE(before.last_round_status.has_value());
    EXPECT_TRUE(tableRow("ca", before).at("last_round_status").isNull());
    EXPECT_FALSE(before.last_success_time.has_value());
    EXPECT_EQ(before.server_root_id, "test");
    EXPECT_FALSE(before.gc_id.empty());

    sched.requestRoundSoon();
    ASSERT_TRUE(sink.waitForFinishRows(1));
    const std::optional<Rec> fin = sink.lastOf(Rec::EventType::RoundFinish);
    ASSERT_TRUE(fin.has_value());
    ASSERT_EQ(fin->status, Rec::Status::Ok);

    const GcLiveState after = sched.liveState();
    EXPECT_EQ(after.state, State::Idle);
    EXPECT_TRUE(after.is_leader);
    EXPECT_EQ(after.gc_id, fin->gc_id);
    EXPECT_EQ(after.last_round_status, Rec::Status::Ok);
    EXPECT_TRUE(after.last_success_time.has_value());
    EXPECT_TRUE(after.last_round_end_time.has_value());
    EXPECT_TRUE(after.last_round_duration_microseconds.has_value());
    EXPECT_TRUE(after.last_tick_time.has_value());
    EXPECT_TRUE(after.next_tick_time.has_value());
    EXPECT_TRUE(after.gc_round_attempt_id.empty());
    EXPECT_FALSE(after.round_start_time.has_value());
    EXPECT_EQ(after.last_error_code, 0);
    sched.stop("test");
}

/// While a scheduled round is held inside a request, the state names that attempt.
TEST(CASGCLiveState, RunningShowsTheAttempt)
{
    auto backend = std::make_shared<DB::Cas::tests::GetHookBackend>();
    auto store = openFoldingPool(backend);
    seedGarbageBlobs(store, 4);

    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger(), getContext().context);
    backend->holdGet(isManifestKey);
    /// Declared after the scheduler, so a failed assertion releases the hold before its `stop` joins the round.
    SCOPE_EXIT({ backend->releaseHeldGet(); });

    sched.start();
    sched.requestRoundSoon();
    backend->waitForHeldGet();

    const GcLiveState held = sched.liveState();
    const std::optional<Rec> start = sink.lastOf(Rec::EventType::RoundStart);
    ASSERT_TRUE(start.has_value());
    EXPECT_EQ(held.state, State::Running);
    EXPECT_EQ(held.gc_round_attempt_id, start->gc_round_attempt_id);
    EXPECT_FALSE(held.gc_round_attempt_id.empty());
    EXPECT_EQ(held.trigger, Rec::Trigger::Scheduled);
    EXPECT_TRUE(held.query_id.empty());
    EXPECT_TRUE(held.round_start_time.has_value());

    backend->releaseHeldGet();
    ASSERT_TRUE(sink.waitForFinishRows(1));
    const GcLiveState after = sched.liveState();
    EXPECT_EQ(after.state, State::Idle);
    EXPECT_TRUE(after.gc_round_attempt_id.empty());
    sched.stop("test");
}

/// A round that throws ends its attempt: no `Running` state is left, and the error is shown.
TEST(CASGCLiveState, ThrowingRoundLeavesNoRunningRow)
{
    auto backend = std::make_shared<ListThrowingBackend>();
    auto store = openFoldingPool(backend);
    seedGarbageBlobs(store, 2);

    const uint64_t failed_before = ProfileEvents::global_counters[ProfileEvents::CASGCRoundsFailed];
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca");
    ASSERT_TRUE(sched.runOneRoundNow(Rec::Trigger::Manual).acquired_lease);
    const GcLiveState led = sched.liveState();
    ASSERT_TRUE(led.last_success_time.has_value());
    ASSERT_EQ(led.last_error_code, 0);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASGCRoundsFailed] - failed_before, 0u) << "a led round is not a failure";

    backend->arm = true;
    EXPECT_THROW(sched.runOneRoundNow(Rec::Trigger::Manual), DB::Exception);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASGCRoundsFailed] - failed_before, 1u);

    const GcLiveState failed = sched.liveState();
    EXPECT_NE(failed.state, State::Running);
    EXPECT_TRUE(failed.gc_round_attempt_id.empty());
    EXPECT_EQ(failed.last_round_status, Rec::Status::Failed);
    const auto failed_row = tableRow("ca", failed);
    EXPECT_EQ(failed_row.at("last_round_status"), DB::Field("Failed"));
    EXPECT_EQ(failed.last_error_code, DB::ErrorCodes::BAD_ARGUMENTS);
    EXPECT_NE(failed.last_error.find("injected list failure"), String::npos) << failed.last_error;
    EXPECT_TRUE(failed.last_round_end_time.has_value());
    EXPECT_EQ(failed.last_success_time, led.last_success_time);
}

/// A stopped scheduler shows `Stopped` and no next tick; a manual round on it shows `Running` while it runs.
TEST(CASGCLiveState, StoppedAndManualRun)
{
    auto backend = std::make_shared<DB::Cas::tests::GetHookBackend>();
    auto store = openFoldingPool(backend);
    seedGarbageBlobs(store, 4);

    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca");
    sched.start();
    sched.stop("test");
    const GcLiveState stopped = sched.liveState();
    EXPECT_EQ(stopped.state, State::Stopped);
    EXPECT_FALSE(stopped.next_tick_time.has_value());

    backend->holdGet(isManifestKey);
    SCOPE_EXIT({ backend->releaseHeldGet(); });
    auto round = std::async(std::launch::async, [&] { return sched.runOneRoundNow(Rec::Trigger::Manual); });
    backend->waitForHeldGet();

    const GcLiveState held = sched.liveState();
    EXPECT_EQ(held.state, State::Running);
    EXPECT_EQ(held.trigger, Rec::Trigger::Manual);
    EXPECT_FALSE(held.gc_round_attempt_id.empty());

    backend->releaseHeldGet();
    EXPECT_TRUE(round.get().acquired_lease);
    const GcLiveState after = sched.liveState();
    EXPECT_EQ(after.state, State::Stopped);
    EXPECT_EQ(after.last_round_status, Rec::Status::Ok);
    EXPECT_FALSE(after.next_tick_time.has_value());
}

/// `too_few_changes_rounds` counts the trailing run of `TooFewChanges` attempts and returns to 0 after a fold.
TEST(CASGCLiveState, TooFewChangesRoundsCountAndReset)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    std::vector<Rec> rows;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", [&](const Rec & r) { rows.push_back(r); });

    const auto trailing_too_few_changes = [&]
    {
        UInt64 count = 0;
        for (auto it = rows.rbegin(); it != rows.rend(); ++it)
        {
            if (it->event_type != Rec::EventType::RoundFinish)
                continue;
            if (it->status != Rec::Status::TooFewChanges)
                break;
            ++count;
        }
        return count;
    };

    for (int i = 0; i < 2; ++i)
    {
        ASSERT_TRUE(sched.runOneRoundNow(Rec::Trigger::Manual).deferred) << "round " << i;
        EXPECT_EQ(sched.liveState().too_few_changes_rounds, trailing_too_few_changes());
    }
    EXPECT_EQ(sched.liveState().too_few_changes_rounds, 2u);

    seedGarbageBlobs(store, 2);
    bool folded = false;
    for (int i = 0; i < 8 && !folded; ++i)
    {
        folded = !sched.runOneRoundNow(Rec::Trigger::Manual).deferred;
        EXPECT_EQ(sched.liveState().too_few_changes_rounds, trailing_too_few_changes()) << "round " << i;
    }
    ASSERT_TRUE(folded) << "no round folded within eight rounds";
    EXPECT_EQ(sched.liveState().too_few_changes_rounds, 0u);
}

/// A reader returns while `stop` is joining a round held inside a request.
TEST(CASGCLiveState, ReaderDoesNotWaitForAStopJoin)
{
    auto backend = std::make_shared<DB::Cas::tests::GetHookBackend>();
    auto store = openFoldingPool(backend);
    seedGarbageBlobs(store, 4);

    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger(), getContext().context);
    backend->holdGet(isManifestKey);
    SCOPE_EXIT({ backend->releaseHeldGet(); });
    sched.start();
    sched.requestRoundSoon();
    backend->waitForHeldGet();

    std::thread stopper([&] { sched.stop("test"); });
    SCOPE_EXIT({
        backend->releaseHeldGet();
        if (stopper.joinable())
            stopper.join();
    });
    /// `stop` holds its thread mutex from its first statement and flips the state before it joins.
    while (!sched.stopRequested())
        std::this_thread::yield();

    auto reader = std::async(std::launch::async, [&] { return sched.liveState(); });
    ASSERT_EQ(reader.wait_for(std::chrono::seconds(10)), std::future_status::ready)
        << "the reader waited for the join";
    EXPECT_EQ(reader.get().state, State::Running);

    backend->releaseHeldGet();
    stopper.join();
    const GcLiveState after = sched.liveState();
    EXPECT_EQ(after.state, State::Stopped);
    EXPECT_FALSE(after.next_tick_time.has_value());
}

/// A stop sets the time, a second stop keeps the first, a start clears it.
TEST(CASGCLiveState, StoppedStartTimeIsSetByStopKeptByASecondStopAndClearedByStart)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openFoldingPool(backend);
    RowSink sink;
    CasGcScheduler sched(store, std::chrono::seconds(1), "test::gc", "ca", sink.logger());

    EXPECT_FALSE(sched.liveState().gc_stopped_since.has_value()) << "never stopped";
    sched.start();
    EXPECT_FALSE(sched.liveState().gc_stopped_since.has_value());
    EXPECT_FALSE(sched.liveState().stopped_since.has_value());

    const auto before = std::chrono::system_clock::now();
    sched.stop("test");
    const auto after = std::chrono::system_clock::now();
    const GcLiveState stopped = sched.liveState();
    EXPECT_EQ(stopped.state, State::Stopped);
    ASSERT_TRUE(stopped.gc_stopped_since.has_value());
    EXPECT_GE(*stopped.gc_stopped_since, before);
    EXPECT_LE(*stopped.gc_stopped_since, after);
    EXPECT_TRUE(stopped.stopped_since.has_value());

    sched.stop("test");
    const GcLiveState again = sched.liveState();
    EXPECT_EQ(again.gc_stopped_since, stopped.gc_stopped_since);
    EXPECT_EQ(again.stopped_since, stopped.stopped_since);

    sched.start();
    const GcLiveState restarted = sched.liveState();
    EXPECT_FALSE(restarted.gc_stopped_since.has_value());
    EXPECT_FALSE(restarted.stopped_since.has_value());
    sched.stop("test");
}

/// The column is NULL unless the state is `Stopped`.
TEST(CASGCLiveState, StoppedStartTimeColumnIsNullUnlessStopped)
{
    GcLiveState live;
    live.gc_stopped_since = std::chrono::system_clock::from_time_t(1700000000);
    live.state = State::Follower;
    EXPECT_TRUE(tableRow("ca", live).at("gc_stopped_since").isNull());
    live.state = State::Stopped;
    EXPECT_EQ(tableRow("ca", live).at("gc_stopped_since"), DB::Field(static_cast<UInt64>(1700000000)));
    EXPECT_TRUE(tableRow("ca", std::nullopt).at("gc_stopped_since").isNull());
}

/// A loop that exits by itself on a terminal pool is `Stopped`, with no next tick.
TEST(CASGCLiveState, TerminalSelfExitIsStopped)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openFoldingPool(backend);

    RowSink sink;
    /// The heartbeat loop checks for a terminal pool at its own cadence, a quarter of the interval.
    CasGcScheduler sched(store, std::chrono::seconds(1), "test::gc", "ca", sink.logger());
    sched.start();
    sched.requestRoundSoon();
    ASSERT_TRUE(sink.waitForFinishRows(1));

    store->setLifecycleForTest(PoolLifecycle::VanishedForgotten);
    sched.requestRoundSoon();
    ASSERT_TRUE(sched.waitForTerminalSelfExitForTest(std::chrono::seconds(60)));

    const GcLiveState exited = sched.liveState();
    EXPECT_EQ(exited.state, State::Stopped);
    EXPECT_FALSE(exited.next_tick_time.has_value());
    EXPECT_TRUE(exited.last_tick_time.has_value()) << "a stopped scheduler keeps its last observations";
    ASSERT_TRUE(exited.gc_stopped_since.has_value()) << "a self-exit is a stop and records its time";
    sched.stop("test");
    EXPECT_EQ(sched.liveState().gc_stopped_since, exited.gc_stopped_since) << "a later stop keeps the first time";
}

namespace
{

std::shared_ptr<DB::ContentAddressedMetadataStorage> openStorage(bool start)
{
    static std::atomic<uint64_t> counter{0};
    const auto scratch = std::filesystem::temp_directory_path()
        / ("ca_gc_live_state_scratch_" + std::to_string(::getpid()) + "_" + std::to_string(counter.fetch_add(1)));
    auto settings = DB::Cas::tests::makeSettingsForTest("test", scratch);
    auto storage = std::make_shared<DB::ContentAddressedMetadataStorage>(
        DB::Cas::tests::makeLocalObjectStorageForTest(), "pool", "srv1", "", nullptr, settings);
    if (start)
        storage->startup();
    return DB::Cas::tests::ownedByDirectory(std::move(storage), scratch);
}

/// The table's row for one disk, as `system.cas_gc` writes it.
std::map<String, DB::Field> tableRow(const String & disk_name, const std::optional<GcLiveState> & state,
    const std::optional<DB::Cas::FoldStatsHead> & statistics)
{
    const DB::ColumnsDescription description = DB::StorageSystemCasGc::getColumnsDescription();
    DB::MutableColumns columns;
    for (const auto & column : description)
        columns.push_back(column.type->createColumn());
    DB::StorageSystemCasGc::appendRow(columns, disk_name, state, statistics);

    std::map<String, DB::Field> row;
    size_t i = 0;
    for (const auto & column : description)
    {
        EXPECT_EQ(columns[i]->size(), 1u) << column.name;
        row[column.name] = (*columns[i])[0];
        ++i;
    }
    return row;
}

}

/// A disk without a scheduler, whether its pool is not mounted or GC never started on it, has one `Disabled` row.
TEST(CASGCLiveState, DiskWithoutASchedulerIsDisabled)
{
    const auto unmounted = openStorage(/*start=*/false);
    EXPECT_FALSE(unmounted->gcLiveState().has_value());
    const auto mounted = openStorage(/*start=*/true);
    SCOPE_EXIT({ mounted->shutdown(); });
    EXPECT_FALSE(mounted->gcLiveState().has_value()) << "a mount without a context starts no scheduler";

    const auto row = tableRow("ca", std::nullopt);
    EXPECT_EQ(row.at("disk_name"), DB::Field("ca"));
    EXPECT_EQ(row.at("state"), DB::Field(static_cast<Int8>(State::Disabled)));
    EXPECT_EQ(row.at("server_root_id"), DB::Field(""));
    EXPECT_EQ(row.at("gc_id"), DB::Field(""));
    EXPECT_EQ(row.at("gc_round_attempt_id"), DB::Field(""));
    EXPECT_TRUE(row.at("last_tick_time").isNull());

    mounted->gcStart();
    const std::optional<GcLiveState> started = mounted->gcLiveState();
    ASSERT_TRUE(started.has_value());
    EXPECT_NE(started->state, State::Disabled);
    const auto started_row = tableRow("ca", started);
    EXPECT_EQ(started_row.at("state"), DB::Field(static_cast<Int8>(started->state)));
    EXPECT_EQ(started_row.at("gc_id"), DB::Field(started->gc_id));
    mounted->gcStop();
}

/// The phase the round is in is shown with its elapsed time; between phases and after the round it is empty.
TEST(CASGCLiveState, PhaseNameAndElapsedWhileHeld)
{
    auto backend = std::make_shared<DB::Cas::tests::GetHookBackend>();
    auto store = openFoldingPool(backend);
    seedGarbageBlobs(store, 4);

    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger(), getContext().context);
    backend->holdGet(isGcStateKey);
    SCOPE_EXIT({
        backend->releaseHeldGet();
        sink.releaseRow();
    });
    sched.start();
    sched.requestRoundSoon();
    backend->waitForHeldGet();

    /// The phase in flight is the one whose row comes next.
    const size_t phase_rows_before = sink.phaseRows();
    const GcLiveState held = sched.liveState();
    const auto held_row = tableRow("ca", held);
    EXPECT_EQ(held.state, State::Running);
    EXPECT_FALSE(held.phase.name.empty());
    EXPECT_EQ(held_row.at("phase"), DB::Field(held.phase.name));
    ASSERT_FALSE(held_row.at("phase_elapsed_microseconds").isNull());
    EXPECT_GT(held_row.at("phase_elapsed_microseconds").safeGet<UInt64>(), 0u);

    sink.holdAtPhaseRow(held.phase.name);
    backend->releaseHeldGet();
    ASSERT_TRUE(sink.waitForHeldRow());
    const GcLiveState between = sched.liveState();
    EXPECT_EQ(between.state, State::Running);
    EXPECT_TRUE(between.phase.name.empty()) << between.phase.name;
    EXPECT_TRUE(tableRow("ca", between).at("phase_elapsed_microseconds").isNull());
    sink.releaseRow();

    ASSERT_TRUE(sink.waitForFinishRows(1));
    const std::vector<Rec> rows = sink.snapshot();
    std::vector<String> phases;
    for (const Rec & r : rows)
        if (r.event_type == Rec::EventType::PhaseFinish)
            phases.push_back(r.phase);
    ASSERT_GT(phases.size(), phase_rows_before);
    EXPECT_EQ(phases[phase_rows_before], held.phase.name);
    EXPECT_TRUE(sched.liveState().phase.name.empty());
    sched.stop("test");
}

/// `gc_round_number` is unknown while the lease phase runs and the committed round number once a later phase runs.
TEST(CASGCLiveState, RoundNumberAfterTheLeasePhase)
{
    auto backend = std::make_shared<DB::Cas::tests::GetHookBackend>();
    auto store = openFoldingPool(backend);
    seedGarbageBlobs(store, 4);

    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger(), getContext().context);
    backend->holdGet(isGcStateKey);
    SCOPE_EXIT({
        backend->releaseHeldGet();
        sink.releaseRow();
    });
    sched.start();
    sched.requestRoundSoon();
    backend->waitForHeldGet();
    const GcLiveState in_lease = sched.liveState();
    EXPECT_EQ(in_lease.phase.name, "AcquireLease");
    EXPECT_EQ(in_lease.gc_round_number, std::nullopt);
    EXPECT_TRUE(tableRow("ca", in_lease).at("gc_round_number").isNull()) << "unknown before the lease is held";

    sink.holdAtPhaseRow(gcPhaseName(GcPhase::ReduceBlobReferences));
    backend->releaseHeldGet();
    ASSERT_TRUE(sink.waitForHeldRow());
    const GcLiveState after_lease = sched.liveState();
    sink.releaseRow();

    ASSERT_TRUE(sink.waitForFinishRows(1));
    const std::optional<Rec> fin = sink.lastOf(Rec::EventType::RoundFinish);
    ASSERT_TRUE(fin.has_value());
    ASSERT_EQ(fin->status, Rec::Status::Ok);
    EXPECT_GT(fin->gc_round_number, 0u);
    EXPECT_EQ(after_lease.gc_round_number, fin->gc_round_number);
    EXPECT_EQ(tableRow("ca", after_lease).at("gc_round_number"), DB::Field(fin->gc_round_number));
    EXPECT_EQ(sched.liveState().gc_round_number, std::nullopt) << "no attempt in flight";
    EXPECT_TRUE(tableRow("ca", sched.liveState()).at("gc_round_number").isNull()) << "no attempt in flight";
    sched.stop("test");
}

/// The attempt's `ProfileEvents` grow while it runs and are empty once it ended.
TEST(CASGCLiveState, ProfileEventsGrowDuringARound)
{
    auto backend = std::make_shared<BlobHeadEventBackend>();
    auto store = openFoldingPool(backend);
    seedGarbageBlobs(store, kSeededBlobs);

    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger(), getContext().context);
    sink.holdAtPhaseRow(gcPhaseName(GcPhase::ReduceBlobReferences));
    SCOPE_EXIT({ sink.releaseRow(); });
    sched.start();
    sched.requestRoundSoon();
    ASSERT_TRUE(sink.waitForHeldRow());

    const GcLiveState held = sched.liveState();
    EXPECT_GE(eventOf(held.roundProfileEvents(), "S3HeadObject"), kSeededBlobs);
    const auto held_row = tableRow("ca", held);
    const auto & held_events = held_row.at("ProfileEvents").safeGet<DB::Map>();
    EXPECT_FALSE(held_events.empty());
    sink.releaseRow();

    ASSERT_TRUE(sink.waitForFinishRows(1));
    const GcLiveState after = sched.liveState();
    EXPECT_TRUE(after.roundProfileEvents().empty());
    EXPECT_TRUE(tableRow("ca", after).at("ProfileEvents").safeGet<DB::Map>().empty());
    sched.stop("test");
}

/// A copy of the state keeps the attempt's group, and its counters readable, after the scheduler released it.
TEST(CASGCLiveState, ReaderKeepsTheGroupAlive)
{
    auto backend = std::make_shared<BlobHeadEventBackend>();
    auto store = openFoldingPool(backend);
    seedGarbageBlobs(store, kSeededBlobs);

    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger(), getContext().context);
    sink.holdAtPhaseRow(gcPhaseName(GcPhase::ReduceBlobReferences));
    SCOPE_EXIT({ sink.releaseRow(); });
    sched.start();
    sched.requestRoundSoon();
    ASSERT_TRUE(sink.waitForHeldRow());

    const GcLiveState copy = sched.liveState();
    ASSERT_NE(copy.round_group, nullptr);
    sink.releaseRow();
    ASSERT_TRUE(sink.waitForFinishRows(1));
    /// The `Finish` row is emitted before the attempt is torn down; the join is what releases the attempt's group.
    sched.stop("test");

    EXPECT_EQ(copy.round_group.use_count(), 1) << "the copy must be the last owner for this test to mean anything";
    EXPECT_GE(eventOf(copy.roundProfileEvents(), "S3HeadObject"), kSeededBlobs);
}

/// A manual round shows only its own counters, not what its query counted before it.
TEST(CASGCLiveState, ManualRoundExcludesTheQuerysEarlierWork)
{
    constexpr UInt64 kEarlierHeads = 100000;
    auto backend = std::make_shared<BlobHeadEventBackend>();
    auto store = openFoldingPool(backend);
    seedGarbageBlobs(store, kSeededBlobs);

    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    sink.holdAtPhaseRow(gcPhaseName(GcPhase::ReduceBlobReferences));
    SCOPE_EXIT({ sink.releaseRow(); });

    std::promise<String> query_id;
    auto round = std::async(std::launch::async, [&]
    {
        DB::Cas::tests::onKillableQueryThread([&](DB::Cas::tests::CasKillableQuery &)
        {
            ProfileEvents::increment(ProfileEvents::S3HeadObject, kEarlierHeads);
            query_id.set_value(String(DB::CurrentThread::getQueryId()));
            (void)sched.runOneRoundNow(Rec::Trigger::Manual);
        });
    });
    const String expected_query_id = query_id.get_future().get();
    ASSERT_TRUE(sink.waitForHeldRow());

    const GcLiveState held = sched.liveState();
    EXPECT_EQ(held.trigger, Rec::Trigger::Manual);
    EXPECT_FALSE(expected_query_id.empty());
    EXPECT_EQ(held.query_id, expected_query_id);
    const UInt64 heads = eventOf(held.roundProfileEvents(), "S3HeadObject");
    EXPECT_GE(heads, kSeededBlobs);
    EXPECT_LT(heads, kEarlierHeads) << "the query's counts before the round are in the row";
    sink.releaseRow();
    round.get();
}

namespace
{

struct RecordingPublisher : GcLivePublisher
{
    std::vector<String> events;

    void phaseStarted(GcPhase phase, GcRoundKind) override { events.push_back(String("start ") + gcPhaseName(phase)); }
    void phaseEnded() noexcept override { events.emplace_back("end"); }
    void roundNumberKnown(UInt64 round) noexcept override { events.push_back(fmt::format("round {}", round)); }
    void phaseProgress(std::optional<UInt64>, std::optional<UInt64>,
                       std::initializer_list<std::pair<std::string_view, UInt64>>) noexcept override
    {
        events.emplace_back("progress");
    }
    void leaderObserved(UInt128, std::optional<std::chrono::system_clock::time_point>) noexcept override
    {
        events.emplace_back("leader");
    }
};

}

/// A phase that throws ends in the live state even when no phase sink is installed.
TEST(CASGCLiveState, PhaseTimerEndsThePhaseWithoutASink)
{
    RecordingPublisher publisher;
    const GcPhaseHooks hooks{.sink = {}, .live = &publisher};
    try
    {
        GcPhaseTimer timer(hooks, GcPhase::ReduceBlobReferences);
        throw std::runtime_error("phase failed");
    }
    catch (const std::runtime_error &) // NOLINT(bugprone-empty-catch)
    {
    }
    EXPECT_EQ(publisher.events, (std::vector<String>{"start ReduceBlobReferences", "end"}));
}

namespace
{

/// The keys each phase publishes to `system.cas_gc` while it runs, by their published names.
const std::map<String, std::set<String>> kLivePhaseKeys = {
    {"PlanFold", {"ref_keys_listed"}},
    {"ReadRefChanges", {"ref_logs_applied", "deltas_emitted", "ref_log_absent_reads"}},
    {"ReduceBlobReferences", {"gc_shards_carried", "blobs_newly_condemned"}},
    {"DeleteScheduledBlobs", {"blob_deletes_answered", "blob_delete_jobs_scheduled"}},
    {"CommitRound", {"generations_visited"}},
    {"ReclaimUnusedGenerations", {"generations_reclaim_attempted", "objects_delete_attempted"}},
    {"DeleteRemovedPartManifests", {"manifests_deleted", "delete_requests"}},
    {"DeleteOrphanManifests", {"orphan_manifests_deleted", "orphan_manifests_skipped"}},
    {"DeleteRemovedNamespaceObjects",
     {"removed_namespace_pages", "removed_namespace_objects_listed", "removed_namespace_objects_deleted", "delete_requests"}},
    {"DeleteFoldedRefObjects", {"ref_objects_planned", "ref_objects_deleted"}},
};

/// Live keys that are counters of the `RoundFinish` row rather than metrics of the phase row; named as those columns.
const std::set<String> kLiveRoundCounterKeys = {"blobs_newly_condemned", "blob_deletes_answered", "manifests_deleted"};

/// What a round published while its phases ran, in order, with the requests the backend had received by then.
struct ProgressRecorder : GcLivePublisher
{
    struct Publication
    {
        String phase;
        /// Counts phase starts, so two runs of one phase are told apart.
        size_t phase_run = 0;
        std::optional<UInt64> done;
        std::optional<UInt64> total;
        std::map<String, UInt64> keys;
        size_t requests = 0;
    };

    explicit ProgressRecorder(const DB::Cas::tests::CountingBackend & backend_) : backend(backend_) {}

    void phaseStarted(GcPhase phase, GcRoundKind) override
    {
        current = gcPhaseName(phase);
        ++phase_runs;
        run_start_requests[phase_runs] = backend.journal().size();
    }
    void phaseEnded() noexcept override { current.clear(); }
    void roundNumberKnown(UInt64) noexcept override {}
    void phaseProgress(std::optional<UInt64> done, std::optional<UInt64> total,
                       std::initializer_list<std::pair<std::string_view, UInt64>> keys) noexcept override
    {
        Publication p{.phase = current, .phase_run = phase_runs, .done = done, .total = total, .keys = {},
                      .requests = backend.journal().size()};
        for (const auto & [key, value] : keys)
            p.keys.emplace(String(key), value);
        publications.push_back(std::move(p));
    }
    void leaderObserved(UInt128, std::optional<std::chrono::system_clock::time_point>) noexcept override {}

    std::vector<Publication> of(const String & phase) const
    {
        std::vector<Publication> out;
        for (const Publication & p : publications)
            if (p.phase == phase)
                out.push_back(p);
        return out;
    }

    /// Publications of `phase` with no request since the phase's previous publication or its start.
    size_t requestFree(const String & phase) const
    {
        size_t count = 0;
        std::map<size_t, size_t> last_requests = run_start_requests;
        for (const Publication & p : publications)
        {
            if (p.phase != phase)
                continue;
            if (p.requests == last_requests[p.phase_run])
                ++count;
            last_requests[p.phase_run] = p.requests;
        }
        return count;
    }

    void clear()
    {
        publications.clear();
    }

    const DB::Cas::tests::CountingBackend & backend;
    String current;
    size_t phase_runs = 0;
    std::map<size_t, size_t> run_start_requests;
    std::vector<Publication> publications;
};

UInt64 keyOf(const ProgressRecorder::Publication & p, const String & key)
{
    const auto it = p.keys.find(key);
    if (it == p.keys.end())
        throw std::runtime_error(fmt::format("phase {} published no key {}", p.phase, key));
    return it->second;
}

/// `done` never falls within one run of the phase, stays within `total`, and `total` stays the same.
void expectMonotoneProgress(const std::vector<ProgressRecorder::Publication> & publications)
{
    for (size_t i = 0; i < publications.size(); ++i)
    {
        const auto & p = publications[i];
        ASSERT_TRUE(p.done.has_value()) << p.phase << " #" << i;
        if (p.total)
            EXPECT_LE(*p.done, *p.total) << p.phase << " #" << i;
        if (i == 0 || publications[i - 1].phase_run != p.phase_run)
            continue;
        EXPECT_GE(*p.done, *publications[i - 1].done) << p.phase << " #" << i;
        EXPECT_EQ(p.total, publications[i - 1].total) << p.phase << " #" << i;
    }
}

PoolPtr openProgressPool(const std::shared_ptr<DB::Cas::Backend> & backend, uint64_t gc_shards,
                         uint64_t bulk_delete_chunk_keys = 1000)
{
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0};
    config.gc_shards = gc_shards;
    config.gc_bulk_delete_chunk_keys = bulk_delete_chunk_keys;
    /// Requests in issue order on the round thread.
    config.gc_io_concurrency = 1;
    return Pool::open(backend, config);
}

/// `count` dropped parts of one blob each in namespace `ns`.
void seedGarbageIn(const PoolPtr & store, const String & ns, size_t count)
{
    for (size_t i = 0; i < count; ++i)
    {
        const String ref = fmt::format("garbage_{}_{}_0", i, i);
        publishPart(store, ns, ref, fmt::format("{}-garbage-{}", ns, i));
        store->dropRef(RootNamespace{ns}, ref);
    }
    store->renewWatermarkOnce();
}

const UInt128 kProgressGcId = 0x51;

}

/// The ref intake shows namespaces finished of the namespaces it walks, advancing as each walk ends.
TEST(CASGCLiveState, RefIntakeShowsNamespacesFinished)
{
    auto backend = std::make_shared<DB::Cas::tests::CountingBackend>();
    auto store = openProgressPool(backend, 1);
    for (const char * ns : {"srv1/a", "srv1/b", "srv1/c", "srv1/d"})
        seedGarbageIn(store, ns, 3);

    ProgressRecorder recorder(*backend);
    Gc gc(store, kProgressGcId);
    gc.setLivePublisher(&recorder);
    ASSERT_FALSE(DB::Cas::tests::runRegularRoundReclaiming(gc).deferred);

    const auto intake = recorder.of(gcPhaseName(GcPhase::ReadRefChanges));
    ASSERT_FALSE(intake.empty());
    expectMonotoneProgress(intake);
    const UInt64 total = intake.front().total.value_or(0);
    EXPECT_GE(total, 4u);
    EXPECT_EQ(intake.back().done, total);
    EXPECT_TRUE(std::any_of(intake.begin(), intake.end(), [&](const auto & p) { return *p.done > 0 && *p.done < total; }))
        << "no publication between the first and the last namespace";
    EXPECT_GT(keyOf(intake.back(), GcKey::ref_logs_applied), 0u);
    EXPECT_LE(recorder.requestFree(gcPhaseName(GcPhase::ReadRefChanges)), 1u);
}

/// The reduce shows shards finished of `gc_shards`; shards it only carries are published with the next one it
/// reduces, or once at the end.
TEST(CASGCLiveState, ReduceShowsShardsAndBatchesPureCarries)
{
    constexpr uint64_t kShards = 64;
    auto backend = std::make_shared<DB::Cas::tests::CountingBackend>();
    auto store = openProgressPool(backend, kShards);
    seedGarbageIn(store, "srv1/tbl", 3);

    ProgressRecorder recorder(*backend);
    Gc gc(store, kProgressGcId);
    gc.setLivePublisher(&recorder);
    ASSERT_FALSE(DB::Cas::tests::runRegularRoundReclaiming(gc).deferred);

    const auto reduce = recorder.of(gcPhaseName(GcPhase::ReduceBlobReferences));
    ASSERT_FALSE(reduce.empty());
    expectMonotoneProgress(reduce);
    EXPECT_EQ(reduce.front().total, kShards);
    EXPECT_EQ(reduce.back().done, kShards);
    const UInt64 carried = keyOf(reduce.back(), GcKey::gc_shards_carried);
    ASSERT_GT(carried, 0u);
    ASSERT_LT(carried, kShards);
    const UInt64 reduced = kShards - carried;
    EXPECT_LE(reduce.size(), reduced + 1) << "a carried shard was published on its own";
    EXPECT_LE(recorder.requestFree(gcPhaseName(GcPhase::ReduceBlobReferences)), 1u);
    EXPECT_GT(keyOf(reduce.back(), GcKey::blobs_newly_condemned), 0u);
}

/// The pending deletes show deletes answered of deletes decided, advancing per shard batch.
TEST(CASGCLiveState, PendingDeletesShowAnsweredOfDecided)
{
    auto backend = std::make_shared<DB::Cas::tests::CountingBackend>();
    auto store = openProgressPool(backend, 4);
    seedGarbageIn(store, "srv1/tbl", 16);

    ProgressRecorder recorder(*backend);
    Gc gc(store, kProgressGcId);
    gc.setLivePublisher(&recorder);
    RoundReport deleting;
    for (int i = 0; i < 8 && deleting.bodies_deleted == 0; ++i)
    {
        recorder.clear();
        deleting = DB::Cas::tests::runRegularRoundReclaiming(gc);
        store->renewWatermarkOnce();
    }
    ASSERT_GT(deleting.bodies_deleted, 1u) << "no round deleted bodies within eight rounds";

    const auto deletes = recorder.of(gcPhaseName(GcPhase::DeleteScheduledBlobs));
    ASSERT_GT(deletes.size(), 1u) << "the deletes of one round came in one batch";
    expectMonotoneProgress(deletes);
    EXPECT_EQ(deletes.front().total, deleting.bodies_deleted);
    EXPECT_EQ(deletes.back().done, deleting.bodies_deleted);
    EXPECT_LT(*deletes.front().done, deleting.bodies_deleted);
    EXPECT_EQ(keyOf(deletes.back(), GcKey::blob_deletes_answered), deleting.bodies_deleted);
    EXPECT_NO_THROW(keyOf(deletes.back(), GcKey::blob_delete_jobs_scheduled));
    EXPECT_EQ(recorder.requestFree(gcPhaseName(GcPhase::DeleteScheduledBlobs)), 0u);
}

/// The manifest deletes show manifests deleted of manifests released, per chunk.
TEST(CASGCLiveState, ManifestDeletesShowProgressPerChunk)
{
    constexpr uint64_t kChunkKeys = 2;
    auto backend = std::make_shared<DB::Cas::tests::CountingBackend>();
    auto store = openProgressPool(backend, 1, kChunkKeys);
    seedGarbageIn(store, "srv1/tbl", 7);

    ProgressRecorder recorder(*backend);
    Gc gc(store, kProgressGcId);
    gc.setLivePublisher(&recorder);
    RoundReport released;
    for (int i = 0; i < 8 && released.manifests_deleted == 0; ++i)
    {
        recorder.clear();
        released = DB::Cas::tests::runRegularRoundReclaiming(gc);
        store->renewWatermarkOnce();
    }
    ASSERT_GE(released.manifests_deleted, 7u) << "no round deleted the released manifests within eight rounds";

    const auto deletes = recorder.of(gcPhaseName(GcPhase::DeleteRemovedPartManifests));
    expectMonotoneProgress(deletes);
    ASSERT_EQ(deletes.size(), (released.manifests_deleted + kChunkKeys - 1) / kChunkKeys);
    for (size_t i = 0; i < deletes.size(); ++i)
    {
        EXPECT_EQ(deletes[i].total, released.manifests_deleted);
        EXPECT_EQ(deletes[i].done, std::min<UInt64>((i + 1) * kChunkKeys, released.manifests_deleted)) << i;
    }
    EXPECT_EQ(recorder.requestFree(gcPhaseName(GcPhase::DeleteRemovedPartManifests)), 0u);
}

namespace
{

DB::Cas::ManifestRef progressManifestRef(uint64_t seq)
{
    return DB::Cas::ManifestRef{.writer_epoch = 1, .build_sequence = seq, .manifest_ordinal = 1};
}

/// Two committed ref logs below a checkpoint in `ns`: a folding round may delete both.
void seedTwoCoveredRefLogs(DB::Cas::Backend & backend, const Layout & layout, const RootNamespace & ns)
{
    using namespace DB::Cas::tests;
    fixture::admitLive(backend, layout, ns);
    const ManifestRef r1 = progressManifestRef(1);
    const ManifestRef r2 = progressManifestRef(2);
    const ManifestRef r3 = progressManifestRef(3);
    writeManifestRaw(backend, layout, ns, r1, {blobEntryFor("a", DB::UInt128(1))});
    writeManifestRaw(backend, layout, ns, r2, {blobEntryFor("b", DB::UInt128(2))});
    writeManifestRaw(backend, layout, ns, r3, {blobEntryFor("c", DB::UInt128(3))});
    publishCommittedTransition(backend, layout, ns, "t1", std::nullopt, r1);
    publishCommittedTransition(backend, layout, ns, "t2", std::nullopt, r2);
    const uint64_t v3 = publishCommittedTransition(backend, layout, ns, "t3", std::nullopt, r3);
    writeRefSnapshotRaw(backend, layout,
        minimalLiveSnapshot(ns.string(), RefTxnId{1, v3},
            {committedRow("t1", r1), committedRow("t2", r2), committedRow("t3", r3)}));
    replaceRecoverableCkptForRawFixture(backend, layout, ns, RefCkpt{
        .life_epoch = 1,
        .committed_through = RefTxnId{1, v3},
        .checkpoint_snapshot_id = RefTxnId{1, v3},
        .last_epoch_seal = std::nullopt,
    });
}

}

/// The folded ref object cleanup shows namespaces finished of namespaces planned, and objects deleted per chunk.
TEST(CASGCLiveState, RefObjectCleanupShowsNamespacesAndChunks)
{
    auto backend = std::make_shared<DB::Cas::tests::CountingBackend>();
    auto store = openProgressPool(backend, 1, /*bulk_delete_chunk_keys=*/1);
    const Layout & layout = store->layout();
    seedTwoCoveredRefLogs(*backend, layout, RootNamespace{"00/aa@cas@"});
    seedTwoCoveredRefLogs(*backend, layout, RootNamespace{"00/bb@cas@"});

    ProgressRecorder recorder(*backend);
    Gc gc(store, kProgressGcId);
    gc.setLivePublisher(&recorder);
    ASSERT_TRUE(DB::Cas::tests::runRegularRoundReclaiming(gc).acquired_lease);

    const auto cleanup = recorder.of(gcPhaseName(GcPhase::DeleteFoldedRefObjects));
    expectMonotoneProgress(cleanup);
    ASSERT_EQ(cleanup.size(), 4u) << "one publication per deleted chunk of one key";
    for (size_t i = 0; i < cleanup.size(); ++i)
    {
        EXPECT_EQ(cleanup[i].total, 2u) << i;
        EXPECT_EQ(cleanup[i].done, i < 2 ? 0u : 1u) << "a namespace counts once its last chunk is gone; #" << i;
        EXPECT_EQ(keyOf(cleanup[i], GcKey::ref_objects_deleted), i + 1) << i;
    }
    EXPECT_EQ(recorder.requestFree(gcPhaseName(GcPhase::DeleteFoldedRefObjects)), 0u);
}

/// Every key a phase publishes is a metric of the phase's `system.cas_gc_log` row or a counter of the `RoundFinish`
/// row, and no phase publishes without having started.
TEST(CASGCLiveState, LiveKeysAreTheLogRowsMetricsOrRoundCounters)
{
    auto backend = std::make_shared<DB::Cas::tests::CountingBackend>();
    auto store = openProgressPool(backend, 4, /*bulk_delete_chunk_keys=*/2);
    seedGarbageIn(store, "srv1/a", 8);
    seedGarbageIn(store, "srv1/b", 8);

    ProgressRecorder recorder(*backend);
    Gc gc(store, kProgressGcId);
    gc.setLivePublisher(&recorder);
    std::vector<GcPhaseRecord> rows;
    gc.setPhaseSink([&](const GcPhaseRecord & r) { rows.push_back(r); });
    for (int i = 0; i < 6; ++i)
    {
        (void)DB::Cas::tests::runRegularRoundReclaiming(gc);
        store->renewWatermarkOnce();
    }

    std::set<String> published_phases;
    for (const auto & p : recorder.publications)
    {
        ASSERT_FALSE(p.phase.empty()) << "a publication outside a phase";
        published_phases.insert(p.phase);
        ASSERT_TRUE(kLivePhaseKeys.contains(p.phase)) << p.phase;
        for (const auto & [key, value] : p.keys)
            EXPECT_TRUE(kLivePhaseKeys.at(p.phase).contains(key)) << p.phase << " " << key;
    }
    for (const auto & [phase, keys] : kLivePhaseKeys)
    {
        if (!published_phases.contains(phase))
            continue;
        const auto row = std::find_if(rows.begin(), rows.end(), [&](const GcPhaseRecord & r) { return r.phase == phase; });
        ASSERT_NE(row, rows.end()) << phase;
        for (const String & key : keys)
            EXPECT_NE(row->metrics.contains(key), kLiveRoundCounterKeys.contains(key)) << phase << " " << key;
    }
    for (const char * phase : {gcPhaseName(GcPhase::PlanFold), gcPhaseName(GcPhase::ReadRefChanges), gcPhaseName(GcPhase::ReduceBlobReferences), gcPhaseName(GcPhase::DeleteScheduledBlobs), gcPhaseName(GcPhase::DeleteRemovedPartManifests),
                               gcPhaseName(GcPhase::DeleteRemovedNamespaceObjects)})
        EXPECT_TRUE(published_phases.contains(phase)) << phase;
}

namespace
{

/// Calls `probe` before every read, `HEAD`, `LIST`, write and delete, on the thread that issues it.
class ProbeBackend : public InMemoryBackend
{
public:
    using InMemoryBackend::list;

    std::optional<Raw> read(const String & key, TransportAccess & access) override
    {
        runProbe();
        return InMemoryBackend::read(key, access);
    }

    std::optional<RawMeta> head(const String & key, TransportAccess & access) override
    {
        runProbe();
        return InMemoryBackend::head(key, access);
    }

    RawListPage list(const String & prefix, const String & cursor, size_t limit, TransportAccess & access) override
    {
        runProbe();
        return InMemoryBackend::list(prefix, cursor, limit, access);
    }

    RawRemoval remove(const String & key, const String & expected_value, TransportAccess & access) override
    {
        runProbe();
        return InMemoryBackend::remove(key, expected_value, access);
    }

    void removeManyWriteOnce(const std::vector<WriteOnceKey> & keys, TransportAccess & access) override
    {
        runProbe();
        InMemoryBackend::removeManyWriteOnce(keys, access);
    }

    std::expected<String, RawConflict> write(const String & key, const String & bytes, const std::optional<String> & expected_value,
                                             TransportAccess & access) override
    {
        runProbe();
        return InMemoryBackend::write(key, bytes, expected_value, access);
    }

    void setProbe(std::function<void()> probe_)
    {
        std::lock_guard lock(probe_mutex);
        probe = std::move(probe_);
    }

private:
    void runProbe()
    {
        std::function<void()> current;
        {
            std::lock_guard lock(probe_mutex);
            current = probe;
        }
        if (current)
            current();
    }

    std::mutex probe_mutex;
    std::function<void()> probe;
};

/// States read from a scheduler, by the probes of its requests and by a polling thread.
struct LiveStateSamples
{
    /// Bounds what a polling thread keeps.
    static constexpr size_t kMaxPolled = 100000;

    std::mutex mutex;
    /// Taken on the round's own thread, so which phases they cover does not depend on scheduling.
    std::vector<GcLiveState> samples;
    std::vector<GcLiveState> polled;

    void take(const CasGcScheduler & scheduler)
    {
        GcLiveState s = scheduler.liveState();
        std::lock_guard lock(mutex);
        samples.push_back(std::move(s));
    }

    void poll(const CasGcScheduler & scheduler)
    {
        GcLiveState s = scheduler.liveState();
        std::lock_guard lock(mutex);
        if (polled.size() < kMaxPolled)
            polled.push_back(std::move(s));
    }
};

}

/// While a round runs, the table shows the phase's progress and its live keys.
TEST(CASGCLiveState, ProgressShowsInTheTableRow)
{
    constexpr uint64_t kShards = 4;
    auto backend = std::make_shared<ProbeBackend>();
    auto store = openProgressPool(backend, kShards);
    seedGarbageIn(store, "srv1/tbl", kSeededBlobs);

    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca");
    LiveStateSamples samples;
    backend->setProbe([&] { samples.take(sched); });
    SCOPE_EXIT({ backend->setProbe({}); });
    ASSERT_FALSE(sched.runOneRoundNow(Rec::Trigger::Manual).deferred);
    backend->setProbe({});

    std::optional<std::map<String, DB::Field>> mid_reduce;
    for (const GcLiveState & s : samples.samples)
    {
        if (s.phase.name != gcPhaseName(GcPhase::ReduceBlobReferences) || !s.phase.work_done || *s.phase.work_done == 0 || *s.phase.work_done == kShards)
            continue;
        mid_reduce = tableRow("ca", s);
        break;
    }
    ASSERT_TRUE(mid_reduce.has_value()) << "no request of the reduce came after a shard and before the last one";
    EXPECT_EQ(mid_reduce->at("state"), DB::Field(static_cast<Int8>(State::Running)));
    EXPECT_EQ(mid_reduce->at("phase"), DB::Field(gcPhaseName(GcPhase::ReduceBlobReferences)));
    EXPECT_EQ(mid_reduce->at("phase_work_total"), DB::Field(kShards));
    ASSERT_FALSE(mid_reduce->at("phase_work_done").isNull());
    EXPECT_GT(mid_reduce->at("phase_work_done").safeGet<UInt64>(), 0u);
    std::set<String> keys;
    for (const DB::Field & entry : mid_reduce->at("phase_metrics").safeGet<DB::Map>())
        keys.insert(entry.safeGet<DB::Tuple>().at(0).safeGet<String>());
    /// The reduce publishes none of its live keys.
    EXPECT_EQ(keys, std::set<String>{});

    /// The intake publishes one of its three live keys.
    std::optional<std::map<String, DB::Field>> intake;
    for (const GcLiveState & s : samples.samples)
        if (s.phase.name == gcPhaseName(GcPhase::ReadRefChanges) && !s.phase.keys.empty())
            intake = tableRow("ca", s);
    ASSERT_TRUE(intake.has_value()) << "no request of the intake came after it showed its keys";
    std::set<String> intake_keys;
    for (const DB::Field & entry : intake->at("phase_metrics").safeGet<DB::Map>())
        intake_keys.insert(entry.safeGet<DB::Tuple>().at(0).safeGet<String>());
    EXPECT_EQ(intake_keys, std::set<String>{"ref_logs_applied"});

    EXPECT_TRUE(tableRow("ca", sched.liveState()).at("phase_work_done").isNull()) << "progress outlived the round";
}

namespace
{

GcPhase phaseNamed(const String & name)
{
    for (const GcRoundKind kind : {GcRoundKind::Folding, GcRoundKind::Rebuild})
        for (const GcPhase phase : gcRoundPhases(kind))
            if (name == gcPhaseName(phase))
                return phase;
    ADD_FAILURE() << "no phase is named " << name;
    return GcPhase::AcquireLease;
}

}

/// `phase_number` is the place of the phase in the list of its round kind and `phases_in_round` the length of that
/// list, so a folding round and a rebuild number the same phase differently. Between phases `phase_number` is 0 and
/// `phases_in_round` stays: it belongs to the round.
TEST(CASGCLiveState, PhaseNumberCountsInTheListOfTheRoundKind)
{
    auto backend = std::make_shared<ProbeBackend>();
    auto store = openProgressPool(backend, 2);
    seedGarbageIn(store, "srv1/tbl", kSeededBlobs);

    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger(), getContext().context);
    LiveStateSamples samples;
    backend->setProbe([&] { samples.take(sched); });
    SCOPE_EXIT({ backend->setProbe({}); });
    ASSERT_FALSE(sched.runOneRoundNow(Rec::Trigger::Manual).deferred);
    sched.start();
    (void)sched.queueRebuild(/*force*/ true);
    ASSERT_TRUE(sink.waitForFinishRows(2));
    sched.stop("test");
    backend->setProbe({});

    std::set<std::tuple<GcRoundKind, String, UInt64, UInt64>> seen;
    std::set<GcRoundKind> seen_between_phases;
    for (const GcLiveState & s : samples.samples)
    {
        if (!s.attempt_in_flight)
            continue;
        const auto row = tableRow("ca", s);
        const UInt64 number = row.at("phase_number").safeGet<UInt64>();
        const UInt64 phases = row.at("phases_in_round").safeGet<UInt64>();
        const GcRoundKind kind = s.trigger == Rec::Trigger::Rebuild ? GcRoundKind::Rebuild : GcRoundKind::Folding;
        if (s.phase.name.empty())
        {
            EXPECT_EQ(number, 0u);
            EXPECT_EQ(phases, gcRoundPhases(kind).size()) << "between phases";
            seen_between_phases.insert(kind);
            continue;
        }
        EXPECT_EQ(number, gcPhaseNumber(phaseNamed(s.phase.name), kind)) << s.phase.name;
        EXPECT_EQ(phases, gcRoundPhases(kind).size()) << s.phase.name;
        seen.emplace(kind, s.phase.name, number, phases);
    }
    EXPECT_TRUE(seen.contains({GcRoundKind::Folding, "ReduceBlobReferences", 10, 19}));
    EXPECT_TRUE(seen.contains({GcRoundKind::Folding, "WriteFoldSeal", 11, 19}));
    EXPECT_TRUE(seen.contains({GcRoundKind::Rebuild, "ReplayOwners", 3, 7}));
    EXPECT_TRUE(seen.contains({GcRoundKind::Rebuild, "WriteFoldSeal", 5, 7}));
    EXPECT_EQ(seen_between_phases, (std::set<GcRoundKind>{GcRoundKind::Folding, GcRoundKind::Rebuild}))
        << "no request of a round came between two of its phases";
}

/// A reader never sees one phase's progress under another phase's name: whenever a total is known `done` is
/// within it, and the keys belong to the named phase. A polling thread reads concurrently with the round to
/// catch a torn state; the probes on the round's own requests guarantee which phases are covered.
TEST(CASGCLiveState, PhaseResetIsAtomic)
{
    auto backend = std::make_shared<ProbeBackend>();
    auto store = openProgressPool(backend, 4, /*bulk_delete_chunk_keys=*/2);
    seedGarbageIn(store, "srv1/a", 16);
    seedGarbageIn(store, "srv1/b", 16);

    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca");
    LiveStateSamples samples;
    backend->setProbe([&] { samples.take(sched); });
    std::atomic<bool> stop_polling{false};
    std::thread poller([&]
    {
        while (!stop_polling)
        {
            samples.poll(sched);
            std::this_thread::yield();
        }
    });
    SCOPE_EXIT({
        stop_polling = true;
        if (poller.joinable())
            poller.join();
        backend->setProbe({});
    });
    for (int i = 0; i < 6; ++i)
    {
        (void)sched.runOneRoundNow(Rec::Trigger::Manual);
        store->renewWatermarkOnce();
    }
    stop_polling = true;
    poller.join();
    backend->setProbe({});

    const auto expect_consistent = [](const GcLiveState & s)
    {
        const GcLivePhase & phase = s.phase;
        if (phase.name.empty())
        {
            EXPECT_FALSE(phase.work_done.has_value());
            EXPECT_FALSE(phase.work_total.has_value());
            EXPECT_TRUE(phase.keys.empty());
            return;
        }
        if (phase.work_done && phase.work_total)
            EXPECT_LE(*phase.work_done, *phase.work_total) << phase.name;
        const auto kind = magic_enum::enum_cast<GcPhase>(phase.name);
        ASSERT_TRUE(kind.has_value()) << phase.name;
        const auto published = gcPublishedPhaseKeys(*kind);
        for (const auto & [key, value] : phase.keys)
            EXPECT_TRUE(std::find(published.begin(), published.end(), key) != published.end())
                << "phase " << phase.name << " shows key " << key;
    };
    for (const GcLiveState & s : samples.polled)
        expect_consistent(s);

    std::set<String> phases_with_progress;
    for (const GcLiveState & s : samples.samples)
    {
        expect_consistent(s);
        if (!s.phase.name.empty() && (s.phase.work_done || !s.phase.keys.empty()))
            phases_with_progress.insert(s.phase.name);
    }
    for (const GcPhase phase : {GcPhase::PlanFold, GcPhase::ReadRefChanges, GcPhase::ReduceBlobReferences, GcPhase::DeleteScheduledBlobs,
                                GcPhase::DeleteRemovedPartManifests, GcPhase::CommitRound})
        EXPECT_TRUE(phases_with_progress.contains(gcPhaseName(phase))) << "no request of the round sampled " << gcPhaseName(phase)
                                                                        << " with progress";
}

namespace
{

/// The leader sightings a `Gc` shows, in order.
struct LeaderRecorder : GcLivePublisher
{
    struct Sighting
    {
        UInt128 owner;
        std::optional<std::chrono::system_clock::time_point> last_progress;
    };

    void phaseStarted(GcPhase, GcRoundKind) override {}
    void phaseEnded() noexcept override {}
    void roundNumberKnown(UInt64) noexcept override {}
    void phaseProgress(std::optional<UInt64>, std::optional<UInt64>,
                       std::initializer_list<std::pair<std::string_view, UInt64>>) noexcept override {}
    void leaderObserved(UInt128 owner, std::optional<std::chrono::system_clock::time_point> last_progress) noexcept override
    {
        sightings.push_back({owner, last_progress});
    }

    const Sighting & last() const
    {
        if (sightings.empty())
            throw std::runtime_error("no leader sighting");
        return sightings.back();
    }

    std::vector<Sighting> sightings;
};

const UInt128 kLeaderA = 0xA1;
const UInt128 kFollowerB = 0xB2;
const UInt128 kDeposedC = 0xC3;

PoolPtr openLeasePool(const std::shared_ptr<DB::Cas::Backend> & backend)
{
    return Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
}

/// A loop tick, which may steal a frozen lease.
RoundReport tick(Gc & gc)
{
    return gc.runRegularRound({}, /*allow_steal=*/true);
}

/// A manual round, which never steals.
RoundReport manual(Gc & gc)
{
    return gc.runRegularRound({}, /*allow_steal=*/false);
}

}

/// A follower shows the leader's id, and once the leader renewed between two of its ticks, when it saw that.
TEST(CASGCLiveState, FollowerSeesTheLeader)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openFoldingPool(backend);

    CasGcScheduler leader(store, kRequestedRoundsOnly, "test::leader", "ca");
    RowSink sink;
    CasGcScheduler follower(store, kRequestedRoundsOnly, "test::follower", "ca", sink.logger());
    ASSERT_TRUE(leader.runOneRoundNow(Rec::Trigger::Manual).acquired_lease);
    const String leader_id = leader.liveState().gc_id;

    follower.start();
    follower.requestRoundSoon();
    ASSERT_TRUE(sink.waitForFinishRows(1));
    const GcLiveState first = follower.liveState();
    EXPECT_EQ(first.state, State::Follower);
    EXPECT_EQ(first.leader_gc_id, leader_id);
    EXPECT_TRUE(first.gc_round_attempt_id.empty());
    EXPECT_FALSE(first.leader_last_progress_time.has_value()) << "one sighting shows no progress";
    ASSERT_TRUE(first.last_tick_time.has_value());

    ASSERT_TRUE(leader.runOneRoundNow(Rec::Trigger::Manual).acquired_lease);
    follower.requestRoundSoon();
    ASSERT_TRUE(sink.waitForFinishRows(2));
    const GcLiveState second = follower.liveState();
    EXPECT_EQ(second.state, State::Follower);
    EXPECT_EQ(second.leader_gc_id, leader_id);
    EXPECT_TRUE(second.gc_round_attempt_id.empty());
    ASSERT_TRUE(second.leader_last_progress_time.has_value());
    EXPECT_GE(*second.leader_last_progress_time, *first.last_tick_time);
    const auto row = tableRow("ca", second);
    EXPECT_EQ(row.at("leader_gc_id"), DB::Field(leader_id));
    EXPECT_FALSE(row.at("leader_last_progress_time").isNull());
    follower.stop("test");
}

/// After a steal the follower shows itself as the leader, with no progress stamp until it saw its own lease twice.
TEST(CASGCLiveState, ProgressStampResetsWhenTheLeaderChanges)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openLeasePool(backend);
    Gc leader(store, kLeaderA);
    Gc follower(store, kFollowerB);
    LeaderRecorder recorder;
    follower.setLivePublisher(&recorder);

    ASSERT_TRUE(tick(leader).acquired_lease);
    ASSERT_FALSE(tick(follower).acquired_lease);
    ASSERT_TRUE(tick(leader).acquired_lease);
    ASSERT_FALSE(tick(follower).acquired_lease);
    EXPECT_EQ(recorder.last().owner, kLeaderA);
    ASSERT_TRUE(recorder.last().last_progress.has_value()) << "the leader renewed between two sightings";

    /// The leader stops: the lease the follower just saw stays frozen, so its next tick steals.
    ASSERT_TRUE(tick(follower).acquired_lease);
    EXPECT_EQ(recorder.last().owner, kFollowerB);
    EXPECT_FALSE(recorder.last().last_progress.has_value()) << "the stamp of the previous owner survived the steal";

    ASSERT_TRUE(tick(follower).acquired_lease);
    EXPECT_EQ(recorder.last().owner, kFollowerB);
    EXPECT_TRUE(recorder.last().last_progress.has_value());
}

/// A heartbeat written under another name than the lease owner's does not move the stamp; one under the owner's does.
TEST(CASGCLiveState, DeposedLeadersHeartbeatIsNotProgress)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openLeasePool(backend);
    Gc leader(store, kLeaderA);
    Gc follower(store, kFollowerB);
    LeaderRecorder recorder;
    follower.setLivePublisher(&recorder);

    ASSERT_TRUE(tick(leader).acquired_lease);
    Gc::pulseHeartbeat(*store, kDeposedC);
    ASSERT_FALSE(tick(follower).acquired_lease);
    for (int i = 0; i < 2; ++i)
    {
        Gc::pulseHeartbeat(*store, kDeposedC);
        ASSERT_FALSE(tick(follower).acquired_lease) << "a moving heartbeat keeps the lease from being stolen";
        EXPECT_EQ(recorder.last().owner, kLeaderA);
        EXPECT_FALSE(recorder.last().last_progress.has_value()) << "tick " << i;
    }

    /// The control: the same pulses under the lease owner's name are progress.
    Gc::pulseHeartbeat(*store, kLeaderA);
    ASSERT_FALSE(tick(follower).acquired_lease);
    EXPECT_FALSE(recorder.last().last_progress.has_value()) << "the heartbeat changed owner; that is not progress";
    Gc::pulseHeartbeat(*store, kLeaderA);
    ASSERT_FALSE(tick(follower).acquired_lease);
    EXPECT_EQ(recorder.last().owner, kLeaderA);
    EXPECT_TRUE(recorder.last().last_progress.has_value());
}

/// A manual round between two loop ticks takes its own sighting and does not change the tick that steals.
TEST(CASGCLiveState, ManualRoundDoesNotChangeStealObservations)
{
    const auto steal_tick = [](bool manual_between_ticks, size_t & manual_sightings)
    {
        auto backend = std::make_shared<InMemoryBackend>();
        auto store = openLeasePool(backend);
        Gc leader(store, kLeaderA);
        Gc follower(store, kFollowerB);
        LeaderRecorder recorder;
        follower.setLivePublisher(&recorder);
        if (!tick(leader).acquired_lease)
            throw std::runtime_error("the leader did not acquire a free lease");
        for (int i = 1; i <= 4; ++i)
        {
            if (tick(follower).acquired_lease)
                return i;
            if (manual_between_ticks)
            {
                const size_t before = recorder.sightings.size();
                if (manual(follower).acquired_lease)
                    throw std::runtime_error("a manual round stole the lease");
                manual_sightings += recorder.sightings.size() - before;
            }
        }
        return 0;
    };
    size_t control_sightings = 0;
    size_t manual_sightings = 0;
    const int without_manual = steal_tick(false, control_sightings);
    const int with_manual = steal_tick(true, manual_sightings);
    EXPECT_EQ(without_manual, 2);
    EXPECT_EQ(with_manual, without_manual);
    EXPECT_GT(manual_sightings, 0u) << "the manual round took no sighting";
}

/// While a round attempt runs, scheduled or manual, there is no next tick to show.
TEST(CASGCLiveState, NoNextTickTimeWhileRunning)
{
    auto backend = std::make_shared<DB::Cas::tests::GetHookBackend>();
    auto store = openFoldingPool(backend);
    seedGarbageBlobs(store, 4);

    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger(), getContext().context);
    backend->holdGet(isManifestKey);
    SCOPE_EXIT({ backend->releaseHeldGet(); });
    sched.start();
    sched.requestRoundSoon();
    backend->waitForHeldGet();

    const GcLiveState scheduled = sched.liveState();
    ASSERT_EQ(scheduled.state, State::Running);
    EXPECT_FALSE(scheduled.next_tick_time.has_value());
    EXPECT_TRUE(tableRow("ca", scheduled).at("next_tick_time").isNull());
    backend->releaseHeldGet();
    ASSERT_TRUE(sink.waitForFinishRows(1));
    EXPECT_TRUE(sched.liveState().next_tick_time.has_value());

    backend->holdGet(isGcStateKey);
    auto round = std::async(std::launch::async, [&] { return sched.runOneRoundNow(Rec::Trigger::Manual); });
    backend->waitForHeldGet();
    const GcLiveState manual = sched.liveState();
    ASSERT_EQ(manual.state, State::Running);
    EXPECT_FALSE(manual.next_tick_time.has_value());
    backend->releaseHeldGet();
    EXPECT_TRUE(round.get().acquired_lease);
    EXPECT_TRUE(sched.liveState().next_tick_time.has_value());
    sched.stop("test");
}

namespace
{

const std::vector<String> kStatisticsCountColumns = {
    "namespaces_live", "namespaces_creating", "namespaces_removing", "namespaces_stuck_removing", "namespaces_removing_oldest_age_rounds", "namespaces_held",
    "server_roots_live", "server_roots_fenced", "ref_log_objects", "blobs_condemned", "blobs_condemned_stored_bytes",
    "blobs_condemned_oldest_age_rounds", "blobs_referenced", "blob_references",
    "blobs_referenced_payload_bytes", "blob_references_payload_bytes", "manifests_owned", "manifests_owned_stored_bytes",
    "inline_files", "inline_payload_bytes"};

DB::Cas::FoldStatsHead statisticsHead()
{
    DB::Cas::FoldStatsHead head;
    head.generation = 9;
    head.round = 20;
    head.written_at_ms = 1'700'000'123'456;
    head.gc_id = DB::Cas::hexToU128("00000000000000000000000000000abc");
    head.server_root_id = "root-of-the-leader";
    head.namespaces_live = 5;
    head.blobs_condemned = 0;
    head.blobs_condemned_stored_bytes = 4096;
    return head;
}

}

TEST(CASGCLiveState, StatisticsColumnsAreNullWithoutAHead)
{
    const auto row = tableRow("ca", GcLiveState{});
    EXPECT_TRUE(row.at("statistics_generation").isNull());
    EXPECT_TRUE(row.at("statistics_time").isNull());
    EXPECT_EQ(row.at("leader_server_root_id"), DB::Field(""));
    for (const String & name : kStatisticsCountColumns)
        EXPECT_TRUE(row.at(name).isNull()) << name;
}

/// An unknown count is `NULL`, never 0; a known 0 stays 0.
TEST(CASGCLiveState, StatisticsColumnsFollowTheHead)
{
    const DB::Cas::FoldStatsHead head = statisticsHead();
    GcLiveState state;
    state.leader_gc_id = DB::Cas::u128ToHex(head.gc_id);
    const auto row = tableRow("ca", state, head);

    EXPECT_EQ(row.at("statistics_generation"), DB::Field(UInt64{9}));
    EXPECT_EQ(row.at("statistics_time"), DB::Field(UInt64{1'700'000'123}));
    EXPECT_EQ(row.at("leader_server_root_id"), DB::Field("root-of-the-leader"));
    EXPECT_EQ(row.at("namespaces_live"), DB::Field(UInt64{5}));
    EXPECT_EQ(row.at("blobs_condemned"), DB::Field(UInt64{0}));
    EXPECT_EQ(row.at("blobs_condemned_stored_bytes"), DB::Field(UInt64{4096}));
    EXPECT_TRUE(row.at("namespaces_creating").isNull());
    EXPECT_TRUE(row.at("blobs_referenced").isNull());
    EXPECT_TRUE(row.at("blobs_condemned_oldest_age_rounds").isNull()) << "no candidate row";
}

/// The eight pool sums are `Nullable(UInt64)` columns: an unset figure is `NULL`, a known zero is 0.
TEST(CASGCLiveState, PayloadSumColumnsKeepUnknownApartFromZero)
{
    const DB::ColumnsDescription description = DB::StorageSystemCasGc::getColumnsDescription();
    DB::Cas::FoldStatsHead head = statisticsHead();
    head.blobs_referenced = 3;
    head.inline_files = 0;
    head.manifests_owned_stored_bytes = 77;
    const auto row = tableRow("ca", GcLiveState{}, head);
    for (const char * name : {"blobs_referenced", "blob_references", "blobs_referenced_payload_bytes", "blob_references_payload_bytes",
                              "manifests_owned", "manifests_owned_stored_bytes", "inline_files", "inline_payload_bytes"})
        EXPECT_EQ(description.get(name).type->getName(), "Nullable(UInt64)") << name;
    EXPECT_EQ(row.at("blobs_referenced"), DB::Field(UInt64{3}));
    EXPECT_EQ(row.at("inline_files"), DB::Field(UInt64{0})) << "a known zero";
    EXPECT_EQ(row.at("manifests_owned_stored_bytes"), DB::Field(UInt64{77}));
    for (const char * unknown : {"blob_references", "blobs_referenced_payload_bytes", "blob_references_payload_bytes",
                                 "manifests_owned", "inline_payload_bytes"})
        EXPECT_TRUE(row.at(unknown).isNull()) << unknown;
}

/// The oldest condemned blob shows as its age in rounds at the round of the statistics, not as its condemn round.
TEST(CASGCLiveState, OldestCondemnedBlobShowsItsAgeInRounds)
{
    DB::Cas::FoldStatsHead head = statisticsHead();
    head.oldest_candidate_condemn_round = 17;
    EXPECT_EQ(tableRow("ca", GcLiveState{}, head).at("blobs_condemned_oldest_age_rounds"), DB::Field(UInt64{3}));
    head.oldest_candidate_condemn_round = head.round;
    EXPECT_EQ(tableRow("ca", GcLiveState{}, head).at("blobs_condemned_oldest_age_rounds"), DB::Field(UInt64{0}));
}

/// The oldest `Removing` namespace shows as its age in rounds at the round of the statistics; unknown stays `NULL`.
TEST(CASGCLiveState, OldestRemovingNamespaceShowsItsAgeInRounds)
{
    DB::Cas::FoldStatsHead head = statisticsHead();
    EXPECT_TRUE(tableRow("ca", GcLiveState{}, head).at("namespaces_removing_oldest_age_rounds").isNull());
    head.oldest_removing_round = 14;
    EXPECT_EQ(tableRow("ca", GcLiveState{}, head).at("namespaces_removing_oldest_age_rounds"), DB::Field(UInt64{6}));
    head.oldest_removing_round = head.round;
    EXPECT_EQ(tableRow("ca", GcLiveState{}, head).at("namespaces_removing_oldest_age_rounds"), DB::Field(UInt64{0}));
}

/// The server root of the leader is shown only when the statistics were written by the leader this server read.
TEST(CASGCLiveState, LeaderServerRootNeedsTheWriterToBeTheLeader)
{
    const DB::Cas::FoldStatsHead head = statisticsHead();
    GcLiveState other_leader;
    other_leader.leader_gc_id = DB::Cas::u128ToHex(DB::Cas::hexToU128("00000000000000000000000000000def"));
    EXPECT_EQ(tableRow("ca", other_leader, head).at("leader_server_root_id"), DB::Field(""));
    EXPECT_EQ(tableRow("ca", GcLiveState{}, head).at("leader_server_root_id"), DB::Field(""));
}

/// The column order, and the types the values do not pin.
TEST(CASGCLiveState, ColumnOrderAndTypes)
{
    const DB::ColumnsDescription description = DB::StorageSystemCasGc::getColumnsDescription();
    std::vector<String> names;
    for (const auto & column : description)
        names.push_back(column.name);
    std::vector<String> expected = {
        "disk_name", "server_root_id", "gc_id", "state", "gc_stopped_since", "is_leader",
        "last_tick_time", "next_tick_time", "leader_gc_id", "leader_server_root_id", "leader_last_progress_time",
        "gc_round_attempt_id", "gc_round_number", "trigger", "query_id", "round_start_time", "round_elapsed_microseconds",
        "phase_number", "phases_in_round", "phase", "phase_elapsed_microseconds", "phase_work_done", "phase_work_total",
        "phase_metrics", "ProfileEvents",
        "last_round_status", "last_round_end_time", "last_round_duration_microseconds", "last_error_code", "last_error",
        "last_success_time", "too_few_changes_rounds",
        "statistics_generation", "statistics_time"};
    expected.insert(expected.end(), kStatisticsCountColumns.begin(), kStatisticsCountColumns.end());
    EXPECT_EQ(names, expected);

    EXPECT_EQ(description.get("gc_stopped_since").type->getName(), "Nullable(DateTime)");
    EXPECT_EQ(description.get("server_root_id").type->getName(), "LowCardinality(String)");
    EXPECT_EQ(description.get("leader_server_root_id").type->getName(), "LowCardinality(String)");
    EXPECT_EQ(description.get("phase_number").type->getName(), "UInt8");
    EXPECT_EQ(description.get("phases_in_round").type->getName(), "UInt8");
    EXPECT_EQ(description.get("last_round_status").type->getName(), "LowCardinality(Nullable(String))");
    EXPECT_EQ(description.get("trigger").type->getName(), "LowCardinality(Nullable(String))");
    EXPECT_EQ(description.get("state").type->getName(),
        "Enum8('Running' = 1, 'Idle' = 2, 'Follower' = 3, 'Stopped' = 4, 'Disabled' = 5)");
}

TEST(CASGCLiveState, EveryStateEnumeratorIsAValueOfTheStateColumn)
{
    DB::Cas::tests::expectEnum8CoversEnumerators<State>(DB::StorageSystemCasGc::getColumnsDescription().get("state").type);
}
