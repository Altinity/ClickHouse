#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <numeric>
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
#include <base/defines.h>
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
extern const int ABORTED;
extern const int CANNOT_SCHEDULE_TASK;
extern const int CAS_DELETE_MARKER;
extern const int LIMIT_EXCEEDED;
extern const int LOGICAL_ERROR;
extern const int NETWORK_ERROR;
extern const int NOT_IMPLEMENTED;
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

/// Holds every faulted request until `faults` of them arrived and `answers` other requests were answered, so the
/// faulted ones are in flight together and fail after the rest of the wave. Each request logs when it ends.
class HeldFaultsBackend : public InMemoryBackend
{
public:
    using Removals = std::vector<RawConditionalRemove>;

    void hold(size_t faults_, size_t answers_, std::function<bool(const Removals &)> is_faulted_,
              std::function<std::vector<RawBatchRemoveResult>(const Removals &)> answer_fault_)
    {
        faults = faults_;
        answers = answers_;
        is_faulted = std::move(is_faulted_);
        answer_fault = std::move(answer_fault_);
    }

    size_t requests() const { return request_count; }

    std::vector<RawBatchRemoveResult> removeManyIfTokensMatch(const Removals & removals, TransportAccess & access) override
    {
        ++request_count;
        SCOPE_EXIT({ LOG_WARNING(logger, "Test delete chunk finished"); });
        if (is_faulted && is_faulted(removals))
        {
            {
                std::unique_lock lock(mutex);
                ++faults_arrived;
                changed.notify_all();
                if (!changed.wait_for(lock, std::chrono::seconds(30), [&] { return faults_arrived >= faults && answered >= answers; }))
                    ADD_FAILURE() << faults_arrived << " of " << faults << " faulted requests and " << answered << " of " << answers
                                  << " answers were ever in flight together";
            }
            return answer_fault(removals);
        }
        auto result = InMemoryBackend::removeManyIfTokensMatch(removals, access);
        {
            std::lock_guard lock(mutex);
            ++answered;
        }
        changed.notify_all();
        return result;
    }

private:
    size_t faults = 0;
    size_t answers = 0;
    std::function<bool(const Removals &)> is_faulted;
    std::function<std::vector<RawBatchRemoveResult>(const Removals &)> answer_fault;
    std::atomic<size_t> request_count{0};
    std::mutex mutex;
    std::condition_variable changed;
    size_t faults_arrived = 0;
    size_t answered = 0;
    LoggerPtr logger = getLogger("CasGc");
};

template <typename BackendT>
PoolPtr openPoolWithIoConcurrency(
    std::shared_ptr<BackendT> backend,
    uint64_t concurrency,
    uint64_t gc_shards = 1,
    uint64_t outcome_entry_budget = 0,
    CasEventSink event_sink = {},
    std::optional<size_t> refuse_at_for_test = std::nullopt,
    uint64_t gc_bulk_delete_chunk_keys = kBulkDeleteMaxKeys)
{
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
    config.gc_io_concurrency = concurrency;
    config.gc_shards = gc_shards;
    config.gc_round_outcome_entry_budget = outcome_entry_budget;
    config.event_sink = std::move(event_sink);
    config.gc_io_pool_refuse_at_for_test = refuse_at_for_test;
    config.gc_bulk_delete_chunk_keys = gc_bulk_delete_chunk_keys;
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

    /// The value in the last row, 0 when it has none.
    UInt64 last(const String & key) const
    {
        if (rows.empty())
            return 0;
        const auto it = rows.back().find(key);
        return it == rows.back().end() ? 0 : it->second;
    }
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
    EXPECT_EQ(rows->total("jobs_scheduled"), 3u) << "four workers: three on the pool and the round thread";
    EXPECT_EQ(rows->total("jobs_failed"), 0u);
    EXPECT_EQ(rows->total("delete_chunks"), kBlobs);
}

TEST(CASGCRedeleteConcurrency, ConditionalDeleteBatchesAreRecorded)
{
    auto backend = std::make_shared<RedeleteDiagnosticsBackend>();
    backend->pinConditionalBatchDeleteSupport(true);
    auto store = openPoolWithIoConcurrency(backend, 3, 1, 0, {}, std::nullopt, 4);
    Gc gc(store, kGc);
    /// The wave starts at half of four.
    gc.setConditionalDeleteKeysPerChunkForTest(4);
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
    EXPECT_EQ(metrics.at("jobs_scheduled"), 2u) << "three chunks of two keys: two workers on the pool and the round thread";
    EXPECT_EQ(metrics.at("jobs_failed"), 0u);
    EXPECT_FALSE(metrics.contains("delete_chunk_jobs_scheduled")) << "`jobs_scheduled` carries the same value";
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
        auto store = openPoolWithIoConcurrency(backend, concurrency, shards, 0, {}, std::nullopt, 4);
        Gc gc(store, kGc);
        /// The wave starts at half of four.
        gc.setConditionalDeleteKeysPerChunkForTest(4);
        ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));
        ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));
        /// One run also fails the first row for good after its resend, so the counts are checked in a failed round too.
        const bool fail_row = concurrency > 1 && shards == 1;
        const auto pending = previewPendingDeletes(gc);
        ASSERT_EQ(pending.size(), kBlobs);
        backend->delete_chunk_hook = [&](const auto & removals, TransportAccess & access)
        {
            if (access.attemptNo() == 1)
                throw DB::S3Exception(Aws::S3::S3Errors::NETWORK_CONNECTION, "Connection refused");
            if (fail_row && removals.front().key == pending.front().key)
                throw std::runtime_error("terminal delete failure");
        };
        auto rows = std::make_shared<PendingDeletesRows>();
        gc.setPhaseSink(recordPendingDeletes(rows));
        if (fail_row)
            EXPECT_THROW(runRegularRoundReclaiming(gc), std::runtime_error);
        else
            EXPECT_EQ(runRegularRoundReclaiming(gc).deleted, kBlobs);
        ASSERT_EQ(rows->rows.size(), 1u);
        const auto & metrics = rows->rows.front();
        /// Every chunk's first attempt is refused. A two-key chunk comes back as two one-key chunks, whose second
        /// attempt deletes; so every key goes out alone once and is resent once.
        const uint64_t requeued_chunks = metrics.at("delete_chunks") - kBlobs;
        EXPECT_EQ(metrics.at("delete_blob_attempts_no_response"), metrics.at("delete_chunks"));
        EXPECT_EQ(metrics.at("delete_blob_keys_resent"), 2 * requeued_chunks + kBlobs);
        /// A shard of at most `concurrency` keys sends one key per request, so only the unsharded runs resend chunks.
        if (shards == 1 && concurrency > 1)
            EXPECT_GE(requeued_chunks, 1u);
        EXPECT_EQ(metrics.at("jobs_failed"), fail_row ? 1u : 0u);
    }
}
#endif

TEST(CASGCRedeleteConcurrency, ConfiguredChunkKeysBoundConcurrentRequests)
{
    constexpr uint64_t blob_count = 9;
    auto backend = std::make_shared<BlobRemoveWitnessBackend>();
    backend->pinConditionalBatchDeleteSupport(true);
    auto store = openPoolWithIoConcurrency(backend, 3, 1, 0, {}, std::nullopt, 6);
    Gc gc(store, kGc);
    /// The wave starts at half of six: one pass of three workers.
    gc.setConditionalDeleteKeysPerChunkForTest(6);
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
    EXPECT_EQ(sizes, (std::vector<size_t>{3, 3, 3}));
    EXPECT_EQ(backend->peakInFlight(), 9u);
    EXPECT_EQ(rows->total("deleted"), blob_count);
    EXPECT_EQ(rows->total("delete_chunks"), 3u);
    for (const auto & row : rows->rows)
        EXPECT_EQ(row.at("delete_blob_keys_per_chunk"), row.at("delete_chunks") ? 3u : 0u);
}

TEST(CASGCRedeleteConcurrency, BlobDeleteChunkSizeHonorsTheSmallestLimit)
{
    struct Limits
    {
        uint64_t workers;
        uint64_t configured_chunk_keys;
        bool storage_supports_batch;
        size_t start_keys;
        size_t expected_chunk_keys;
        std::vector<size_t> expected_requests;
    };
    const Limits cases[] = {
        {1, 1000, true, kBlobChunkStartKeys, 1, std::vector<size_t>(kBlobs, 1)}, /// A new `Gc`: one key per request.
        {1, 1000, true, 32, 16, {kBlobs}},                 /// Half the learned size: one chunk, inline.
        {3, 1000, true, 32, 16, {2, 2, 2}},                /// Three workers split a wave below the size.
        {3, 4, true, 16, 2, {2, 2, 2}},                    /// Half the configured limit, three workers.
        {1, 4, true, 16, 2, {2, 2, 2}},                    /// Half the configured limit, one worker.
        {2, 4, false, 16, 1, std::vector<size_t>(kBlobs, 1)}, /// Single-key storage.
    };
    for (const auto & limits : cases)
    {
        SCOPED_TRACE(::testing::Message() << "workers=" << limits.workers
                                          << ", configured_chunk_keys=" << limits.configured_chunk_keys
                                          << ", storage_supports_batch=" << limits.storage_supports_batch);
        auto backend = std::make_shared<BlobRemoveWitnessBackend>();
        backend->pinConditionalBatchDeleteSupport(limits.storage_supports_batch);
        auto store = openPoolWithIoConcurrency(backend, limits.workers, 1, 0, {}, std::nullopt, limits.configured_chunk_keys);
        Gc gc(store, kGc);
        gc.setConditionalDeleteKeysPerChunkForTest(limits.start_keys);
        ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));
        ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kReplacedBlob));

        auto rows = std::make_shared<PendingDeletesRows>();
        gc.setPhaseSink(recordPendingDeletes(rows));
        backend->arm(1);
        EXPECT_EQ(runRegularRoundReclaiming(gc).deleted, kBlobs);
        auto sizes = backend->requestSizes();
        std::sort(sizes.begin(), sizes.end());
        EXPECT_EQ(sizes, limits.expected_requests);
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
    EXPECT_EQ(rows->total("delete_chunks"), kBlobs);
}

TEST(CASGCRedeleteConcurrency, WorkerRemoveFaultKeepsSiblingOutcomesAndPoolAlive)
{
    auto backend = std::make_shared<WorkerFaultBackend>();
    auto store = openPoolWithIoConcurrency(backend, 4);
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));

    backend->armRemoveFaults({blobKeyOf(*store, kFaultedBlob)}, /*workers_only=*/false);
    const auto failed_before = ProfileEvents::global_counters[ProfileEvents::CASGCRetiredBodyDeleteFailed];
    std::map<String, std::vector<OutcomeRow>> outcome_logs_before;
    collectOutcomeLogs(*backend, outcome_logs_before);
    RoundReport progress;
    EXPECT_ANY_THROW(gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress));
    store->renewWatermarkOnce();
    ASSERT_TRUE(backend->allFired());

    std::map<String, std::vector<OutcomeRow>> outcome_logs_after;
    collectOutcomeLogs(*backend, outcome_logs_after);
    EXPECT_EQ(outcome_logs_after.size(), outcome_logs_before.size());
    for (const auto & log : outcome_logs_after)
        EXPECT_TRUE(outcome_logs_before.contains(log.first)) << "the failed round wrote outcome log " << log.first;
    /// A failed one-key request is final for its row only: every other row is still sent.
    EXPECT_EQ(progress.body_delete_failed, 1u);
    EXPECT_EQ(progress.bodies_deleted, kBlobs - 1);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASGCRetiredBodyDeleteFailed] - failed_before, 1u);
    EXPECT_FALSE(blobAbsent(*backend, store->layout(), numberedBlobHash(kFaultedBlob)));

    const RoundReport next = runRegularRoundReclaiming(gc);
    store->renewWatermarkOnce();
    /// The bodies the failed round deleted read absent at the next delete HEAD: `standing`, no request.
    EXPECT_EQ(next.bodies_deleted, 1u);
    EXPECT_EQ(next.deleted, 1u);
    EXPECT_EQ(next.absent, 0u);
    EXPECT_TRUE(allBlobsAbsent(*backend, *store));
}

TEST(CASGCRedeleteConcurrency, OneKeyFailureIsFinalForItsRowAndTheOtherRowsAreSent)
{
    /// Without batch support, and with batches turned off by `gc_bulk_delete_chunk_keys = 1`.
    for (const bool batch_supported : {false, true})
    {
        SCOPED_TRACE(batch_supported);
        auto backend = std::make_shared<WorkerFaultBackend>();
        if (batch_supported)
            backend->pinConditionalBatchDeleteSupport(true);
        auto store = openPoolWithIoConcurrency(backend, 1, 1, 0, {}, std::nullopt, batch_supported ? 1 : kBulkDeleteMaxKeys);
        Gc gc(store, kGc);
        publishThenDrop(*backend, store, gc);
        ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));

        const auto preview = previewPendingDeletes(gc);
        ASSERT_GE(preview.size(), 2u);
        const String first_preview_key = preview.front().key;
        backend->armRemoveFaults({first_preview_key}, false);
        ScopedLogCapture capture("CasGc", "warning");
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

        EXPECT_NE(message.find(first_preview_key), String::npos) << "the round fails with the row's error";
        EXPECT_TRUE(backend->allFired());
        EXPECT_EQ(progress.bodies_deleted, preview.size() - 1);
        EXPECT_EQ(progress.body_delete_failed, 1u);
        EXPECT_EQ(failedCounter() - failed_before, 1u);
        ASSERT_EQ(rows->rows.size(), 1u);
        EXPECT_EQ(rows->rows.front().at("delete_chunks"), preview.size());
        EXPECT_EQ(rows->rows.front().at("delete_chunk_jobs_failed"), 1u);
        EXPECT_EQ(rows->rows.front().at("jobs_failed"), 1u);
        EXPECT_EQ(rows->rows.front().at("delete_blob_keys_ceiling"), 0u) << "a one-key failure sets no ceiling";
        EXPECT_EQ(capture.count("re-delete entries were not sent after a failure"), 0u);
        for (const auto & entry : preview)
            EXPECT_EQ(objectPresent(*backend, entry.key), entry.key == first_preview_key) << entry.key;

        const RoundReport next = runRegularRoundReclaiming(gc);
        EXPECT_EQ(next.bodies_deleted, 1u);
        EXPECT_TRUE(allBlobsAbsent(*backend, *store));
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
    /// Three workers split the six keys into three requests of two; the wave starts at half of four.
    auto store = openPoolWithIoConcurrency(backend, 3, 1, 0, {}, std::nullopt, 4);
    Gc gc(store, kGc);
    gc.setConditionalDeleteKeysPerChunkForTest(4);
    publishThenDrop(*backend, store, gc);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kReplacedBlob));

    const String raced_key = blobKeyOf(*store, kReplacedBlob);
    const auto blob_keys = allBlobKeys(*store);
    std::optional<String> replacement_token;
    backend->delete_chunk_hook = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess & access)
    {
        for (const auto & removal : removals)
        {
            if (removal.key != raced_key)
                continue;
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
    auto backend = std::make_shared<HeldFaultsBackend>();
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

    const std::set<String> faulted{faulted_key, replaced_key};
    backend->hold(/*faults=*/2, /*answers=*/kBlobs - 2,
        [&](const HeldFaultsBackend::Removals & removals) { return faulted.contains(removals.front().key); },
        [](const HeldFaultsBackend::Removals & removals) -> std::vector<Backend::RawBatchRemoveResult>
        {
            throw std::runtime_error("injected worker remove fault for key " + removals.front().key);
        });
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
    EXPECT_EQ(failedCounter() - failed_before, 2u);
    EXPECT_EQ(progress.bodies_deleted, kBlobs - 2);
    EXPECT_EQ(progress.body_delete_failed, 2u);
    ASSERT_EQ(rows->rows.size(), 1u);
    ASSERT_TRUE(rows->lastRowHas("jobs_failed")) << "the phase metrics must survive the round's exception";
    EXPECT_EQ(rows->total("jobs_scheduled"), 3u);
    EXPECT_EQ(rows->total("jobs_failed"), 2u);
    EXPECT_EQ(rows->total("delete_chunk_jobs_failed"), 2u);
    expectBodiesPresentOnlyFor(*backend, *store, {kFaultedBlob, kReplacedBlob});

    backend->hold(0, 0, {}, {});
    const RoundReport next = runRegularRoundReclaiming(gc);
    EXPECT_EQ(next.bodies_deleted, 2u);
    EXPECT_EQ(next.deleted, 2u);
    EXPECT_EQ(next.absent, 0u);
    EXPECT_TRUE(allBlobsAbsent(*backend, *store));
}

TEST(CASGCRedeleteConcurrency, ChunkFailuresAreReportedAfterWorkersFinishAndRethrowInFoldOrder)
{
    auto backend = std::make_shared<HeldFaultsBackend>();
    backend->pinConditionalBatchDeleteSupport(true);
    /// Three workers split the six keys into three requests of two; the wave starts at half of four.
    auto store = openPoolWithIoConcurrency(backend, 3, 1, 0, {}, std::nullopt, 4);
    Gc gc(store, kGc);
    gc.setConditionalDeleteKeysPerChunkForTest(4);
    ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));
    const auto pending = previewPendingDeletes(gc);
    ASSERT_EQ(pending.size(), kBlobs);

    const auto first = std::make_exception_ptr(std::runtime_error("injected chunk fault"));
    const auto last = std::make_exception_ptr(std::runtime_error("injected chunk fault"));
    backend->hold(/*faults=*/2, /*answers=*/1,
        [&](const HeldFaultsBackend::Removals & removals)
        {
            return removals.front().key == pending.front().key || removals.back().key == pending.back().key;
        },
        [&](const HeldFaultsBackend::Removals & removals) -> std::vector<Backend::RawBatchRemoveResult>
        {
            std::rethrow_exception(removals.front().key == pending.front().key ? first : last);
        });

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
    backend->hold(0, 0, {}, {});
    EXPECT_EQ(error, first);
    EXPECT_EQ(backend->requests(), 3u) << "a local fault is final: its chunk is not resent";
    EXPECT_EQ(gc.conditionalDeleteKeysPerChunk(), 2u) << "a local fault says nothing about the store";
    EXPECT_EQ(progress.bodies_deleted, 2u);
    EXPECT_EQ(progress.body_delete_failed, 4u);
    EXPECT_EQ(failedCounter() - failed_before, 4u);
    ASSERT_EQ(rows->rows.size(), 1u);
    const auto & metrics = rows->rows.front();
    EXPECT_EQ(metrics.at("jobs_failed"), 4u) << "rows of both failed chunks";
    EXPECT_EQ(metrics.at("delete_chunk_jobs_failed"), 2u);
    EXPECT_EQ(metrics.at("delete_chunk_job_schedule_failures"), 0u);
    EXPECT_EQ(metrics.at("delete_chunks"), 3u);
    EXPECT_EQ(metrics.at("jobs_scheduled"), 2u);

    const String log = capture.captured();
    ASSERT_EQ(capture.count("Test delete chunk finished"), 3u);
    const auto warning = log.find("CAS gc: delete chunk job failed");
    ASSERT_NE(warning, String::npos);
    EXPECT_LT(log.rfind("Test delete chunk finished"), warning);
    EXPECT_EQ(capture.count("CAS gc: delete chunk job failed"), 1u) << "one warning names the first and counts the others";
    EXPECT_EQ(capture.count(fmt::format("shard 0, row 0, 2 keys, first key '{}'", pending[0].key)), 1u);
    EXPECT_EQ(capture.count("; 1 more requests failed for good with 2 keys"), 1u);
    EXPECT_EQ(capture.count("injected chunk fault"), 1u);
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

