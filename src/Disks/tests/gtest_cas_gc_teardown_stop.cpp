#include <gtest/gtest.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRetry.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasLayout.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcReadAhead.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcScheduler.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasDetachedWork.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/tests/cas_test_helpers.h>
#include <Common/CurrentMetrics.h>
#include <Common/Exception.h>
#include <Common/ProfileEvents.h>
#include <Common/ThreadPool.h>
#include <base/getThreadId.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <vector>

/// A disk's teardown must not wait out a GC round. The pool's teardown flag is the open request
/// plane's fence, so a round in flight is refused at its next request, its next retry sleep or its
/// next streamed refill; the joins stay and the round becomes short. These tests pin the arm, the
/// plane wiring, the sleep wiring, and the scheduler's behaviour around a round that was cut.

namespace DB::ErrorCodes
{
extern const int NETWORK_ERROR;
}

namespace ProfileEvents
{
extern const Event CASGCRoundsCancelled;
}

namespace CurrentMetrics
{
extern const Metric LocalThread;
extern const Metric LocalThreadActive;
extern const Metric LocalThreadScheduled;
}

using namespace DB::Cas;
using DB::Cas::tests::CountingBackend;
using DB::Cas::tests::expectThrowsCode;

namespace
{

PoolPtr openPlainPool(const std::shared_ptr<InMemoryBackend> & backend, PoolConfig config = {})
{
    config.pool_prefix = "p";
    config.server_root_id = "test";
    return Pool::open(backend, config);
}

/// A gate a test opens explicitly, so a thread can be held in flight without a sleep. Bounded, and it
/// names what it waited on: an unbounded wait on a premise that stopped holding hangs the binary.
struct Gate
{
    void wait(std::string_view name)
    {
        std::unique_lock lock(m);
        if (!cv.wait_for(lock, std::chrono::seconds(60), [this] { return open_; }))
            ADD_FAILURE() << "timed out waiting for '" << name << "'";
    }
    void open()
    {
        std::lock_guard lock(m);
        open_ = true;
        cv.notify_all();
    }
    std::mutex m;
    std::condition_variable cv;
    bool open_ = false;
};

/// Opens its gate on every exit from the scope, so a failing assertion cannot strand the thread
/// parked behind it.
struct GateOpenedOnExit
{
    explicit GateOpenedOnExit(Gate & gate_) : gate(gate_) {}
    GateOpenedOnExit(const GateOpenedOnExit &) = delete;
    GateOpenedOnExit & operator=(const GateOpenedOnExit &) = delete;
    ~GateOpenedOnExit() { gate.open(); }
    Gate & gate;
};

/// A real storage over a fresh local object storage, `context == nullptr`: no system log, no
/// scheduler until the first GC entry point creates one.
std::shared_ptr<DB::ContentAddressedMetadataStorage> openTestStorage()
{
    static std::atomic<uint64_t> counter{0};
    const auto scratch = std::filesystem::temp_directory_path()
        / ("cas_gc_teardown_stop_scratch_" + std::to_string(::getpid()) + "_" + std::to_string(counter.fetch_add(1)));
    auto settings = DB::Cas::tests::makeSettingsForTest("test", scratch);
    auto storage = std::make_shared<DB::ContentAddressedMetadataStorage>(
        DB::Cas::tests::makeLocalObjectStorageForTest(), "pool", "srv1", "", nullptr, settings);
    storage->startup();
    return DB::Cas::tests::ownedByDirectory(std::move(storage), scratch);
}

/// Whether thread `tid` of this process is sleeping, from its `/proc` stat line.
bool threadSleeps(uint64_t tid)
{
    std::ifstream stat(fmt::format("/proc/self/task/{}/stat", tid));
    std::string line;
    if (!std::getline(stat, line))
        return false;
    const size_t name_end = line.rfind(')');
    return name_end != std::string::npos && name_end + 2 < line.size() && line[name_end + 2] == 'S';
}

/// Completes the first read of `key`, then withholds its return until released, so the round that
/// issued it is parked with that request already accounted at the backend.
class ParkFirstReadBackend : public CountingBackend
{
public:
    void armParkFirstRead(String key_, std::shared_ptr<Gate> entered_, std::shared_ptr<Gate> release_)
    {
        key = std::move(key_);
        entered = std::move(entered_);
        release = std::move(release_);
        armed.store(true);
    }

