#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <Common/Exception.h>
#include <Common/FailPoint.h>
#include <Common/ProfileEvents.h>
#include <Common/ThreadPool.h>
#include <Common/logger_useful.h>
#include <base/scope_guard.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasGcOutcomesFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasTextFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcShardPlan.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include "cas_killable_query.h"
#include "cas_test_helpers.h"
#include "config.h"

#if USE_AWS_S3
#include <IO/S3Common.h>
#endif

namespace ProfileEvents
{
extern const Event CASGCRetiredBodyDeleteFailed;
}

namespace DB::ErrorCodes
{
extern const int CANNOT_SCHEDULE_TASK;
extern const int CAS_DELETE_MARKER;
extern const int NETWORK_ERROR;
}

namespace DB::FailPoints
{
extern const char thread_group_switcher_post_attach_failure[];
}

using namespace DB::Cas;
using namespace DB::Cas::tests;

namespace
{

const DB::UInt128 kGc = hexToU128("00000000000000000000000000000001");
constexpr uint64_t kBlobs = 6;
constexpr uint64_t kFaultedBlob = 3;
constexpr uint64_t kReplacedBlob = 5;
constexpr uint64_t kAbsentBlob = 4;
constexpr uint64_t kShards = 4;

class WorkerFaultBackend : public InMemoryBackend
{
public:
    void armRemoveFaults(std::set<String> keys, bool workers_only = true)
    {
        arm(remove_keys, std::move(keys), workers_only);
    }

    void armHeadFaults(std::set<String> keys, bool workers_only = true)
    {
        arm(head_keys, std::move(keys), workers_only);
    }

    bool allFired() const
    {
        std::lock_guard lock(mutex);
        return remove_keys.empty() && head_keys.empty();
    }

    RawRemoval remove(const String & key, const String & expected_value, TransportAccess & access) override
    {
        if (takeFault(remove_keys, key))
            throw std::runtime_error("injected worker remove fault for key " + key);
        return InMemoryBackend::remove(key, expected_value, access);
    }

    std::vector<RawBatchRemoveResult> removeManyIfTokensMatch(
        const std::vector<RawConditionalRemove> & removals, TransportAccess & access) override
    {
        for (const RawConditionalRemove & removal : removals)
            if (takeFault(remove_keys, removal.key))
                throw std::runtime_error("injected worker remove fault for key " + removal.key);
        return InMemoryBackend::removeManyIfTokensMatch(removals, access);
    }

    std::optional<RawMeta> head(const String & key, TransportAccess & access) override
    {
        if (takeFault(head_keys, key))
            throw std::runtime_error("injected worker head fault for key " + key);
        return InMemoryBackend::head(key, access);
    }

private:
    void arm(std::set<String> & target, std::set<String> keys, bool workers_only)
    {
        std::lock_guard lock(mutex);
        owner = std::this_thread::get_id();
        only_workers = workers_only;
        target = std::move(keys);
    }

    bool takeFault(std::set<String> & keys, const String & key)
    {
        std::lock_guard lock(mutex);
        return (!only_workers || std::this_thread::get_id() != owner) && keys.erase(key) > 0;
    }

    mutable std::mutex mutex;
    std::thread::id owner;
    bool only_workers = true;
    std::set<String> remove_keys;
    std::set<String> head_keys;
};

class RedeleteDiagnosticsBackend : public InMemoryBackend
{
public:
    std::function<void(const std::vector<RawConditionalRemove> &, TransportAccess &)> delete_chunk_hook;

    std::vector<RawBatchRemoveResult> removeManyIfTokensMatch(
        const std::vector<RawConditionalRemove> & removals, TransportAccess & access) override
    {
        if (!delete_chunk_hook)
            return InMemoryBackend::removeManyIfTokensMatch(removals, access);

        SCOPE_EXIT({ LOG_WARNING(logger, "Test delete chunk finished"); });
        delete_chunk_hook(removals, access);
        return InMemoryBackend::removeManyIfTokensMatch(removals, access);
    }

private:
    LoggerPtr logger = getLogger("CasGc");
};

class BlobRemoveWitnessBackend : public InMemoryBackend
{
public:
    /// Hold full chunks until enough keys are in backend calls together. A short tail can finish in any order.
    void arm(size_t overlap_keys_, size_t full_chunk_keys_ = 1)
    {
        overlap_keys = overlap_keys_;
        full_chunk_keys = full_chunk_keys_;
    }

    size_t peakInFlight() const { return peak; }
    const std::vector<size_t> & requestSizes() const { return request_sizes; }

    std::vector<RawBatchRemoveResult> removeManyIfTokensMatch(
        const std::vector<RawConditionalRemove> & removals, TransportAccess & access) override
    {
        if (!overlap_keys)
            return InMemoryBackend::removeManyIfTokensMatch(removals, access);

        {
            std::unique_lock lock(mutex);
            request_sizes.push_back(removals.size());
            in_flight += removals.size();
            peak = std::max(peak, in_flight);
            if (peak >= overlap_keys)
                gate.notify_all();
            else if (removals.size() == full_chunk_keys)
                gate.wait_for(lock, std::chrono::seconds(5), [&] { return peak >= overlap_keys; });
        }
        SCOPE_EXIT({
            std::lock_guard lock(mutex);
            in_flight -= removals.size();
        });
        return InMemoryBackend::removeManyIfTokensMatch(removals, access);
    }

private:
    size_t overlap_keys = 0;
    size_t full_chunk_keys = 1;
    std::mutex mutex;
    std::condition_variable gate;
    size_t in_flight = 0;
    size_t peak = 0;
    std::vector<size_t> request_sizes;
};

template <typename BackendT>
PoolPtr openPoolWithIoConcurrency(
    std::shared_ptr<BackendT> backend,
    uint64_t concurrency,
    uint64_t gc_shards = 1,
    uint64_t outcome_entry_budget = 0,
    CasEventSink event_sink = {},
    std::optional<size_t> refuse_at_for_test = std::nullopt,
    uint64_t gc_bulk_delete_chunk_keys = kBulkDeleteMaxKeys,
    uint64_t blob_delete_key_budget = PoolConfig{}.gc_blob_delete_max_keys_in_flight)
{
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
    config.gc_io_concurrency = concurrency;
    config.gc_shards = gc_shards;
    config.gc_round_outcome_entry_budget = outcome_entry_budget;
    config.event_sink = std::move(event_sink);
    config.gc_io_pool_refuse_at_for_test = refuse_at_for_test;
    config.gc_bulk_delete_chunk_keys = gc_bulk_delete_chunk_keys;
    config.gc_blob_delete_max_keys_in_flight = blob_delete_key_budget;
    config.skip_access_check = true;
    return Pool::open(std::move(backend), std::move(config));
}

String blobKeyOf(const Pool & store, uint64_t blob)
{
    return store.layout().blobKey(BlobRef{BlobHashAlgo::CityHash128, BlobDigest::fromU128(numberedBlobHash(blob))});
}

std::set<String> allBlobKeys(const Pool & store)
{
    std::set<String> keys;
    for (uint64_t b = 1; b <= kBlobs; ++b)
        keys.insert(blobKeyOf(store, b));
    return keys;
}

bool allBlobsAbsent(Backend & backend, const Pool & store, uint64_t blob_count = kBlobs)
{
    for (uint64_t b = 1; b <= blob_count; ++b)
        if (!blobAbsent(backend, store.layout(), numberedBlobHash(b)))
            return false;
    return true;
}

void publishThenDrop(Backend & backend, const PoolPtr & store, Gc & gc, uint64_t blob_count = kBlobs)
{
    const RootNamespace ns{"00/aa@cas@"};
    const ManifestRef r{.writer_epoch = 1, .build_sequence = 1, .manifest_ordinal = 0xAA};
    std::vector<ManifestEntry> entries;
    for (uint64_t b = 1; b <= blob_count; ++b)
    {
        writeBlobBody(backend, store->layout(), numberedBlobHash(b));
        entries.push_back(blobEntryFor("f" + std::to_string(b), numberedBlobHash(b)));
    }
    writeManifestRaw(backend, store->layout(), ns, r, entries);
    publishCommittedTransition(backend, store->layout(), ns, "tbl", std::nullopt, r);

    runRegularRoundReclaiming(gc);
    store->renewWatermarkOnce();
    ASSERT_FALSE(blobAbsent(backend, store->layout(), numberedBlobHash(1)));

    dropRefTransition(backend, store->layout(), ns, "tbl", r);
}

using OutcomeRow = std::pair<BlobRef, OutcomeKind>;

struct RedeleteRun
{
    std::vector<std::vector<uint64_t>> reports;
    std::map<String, std::vector<OutcomeRow>> outcome_logs;
};

void collectOutcomeLogs(Backend & backend, std::map<String, std::vector<OutcomeRow>> & out)
{
    OperationForTest op(backend);
    String cursor;
    while (true)
    {
        const ListPage page = (*op).list("", cursor, 1000, Retry::standard());
        for (const ListedKey & listed : page.keys)
        {
            if (listed.key.find("/outcomes/") == String::npos || out.contains(listed.key))
                continue;
            const auto object = (*op).read(listed.key, Retry::standard());
            if (!object)
                continue;
            std::vector<OutcomeRow> rows;
            for (const OutcomeEntry & entry : decodeOutcomeLog(openObject(FormatId::GcOutcomes, object->bytes)).entries)
                rows.emplace_back(entry.ref, entry.outcome);
            out.emplace(listed.key, std::move(rows));
        }
        if (page.next_cursor.empty())
            break;
        cursor = page.next_cursor;
    }
}

void runRedeleteScenario(uint64_t concurrency, RedeleteRun & out, uint64_t outcome_entry_budget = 0)
{
    auto backend = std::make_shared<InMemoryBackend>();
    backend->pinConditionalBatchDeleteSupport(true);
    auto store = openPoolWithIoConcurrency(backend, concurrency, 1, outcome_entry_budget, {}, std::nullopt, 2);
    Gc gc(store, kGc);
    ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));

    for (int i = 0; i < 8 && !allBlobsAbsent(*backend, *store); ++i)
    {
        const RoundReport rep = runRegularRoundReclaiming(gc);
        store->renewWatermarkOnce();
        out.reports.push_back({rep.bodies_deleted, rep.deleted, rep.absent, rep.replaced, rep.spared});
        collectOutcomeLogs(*backend, out.outcome_logs);
    }
    ASSERT_TRUE(allBlobsAbsent(*backend, *store));
}