TEST(CASGCRedeleteConcurrency, DeleteMarkerInALaterChunkOutranksAnEarlierChunkFailure)
{
    auto backend = std::make_shared<HeldFaultsBackend>();
    backend->pinConditionalBatchDeleteSupport(true);
    /// Three workers split the six keys into three requests of two; the wave starts at half of four.
    auto store = openPoolWithIoConcurrency(backend, 3, 1, 0, {}, std::nullopt, 4);
    Gc gc(store, kGc);
    gc.setConditionalDeleteKeysPerChunkForTest(4);
    ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));
    const auto pending = previewPendingDeletes(gc);
    ASSERT_EQ(pending.size(), kBlobs);
    backend->hold(/*faults=*/2, /*answers=*/1,
        [&](const HeldFaultsBackend::Removals & removals)
        {
            return removals.front().key == pending.front().key || removals.back().key == pending.back().key;
        },
        [&](const HeldFaultsBackend::Removals & removals) -> std::vector<Backend::RawBatchRemoveResult>
        {
            if (removals.front().key == pending.front().key)
                throw std::runtime_error("injected chunk fault");
            return std::vector<Backend::RawBatchRemoveResult>(removals.size(), Backend::RawRemoval::DeleteMarker);
        });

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
    EXPECT_EQ(backend->requests(), 3u) << "a chunk that created a delete marker is not resent";
}

TEST(CASGCRedeleteConcurrency, EnqueueRefusalDrainsSubmittedChunksAndReportsUnsubmittedBodies)
{
    /// Three chunks of two keys: three workers, two of them on the pool.
    constexpr size_t chunk_size = 2;
    for (const size_t refused_worker : {0, 1})
    {
        SCOPED_TRACE(refused_worker);
        const bool none_started = refused_worker == 0;
        auto backend = std::make_shared<InMemoryBackend>();
        backend->pinConditionalBatchDeleteSupport(true);
        auto store = openPoolWithIoConcurrency(backend, 3, 1, 0, {}, refused_worker, 2 * chunk_size);
        Gc gc(store, kGc);
        /// The wave starts at half the seeded size.
        gc.setConditionalDeleteKeysPerChunkForTest(2 * chunk_size);
        ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));
        ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));
        const auto pending = previewPendingDeletes(gc);
        ASSERT_EQ(pending.size(), kBlobs);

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
        ASSERT_EQ(rows->rows.size(), 1u);
        const auto & metrics = rows->rows.front();
        if (none_started)
        {
            /// With no worker on the pool, nothing is sent and every row counts as failed.
            EXPECT_NE(log.find(pending.front().key), String::npos);
            EXPECT_NE(log.find(std::to_string(kBlobs) + " re-delete entries were not submitted"), String::npos);
            EXPECT_EQ(progress.bodies_deleted, 0u);
            EXPECT_EQ(progress.body_delete_failed, kBlobs);
            EXPECT_EQ(metrics.at("jobs_failed"), kBlobs);
            EXPECT_EQ(metrics.at("delete_chunks"), 0u);
        }
        else
        {
            /// The worker on the pool and the round thread send every chunk; the refusal still fails the round.
            EXPECT_NE(log.find("2 of 3 workers delete the shard"), String::npos);
            EXPECT_EQ(progress.bodies_deleted, kBlobs);
            EXPECT_EQ(progress.body_delete_failed, 0u);
            EXPECT_EQ(metrics.at("jobs_failed"), 0u);
            EXPECT_EQ(metrics.at("delete_chunks"), kBlobs / chunk_size);
        }
        EXPECT_EQ(metrics.at("jobs_scheduled"), refused_worker);
        EXPECT_EQ(metrics.at("delete_chunk_jobs_failed"), 0u);
        EXPECT_EQ(metrics.at("delete_chunk_job_schedule_failures"), 1u);
        EXPECT_EQ(metrics.at("delete_blob_keys_per_chunk"), chunk_size);
        EXPECT_EQ(metrics.at("delete_blob_keys_resent"), 0u);
        EXPECT_EQ(previewPendingDeletes(gc).size(), pending.size());
        for (const auto & entry : pending)
            EXPECT_EQ(objectPresent(*backend, entry.key), none_started) << entry.key;

        store->renewWatermarkOnce();
        const auto next = runRegularRoundReclaiming(gc);
        EXPECT_EQ(next.deleted, none_started ? kBlobs : 0u);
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
    EXPECT_EQ(progress.body_delete_failed, kBlobs) << "every row the refused enqueue did not submit";
    EXPECT_EQ(failedCounter() - failed_before, kBlobs);
    ASSERT_EQ(rows->rows.size(), 1u);
    ASSERT_TRUE(rows->lastRowHas("jobs_scheduled"));
    EXPECT_EQ(rows->total("jobs_scheduled"), 0u);
    EXPECT_EQ(rows->total("jobs_failed"), kBlobs);
    EXPECT_EQ(rows->total("delete_chunk_job_schedule_failures"), 1u);
    EXPECT_EQ(rows->total("delete_chunk_jobs_failed"), 0u);
    EXPECT_EQ(rows->total("delete_chunks"), 0u);
    expectBodiesPresentOnlyFor(*backend, *store, {1, 2, 3, 4, 5, 6});

    const RoundReport next = runRegularRoundReclaiming(gc);
    EXPECT_EQ(next.bodies_deleted, kBlobs);
    EXPECT_EQ(next.deleted, kBlobs);
    EXPECT_TRUE(allBlobsAbsent(*backend, *store));
}

/// A re-delete worker that fails to join the manual round's query takes no chunk: outside the query its request would
/// not see the query's stop. Its job fails and the round fails before its commit. The failpoint fails one switch only,
/// so the other workers run in the query and delete every row.
TEST(CASGCRedeleteConcurrency, WorkerThatCannotJoinTheRoundsQueryFailsTheRoundWhileTheOthersDeleteEveryRow)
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
    EXPECT_EQ(progress.body_delete_failed, 0u);
    EXPECT_EQ(progress.bodies_deleted, kBlobs);
    EXPECT_TRUE(allBlobsAbsent(*backend, *store));
}

TEST(CASGCRedeleteConcurrency, EnqueueRefusalYieldsToLowerIndexWorkerFailure)
{
    auto backend = std::make_shared<WorkerFaultBackend>();
    /// Six one-key chunks: four workers, of which the pool refuses the second.
    auto store = openPoolWithIoConcurrency(backend, 4, 1, 0, {}, 1);
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));

    const auto preview = previewPendingDeletes(gc);
    ASSERT_EQ(preview.size(), kBlobs);
    const String first_preview_key = preview.front().key;
    backend->armRemoveFaults({first_preview_key}, /*workers_only=*/false);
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
    EXPECT_EQ(message.find("Injected CAS GC re-delete enqueue refusal"), String::npos);
    EXPECT_TRUE(backend->allFired());
    EXPECT_EQ(progress.body_delete_failed, 1u);
    EXPECT_EQ(progress.bodies_deleted, kBlobs - 1);
    EXPECT_EQ(failedCounter() - failed_before, 1u);
    EXPECT_EQ(rows->total("jobs_scheduled"), 1u);
    EXPECT_EQ(rows->total("jobs_failed"), 1u);
    EXPECT_EQ(rows->total("delete_chunk_jobs_failed"), 1u);
    EXPECT_EQ(rows->total("delete_chunk_job_schedule_failures"), 1u);
    EXPECT_TRUE(objectPresent(*backend, first_preview_key));

    const RoundReport next = runRegularRoundReclaiming(gc);
    store->renewWatermarkOnce();
    EXPECT_EQ(next.body_delete_failed, 0u);
    /// Only the body the failed round left is deleted; the ones it deleted go `standing` at their delete HEAD.
    EXPECT_EQ(next.bodies_deleted, 1u);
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
    EXPECT_EQ(rows->total("jobs_failed"), 1u) << "an inline chunk's failed row counts too";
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

    backend->armRemoveFaults({blobKeyOf(*store, kFaultedBlob)}, /*workers_only=*/false);
    RoundReport progress;
    EXPECT_ANY_THROW(gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress));
    store->renewWatermarkOnce();
    ASSERT_TRUE(backend->allFired());

    auto [failed_round, failed_round_count] = events->take();
    EXPECT_EQ(failed_round_count, progress.bodies_deleted);
    EXPECT_FALSE(failed_round.contains(blobKeyOf(*store, kFaultedBlob))) << "a failed delete must not be reported";
    for (const auto & [key, outcome] : failed_round)
    {
        EXPECT_EQ(outcome, "deleted") << key;
        EXPECT_FALSE(objectPresent(*backend, key)) << key;
    }

    /// The next round deletes only the bodies the failed round left; the others read absent at their HEAD.
    runRegularRoundReclaiming(gc);
    auto [next_round, next_round_count] = events->take();
    EXPECT_EQ(next_round_count, kBlobs - progress.bodies_deleted);
    EXPECT_EQ(next_round[blobKeyOf(*store, kFaultedBlob)], "deleted");
}

TEST(CASGCRedeleteConcurrency, ExhaustedRetryKeepsPublishedPendingState)
{
    constexpr size_t chunk_size = 2;
    auto events = std::make_shared<BlobDeleteEvents>();
    auto backend = std::make_shared<RedeleteDiagnosticsBackend>();
    backend->pinConditionalBatchDeleteSupport(true);
    /// Run chunks inline so expiring one request's virtual deadline cannot expire a sibling in flight.
    auto store = openPoolWithIoConcurrency(backend, 1, 1, 0, events->sink(), std::nullopt, 2 * chunk_size);
    const auto clock = VirtualRetryClock::installOn(store);
    Gc gc(store, kGc);
    /// The six-key wave over one worker starts at half of four.
    gc.setConditionalDeleteKeysPerChunkForTest(2 * chunk_size);
    ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));
    const auto pending = previewPendingDeletes(gc);
    ASSERT_EQ(pending.size(), kBlobs);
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
        if (removals.front().key != pending[0].key)
            return;
        if (physical_attempts == 1)
        {
            ASSERT_EQ(removals.size(), chunk_size);
            for (size_t i = 0; i < chunk_size; ++i)
            {
                EXPECT_EQ(removals[i].key, pending[i].key);
                EXPECT_EQ(removals[i].expected_token, pending[i].token.value);
            }
            /// A was deleted when the response was lost, and a writer replaced B.
            ASSERT_EQ(backend->remove(removals[0].key, removals[0].expected_token, access), Backend::RawRemoval::Removed);
            const auto original = backend->read(removals[1].key, access);
            ASSERT_TRUE(original);
            const auto written = backend->write(removals[1].key, original->bytes, removals[1].expected_token, access);
            ASSERT_TRUE(written.has_value());
            replacement_token = *written;
        }
        else
        {
            /// The chunk came back as one-key chunks; the first of them runs out of its window.
            EXPECT_EQ(removals.size(), 1u);
            EXPECT_EQ(access.attemptNo(), 1u);
            clock->advance(store->poolConfig().cas_request_budget.request_window_ms);
        }
        throw Poco::TimeoutException("lost conditional delete response");
    };

    auto rows = std::make_shared<PendingDeletesRows>();
    gc.setPhaseSink(recordPendingDeletes(rows));
    const auto failed_before = failedCounter();
    RoundReport progress;
    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "policy deadline after 1 attempt(s)", [&]
    {
        gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress);
    });
    backend->delete_chunk_hook = {};

    ASSERT_TRUE(replacement_token);
    /// The two-key chunk; its keys alone, the first running out of its window; then the other four keys alone, because
    /// the failure set a ceiling of one key. A failed one-key request does not stop the others.
    EXPECT_EQ(physical_attempts, 7u);
    ASSERT_EQ(rows->rows.size(), 1u);
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), chunk_size);
    EXPECT_EQ(rows->total("delete_chunks"), 7u);
    EXPECT_EQ(rows->total("jobs_failed"), 1u);
    EXPECT_EQ(rows->total("delete_chunk_jobs_failed"), 1u);
    EXPECT_EQ(progress.body_delete_failed, 1u);
    EXPECT_EQ(failedCounter() - failed_before, 1u);
    EXPECT_EQ(progress.bodies_deleted, pending.size() - 1);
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
    /// The answered rows were applied before the round's error, so their events were emitted.
    std::map<String, String> expected_events{{pending[1].key, "replaced"}};
    for (size_t i = 2; i < pending.size(); ++i)
        expected_events.emplace(pending[i].key, "deleted");
    EXPECT_EQ(events->take(), std::make_pair(expected_events, pending.size() - 1));
    for (size_t i = 0; i < pending.size(); ++i)
    {
        const auto & entry = pending[i];
        EXPECT_EQ(still_pending[i].key, entry.key);
        EXPECT_EQ(still_pending[i].token.value, entry.token.value);
        const auto body = (*op).head(entry.key, Retry::once());
        EXPECT_EQ(body.has_value(), i == 1) << entry.key;
        ASSERT_TRUE(entry.token.canonical());
        EXPECT_TRUE(objectPresent(*backend, layout.blobIntentKey(entry.ref, *entry.token.canonical()))) << entry.key;
    }

    rows->rows.clear();
    store->renewWatermarkOnce();
    const RoundReport next = runRegularRoundReclaiming(gc);
    /// The fold sees five absent bodies and the replacement: nothing is left to delete.
    EXPECT_EQ(next.bodies_deleted, 0u);
    EXPECT_EQ(next.absent, 0u);
    EXPECT_EQ(next.replaced, 0u);
    EXPECT_EQ(next.deleted, 0u);
    EXPECT_EQ(next.body_delete_failed, 0u);
    EXPECT_EQ(rows->total("delete_chunks"), 0u);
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
    EXPECT_EQ(events->take().second, 0u);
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

namespace
{
constexpr uint64_t kTimeoutMs = 5000;
constexpr uint64_t kQuickMs = kTimeoutMs / 4 - 1;
constexpr uint64_t kSlowMs = kTimeoutMs / 2 + 1;

std::chrono::microseconds millis(uint64_t ms)
{
    return std::chrono::milliseconds(static_cast<int64_t>(ms));
}
}

namespace
{

/// Takes a chunk from `available` keys and records it, as a worker does.
BlobChunkSize::Chunk take(BlobChunkSize & size, size_t available = 1000, size_t limit = 1000)
{
    const BlobChunkSize::Chunk chunk = size.plan(available, limit);
    size.start(chunk);
    return chunk;
}

void answerQuick(BlobChunkSize & size, size_t available = 1000, size_t limit = 1000)
{
    size.onAnswered(take(size, available, limit), limit, millis(kQuickMs), kTimeoutMs);
}

/// Answers the quick chunks of the current size the next probe needs.
void answerQuickRun(BlobChunkSize & size, size_t limit = 1000)
{
    for (size_t i = 0; i < kBlobChunkQuickRun; ++i)
        answerQuick(size, limit, limit);
}

/// Answers quick chunks until the next take is a probe, then answers the probe after `probe_ms`.
void probeOnce(BlobChunkSize & size, uint64_t probe_ms, size_t limit = 1000)
{
    for (size_t i = 0; i <= kBlobChunkQuickRun && !size.plan(limit, limit).probe; ++i)
        answerQuick(size, limit, limit);
    const BlobChunkSize::Chunk probe = take(size, limit, limit);
    ASSERT_TRUE(probe.probe);
    size.onAnswered(probe, limit, millis(probe_ms), kTimeoutMs);
}

/// Two quick probes that halve the time per key double the size.
void growOnce(BlobChunkSize & size, size_t limit = 1000)
{
    const size_t before = size.next(limit);
    probeOnce(size, kQuickMs, limit);
    ASSERT_EQ(size.next(limit), before) << "one probe that pays does not change the size";
    probeOnce(size, kQuickMs, limit);
}

/// A size of 16 keys grows to 64.
void growTo64(BlobChunkSize & size, size_t limit = 1000)
{
    ASSERT_EQ(size.next(limit), 16u);
    growOnce(size, limit);
    growOnce(size, limit);
    ASSERT_EQ(size.next(limit), 64u);
}

/// Answers `count` quick chunks and returns how many of the takes after them would have been a probe.
size_t answerQuickCountingProbes(BlobChunkSize & size, size_t count)
{
    size_t probes = 0;
    for (size_t i = 0; i < count; ++i)
    {
        answerQuick(size);
        probes += size.plan(1000, 1000).probe;
    }
    return probes;
}

}

TEST(CASGCBlobChunkSize, StartsAtOneKeyWithinTheLimit)
{
    const BlobChunkSize size;
    EXPECT_EQ(size.next(1000), 1u);
    EXPECT_EQ(size.next(1), 1u);
    EXPECT_EQ(size.ceiling(), 0u);
    EXPECT_FALSE(size.plan(1000, 1000).probe) << "no quick chunk was seen yet";
    const BlobChunkSize sixteen{16};
    EXPECT_EQ(sixteen.next(4), 4u);
}

