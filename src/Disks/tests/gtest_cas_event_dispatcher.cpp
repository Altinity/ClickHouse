#include <gtest/gtest.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasEventDispatcher.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasRefLedger.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasEvent.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/tests/cas_test_helpers.h>

#include <atomic>
#include <chrono>
#include <future>
#include <latch>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace DB::Cas;
using DB::Cas::tests::idOf;
using DB::Cas::tests::u128Of;

namespace
{

/// A single-blob part: upload one blob, stage a one-entry manifest naming it, precommit + promote the
/// ref. Mirrors `publishOneBlobPart` in `gtest_cas_event_log.cpp` so a committed ref exists for
/// `resolveRef` to resolve and emit against.
void publishOneBlobPart(const PoolPtr & s, const String & ns, const String & ref, const String & payload)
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

}

/// Concurrent emitters must be serialized: N threads emit M events each into a sink that appends to a
/// DELIBERATELY UNGUARDED vector. If the dispatcher did not serialize delivery the concurrent
/// `push_back`s would tear the vector (and TSan on that lane would flag the data race); serialized
/// delivery makes the unguarded append correct. The count/uniqueness assertions catch dropped or
/// duplicated events on any lane.
TEST(CASEventDispatcher, SerializesConcurrentEmitters)
{
    EventDispatcher disp;
    std::vector<CasEvent> seen;   /// unguarded on purpose -- the dispatcher is the only serialization
    disp.setSink([&](CasEvent e) { seen.push_back(std::move(e)); });

    constexpr int N = 8;     /// emitter threads
    constexpr int M = 250;   /// emits per thread
    std::latch start{N};     /// release all emitters together to maximize contention on the dispatcher
    std::vector<std::thread> threads;
    threads.reserve(N);
    for (int t = 0; t < N; ++t)
        threads.emplace_back([&, t]
        {
            start.arrive_and_wait();
            for (int m = 0; m < M; ++m)
            {
                CasEvent e;
                classifyEvent(e, CasLogEventType::BlobWrite, CasEventStatus::Ok);
                e.blob_hash = std::to_string(t * M + m);
                disp.emit(std::move(e));
            }
        });
    for (auto & th : threads)
        th.join();

    ASSERT_EQ(seen.size(), static_cast<size_t>(N * M));
    std::set<String> ids;
    for (const auto & e : seen)
        ids.insert(e.blob_hash);
    EXPECT_EQ(ids.size(), static_cast<size_t>(N * M)) << "every emitted event delivered exactly once";
}

/// A sink that emits again from inside its own delivery must not deadlock. The drain-loop design
/// never holds the dispatcher mutex across the sink call, so the reentrant `emit` acquires the mutex,
/// finds a drain already running, enqueues, and returns; the running loop delivers it after the
/// current sink returns. Delivery is synchronous on the emitting thread, so no timed wait is needed:
/// `emit` returns only after the whole queue (including the reentrant event) has drained.
TEST(CASEventDispatcher, ReentrantSinkDoesNotDeadlock)
{
    EventDispatcher disp;
    std::vector<CasLogEventType> delivered;
    std::atomic<bool> reentered_once{false};
    disp.setSink([&](CasEvent e)
    {
        delivered.push_back(e.event_type);
        if (e.event_type == CasLogEventType::BlobWrite && !reentered_once.exchange(true))
        {
            CasEvent second;
            classifyEvent(second, CasLogEventType::BlobDelete, CasEventStatus::Ok);
            disp.emit(std::move(second));
        }
    });

    CasEvent first;
    classifyEvent(first, CasLogEventType::BlobWrite, CasEventStatus::Ok);
    disp.emit(std::move(first));

    ASSERT_EQ(delivered.size(), 2u) << "both the original and the reentrant event must be delivered";
    EXPECT_EQ(delivered[0], CasLogEventType::BlobWrite);
    EXPECT_EQ(delivered[1], CasLogEventType::BlobDelete)
        << "the reentrant event is drained AFTER the current sink returns, not recursively";
}