struct PendingDeletesRows
{
    std::vector<std::map<String, UInt64>> rows;

    UInt64 total(const String & key) const
    {
        UInt64 sum = 0;
        for (const auto & row : rows)
            if (const auto it = row.find(key); it != row.end())
                sum += it->second;
        return sum;
    }

    bool lastRowHas(const String & key) const { return !rows.empty() && rows.back().contains(key); }
};

GcPhaseSink recordPendingDeletes(std::shared_ptr<PendingDeletesRows> rows, GcPhaseSink next_sink = {})
{
    return [captured_rows = std::move(rows), captured_next_sink = std::move(next_sink)](const GcPhaseRecord & rec)
    {
        if (rec.phase == "pending_deletes")
            captured_rows->rows.push_back(rec.metrics);
        if (captured_next_sink)
            captured_next_sink(rec);
    };
}

std::vector<Gc::PreviewEntry> previewPendingDeletes(Gc & gc)
{
    std::vector<Gc::PreviewEntry> result;
    for (Gc::PreviewEntry entry : gc.previewDeletes().deletes)
        if (entry.reason == "pending")
            result.push_back(std::move(entry));
    return result;
}

}

namespace
{

void driveUntilAllGraduated(Backend & backend, Gc & gc, const PoolPtr & store, uint64_t marked_blob);
void expectBodiesPresentOnlyFor(Backend & backend, const Pool & store, const std::set<uint64_t> & present);
uint64_t failedCounter();

}

TEST(CASGCRedeleteConcurrency, ParallelRedeleteReclaimsEveryBlob)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolWithIoConcurrency(backend, 4);
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);
    auto rows = std::make_shared<PendingDeletesRows>();
    gc.setPhaseSink(recordPendingDeletes(rows));

    size_t redeleted = 0;
    size_t deleted = 0;
    size_t redelete_failed = 0;
    for (int i = 0; i < 8 && !allBlobsAbsent(*backend, *store); ++i)
    {
        const RoundReport rep = runRegularRoundReclaiming(gc);
        store->renewWatermarkOnce();
        redeleted += rep.bodies_deleted;
        deleted += rep.deleted;
        redelete_failed += rep.body_delete_failed;
    }

    EXPECT_TRUE(allBlobsAbsent(*backend, *store));
    EXPECT_EQ(redeleted, kBlobs);
    EXPECT_EQ(deleted, kBlobs);
    EXPECT_EQ(redelete_failed, 0u);
    EXPECT_EQ(rows->total("jobs_scheduled"), kBlobs);
    EXPECT_EQ(rows->total("jobs_failed"), 0u);
    EXPECT_EQ(rows->total("delete_chunk_jobs_scheduled"), kBlobs);
    EXPECT_EQ(rows->total("delete_chunks"), kBlobs);
}

TEST(CASGCRedeleteConcurrency, ConditionalDeleteBatchesAreRecorded)
{
    auto backend = std::make_shared<RedeleteDiagnosticsBackend>();
    backend->pinConditionalBatchDeleteSupport(true);
    auto store = openPoolWithIoConcurrency(backend, 4, 1, 0, {}, std::nullopt, 2);
    Gc gc(store, kGc);
    ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kReplacedBlob));
    const auto pending = previewPendingDeletes(gc);
    ASSERT_EQ(pending.size(), kBlobs);

    /// The fold skips a missing body in the middle. Pack the remaining five keys in fold order.
    OperationForTest op(*backend);
    const auto gone = (*op).head(pending[2].key, Retry::once());
    ASSERT_TRUE(gone);
    ASSERT_EQ((*op).remove(pending[2].key, gone->etag, Retry::once()), Removal::Removed);
    using Request = std::vector<std::pair<String, String>>;
    std::vector<Request> sent;
    std::mutex mutex;
    backend->delete_chunk_hook = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess &)
    {
        Request request;
        for (const auto & removal : removals)
            request.emplace_back(removal.key, removal.expected_token);
        std::lock_guard lock(mutex);
        sent.push_back(std::move(request));
    };

    auto rows = std::make_shared<PendingDeletesRows>();
    gc.setPhaseSink(recordPendingDeletes(rows));
    const auto report = runRegularRoundReclaiming(gc);
    EXPECT_EQ(report.deleted, kBlobs - 1);
    EXPECT_EQ(report.absent, 0u);
    ASSERT_EQ(rows->rows.size(), 1u);
    const auto & metrics = rows->rows.front();
    EXPECT_EQ(metrics.at("jobs_scheduled"), 3u);
    EXPECT_EQ(metrics.at("jobs_failed"), 0u);
    EXPECT_EQ(metrics.at("delete_chunk_jobs_scheduled"), 3u);
    EXPECT_EQ(metrics.at("delete_chunk_jobs_failed"), 0u);
    EXPECT_EQ(metrics.at("delete_chunk_job_schedule_failures"), 0u);
    EXPECT_EQ(metrics.at("delete_chunks"), 3u);
    EXPECT_EQ(metrics.at("delete_blob_keys_per_chunk"), 2u);
    EXPECT_EQ(metrics.at("delete_blob_attempts_no_response"), 0u);
    EXPECT_EQ(metrics.at("delete_blob_keys_resent"), 0u);

    const auto pair = [&](size_t i) { return std::pair{pending[i].key, pending[i].token.value}; };
    std::vector<Request> expected{{pair(0), pair(1)}, {pair(3), pair(4)}, {pair(5)}};
    /// Workers may reach the backend in any order. Preserve the order within each request.
    std::sort(sent.begin(), sent.end());
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(sent, expected);

    sent.clear();
    store->renewWatermarkOnce();
    runRegularRoundReclaiming(gc);
    EXPECT_TRUE(sent.empty());
    EXPECT_EQ(rows->rows.back().at("delete_chunks"), 0u);
    EXPECT_EQ(rows->rows.back().at("delete_blob_keys_per_chunk"), 0u);
}

#if USE_AWS_S3
TEST(CASGCRedeleteConcurrency, CountsRefusedAttemptsAcrossInlineAndPooledChunks)
{
    for (const auto & [concurrency, shards] : {std::pair{1u, 1u}, std::pair{4u, 1u}, std::pair{4u, static_cast<unsigned>(kShards)}})
    {
        SCOPED_TRACE(concurrency);
        SCOPED_TRACE(shards);
        auto backend = std::make_shared<RedeleteDiagnosticsBackend>();
        backend->pinConditionalBatchDeleteSupport(true);
        auto store = openPoolWithIoConcurrency(backend, concurrency, shards, 0, {}, std::nullopt, 2);
        Gc gc(store, kGc);
        ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));
        ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));
        const bool fail_worker = concurrency > 1 && shards == 1;
        const auto pending = previewPendingDeletes(gc);
        ASSERT_EQ(pending.size(), kBlobs);
        backend->delete_chunk_hook = [&](const auto & removals, TransportAccess & access)
        {
            if (access.attemptNo() == 1)
                throw DB::S3Exception(Aws::S3::S3Errors::NETWORK_CONNECTION, "Connection refused");
            if (fail_worker && removals.front().key == pending.front().key)
                throw std::runtime_error("terminal delete failure");
        };
        auto rows = std::make_shared<PendingDeletesRows>();
        gc.setPhaseSink(recordPendingDeletes(rows));
        if (fail_worker)
        {
            EXPECT_THROW(runRegularRoundReclaiming(gc), std::runtime_error);
        }
        else
        {
            EXPECT_EQ(runRegularRoundReclaiming(gc).deleted, kBlobs);
        }
        ASSERT_EQ(rows->rows.size(), 1u);
        const auto & metrics = rows->rows.front();
        EXPECT_EQ(metrics.at("delete_blob_attempts_no_response"), metrics.at("delete_chunks"));
        EXPECT_EQ(metrics.at("delete_blob_keys_resent"), kBlobs);
        EXPECT_EQ(metrics.at("jobs_failed"), static_cast<uint64_t>(fail_worker));
    }
}
#endif