    std::optional<Raw> read(const String & read_key, TransportAccess & access) override
    {
        auto result = CountingBackend::read(read_key, access);
        if (read_key == key && armed.exchange(false))
        {
            entered->open();
            release->wait("release");
        }
        return result;
    }

    uint64_t requestsTotal() const { return getTotal() + headTotal() + listTotal() + writeTotal(); }

private:
    String key;
    std::shared_ptr<Gate> entered;
    std::shared_ptr<Gate> release;
    std::atomic<bool> armed{false};
};

/// A thread-safe sink for the scheduler's rows, with a wait that never sleeps.
class RoundLogSink
{
public:
    GcRoundLogger logger()
    {
        return [this](const GcRoundLogRecord & r)
        {
            std::lock_guard lock(mutex);
            records.push_back(r);
            cv.notify_all();
        };
    }

    std::vector<GcRoundLogRecord> all()
    {
        std::lock_guard lock(mutex);
        return records;
    }

    /// The first Finish row at index >= `from`, waiting up to `timeout`; nullopt on timeout.
    std::optional<GcRoundLogRecord> waitForFinish(size_t from, std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(mutex);
        const auto is_finish = [&]
        {
            for (size_t i = from; i < records.size(); ++i)
                if (records[i].event_type == GcRoundLogRecord::EventType::RoundFinish)
                    return true;
            return false;
        };
        if (!cv.wait_for(lock, timeout, is_finish))
            return std::nullopt;
        for (size_t i = from; i < records.size(); ++i)
            if (records[i].event_type == GcRoundLogRecord::EventType::RoundFinish)
                return records[i];
        return std::nullopt;
    }

private:
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<GcRoundLogRecord> records;
};

size_t countStarts(const std::vector<GcRoundLogRecord> & rows)
{
    size_t n = 0;
    for (const auto & r : rows)
        if (r.event_type == GcRoundLogRecord::EventType::RoundStart)
            ++n;
    return n;
}

}

/// The arm is idempotent, observable, and closes the door to new detached work; a drain after an
/// early arm has nothing to wait for.
TEST(CASGCTeardownStop, BeginTeardownIsIdempotentAndRefusesNewDetachedWork)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPlainPool(backend);

    EXPECT_FALSE(store->teardownBegun());
    store->beginTeardown();
    EXPECT_TRUE(store->teardownBegun());
    store->beginTeardown();
    EXPECT_TRUE(store->teardownBegun()) << "a second arm changes nothing";
    EXPECT_TRUE(store->detachedWorkStoppingForTest());

    EXPECT_FALSE(store->tryDispatchDetached([](DetachedStopToken) {}))
        << "no detached task is accepted once teardown began";
    EXPECT_TRUE(store->stopAndDrainDetachedWork(/*deadline_ms=*/1000))
        << "the drain after an early arm finds nothing in flight and returns at once";
}

/// The open plane -- GC, FSCK, the probe -- refuses after the arm, before anything reaches the
/// backend; the mount plane, which the ref-lane drain and the farewell need alive, does not.
TEST(CASGCTeardownStop, OpenPlaneRefusesAfterTeardownBeganAndTheMountPlaneDoesNot)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPlainPool(backend);
    {
        CasOperation op = store->openRequests().admit();
        orThrow(op.create("p/probe", "v", Retry::once()), "create");
    }
    backend->resetCounts();

    store->beginTeardown();

    CasOperation refused = store->openRequests().admit();
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { (void)refused.read("p/probe", Retry::standard()); });
    CasOperation resumed = store->openRequests().resume(/*admitted_generation=*/0);
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { (void)resumed.read("p/probe", Retry::standard()); });
    EXPECT_EQ(backend->getTotal(), 0u) << "a refused admission never reaches the backend";

    CasOperation mount = store->mountRequests().admit();
    ASSERT_TRUE(mount.read("p/probe", Retry::once()).has_value())
        << "the mount plane is not the open plane: teardown's own drain and farewell run on it";
    EXPECT_EQ(backend->getTotal(), 1u);
}