TEST(CASGCBlobChunkSize, OneProbeAtATimeAndTwoThatPayGrowTheSizeUpToTheLimit)
{
    BlobChunkSize size{16};
    for (size_t i = 0; i + 1 < kBlobChunkQuickRun; ++i)
        answerQuick(size);
    EXPECT_FALSE(size.plan(1000, 1000).probe) << "one quick chunk short of the run";
    answerQuick(size);
    for (const size_t answered_probes : {0, 1})
    {
        SCOPED_TRACE(answered_probes);
        const BlobChunkSize::Chunk probe = take(size);
        EXPECT_TRUE(probe.probe);
        EXPECT_EQ(probe.keys, 32u);
        EXPECT_TRUE(size.probing());
        for (int i = 0; i < 3; ++i)
        {
            const BlobChunkSize::Chunk other = size.plan(1000, 1000);
            EXPECT_FALSE(other.probe) << "a second probe while one is in flight";
            EXPECT_EQ(other.keys, 16u);
        }
        size.onAnswered(probe, 1000, millis(kQuickMs), kTimeoutMs);
        EXPECT_FALSE(size.probing());
    }
    EXPECT_EQ(size.next(1000), 32u);
    EXPECT_FALSE(size.plan(1000, 1000).probe) << "the new size needs a run of its own";

    answerQuickRun(size, 40);
    for (int i = 0; i < 2; ++i)
    {
        const BlobChunkSize::Chunk capped = take(size, 40, 40);
        EXPECT_TRUE(capped.probe);
        EXPECT_EQ(capped.keys, 40u);
        size.onAnswered(capped, 40, millis(100), kTimeoutMs);
    }
    EXPECT_EQ(size.next(40), 40u);
    answerQuickRun(size, 40);
    EXPECT_FALSE(size.plan(40, 40).probe) << "a size at the limit has nothing to probe";
}

TEST(CASGCBlobChunkSize, ProbeNeedsTheWholeLargerSizeAvailable)
{
    BlobChunkSize size{16};
    answerQuickRun(size);
    EXPECT_FALSE(size.plan(31, 1000).probe);
    EXPECT_EQ(size.plan(31, 1000).keys, 16u);
    EXPECT_EQ(size.plan(10, 1000).keys, 10u);
    EXPECT_TRUE(size.plan(32, 1000).probe);
}

TEST(CASGCBlobChunkSize, ProbeAnsweredBetweenAQuarterAndHalfTheTimeoutOnlyRestartsTheRun)
{
    BlobChunkSize size{16};
    probeOnce(size, kTimeoutMs / 4);
    EXPECT_EQ(size.next(1000), 16u) << "exactly a quarter of the timeout is not quick";
    probeOnce(size, kTimeoutMs / 2);
    EXPECT_EQ(size.next(1000), 16u) << "exactly half of the timeout is not slow";
    EXPECT_EQ(size.ceiling(), 0u);
    EXPECT_FALSE(size.probing());
    for (size_t i = 0; i + 1 < kBlobChunkQuickRun; ++i)
        answerQuick(size);
    EXPECT_FALSE(size.plan(1000, 1000).probe);
    answerQuick(size);
    EXPECT_TRUE(size.plan(1000, 1000).probe);
}

/// A bad probe says the current size is what works: the size stays and becomes the ceiling.
TEST(CASGCBlobChunkSize, SlowOrFailedProbeKeepsTheSizeAndCapsProbesAtIt)
{
    {
        BlobChunkSize size{16};
        probeOnce(size, kSlowMs);
        EXPECT_EQ(size.next(1000), 16u);
        EXPECT_EQ(size.ceiling(), 16u);
        EXPECT_EQ(size.ceilingHold(), kBlobChunkCeilingHoldMin);
        EXPECT_EQ(size.lowerings(), 1u);
    }
    {
        BlobChunkSize size{16};
        answerQuickRun(size);
        const BlobChunkSize::Chunk probe = take(size);
        ASSERT_TRUE(probe.probe);
        EXPECT_EQ(size.onFailed(probe, 1000), 16u) << "the failed probe's keys go back at the current size";
        EXPECT_FALSE(size.probing());
        EXPECT_EQ(size.next(1000), 16u);
        EXPECT_EQ(size.ceiling(), 16u);
        EXPECT_EQ(size.ceilingHold(), kBlobChunkCeilingHoldMin);
        EXPECT_EQ(answerQuickCountingProbes(size, kBlobChunkCeilingHoldMin - 1), 0u);
    }
}

TEST(CASGCBlobChunkSize, LateChunkOfTheOldSizeChangesNothing)
{
    BlobChunkSize size{16};
    ASSERT_NO_FATAL_FAILURE(growOnce(size));
    ASSERT_EQ(size.next(1000), 32u);

    /// Two chunks of 32 are in flight; the first fails and drops the size to 16.
    const BlobChunkSize::Chunk first = take(size);
    const BlobChunkSize::Chunk second = take(size);
    ASSERT_EQ(second.keys, 32u);
    EXPECT_EQ(size.onFailed(first, 1000), 16u);
    ASSERT_EQ(size.next(1000), 16u);
    ASSERT_EQ(size.ceiling(), 16u);

    /// The stale second chunk only goes back to the queue, whether it fails or answers slowly.
    EXPECT_EQ(size.onFailed(second, 1000), 16u);
    size.onAnswered(second, 1000, millis(kSlowMs), kTimeoutMs);
    EXPECT_EQ(size.next(1000), 16u);
    EXPECT_EQ(size.ceiling(), 16u);
    EXPECT_EQ(size.ceilingHold(), kBlobChunkCeilingHoldMin);
    EXPECT_EQ(size.lowerings(), 1u);

    /// A quick short tail counts neither towards the quick run nor towards the hold.
    size.onAnswered(take(size, 10), 1000, millis(kQuickMs), kTimeoutMs);
    EXPECT_EQ(size.ceilingHold(), kBlobChunkCeilingHoldMin);
    EXPECT_EQ(size.next(1000), 16u);
    EXPECT_EQ(size.lowerings(), 1u);
}

/// A chunk cut shorter than the size by the even split or by the end of the wave still says the store is too slow for
/// its own key count: its bad answer lowers the size and the ceiling to half of it, never raises either.
TEST(CASGCBlobChunkSize, BadAnswerOfAShortChunkLowersTheSizeToHalfOfIt)
{
    for (size_t keys = 1; keys < 64; ++keys)
    {
        SCOPED_TRACE(keys);
        const size_t half = std::max<size_t>(1, keys / 2);
        {
            BlobChunkSize size{16};
            ASSERT_NO_FATAL_FAILURE(growTo64(size));
            const BlobChunkSize::Chunk chunk = take(size, keys);
            ASSERT_EQ(chunk.keys, keys);
            size.onAnswered(chunk, 1000, millis(kSlowMs), kTimeoutMs);
            EXPECT_EQ(size.next(1000), half);
            EXPECT_EQ(size.ceiling(), half);
        }
        {
            BlobChunkSize size{16};
            ASSERT_NO_FATAL_FAILURE(growTo64(size));
            EXPECT_EQ(size.onFailed(take(size, keys), 1000), half);
            EXPECT_EQ(size.next(1000), std::min(half, kBlobChunkFailedRequestKeys));
            EXPECT_EQ(size.ceiling(), half);
        }
        {
            BlobChunkSize size{16};
            ASSERT_NO_FATAL_FAILURE(growTo64(size));
            size.onPartlyAnswered(take(size, keys), 1000);
            EXPECT_EQ(size.next(1000), half);
            EXPECT_EQ(size.ceiling(), half);
        }
    }

    /// A short chunk taken before the last change still changes nothing.
    BlobChunkSize size{16};
    ASSERT_NO_FATAL_FAILURE(growTo64(size));
    const BlobChunkSize::Chunk late = take(size, 10);
    size.onAnswered(take(size), 1000, millis(kSlowMs), kTimeoutMs);
    ASSERT_EQ(size.next(1000), 32u);
    size.onAnswered(late, 1000, millis(kSlowMs), kTimeoutMs);
    EXPECT_EQ(size.onFailed(late, 1000), 5u);
    EXPECT_EQ(size.next(1000), 32u);
    EXPECT_EQ(size.ceiling(), 32u);
    EXPECT_EQ(size.lowerings(), 1u);
}

/// Quick is under a quarter of the attempt timeout and slow over half, also for a timeout below 4 ms.
TEST(CASGCBlobChunkSize, AnswerClassesHoldForAttemptTimeoutsBelowFourMilliseconds)
{
    for (const uint64_t timeout_ms : {1u, 2u, 3u})
    {
        SCOPED_TRACE(timeout_ms);
        BlobChunkSize size{16};
        for (size_t i = 0; i < kBlobChunkQuickRun; ++i)
            size.onAnswered(take(size), 1000, millis(0), timeout_ms);
        EXPECT_TRUE(size.plan(1000, 1000).probe) << "an answer in 0 ms is quick";
        if (timeout_ms > 1)
        {
            size.onAnswered(take(size), 1000, millis(1), timeout_ms);
            EXPECT_FALSE(size.plan(1000, 1000).probe) << "1 ms is not under a quarter, so the run restarts";
            EXPECT_EQ(size.next(1000), 16u) << "1 ms is not over half";
        }
        BlobChunkSize slow{16};
        slow.onAnswered(take(slow), 1000, millis(timeout_ms / 2 + 1), timeout_ms);
        EXPECT_EQ(slow.next(1000), 8u);
        EXPECT_EQ(slow.ceiling(), 8u);
    }
}

TEST(CASGCBlobChunkSize, ChunkTakenBeforeTheSizeWentDownAndBackChangesNothing)
{
    BlobChunkSize size{16};
    /// Two chunks of 16 are in flight; the first fails and drops the size and the ceiling to 8.
    const BlobChunkSize::Chunk first = take(size);
    const BlobChunkSize::Chunk late = take(size);
    size.onFailed(first, 1000);
    ASSERT_EQ(size.next(1000), 8u);
    ASSERT_EQ(size.ceiling(), 8u);
    /// The hold ends, the ceiling doubles and two quick probes bring the size back to 16.
    for (size_t i = 0; i < kBlobChunkCeilingHoldMin; ++i)
        answerQuick(size);
    ASSERT_EQ(size.ceiling(), 16u);
    ASSERT_NO_FATAL_FAILURE(growOnce(size));
    ASSERT_EQ(size.next(1000), 16u);

    /// The late chunk of 16 fails only now: it was taken before the size changed, so it says nothing about 16.
    EXPECT_EQ(size.onFailed(late, 1000), 8u);
    EXPECT_EQ(size.next(1000), 16u);
    EXPECT_EQ(size.ceiling(), 16u);
    EXPECT_EQ(size.lowerings(), 1u);
}

TEST(CASGCBlobChunkSize, ProbeIsIgnoredWhenTheSizeMovedWhileItWasOut)
{
    BlobChunkSize size{16};
    answerQuickRun(size);
    const BlobChunkSize::Chunk probe = take(size);
    ASSERT_TRUE(probe.probe);
    size.onAnswered(take(size), 1000, millis(kSlowMs), kTimeoutMs);
    ASSERT_EQ(size.next(1000), 8u);
    size.onAnswered(probe, 1000, millis(kQuickMs), kTimeoutMs);
    EXPECT_EQ(size.next(1000), 8u) << "a quick probe of 32 says nothing about 16 once 16 was slow";
    EXPECT_EQ(size.ceiling(), 8u);
    EXPECT_FALSE(size.probing());
}

TEST(CASGCBlobChunkSize, SlowAnswerHalvesTheSizeAndSetsTheCeiling)
{
    BlobChunkSize size{16};
    size.onAnswered(take(size), 1000, millis(kTimeoutMs / 2), kTimeoutMs);
    EXPECT_EQ(size.next(1000), 16u) << "exactly half the timeout is not slow";
    EXPECT_EQ(size.ceiling(), 0u);
    size.onAnswered(take(size), 1000, millis(kSlowMs), kTimeoutMs);
    EXPECT_EQ(size.next(1000), 8u);
    EXPECT_EQ(size.ceiling(), 8u);

    /// At 64 keys a slow answer halves the size; only a failure of the whole request also caps it at 16.
    BlobChunkSize slow{16};
    ASSERT_NO_FATAL_FAILURE(growTo64(slow));
    slow.onAnswered(take(slow), 1000, millis(kSlowMs), kTimeoutMs);
    EXPECT_EQ(slow.next(1000), 32u);
    EXPECT_EQ(slow.ceiling(), 32u);
    BlobChunkSize failed{16};
    ASSERT_NO_FATAL_FAILURE(growTo64(failed));
    EXPECT_EQ(failed.onFailed(take(failed), 1000), 32u);
    EXPECT_EQ(failed.next(1000), kBlobChunkFailedRequestKeys);
    EXPECT_EQ(failed.ceiling(), 32u);

    /// At one key the size cannot halve; the ceiling of one key holds again.
    BlobChunkSize one{16};
    while (one.next(1000) > 1)
        one.onAnswered(take(one), 1000, millis(kSlowMs), kTimeoutMs);
    const size_t lowerings = one.lowerings();
    one.onAnswered(take(one), 1000, millis(kSlowMs), kTimeoutMs);
    EXPECT_EQ(one.next(1000), 1u);
    EXPECT_EQ(one.ceiling(), 1u);
    EXPECT_EQ(one.lowerings(), lowerings + 1);
}

/// A store that takes one key per request has no size to learn: no answer changes the size or sets a ceiling.
TEST(CASGCBlobChunkSize, SingleKeyLimitLearnsNothing)
{
    BlobChunkSize size{16};
    size.onAnswered(take(size, 1000, 1), 1, millis(kSlowMs), kTimeoutMs);
    size.onFailed(take(size, 1000, 1), 1);
    size.onPartlyAnswered(take(size, 1000, 1), 1);
    EXPECT_EQ(size.next(1000), 16u);
    EXPECT_EQ(size.ceiling(), 0u);
    EXPECT_EQ(size.lowerings(), 0u);
}

TEST(CASGCBlobChunkSize, AnswerBetweenAQuarterAndHalfTheTimeoutResetsTheRun)
{
    BlobChunkSize size{16};
    for (size_t i = 0; i + 1 < kBlobChunkQuickRun; ++i)
        answerQuick(size);
    size.onAnswered(take(size), 1000, millis(kTimeoutMs / 4), kTimeoutMs);
    for (size_t i = 0; i + 1 < kBlobChunkQuickRun; ++i)
        answerQuick(size);
    EXPECT_FALSE(size.plan(1000, 1000).probe) << "the middle answer broke the run of quick ones";
    answerQuick(size);
    EXPECT_TRUE(size.plan(1000, 1000).probe);
    EXPECT_EQ(size.ceiling(), 0u);
}

TEST(CASGCBlobChunkSize, PartialAnswerIsABadAnswer)
{
    {
        BlobChunkSize size{16};
        ASSERT_NO_FATAL_FAILURE(growTo64(size));
        size.onPartlyAnswered(take(size), 1000);
        EXPECT_EQ(size.next(1000), 32u) << "half, not capped at the start size: the store answered";
        EXPECT_EQ(size.ceiling(), 32u);
        EXPECT_EQ(size.ceilingHold(), kBlobChunkCeilingHoldMin);
    }
    {
        BlobChunkSize size{16};
        ASSERT_NO_FATAL_FAILURE(growTo64(size));
        answerQuickRun(size);
        const BlobChunkSize::Chunk probe = take(size);
        ASSERT_TRUE(probe.probe);
        size.onPartlyAnswered(probe, 1000);
        EXPECT_FALSE(size.probing());
        EXPECT_EQ(size.next(1000), 64u);
        EXPECT_EQ(size.ceiling(), 64u);
    }
}

TEST(CASGCBlobChunkSize, StalePartialAnswerChangesNothing)
{
    BlobChunkSize size{16};
    answerQuickRun(size);
    const BlobChunkSize::Chunk first = take(size);
    ASSERT_TRUE(first.probe);
    size.onAnswered(first, 1000, millis(kQuickMs), kTimeoutMs);
    const BlobChunkSize::Chunk probe = take(size);
    const BlobChunkSize::Chunk stale = take(size);
    ASSERT_TRUE(probe.probe);
    ASSERT_FALSE(stale.probe);
    size.onAnswered(probe, 1000, millis(kQuickMs), kTimeoutMs);
    ASSERT_EQ(size.next(1000), 32u);
    for (size_t i = 0; i + 1 < kBlobChunkQuickRun; ++i)
        answerQuick(size);

    size.onPartlyAnswered(stale, 1000);
    EXPECT_EQ(size.next(1000), 32u);
    EXPECT_EQ(size.ceiling(), 0u);
    answerQuick(size);
    EXPECT_TRUE(size.plan(1000, 1000).probe) << "the stale partial answer broke the run of quick ones";
}

TEST(CASGCBlobChunkSize, AbandonedProbeLetsTheNextOneStart)
{
    BlobChunkSize size{16};
    answerQuickRun(size);
    const BlobChunkSize::Chunk probe = take(size);
    ASSERT_TRUE(probe.probe);
    ASSERT_FALSE(size.plan(1000, 1000).probe);
    size.onAbandoned(probe);
    EXPECT_FALSE(size.probing());
    EXPECT_TRUE(size.plan(1000, 1000).probe);
    EXPECT_EQ(size.ceiling(), 0u);
}

TEST(CASGCBlobChunkSize, FailureDropsToSixteenOrHalfNotBelowOne)
{
    BlobChunkSize size{16};
    ASSERT_NO_FATAL_FAILURE(growTo64(size));
    EXPECT_EQ(size.onFailed(take(size), 1000), 32u) << "its keys go back at most half at a time";
    EXPECT_EQ(size.next(1000), 16u);
    EXPECT_EQ(size.ceiling(), 32u);
    EXPECT_EQ(size.ceilingHold(), kBlobChunkCeilingHoldMin);
    EXPECT_EQ(size.lowerings(), 1u);
    EXPECT_EQ(size.onFailed(take(size), 1000), 8u);
    EXPECT_EQ(size.next(1000), 8u);
    EXPECT_EQ(size.ceiling(), 8u);

    BlobChunkSize two{16};
    EXPECT_EQ(two.onFailed(take(two, 2, 2), 2), 1u);
    EXPECT_EQ(two.next(2), 1u);
    EXPECT_EQ(two.ceiling(), 1u);
}