TEST(CASGCRedeleteConcurrency, BlobDeleteKeyBudgetBoundsConcurrentRequests)
{
    constexpr uint64_t blob_count = 11;
    auto backend = std::make_shared<BlobRemoveWitnessBackend>();
    backend->pinConditionalBatchDeleteSupport(true);
    auto store = openPoolWithIoConcurrency(backend, 3, 1, 0, {}, std::nullopt, kBulkDeleteMaxKeys, 10);
    Gc gc(store, kGc);
    ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc, blob_count));

    auto rows = std::make_shared<PendingDeletesRows>();
    gc.setPhaseSink(recordPendingDeletes(rows));
    backend->arm(/*overlap_keys=*/9, /*full_chunk_keys=*/3);
    for (size_t round = 0; round < 8 && !allBlobsAbsent(*backend, *store, blob_count); ++round)
    {
        runRegularRoundReclaiming(gc);
        store->renewWatermarkOnce();
    }
    EXPECT_TRUE(allBlobsAbsent(*backend, *store, blob_count));
    auto sizes = backend->requestSizes();
    std::sort(sizes.begin(), sizes.end());
    EXPECT_EQ(sizes, (std::vector<size_t>{2, 3, 3, 3}));
    EXPECT_EQ(backend->peakInFlight(), 9u);
    EXPECT_EQ(rows->total("deleted"), blob_count);
    EXPECT_EQ(rows->total("delete_chunks"), 4u);
    for (const auto & row : rows->rows)
        EXPECT_EQ(row.at("delete_blob_keys_per_chunk"), row.at("delete_chunks") ? 3u : 0u);
}

TEST(CASGCRedeleteConcurrency, BlobDeleteChunkSizeHonorsTheSmallestLimit)
{
    struct Limits
    {
        uint64_t workers;
        uint64_t budget;
        uint64_t configured_chunk_keys;
        bool storage_supports_batch;
        size_t expected_chunk_keys;
    };
    constexpr Limits cases[] = {
        {3, 3, 1000, true, 1}, /// One key per worker.
        {1, 1, 1000, true, 1}, /// Inline execution.
        {2, 12, 2, true, 2},   /// Configured per-request limit.
        {2, 12, 4, false, 1},  /// Single-key storage.
    };
    for (const auto & limits : cases)
    {
        SCOPED_TRACE(::testing::Message() << "workers=" << limits.workers << ", budget=" << limits.budget
                                          << ", configured_chunk_keys=" << limits.configured_chunk_keys
                                          << ", storage_supports_batch=" << limits.storage_supports_batch);
        auto backend = std::make_shared<BlobRemoveWitnessBackend>();
        backend->pinConditionalBatchDeleteSupport(limits.storage_supports_batch);
        auto store = openPoolWithIoConcurrency(backend, limits.workers, 1, 0, {}, std::nullopt, limits.configured_chunk_keys, limits.budget);
        Gc gc(store, kGc);
        ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));
        ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kReplacedBlob));

        auto rows = std::make_shared<PendingDeletesRows>();
        gc.setPhaseSink(recordPendingDeletes(rows));
        backend->arm(1);
        EXPECT_EQ(runRegularRoundReclaiming(gc).deleted, kBlobs);
        EXPECT_EQ(backend->requestSizes(), std::vector<size_t>(kBlobs / limits.expected_chunk_keys, limits.expected_chunk_keys));
        ASSERT_EQ(rows->rows.size(), 1u);
        EXPECT_EQ(rows->rows.front().at("delete_blob_keys_per_chunk"), limits.expected_chunk_keys);
    }
}

TEST(CASGCRedeleteConcurrency, BlobDeletesActuallyOverlap)
{
    auto backend = std::make_shared<BlobRemoveWitnessBackend>();
    auto store = openPoolWithIoConcurrency(backend, 4);
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);

    backend->arm(2);
    for (int i = 0; i < 8 && !allBlobsAbsent(*backend, *store); ++i)
    {
        runRegularRoundReclaiming(gc);
        store->renewWatermarkOnce();
    }

    EXPECT_TRUE(allBlobsAbsent(*backend, *store));
    EXPECT_EQ(backend->requestSizes().size(), kBlobs);
    EXPECT_GT(backend->peakInFlight(), 1u);
}

TEST(CASGCRedeleteConcurrency, ConcurrencyOneDeletesSequentially)
{
    auto backend = std::make_shared<BlobRemoveWitnessBackend>();
    auto store = openPoolWithIoConcurrency(backend, 1);
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);
    auto rows = std::make_shared<PendingDeletesRows>();
    gc.setPhaseSink(recordPendingDeletes(rows));

    backend->arm(1);
    for (int i = 0; i < 8 && !allBlobsAbsent(*backend, *store); ++i)
    {
        runRegularRoundReclaiming(gc);
        store->renewWatermarkOnce();
    }

    EXPECT_TRUE(allBlobsAbsent(*backend, *store));
    EXPECT_EQ(backend->requestSizes().size(), kBlobs);
    EXPECT_EQ(backend->peakInFlight(), 1u);
    ASSERT_TRUE(rows->lastRowHas("jobs_scheduled"));
    EXPECT_EQ(rows->total("jobs_scheduled"), 0u) << "concurrency 1 must not use the pool";
    EXPECT_EQ(rows->total("delete_chunk_jobs_scheduled"), 0u);
    EXPECT_EQ(rows->total("delete_chunks"), kBlobs);
}

TEST(CASGCRedeleteConcurrency, WorkerRemoveFaultKeepsSiblingOutcomesAndPoolAlive)
{
    auto backend = std::make_shared<WorkerFaultBackend>();
    auto store = openPoolWithIoConcurrency(backend, 4);
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));

    backend->armRemoveFaults({blobKeyOf(*store, kFaultedBlob)});
    const auto failed_before = ProfileEvents::global_counters[ProfileEvents::CASGCRetiredBodyDeleteFailed];
    std::map<String, std::vector<OutcomeRow>> outcome_logs_before;
    collectOutcomeLogs(*backend, outcome_logs_before);
    RoundReport progress;
    EXPECT_ANY_THROW(gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress));
    store->renewWatermarkOnce();

    std::map<String, std::vector<OutcomeRow>> outcome_logs_after;
    collectOutcomeLogs(*backend, outcome_logs_after);
    EXPECT_EQ(outcome_logs_after.size(), outcome_logs_before.size());
    for (const auto & log : outcome_logs_after)
        EXPECT_TRUE(outcome_logs_before.contains(log.first)) << "the failed round wrote outcome log " << log.first;
    EXPECT_EQ(progress.bodies_deleted, kBlobs - 1);
    expectBodiesPresentOnlyFor(*backend, *store, {kFaultedBlob});

    const RoundReport next = runRegularRoundReclaiming(gc);
    store->renewWatermarkOnce();

    EXPECT_TRUE(backend->allFired()) << "the faulted blob delete never ran on a pool worker";
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASGCRetiredBodyDeleteFailed] - failed_before, 1u);
    /// The bodies the failed round deleted read absent at the next delete HEAD: `standing`, no request.
    EXPECT_EQ(next.bodies_deleted, 1u);
    EXPECT_EQ(next.deleted, 1u);
    EXPECT_EQ(next.absent, 0u);
    EXPECT_TRUE(allBlobsAbsent(*backend, *store));
}

TEST(CASGCRedeleteConcurrency, SequentialWorkerFailureStillAttemptsLaterEntries)
{
    auto backend = std::make_shared<WorkerFaultBackend>();
    auto store = openPoolWithIoConcurrency(backend, 1);
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));

    const auto preview = previewPendingDeletes(gc);
    ASSERT_GE(preview.size(), 2u);
    const String first_preview_key = preview.front().key;
    backend->armRemoveFaults({first_preview_key}, false);
    const auto failed_before = failedCounter();
    RoundReport progress;
    String message;
    try
    {
        gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress);
    }
    catch (const std::exception & e)
    {
        message = e.what();
    }
    store->renewWatermarkOnce();

    EXPECT_NE(message.find(first_preview_key), String::npos);
    EXPECT_TRUE(backend->allFired());
    EXPECT_EQ(progress.bodies_deleted, preview.size() - 1);
    EXPECT_EQ(progress.body_delete_failed, 1u);
    EXPECT_EQ(failedCounter() - failed_before, 1u);
    for (size_t i = 1; i < preview.size(); ++i)
    {
        OperationForTest op(*backend);
        EXPECT_FALSE((*op).head(preview[i].key, Retry::standard()).has_value()) << preview[i].key;
    }
}

