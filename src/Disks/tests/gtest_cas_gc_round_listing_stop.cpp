#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasGcStateFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Common/Exception.h>
#include <Common/ProfileEvents.h>
#include "cas_test_helpers.h"

/// A stop of the GC scheduler ends a regular round between the pages of a listing it walks.

namespace ProfileEvents
{
extern const Event CASMountsFencedByGC;
}

namespace DB::ErrorCodes
{
extern const int ABORTED;
extern const int CORRUPTED_DATA;
}

using namespace DB::Cas;
using namespace DB::Cas::tests;

namespace
{

void publishPart(const PoolPtr & store, const RootNamespace & ns, const String & ref_name, const String & payload)
{
    ManifestEntry entry;
    entry.path = "f.bin";
    entry.placement = EntryPlacement::Blob;
    entry.ref = idOf(payload);
    entry.blob_size = payload.size();
    PartWriteInfo info;
    info.intended_ref = ns.string() + "/" + ref_name;
    auto build = store->beginPartWrite(info);
    const ManifestId id = build->stageManifest({entry});
    build->precommitAdd(ns, ref_name, id);
    build->putBlob(idOf(payload), BlobSource::fromString(payload));
    build->promote(ns, ref_name, build->buildId(), id);
}

std::optional<String> bytesAt(Backend & backend, const String & key)
{
    OperationForTest op(backend);
    if (const auto got = (*op).read(key, Retry::standard()))
        return got->bytes;
    return std::nullopt;
}

GcState stateOf(Backend & backend, const Layout & layout)
{
    return decodeGcState(*bytesAt(backend, layout.gcStateKey()));
}

template <typename F>
DB::Exception refusalOf(F && f)
{
    try
    {
        f();
    }
    catch (const DB::Exception & e)
    {
        return e;
    }
    ADD_FAILURE() << "no refusal";
    return DB::Exception();
}

/// Serves at most `page_cap` keys per `LIST` page when it is set, and runs the hooks on the requesting thread: `after_list`
/// after each page and `before_write` before each write.
class ScanHookBackend final : public CountingBackend
{
public:
    std::atomic<size_t> page_cap{0};
    std::function<void(const String &)> before_write;
    std::function<void(const String &)> after_list;

    RawListPage list(const String & prefix, const String & cursor, size_t limit, DB::Cas::TransportAccess & access) override
    {
        const size_t cap = page_cap.load();
        RawListPage page = CountingBackend::list(prefix, cursor, cap ? std::min(limit, cap) : limit, access);
        if (after_list)
            after_list(prefix);
        return page;
    }

    std::expected<String, RawConflict> write(const String & key, const String & bytes, const std::optional<String> & expected_value,
                                             DB::Cas::TransportAccess & access) override
    {
        if (before_write)
            before_write(key);
        return CountingBackend::write(key, bytes, expected_value, access);
    }
};

/// A pool of three tables with a part each, whose regular round adopted a baseline, and a `Gc` the test stops through
/// `stop`.
struct StoppableRound
{
    std::shared_ptr<ScanHookBackend> backend = std::make_shared<ScanHookBackend>();
    PoolPtr store;
    std::optional<Gc> gc;
    std::atomic<bool> stop{false};
    std::optional<GcState> adopted;
    std::vector<RootNamespace> tables{RootNamespace{"test/scan_a@cas@"}, RootNamespace{"test/scan_b@cas@"},
                                      RootNamespace{"test/scan_c@cas@"}};

    StoppableRound()
    {
        PoolConfig config{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0};
        config.gc_io_concurrency = 1;
        store = Pool::open(backend, config);
        for (const RootNamespace & ns : tables)
            publishPart(store, ns, "p", "the blob of " + ns.string());
        gc.emplace(store, hexToU128("000000000000000000000000000000e2"));
        EXPECT_TRUE(gc->runRegularRound().acquired_lease);
        gc->setStopSignal([this] { return stop.load(); });
        adopted = stateOf(*backend, store->layout());
        backend->resetCounts();
    }
};

}