TEST(CASGCBlobChunkSize, EachBadAnswerHoldsFourTimesLongerUpTo4096)
{
    BlobChunkSize size;
    std::vector<size_t> holds;
    for (int i = 0; i < 7; ++i)
    {
        size.onFailed(take(size), 1000);
        holds.push_back(size.ceilingHold());
    }
    EXPECT_EQ(holds, (std::vector<size_t>{256, 1024, 4096, 4096, 4096, 4096, 4096}));
    EXPECT_EQ(size.next(1000), 1u);
    EXPECT_EQ(size.ceiling(), 1u);
}

TEST(CASGCBlobChunkSize, EvenShareCapsTheChunkAndAProbeNeedsALargerShare)
{
    BlobChunkSize size{16};
    answerQuickRun(size);
    EXPECT_EQ(size.plan(1000, 1000, 3).keys, 3u);
    EXPECT_FALSE(size.plan(1000, 1000, 3).probe);
    EXPECT_FALSE(size.plan(1000, 1000, 16).probe) << "a share of the current size leaves no room for a larger one";
    EXPECT_EQ(size.plan(1000, 1000, 16).keys, 16u);
    const BlobChunkSize::Chunk probe = size.plan(1000, 1000, 17);
    EXPECT_TRUE(probe.probe);
    EXPECT_EQ(probe.keys, 32u) << "a probe carries the full larger size, not the share";
}

/// Below the ceiling the ordinary probes climb back to it; the hold only keeps them from passing it.
TEST(CASGCBlobChunkSize, BelowTheCeilingProbesClimbWithoutWaitingForTheHold)
{
    BlobChunkSize size{16};
    ASSERT_NO_FATAL_FAILURE(growTo64(size));
    size.onFailed(take(size), 1000);
    ASSERT_EQ(size.next(1000), 16u);
    ASSERT_EQ(size.ceiling(), 32u);

    ASSERT_NO_FATAL_FAILURE(growOnce(size));
    EXPECT_EQ(size.next(1000), 32u);
    EXPECT_EQ(size.ceilingHold(), kBlobChunkCeilingHoldMin - kBlobChunkQuickRun) << "the quick chunks of 16 count, the probes do not";
    EXPECT_EQ(answerQuickCountingProbes(size, 100), 0u) << "no probe above the ceiling";
    EXPECT_EQ(size.ceiling(), 32u);
}

TEST(CASGCBlobChunkSize, ProbeIsCappedByTheCeiling)
{
    constexpr size_t limit = 48;
    BlobChunkSize size{16};
    ASSERT_NO_FATAL_FAILURE(growOnce(size, limit));
    ASSERT_NO_FATAL_FAILURE(growOnce(size, limit));
    ASSERT_EQ(size.next(limit), limit) << "the second pair of probes was capped by the limit";
    size.onFailed(take(size, limit, limit), limit);
    ASSERT_EQ(size.ceiling(), 24u);
    ASSERT_EQ(size.next(limit), 16u);

    answerQuickRun(size, limit);
    const BlobChunkSize::Chunk probe = size.plan(limit, limit);
    EXPECT_TRUE(probe.probe);
    EXPECT_EQ(probe.keys, 24u) << "min(2 * 16, limit, ceiling)";
}

/// Every probe of 128 fails. Each one sets the ceiling back to 64; the hold that ends raises the ceiling, and a new
/// baseline of quick chunks lets one probe out. The hold after the next bad probe is four times the one before, halved
/// once by the hold that ended.
TEST(CASGCBlobChunkSize, EachHoldThatEndsLetsOneProbeOut)
{
    BlobChunkSize size{16};
    ASSERT_NO_FATAL_FAILURE(growTo64(size));
    answerQuickRun(size);
    for (const size_t hold : {256u, 512u, 1024u})
    {
        SCOPED_TRACE(hold);
        const BlobChunkSize::Chunk probe = take(size);
        ASSERT_TRUE(probe.probe);
        ASSERT_EQ(probe.keys, 128u);
        EXPECT_EQ(size.onFailed(probe, 1000), 64u);
        EXPECT_EQ(size.next(1000), 64u);
        EXPECT_EQ(size.ceiling(), 64u);
        EXPECT_EQ(size.ceilingHold(), hold);

        EXPECT_EQ(answerQuickCountingProbes(size, hold - 1), 0u);
        EXPECT_EQ(size.ceiling(), 64u);
        EXPECT_EQ(answerQuickCountingProbes(size, 1), 0u) << "the raised ceiling clears the baseline";
        EXPECT_EQ(size.ceiling(), 128u);
        EXPECT_EQ(answerQuickCountingProbes(size, kBlobChunkQuickRun), 1u) << "a full baseline lets one probe out";
    }
}

TEST(CASGCBlobChunkSize, CeilingThatReachesTheLimitGoesAway)
{
    constexpr size_t limit = 64;
    BlobChunkSize size{16};
    ASSERT_NO_FATAL_FAILURE(growTo64(size, limit));
    size.onFailed(take(size, limit, limit), limit);
    ASSERT_EQ(size.ceiling(), 32u);
    ASSERT_EQ(size.next(limit), 16u);

    size_t quick = 0;
    for (; quick < 2 * kBlobChunkCeilingHoldMin && size.ceiling(); ++quick)
        size.onAnswered(take(size, limit, limit), limit, millis(kQuickMs), kTimeoutMs);
    EXPECT_EQ(size.ceiling(), 0u) << "twice 32 is the limit";
    EXPECT_EQ(size.ceilingHold(), 0u);
    EXPECT_GT(quick, kBlobChunkCeilingHoldMin);
    ASSERT_NO_FATAL_FAILURE(growOnce(size, limit));
    EXPECT_EQ(size.next(limit), limit);
}

TEST(CASGCBlobChunkSize, LateBadAnswerOfAChunkTakenBeforeTheCeilingWentDownChangesNothing)
{
    BlobChunkSize size{16};
    ASSERT_NO_FATAL_FAILURE(growTo64(size));
    /// Three chunks of 64 are in flight; the first fails.
    const BlobChunkSize::Chunk first = take(size);
    const BlobChunkSize::Chunk late = take(size);
    const BlobChunkSize::Chunk quick = take(size);
    size.onFailed(first, 1000);
    ASSERT_EQ(size.ceiling(), 32u);

    EXPECT_EQ(size.onFailed(late, 1000), 32u) << "its keys still go back";
    size.onAnswered(quick, 1000, millis(kQuickMs), kTimeoutMs);
    EXPECT_EQ(size.ceiling(), 32u);
    EXPECT_EQ(size.ceilingHold(), kBlobChunkCeilingHoldMin) << "neither restarted nor counted down";
    EXPECT_EQ(size.lowerings(), 1u);
    EXPECT_EQ(size.next(1000), 16u);

    /// A bad answer after the first one, to a chunk taken after it, holds four times longer, not sixteen.
    size.onFailed(take(size), 1000);
    EXPECT_EQ(size.ceilingHold(), 4 * kBlobChunkCeilingHoldMin);
    EXPECT_EQ(size.ceiling(), 8u);
}

/// At one key a bad answer leaves the size as it is; a late one of a chunk taken before still changes nothing.
TEST(CASGCBlobChunkSize, LateBadAnswerThatLeavesTheSizeAloneChangesNothing)
{
    BlobChunkSize size{16};
    while (size.next(1000) > 1)
        size.onFailed(take(size), 1000);
    const BlobChunkSize::Chunk first = take(size);
    const BlobChunkSize::Chunk late = take(size);
    const BlobChunkSize::Chunk quick = take(size);
    const uint64_t lowerings = size.lowerings();
    size.onAnswered(first, 1000, millis(kSlowMs), kTimeoutMs);
    ASSERT_EQ(size.next(1000), 1u);
    ASSERT_EQ(size.ceiling(), 1u);
    const size_t hold = size.ceilingHold();

    size.onAnswered(late, 1000, millis(kSlowMs), kTimeoutMs);
    size.onAnswered(quick, 1000, millis(kQuickMs), kTimeoutMs);
    EXPECT_EQ(size.ceilingHold(), hold) << "neither restarted nor counted down";
    EXPECT_EQ(size.lowerings(), lowerings + 1);
}

namespace
{

enum class StoreAnswer : uint8_t
{
    Quick,
    Slow,
    Failed,
};

/// Keeps `workers` chunks in flight and answers them in the order they were taken, as a store whose requests all take
/// the same time does.
class InFlightChunks
{
public:
    static constexpr size_t kLimit = 1000;

    InFlightChunks(BlobChunkSize & size_, size_t workers_)
        : size(size_)
        , workers(workers_)
    {
    }

    /// Answers the oldest chunk in flight as `answer` says and returns it.
    BlobChunkSize::Chunk answerOldest(const std::function<StoreAnswer(const BlobChunkSize::Chunk &)> & answer)
    {
        while (in_flight.size() < workers)
        {
            const BlobChunkSize::Chunk chunk = size.plan(kLimit, kLimit);
            size.start(chunk);
            in_flight.push_back(chunk);
            taken.push_back(chunk);
        }
        const BlobChunkSize::Chunk chunk = in_flight.front();
        in_flight.pop_front();
        switch (answer(chunk))
        {
            case StoreAnswer::Quick:
                size.onAnswered(chunk, kLimit, millis(kQuickMs), kTimeoutMs);
                break;
            case StoreAnswer::Slow:
                size.onAnswered(chunk, kLimit, millis(kTimeoutMs * 3 / 5), kTimeoutMs);
                break;
            case StoreAnswer::Failed:
                size.onFailed(chunk, kLimit);
                break;
        }
        return chunk;
    }

    /// Ends the chunks in flight without an answer, as a wave that stops does.
    void abandon()
    {
        for (const BlobChunkSize::Chunk & chunk : in_flight)
            size.onAbandoned(chunk);
        in_flight.clear();
    }

    /// Every chunk taken so far, in order.
    std::vector<BlobChunkSize::Chunk> taken;

private:
    BlobChunkSize & size;
    size_t workers;
    std::deque<BlobChunkSize::Chunk> in_flight;
};

}

/// 48 workers. One request of 512 keys answers quickly, so probes of 512 pass, but 48 of them at once time out.
/// Each storm of timeouts sets the ceiling to 256 and the size to 16; the size climbs back towards 256 and stays below
/// it for a hold that grows with each storm, so the size never cycles from 16 to 512 inside a hold.
TEST(CASGCBlobChunkSize, SizeThatTimesOutOnlyUnderFullLoadIsHeldOffLongerEachTime)
{
    constexpr size_t workers = 48;
    BlobChunkSize size{16};
    InFlightChunks chunks(size, workers);
    const auto store = [](const BlobChunkSize::Chunk & chunk)
    {
        return chunk.keys > 512 || (chunk.keys == 512 && !chunk.probe) ? StoreAnswer::Failed : StoreAnswer::Quick;
    };

    std::vector<size_t> lowered_at;
    std::vector<size_t> holds;
    std::vector<size_t> timed_out_at;
    size_t raises = 0;
    for (size_t answered = 0; answered < 40000; ++answered)
    {
        const size_t ceiling_before = size.ceiling();
        const BlobChunkSize::Chunk chunk = chunks.answerOldest(store);
        if (store(chunk) == StoreAnswer::Failed)
            timed_out_at.push_back(answered);
        const size_t ceiling = size.ceiling();
        if (ceiling == ceiling_before)
            continue;
        if (ceiling && (!ceiling_before || ceiling < ceiling_before))
        {
            lowered_at.push_back(answered);
            holds.push_back(size.ceilingHold());
            EXPECT_EQ(ceiling, 256u);
            EXPECT_EQ(size.next(InFlightChunks::kLimit), 16u);
        }
        else
        {
            /// Two probes per doubling take longer than the first hold; from the second hold on the size reaches the ceiling.
            EXPECT_LE(size.next(InFlightChunks::kLimit), 256u);
            if (raises++)
                EXPECT_EQ(size.next(InFlightChunks::kLimit), 256u) << "the size climbs to the ceiling and stays there for the hold";
        }
    }

    ASSERT_GE(holds.size(), 5u);
    EXPECT_EQ(std::vector<size_t>(holds.begin(), holds.begin() + 5), (std::vector<size_t>{256, 512, 1024, 2048, 2048}));
    /// Only the requests of one storm time out: the first one sets the ceiling, the others were in flight with it.
    for (const size_t answered : timed_out_at)
    {
        const auto storm = std::upper_bound(lowered_at.begin(), lowered_at.end(), answered);
        ASSERT_NE(storm, lowered_at.begin()) << "a timeout at " << answered << " before any storm";
        EXPECT_LT(answered - *std::prev(storm), workers) << "a timeout at " << answered << " inside a hold";
    }
    /// From the fourth storm on the holds are 2048 quick chunks, so a window of 10 000 answers holds at most five storms.
    for (size_t window = lowered_at[3]; window + 10000 <= 40000; window += 10000)
    {
        const auto in_window = std::ranges::count_if(timed_out_at, [&](size_t at) { return at >= window && at < window + 10000; });
        EXPECT_LE(static_cast<size_t>(in_window), workers * (10000 / 2048 + 1)) << window;
    }
}

/// A burst of failures lowers the ceiling to 1 within five bad answers; no hold is longer than 4096 quick chunks. Once
/// the store answers quickly again, each hold that ends halves the next one, so the size is back at 512 within
/// 4096 + 2048 + 1024 + 512 + 6 * 256 quick chunks.
TEST(CASGCBlobChunkSize, AfterABurstOfFailuresEachHoldThatEndsHalvesTheNext)
{
    BlobChunkSize size{16};
    InFlightChunks chunks(size, 48);
    const auto quick = [](const BlobChunkSize::Chunk &) { return StoreAnswer::Quick; };
    const auto failed = [](const BlobChunkSize::Chunk &) { return StoreAnswer::Failed; };
    for (size_t i = 0; i < 10000 && size.next(InFlightChunks::kLimit) < 512; ++i)
        chunks.answerOldest(quick);
    ASSERT_EQ(size.next(InFlightChunks::kLimit), 512u);
    ASSERT_EQ(size.ceiling(), 0u);

    std::vector<size_t> ceilings;
    std::vector<size_t> holds;
    for (size_t i = 0; i < 10000 && ceilings.size() < 5; ++i)
    {
        const size_t ceiling_before = size.ceiling();
        const size_t hold_before = size.ceilingHold();
        chunks.answerOldest(failed);
        if (size.ceiling() == ceiling_before && size.ceilingHold() == hold_before)
            continue;
        ceilings.push_back(size.ceiling());
        holds.push_back(size.ceilingHold());
    }
    EXPECT_EQ(ceilings, (std::vector<size_t>{256, 8, 4, 2, 1}));
    EXPECT_EQ(holds, (std::vector<size_t>{256, 1024, 4096, 4096, 4096}));
    EXPECT_EQ(size.next(InFlightChunks::kLimit), 1u);

    /// One chunk in flight from here on, so every quick answer counts towards the hold.
    chunks.abandon();
    InFlightChunks one(size, 1);
    size_t quick_chunks = 0;
    size_t probes = 0;
    while (size.next(InFlightChunks::kLimit) < 512 && quick_chunks < 20000)
    {
        if (one.answerOldest(quick).probe)
            ++probes;
        else
            ++quick_chunks;
    }
    EXPECT_EQ(size.next(InFlightChunks::kLimit), 512u);
    EXPECT_LE(quick_chunks, 4096u + 2048 + 1024 + 512 + 6 * 256);
    EXPECT_EQ(probes, 18u) << "two probes per doubling from 1 to 512";
}

/// Requests of 128 keys answer after 0.6 of the timeout, requests of 64 keys quickly. The first slow answer leaves the
/// size at 64 and sets the ceiling there; no request of 128 goes out for the next 256 quick chunks, and the next slow
/// probe holds longer.
TEST(CASGCBlobChunkSize, SlowAnswersOfTwiceTheSizeDoNotFlipTheSize)
{
    BlobChunkSize size{16};
    InFlightChunks chunks(size, 48);
    const auto store = [](const BlobChunkSize::Chunk & chunk) { return chunk.keys >= 128 ? StoreAnswer::Slow : StoreAnswer::Quick; };
    for (size_t i = 0; i < 10000 && size.next(InFlightChunks::kLimit) < 64; ++i)
        chunks.answerOldest(store);
    ASSERT_EQ(size.next(InFlightChunks::kLimit), 64u);

    std::vector<size_t> holds;
    for (size_t i = 0; i < 10000 && holds.size() < 2; ++i)
    {
        if (store(chunks.answerOldest(store)) != StoreAnswer::Slow)
            continue;
        EXPECT_EQ(size.next(InFlightChunks::kLimit), 64u);
        EXPECT_EQ(size.ceiling(), 64u);
        holds.push_back(size.ceilingHold());
        /// Count the quick answers until the next request of 128 keys is taken.
        size_t quick_answers = 0;
        while (chunks.taken.back().keys < 128 && quick_answers < 10000)
            quick_answers += store(chunks.answerOldest(store)) == StoreAnswer::Quick;
        EXPECT_GE(quick_answers, 256u);
    }
    EXPECT_EQ(holds, (std::vector<size_t>{256, 512}));
}

/// Every request costs the same time per key, so a larger request never pays. The size stays at one key, and each
/// probe that does not pay holds the next one off for one hold of the same length.
TEST(CASGCBlobChunkSize, FlatTimePerKeyKeepsOneKeyAndProbesOncePerHold)
{
    BlobChunkSize size;
    std::vector<size_t> regular_before_probe;
    size_t regular = 0;
    size_t since_probe = 0;
    while (regular < 10000)
    {
        const BlobChunkSize::Chunk chunk = take(size);
        size.onAnswered(chunk, 1000, millis(10 * chunk.keys), kTimeoutMs);
        ASSERT_EQ(size.next(1000), 1u) << "after " << regular << " requests";
        EXPECT_LE(size.ceiling(), 2u);
        if (!chunk.probe)
        {
            ++regular;
            ++since_probe;
            continue;
        }
        EXPECT_EQ(chunk.keys, 2u);
        EXPECT_EQ(size.ceiling(), 1u);
        EXPECT_EQ(size.ceilingHold(), kBlobChunkCeilingHoldMin) << "a probe that does not pay holds no longer each time";
        regular_before_probe.push_back(std::exchange(since_probe, 0));
    }
    ASSERT_GE(regular_before_probe.size(), 30u);
    EXPECT_EQ(regular_before_probe.front(), kBlobChunkQuickRun);
    for (size_t i = 1; i < regular_before_probe.size(); ++i)
        EXPECT_EQ(regular_before_probe[i], kBlobChunkCeilingHoldMin + kBlobChunkQuickRun) << i;
    EXPECT_EQ(size.lowerings(), 0u) << "no answer was bad";
}