TEST(CASGCRedeleteConcurrency, SameOutcomesAtConcurrencyOneAndFour)
{
    RedeleteRun one;
    RedeleteRun four;
    ASSERT_NO_FATAL_FAILURE(runRedeleteScenario(1, one));
    ASSERT_NO_FATAL_FAILURE(runRedeleteScenario(4, four));

    EXPECT_EQ(one.reports, four.reports);

    std::vector<std::vector<OutcomeRow>> logs_one;
    for (const auto & [key, rows] : one.outcome_logs)
        logs_one.push_back(rows);
    std::vector<std::vector<OutcomeRow>> logs_four;
    for (const auto & [key, rows] : four.outcome_logs)
        logs_four.push_back(rows);
    EXPECT_EQ(logs_one, logs_four);

    size_t deleted_rows = 0;
    for (const auto & rows : logs_one)
        deleted_rows += static_cast<size_t>(
            std::count_if(rows.begin(), rows.end(), [](const OutcomeRow & row) { return row.second == OutcomeKind::Deleted; }));
    EXPECT_EQ(deleted_rows, kBlobs) << "the scenario must delete every blob through the outcome log, or ordering is untested";
}

namespace
{

void driveUntilAllGraduated(Backend & backend, Gc & gc, const PoolPtr & store, uint64_t marked_blob)
{
    bool graduated = false;
    for (int i = 0; i < 8 && !graduated; ++i)
    {
        const RoundReport rep = runRegularRoundReclaiming(gc);
        store->renewWatermarkOnce();
        ASSERT_EQ(rep.bodies_deleted, 0u) << "no delete may run before the replacement is in place";
        graduated = rep.intent_confirmed == kBlobs;
    }
    ASSERT_TRUE(graduated) << "the six blobs never became pending together";

    const auto intent = intentKeyOfCurrentBody(backend, store->layout(), blobRefOf(marked_blob));
    ASSERT_TRUE(intent && objectPresent(backend, *intent)) << "the intent must exist before the delete round";
}

void expectOnlyReplacedBlobSurvives(Backend & backend, const Pool & store, const RoundReport & rep)
{
    EXPECT_EQ(rep.bodies_deleted, kBlobs);
    EXPECT_EQ(rep.deleted, kBlobs - 1);
    EXPECT_EQ(rep.replaced, 1u);

    for (uint64_t b = 1; b <= kBlobs; ++b)
    {
        OperationForTest op(backend);
        const bool body_present = (*op).head(blobKeyOf(store, b), Retry::standard()).has_value();
        EXPECT_EQ(body_present, b == kReplacedBlob) << "blob " << b;
    }

    std::map<String, std::vector<OutcomeRow>> logs;
    collectOutcomeLogs(backend, logs);
    size_t replaced_rows = 0;
    size_t deleted_rows = 0;
    for (const auto & [key, rows] : logs)
    {
        for (const auto & [ref, outcome] : rows)
        {
            if (outcome == OutcomeKind::Replaced)
            {
                EXPECT_EQ(ref, blobRefOf(kReplacedBlob));
                ++replaced_rows;
            }
            else if (outcome == OutcomeKind::Deleted)
            {
                EXPECT_NE(ref, blobRefOf(kReplacedBlob));
                ++deleted_rows;
            }
        }
    }
    EXPECT_EQ(replaced_rows, 1u);
    EXPECT_EQ(deleted_rows, kBlobs - 1);
}

}

TEST(CASGCRedeleteConcurrency, ReplacedBlobInsideParallelBatchSurvivesWhileSiblingsDelete)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolWithIoConcurrency(backend, 4);
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kReplacedBlob));

    {
        OperationForTest op(*backend);
        const auto current = (*op).read(blobKeyOf(*store, kReplacedBlob), Retry::standard());
        ASSERT_TRUE(current);
        ASSERT_TRUE(std::holds_alternative<Committed>(
            (*op).replace(blobKeyOf(*store, kReplacedBlob), current->bytes, current->etag, Retry::standard())));
    }

    /// The replaced body is seen at its delete HEAD: its row moves to the new token and no delete is sent.
    const RoundReport rep = runRegularRoundReclaiming(gc);
    store->renewWatermarkOnce();
    EXPECT_EQ(rep.bodies_deleted, kBlobs - 1);
    EXPECT_EQ(rep.deleted, kBlobs - 1);
    EXPECT_EQ(rep.replaced, 0u);
    for (uint64_t b = 1; b <= kBlobs; ++b)
    {
        OperationForTest op(*backend);
        EXPECT_EQ((*op).head(blobKeyOf(*store, b), Retry::standard()).has_value(), b == kReplacedBlob) << "blob " << b;
    }
}

TEST(CASGCRedeleteConcurrency, BlobReplacedBetweenHeadAndDeleteSurvivesWhileSiblingsDelete)
{
    auto backend = std::make_shared<RedeleteDiagnosticsBackend>();
    backend->pinConditionalBatchDeleteSupport(true);
    auto store = openPoolWithIoConcurrency(backend, 4, 1, 0, {}, std::nullopt, 2);
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kReplacedBlob));

    const String raced_key = blobKeyOf(*store, kReplacedBlob);
    const auto blob_keys = allBlobKeys(*store);
    const auto caller = std::this_thread::get_id();
    std::optional<String> replacement_token;
    backend->delete_chunk_hook = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess & access)
    {
        for (const auto & removal : removals)
        {
            if (removal.key != raced_key)
                continue;
            EXPECT_NE(std::this_thread::get_id(), caller);
            ASSERT_EQ(removals.size(), 2u);
            EXPECT_TRUE(std::any_of(removals.begin(), removals.end(), [&](const auto & sibling)
            {
                return sibling.key != raced_key && blob_keys.contains(sibling.key);
            }));
            const auto original = backend->read(raced_key, access);
            ASSERT_TRUE(original);
            const auto written = backend->write(raced_key, original->bytes, removal.expected_token, access);
            ASSERT_TRUE(written.has_value());
            replacement_token = *written;
        }
    };
    const RoundReport rep = runRegularRoundReclaiming(gc);
    backend->delete_chunk_hook = {};
    store->renewWatermarkOnce();

    ASSERT_TRUE(replacement_token);
    OperationForTest op(*backend);
    const auto survivor = (*op).head(raced_key, Retry::once());
    ASSERT_TRUE(survivor);
    EXPECT_EQ(PersistedEtag::capture(survivor->etag).value, *replacement_token);
    expectOnlyReplacedBlobSurvives(*backend, *store, rep);
}

TEST(CASGCRedeleteConcurrency, BlobAlreadyAbsentInsideParallelBatchGoesStanding)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolWithIoConcurrency(backend, 4);
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kAbsentBlob));

    {
        OperationForTest op(*backend);
        const auto current = (*op).head(blobKeyOf(*store, kAbsentBlob), Retry::standard());
        ASSERT_TRUE(current);
        ASSERT_EQ((*op).remove(blobKeyOf(*store, kAbsentBlob), current->etag, Retry::standard()), Removal::Removed);
    }

    /// The absent body is seen at its delete HEAD: its row goes `standing` and no delete is sent.
    const RoundReport rep = runRegularRoundReclaiming(gc);
    store->renewWatermarkOnce();
    EXPECT_EQ(rep.bodies_deleted, kBlobs - 1);
    EXPECT_EQ(rep.deleted, kBlobs - 1);
    EXPECT_EQ(rep.absent, 0u);
    EXPECT_EQ(rep.replaced, 0u);

    for (uint64_t b = 1; b <= kBlobs; ++b)
    {
        OperationForTest op(*backend);
        EXPECT_FALSE((*op).head(blobKeyOf(*store, b), Retry::standard()).has_value()) << "blob " << b;
    }

    std::map<String, std::vector<OutcomeRow>> logs;
    collectOutcomeLogs(*backend, logs);
    size_t absent_rows = 0;
    size_t deleted_rows = 0;
    for (const auto & [key, rows] : logs)
    {
        for (const auto & [ref, outcome] : rows)
        {
            if (outcome == OutcomeKind::Absent)
            {
                EXPECT_EQ(ref, blobRefOf(kAbsentBlob));
                ++absent_rows;
            }
            else if (outcome == OutcomeKind::Deleted)
            {
                EXPECT_NE(ref, blobRefOf(kAbsentBlob));
                ++deleted_rows;
            }
        }
    }
    EXPECT_EQ(absent_rows, 0u) << "no delete was sent for the absent body, so it has no outcome row";
    EXPECT_EQ(deleted_rows, kBlobs - 1);
}

namespace
{

uint64_t failedCounter()
{
    return ProfileEvents::global_counters[ProfileEvents::CASGCRetiredBodyDeleteFailed];
}

void expectBodiesPresentOnlyFor(Backend & backend, const Pool & store, const std::set<uint64_t> & present)
{
    for (uint64_t b = 1; b <= kBlobs; ++b)
        EXPECT_EQ(blobAbsent(backend, store.layout(), numberedBlobHash(b)), !present.contains(b)) << "blob " << b;
}

struct ApplyHookState
{
    std::atomic<bool> armed{false};
    BlobRef target{};
    size_t applied = 0;
};

}

