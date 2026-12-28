#include "cas_test_helpers.h"
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcMaintenanceState.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasNamespaceJanitor.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>

#include <fmt/format.h>
#include <atomic>
#include <limits>

/// Batch deletes of dead-life `_log`/`_snap` keys: one page through `NamespaceJanitor`, then whole rounds
/// through `Gc`, which adds the page loop, the time budget and the GC I/O pool.

using namespace DB::Cas;
using namespace DB::Cas::tests;

namespace DB::ErrorCodes
{
    extern const int NETWORK_ERROR;
    extern const int NOT_IMPLEMENTED;
}

namespace
{

void createObj(Backend & backend, const String & key, const String & bytes)
{
    OperationForTest op(backend);
    ASSERT_TRUE(std::holds_alternative<Committed>((*op).create(key, bytes, Retry::once())));
}

bool present(Backend & backend, const String & key)
{
    OperationForTest op(backend);
    return (*op).head(key, Retry::standard()).has_value();
}

size_t countPresent(Backend & backend, const std::vector<String> & keys)
{
    size_t n = 0;
    for (const String & key : keys)
        n += present(backend, key) ? 1 : 0;
    return n;
}

NamespaceLifeId life(const char * name, uint64_t id)
{
    return NamespaceLifeId::fromCatalogEntry(RootNamespace{name}, DB::UInt128{id});
}

std::vector<String> seedLogs(Backend & backend, const Layout & layout, const NamespaceLifeId & of, uint64_t count)
{
    std::vector<String> keys;
    for (uint64_t i = 1; i <= count; ++i)
    {
        keys.push_back(layout.refLogKey(of, RefTxnId{.writer_epoch = 1, .ref_sequence = i}));
        createObj(backend, keys.back(), "log");
    }
    return keys;
}

GcMaintenanceReadResult readState(CasRequests & requests, const Layout & layout)
{
    auto op = requests.admit();
    return readGcMaintenanceState(op, layout);
}

/// Every batch delete fails; single-key behaviour is untouched.
class FailingBulkBackend : public CountingBackend
{
public:
    void removeManyWriteOnce(const std::vector<WriteOnceKey> &, TransportAccess &) override
    {
        attempted = true;
        throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "bulk delete failed");
    }
    std::atomic<bool> attempted{false};
};

/// Fails every `LIST` of the namespace root after the first `allowed_lists` ones.
class FailingNamespaceListBackend : public CountingBackend
{
public:
    RawListPage list(const String & prefix, const String & cursor, size_t limit, TransportAccess & access) override
    {
        if (prefix.ends_with("/cas/ns/") && lists++ >= allowed_lists)
            throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "namespace LIST failed");
        return CountingBackend::list(prefix, cursor, limit, access);
    }
    std::atomic<size_t> lists{0};
    std::atomic<size_t> allowed_lists{std::numeric_limits<size_t>::max()};
};

/// The first batch delete goes through and flips `delete_done`, which a liveness predicate reads.
class FlipAfterBulkBackend : public CountingBackend
{
public:
    void removeManyWriteOnce(const std::vector<WriteOnceKey> & keys, TransportAccess & access) override
    {
        CountingBackend::removeManyWriteOnce(keys, access);
        delete_done = true;
    }
    std::atomic<bool> delete_done{false};
};

/// A store that has not learned yet that it has no batch delete: it still advertises the CAS maximum,
/// refuses every batch of more than one key, and fails one chosen key.
class NoBatchDeleteBackend : public CountingBackend
{
public:
    void removeManyWriteOnce(const std::vector<WriteOnceKey> & keys, TransportAccess & access) override
    {
        if (keys.size() > 1)
        {
            ++refused_batches;
            throw DB::Exception(DB::ErrorCodes::NOT_IMPLEMENTED, "no batch delete");
        }
        if (keys.front().str() == failing_key)
            throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "delete failed");
        ++single_key_requests;
        CountingBackend::removeManyWriteOnce(keys, access);
    }
    String failing_key;
    std::atomic<size_t> refused_batches{0};
    std::atomic<size_t> single_key_requests{0};
};

/// A store known to have no batch delete: its limit is one key.
class OneKeyLimitBackend : public CountingBackend
{
public:
    size_t bulkDeleteKeyLimit() const override { return 1; }
};