/// Every request takes the same time whatever its keys, so the time per key halves with each doubling. The size climbs
/// to the limit, two probes per step.
TEST(CASGCBlobChunkSize, FlatRequestTimeDoublesTheSizeAfterTwoProbesPerStep)
{
    BlobChunkSize size;
    std::vector<size_t> sizes{size.next(1000)};
    std::vector<size_t> probes_per_step;
    size_t probes = 0;
    for (size_t i = 0; i < 10000 && size.next(1000) < 1000; ++i)
    {
        const BlobChunkSize::Chunk chunk = take(size);
        size.onAnswered(chunk, 1000, millis(100), kTimeoutMs);
        probes += chunk.probe;
        if (size.next(1000) == sizes.back())
            continue;
        sizes.push_back(size.next(1000));
        probes_per_step.push_back(std::exchange(probes, 0));
    }
    EXPECT_EQ(sizes, (std::vector<size_t>{1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1000}));
    EXPECT_EQ(probes_per_step, std::vector<size_t>(10, 2));
    EXPECT_EQ(size.ceiling(), 0u);
}

/// The first probe pays, the second does not: the size stays, and the second one caps probes at the current size for a
/// hold that does not grow.
TEST(CASGCBlobChunkSize, OneWinningProbeThenALosingOneKeepsTheSize)
{
    BlobChunkSize size;
    for (size_t i = 0; i < kBlobChunkQuickRun; ++i)
        size.onAnswered(take(size), 1000, millis(100), kTimeoutMs);
    const BlobChunkSize::Chunk first = take(size);
    ASSERT_TRUE(first.probe);
    size.onAnswered(first, 1000, millis(100), kTimeoutMs);
    EXPECT_EQ(size.next(1000), 1u) << "one win does not change the size";
    const BlobChunkSize::Chunk second = take(size);
    ASSERT_TRUE(second.probe) << "the first win sends the second probe at once";
    size.onAnswered(second, 1000, millis(200), kTimeoutMs);
    EXPECT_EQ(size.next(1000), 1u);
    EXPECT_EQ(size.ceiling(), 1u);
    EXPECT_EQ(size.ceilingHold(), kBlobChunkCeilingHoldMin);
    EXPECT_EQ(size.lowerings(), 0u) << "a probe that does not pay is not a bad answer";
    EXPECT_FALSE(size.plan(1000, 1000).probe);

    size.onAnswered(take(size), 1000, millis(kSlowMs), kTimeoutMs);
    EXPECT_EQ(size.ceilingHold(), kBlobChunkCeilingHoldMin) << "the losing probe did not make the next hold longer";
}

/// A probe pays when its time per key is at most three quarters of the current one.
TEST(CASGCBlobChunkSize, ProbeMustCutTheTimePerKeyByAQuarter)
{
    /// One key takes 100 ms; a probe of two keys after 160 ms saves 20%, after 150 ms 25%, after 140 ms 30%.
    for (const auto & [probe_ms, adopted] : {std::pair<uint64_t, bool>{160, false}, {150, true}, {140, true}})
    {
        SCOPED_TRACE(probe_ms);
        BlobChunkSize size;
        for (size_t i = 0; i < kBlobChunkQuickRun; ++i)
            size.onAnswered(take(size), 1000, millis(100), kTimeoutMs);
        for (size_t i = 0; i < 2 && size.next(1000) == 1 && !size.ceiling(); ++i)
        {
            const BlobChunkSize::Chunk probe = take(size);
            ASSERT_TRUE(probe.probe);
            size.onAnswered(probe, 1000, millis(probe_ms), kTimeoutMs);
        }
        EXPECT_EQ(size.next(1000), adopted ? 2u : 1u);
        EXPECT_EQ(size.ceiling(), adopted ? 0u : 1u);
    }
}

/// A zero time says only that the clock did not move: a probe against a zero baseline or answered in zero time does
/// not pay. Below a millisecond the time per key still decides.
TEST(CASGCBlobChunkSize, ZeroOrSubMillisecondTimesDoNotGrowTheSize)
{
    using std::chrono::microseconds;
    struct Case
    {
        const char * name;
        microseconds single;
        microseconds probe;
        bool adopted;
    };
    const Case cases[] = {
        {"zero baseline, zero probe", microseconds(0), microseconds(0), false},
        {"zero baseline, timed probe", microseconds(0), microseconds(50), false},
        {"timed baseline, zero probe", microseconds(100), microseconds(0), false},
        /// 100 us per key alone, 400 us per key in a probe of two.
        {"probe that costs more per key", microseconds(100), microseconds(800), false},
        {"probe that costs less per key", microseconds(100), microseconds(100), true},
    };
    for (const Case & c : cases)
    {
        SCOPED_TRACE(c.name);
        BlobChunkSize size;
        for (size_t i = 0; i < kBlobChunkQuickRun; ++i)
            size.onAnswered(take(size), 1000, c.single, kTimeoutMs);
        for (size_t i = 0; i < kBlobChunkProbeWins && size.next(1000) == 1 && !size.ceiling(); ++i)
        {
            const BlobChunkSize::Chunk probe = take(size);
            ASSERT_TRUE(probe.probe);
            size.onAnswered(probe, 1000, c.probe, kTimeoutMs);
        }
        EXPECT_EQ(size.next(1000), c.adopted ? 2u : 1u);
        EXPECT_EQ(size.ceiling(), c.adopted ? 0u : 1u);
        EXPECT_EQ(size.lowerings(), 0u) << "a probe that does not pay is not a bad answer";
    }
}

/// The baseline is the mean time per key of the last answers of chunks of the full current size taken after the last
/// change, slow ones included. Short chunks, stale chunks and probes do not count.
TEST(CASGCBlobChunkSize, BaselineIsTheMeanTimePerKeyOfTheLastFullChunks)
{
    constexpr uint64_t ms = 1'000'000;
    BlobChunkSize size{16};
    EXPECT_EQ(size.baselineNsPerKey(), 0u);
    for (size_t i = 0; i < kBlobChunkQuickRun; ++i)
        size.onAnswered(take(size), 1000, millis(160), kTimeoutMs);
    EXPECT_EQ(size.baselineNsPerKey(), 10 * ms);
    /// 16 keys available: a chunk of the current size, not a probe.
    size.onAnswered(take(size, 16), 1000, millis(1600), kTimeoutMs);
    EXPECT_EQ(size.baselineNsPerKey(), (7 * 10 + 100) * ms / 8) << "a slow answer that is not bad counts";
    size.onAnswered(take(size, 10), 1000, millis(1000), kTimeoutMs);
    EXPECT_EQ(size.baselineNsPerKey(), (7 * 10 + 100) * ms / 8) << "a short chunk does not count";

    /// A bad answer changes the size and clears the baseline; a chunk taken before it does not count.
    const BlobChunkSize::Chunk stale = take(size);
    size.onAnswered(take(size), 1000, millis(kSlowMs), kTimeoutMs);
    ASSERT_EQ(size.next(1000), 8u);
    EXPECT_EQ(size.baselineNsPerKey(), 0u);
    size.onAnswered(take(size), 1000, millis(80), kTimeoutMs);
    size.onAnswered(stale, 1000, millis(1600), kTimeoutMs);
    EXPECT_EQ(size.baselineNsPerKey(), 10 * ms) << "a stale chunk does not count";

    BlobChunkSize probed{16};
    for (size_t i = 0; i < kBlobChunkQuickRun; ++i)
        probed.onAnswered(take(probed), 1000, millis(160), kTimeoutMs);
    const BlobChunkSize::Chunk probe = take(probed);
    ASSERT_TRUE(probe.probe);
    probed.onAnswered(probe, 1000, millis(160), kTimeoutMs);
    EXPECT_EQ(probed.next(1000), 16u);
    EXPECT_EQ(probed.baselineNsPerKey(), 10 * ms) << "a probe does not count";
}

/// A bad answer between the two probes applies the bad-answer rule and cancels them: the second probe, answered quickly
/// and cheaply after it, changes nothing.
TEST(CASGCBlobChunkSize, BadAnswerBetweenTheTwoProbesCancelsThem)
{
    BlobChunkSize size{16};
    for (size_t i = 0; i + 1 < kBlobChunkQuickRun; ++i)
        answerQuick(size);
    const BlobChunkSize::Chunk regular = take(size);
    ASSERT_FALSE(regular.probe);
    answerQuick(size);
    const BlobChunkSize::Chunk first = take(size);
    ASSERT_TRUE(first.probe);
    size.onAnswered(first, 1000, millis(kQuickMs), kTimeoutMs);
    ASSERT_EQ(size.next(1000), 16u);
    const BlobChunkSize::Chunk second = take(size);
    ASSERT_TRUE(second.probe);

    size.onAnswered(regular, 1000, millis(kSlowMs), kTimeoutMs);
    EXPECT_EQ(size.next(1000), 8u);
    EXPECT_EQ(size.ceiling(), 8u);
    size.onAnswered(second, 1000, millis(kQuickMs), kTimeoutMs);
    EXPECT_EQ(size.next(1000), 8u) << "the second probe was taken before the bad answer";
    EXPECT_EQ(size.ceiling(), 8u);
    EXPECT_FALSE(size.probing());
    EXPECT_FALSE(size.plan(1000, 1000).probe) << "the sequence starts over after a quick run";
}

/// Every wave starts at half the size, whatever its keys. The ceiling and its hold stay; the baseline starts over.
TEST(CASGCBlobChunkSize, EveryWaveStartsOneStepLower)
{
    BlobChunkSize size{32};
    size.onWaveStart(1000);
    EXPECT_EQ(size.next(1000), 16u);
    size.onWaveStart(1000);
    EXPECT_EQ(size.next(1000), 8u) << "every wave halves once";
    BlobChunkSize above_the_limit{64};
    above_the_limit.onWaveStart(40);
    EXPECT_EQ(above_the_limit.next(40), 20u) << "half of the size the limit leaves";

    BlobChunkSize held{32};
    held.onAnswered(take(held), 1000, millis(kSlowMs), kTimeoutMs);
    ASSERT_EQ(held.next(1000), 16u);
    ASSERT_EQ(held.ceiling(), 16u);
    answerQuick(held);
    const size_t hold = held.ceilingHold();
    ASSERT_NE(held.baselineNsPerKey(), 0u);
    held.onWaveStart(1000);
    EXPECT_EQ(held.next(1000), 8u);
    EXPECT_EQ(held.ceiling(), 16u);
    EXPECT_EQ(held.ceilingHold(), hold);
    EXPECT_EQ(held.baselineNsPerKey(), 0u);

    /// The halving also cancels a probe that paid: two more must pay at the new size.
    BlobChunkSize probed{16};
    ASSERT_NO_FATAL_FAILURE(probeOnce(probed, kQuickMs));
    probed.onWaveStart(1000);
    ASSERT_EQ(probed.next(1000), 8u);
    ASSERT_NO_FATAL_FAILURE(probeOnce(probed, kQuickMs));
    EXPECT_EQ(probed.next(1000), 8u) << "the win before the halving does not count";
    ASSERT_NO_FATAL_FAILURE(probeOnce(probed, kQuickMs));
    EXPECT_EQ(probed.next(1000), 16u);

    BlobChunkSize one;
    one.onWaveStart(1000);
    EXPECT_EQ(one.next(1000), 1u);
    BlobChunkSize single_key_store{16};
    single_key_store.onWaveStart(1);
    EXPECT_EQ(single_key_store.next(1), 1u);
}

/// A failed request lowers the size to half the request but not below 16 keys, whatever the start size is.
TEST(CASGCBlobChunkSize, WholeFailedRequestCapsTheSizeAtSixteen)
{
    BlobChunkSize size{64};
    EXPECT_EQ(size.onFailed(take(size), 1000), 32u);
    EXPECT_EQ(size.next(1000), kBlobChunkFailedRequestKeys);
    EXPECT_EQ(size.ceiling(), 32u);
}

/// `cas_gc_bulk_delete_chunk_keys = 1`: every request carries one key, and no probe goes out however quick the answers.
TEST(CASGCBlobChunkSize, SingleKeyLimitSendsNoProbe)
{
    for (const size_t start_keys : {kBlobChunkStartKeys, size_t{16}})
    {
        SCOPED_TRACE(start_keys);
        BlobChunkSize size{start_keys};
        for (size_t i = 0; i < 10000; ++i)
        {
            const BlobChunkSize::Chunk chunk = take(size, 1000, 1);
            ASSERT_FALSE(chunk.probe);
            ASSERT_EQ(chunk.keys, 1u);
            size.onAnswered(chunk, 1, millis(i % 2 ? 0 : 100), kTimeoutMs);
        }
        size.onWaveStart(1);
        EXPECT_EQ(size.next(1), 1u);
        EXPECT_EQ(size.ceiling(), 0u);
    }
}

namespace
{

/// Numbered blobs `first .. first + count - 1` under one committed ref of their own namespace.
struct BlobSet
{
    RootNamespace ns;
    ManifestRef ref;
    uint64_t first = 0;
    uint64_t count = 0;
};

BlobSet publishBlobSet(Backend & backend, const Pool & store, const String & name, uint64_t first, uint64_t count)
{
    BlobSet set{
        .ns = RootNamespace{"00/" + name + "@cas@"},
        .ref = ManifestRef{.writer_epoch = 1, .build_sequence = 1, .manifest_ordinal = 0xAA},
        .first = first,
        .count = count};
    std::vector<ManifestEntry> entries;
    for (uint64_t b = first; b < first + count; ++b)
    {
        writeBlobBody(backend, store.layout(), numberedBlobHash(b));
        entries.push_back(blobEntryFor("f" + std::to_string(b), numberedBlobHash(b)));
    }
    writeManifestRaw(backend, store.layout(), set.ns, set.ref, entries);
    publishCommittedTransition(backend, store.layout(), set.ns, "tbl", std::nullopt, set.ref);
    return set;
}

bool blobSetAbsent(Backend & backend, const Pool & store, const BlobSet & set)
{
    for (uint64_t b = set.first; b < set.first + set.count; ++b)
        if (!blobAbsent(backend, store.layout(), numberedBlobHash(b)))
            return false;
    return true;
}


/// The time the requests sent by this thread took, on the clock `ChunkSizeFixture` times blob deletes with. Per thread,
/// so a request's measured time is its own cost however many requests run at once.
thread_local uint64_t requests_us_on_this_thread = 0;

/// Records every conditional delete request in arrival order. `on_request` runs before the store answers; it may throw
/// to fail the request. Each request takes `request_us` on the sending thread's clock first, also when it fails.
/// `reply`, when set, answers instead of the store.
class ChunkSizeRecordingBackend : public InMemoryBackend
{
public:
    std::function<void(size_t keys)> on_request;
    /// The same time for any number of keys, so a larger request always costs less per key.
    std::function<uint64_t(size_t keys)> request_us = [](size_t) { return 1000; };
    std::function<std::vector<RawBatchRemoveResult>(const std::vector<RawConditionalRemove> &, TransportAccess &)> reply;

    /// Holds the first request of more than `above` keys until `others` more requests arrived or every one of
    /// `all_keys` was sent once, and counts the requests of at least its size that arrive meanwhile. A request can reach
    /// the store well after the GC took it, so the held one may be among the last.
    void holdFirstRequestAbove(size_t above, size_t others, size_t all_keys)
    {
        std::lock_guard lock(mutex);
        hold_above = above;
        hold_others = others;
        hold_all_keys = all_keys;
    }

    size_t overlapsOfTheHeldRequest() const
    {
        std::lock_guard lock(mutex);
        return overlaps;
    }

    size_t peakInFlightOf(size_t keys) const
    {
        std::lock_guard lock(mutex);
        const auto it = peak_by_size.find(keys);
        return it == peak_by_size.end() ? 0 : it->second;
    }

    std::vector<size_t> takeSizes()
    {
        std::lock_guard lock(mutex);
        return std::exchange(sizes, {});
    }

    std::vector<std::vector<String>> takeRequests()
    {
        std::lock_guard lock(mutex);
        return std::exchange(requests, {});
    }