/// `removeManyWriteOnce` -- the verb the CAS GC bulk-delete phases call, and the one an
/// `S3ObjectStorage`-backed pool ultimately dispatches to `removeObjectsIfExistUnderProfile` -- runs on
/// the same open plane as `read` above, so a control-plane bulk delete issued after the disk's shutdown
/// (which arms teardown on this plane before the object storage's own `shutdown()` even runs, see
/// `DiskObjectStorage::shutdown()`) is refused at admission and never reaches the backend at all.
TEST(CASGCTeardownStop, RemoveManyWriteOnceIsRefusedAfterTeardownBeganAndNeverReachesTheBackend)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPlainPool(backend);
    {
        CasOperation op = store->openRequests().admit();
        orThrow(op.create("p/probe", "v", Retry::once()), "create");
    }
    backend->resetCounts();

    store->beginTeardown();

    const Layout layout{"p"};
    const ManifestId manifest_id{RootNamespace{"probe/ns@cas@"},
        ManifestRef{.writer_epoch = 1, .build_sequence = 1, .manifest_ordinal = 1}};

    CasOperation refused = store->openRequests().admit();
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&]
    {
        refused.removeManyWriteOnce({layout.writeOnceManifestKey(manifest_id)}, Retry::standard());
    });
    EXPECT_EQ(backend->deleteTotal(), 0u) << "a refused admission never reaches the backend, not even for one key";
}