/// Each `LIST` of the namespace root moves the clock, so a test can spend the janitor's budget in one page.
class ClockOnNamespaceListBackend : public CountingBackend
{
public:
    RawListPage list(const String & prefix, const String & cursor, size_t limit, TransportAccess & access) override
    {
        if (prefix.ends_with("/cas/ns/"))
            clock_ms += step_ms;
        return CountingBackend::list(prefix, cursor, limit, access);
    }
    std::atomic<uint64_t> clock_ms{1};
    uint64_t step_ms = 0;
};

template <typename BackendT>
PoolPtr openPool(std::shared_ptr<BackendT> backend, std::optional<size_t> refuse_at = std::nullopt)
{
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
    config.gc_fold_max_defer_rounds = 0;
    config.gc_io_concurrency = 4;
    config.gc_io_pool_refuse_at_for_test = refuse_at;
    return Pool::open(std::move(backend), std::move(config));
}

/// One reclaiming round; returns the `DeleteRemovedNamespaceObjects` phase metrics.
std::map<String, UInt64> runRoundAndGetJanitorMetrics(Gc & gc)
{
    std::map<String, UInt64> metrics;
    gc.setPhaseSink([&](const GcPhaseRecord & record)
    {
        if (record.phase == gcPhaseName(GcPhase::DeleteRemovedNamespaceObjects))
            metrics = record.metrics;
    });
    const RoundReport report = runRegularRoundReclaiming(gc);
    gc.setPhaseSink({});
    EXPECT_TRUE(report.acquired_lease);
    return metrics;
}

}

TEST(CASNamespaceJanitorBatches, DeadStreamKeysGoInOneBatchAndStateKeysStayExact)
{
    auto backend = std::make_shared<CountingBackend>();
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    const Layout layout("p");
    createObj(*backend, layout.refCatalogKey(), encodeRefCatalog({}));
    const NamespaceLifeId dead = life("dead", 301);
    std::vector<String> stream = seedLogs(*backend, layout, dead, 3);
    stream.push_back(layout.refSnapshotKey(dead, RefTxnId{.writer_epoch = 1, .ref_sequence = 2}));
    createObj(*backend, stream.back(), "snap");
    const String ckpt = layout.refCkptKey(dead);
    createObj(*backend, ckpt, "ckpt");
    backend->resetCounts();

    const NamespaceJanitorResult result = NamespaceJanitor(requests, layout, 100).runOnePage(false, [] { return true; });

    EXPECT_EQ(backend->bulkRemoveCalls(), 1u);
    EXPECT_EQ(backend->headTotal(), 0u);
    EXPECT_EQ(result.delete_requests, 2u) << "one batch and one exact-token delete";
    EXPECT_EQ(result.deleted, 5u);
    EXPECT_EQ(result.leaked, 0u);
    EXPECT_EQ(countPresent(*backend, stream), 0u);
    EXPECT_FALSE(present(*backend, ckpt));
}

TEST(CASNamespaceJanitorBatches, RebornLifeOnTheSamePageKeepsItsKeys)
{
    auto backend = std::make_shared<CountingBackend>();
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    const Layout layout("p");
    const CatalogEntry reborn{.ns = RootNamespace{"t"}, .state = NsState::Live, .incarnation = DB::UInt128{302}};
    createObj(*backend, layout.refCatalogKey(), encodeRefCatalog(RefCatalog{.entries = {reborn}}));
    const std::vector<String> dead_stream = seedLogs(*backend, layout, life("t", 301), 3);
    const std::vector<String> live_stream
        = seedLogs(*backend, layout, NamespaceLifeId::fromCatalogEntry(reborn.ns, reborn.incarnation), 3);
    backend->resetCounts();

    const NamespaceJanitorResult result = NamespaceJanitor(requests, layout, 100).runOnePage(false, [] { return true; });

    EXPECT_EQ(result.deleted, 3u);
    EXPECT_EQ(backend->deleteTotal(), 3u);
    EXPECT_EQ(countPresent(*backend, dead_stream), 0u);
    EXPECT_EQ(countPresent(*backend, live_stream), 3u);
}