TEST(CASGCRedeleteConcurrency, TwoWorkerFailuresAreEachCountedAndTheRoundThrowsOnce)
{
    auto backend = std::make_shared<WorkerFaultBackend>();
    auto store = openPoolWithIoConcurrency(backend, 4);
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));

    const auto preview = previewPendingDeletes(gc);
    const String faulted_key = blobKeyOf(*store, kFaultedBlob);
    const String replaced_key = blobKeyOf(*store, kReplacedBlob);
    const auto faulted_it = std::find_if(preview.begin(), preview.end(), [&](const Gc::PreviewEntry & entry)
    {
        return entry.key == faulted_key;
    });
    const auto replaced_it = std::find_if(preview.begin(), preview.end(), [&](const Gc::PreviewEntry & entry)
    {
        return entry.key == replaced_key;
    });
    ASSERT_NE(faulted_it, preview.end());
    ASSERT_NE(replaced_it, preview.end());
    const String first_fault_key = faulted_it < replaced_it ? faulted_key : replaced_key;

    backend->armRemoveFaults({faulted_key, replaced_key});
    auto rows = std::make_shared<PendingDeletesRows>();
    gc.setPhaseSink(recordPendingDeletes(rows));
    const auto failed_before = failedCounter();
    RoundReport progress;
    String message;
    try
    {
        gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress);
    }
    catch (const std::exception & e)
    {
        message = e.what();
    }
    store->renewWatermarkOnce();

    EXPECT_NE(message.find(first_fault_key), String::npos);
    EXPECT_TRUE(backend->allFired()) << "both faulted deletes must have run on pool workers";
    EXPECT_EQ(failedCounter() - failed_before, 2u);
    EXPECT_EQ(progress.bodies_deleted, kBlobs - 2);
    EXPECT_EQ(progress.body_delete_failed, 2u);
    ASSERT_EQ(rows->rows.size(), 1u);
    ASSERT_TRUE(rows->lastRowHas("jobs_failed")) << "the phase metrics must survive the round's exception";
    EXPECT_EQ(rows->total("jobs_scheduled"), kBlobs);
    EXPECT_EQ(rows->total("jobs_failed"), 2u);
    expectBodiesPresentOnlyFor(*backend, *store, {kFaultedBlob, kReplacedBlob});

    const RoundReport next = runRegularRoundReclaiming(gc);
    EXPECT_EQ(next.bodies_deleted, 2u);
    EXPECT_EQ(next.deleted, 2u);
    EXPECT_EQ(next.absent, 0u);
    EXPECT_TRUE(allBlobsAbsent(*backend, *store));
}

TEST(CASGCRedeleteConcurrency, ChunkFailuresAreReportedAfterWorkersFinishAndRethrowInFoldOrder)
{
    for (const uint64_t concurrency : {1, 4})
    {
        SCOPED_TRACE(concurrency);
        auto backend = std::make_shared<RedeleteDiagnosticsBackend>();
        backend->pinConditionalBatchDeleteSupport(true);
        auto store = openPoolWithIoConcurrency(backend, concurrency, 1, 0, {}, std::nullopt, 2);
        Gc gc(store, kGc);
        ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));
        ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));
        const auto pending = previewPendingDeletes(gc);
        ASSERT_EQ(pending.size(), kBlobs);

        const auto first = std::make_exception_ptr(std::runtime_error("injected chunk fault"));
        const auto last = std::make_exception_ptr(std::runtime_error("injected chunk fault"));
        backend->delete_chunk_hook = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess &)
        {
            ASSERT_EQ(removals.size(), 2u);
            if (removals.front().key == pending.front().key)
                std::rethrow_exception(first);
            if (removals.back().key == pending.back().key)
                std::rethrow_exception(last);
        };

        ScopedLogCapture capture("CasGc", "warning");
        auto rows = std::make_shared<PendingDeletesRows>();
        gc.setPhaseSink(recordPendingDeletes(rows));
        const auto failed_before = failedCounter();
        RoundReport progress;
        std::exception_ptr error;
        try
        {
            gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress);
        }
        catch (...)
        {
            error = std::current_exception();
        }
        backend->delete_chunk_hook = {};
        EXPECT_EQ(error, first);
        EXPECT_EQ(progress.bodies_deleted, 2u);
        EXPECT_EQ(progress.body_delete_failed, 4u);
        EXPECT_EQ(failedCounter() - failed_before, 4u);
        ASSERT_EQ(rows->rows.size(), 1u);
        const auto & metrics = rows->rows.front();
        EXPECT_EQ(metrics.at("jobs_failed"), concurrency == 1 ? 0u : 2u);
        EXPECT_EQ(metrics.at("delete_chunk_jobs_failed"), 2u);
        EXPECT_EQ(metrics.at("delete_chunk_job_schedule_failures"), 0u);
        EXPECT_EQ(metrics.at("delete_chunks"), 3u);
        EXPECT_EQ(metrics.at("delete_chunk_jobs_scheduled"), concurrency == 1 ? 0u : 3u);

        const String log = capture.captured();
        ASSERT_EQ(capture.count("Test delete chunk finished"), 3u);
        const auto warning = log.find("CAS gc: delete chunk job failed");
        ASSERT_NE(warning, String::npos);
        EXPECT_LT(log.rfind("Test delete chunk finished"), warning);
        EXPECT_EQ(capture.count("CAS gc: delete chunk job failed"), 2u);
        for (const size_t chunk_index : {0, 2})
            EXPECT_EQ(capture.count(fmt::format("shard 0, chunk {}, 2 keys, first key '{}'", chunk_index, pending[chunk_index * 2].key)), 1u);
        EXPECT_EQ(capture.count("injected chunk fault"), 2u);
        EXPECT_EQ(previewPendingDeletes(gc).size(), pending.size());
        for (size_t i = 0; i < pending.size(); ++i)
        {
            const bool failed = i < 2 || i >= 4;
            EXPECT_EQ(objectPresent(*backend, pending[i].key), failed);
        }
        store->renewWatermarkOnce();
        EXPECT_EQ(runRegularRoundReclaiming(gc).deleted, 4u);
        EXPECT_TRUE(allBlobsAbsent(*backend, *store));
    }
}

TEST(CASGCRedeleteConcurrency, DeleteMarkerInALaterChunkOutranksAnEarlierChunkFailure)
{
    class MarkerInLastChunkBackend final : public InMemoryBackend
    {
    public:
        String failing_key;
        String marker_key;

        std::vector<RawBatchRemoveResult> removeManyIfTokensMatch(
            const std::vector<RawConditionalRemove> & removals, TransportAccess & access) override
        {
            const auto contains = [&](const String & key)
            {
                return std::ranges::any_of(removals, [&](const RawConditionalRemove & removal) { return removal.key == key; });
            };
            if (contains(failing_key))
                throw std::runtime_error("injected chunk fault");
            if (contains(marker_key))
                return std::vector<RawBatchRemoveResult>(removals.size(), RawRemoval::DeleteMarker);
            return InMemoryBackend::removeManyIfTokensMatch(removals, access);
        }
    };

    for (const uint64_t concurrency : {1, 4})
    {
        SCOPED_TRACE(concurrency);
        auto backend = std::make_shared<MarkerInLastChunkBackend>();
        backend->pinConditionalBatchDeleteSupport(true);
        auto store = openPoolWithIoConcurrency(backend, concurrency, 1, 0, {}, std::nullopt, 2);
        Gc gc(store, kGc);
        ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));
        ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));
        const auto pending = previewPendingDeletes(gc);
        ASSERT_EQ(pending.size(), kBlobs);
        backend->failing_key = pending.front().key;
        backend->marker_key = pending.back().key;

        try
        {
            gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative);
            FAIL() << "the round must rethrow the failed chunks";
        }
        catch (const DB::Exception & e)
        {
            EXPECT_EQ(e.code(), DB::ErrorCodes::CAS_DELETE_MARKER) << e.message();
        }
        catch (const std::exception & e)
        {
            ADD_FAILURE() << "the earlier chunk's failure was rethrown instead of the delete marker: " << e.what();
        }
    }
}