/// The scheduler's stop after the first page of a listing a regular round walks ends the round before the next page,
/// as `ABORTED` with the stop observed and nothing committed: the `LIST` of the mount slots and the `LIST` of the refs.
TEST(CASGCRegularRound, StopBetweenListingPagesEndsTheRound)
{
    const std::vector<std::pair<String, std::function<String(const Layout &)>>> listings = {
        {"mount slots", [](const Layout & layout) { return layout.serverRootsPrefix(); }},
        {"refs", [](const Layout & layout) { return layout.casRefsPrefix(); }},
    };
    for (const auto & [name, prefix_of] : listings)
    {
        SCOPED_TRACE(name);
        StoppableRound s;
        const String prefix = prefix_of(s.store->layout());
        {
            OperationForTest op(*s.backend);
            ASSERT_GE((*op).list(prefix, "", CasOperation::kCasListPageKeys, Retry::standard()).keys.size(), 2u)
                << "one-key pages need two keys to make a second page";
        }
        s.backend->resetCounts();
        s.backend->page_cap = 1;
        std::atomic<bool> fired{false};
        s.backend->after_list = [&](const String & listed)
        {
            if (listed == prefix)
            {
                fired = true;
                s.stop = true;
            }
        };
        const DB::Exception ended = refusalOf([&] { (void)s.gc->runRegularRound(); });
        s.backend->after_list = {};
        EXPECT_EQ(ended.code(), DB::ErrorCodes::ABORTED) << ended.message();
        EXPECT_TRUE(s.gc->roundStopObserved());
        EXPECT_TRUE(fired) << "the round did not list " << prefix;
        EXPECT_EQ(s.backend->listCount(prefix), 1u) << "the round listed on after the page that stopped it";
        const GcState after = stateOf(*s.backend, s.store->layout());
        EXPECT_EQ(after.round, s.adopted->round);
        EXPECT_EQ(after.snap_generation, s.adopted->snap_generation);
    }
}

/// A mount fenced on a page of the slot listing before the scheduler's stop keeps its `MountFence` row and its count in
/// `CASMountsFencedByGC`, and the round still ends as `ABORTED`.
TEST(CASGCRegularRound, StopAfterAFenceInTheSlotListingStillReportsTheFence)
{
    auto backend = std::make_shared<ScanHookBackend>();
    auto events = std::make_shared<SharedEventLog>();
    PoolPtr store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
    const Layout & layout = store->layout();
    store->setEventSink([events](const CasEvent & e) { events->push(e); });

    /// Claimed once and never renewed: a crashed server. It sorts before `test`, so its slot is not on the last page.
    const String stale = "stale-server";
    CasRequests renewer_requests = openRequestsForTest(backend);
    MountLeaseRenewer stale_renewer(renewer_requests, renewer_requests, layout, stale, DB::UInt128(0x2222),
        /*writer_epoch=*/1, /*last_unclean_epoch=*/0,
        std::chrono::milliseconds(100), [] { return 1000u; }, [] { return 0u; }, {},
        std::chrono::milliseconds(0), [] { return 0u; });
    stale_renewer.start();

    const uint64_t ttl_ms = static_cast<uint64_t>(store->poolConfig().mount_lease_ttl_ms.count());
    const uint64_t threshold_ms = ttl_ms + ttl_ms / 20 + static_cast<uint64_t>(store->poolConfig().mount_renew_period.count());
    uint64_t gc_mono = 0;
    Gc gc(store, hexToU128("000000000000000000000000000000e3"), {}, [&] { return gc_mono; });
    ASSERT_EQ(gc.runRegularRound().fence_outs, 0u);
    store->renewWatermarkOnce();
    gc_mono = threshold_ms;

    std::atomic<bool> stop{false};
    gc.setStopSignal([&] { return stop.load(); });
    backend->page_cap = 1;
    backend->before_write = [&](const String & key)
    {
        if (key == layout.mountKey(stale))
            stop = true;
    };
    backend->resetCounts();
    const size_t rows_before = events->snapshot().size();
    const auto fenced_before = ProfileEvents::global_counters[ProfileEvents::CASMountsFencedByGC];

    const DB::Exception ended = refusalOf([&] { (void)gc.runRegularRound(); });
    backend->before_write = {};
    EXPECT_EQ(ended.code(), DB::ErrorCodes::ABORTED) << ended.message();
    EXPECT_TRUE(gc.roundStopObserved());
    ASSERT_TRUE(stop.load()) << "the round did not fence " << stale;
    EXPECT_TRUE(decodeMountLease(bytesAt(*backend, layout.mountKey(stale)).value()).gc_fenced);

    size_t fence_rows = 0;
    const auto rows = events->snapshot();
    for (size_t i = rows_before; i < rows.size(); ++i)
        if (rows[i].event_type == CasLogEventType::MountFence)
        {
            ++fence_rows;
            EXPECT_EQ(rows[i].server_root_id, stale);
        }
    EXPECT_EQ(fence_rows, 1u);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASMountsFencedByGC] - fenced_before, 1u);
}