TEST(CASNamespaceJanitorBatches, FailedBatchLeaksAndCursorAdvances)
{
    auto backend = std::make_shared<FailingBulkBackend>();
    /// The failed batch is retried until the request window ends; a virtual clock ends it at once.
    const auto clock = std::make_shared<DB::Cas::tests::VirtualRetryClock>();
    CasRequests requests(backend, Fence::open(), DB::Cas::tests::VirtualRetryClock::nowFnOf(clock),
                         DB::Cas::tests::VirtualRetryClock::sleepFnOf(clock), nullptr, DB::Cas::kDefaultRequestWindowMs);
    const Layout layout("p");
    createObj(*backend, layout.refCatalogKey(), encodeRefCatalog({}));
    const std::vector<String> stream = seedLogs(*backend, layout, life("dead", 303), 4);

    const NamespaceJanitorResult result = NamespaceJanitor(requests, layout, 2).runOnePage(false, [] { return true; });

    EXPECT_EQ(result.deleted, 0u);
    EXPECT_EQ(result.leaked, 2u);
    EXPECT_EQ(countPresent(*backend, stream), 4u);
    const auto state = readState(requests, layout);
    ASSERT_EQ(state.status, GcMaintenanceReadStatus::Valid);
    EXPECT_FALSE(state.state->janitor_cursor.empty()) << "a failed batch is leak-only: it must not pin the cursor";
}

TEST(CASNamespaceJanitorBatches, UnpublishedPageReportsNoLeaks)
{
    auto backend = std::make_shared<FailingBulkBackend>();
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    const Layout layout("p");
    createObj(*backend, layout.refCatalogKey(), encodeRefCatalog({}));
    seedLogs(*backend, layout, life("dead", 305), 4);

    const NamespaceJanitorResult result
        = NamespaceJanitor(requests, layout, 2).runOnePage(false, [&] { return !backend->attempted.load(); });

    EXPECT_EQ(readState(requests, layout).status, GcMaintenanceReadStatus::Absent);
    EXPECT_EQ(result.leaked, 0u) << "the page is listed again, so nothing on it is leaked yet";
    EXPECT_FALSE(result.anomalies.empty());
}

TEST(CASNamespaceJanitorBatches, AuthorityLostAfterBatchHoldsCursor)
{
    auto backend = std::make_shared<FlipAfterBulkBackend>();
    CasRequests requests(backend, Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    const Layout layout("p");
    createObj(*backend, layout.refCatalogKey(), encodeRefCatalog({}));
    const std::vector<String> stream = seedLogs(*backend, layout, life("dead", 304), 4);

    const NamespaceJanitorResult result
        = NamespaceJanitor(requests, layout, 2).runOnePage(false, [&] { return !backend->delete_done.load(); });

    EXPECT_EQ(result.deleted, 2u);
    EXPECT_EQ(countPresent(*backend, stream), 2u);
    EXPECT_EQ(readState(requests, layout).status, GcMaintenanceReadStatus::Absent)
        << "a tenure that lost authority must not publish progress";
}

TEST(CASNamespaceJanitorBatches, RoundDrainsEveryPageOfDebris)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const std::vector<String> stream = seedLogs(*backend, layout, life("dead", 311), 2500);
    backend->resetCounts();
    /// `resetCounts` leaves this one, and the open's intent probe sent a bulk delete.
    const size_t bulk_calls_before = backend->bulkRemoveCalls();

    Gc gc(store, DB::UInt128{312});
    const auto metrics = runRoundAndGetJanitorMetrics(gc);

    EXPECT_EQ(countPresent(*backend, stream), 0u);
    /// Three pages of debris, then one empty page from the stream start ends the pass.
    EXPECT_EQ(metrics.at(GcKey::removed_namespace_pages), 4u);
    EXPECT_EQ(metrics.at(GcKey::removed_namespace_objects_deleted), 2500u);
    EXPECT_EQ(metrics.at(GcKey::removed_namespace_objects_leaked), 0u);
    EXPECT_EQ(metrics.at(GcKey::delete_requests), 3u);
    EXPECT_EQ(backend->listCount(layout.namespaceRootPrefix()), 4u);
    /// One request per page: the in-memory store's limit is the CAS maximum.
    EXPECT_EQ(backend->bulkRemoveCalls() - bulk_calls_before, 3u);
}

TEST(CASNamespaceJanitorBatches, RoundDrainsDebrisOnBothSidesOfTheCursor)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const std::vector<String> stream = seedLogs(*backend, layout, life("dead", 320), 2500);
    {
        CasOperation op = store->openRequests().admit();
        const GcMaintenanceReadResult progress = readGcMaintenanceState(op, layout);
        ASSERT_TRUE(std::holds_alternative<Committed>(casGcMaintenanceState(
            op, layout, progress.etag, GcMaintenanceState{.janitor_cursor = stream[1499]}, Retry::standard())));
    }

    Gc gc(store, DB::UInt128{321});
    const auto metrics = runRoundAndGetJanitorMetrics(gc);

    EXPECT_EQ(metrics.at(GcKey::removed_namespace_objects_deleted), 2500u);
    EXPECT_EQ(countPresent(*backend, stream), 0u) << "the pass continues from the stream start after its last page";
}