    std::vector<RawBatchRemoveResult> removeManyIfTokensMatch(
        const std::vector<RawConditionalRemove> & removals, TransportAccess & access) override
    {
        const size_t keys = removals.size();
        {
            std::unique_lock lock(mutex);
            sizes.push_back(keys);
            std::vector<String> request_keys;
            for (const auto & removal : removals)
                request_keys.push_back(removal.key);
            requests.push_back(std::move(request_keys));
            ++arrivals;
            keys_sent += keys;
            size_t & now = in_flight_by_size[keys];
            ++now;
            peak_by_size[keys] = std::max(peak_by_size[keys], now);
            if (held_keys && keys >= held_keys)
                ++overlaps;
            changed.notify_all();
            if (hold_others && keys > hold_above)
            {
                held_keys = keys;
                const size_t target = arrivals + std::exchange(hold_others, 0);
                if (!changed.wait_for(
                        lock, std::chrono::seconds(30), [&] { return arrivals >= target || keys_sent >= hold_all_keys; }))
                    ADD_FAILURE() << "only " << arrivals << " of " << target << " requests arrived while one of " << keys
                                  << " keys was held";
                held_keys = 0;
            }
        }
        SCOPE_EXIT({
            std::lock_guard lock(mutex);
            --in_flight_by_size[keys];
        });
        requests_us_on_this_thread += request_us(keys);
        if (on_request)
            on_request(keys);
        if (reply)
            return reply(removals, access);
        return InMemoryBackend::removeManyIfTokensMatch(removals, access);
    }

private:
    mutable std::mutex mutex;
    std::condition_variable changed;
    std::vector<size_t> sizes;
    std::vector<std::vector<String>> requests;
    size_t hold_above = 0;
    size_t hold_others = 0;
    size_t hold_all_keys = 0;
    size_t keys_sent = 0;
    size_t held_keys = 0;
    size_t overlaps = 0;
    size_t arrivals = 0;
    std::map<size_t, size_t> in_flight_by_size;
    std::map<size_t, size_t> peak_by_size;
};

/// A pool with conditional batch deletes and a `Gc` whose monotonic clock moves only by the time of the blob delete
/// requests, on the thread that sent them.
struct ChunkSizeFixture
{
    std::shared_ptr<ChunkSizeRecordingBackend> backend = std::make_shared<ChunkSizeRecordingBackend>();
    std::shared_ptr<std::atomic<uint64_t>> mono_us = std::make_shared<std::atomic<uint64_t>>(1'000'000'000);
    PoolPtr store;
    std::unique_ptr<Gc> gc;

    explicit ChunkSizeFixture(uint64_t concurrency, uint64_t chunk_keys = kBulkDeleteMaxKeys, uint64_t attempt_timeout_ms = 0,
                              uint64_t gc_shards = 1)
    {
        backend->pinConditionalBatchDeleteSupport(true);
        PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
        config.gc_io_concurrency = concurrency;
        config.gc_shards = gc_shards;
        config.gc_bulk_delete_chunk_keys = chunk_keys;
        config.skip_access_check = true;
        if (attempt_timeout_ms)
        {
            backend->setAttemptTimeoutMs(attempt_timeout_ms);
            config.cas_request_budget.attempt_timeout_ms = attempt_timeout_ms;
        }
        store = Pool::open(backend, std::move(config));
        /// A request that retries ends at its window on this clock instead of in real time.
        VirtualRetryClock::installOn(store);
        gc = std::make_unique<Gc>(store, kGc, std::function<uint64_t()>{}, [clock = mono_us] { return clock->load() / 1000; });
        gc->setBlobDeleteClockForTest([clock = mono_us] { return clock->load() + requests_us_on_this_thread; });
    }

    BlobSet publish(const String & name, uint64_t first, uint64_t count)
    {
        return publishBlobSet(*backend, *store, name, first, count);
    }

    /// One round over the published sets before any of them is dropped.
    void settle()
    {
        runRegularRoundReclaiming(*gc);
        store->renewWatermarkOnce();
        ASSERT_TRUE(backend->takeSizes().empty());
    }

    /// Drops `set`, runs rounds until its bodies are gone and returns the sizes of the requests sent meanwhile.
    std::vector<size_t> reclaim(const BlobSet & set)
    {
        dropRefTransition(*backend, store->layout(), set.ns, "tbl", set.ref);
        for (int i = 0; i < 8 && !blobSetAbsent(*backend, *store, set); ++i)
        {
            runRegularRoundReclaiming(*gc);
            store->renewWatermarkOnce();
        }
        EXPECT_TRUE(blobSetAbsent(*backend, *store, set));
        return backend->takeSizes();
    }

    /// Drops `set` and runs rounds until one sends a delete request. Returns that round's exception.
    std::exception_ptr failingRound(const BlobSet & set)
    {
        dropRefTransition(*backend, store->layout(), set.ns, "tbl", set.ref);
        for (int i = 0; i < 8; ++i)
        {
            std::exception_ptr error;
            try
            {
                runRegularRoundReclaiming(*gc);
            }
            catch (...)
            {
                error = std::current_exception();
            }
            if (error)
                return error;
            store->renewWatermarkOnce();
        }
        ADD_FAILURE() << "no round failed";
        return nullptr;
    }
};

std::vector<size_t> repeated(std::initializer_list<std::pair<size_t, size_t>> runs)
{
    std::vector<size_t> out;
    for (const auto & [count, keys] : runs)
        out.insert(out.end(), count, keys);
    return out;
}

}

TEST(CASGCRedeleteConcurrency, OneCallGrowsTheChunkSizeByQuickProbes)
{
    ChunkSizeFixture fixture(/*concurrency=*/1);
    const BlobSet first = fixture.publish("c1", 1, 1000);
    const BlobSet second = fixture.publish("c2", 1001, 600);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());

    /// Eight quick chunks of the current size earn a probe of twice the size, and two probes that cost less per key make
    /// their size current. Three chunks of 64 are too few for a probe of 128.
    EXPECT_EQ(fixture.reclaim(first), repeated({{8, 1}, {10, 2}, {10, 4}, {10, 8}, {10, 16}, {10, 32}, {5, 64}, {1, 52}}));
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 64u);
    EXPECT_EQ(fixture.reclaim(second), repeated({{8, 32}, {5, 64}, {1, 24}})) << "the next round starts one step lower";
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 64u);

    Gc fresh(fixture.store, kGc);
    EXPECT_EQ(fresh.conditionalDeleteKeysPerChunk(), kBlobChunkStartKeys);
}

TEST(CASGCRedeleteConcurrency, FailedChunkIsResentInSmallerChunks)
{
    ChunkSizeFixture fixture(/*concurrency=*/1);
    const BlobSet failing = fixture.publish("d2", 1001, 96);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    /// The wave of 96 keys over one worker starts at 32.
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(64);

    std::atomic<bool> failed{false};
    fixture.backend->on_request = [&](size_t keys)
    {
        if (keys == 32 && !failed.exchange(true))
            throw Poco::TimeoutException("lost conditional delete response");
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));

    /// Back to 16 after the failure, the resent keys go at most 16 at a time, and 16 is the ceiling.
    EXPECT_EQ(fixture.reclaim(failing), repeated({{1, 32}, {6, 16}}));
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), 32u);
    EXPECT_EQ(rows->total("delete_chunks"), 7u);
    EXPECT_EQ(rows->total("jobs_failed"), 0u);
    EXPECT_EQ(rows->total("delete_chunk_jobs_failed"), 0u);
    EXPECT_EQ(rows->total("deleted"), 96u);
    EXPECT_EQ(rows->total("absent"), 0u);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 16u);
    EXPECT_EQ(rows->last("delete_blob_keys_ceiling"), 16u);
}

TEST(CASGCRedeleteConcurrency, StoreFailingEveryMultiKeyRequestDeletesKeyByKey)
{
    {
        ChunkSizeFixture fixture(/*concurrency=*/1);
        const BlobSet set = fixture.publish("e1", 1, 40);
        ASSERT_NO_FATAL_FAILURE(fixture.settle());
        fixture.gc->setConditionalDeleteKeysPerChunkForTest(16);
        fixture.backend->on_request = [](size_t keys)
        {
            if (keys > 1)
                throw Poco::TimeoutException("multi-key delete lost");
        };
        auto rows = std::make_shared<PendingDeletesRows>();
        fixture.gc->setPhaseSink(recordPendingDeletes(rows));

        /// The wave starts at 8. Each failure halves the size and lowers the ceiling to it; at one key the ceiling holds off
        /// any probe.
        const std::vector<size_t> expected = repeated({{1, 8}, {1, 4}, {1, 2}, {40, 1}});
        EXPECT_EQ(fixture.reclaim(set), expected);
        EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 1u);
        EXPECT_EQ(rows->last("delete_blob_keys_ceiling"), 1u);
        EXPECT_EQ(rows->total("delete_blob_keys_resent"), 4u + 2 + 1 + 7);
        EXPECT_EQ(rows->total("delete_chunks"), expected.size());
        EXPECT_EQ(rows->total("jobs_failed"), 0u);
        EXPECT_EQ(rows->total("deleted"), 40u);
    }
    {
        ChunkSizeFixture fixture(/*concurrency=*/4);
        const BlobSet set = fixture.publish("e2", 1, 40);
        ASSERT_NO_FATAL_FAILURE(fixture.settle());
        fixture.gc->setConditionalDeleteKeysPerChunkForTest(16);
        fixture.backend->on_request = [](size_t keys)
        {
            if (keys > 1)
                throw Poco::TimeoutException("multi-key delete lost");
        };
        auto rows = std::make_shared<PendingDeletesRows>();
        fixture.gc->setPhaseSink(recordPendingDeletes(rows));
        const auto sizes = fixture.reclaim(set);
        EXPECT_EQ(static_cast<size_t>(std::ranges::count(sizes, 1u)), 40u) << "every key went out alone in the end";
        EXPECT_EQ(rows->total("jobs_failed"), 0u);
        EXPECT_EQ(rows->total("deleted"), 40u);
    }
}

TEST(CASGCRedeleteConcurrency, ConcurrentWorkersProbeALargerSizeOneRequestAtATime)
{
    ChunkSizeFixture fixture(/*concurrency=*/48);
    const BlobSet set = fixture.publish("g1", 1, 3000);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    /// The wave starts at half of 32.
    constexpr size_t start = 16;
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(2 * start);
    /// The first probe is held until 16 more requests passed it: they must all carry the smaller current size.
    fixture.backend->holdFirstRequestAbove(start, /*others=*/16, /*all_keys=*/3000);

    const auto sizes = fixture.reclaim(set);
    ASSERT_FALSE(sizes.empty());
    EXPECT_EQ(sizes.front(), start);
    EXPECT_EQ(fixture.backend->overlapsOfTheHeldRequest(), 0u) << "a second request of a probed size started before the probe answered";
    size_t largest = 0;
    for (const size_t keys : sizes)
    {
        if (keys <= largest)
            continue;
        if (largest)
            EXPECT_LE(keys, 2 * largest) << "the size grew by more than one doubling per probe";
        largest = keys;
    }
    /// How far the size grows depends on how many keys the other workers took meanwhile; the first probe always runs.
    EXPECT_GE(largest, 2 * start);
}

TEST(CASGCRedeleteConcurrency, ProbeTheStoreNeverAnswersStaysTheOnlyRequestOfItsSize)
{
    ChunkSizeFixture fixture(/*concurrency=*/8);
    const BlobSet set = fixture.publish("q1", 1, 640);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    /// The wave starts at half of 32.
    constexpr size_t start = 16;
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(2 * start);
    /// The first probe waits until 16 more requests passed it, then times out like every later one.
    fixture.backend->holdFirstRequestAbove(start, /*others=*/16, /*all_keys=*/640);
    fixture.backend->on_request = [](size_t keys)
    {
        if (keys == 2 * start)
            throw Poco::TimeoutException("probe lost");
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));

    const auto sizes = fixture.reclaim(set);
    const size_t probes = static_cast<size_t>(std::ranges::count(sizes, 2 * start));
    EXPECT_GE(probes, 1u);
    EXPECT_EQ(fixture.backend->peakInFlightOf(2 * start), 1u);
    EXPECT_EQ(fixture.backend->overlapsOfTheHeldRequest(), 0u) << "the other workers kept the current size while the probe was out";
    for (const size_t keys : sizes)
        EXPECT_TRUE(keys == 2 * start || keys <= start) << keys;
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), start);
    EXPECT_EQ(rows->total("deleted"), 640u);
    EXPECT_EQ(rows->total("jobs_failed"), 0u);
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), probes * 2 * start);
}

/// Eight chunks of the current size fail together. The first failure halves the size and sets the ceiling; the seven
/// late ones only go back to the queue.
TEST(CASGCRedeleteConcurrency, LateFailuresOfLargerChunksOnlyRequeue)
{
    constexpr size_t burst = 8;
    constexpr size_t keys = 8;
    ChunkSizeFixture fixture(/*concurrency=*/burst);
    const BlobSet set = fixture.publish("r1", 1, 4 * burst * keys);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    /// The wave starts at half of `2 * keys`.
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(2 * keys);
    std::mutex mutex;
    std::condition_variable all_arrived;
    size_t arrived = 0;
    fixture.backend->on_request = [&](size_t)
    {
        std::unique_lock lock(mutex);
        if (arrived >= burst)
            return;
        ++arrived;
        all_arrived.notify_all();
        if (!all_arrived.wait_for(lock, std::chrono::seconds(30), [&] { return arrived >= burst; }))
            ADD_FAILURE() << "only " << arrived << " requests were in flight together";
        throw Poco::TimeoutException("lost conditional delete response");
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));
    ScopedLogCapture capture("CasGc", "warning");

    const auto sizes = fixture.reclaim(set);
    ASSERT_GT(sizes.size(), burst);
    EXPECT_EQ(std::vector<size_t>(sizes.begin(), sizes.begin() + burst), std::vector<size_t>(burst, keys));
    for (auto it = sizes.begin() + burst; it != sizes.end(); ++it)
        EXPECT_LE(*it, keys / 2) << "no request above the ceiling";
    EXPECT_EQ(capture.count("CAS gc: 1 slow or failed blob delete requests lowered the request ceiling"), 1u)
        << "a late failure lowered the ceiling again:\n" << capture.captured();
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), keys / 2);
    EXPECT_EQ(rows->last("delete_blob_keys_ceiling"), keys / 2);
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), burst * keys);
    EXPECT_EQ(rows->total("deleted"), 4 * burst * keys);
    EXPECT_EQ(rows->total("jobs_failed"), 0u);
}

TEST(CASGCRedeleteConcurrency, SlowAnswerHalvesTheChunkSize)
{
    constexpr uint64_t attempt_timeout_ms = 1000;
    ChunkSizeFixture fixture(/*concurrency=*/1, kBulkDeleteMaxKeys, attempt_timeout_ms);
    const BlobSet set = fixture.publish("h1", 1, 300);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    /// The wave of 300 keys over one worker starts at 16.
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(32);

    /// Eight quick, two quick probes, exactly half the timeout (not slow), slower than half the timeout, exactly a
    /// quarter (neither quick nor slow), then quick ones held at the new ceiling.
    std::vector<uint64_t> answer_ms(kBlobChunkQuickRun + 2, 1);
    answer_ms.insert(answer_ms.end(), {attempt_timeout_ms / 2, attempt_timeout_ms / 2 + 1, attempt_timeout_ms / 4});
    std::atomic<size_t> request{0};
    fixture.backend->request_us = [&](size_t)
    {
        const size_t index = request++;
        return (index < answer_ms.size() ? answer_ms[index] : 1) * 1000;
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));
    ScopedLogCapture capture("CasGc", "warning");
    EXPECT_EQ(fixture.reclaim(set), repeated({{8, 16}, {4, 32}, {2, 16}, {1, 12}}));
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 16u);
    EXPECT_EQ(rows->last("delete_blob_keys_ceiling"), 16u);
    EXPECT_EQ(capture.count("the first: a request of 32 keys was answered after 501 ms; the ceiling is 16 keys"), 1u)
        << capture.captured();
}

#if USE_AWS_S3
TEST(CASGCRedeleteConcurrency, PartlyAnsweredChunkResendsOnlyItsUnansweredKey)
{
    constexpr size_t keys = 16;
    ChunkSizeFixture fixture(/*concurrency=*/1);
    /// The wave starts at half the seeded size.
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(2 * keys);
    const BlobSet set = fixture.publish("s1", 1, keys);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    constexpr size_t failed_key = 7;
    std::atomic<bool> answered_partly{false};
    fixture.backend->reply = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess & access)
    {
        std::vector<Backend::RawBatchRemoveResult> answer;
        for (size_t i = 0; i < removals.size(); ++i)
        {
            if (i == failed_key && !answered_partly.exchange(true))
                answer.push_back(std::unexpected(std::make_exception_ptr(
                    DB::S3Exception("We encountered an internal error.", Aws::S3::S3Errors::INTERNAL_FAILURE, "InternalError"))));
            else
                answer.push_back(fixture.backend->remove(removals[i].key, removals[i].expected_token, access));
        }
        return answer;
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));
    ScopedLogCapture capture("CasGc", "warning");

    fixture.backend->takeRequests();
    EXPECT_EQ(fixture.reclaim(set), (std::vector<size_t>{keys, 1}));
    const auto requests = fixture.backend->takeRequests();
    EXPECT_EQ(capture.count("the first: a request of 16 keys left 1 keys unanswered: "
                            "Code: 499. DB::Exception: We encountered an internal error."), 1u)
        << capture.captured();

    ASSERT_EQ(requests.size(), 2u);
    ASSERT_EQ(requests[0].size(), keys);
    EXPECT_EQ(requests[1], (std::vector<String>{requests[0][failed_key]})) << "the store never sees the answered keys again";
    EXPECT_EQ(rows->total("deleted"), keys);
    EXPECT_EQ(rows->total("absent"), 0u);
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), 1u);
    EXPECT_EQ(rows->total("delete_chunks"), 2u);
    EXPECT_EQ(rows->total("jobs_failed"), 0u);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), keys / 2) << "a partial answer halves the size";
}

TEST(CASGCRedeleteConcurrency, PermissionErrorOnAMultiKeyChunkIsFinal)
{
    constexpr size_t keys = 16;
    ChunkSizeFixture fixture(/*concurrency=*/1);
    /// The wave starts at half the seeded size.
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(2 * keys);
    const BlobSet set = fixture.publish("t1", 1, keys);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    fixture.backend->on_request = [](size_t)
    {
        throw DB::S3Exception(Aws::S3::S3Errors::ACCESS_DENIED, "Access Denied");
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));

    EXPECT_TRUE(fixture.failingRound(set));
    EXPECT_EQ(fixture.backend->takeSizes(), (std::vector<size_t>{keys})) << "a refusal is not resent";
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), 0u);
    EXPECT_EQ(rows->total("jobs_failed"), keys);
    EXPECT_EQ(rows->total("delete_chunk_jobs_failed"), 1u);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), keys) << "a refusal says nothing about the size";
}
#endif

/// A resend after a lost response finds the keys the lost attempt removed: the store answers `NoSuchKey`, recorded as
/// `absent`, as for a body some other delete removed.
TEST(CASGCRedeleteConcurrency, ResentKeyThatAnswersGoneAfterALostResponseIsRecordedAbsent)
{
    /// The wave starts at half of four.
    ChunkSizeFixture fixture(/*concurrency=*/1, /*chunk_keys=*/4);
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(4);
    const BlobSet set = fixture.publish("u1", 1, 2);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    std::atomic<bool> lost{false};
    fixture.backend->reply = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess & access)
    {
        std::vector<Backend::RawBatchRemoveResult> answer;
        for (const auto & removal : removals)
            answer.push_back(fixture.backend->remove(removal.key, removal.expected_token, access));
        if (removals.size() == 2 && !lost.exchange(true))
            throw Poco::TimeoutException("lost conditional delete response");
        return answer;
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));

    EXPECT_EQ(fixture.reclaim(set), (std::vector<size_t>{2, 1, 1}));
    EXPECT_EQ(rows->total("deleted"), 0u);
    EXPECT_EQ(rows->total("absent"), 2u);
    EXPECT_EQ(rows->total("jobs_failed"), 0u);
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), 2u);
}