/// The open plane's sleep is the interruptible one, in production wiring and after the test seam is
/// cleared. Arming FIRST makes this a wiring test: a predicate `wait_for` whose predicate already
/// holds returns without waiting, so a plane still wired to the plain sleep cannot pass. The deadline
/// is the assertion; no sleep orders any thread.
TEST(CASGCTeardownStop, OpenPlaneSleepReturnsAtOnceOnceTeardownBegan)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPlainPool(backend);
    store->beginTeardown();

    auto paused = std::async(std::launch::async, [&store] { store->openRequests().sleepFor(60'000); });
    ASSERT_EQ(paused.wait_for(std::chrono::seconds(10)), std::future_status::ready)
        << "the open plane's sleep must observe the arm; a plain sleep holds for the full minute";

    /// Clearing the seam must put the interruptible sleep back, not the engine's plain one.
    store->setCasRetrySleepForTest([](uint64_t) {});
    store->setCasRetrySleepForTest({});
    auto paused_again = std::async(std::launch::async, [&store] { store->openRequests().sleepFor(60'000); });
    EXPECT_EQ(paused_again.wait_for(std::chrono::seconds(10)), std::future_status::ready)
        << "resetting the retry-sleep seam left the open plane on the plain sleep";
}

/// A read-ahead worker resumes under the plane's generation and is refused at its first gate; the
/// fold learns it at the take site. An unconsumed future has its exception dropped by the read-ahead's
/// destructor, so the test consumes it.
TEST(CASGCTeardownStop, ReadAheadWorkerIsRefusedAndTheTakeSiteSeesIt)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPlainPool(backend);
    {
        CasOperation op = store->openRequests().admit();
        orThrow(op.create("p/k1", "one", Retry::once()), "create");
    }
    ThreadPool pool{CurrentMetrics::LocalThread, CurrentMetrics::LocalThreadActive,
                    CurrentMetrics::LocalThreadScheduled,
                    /*max_threads*/ 2, /*max_free_threads*/ 2, /*queue_size*/ 0};
    CasOperation op = store->openRequests().admit();
    GcReadAhead reads(op, store->openRequests(), pool, /*concurrency=*/2);

    store->beginTeardown();
    backend->resetCounts();
    reads.hintRead("p/k1");
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { (void)reads.takeRead("p/k1"); });
    EXPECT_EQ(backend->getTotal(), 0u) << "the worker was refused before it reached the backend";
}

/// The defect itself: `shutdown` waits behind `gc_scheduler_mutex`, which a synchronous round holds
/// for its whole duration. After the fix it arms the pool first, the parked round is refused at its
/// next request, and `shutdown` returns. On the old code the arm never lands while the round is
/// parked, which is the assertion that goes red.
TEST(CASGCTeardownStop, ShutdownReturnsWhileASynchronousRoundIsParked)
{
    auto storage = openTestStorage();
    auto pool = storage->poolForTest();
    ASSERT_TRUE(pool);

    auto parked = std::make_shared<Gate>();
    auto release = std::make_shared<Gate>();
    GateOpenedOnExit opener(*release);
    std::mutex rows_mutex;
    std::vector<GcRoundLogRecord> rows;
    storage->setGcRoundRowHookForTest([&](const GcRoundLogRecord & r)
    {
        {
            std::lock_guard lock(rows_mutex);
            rows.push_back(r);
        }
        /// Park on the `AcquireLease` phase row: the round holds `gc_scheduler_mutex` and has more
        /// requests ahead of it.
        if (r.event_type == GcRoundLogRecord::EventType::PhaseFinish && r.phase == gcPhaseName(GcPhase::AcquireLease))
        {
            parked->open();
            release->wait("release");
        }
    });

    auto round = std::async(std::launch::async, [&storage] { storage->runOneGcRoundForTest(); });
    parked->wait("parked");

    auto done = std::async(std::launch::async, [&storage] { storage->shutdown(); });

    /// The state handshake: the arm must land while the round is still parked. Bounded, and its
    /// expiry is the failure on the old code.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!pool->teardownBegun() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    EXPECT_TRUE(pool->teardownBegun()) << "shutdown waited for the round instead of arming the pool first";

    release->open();
    EXPECT_THROW(round.get(), DB::Exception) << "the released round must be refused at its next request";
    EXPECT_EQ(done.wait_for(std::chrono::seconds(30)), std::future_status::ready);

    std::optional<GcRoundLogRecord> finish;
    {
        std::lock_guard lock(rows_mutex);
        for (const auto & r : rows)
            if (r.event_type == GcRoundLogRecord::EventType::RoundFinish)
                finish = r;
    }
    ASSERT_TRUE(finish.has_value());
    EXPECT_EQ(finish->status, GcRoundLogRecord::Status::Cancelled);
}

/// A background round parked inside a request is refused at its NEXT request: nothing new reaches
/// the backend after the arm, the Finish row is `Stopped`, and `stop` returns with nothing in flight.
TEST(CASGCTeardownStop, BackgroundRoundIsCutAtItsNextRequest)
{
    auto backend = std::make_shared<ParkFirstReadBackend>();
    auto store = openPlainPool(backend);
    RoundLogSink sink;
    CasGcScheduler sched(store, std::chrono::seconds(1), "test::gc", "ca", sink.logger());

    auto entered = std::make_shared<Gate>();
    auto release = std::make_shared<Gate>();
    GateOpenedOnExit opener(*release);
    backend->armParkFirstRead(store->layout().gcStateKey(), entered, release);
    sched.start();
    sched.requestRoundSoon();
    entered->wait("entered");

    const uint64_t cancelled_before = ProfileEvents::global_counters[ProfileEvents::CASGCRoundsCancelled];
    store->beginTeardown();
    const uint64_t requests_at_arm = backend->requestsTotal();
    release->open();

    const auto finish = sink.waitForFinish(/*from=*/0, std::chrono::seconds(30));
    ASSERT_TRUE(finish.has_value()) << "the parked round never finished";
    EXPECT_EQ(finish->status, GcRoundLogRecord::Status::Cancelled);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASGCRoundsCancelled] - cancelled_before, 1u);
    sched.stop("test");
    EXPECT_TRUE(sched.isQuiescent());
    EXPECT_EQ(backend->requestsTotal(), requests_at_arm)
        << "after the arm no request may reach the backend: the round unwinds at the next gate";
    EXPECT_EQ(countStarts(sink.all()), 1u) << "no further round started after the arm";
}

/// The tick queued behind a manual round must not mint a Start row after the arm: it checks the
/// flag once it holds the round mutex, before it logs anything.
TEST(CASGCTeardownStop, AQueuedScheduledTickEmitsNoStartAfterTeardownBegan)
{
    auto backend = std::make_shared<ParkFirstReadBackend>();
    auto store = openPlainPool(backend);
    RoundLogSink sink;
    /// An hour-long interval: the loop ticks only when asked.
    CasGcScheduler sched(store, std::chrono::seconds(3600), "test::gc", "ca", sink.logger());
    sched.start();

    auto entered = std::make_shared<Gate>();
    auto release = std::make_shared<Gate>();
    GateOpenedOnExit opener(*release);
    backend->armParkFirstRead(store->layout().gcStateKey(), entered, release);
    auto manual = std::async(std::launch::async,
                             [&sched] { return sched.runOneRoundNow(GcRoundLogRecord::Trigger::Manual); });
    entered->wait("entered");

    /// The loop wakes and queues on the round mutex behind the parked manual round.
    sched.requestRoundSoon();
    store->beginTeardown();
    release->open();

    EXPECT_THROW((void)manual.get(), DB::Exception);
    sched.stop("test");
    const auto rows = sink.all();
    EXPECT_EQ(countStarts(rows), 1u) << "the queued tick minted a Start row after teardown began";
}

namespace
{

/// Arms the pool's teardown the first time a chosen prefix is listed, so the stop lands inside the
/// namespace janitor's page rather than in the round's own request chain.
class ArmOnJanitorListBackend : public CountingBackend
{
public:
    RawListPage list(const String & prefix, const String & cursor, size_t limit, TransportAccess & access) override
    {
        auto page = CountingBackend::list(prefix, cursor, limit, access);
        if (!arm_prefix.empty() && prefix == arm_prefix && on_list)
        {
            on_list();
            on_list = {};
        }
        return page;
    }

    String arm_prefix;
    std::function<void()> on_list;
};

}

/// A stop that lands inside advisory work the round swallows is not `Stopped`: the deferred path
/// runs the namespace janitor's page and returns normally, and the janitor turns a refused request
/// into an anomaly. The row is `Deferred`; the round did finish. Pinned so a later change to this
/// behaviour is made on purpose.
TEST(CASGCTeardownStop, AStopInsideTheJanitorPageIsSwallowedAsDeferred)
{
    auto backend = std::make_shared<ArmOnJanitorListBackend>();
    auto store = DB::Cas::tests::openPoolForTest(backend);
    const RootNamespace ns{"00/aa@cas@"};
    const ManifestRef r{.writer_epoch = 1, .build_sequence = 1, .manifest_ordinal = 0xAA};
    DB::Cas::tests::writeBlobBody(*backend, store->layout(), DB::UInt128(1));
    DB::Cas::tests::writeManifestRaw(*backend, store->layout(), ns, r,
                                     {DB::Cas::tests::blobEntryFor("a", DB::UInt128(1))});
    DB::Cas::tests::publishCommittedTransition(*backend, store->layout(), ns, "tbl", std::nullopt, r);

    Gc gc(store, DB::UInt128(0xAB));
    const RoundReport fold_rep = gc.runRegularRound();
    ASSERT_FALSE(fold_rep.deferred) << "the first round folds";

    backend->arm_prefix = store->layout().namespaceRootPrefix();
    backend->on_list = [&store] { store->beginTeardown(); };
    RoundReport rep;
    EXPECT_NO_THROW(rep = gc.runRegularRound()) << "the janitor page swallows the refusal";
    EXPECT_TRUE(store->teardownBegun()) << "sanity: the arm landed inside the round";
    EXPECT_TRUE(rep.deferred) << "an idle second round defers; the stop inside its janitor page is advisory";
}

/// `SYSTEM CAS GC STOP` ends a running rebuild although a `SYSTEM CAS GC RUN` waits behind it while holding
/// `gc_scheduler_mutex`: the stop reaches the scheduler before STOP waits for that mutex, the rebuild ends at its next
/// stop check, the manual round runs, and STOP returns.
TEST(CASGCTeardownStop, StopEndsARebuildThatAManualRoundWaitsBehind)
{
    auto storage = openTestStorage();
    auto parked = std::make_shared<Gate>();
    auto release = std::make_shared<Gate>();
    GateOpenedOnExit opener(*release);
    std::mutex rows_mutex;
    std::vector<GcRoundLogRecord> rows;
    storage->setGcRoundRowHookForTest([&](const GcRoundLogRecord & r)
    {
        {
            std::lock_guard lock(rows_mutex);
            rows.push_back(r);
        }
        if (r.trigger == GcRoundLogRecord::Trigger::Rebuild && r.event_type == GcRoundLogRecord::EventType::RoundStart)
        {
            parked->open();
            release->wait("release");
        }
    });
    storage->gcStart();
    (void)storage->queueGcRebuild(/*force*/ false);
    parked->wait("parked");

    std::atomic<uint64_t> run_tid{0};
    storage->setGcVerbAdmitWindowHookForTest([&run_tid] { run_tid = getThreadId(); });
    auto run = std::async(std::launch::async, [&storage] { return storage->runGarbageCollectionRoundNow(); });
    /// The manual round sleeps once it holds `gc_scheduler_mutex`, on the round mutex the parked rebuild holds.
    const auto run_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while ((run_tid == 0 || !threadSleeps(run_tid)) && std::chrono::steady_clock::now() < run_deadline)
        std::this_thread::yield();
    ASSERT_NE(run_tid.load(), 0u);
    ASSERT_TRUE(threadSleeps(run_tid)) << "the manual round did not block behind the rebuild";

    auto stop = std::async(std::launch::async, [&storage] { storage->gcStop(); });
    const auto stopped = [&storage]
    {
        const auto live = storage->gcLiveState();
        return live && live->gc_stopped_since.has_value();
    };
    const auto stop_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!stopped() && std::chrono::steady_clock::now() < stop_deadline)
        std::this_thread::yield();
    EXPECT_TRUE(stopped()) << "STOP waited for the manual round instead of stopping the rebuild first";

    release->open();
    EXPECT_EQ(stop.wait_for(std::chrono::seconds(60)), std::future_status::ready);
    EXPECT_NO_THROW((void)run.get());
    std::optional<GcRoundLogRecord> rebuild_finish;
    {
        std::lock_guard lock(rows_mutex);
        for (const auto & r : rows)
            if (r.trigger == GcRoundLogRecord::Trigger::Rebuild && r.event_type == GcRoundLogRecord::EventType::RoundFinish)
                rebuild_finish = r;
    }
    ASSERT_TRUE(rebuild_finish.has_value());
    EXPECT_EQ(rebuild_finish->status, GcRoundLogRecord::Status::Cancelled) << rebuild_finish->error;
}