TEST(CASGCRedeleteConcurrency, EnqueueRefusalDrainsSubmittedChunksAndReportsUnsubmittedBodies)
{
    constexpr size_t chunk_size = 4;
    for (const size_t refused_chunk : {0, 1})
    {
        SCOPED_TRACE(refused_chunk);
        auto backend = std::make_shared<InMemoryBackend>();
        backend->pinConditionalBatchDeleteSupport(true);
        auto store = openPoolWithIoConcurrency(backend, 4, 1, 0, {}, refused_chunk, chunk_size);
        Gc gc(store, kGc);
        ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));
        ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));
        const auto pending = previewPendingDeletes(gc);
        ASSERT_EQ(pending.size(), kBlobs);
        const size_t submitted = refused_chunk * chunk_size;
        const size_t unsent = pending.size() - submitted;

        ScopedLogCapture capture("CasGc", "warning");
        auto rows = std::make_shared<PendingDeletesRows>();
        gc.setPhaseSink(recordPendingDeletes(rows));
        RoundReport progress;
        expectThrowsCode(DB::ErrorCodes::CANNOT_SCHEDULE_TASK, [&]
        {
            gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress);
        });
        const String log = capture.captured();
        EXPECT_EQ(capture.count("CAS gc: scheduling delete chunk job failed"), 1u);
        EXPECT_NE(log.find(pending[submitted].key), String::npos);
        EXPECT_NE(log.find(std::to_string(unsent) + " re-delete entries were not submitted"), String::npos);
        EXPECT_EQ(progress.bodies_deleted, submitted);
        EXPECT_EQ(progress.body_delete_failed, 1u);
        ASSERT_EQ(rows->rows.size(), 1u);
        const auto & metrics = rows->rows.front();
        EXPECT_EQ(metrics.at("jobs_failed"), 0u);
        EXPECT_EQ(metrics.at("jobs_scheduled"), refused_chunk);
        EXPECT_EQ(metrics.at("delete_chunk_jobs_scheduled"), refused_chunk);
        EXPECT_EQ(metrics.at("delete_chunk_jobs_failed"), 0u);
        EXPECT_EQ(metrics.at("delete_chunk_job_schedule_failures"), 1u);
        EXPECT_EQ(metrics.at("delete_chunks"), refused_chunk);
        EXPECT_EQ(metrics.at("delete_blob_keys_per_chunk"), chunk_size);
        EXPECT_EQ(metrics.at("delete_blob_keys_resent"), 0u);
        EXPECT_EQ(previewPendingDeletes(gc).size(), pending.size());
        for (size_t i = 0; i < pending.size(); ++i)
            EXPECT_EQ(objectPresent(*backend, pending[i].key), i >= submitted) << pending[i].key;

        store->renewWatermarkOnce();
        const auto next = runRegularRoundReclaiming(gc);
        EXPECT_EQ(next.deleted, unsent);
        EXPECT_EQ(next.absent, 0u);
        EXPECT_TRUE(allBlobsAbsent(*backend, *store));
    }
}

TEST(CASGCRedeleteConcurrency, WorkerHeadFaultIsCountedAndRetriedNextRound)
{
    auto backend = std::make_shared<WorkerFaultBackend>();
    auto store = openPoolWithIoConcurrency(backend, 4);
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));

    backend->armHeadFaults({blobKeyOf(*store, kFaultedBlob)});
    auto rows = std::make_shared<PendingDeletesRows>();
    gc.setPhaseSink(recordPendingDeletes(rows));
    const auto failed_before = failedCounter();
    RoundReport progress;
    EXPECT_ANY_THROW(gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress));
    store->renewWatermarkOnce();

    EXPECT_TRUE(backend->allFired()) << "the faulted HEAD must have run on a read-ahead worker";
    EXPECT_EQ(failedCounter() - failed_before, 1u);
    /// The HEAD runs in the fold, so its failure ends the round before the delete batch starts.
    EXPECT_EQ(progress.bodies_deleted, 0u);
    EXPECT_EQ(progress.body_delete_failed, 1u);
    EXPECT_TRUE(rows->rows.empty());
    expectBodiesPresentOnlyFor(*backend, *store, {1, 2, 3, 4, 5, 6});

    const RoundReport next = runRegularRoundReclaiming(gc);
    EXPECT_EQ(next.bodies_deleted, kBlobs);
    EXPECT_EQ(next.deleted, kBlobs);
    EXPECT_EQ(next.absent, 0u);
    EXPECT_TRUE(allBlobsAbsent(*backend, *store));
}

TEST(CASGCRedeleteConcurrency, SchedulingFailureAttemptsNothingAndTheNextRoundReclaims)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolWithIoConcurrency(backend, 4);
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));

    SCOPE_EXIT({ CannotAllocateThreadFaultInjector::setFaultProbability(0); });
    auto injected = std::make_shared<std::atomic<bool>>(false);
    auto rows = std::make_shared<PendingDeletesRows>();
    gc.setPhaseSink(recordPendingDeletes(rows, [injected](const GcPhaseRecord & rec)
    {
        if (rec.phase == "fold_seal_write")
        {
            CannotAllocateThreadFaultInjector::setFaultProbability(1.0);
            injected->store(true);
        }
        else if (rec.phase == "pending_deletes")
        {
            CannotAllocateThreadFaultInjector::setFaultProbability(0);
        }
    }));

    const auto failed_before = failedCounter();
    RoundReport progress;
    int code = 0;
    try
    {
        gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress);
    }
    catch (const DB::Exception & e)
    {
        code = e.code();
    }
    gc.setPhaseSink({});
    CannotAllocateThreadFaultInjector::setFaultProbability(0);
    store->renewWatermarkOnce();

    ASSERT_TRUE(injected->load()) << "the fault was never armed before pending_deletes";
    EXPECT_EQ(code, DB::ErrorCodes::CANNOT_SCHEDULE_TASK);
    EXPECT_EQ(progress.bodies_deleted, 0u);
    EXPECT_EQ(progress.body_delete_failed, 1u);
    EXPECT_EQ(failedCounter() - failed_before, 1u);
    ASSERT_EQ(rows->rows.size(), 1u);
    ASSERT_TRUE(rows->lastRowHas("jobs_scheduled"));
    EXPECT_EQ(rows->total("jobs_scheduled"), 0u);
    EXPECT_EQ(rows->total("jobs_failed"), 0u);
    EXPECT_EQ(rows->total("delete_chunk_job_schedule_failures"), 1u);
    EXPECT_EQ(rows->total("delete_chunk_jobs_failed"), 0u);
    EXPECT_EQ(rows->total("delete_chunks"), 0u);
    expectBodiesPresentOnlyFor(*backend, *store, {1, 2, 3, 4, 5, 6});

    const RoundReport next = runRegularRoundReclaiming(gc);
    EXPECT_EQ(next.bodies_deleted, kBlobs);
    EXPECT_EQ(next.deleted, kBlobs);
    EXPECT_TRUE(allBlobsAbsent(*backend, *store));
}

/// A re-delete worker that fails to join the manual round's query deletes nothing: outside the query its request would
/// not see the query's stop. Its job fails and the round fails before its commit. The failpoint fails one switch only,
/// so the other jobs run in the query and delete.
TEST(CASGCRedeleteConcurrency, WorkerOutsideTheRoundsQueryDeletesNothing)
{
    CAS_SKIP_WITHOUT_FAILPOINTS();
    constexpr size_t keys_per_chunk = 2;
    auto backend = std::make_shared<InMemoryBackend>();
    backend->pinConditionalBatchDeleteSupport(true);
    auto store = openPoolWithIoConcurrency(backend, 4, 1, 0, {}, std::nullopt, keys_per_chunk);
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));

    SCOPE_EXIT({ DB::FailPointInjection::disableFailPoint(DB::FailPoints::thread_group_switcher_post_attach_failure); });
    std::atomic<bool> armed{false};
    gc.setPhaseSink([&](const GcPhaseRecord & rec)
    {
        /// Armed after the round's own attach and its read-ahead, so a re-delete worker's switch is the one that fails.
        if (rec.phase == "fold_seal_write")
        {
            DB::FailPointInjection::enableFailPoint(DB::FailPoints::thread_group_switcher_post_attach_failure);
            armed = true;
        }
        else if (rec.phase == "pending_deletes")
        {
            DB::FailPointInjection::disableFailPoint(DB::FailPoints::thread_group_switcher_post_attach_failure);
        }
    });

    RoundReport progress;
    int code = 0;
    String message;
    onKillableQueryThread([&](CasKillableQuery &)
    {
        try
        {
            gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress);
        }
        catch (const DB::Exception & e)
        {
            code = e.code();
            message = e.message();
        }
    });
    gc.setPhaseSink({});

    ASSERT_TRUE(armed.load()) << "the round never reached its fold seal";
    EXPECT_EQ(code, DB::ErrorCodes::CANNOT_SCHEDULE_TASK) << message;
    EXPECT_EQ(progress.body_delete_failed, keys_per_chunk);
    EXPECT_EQ(progress.bodies_deleted, kBlobs - keys_per_chunk);
    size_t present = 0;
    for (uint64_t blob = 1; blob <= kBlobs; ++blob)
        present += blobAbsent(*backend, store->layout(), numberedBlobHash(blob)) ? 0 : 1;
    EXPECT_EQ(present, keys_per_chunk) << "the worker outside the query must leave its whole chunk intact";
}