TEST(CASGCRedeleteConcurrency, OnlyAStoreOrTransportFaultSendsAMultiKeyChunkBackToTheQueue)
{
    struct Case
    {
        const char * name;
        std::function<void()> fail;
        bool requeued;
    };
    const Case cases[] = {
        {"timeout", [] { throw Poco::TimeoutException("lost conditional delete response"); }, true},
        {"retry later", [] { throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "store unavailable"); }, true},
#if USE_AWS_S3
        {"connection", [] { throw DB::S3Exception(Aws::S3::S3Errors::NETWORK_CONNECTION, "Connection refused"); }, true},
        {"throttled", [] { throw DB::S3Exception(Aws::S3::S3Errors::SLOW_DOWN, "SlowDown"); }, true},
        {"access denied", [] { throw DB::S3Exception(Aws::S3::S3Errors::ACCESS_DENIED, "Access Denied"); }, false},
#endif
        {"local fault", [] { throw std::runtime_error("local fault"); }, false},
        {"not implemented", [] { throw DB::Exception(DB::ErrorCodes::NOT_IMPLEMENTED, "no batch delete"); }, false},
        {"limit", [] { throw DB::Exception(DB::ErrorCodes::LIMIT_EXCEEDED, "too many keys"); }, false},
        {"stop", [] { throw DB::Exception(DB::ErrorCodes::ABORTED, "stopped"); }, false},
    };
    for (const Case & c : cases)
    {
        SCOPED_TRACE(c.name);
        /// The wave starts at half of four.
        ChunkSizeFixture fixture(/*concurrency=*/1, /*chunk_keys=*/4);
        fixture.gc->setConditionalDeleteKeysPerChunkForTest(4);
        const BlobSet set = fixture.publish("k1", 1, 2);
        ASSERT_NO_FATAL_FAILURE(fixture.settle());
        std::atomic<bool> fired{false};
        fixture.backend->on_request = [&](size_t keys)
        {
            if (keys == 2 && !fired.exchange(true))
                c.fail();
        };
        auto rows = std::make_shared<PendingDeletesRows>();
        fixture.gc->setPhaseSink(recordPendingDeletes(rows));
        if (c.requeued)
        {
            EXPECT_EQ(fixture.reclaim(set), (std::vector<size_t>{2, 1, 1}));
            EXPECT_EQ(rows->total("delete_blob_keys_resent"), 2u);
            EXPECT_EQ(rows->total("jobs_failed"), 0u);
            EXPECT_EQ(rows->total("deleted"), 2u);
        }
        else
        {
            EXPECT_TRUE(fixture.failingRound(set));
            EXPECT_EQ(fixture.backend->takeSizes(), (std::vector<size_t>{2}));
            EXPECT_EQ(rows->total("delete_blob_keys_resent"), 0u);
            EXPECT_EQ(rows->total("jobs_failed"), 2u);
            EXPECT_EQ(rows->total("delete_chunk_jobs_failed"), 1u);
            EXPECT_FALSE(blobSetAbsent(*fixture.backend, *fixture.store, set));
        }
    }
}

/// The GC request plane's admission ends at teardown, as a mount fence ends a write plane's. A chunk that fails then
/// is final: resending it smaller would only be refused again.
TEST(CASGCRedeleteConcurrency, LostAdmissionMakesAMultiKeyChunkFailureFinal)
{
    /// The wave starts at half of four.
    ChunkSizeFixture fixture(/*concurrency=*/1, /*chunk_keys=*/4);
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(4);
    const BlobSet set = fixture.publish("l1", 1, 2);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    std::atomic<bool> fired{false};
    fixture.backend->on_request = [&](size_t keys)
    {
        if (keys != 2 || fired.exchange(true))
            return;
        fixture.store->beginTeardown();
        throw Poco::TimeoutException("lost conditional delete response");
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));

    EXPECT_TRUE(fixture.failingRound(set));
    EXPECT_EQ(fixture.backend->takeSizes(), (std::vector<size_t>{2})) << "a chunk sent before the admission ended is not resent";
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), 0u);
    EXPECT_EQ(rows->total("jobs_failed"), 2u);
}

namespace
{

/// Takes `count` keys from `next_blob` on.
BlobSet publishNext(ChunkSizeFixture & fixture, const String & name, uint64_t & next_blob, uint64_t count)
{
    const BlobSet set = fixture.publish(name, next_blob, count);
    next_blob += count;
    return set;
}


std::map<size_t, size_t> histogram(const std::vector<size_t> & sizes)
{
    std::map<size_t, size_t> out;
    for (const size_t keys : sizes)
        ++out[keys];
    return out;
}

}

/// A wave too small to give every worker a request of the current size is cut into one request per worker, of nearly
/// equal size, instead of a few full requests and idle workers.
TEST(CASGCRedeleteConcurrency, SmallWaveIsSplitEvenlyAcrossTheWorkers)
{
    constexpr size_t workers = 48;
    constexpr size_t size = 64;
    ChunkSizeFixture fixture(workers, /*chunk_keys=*/size);
    uint64_t next_blob = 1;

    const BlobSet hundred = publishNext(fixture, "x1", next_blob, 100);
    const BlobSet fifteen_hundred = publishNext(fixture, "x2", next_blob, 1500);
    const BlobSet sixteen_thousand = publishNext(fixture, "x3", next_blob, 16000);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());

    /// Each wave starts at half the size, 32 keys, which still exceeds the even share of the first two.
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(size);
    EXPECT_EQ(histogram(fixture.reclaim(hundred)), (std::map<size_t, size_t>{{2, 44}, {3, 4}}));
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(size);
    EXPECT_EQ(histogram(fixture.reclaim(fifteen_hundred)), (std::map<size_t, size_t>{{31, 36}, {32, 12}}));
    /// More keys than one pass: two probes can regain the size before the keys run out, depending on how the workers are
    /// scheduled. The last keys go out as at most one request per worker.
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(size);
    const auto sizes = fixture.reclaim(sixteen_thousand);
    EXPECT_EQ(std::accumulate(sizes.begin(), sizes.end(), size_t{0}), 16000u);
    const size_t end_size = fixture.gc->conditionalDeleteKeysPerChunk();
    EXPECT_TRUE(end_size == size || end_size == size / 2) << end_size;
    std::vector<size_t> split;
    for (const size_t keys : sizes)
        if (keys != size && keys != size / 2)
            split.push_back(keys);
    EXPECT_LE(split.size(), workers);
    if (!split.empty())
    {
        EXPECT_LE(std::ranges::max(split) - std::ranges::min(split), 1u);
        EXPECT_LT(std::ranges::max(split), size);
    }
}

/// 96 keys over 48 workers go out as requests of two keys. Every request of two times out and every request of one is
/// quick: the first timeout lowers the size to one key, so the next wave sends one-key requests from the start.
TEST(CASGCRedeleteConcurrency, TimeoutsOfEvenlySplitRequestsLowerTheSizeForTheNextWave)
{
    constexpr size_t workers = 48;
    ChunkSizeFixture fixture(workers);
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(16);
    uint64_t next_blob = 1;
    const BlobSet first = publishNext(fixture, "o1", next_blob, 2 * workers);
    const BlobSet second = publishNext(fixture, "o2", next_blob, 2 * workers);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    fixture.backend->on_request = [](size_t keys)
    {
        if (keys == 2)
            throw Poco::TimeoutException("lost conditional delete response");
    };

    const auto first_sizes = fixture.reclaim(first);
    EXPECT_EQ(histogram(first_sizes).rbegin()->first, 2u);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 1u);
    EXPECT_EQ(fixture.reclaim(second), std::vector<size_t>(2 * workers, 1));
}

/// A wave of 1500 keys over 48 workers that starts at half of 64 goes out as requests of 31 and 32 keys. Requests of 32
/// time out: the first timeout lowers the size and the ceiling to 16, and the next wave sends nothing larger.
TEST(CASGCRedeleteConcurrency, TimeoutsOfRequestsShorterThanTheSizeLowerItForTheNextWave)
{
    constexpr size_t workers = 48;
    ChunkSizeFixture fixture(workers, /*chunk_keys=*/64);
    uint64_t next_blob = 1;
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(64);
    const BlobSet first = publishNext(fixture, "o3", next_blob, 1500);
    const BlobSet second = publishNext(fixture, "o4", next_blob, 1500);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    fixture.backend->on_request = [](size_t keys)
    {
        if (keys == 32)
            throw Poco::TimeoutException("lost conditional delete response");
    };

    const auto first_sizes = fixture.reclaim(first);
    EXPECT_TRUE(std::ranges::find(first_sizes, 32u) != first_sizes.end());
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 16u);
    EXPECT_LE(histogram(fixture.reclaim(second)).rbegin()->first, 16u);
}

/// A probe of twice the size goes out only when the even share of a worker is larger than the current size.
TEST(CASGCRedeleteConcurrency, NoProbeWhileTheEvenShareFitsTheCurrentSize)
{
    constexpr size_t workers = 48;
    constexpr size_t keys = 16;
    ChunkSizeFixture fixture(workers);
    /// The wave starts at half the seeded size.
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(2 * keys);
    uint64_t next_blob = 1;
    const BlobSet set = publishNext(fixture, "y1", next_blob, workers * keys);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());

    EXPECT_EQ(fixture.reclaim(set), std::vector<size_t>(workers, keys));
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), keys);
}

/// A probe that times out says the current size is what works: no request of the probed size goes out again while the
/// ceiling holds. A timeout is not a throttle answer.
TEST(CASGCRedeleteConcurrency, TimeoutOfAProbeSetsTheCeilingToTheCurrentSize)
{
    ChunkSizeFixture fixture(/*concurrency=*/1);
    uint64_t next_blob = 1;
    /// The first wave starts at 64.
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(128);
    const BlobSet set = publishNext(fixture, "z1", next_blob, 1000);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    fixture.backend->on_request = [](size_t keys)
    {
        if (keys == 128)
            throw Poco::TimeoutException("lost conditional delete response");
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));

    EXPECT_EQ(fixture.reclaim(set), repeated({{8, 64}, {1, 128}, {7, 64}, {1, 40}}));
    EXPECT_EQ(rows->total("delete_blob_throttle_answers"), 0u);
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), 128u);
    EXPECT_EQ(rows->last("delete_blob_keys_ceiling"), 64u);
    EXPECT_EQ(rows->total("deleted"), 1000u);
}

/// The wall time of the blob delete wave, on the clock the requests are timed with. With one worker it is the sum of the
/// time each request took. A single-key mount reports it too, and a round without blob deletes reports zero.
TEST(CASGCRedeleteConcurrency, BlobWaveTimeIsTheWallTimeOfItsRequests)
{
    for (const uint64_t chunk_keys : {kBulkDeleteMaxKeys, uint64_t{1}})
    {
        SCOPED_TRACE(chunk_keys);
        ChunkSizeFixture fixture(/*concurrency=*/1, chunk_keys);
        fixture.gc->setConditionalDeleteKeysPerChunkForTest(16);
        uint64_t next_blob = 1;
        const BlobSet set = publishNext(fixture, "v1", next_blob, 40);
        ASSERT_NO_FATAL_FAILURE(fixture.settle());
        constexpr uint64_t request_ms = 7;
        fixture.backend->request_us = [&](size_t) { return request_ms * 1000; };
        auto rows = std::make_shared<PendingDeletesRows>();
        fixture.gc->setPhaseSink(recordPendingDeletes(rows));

        const auto sizes = fixture.reclaim(set);
        EXPECT_EQ(sizes.size(), chunk_keys == 1 ? 40u : 5u);
        EXPECT_EQ(rows->total("delete_blob_wave_microseconds"), sizes.size() * request_ms * 1000);

        fixture.store->renewWatermarkOnce();
        runRegularRoundReclaiming(*fixture.gc);
        EXPECT_TRUE(rows->lastRowHas("delete_blob_wave_microseconds"));
        EXPECT_EQ(rows->last("delete_blob_wave_microseconds"), 0u);
    }
}

/// With two shards the phase row reports the wave time of both.
TEST(CASGCRedeleteConcurrency, BlobWaveTimeSumsTheShards)
{
    ChunkSizeFixture fixture(/*concurrency=*/1, kBulkDeleteMaxKeys, /*attempt_timeout_ms=*/0, /*gc_shards=*/2);
    uint64_t next_blob = 1;
    const BlobSet set = publishNext(fixture, "v2", next_blob, 40);
    std::set<uint64_t> shards;
    for (uint64_t b = set.first; b < set.first + set.count; ++b)
        shards.insert(blobShard(BlobRef{BlobHashAlgo::CityHash128, BlobDigest::fromU128(numberedBlobHash(b))}, 2));
    ASSERT_EQ(shards.size(), 2u) << "both shards have keys to delete";
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    constexpr uint64_t request_ms = 7;
    fixture.backend->request_us = [&](size_t) { return request_ms * 1000; };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));

    const auto sizes = fixture.reclaim(set);
    ASSERT_GE(sizes.size(), 2u);
    EXPECT_EQ(rows->total("delete_blob_wave_microseconds"), sizes.size() * request_ms * 1000);
}

/// A store whose batch costs more per key than a single delete: the wave ends at one key per request, every key
/// deleted, and the only larger requests are the probes.
TEST(CASGCRedeleteConcurrency, PerKeyCostOfABatchAboveTheSingleCostEndsTheWaveAtOneKey)
{
    ChunkSizeFixture fixture(/*concurrency=*/1);
    uint64_t next_blob = 1;
    const BlobSet set = publishNext(fixture, "f1", next_blob, 2000);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    fixture.backend->request_us = [](size_t keys) { return (keys == 1 ? 10 : 12 * keys) * 1000; };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));

    const auto sizes = fixture.reclaim(set);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 1u);
    EXPECT_EQ(histogram(sizes).rbegin()->first, 2u) << "only the probes carry two keys";
    EXPECT_LE(static_cast<size_t>(std::ranges::count(sizes, 2u)), 2000 / kBlobChunkCeilingHoldMin + 1);
    EXPECT_EQ(rows->total("deleted"), 2000u);
    EXPECT_EQ(rows->total("jobs_failed"), 0u);
}

/// A store whose request takes the same time whatever its keys: the wave ends above one key per request.
TEST(CASGCRedeleteConcurrency, FlatRequestCostEndsTheWaveAboveOneKey)
{
    ChunkSizeFixture fixture(/*concurrency=*/1);
    uint64_t next_blob = 1;
    const BlobSet set = publishNext(fixture, "f2", next_blob, 2000);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    fixture.backend->request_us = [](size_t) { return 10'000; };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));

    fixture.reclaim(set);
    EXPECT_GT(fixture.gc->conditionalDeleteKeysPerChunk(), 1u);
    EXPECT_EQ(rows->total("deleted"), 2000u);
    EXPECT_EQ(rows->total("jobs_failed"), 0u);
}

/// Requests answered in zero time, or under a millisecond with a batch that costs more per key than a single delete:
/// the wave ends at one key per request, and the only larger requests are the probes.
TEST(CASGCRedeleteConcurrency, ZeroOrSubMillisecondAnswersDoNotGrowTheSize)
{
    struct Case
    {
        const char * name;
        std::function<uint64_t(size_t)> request_us;
    };
    const Case cases[] = {
        {"zero", [](size_t) { return uint64_t{0}; }},
        {"100 us alone, 400 us per key in a batch", [](size_t keys) { return keys == 1 ? uint64_t{100} : 400 * keys; }},
    };
    for (const Case & c : cases)
    {
        SCOPED_TRACE(c.name);
        ChunkSizeFixture fixture(/*concurrency=*/1);
        uint64_t next_blob = 1;
        const BlobSet set = publishNext(fixture, "f3", next_blob, 2000);
        ASSERT_NO_FATAL_FAILURE(fixture.settle());
        fixture.backend->request_us = c.request_us;

        const auto sizes = fixture.reclaim(set);
        EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 1u);
        EXPECT_EQ(histogram(sizes).rbegin()->first, 2u) << "only the probes carry two keys";
    }
}

/// A learned size that stopped paying comes down one step per wave, also when every wave fits one pass of the workers.
TEST(CASGCRedeleteConcurrency, SmallWavesLowerALearnedSizeOneStepEach)
{
    constexpr size_t workers = 48;
    ChunkSizeFixture fixture(workers);
    uint64_t next_blob = 1;
    std::vector<BlobSet> waves;
    for (size_t i = 0; i < 4; ++i)
        waves.push_back(publishNext(fixture, fmt::format("w{}", i), next_blob, 2 * workers));
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(8);
    /// A batch costs more per key than a single delete, so no probe pays.
    fixture.backend->request_us = [](size_t keys) { return keys == 1 ? uint64_t{10'000} : 12'000 * keys; };

    std::vector<size_t> sizes;
    for (const BlobSet & wave : waves)
    {
        fixture.reclaim(wave);
        sizes.push_back(fixture.gc->conditionalDeleteKeysPerChunk());
    }
    EXPECT_EQ(sizes, (std::vector<size_t>{4, 2, 1, 1}));
}

/// A refusal that every request gets, such as a bucket policy that denies deletes, does not stop the wave and logs one
/// warning that names the first failed request and counts the others.
TEST(CASGCRedeleteConcurrency, RefusalOfEveryRequestLogsOneWarningWithACount)
{
    ChunkSizeFixture fixture(/*concurrency=*/1, /*chunk_keys=*/2);
    uint64_t next_blob = 1;
    const BlobSet set = publishNext(fixture, "n1", next_blob, 6);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    fixture.backend->on_request = [](size_t) { throw std::runtime_error("deletes are denied"); };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));
    ScopedLogCapture capture("CasGc", "warning");

    EXPECT_TRUE(fixture.failingRound(set));
    EXPECT_EQ(fixture.backend->takeSizes(), (std::vector<size_t>(6, 1)));
    EXPECT_EQ(rows->total("delete_chunk_jobs_failed"), 6u);
    EXPECT_EQ(rows->total("jobs_failed"), 6u);
    EXPECT_EQ(capture.count("CAS gc: delete chunk job failed"), 1u) << capture.captured();
    EXPECT_EQ(capture.count("row 0, 1 keys"), 1u);
    EXPECT_EQ(capture.count("deletes are denied"), 1u);
    EXPECT_EQ(capture.count("; 5 more requests failed for good with 5 keys"), 1u);
}