TEST(CASNamespaceJanitorBatches, ListFailureAfterTheFirstPageKeepsTheCursor)
{
    auto backend = std::make_shared<FailingNamespaceListBackend>();
    auto store = openPool(backend);
    /// The injected failure is retried until the request window ends; a virtual clock ends it at once.
    const auto clock = DB::Cas::tests::VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const std::vector<String> stream = seedLogs(*backend, layout, life("dead", 322), 2500);
    backend->lists = 0;
    backend->allowed_lists = 1;

    Gc gc(store, DB::UInt128{323});
    const auto failed = runRoundAndGetJanitorMetrics(gc);
    EXPECT_EQ(failed.at(GcKey::removed_namespace_objects_deleted), CasOperation::kCasListPageKeys);
    EXPECT_EQ(countPresent(*backend, stream), 2500u - CasOperation::kCasListPageKeys);
    const auto state = readState(store->openRequests(), layout);
    ASSERT_EQ(state.status, GcMaintenanceReadStatus::Valid);
    EXPECT_EQ(state.state->janitor_cursor, stream[CasOperation::kCasListPageKeys - 1]) << "the cursor the first page published stays";

    backend->allowed_lists = std::numeric_limits<size_t>::max();
    const auto resumed = runRoundAndGetJanitorMetrics(gc);
    EXPECT_EQ(resumed.at(GcKey::removed_namespace_objects_deleted), 2500u - CasOperation::kCasListPageKeys);
    EXPECT_EQ(countPresent(*backend, stream), 0u);
}

TEST(CASNamespaceJanitorBatches, BudgetStopsThePassAfterThePageInProgress)
{
    auto backend = std::make_shared<ClockOnNamespaceListBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const std::vector<String> stream = seedLogs(*backend, layout, life("dead", 313), 2500);
    backend->step_ms = 30'000;

    Gc gc(store, DB::UInt128{314}, {}, [&] { return backend->clock_ms.load(); });
    const auto first = runRoundAndGetJanitorMetrics(gc);

    EXPECT_EQ(first.at(GcKey::removed_namespace_pages), 1u);
    EXPECT_EQ(first.at(GcKey::removed_namespace_objects_deleted), CasOperation::kCasListPageKeys);
    ASSERT_TRUE(first.contains(GcKey::is_time_budget_exhausted));
    EXPECT_EQ(first.at(GcKey::is_time_budget_exhausted), 1u);
    EXPECT_EQ(countPresent(*backend, stream), 2500u - CasOperation::kCasListPageKeys);

    backend->step_ms = 0;
    const auto second = runRoundAndGetJanitorMetrics(gc);
    EXPECT_EQ(second.at(GcKey::is_time_budget_exhausted), 0u);
    EXPECT_EQ(countPresent(*backend, stream), 0u) << "the next round resumes from the published cursor";
}

TEST(CASNamespaceJanitorBatches, QuietPoolCostsOneListPerRound)
{
    /// More than one page of live keys, and a clock that spends the budget on the first `LIST`: a pass that
    /// went on after a page without debris would stop on the budget instead.
    auto backend = std::make_shared<ClockOnNamespaceListBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const RootNamespace live_namespace{"00/live@cas@"};
    fixture::admitLive(*backend, layout, live_namespace);
    const NamespaceLifeId live = fixture::fixtureLife(live_namespace);
    createObj(*backend, layout.refCkptKey(live),
        encodeRefCkptAtGeneration(RefCkpt{.life_epoch = std::optional<uint64_t>{1},
                              .checkpoint_snapshot_id = std::nullopt, .last_epoch_seal = std::nullopt}, 1));
    std::vector<String> files;
    for (size_t i = 0; i < 1200; ++i)
    {
        files.push_back(layout.namespaceFilesPrefix(live) + fmt::format("file-{:04}", i));
        createObj(*backend, files.back(), "file");
    }
    backend->step_ms = 30'000;
    backend->resetCounts();

    Gc gc(store, DB::UInt128{315}, {}, [&] { return backend->clock_ms.load(); });
    const auto metrics = runRoundAndGetJanitorMetrics(gc);

    EXPECT_EQ(metrics.at(GcKey::removed_namespace_pages), 1u);
    EXPECT_EQ(metrics.at(GcKey::removed_namespace_objects_deleted), 0u);
    EXPECT_EQ(metrics.at(GcKey::is_time_budget_exhausted), 0u);
    EXPECT_EQ(backend->listCount(layout.namespaceRootPrefix()), 1u);
    EXPECT_EQ(countPresent(*backend, files), 1200u);
    /// The page was decided, not suppressed: its cursor is published.
    const auto state = readState(store->openRequests(), layout);
    ASSERT_EQ(state.status, GcMaintenanceReadStatus::Valid);
    EXPECT_FALSE(state.state->janitor_cursor.empty());
}