TEST(CASGCRedeleteConcurrency, EnqueueRefusalYieldsToLowerIndexWorkerFailure)
{
    auto backend = std::make_shared<WorkerFaultBackend>();
    auto store = openPoolWithIoConcurrency(backend, 4, 1, 0, {}, 3);
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));

    const auto preview = previewPendingDeletes(gc);
    ASSERT_EQ(preview.size(), kBlobs);
    const String first_preview_key = preview.front().key;
    backend->armRemoveFaults({first_preview_key});
    auto rows = std::make_shared<PendingDeletesRows>();
    gc.setPhaseSink(recordPendingDeletes(rows));
    const auto failed_before = failedCounter();
    RoundReport progress;
    String message;
    try
    {
        gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress);
    }
    catch (const std::exception & e)
    {
        message = e.what();
    }
    store->renewWatermarkOnce();

    EXPECT_EQ(progress.body_delete_failed, 2u);
    EXPECT_EQ(failedCounter() - failed_before, 2u);
    EXPECT_EQ(rows->total("jobs_scheduled"), 3u);
    EXPECT_EQ(rows->total("jobs_failed"), 1u);
    EXPECT_EQ(rows->total("delete_chunk_jobs_scheduled"), 3u);
    EXPECT_EQ(rows->total("delete_chunk_jobs_failed"), 1u);
    EXPECT_EQ(rows->total("delete_chunk_job_schedule_failures"), 1u);
    EXPECT_NE(message.find(first_preview_key), String::npos);
    EXPECT_EQ(message.find("Injected CAS GC re-delete enqueue refusal"), String::npos);
    EXPECT_TRUE(backend->allFired());
    for (size_t i = 0; i < preview.size(); ++i)
    {
        OperationForTest op(*backend);
        const bool body_present = (*op).head(preview[i].key, Retry::standard()).has_value();
        EXPECT_EQ(body_present, i == 0 || i >= 3) << preview[i].key;
    }

    const RoundReport next = runRegularRoundReclaiming(gc);
    store->renewWatermarkOnce();
    EXPECT_EQ(next.body_delete_failed, 0u);
    /// Only the bodies the failed round left (the first and every unscheduled one) are deleted; the two it
    /// deleted go `standing` at their delete HEAD.
    EXPECT_EQ(next.bodies_deleted, kBlobs - 2);
    EXPECT_TRUE(allBlobsAbsent(*backend, *store));
}

TEST(CASGCRedeleteConcurrency, SingletonWorkerFailureIsCountedWithoutScheduling)
{
    auto backend = std::make_shared<WorkerFaultBackend>();
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
    config.gc_io_concurrency = 4;
    config.gc_round_redelete_budget = 1;
    auto store = Pool::open(backend, std::move(config));
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));

    const auto preview = previewPendingDeletes(gc);
    ASSERT_FALSE(preview.empty());
    const String first_preview_key = preview.front().key;
    backend->armRemoveFaults({first_preview_key}, false);
    auto rows = std::make_shared<PendingDeletesRows>();
    gc.setPhaseSink(recordPendingDeletes(rows));
    const auto failed_before = failedCounter();
    RoundReport progress;
    String message;
    try
    {
        gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress);
    }
    catch (const std::exception & e)
    {
        message = e.what();
    }
    store->renewWatermarkOnce();

    EXPECT_NE(message.find(first_preview_key), String::npos);
    EXPECT_TRUE(backend->allFired());
    EXPECT_EQ(progress.body_delete_failed, 1u);
    EXPECT_EQ(failedCounter() - failed_before, 1u);
    EXPECT_EQ(rows->total("jobs_scheduled"), 0u);
    EXPECT_EQ(rows->total("jobs_failed"), 0u);
    EXPECT_EQ(rows->total("delete_chunk_jobs_scheduled"), 0u);
    EXPECT_EQ(rows->total("delete_chunk_jobs_failed"), 1u);
    EXPECT_EQ(rows->total("delete_chunks"), 1u);
}

TEST(CASGCRedeleteConcurrency, ShardedPoolDeletesEveryShard)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolWithIoConcurrency(backend, 4, kShards);
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);

    std::set<uint64_t> expected_shards;
    for (uint64_t b = 1; b <= kBlobs; ++b)
        expected_shards.insert(blobShard(blobRefOf(b), kShards));
    ASSERT_GT(expected_shards.size(), 1u) << "the blobs must spread over several shards, or sharding is untested";

    std::map<String, std::vector<OutcomeRow>> logs;
    size_t deleted = 0;
    for (int i = 0; i < 8 && !allBlobsAbsent(*backend, *store); ++i)
    {
        const RoundReport rep = runRegularRoundReclaiming(gc);
        store->renewWatermarkOnce();
        deleted += rep.deleted;
        collectOutcomeLogs(*backend, logs);
    }
    EXPECT_TRUE(allBlobsAbsent(*backend, *store));
    EXPECT_EQ(deleted, kBlobs);

    std::set<uint64_t> shards_with_rows;
    size_t deleted_rows = 0;
    for (const auto & [key, rows] : logs)
    {
        const size_t slash = key.rfind('/');
        const uint64_t log_shard = std::stoull(key.substr(slash + 1, key.find('.', slash) - slash - 1));
        for (const auto & [ref, outcome] : rows)
        {
            if (outcome != OutcomeKind::Deleted)
                continue;
            EXPECT_EQ(blobShard(ref, kShards), log_shard) << key;
            shards_with_rows.insert(log_shard);
            ++deleted_rows;
        }
    }
    EXPECT_EQ(deleted_rows, kBlobs);
    EXPECT_EQ(shards_with_rows, expected_shards);
}

TEST(CASGCRedeleteConcurrency, ApplyPhaseFaultLeavesEveryEntryForTheNextRound)
{
    auto state = std::make_shared<ApplyHookState>();
    auto backend = std::make_shared<InMemoryBackend>();
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
    config.gc_io_concurrency = 4;
    config.gc_redelete_apply_hook_for_test = [state](const BlobRef & ref)
    {
        if (!state->armed.load())
            return;
        if (ref == state->target)
        {
            state->armed.store(false);
            throw std::runtime_error("injected apply fault");
        }
        ++state->applied;
    };
    auto store = Pool::open(backend, std::move(config));
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));

    state->target = blobRefOf(kFaultedBlob);
    state->armed.store(true);
    const auto failed_before = failedCounter();
    RoundReport progress;
    String message;
    try
    {
        gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress);
    }
    catch (const std::exception & e)
    {
        message = e.what();
    }
    store->renewWatermarkOnce();

    EXPECT_NE(message.find("injected apply fault"), String::npos) << message;
    EXPECT_EQ(progress.bodies_deleted, state->applied);
    EXPECT_EQ(failedCounter() - failed_before, 0u) << "a failed apply is not a failed delete";
    EXPECT_TRUE(allBlobsAbsent(*backend, *store)) << "every delete finished before the apply walk started";

    /// The next round's delete HEADs find every body gone: each row goes `standing` with no delete.
    const RoundReport next = runRegularRoundReclaiming(gc);
    EXPECT_EQ(next.bodies_deleted, 0u);
    EXPECT_EQ(next.deleted, 0u);
    EXPECT_TRUE(previewPendingDeletes(gc).empty()) << "every row left `pending`";
}

namespace
{

struct BlobDeleteEvents
{
    std::mutex mutex;
    std::map<String, String> outcome_by_key;
    size_t count = 0;

    CasEventSink sink()
    {
        return [this](CasEvent event)
        {
            if (event.type != CasEventType::BlobDelete)
                return;
            std::lock_guard lock(mutex);
            outcome_by_key[event.detail["key"]] = event.outcome;
            ++count;
        };
    }

    std::pair<std::map<String, String>, size_t> take()
    {
        std::lock_guard lock(mutex);
        auto result = std::make_pair(std::move(outcome_by_key), count);
        outcome_by_key.clear();
        count = 0;
        return result;
    }
};

}

TEST(CASGCRedeleteConcurrency, BlobDeleteEventsMatchAppliedEntriesInAFailedRound)
{
    auto events = std::make_shared<BlobDeleteEvents>();
    auto backend = std::make_shared<WorkerFaultBackend>();
    auto store = openPoolWithIoConcurrency(backend, 4, 1, 0, events->sink());
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));
    ASSERT_EQ(events->take().second, 0u) << "no blob delete may be reported before the redelete round";

    backend->armRemoveFaults({blobKeyOf(*store, kFaultedBlob)});
    EXPECT_ANY_THROW(runRegularRoundReclaiming(gc));
    store->renewWatermarkOnce();
    ASSERT_TRUE(backend->allFired());

    auto [failed_round, failed_round_count] = events->take();
    EXPECT_EQ(failed_round_count, kBlobs - 1);
    EXPECT_FALSE(failed_round.contains(blobKeyOf(*store, kFaultedBlob))) << "a failed delete must not be reported";
    for (uint64_t b = 1; b <= kBlobs; ++b)
        if (b != kFaultedBlob)
            EXPECT_EQ(failed_round[blobKeyOf(*store, b)], "deleted") << "blob " << b;

    /// The next round deletes only the body the failed round left; the others read absent at their HEAD.
    runRegularRoundReclaiming(gc);
    auto [next_round, next_round_count] = events->take();
    EXPECT_EQ(next_round_count, 1u);
    EXPECT_EQ(next_round[blobKeyOf(*store, kFaultedBlob)], "deleted");
}