/// A mount fenced before a later slot fails to decode keeps its `MountFence` row, its count in `CASMountsFencedByGC` and
/// its place in `fence_outs`, and the round ends with the decode error.
TEST(CASGCRegularRound, FailureOnALaterSlotStillReportsTheFence)
{
    auto backend = std::make_shared<ScanHookBackend>();
    auto events = std::make_shared<SharedEventLog>();
    PoolPtr store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
    const Layout & layout = store->layout();
    store->setEventSink([events](const CasEvent & e) { events->push(e); });

    const String stale = "stale-server";
    CasRequests renewer_requests = openRequestsForTest(backend);
    MountLeaseRenewer stale_renewer(renewer_requests, renewer_requests, layout, stale, DB::UInt128(0x2222),
        /*writer_epoch=*/1, /*last_unclean_epoch=*/0,
        std::chrono::milliseconds(100), [] { return 1000u; }, [] { return 0u; }, {},
        std::chrono::milliseconds(0), [] { return 0u; });
    stale_renewer.start();

    const uint64_t ttl_ms = static_cast<uint64_t>(store->poolConfig().mount_lease_ttl_ms.count());
    const uint64_t threshold_ms = ttl_ms + ttl_ms / 20 + static_cast<uint64_t>(store->poolConfig().mount_renew_period.count());
    uint64_t gc_mono = 0;
    Gc gc(store, hexToU128("000000000000000000000000000000e4"), {}, [&] { return gc_mono; });
    ASSERT_EQ(gc.runRegularRound().fence_outs, 0u);
    store->renewWatermarkOnce();
    gc_mono = threshold_ms;

    /// It sorts after `stale-server`, so the walk fences that slot before it reaches this one.
    {
        OperationForTest op(*backend);
        ASSERT_TRUE(std::holds_alternative<Committed>((*op).create(layout.mountKey("zzz-damaged"), "not a mount body", Retry::once())));
    }
    const size_t rows_before = events->snapshot().size();
    const auto fenced_before = ProfileEvents::global_counters[ProfileEvents::CASMountsFencedByGC];

    RoundReport progress;
    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&]
    {
        (void)gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::kDefault, &progress);
    });
    EXPECT_TRUE(decodeMountLease(bytesAt(*backend, layout.mountKey(stale)).value()).gc_fenced);
    EXPECT_EQ(progress.fence_outs, 1u);

    size_t fence_rows = 0;
    const auto rows = events->snapshot();
    for (size_t i = rows_before; i < rows.size(); ++i)
        if (rows[i].event_type == CasLogEventType::MountFence)
        {
            ++fence_rows;
            EXPECT_EQ(rows[i].server_root_id, stale);
        }
    EXPECT_EQ(fence_rows, 1u);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASMountsFencedByGC] - fenced_before, 1u);
}