TEST(CASNamespaceJanitorBatches, StoreKnownToHaveNoBatchDeleteSendsOneRequestPerKey)
{
    auto backend = std::make_shared<OneKeyLimitBackend>();
    auto store = openPool(backend);
    const Layout & layout = store->layout();
    const std::vector<String> stream = seedLogs(*backend, layout, life("dead", 316), 1200);
    backend->resetCounts();
    const size_t bulk_calls_before = backend->bulkRemoveCalls();

    Gc gc(store, DB::UInt128{317});
    const auto metrics = runRoundAndGetJanitorMetrics(gc);

    EXPECT_EQ(countPresent(*backend, stream), 0u);
    EXPECT_EQ(metrics.at(GcKey::removed_namespace_objects_deleted), 1200u);
    EXPECT_EQ(metrics.at(GcKey::removed_namespace_objects_leaked), 0u);
    EXPECT_EQ(backend->bulkRemoveCalls() - bulk_calls_before, 1200u);
    EXPECT_EQ(metrics.at(GcKey::delete_requests), 1200u);
}

TEST(CASNamespaceJanitorBatches, RefusedBatchGoesKeyByKeyAndLeaksOnlyTheFailedKey)
{
    auto backend = std::make_shared<NoBatchDeleteBackend>();
    auto store = openPool(backend);
    /// The injected failure is retried until the request window ends; a virtual clock ends it at once.
    const auto clock = DB::Cas::tests::VirtualRetryClock::installOn(store);
    const Layout & layout = store->layout();
    const std::vector<String> stream = seedLogs(*backend, layout, life("dead", 324), 1200);
    backend->failing_key = stream[1100];
    /// The open's intent probe deleted its one key.
    const size_t single_key_requests_before = backend->single_key_requests.load();

    /// The janitor's time budget reads the same virtual clock, so the spent window still ends its pass.
    Gc gc(store, DB::UInt128{325}, {}, DB::Cas::tests::VirtualRetryClock::nowFnOf(clock));
    const auto metrics = runRoundAndGetJanitorMetrics(gc);

    EXPECT_EQ(countPresent(*backend, stream), 1u);
    EXPECT_TRUE(present(*backend, stream[1100]));
    EXPECT_EQ(metrics.at(GcKey::removed_namespace_objects_deleted), 1199u);
    EXPECT_EQ(metrics.at(GcKey::removed_namespace_objects_leaked), 1u) << "a failure late in the chunk leaks that key, not the whole chunk";
    EXPECT_EQ(backend->single_key_requests.load() - single_key_requests_before, 1199u);
    /// One refused batch per page, then one request per key.
    EXPECT_EQ(backend->refused_batches.load(), 2u);
    EXPECT_EQ(metrics.at(GcKey::delete_requests), 1202u) << "two refused batches, then one request per key";
}

TEST(CASNamespaceJanitorBatches, RefusedEnqueueLeaksTheUnscheduledJobsAndTheNextRoundDrains)
{
    auto backend = std::make_shared<OneKeyLimitBackend>();
    auto store = openPool(backend, /*refuse_at=*/1);
    const Layout & layout = store->layout();
    const std::vector<String> stream = seedLogs(*backend, layout, life("dead", 318), 4);

    /// Four one-key jobs: the first runs, the second is refused and takes the rest with it.
    Gc gc(store, DB::UInt128{319});
    const auto refused = runRoundAndGetJanitorMetrics(gc);
    EXPECT_EQ(refused.at(GcKey::removed_namespace_objects_deleted), 1u);
    EXPECT_EQ(refused.at(GcKey::removed_namespace_objects_leaked), 3u);
    EXPECT_EQ(countPresent(*backend, stream), 3u);

    const auto drained = runRoundAndGetJanitorMetrics(gc);
    EXPECT_EQ(drained.at(GcKey::removed_namespace_objects_deleted), 3u);
    EXPECT_EQ(drained.at(GcKey::removed_namespace_objects_leaked), 0u);
    EXPECT_EQ(countPresent(*backend, stream), 0u);
}