TEST(CASGCRedeleteConcurrency, ExhaustedMultiKeyRetryKeepsPublishedPendingState)
{
    constexpr size_t chunk_size = 3;
    auto events = std::make_shared<BlobDeleteEvents>();
    auto backend = std::make_shared<RedeleteDiagnosticsBackend>();
    backend->pinConditionalBatchDeleteSupport(true);
    /// Run chunks inline so expiring one request's virtual deadline cannot expire a sibling in flight.
    auto store = openPoolWithIoConcurrency(backend, 1, 1, 0, events->sink(), std::nullopt, chunk_size);
    const auto clock = VirtualRetryClock::installOn(store);
    Gc gc(store, kGc);
    ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));
    const auto pending = previewPendingDeletes(gc);
    ASSERT_EQ(pending.size(), 2 * chunk_size);
    OperationForTest op(*backend);
    const auto & layout = store->layout();
    const auto read_state = [&] { return decodeGcState((*op).read(layout.gcStateKey(), Retry::once()).value().bytes); };
    const auto before = read_state();
    std::map<String, std::vector<OutcomeRow>> logs_before;
    collectOutcomeLogs(*backend, logs_before);
    const auto runs_before = runsForShard(*backend, layout, 0);
    ASSERT_FALSE(runs_before.empty());

    size_t physical_attempts = 0;
    std::optional<String> replacement_token;
    backend->delete_chunk_hook = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess & access)
    {
        ++physical_attempts;
        ASSERT_EQ(removals.size(), chunk_size);
        if (removals.front().key != pending[0].key)
            return;
        for (size_t i = 0; i < chunk_size; ++i)
        {
            EXPECT_EQ(removals[i].key, pending[i].key);
            EXPECT_EQ(removals[i].expected_token, pending[i].token.value);
        }
        if (access.attemptNo() == 1)
        {
            /// A was deleted when the response was lost. A writer replaced B, and C is still eligible.
            ASSERT_EQ(backend->remove(removals[0].key, removals[0].expected_token, access), Backend::RawRemoval::Removed);
            const auto original = backend->read(removals[1].key, access);
            ASSERT_TRUE(original);
            const auto written = backend->write(removals[1].key, original->bytes, removals[1].expected_token, access);
            ASSERT_TRUE(written.has_value());
            replacement_token = *written;
        }
        else
        {
            clock->advance(store->poolConfig().cas_request_budget.request_window_ms);
        }
        throw Poco::TimeoutException("lost conditional delete response");
    };

    auto rows = std::make_shared<PendingDeletesRows>();
    gc.setPhaseSink(recordPendingDeletes(rows));
    const auto failed_before = failedCounter();
    RoundReport progress;
    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "policy deadline after 2 attempt(s)", [&]
    {
        gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress);
    });
    backend->delete_chunk_hook = {};

    ASSERT_TRUE(replacement_token);
    EXPECT_EQ(physical_attempts, 3u);
    ASSERT_EQ(rows->rows.size(), 1u);
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), chunk_size);
    EXPECT_EQ(rows->total("delete_chunks"), 2u);
    EXPECT_EQ(rows->total("jobs_failed"), 0u);
    EXPECT_EQ(rows->total("delete_chunk_jobs_failed"), 1u);
    EXPECT_EQ(progress.body_delete_failed, chunk_size);
    EXPECT_EQ(failedCounter() - failed_before, chunk_size);
    EXPECT_EQ(progress.bodies_deleted, chunk_size);
    /// GC copies per-outcome totals into the report after writing the outcome logs. This round threw before that step.
    EXPECT_EQ(progress.deleted, 0u);
    EXPECT_EQ(progress.absent, 0u);
    EXPECT_EQ(progress.replaced, 0u);

    const auto after = read_state();
    EXPECT_EQ(after.round, before.round);
    EXPECT_EQ(after.snap_generation, before.snap_generation);
    EXPECT_EQ(after.snap_attempt, before.snap_attempt);
    std::map<String, std::vector<OutcomeRow>> logs_after;
    collectOutcomeLogs(*backend, logs_after);
    EXPECT_EQ(logs_after, logs_before);
    EXPECT_EQ(runsForShard(*backend, layout, 0), runs_before);
    const auto still_pending = previewPendingDeletes(gc);
    ASSERT_EQ(still_pending.size(), pending.size());
    const auto [reported, count] = events->take();
    EXPECT_EQ(count, chunk_size);
    std::map<String, String> expected_events;
    for (size_t i = 0; i < pending.size(); ++i)
    {
        const auto & entry = pending[i];
        EXPECT_EQ(still_pending[i].key, entry.key);
        EXPECT_EQ(still_pending[i].token.value, entry.token.value);
        const auto body = (*op).head(entry.key, Retry::once());
        EXPECT_EQ(body.has_value(), i == 1 || i == 2) << entry.key;
        ASSERT_TRUE(entry.token.canonical());
        EXPECT_TRUE(objectPresent(*backend, layout.blobIntentKey(entry.ref, *entry.token.canonical()))) << entry.key;
        if (i >= chunk_size)
            expected_events.emplace(entry.key, "deleted");
    }
    EXPECT_EQ(reported, expected_events);

    rows->rows.clear();
    store->renewWatermarkOnce();
    const RoundReport next = runRegularRoundReclaiming(gc);
    /// The fold sees four absent bodies, the replacement, and just one body that still matches.
    EXPECT_EQ(next.bodies_deleted, 1u);
    EXPECT_EQ(next.absent, 0u);
    EXPECT_EQ(next.replaced, 0u);
    EXPECT_EQ(next.deleted, 1u);
    EXPECT_EQ(next.body_delete_failed, 0u);
    EXPECT_EQ(rows->total("delete_chunks"), 1u);
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), 0u);
    EXPECT_EQ(read_state().round, before.round + 1);
    const auto recovered_preview = gc.previewDeletes();
    ASSERT_EQ(recovered_preview.deletes.size(), pending.size());
    for (size_t i = 0; i < pending.size(); ++i)
    {
        const auto & entry = pending[i];
        const auto & row = recovered_preview.deletes[i];
        EXPECT_EQ(row.ref, entry.ref);
        const String old_intent = layout.blobIntentKey(entry.ref, *entry.token.canonical());
        const auto body = (*op).head(entry.key, Retry::once());
        if (i == 1)
        {
            EXPECT_EQ(row.reason, "pending");
            EXPECT_EQ(row.key, entry.key);
            EXPECT_EQ(row.token.value, *replacement_token);
            ASSERT_TRUE(body);
            EXPECT_EQ(PersistedEtag::capture(body->etag).value, *replacement_token);
            ASSERT_TRUE(body->etag.canonical());
            EXPECT_TRUE(objectPresent(*backend, layout.blobIntentKey(entry.ref, *body->etag.canonical())));
        }
        else
        {
            EXPECT_EQ(row.reason, "standing");
            EXPECT_EQ(row.key, old_intent);
            EXPECT_FALSE(body) << entry.key;
        }
        EXPECT_EQ(objectPresent(*backend, old_intent), i != 1) << entry.key;
    }
    const std::map<String, String> expected_recovery{{pending[2].key, "deleted"}};
    const auto [recovered, recovered_count] = events->take();
    EXPECT_EQ(recovered_count, 1u);
    EXPECT_EQ(recovered, expected_recovery);
}

TEST(CASGCRedeleteConcurrency, OutcomeBudgetCapsAuditRowsButNotDeletes)
{
    constexpr uint64_t budget = 3;
    RedeleteRun one;
    RedeleteRun four;
    ASSERT_NO_FATAL_FAILURE(runRedeleteScenario(1, one, budget));
    ASSERT_NO_FATAL_FAILURE(runRedeleteScenario(4, four, budget));

    EXPECT_EQ(one.reports, four.reports);

    std::vector<std::vector<OutcomeRow>> logs_one;
    for (const auto & [key, rows] : one.outcome_logs)
        logs_one.push_back(rows);
    std::vector<std::vector<OutcomeRow>> logs_four;
    for (const auto & [key, rows] : four.outcome_logs)
        logs_four.push_back(rows);
    EXPECT_EQ(logs_one, logs_four) << "the capped rows must be the same entries in the same order at any concurrency";

    size_t rows_total = 0;
    for (const auto & rows : logs_four)
        rows_total += rows.size();
    EXPECT_EQ(rows_total, budget);

    uint64_t redeleted_total = 0;
    uint64_t deleted_total = 0;
    for (const auto & report : four.reports)
    {
        redeleted_total += report[0];
        deleted_total += report[1];
    }
    EXPECT_EQ(redeleted_total, kBlobs) << "the budget caps audit rows, never deletes";
    EXPECT_EQ(deleted_total, kBlobs) << "`deleted` counts every delete, not only those with an audit row";
}

TEST(CASGCRedeleteConcurrency, RoundsWithoutRedeletesWriteNoOutcomeLog)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolWithIoConcurrency(backend, 4, kShards);
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);

    std::map<String, std::vector<OutcomeRow>> logs;
    collectOutcomeLogs(*backend, logs);
    bool graduated = false;
    for (int i = 0; i < 8 && !graduated; ++i)
    {
        const RoundReport rep = runRegularRoundReclaiming(gc);
        store->renewWatermarkOnce();
        ASSERT_EQ(rep.bodies_deleted, 0u);
        ASSERT_EQ(rep.spared, 0u);
        graduated = rep.intent_confirmed == kBlobs;
        collectOutcomeLogs(*backend, logs);
    }
    ASSERT_TRUE(graduated) << "the scenario must reach graduation, or the rounds under test did nothing";

    for (const auto & [key, rows] : logs)
        ADD_FAILURE() << "a round without redeletes or spares wrote the outcome log " << key << " with " << rows.size() << " row(s)";
    EXPECT_TRUE(logs.empty());
}