/// The ledger reports a resolve OUTSIDE the ledger lock. Install a resolve hook that re-enters a ledger read
/// (`resolveRef`), which itself takes `state_mutex`, and drive a real `resolveRef` on a worker thread while a
/// second thread emits upload-style events through the dispatcher. If `resolveRef` reported while holding
/// `state_mutex`, the worker would re-lock it on the same thread from inside the hook and self-deadlock.
TEST(CASEventDispatcher, LedgerEmissionOutsideLocks)
{
    auto b = std::make_shared<InMemoryBackend>();
    /// Heap-owned, not plain locals: `seen`'s own declaration-before-the-Pool comment protects only
    /// against an ordinary same-thread unwind, not a detached background completion holding an extra
    /// `shared_from_this()` that can still be running on another thread after this frame returns.
    auto seen = std::make_shared<DB::Cas::tests::SharedEventLog>();
    auto s = Pool::open(b, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});

    const RootNamespace ns{"srv1/tbl"};
    const String ref = "all_0_0_0";
    publishOneBlobPart(s, ns.string(), ref, "the-resolvable-payload");

    auto reentered = std::make_shared<std::atomic<bool>>(false);
    auto resolves = std::make_shared<std::atomic<size_t>>(0);
    /// `s` is captured as a raw pointer (`s.get()`), not by reference and not by `shared_ptr`: a
    /// `shared_ptr` capture here would make the Pool's own hook hold a permanent reference to its owning
    /// Pool, a cycle that leaks it; a by-reference capture of the local `s` would dangle once this frame
    /// returns. The hook can only run while some other `shared_ptr` keeps the Pool alive.
    Pool * const s_ptr = s.get();
    s->setEventSink([seen](CasEvent e) { seen->push(std::move(e)); });
    s->setRefResolveHookForTest([reentered, resolves, s_ptr, ns, ref](const RootNamespace &, const String &)
    {
        ++*resolves;
        /// Re-enter a ledger read that takes `state_mutex`, exactly once (`Deferred` => this read
        /// reports nothing, so there is no unbounded recursion). If the outer `resolveRef` still held
        /// `state_mutex` here, this call would self-deadlock.
        if (!reentered->exchange(true))
            (void)s_ptr->resolveRef(ns, ref, false, ResolveAudit::Deferred);
    });

    auto resolve_done = std::make_shared<std::promise<void>>();
    auto resolve_future = resolve_done->get_future();
    std::thread resolver([&]
    {
        (void)s->resolveRef(ns, ref);   /// ResolveAudit::Emit (default) -> reports the resolve -> runs the hook
        resolve_done->set_value();
    });

    /// A second thread emits upload-task-style events concurrently with the resolve, so the dispatcher's
    /// serialization is exercised alongside the reentrancy path.
    std::thread uploader([&]
    {
        for (int i = 0; i < 32; ++i)
        {
            CasEvent up;
            classifyEvent(up, CasLogEventType::BlobWrite, CasEventStatus::Ok);
            up.blob_hash = "up-" + std::to_string(i);
            s->emitEvent(std::move(up));
        }
    });

    /// Bounded wait: the resolve is two in-memory map lookups plus queue drains -- microseconds of
    /// real work. 10 seconds is many orders of magnitude above that and only elapses if the
    /// report-under-lock defect self-deadlocks the worker on `state_mutex`.
    const auto status = resolve_future.wait_for(std::chrono::seconds(10));
    ASSERT_EQ(status, std::future_status::ready)
        << "resolveRef with a re-entrant hook did not complete: the report is happening under state_mutex";
    resolver.join();
    uploader.join();

    EXPECT_TRUE(reentered->load()) << "the reentrant ledger read must have run";
    EXPECT_GE(resolves->load(), 1u) << "the driving resolve was reported";
    size_t uploads = 0;
    for (const auto & e : seen->snapshot())
        if (e.event_type == CasLogEventType::BlobWrite)
            ++uploads;
    EXPECT_EQ(uploads, 32u) << "every concurrent upload emission was delivered exactly once";
}