namespace
{

/// Parks every rebuild at its `RoundStart` row and records the rows, so a test holds a rebuild in flight and reads
/// how it ended. The destructor releases the park on every exit from the test. The storage's hook shares the gates and
/// the rows, so a worker released by a failed test still finds them.
struct ParkedRebuild
{
    struct Rows
    {
        std::mutex mutex;
        std::vector<GcRoundLogRecord> rows;
    };

    explicit ParkedRebuild(DB::ContentAddressedMetadataStorage & storage)
    {
        storage.setGcRoundRowHookForTest([parked_ = parked, release_ = release, rows_ = rows](const GcRoundLogRecord & r)
        {
            {
                std::lock_guard lock(rows_->mutex);
                rows_->rows.push_back(r);
            }
            if (r.trigger == GcRoundLogRecord::Trigger::Rebuild && r.event_type == GcRoundLogRecord::EventType::RoundStart)
            {
                parked_->open();
                release_->wait("release");
            }
        });
    }
    ParkedRebuild(const ParkedRebuild &) = delete;
    ParkedRebuild & operator=(const ParkedRebuild &) = delete;
    ~ParkedRebuild() { release->open(); }

    std::optional<GcRoundLogRecord> lastRebuildFinish()
    {
        std::lock_guard lock(rows->mutex);
        std::optional<GcRoundLogRecord> result;
        for (const auto & r : rows->rows)
            if (r.trigger == GcRoundLogRecord::Trigger::Rebuild && r.event_type == GcRoundLogRecord::EventType::RoundFinish)
                result = r;
        return result;
    }