/// The first ceiling is a lowering, so only the warning names it, with the bad answer that set it. The debug line about
/// growing again comes when the hold ends.
TEST(CASGCRedeleteConcurrency, CeilingLogLinesNameTheFirstBadAnswerAndTheEndOfTheHold)
{
    ChunkSizeFixture fixture(/*concurrency=*/1, /*chunk_keys=*/8);
    /// The wave starts at 4.
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(8);
    uint64_t next_blob = 1;
    const BlobSet set = publishNext(fixture, "m1", next_blob, 600);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    std::atomic<bool> failed{false};
    fixture.backend->on_request = [&](size_t)
    {
        if (!failed.exchange(true))
            throw Poco::TimeoutException("lost conditional delete response");
    };
    ScopedLogCapture capture("CasGc", "debug");

    EXPECT_EQ(fixture.reclaim(set), repeated({{1, 4}, {kBlobChunkCeilingHoldMin + kBlobChunkQuickRun, 2}, {18, 4}}));
    EXPECT_EQ(capture.count("may grow up to"), 1u) << capture.captured();
    EXPECT_EQ(capture.count("CAS gc: blob delete requests may grow up to 4 keys again"), 1u);
    EXPECT_EQ(capture.count("CAS gc: 1 slow or failed blob delete requests lowered the request ceiling"), 1u);
    EXPECT_EQ(capture.count("the first: a request of 4 keys failed: "), 1u);
    EXPECT_EQ(capture.count("; the ceiling is 2 keys and doubles after 256 quick requests"), 1u);
}

/// A failed request puts its keys back while the other workers take their next requests. Which takes of the pass come
/// after the requeue depends on scheduling; for every order each key is deleted, the keys of the failed request are
/// sent once more, and no other key is sent twice.
TEST(CASGCRedeleteConcurrency, RequeuedKeysAreSentOnceMoreAndNoOtherKeyTwice)
{
    constexpr size_t workers = 4;
    ChunkSizeFixture fixture(workers);
    /// Multi-key requests, which are sent once: the wave starts at 16.
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(32);
    uint64_t next_blob = 1;
    const BlobSet set = publishNext(fixture, "p1", next_blob, 1000);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    std::mutex mutex;
    size_t replies = 0;
    std::set<String> failed_keys;
    fixture.backend->reply = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess & access)
    {
        {
            std::lock_guard lock(mutex);
            if (replies++ == workers + 1)
            {
                for (const auto & removal : removals)
                    failed_keys.insert(removal.key);
                throw Poco::TimeoutException("lost conditional delete response");
            }
        }
        return fixture.backend->InMemoryBackend::removeManyIfTokensMatch(removals, access);
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));
    fixture.backend->takeRequests();

    const auto sizes = fixture.reclaim(set);
    ASSERT_GT(failed_keys.size(), 1u);
    std::map<String, size_t> sends;
    for (const auto & request : fixture.backend->takeRequests())
        for (const String & key : request)
            ++sends[key];
    EXPECT_EQ(sends.size(), 1000u);
    for (const auto & [key, count] : sends)
        EXPECT_EQ(count, failed_keys.contains(key) ? 2u : 1u) << key;
    EXPECT_EQ(std::accumulate(sizes.begin(), sizes.end(), size_t{0}), 1000 + failed_keys.size());
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), failed_keys.size());
    EXPECT_EQ(rows->total("deleted"), 1000u);
    EXPECT_EQ(rows->total("jobs_failed"), 0u);
}

/// 40 keys over 4 workers go out as 4 requests of 10. One of them times out after all 4 were taken: its 10 keys are split
/// evenly over the next pass, at most 5 per request, and no other key is sent again.
TEST(CASGCRedeleteConcurrency, RequeuedKeysAreSplitEvenlyOverTheNextPass)
{
    constexpr size_t workers = 4;
    ChunkSizeFixture fixture(workers);
    /// The wave starts at 16.
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(32);
    uint64_t next_blob = 1;
    const BlobSet set = publishNext(fixture, "p2", next_blob, 40);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    std::mutex mutex;
    std::condition_variable arrived_changed;
    size_t arrived = 0;
    std::set<String> failed_keys;
    fixture.backend->reply = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess & access)
    {
        {
            std::unique_lock lock(mutex);
            const size_t index = arrived++;
            arrived_changed.notify_all();
            if (index < workers)
            {
                if (!arrived_changed.wait_for(lock, std::chrono::seconds(30), [&] { return arrived >= workers; }))
                    ADD_FAILURE() << arrived << " of " << workers << " requests were ever in flight together";
                if (index == 0)
                {
                    for (const auto & removal : removals)
                        failed_keys.insert(removal.key);
                    throw Poco::TimeoutException("lost conditional delete response");
                }
            }
        }
        return fixture.backend->InMemoryBackend::removeManyIfTokensMatch(removals, access);
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));
    fixture.backend->takeRequests();

    auto sizes = fixture.reclaim(set);
    ASSERT_EQ(sizes.size(), 8u);
    std::ranges::sort(sizes.begin() + workers, sizes.end());
    EXPECT_EQ(sizes, (std::vector<size_t>{10, 10, 10, 10, 2, 2, 3, 3}));
    ASSERT_EQ(failed_keys.size(), 10u);
    std::map<String, size_t> sends;
    for (const auto & request : fixture.backend->takeRequests())
        for (const String & key : request)
            ++sends[key];
    EXPECT_EQ(sends.size(), 40u);
    for (const auto & [key, count] : sends)
        EXPECT_EQ(count, failed_keys.contains(key) ? 2u : 1u) << key;
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), 10u);
    EXPECT_EQ(rows->total("deleted"), 40u);
    EXPECT_EQ(rows->total("jobs_failed"), 0u);
}

/// A reply that reports a delete marker for one key and removes the other: the round fails with the marker, and the
/// removed key is recorded as deleted, with its event, whichever key the reply names first.
TEST(CASGCRedeleteConcurrency, DeleteMarkerKeepsTheOtherAnswersOfItsReply)
{
    for (const bool marker_first : {true, false})
    {
        SCOPED_TRACE(marker_first);
        auto events = std::make_shared<BlobDeleteEvents>();
        auto backend = std::make_shared<ChunkSizeRecordingBackend>();
        backend->pinConditionalBatchDeleteSupport(true);
        auto store = openPoolWithIoConcurrency(backend, 1, 1, 0, events->sink(), std::nullopt, 4);
        Gc gc(store, kGc);
        /// Requests of two keys: the six-key wave over one worker starts at half of four.
        gc.setConditionalDeleteKeysPerChunkForTest(4);
        ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));
        ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));
        backend->takeSizes();
        String removed_key;
        backend->reply = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess & access)
        {
            std::vector<Backend::RawBatchRemoveResult> answer;
            for (size_t i = 0; i < removals.size(); ++i)
            {
                if ((i == 0) == marker_first)
                {
                    answer.push_back(Backend::RawRemoval::DeleteMarker);
                    continue;
                }
                removed_key = removals[i].key;
                answer.push_back(backend->remove(removals[i].key, removals[i].expected_token, access));
            }
            return answer;
        };

        RoundReport progress;
        DB::Cas::tests::expectThrowsCode(DB::ErrorCodes::CAS_DELETE_MARKER, [&]
        {
            gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress);
        });
        EXPECT_EQ(backend->takeSizes(), (std::vector<size_t>{2})) << "the marker stops the wave";
        EXPECT_EQ(progress.bodies_deleted, 1u);
        EXPECT_EQ(events->take(), std::make_pair(std::map<String, String>{{removed_key, "deleted"}}, size_t{1}));
    }
}

/// Recording the answer that came with a delete marker fails: the round still fails with the marker.
TEST(CASGCRedeleteConcurrency, FailureToRecordAnAnswerDoesNotHideADeleteMarker)
{
    auto backend = std::make_shared<ChunkSizeRecordingBackend>();
    backend->pinConditionalBatchDeleteSupport(true);
    auto armed = std::make_shared<std::atomic<bool>>(false);
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
    config.gc_io_concurrency = 1;
    config.gc_shards = 1;
    config.gc_bulk_delete_chunk_keys = 4;
    config.skip_access_check = true;
    config.gc_redelete_apply_hook_for_test = [armed](const BlobRef &)
    {
        if (armed->load())
            throw std::runtime_error("injected failure to record an answer");
    };
    auto store = Pool::open(backend, std::move(config));
    Gc gc(store, kGc);
    /// Requests of two keys: the six-key wave over one worker starts at half of four.
    gc.setConditionalDeleteKeysPerChunkForTest(4);
    ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));
    backend->reply = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess & access)
    {
        std::vector<Backend::RawBatchRemoveResult> answer{Backend::RawRemoval::DeleteMarker};
        for (size_t i = 1; i < removals.size(); ++i)
            answer.push_back(backend->remove(removals[i].key, removals[i].expected_token, access));
        return answer;
    };
    armed->store(true);

    DB::Cas::tests::expectThrowsCode(DB::ErrorCodes::CAS_DELETE_MARKER, [&]
    {
        gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative);
    });
    armed->store(false);
}

/// A delete marker stops the wave while a one-key request is in flight: that request's answer is recorded, and when it
/// fails, it is not sent again although one-key requests retry.
TEST(CASGCRedeleteConcurrency, OneKeyRequestIsNotResentAfterADeleteMarkerStopsTheWave)
{
    for (const bool fails_after_stop : {true, false})
    {
        SCOPED_TRACE(fails_after_stop);
        std::mutex mutex;
        std::condition_variable changed;
        size_t arrivals = 0;
        bool wave_stopped = false;
        auto backend = std::make_shared<ChunkSizeRecordingBackend>();
        backend->pinConditionalBatchDeleteSupport(true);
        PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
        config.gc_io_concurrency = 2;
        config.gc_shards = 1;
        /// One key per request, so every request retries under the standard policy.
        config.gc_bulk_delete_chunk_keys = 1;
        config.skip_access_check = true;
        config.gc_blob_wave_stopped_hook_for_test = [&]
        {
            std::lock_guard lock(mutex);
            wave_stopped = true;
            changed.notify_all();
        };
        auto store = Pool::open(backend, std::move(config));
        Gc gc(store, kGc);
        ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));
        ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));
        backend->takeRequests();
        /// The first request answers with a marker once the second is in flight; the second ends after the stop.
        backend->reply = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess & access)
            -> std::vector<Backend::RawBatchRemoveResult>
        {
            std::unique_lock lock(mutex);
            const size_t arrival = arrivals++;
            changed.notify_all();
            if (arrival == 0)
            {
                if (!changed.wait_for(lock, std::chrono::seconds(30), [&] { return arrivals >= 2; }))
                    ADD_FAILURE() << "the second request was never sent";
                return {Backend::RawRemoval::DeleteMarker};
            }
            if (arrival == 1)
            {
                if (!changed.wait_for(lock, std::chrono::seconds(30), [&] { return wave_stopped; }))
                    ADD_FAILURE() << "the delete marker did not stop the wave";
                if (fails_after_stop)
                    throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "injected failure of a one-key request");
            }
            lock.unlock();
            return backend->InMemoryBackend::removeManyIfTokensMatch(removals, access);
        };

        RoundReport progress;
        DB::Cas::tests::expectThrowsCode(DB::ErrorCodes::CAS_DELETE_MARKER, [&]
        {
            gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress);
        });
        const auto requests = backend->takeRequests();
        ASSERT_EQ(requests.size(), 2u) << "no request is sent after the marker stopped the wave";
        EXPECT_NE(requests[0], requests[1]);
        EXPECT_EQ(progress.bodies_deleted, fails_after_stop ? 0u : 1u);
    }
}

namespace
{

/// Two one-key requests are in flight. The one for the greater or the lesser key fails with `LOGICAL_ERROR` and stops
/// the wave; the other fails transiently after the stop, so its retry is refused. Returns the code the round fails with
/// and the number of requests sent.
std::pair<int, size_t> runWaveStoppedByLogicalError(const bool logical_error_on_greater_key)
{
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<String> arrived_keys;
    bool wave_stopped = false;
    auto backend = std::make_shared<ChunkSizeRecordingBackend>();
    backend->pinConditionalBatchDeleteSupport(true);
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
    config.gc_io_concurrency = 2;
    config.gc_shards = 1;
    config.gc_bulk_delete_chunk_keys = 1;
    config.skip_access_check = true;
    config.gc_blob_wave_stopped_hook_for_test = [&]
    {
        std::lock_guard lock(mutex);
        wave_stopped = true;
        changed.notify_all();
    };
    auto store = Pool::open(backend, std::move(config));
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);
    driveUntilAllGraduated(*backend, gc, store, kFaultedBlob);
    backend->takeRequests();
    backend->reply = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess &)
        -> std::vector<Backend::RawBatchRemoveResult>
    {
        std::unique_lock lock(mutex);
        const String key = removals.front().key;
        arrived_keys.push_back(key);
        changed.notify_all();
        if (!changed.wait_for(lock, std::chrono::seconds(30), [&] { return arrived_keys.size() >= 2; }))
            ADD_FAILURE() << "the second request was never sent";
        const String & other = arrived_keys[0] == key ? arrived_keys[1] : arrived_keys[0];
        if ((key > other) == logical_error_on_greater_key)
            throw DB::Exception(DB::ErrorCodes::LOGICAL_ERROR, "injected internal failure of a one-key request");
        if (!changed.wait_for(lock, std::chrono::seconds(30), [&] { return wave_stopped; }))
            ADD_FAILURE() << "the internal failure did not stop the wave";
        throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "injected failure of a one-key request");
    };

    int code = 0;
    try
    {
        gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative);
        ADD_FAILURE() << "the round did not fail";
    }
    catch (const DB::Exception & e)
    {
        code = e.code();
    }
    backend->reply = {};
    return {code, backend->takeRequests().size()};
}

}

#ifndef DEBUG_OR_SANITIZER_BUILD
/// The retry refused after the stop does not hide the `LOGICAL_ERROR` that stopped the wave. One of the two variants puts
/// that error on the later fold row.
TEST(CASGCRedeleteConcurrency, RefusedRetryAfterTheStopDoesNotHideTheLogicalError)
{
    for (const bool logical_error_on_greater_key : {true, false})
    {
        SCOPED_TRACE(logical_error_on_greater_key);
        const auto [code, requests] = runWaveStoppedByLogicalError(logical_error_on_greater_key);
        EXPECT_EQ(code, DB::ErrorCodes::LOGICAL_ERROR);
        EXPECT_EQ(requests, 2u) << "no request is sent after the stop";
    }
}
#else
TEST(CASGCRedeleteConcurrencyDeathTest, LogicalErrorOfAOneKeyRequestAborts)
{
    CAS_EXPECT_DEATH({ (void)runWaveStoppedByLogicalError(true); }, "");
}
#endif

#if USE_AWS_S3
namespace
{

std::exception_ptr slowDown()
{
    return std::make_exception_ptr(DB::S3Exception(Aws::S3::S3Errors::SLOW_DOWN, "Please reduce your request rate."));
}

}

/// S3 refuses a request with `SlowDown` once too many keys are in flight on the prefix. A probe of 128 that gets one
/// sets a ceiling of 64: every key is still deleted, no request of 128 goes out again, and the ceiling outlives the
/// round. The refusal counts as a throttle answer.
TEST(CASGCRedeleteConcurrency, ThrottledProbeSetsACeilingThatOutlivesTheRound)
{
    ChunkSizeFixture fixture(/*concurrency=*/1);
    uint64_t next_blob = 1;
    /// The first wave starts at 64.
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(128);
    const BlobSet first = publishNext(fixture, "a1", next_blob, 1000);
    const BlobSet second = publishNext(fixture, "a2", next_blob, 300);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    fixture.backend->on_request = [](size_t keys)
    {
        if (keys == 128)
            std::rethrow_exception(slowDown());
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));

    /// The refused probe's keys go back at 64; quick requests of 64 earn no other probe while the ceiling holds.
    EXPECT_EQ(fixture.reclaim(first), repeated({{8, 64}, {1, 128}, {7, 64}, {1, 40}}));
    EXPECT_EQ(rows->total("delete_blob_throttle_answers"), 1u);
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), 128u);
    EXPECT_EQ(rows->total("deleted"), 1000u);
    EXPECT_EQ(rows->total("jobs_failed"), 0u);
    EXPECT_EQ(rows->last("delete_blob_keys_ceiling"), 64u);

    EXPECT_EQ(fixture.reclaim(second), repeated({{9, 32}, {1, 12}})) << "the next round starts one step lower";
    EXPECT_EQ(rows->last("delete_blob_keys_ceiling"), 64u) << "and keeps the ceiling";
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 32u);
}

/// A reply that answers every key but one, refused with `SlowDown`: the answered keys are settled, the refused one is
/// resent alone, and the size drops to the new ceiling of half the request.
TEST(CASGCRedeleteConcurrency, PerKeySlowDownSetsTheCeilingAndKeepsTheSettledKeys)
{
    ChunkSizeFixture fixture(/*concurrency=*/1);
    uint64_t next_blob = 1;
    /// The first wave starts at 64.
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(128);
    const BlobSet set = publishNext(fixture, "b1", next_blob, 200);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    constexpr size_t throttled = 7;
    std::atomic<bool> refused{false};
    fixture.backend->reply = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess & access)
    {
        std::vector<Backend::RawBatchRemoveResult> answer;
        for (size_t i = 0; i < removals.size(); ++i)
        {
            if (i == throttled && !refused.exchange(true))
                answer.push_back(std::unexpected(slowDown()));
            else
                answer.push_back(fixture.backend->remove(removals[i].key, removals[i].expected_token, access));
        }
        return answer;
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));
    fixture.backend->takeRequests();

    EXPECT_EQ(fixture.reclaim(set), repeated({{1, 64}, {1, 1}, {4, 32}, {1, 8}}));
    const auto requests = fixture.backend->takeRequests();
    ASSERT_GE(requests.size(), 2u);
    EXPECT_EQ(requests[1], (std::vector<String>{requests[0][throttled]})) << "the store never sees the answered keys again";
    EXPECT_EQ(rows->total("delete_blob_throttle_answers"), 1u);
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), 1u);
    EXPECT_EQ(rows->total("deleted"), 200u);
    EXPECT_EQ(rows->total("absent"), 0u);
    EXPECT_EQ(rows->last("delete_blob_keys_ceiling"), 32u);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 32u);
}
#endif