    std::shared_ptr<Gate> parked = std::make_shared<Gate>();
    std::shared_ptr<Gate> release = std::make_shared<Gate>();
    std::shared_ptr<Rows> rows = std::make_shared<Rows>();
};

/// Spins until `predicate` holds or `seconds` pass; returns whether it held.
template <typename Predicate>
bool waitUntil(Predicate && predicate, size_t seconds = 10)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (!predicate() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    return predicate();
}

bool stopTimeIsShown(const std::shared_ptr<DB::ContentAddressedMetadataStorage> & storage)
{
    const auto live = storage->gcLiveState();
    return live && live->gc_stopped_since.has_value();
}

/// Whether the thread whose id is stored in `tid` has been recorded and sleeps.
bool recordedThreadSleeps(const std::atomic<uint64_t> & tid)
{
    return tid.load() != 0 && threadSleeps(tid.load());
}

}

/// A manual round and a START queue behind a running rebuild (the round holds `gc_scheduler_mutex`, START holds
/// `lifecycle_mutex` while it waits for that). STOP must still signal the rebuild before it waits for either.
TEST(CASGCTeardownStop, StopEndsARebuildThatARunAndAStartWaitBehind)
{
    /// Declared so that an early exit opens the gates, then waits for the commands, then destroys the storage, and
    /// only then the state the workers write.
    std::atomic<uint64_t> run_tid{0};
    std::atomic<uint64_t> start_tid{0};
    auto storage = openTestStorage();
    std::future<void> run;
    std::future<void> start;
    std::future<void> stop;
    ParkedRebuild rebuild(*storage);
    storage->gcStart();
    (void)storage->queueGcRebuild(/*force*/ false);
    rebuild.parked->wait("parked");

    storage->setGcVerbAdmitWindowHookForTest([&run_tid] { run_tid = getThreadId(); });
    run = std::async(std::launch::async, [&storage] { (void)storage->runGarbageCollectionRoundNow(); });
    ASSERT_TRUE(waitUntil([&] { return recordedThreadSleeps(run_tid); })) << "the manual round did not block behind the rebuild";
    start = std::async(std::launch::async, [&storage, &start_tid] { start_tid = getThreadId(); storage->gcStart(); });
    ASSERT_TRUE(waitUntil([&] { return recordedThreadSleeps(start_tid); })) << "START did not block behind the manual round";

    stop = std::async(std::launch::async, [&storage] { storage->gcStop(); });
    EXPECT_TRUE(waitUntil([&] { return stopTimeIsShown(storage); }))
        << "STOP waited for the lifecycle commands instead of stopping the rebuild first";

    rebuild.release->open();
    EXPECT_EQ(stop.wait_for(std::chrono::seconds(60)), std::future_status::ready);
    EXPECT_EQ(start.wait_for(std::chrono::seconds(60)), std::future_status::ready);
    EXPECT_EQ(run.wait_for(std::chrono::seconds(60)), std::future_status::ready);
    EXPECT_NO_THROW(stop.get());
    EXPECT_NO_THROW(start.get());
    EXPECT_NO_THROW(run.get());
    const auto finish = rebuild.lastRebuildFinish();
    ASSERT_TRUE(finish.has_value());
    EXPECT_EQ(finish->status, GcRoundLogRecord::Status::Cancelled) << finish->error;
}

/// FSCK holds `lifecycle_mutex` for its whole scan. STOP signals the rebuild at once and returns after the scan.
TEST(CASGCTeardownStop, StopSignalsWhileFsckHoldsTheLifecycleMutex)
{
    /// Declared so that an early exit opens the gates, then waits for the commands, then destroys the storage, and
    /// only then the state the workers use.
    std::atomic<bool> first_check{true};
    auto scan_parked = std::make_shared<Gate>();
    auto scan_release = std::make_shared<Gate>();
    auto storage = openTestStorage();
    std::future<void> fsck;
    std::future<void> stop;
    ParkedRebuild rebuild(*storage);
    GateOpenedOnExit scan_opener(*scan_release);
    storage->gcStart();
    (void)storage->queueGcRebuild(/*force*/ false);
    rebuild.parked->wait("parked");

    fsck = std::async(std::launch::async, [&]
    {
        (void)storage->runFsckNow(/*detail=*/false, [&]
        {
            if (first_check.exchange(false))
            {
                scan_parked->open();
                scan_release->wait("scan release");
            }
        });
    });
    scan_parked->wait("scan parked");

    stop = std::async(std::launch::async, [&storage] { storage->gcStop(); });
    EXPECT_TRUE(waitUntil([&] { return stopTimeIsShown(storage); })) << "STOP waited for the scan before it signalled";
    EXPECT_NE(stop.wait_for(std::chrono::milliseconds(0)), std::future_status::ready) << "sanity: STOP returned while the scan holds the lock";

    rebuild.release->open();
    scan_release->open();
    EXPECT_EQ(fsck.wait_for(std::chrono::seconds(60)), std::future_status::ready);
    EXPECT_EQ(stop.wait_for(std::chrono::seconds(60)), std::future_status::ready);
    EXPECT_NO_THROW(fsck.get());
    EXPECT_NO_THROW(stop.get());
    const auto finish = rebuild.lastRebuildFinish();
    ASSERT_TRUE(finish.has_value());
    EXPECT_EQ(finish->status, GcRoundLogRecord::Status::Cancelled) << finish->error;
}

/// A restart between STOP's two signals admits a new rebuild. The signal under `lifecycle_mutex` is what cancels it:
/// STOP then waits behind a manual round that holds `gc_scheduler_mutex`, and the early signal came too soon to reach it.
TEST(CASGCTeardownStop, SecondStopSignalCancelsARoundAdmittedAfterTheFirst)
{
    /// Declared so that an early exit opens the gates, then waits for the commands, then destroys the storage, and
    /// only then the state the workers use.
    std::atomic<bool> first_stop{true};
    std::atomic<uint64_t> run_tid{0};
    auto seam_entered = std::make_shared<Gate>();
    auto seam_release = std::make_shared<Gate>();
    auto storage = openTestStorage();
    std::future<void> run;
    std::future<void> stop;
    ParkedRebuild rebuild(*storage);
    GateOpenedOnExit seam_opener(*seam_release);
    storage->gcStart();

    storage->setGcStopAfterEarlySignalHookForTest([&]
    {
        if (first_stop.exchange(false))
        {
            seam_entered->open();
            seam_release->wait("seam release");
        }
    });
    stop = std::async(std::launch::async, [&storage] { storage->gcStop(); });
    seam_entered->wait("seam entered");

    storage->gcStart();
    (void)storage->queueGcRebuild(/*force*/ false);
    rebuild.parked->wait("parked");
    ASSERT_FALSE(stopTimeIsShown(storage)) << "sanity: the restart did not take effect";

    storage->setGcVerbAdmitWindowHookForTest([&run_tid] { run_tid = getThreadId(); });
    run = std::async(std::launch::async, [&storage] { (void)storage->runGarbageCollectionRoundNow(); });
    ASSERT_TRUE(waitUntil([&] { return recordedThreadSleeps(run_tid); })) << "the manual round did not block behind the rebuild";

    seam_release->open();
    EXPECT_TRUE(waitUntil([&] { return stopTimeIsShown(storage); })) << "STOP's second signal did not reach the admitted rebuild";

    rebuild.release->open();
    EXPECT_EQ(stop.wait_for(std::chrono::seconds(60)), std::future_status::ready);
    EXPECT_EQ(run.wait_for(std::chrono::seconds(60)), std::future_status::ready);
    EXPECT_NO_THROW(stop.get());
    EXPECT_NO_THROW(run.get());
    const auto finish = rebuild.lastRebuildFinish();
    ASSERT_TRUE(finish.has_value());
    EXPECT_EQ(finish->status, GcRoundLogRecord::Status::Cancelled) << finish->error;
}
