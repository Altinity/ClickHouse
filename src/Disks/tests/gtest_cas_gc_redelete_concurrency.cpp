#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <queue>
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
#include <Poco/AutoPtr.h>
#include <Poco/ConsoleChannel.h>
#include <Poco/Logger.h>
#include <base/defines.h>
#include <base/scope_guard.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasGcOutcomesFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasTextFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasBlobInDegree.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcDeleteTestHooks.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcShardBlobDeleteWave.h>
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
extern const Event CASBlobsDeleted;
}

namespace DB::ErrorCodes
{
extern const int ABORTED;
extern const int CANNOT_SCHEDULE_TASK;
extern const int CAS_DELETE_MARKER;
extern const int CORRUPTED_DATA;
extern const int LIMIT_EXCEEDED;
extern const int LOGICAL_ERROR;
extern const int MEMORY_LIMIT_EXCEEDED;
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

/// Blob delete requests take no time on this clock, so a request the test holds, or one a descheduled worker sends late,
/// is never a slow answer that lowers the request size.
void untimeBlobDeletes(Gc & gc)
{
    gc.setDeleteClockForTest([] { return uint64_t{0}; });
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
    untimeBlobDeletes(gc);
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

/// The blob delete answers of the rounds that follow, from the store's `BlobDelete` rows.
struct DeleteAnswers
{
    std::mutex mutex;
    UInt64 deleted_count = 0;
    UInt64 absent_count = 0;

    UInt64 deleted()
    {
        std::lock_guard lock(mutex);
        return deleted_count;
    }

    UInt64 absent()
    {
        std::lock_guard lock(mutex);
        return absent_count;
    }
};

std::shared_ptr<DeleteAnswers> countDeleteAnswers(Pool & store)
{
    auto answers = std::make_shared<DeleteAnswers>();
    store.setEventSink([answers](const CasEvent & event)
    {
        if (event.event_type != CasLogEventType::BlobDelete || event.status != CasEventStatus::Ok)
            return;
        std::lock_guard lock(answers->mutex);
        if (event.reason == CasReasonCode::ObjectAbsent)
            ++answers->absent_count;
        else
            ++answers->deleted_count;
    });
    return answers;
}

GcPhaseSink recordPendingDeletes(std::shared_ptr<PendingDeletesRows> rows, GcPhaseSink next_sink = {})
{
    return [captured_rows = std::move(rows), captured_next_sink = std::move(next_sink)](const GcPhaseRecord & rec)
    {
        if (rec.phase == gcPhaseName(GcPhase::DeleteScheduledBlobs))
            captured_rows->rows.push_back(rec.metrics);
        if (captured_next_sink)
            captured_next_sink(rec);
    };
}

std::vector<Gc::PreviewEntry> previewPendingDeletes(Gc & gc)
{
    std::vector<Gc::PreviewEntry> result;
    for (Gc::PreviewEntry entry : gc.previewDeletes().deletes)
        if (entry.state == Gc::PreviewBlobState::Pending)
            result.push_back(std::move(entry));
    return result;
}

}

namespace
{

void driveUntilAllGraduated(Backend & backend, Gc & gc, const PoolPtr & store, uint64_t marked_blob, uint64_t blob_count = kBlobs);
void expectBodiesPresentOnlyFor(Backend & backend, const Pool & store, const std::set<uint64_t> & present);
uint64_t failedCounter();

/// Own every borrowed object for the whole test. Only the dependency bundle expires at construction.
struct DirectBlobDeleteFixture
{
    explicit DirectBlobDeleteFixture(size_t blob_count)
    {
        backend.pinConditionalBatchDeleteSupport(true);
        backend.setAttemptTimeoutMs(1000);
        OperationForTest op(backend);
        constexpr uint64_t header_size = 256;
        entries.reserve(blob_count);
        for (size_t i = 1; i <= blob_count; ++i)
        {
            writeBlobBody(backend, layout, numberedBlobHash(i), header_size);
            const BlobRef ref = blobRefOf(i);
            auto observed = classifyBlobBody((*op).head(layout.blobKey(ref), Retry::once()), header_size).meta;
            const auto & meta = observed.value();
            entries.push_back(BodyDelete{
                .entry = {.ref = ref, .token = PersistedEtag::capture(meta.etag), .size = meta.size, .delete_pending = true},
                .observed = std::move(observed)});
        }
    }

    ShardBlobDeleteWave makeWave(BlobDeleteStats & stats)
    {
        return ShardBlobDeleteWave(
            {.layout = layout, .round_number = 1, .shard = 0, .logger = logger, .mono_us_fn = mono_us_fn, .test_hooks = hooks},
            entries,
            stats);
    }

    DeleteCoordinator makeCoordinator(DeleteWave & wave, size_t limit, size_t workers)
    {
        return DeleteCoordinator(
            wave,
            {.key_count = entries.size(),
             .workers = workers,
             .max_keys_per_request = limit,
             .attempt_timeout_ms = backend.attemptTimeoutMs(),
             .spread_keys_over_workers = true},
            {.chunk_size = controller, .mutex = mutex},
            hooks);
    }

    RedeleteDiagnosticsBackend backend;
    Layout layout{"p"};
    LoggerPtr logger = getLogger("CasGc");
    std::function<uint64_t()> mono_us_fn = [] { return uint64_t{0}; };
    AdaptiveDeleteChunkSize controller{8};
    std::mutex mutex;
    DeleteTestHooks hooks;
    std::vector<BodyDelete> entries;
    size_t bodies_deleted = 0;
    uint64_t deleted = 0;
    uint64_t absent = 0;
    uint64_t replaced = 0;
    uint64_t wave_microseconds = 0;
    size_t keys_per_chunk = 0;
    uint64_t chunks = 0;
    uint64_t jobs_scheduled = 0;
    uint64_t chunk_jobs_failed = 0;
    ConditionalDeleteAttemptStats attempts;
    uint64_t scheduling_failures = 0;
    size_t failed_blob_entries = 0;

    BlobDeleteStats makeStats()
    {
        return {
            .bodies_deleted = bodies_deleted,
            .deleted = deleted,
            .absent = absent,
            .replaced = replaced,
            .wave_microseconds = wave_microseconds,
            .keys_per_chunk = keys_per_chunk,
            .chunks = chunks,
            .jobs_scheduled = jobs_scheduled,
            .chunk_jobs_failed = chunk_jobs_failed,
            .attempts = attempts,
            .scheduling_failures = scheduling_failures,
            .failed_blob_entries = failed_blob_entries};
    }
};

}

TEST(CASGCDeleteCoordinator, SingleDeleteWithoutGc)
{
    for (const size_t limit : {size_t{1}, kBulkDeleteMaxKeys})
    {
        SCOPED_TRACE(limit);
        DirectBlobDeleteFixture fixture(1);
        OperationForTest op(fixture.backend);
        const auto & entry = fixture.entries.front().entry;
        const String key = fixture.layout.blobKey(entry.ref);
        size_t requests = 0;
        fixture.backend.delete_chunk_hook = [&](const auto & removals, TransportAccess &)
        {
            ++requests;
            ASSERT_EQ(removals.size(), 1u);
            EXPECT_EQ(removals.front().key, key);
            EXPECT_EQ(removals.front().expected_token, entry.token.value);
        };

        auto stats = fixture.makeStats();
        ShardBlobDeleteWave wave = fixture.makeWave(stats);
        DeleteCoordinator coordinator = fixture.makeCoordinator(wave, limit, 1);
        ASSERT_EQ(coordinator.workerCount(), 1u);
        coordinator.runWorkerLoop(*op);
        EXPECT_EQ(requests, 1u);
        EXPECT_FALSE((*op).head(key, Retry::once()));
        EXPECT_EQ(fixture.bodies_deleted, 1u);
        EXPECT_EQ(fixture.deleted, 1u);
        EXPECT_EQ(fixture.absent, 0u);
        EXPECT_EQ(fixture.replaced, 0u);

        auto wave_result = std::move(coordinator).takeResult();
        EXPECT_EQ(wave_result.chunks_assigned, 1u);
        EXPECT_EQ(wave_result.failures.size(), 0u);
        EXPECT_EQ(wave_result.attempt_stats.keys_resent, 0u);
        const auto result = wave.buildResult(std::move(wave_result), {.ran_inline = true});
        EXPECT_FALSE(result.error);
        ASSERT_EQ(result.outcomes_by_blob_entry.size(), 1u);
        EXPECT_EQ(result.outcomes_by_blob_entry.front(), Removal::Removed);
        EXPECT_EQ(fixture.scheduling_failures, 0u);
        EXPECT_EQ(fixture.failed_blob_entries, 0u);
    }
}

TEST(CASGCDeleteCoordinator, FailedWaveGivesOutNoMoreKeys)
{
    DirectBlobDeleteFixture fixture(8);
    OperationForTest op(fixture.backend);
    size_t requests = 0;
    auto stats = fixture.makeStats();
    ShardBlobDeleteWave wave = fixture.makeWave(stats);
    DeleteCoordinator coordinator = fixture.makeCoordinator(wave, 2, 1);
    fixture.backend.delete_chunk_hook = [&](const auto &, TransportAccess &)
    {
        ++requests;
        coordinator.failWave(std::make_exception_ptr(
            DB::Exception(DB::ErrorCodes::CORRUPTED_DATA, "another worker failed")));
    };
    EXPECT_FALSE(coordinator.isStopped());
    coordinator.runWorkerLoop(*op);
    EXPECT_TRUE(coordinator.isStopped());
    EXPECT_EQ(requests, 1u);
    EXPECT_EQ(fixture.deleted, 2u);

    const DeleteWaveResult result = std::move(coordinator).takeResult();
    ASSERT_EQ(result.failures.size(), 1u);
    EXPECT_FALSE(result.failures.front().first_key_position);
    EXPECT_EQ(std::ranges::count(result.key_states, DeleteKeyState::Answered), 2);
    EXPECT_EQ(std::ranges::count(result.key_states, DeleteKeyState::Pending), 6);
}

#ifdef DEBUG_OR_SANITIZER_BUILD
TEST(CASGCDeleteCoordinatorDeathTest, RejectsEmptyEntries)
{
    DirectBlobDeleteFixture fixture(0);
    auto stats = fixture.makeStats();
    ShardBlobDeleteWave wave = fixture.makeWave(stats);
    CAS_EXPECT_DEATH((void)fixture.makeCoordinator(wave, 1, 1), "settings.key_count > 0");
}

TEST(CASGCDeleteCoordinatorDeathTest, RejectsZeroLimit)
{
    DirectBlobDeleteFixture fixture(1);
    auto stats = fixture.makeStats();
    ShardBlobDeleteWave wave = fixture.makeWave(stats);
    CAS_EXPECT_DEATH((void)fixture.makeCoordinator(wave, 0, 1),
        "settings.max_keys_per_request > 0 && settings.max_keys_per_request <= kBulkDeleteMaxKeys");
}

TEST(CASGCDeleteCoordinatorDeathTest, RejectsOversizedLimit)
{
    DirectBlobDeleteFixture fixture(1);
    auto stats = fixture.makeStats();
    ShardBlobDeleteWave wave = fixture.makeWave(stats);
    CAS_EXPECT_DEATH((void)fixture.makeCoordinator(wave, kBulkDeleteMaxKeys + 1, 1),
        "settings.max_keys_per_request > 0 && settings.max_keys_per_request <= kBulkDeleteMaxKeys");
}
#endif

TEST(CASGCDeleteCoordinator, ReusesControllerAfterUnwind)
{
    /// With eight workers and eight keys per regular request, 512 entries admit a 32-key trial.
    DirectBlobDeleteFixture fixture(512);
    OperationForTest op(fixture.backend);
    size_t assignments = 0;
    AdaptiveDeleteChunkSize::ChunkParams first_chunk;
    fixture.hooks.chunk_hook = [&](const AdaptiveDeleteChunkSize::ChunkParams & chunk, bool ended)
    {
        if (ended)
            return;
        if (assignments == 0)
            first_chunk = chunk;
        ++assignments;
    };
    size_t fault_hits = 0;
    fixture.backend.delete_chunk_hook = [&](const auto & removals, TransportAccess &)
    {
        ++fault_hits;
        EXPECT_EQ(removals.size(), 32u);
        throw DB::Exception(DB::ErrorCodes::CAS_DELETE_MARKER, "injected trial delete marker");
    };

    expectThrowsCodeWithMessage(DB::ErrorCodes::CAS_DELETE_MARKER, "injected trial delete marker", [&]
    {
        auto stats = fixture.makeStats();
        ShardBlobDeleteWave wave = fixture.makeWave(stats);
        DeleteCoordinator coordinator = fixture.makeCoordinator(wave, 32, kBlobTrialMinWorkers);
        ASSERT_EQ(coordinator.workerCount(), kBlobTrialMinWorkers);
        /// One inline loop exercises the first assignment without racing any pool workers.
        coordinator.runWorkerLoop(*op);
        EXPECT_EQ(assignments, 1u);
        EXPECT_EQ(first_chunk.kind, AdaptiveDeleteChunkSize::Kind::TrialLarger);
        EXPECT_EQ(first_chunk.keys, 32u);
        EXPECT_EQ(fault_hits, 1u);
        {
            std::lock_guard lock(fixture.mutex);
            EXPECT_TRUE(fixture.controller.trialRunning());
            EXPECT_EQ(fixture.controller.trialLargerSlotsForTest(), 0u);
        }
        auto wave_result = std::move(coordinator).takeResult();
        EXPECT_EQ(wave_result.chunks_assigned, 1u);
        EXPECT_EQ(wave_result.failures.size(), 1u);
        EXPECT_EQ(fixture.failed_blob_entries, 0u);
        const auto result = wave.buildResult(std::move(wave_result), {.ran_inline = true});
        EXPECT_EQ(fixture.failed_blob_entries, fixture.entries.size());
        EXPECT_EQ(fixture.deleted, 0u);
        result.rethrowIfFailed();
    });
    {
        std::lock_guard lock(fixture.mutex);
        EXPECT_FALSE(fixture.controller.trialRunning());
        EXPECT_EQ(fixture.controller.next(32), 8u);
    }

    /// The backend threw before removing any keys. Reuse eight of those unchanged observations.
    fixture.backend.delete_chunk_hook = {};
    const size_t failed_entries_before_next_wave = fixture.failed_blob_entries;
    fixture.entries.resize(8);
    assignments = 0;
    {
        auto stats = fixture.makeStats();
        ShardBlobDeleteWave wave = fixture.makeWave(stats);
        DeleteCoordinator coordinator = fixture.makeCoordinator(wave, 4, 1);
        coordinator.runWorkerLoop(*op);
        EXPECT_EQ(assignments, 2u);
        EXPECT_EQ(first_chunk.kind, AdaptiveDeleteChunkSize::Kind::Regular);
        EXPECT_EQ(first_chunk.keys, 4u);
        auto wave_result = std::move(coordinator).takeResult();
        EXPECT_EQ(wave_result.chunks_assigned, 2u);
        EXPECT_EQ(wave_result.failures.size(), 0u);
        const auto result = wave.buildResult(std::move(wave_result), {.ran_inline = true});
        EXPECT_FALSE(result.error);
        EXPECT_EQ(fixture.failed_blob_entries, failed_entries_before_next_wave);
        EXPECT_EQ(fixture.deleted, 8u);
        EXPECT_EQ(fixture.absent, 0u);
        EXPECT_EQ(fixture.replaced, 0u);
    }
    EXPECT_EQ(fault_hits, 1u);
}

TEST(CASGCRedeleteConcurrency, ParallelRedeleteReclaimsEveryBlob)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolWithIoConcurrency(backend, 4);
    Gc gc(store, kGc);
    untimeBlobDeletes(gc);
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
    EXPECT_EQ(rows->total(GcKey::blob_delete_jobs_scheduled), 3u) << "four workers: three on the pool and the round thread";
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 0u);
    EXPECT_EQ(rows->total("delete_chunks"), kBlobs);
}

TEST(CASGCRedeleteConcurrency, ConditionalDeleteBatchesAreRecorded)
{
    auto backend = std::make_shared<RedeleteDiagnosticsBackend>();
    backend->pinConditionalBatchDeleteSupport(true);
    auto store = openPoolWithIoConcurrency(backend, 3, 1, 0, {}, std::nullopt, 4);
    Gc gc(store, kGc);
    untimeBlobDeletes(gc);
    gc.setConditionalDeleteKeysPerChunkForTest(2);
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
    EXPECT_EQ(metrics.at(GcKey::blob_delete_jobs_scheduled), 2u) << "three chunks of two keys: two workers on the pool and the round thread";
    EXPECT_EQ(metrics.at(GcKey::blob_delete_errors), 0u);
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
        untimeBlobDeletes(gc);
        gc.setConditionalDeleteKeysPerChunkForTest(2);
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
        EXPECT_EQ(metrics.at(GcKey::blob_delete_errors), fail_row ? 1u : 0u);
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
    untimeBlobDeletes(gc);
    /// One pass of three workers.
    gc.setConditionalDeleteKeysPerChunkForTest(3);
    ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc, blob_count));

    auto rows = std::make_shared<PendingDeletesRows>();
    gc.setPhaseSink(recordPendingDeletes(rows));
    const auto answers = countDeleteAnswers(*store);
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
    EXPECT_EQ(answers->deleted(), blob_count);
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
        /// 0: the size a new `Gc` starts from.
        size_t start_keys;
        size_t expected_chunk_keys;
        std::vector<size_t> expected_requests;
    };
    const Limits cases[] = {
        {1, 1000, true, 0, 8, {kBlobs}},                   /// A new `Gc`: 8 keys per request.
        {1, 1000, true, 16, 16, {kBlobs}},                 /// One chunk, inline.
        {3, 1000, true, 16, 16, {2, 2, 2}},                /// Three workers split a wave below the size.
        {3, 4, true, 16, 4, {2, 2, 2}},                    /// The configured limit, three workers.
        {1, 4, true, 16, 4, {2, 4}},                       /// The configured limit, one worker.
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
        untimeBlobDeletes(gc);
        if (limits.start_keys)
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
    untimeBlobDeletes(gc);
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
    untimeBlobDeletes(gc);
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
    ASSERT_TRUE(rows->lastRowHas(GcKey::blob_delete_jobs_scheduled));
    EXPECT_EQ(rows->total(GcKey::blob_delete_jobs_scheduled), 0u) << "concurrency 1 must not use the pool";
    EXPECT_EQ(rows->total("delete_chunks"), kBlobs);
}

TEST(CASGCRedeleteConcurrency, WorkerRemoveFaultKeepsSiblingOutcomesAndPoolAlive)
{
    auto backend = std::make_shared<WorkerFaultBackend>();
    auto store = openPoolWithIoConcurrency(backend, 4);
    Gc gc(store, kGc);
    untimeBlobDeletes(gc);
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
        untimeBlobDeletes(gc);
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
        EXPECT_EQ(rows->rows.front().at(GcKey::blob_delete_errors), 1u);
        EXPECT_EQ(rows->rows.front().at("delete_blob_keys_ceiling"), 0u) << "a one-key failure sets no ceiling";
        EXPECT_EQ(capture.count("re-delete entries remained pending after a failure"), 0u);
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

void driveUntilAllGraduated(Backend & backend, Gc & gc, const PoolPtr & store, uint64_t marked_blob, uint64_t blob_count)
{
    bool graduated = false;
    for (int i = 0; i < 8 && !graduated; ++i)
    {
        const RoundReport rep = runRegularRoundReclaiming(gc);
        store->renewWatermarkOnce();
        ASSERT_EQ(rep.bodies_deleted, 0u) << "no delete may run before all blobs are pending";
        graduated = rep.intent_confirmed == blob_count;
    }
    ASSERT_TRUE(graduated) << "the " << blob_count << " blobs never became pending together";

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
    untimeBlobDeletes(gc);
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
    /// Three workers split the six keys into three requests of two.
    auto store = openPoolWithIoConcurrency(backend, 3, 1, 0, {}, std::nullopt, 4);
    Gc gc(store, kGc);
    untimeBlobDeletes(gc);
    gc.setConditionalDeleteKeysPerChunkForTest(2);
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
    untimeBlobDeletes(gc);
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
    untimeBlobDeletes(gc);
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
    ASSERT_TRUE(rows->lastRowHas(GcKey::blob_delete_errors)) << "the phase metrics must survive the round's exception";
    EXPECT_EQ(rows->total(GcKey::blob_delete_jobs_scheduled), 3u);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 2u);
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
    /// Three workers split the six keys into three requests of two.
    auto store = openPoolWithIoConcurrency(backend, 3, 1, 0, {}, std::nullopt, 4);
    Gc gc(store, kGc);
    untimeBlobDeletes(gc);
    gc.setConditionalDeleteKeysPerChunkForTest(2);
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
    EXPECT_EQ(metrics.at(GcKey::blob_delete_errors), 4u) << "rows of both failed chunks";
    EXPECT_EQ(metrics.at("delete_chunk_jobs_failed"), 2u);
    EXPECT_EQ(metrics.at("delete_chunk_job_schedule_failures"), 0u);
    EXPECT_EQ(metrics.at("delete_chunks"), 3u);
    EXPECT_EQ(metrics.at(GcKey::blob_delete_jobs_scheduled), 2u);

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
    /// Three workers split the six keys into three requests of two.
    auto store = openPoolWithIoConcurrency(backend, 3, 1, 0, {}, std::nullopt, 4);
    Gc gc(store, kGc);
    untimeBlobDeletes(gc);
    gc.setConditionalDeleteKeysPerChunkForTest(2);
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
        untimeBlobDeletes(gc);
        gc.setConditionalDeleteKeysPerChunkForTest(chunk_size);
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
            EXPECT_EQ(metrics.at(GcKey::blob_delete_errors), kBlobs);
            EXPECT_EQ(metrics.at("delete_chunks"), 0u);
        }
        else
        {
            /// The worker on the pool and the round thread send every chunk; the refusal still fails the round.
            EXPECT_NE(log.find("2 of 3 workers delete the shard"), String::npos);
            EXPECT_EQ(progress.bodies_deleted, kBlobs);
            EXPECT_EQ(progress.body_delete_failed, 0u);
            EXPECT_EQ(metrics.at(GcKey::blob_delete_errors), 0u);
            EXPECT_EQ(metrics.at("delete_chunks"), kBlobs / chunk_size);
        }
        EXPECT_EQ(metrics.at(GcKey::blob_delete_jobs_scheduled), refused_worker);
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
        EXPECT_EQ(next.body_delete_failed, 0u);
        ASSERT_EQ(rows->rows.size(), 2u);
        EXPECT_EQ(rows->rows.back().at(GcKey::delete_chunk_job_schedule_failures), 0u);
        EXPECT_EQ(rows->rows.back().at(GcKey::blob_delete_errors), 0u);
        EXPECT_TRUE(allBlobsAbsent(*backend, *store));
    }
}

TEST(CASGCRedeleteConcurrency, WorkerHeadFaultIsCountedAndRetriedNextRound)
{
    auto backend = std::make_shared<WorkerFaultBackend>();
    auto store = openPoolWithIoConcurrency(backend, 4);
    Gc gc(store, kGc);
    untimeBlobDeletes(gc);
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
    untimeBlobDeletes(gc);
    publishThenDrop(*backend, store, gc);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));

    SCOPE_EXIT({ CannotAllocateThreadFaultInjector::setFaultProbability(0); });
    auto injected = std::make_shared<std::atomic<bool>>(false);
    auto rows = std::make_shared<PendingDeletesRows>();
    gc.setPhaseSink(recordPendingDeletes(rows, [injected](const GcPhaseRecord & rec)
    {
        if (rec.phase == gcPhaseName(GcPhase::WriteFoldSeal))
        {
            CannotAllocateThreadFaultInjector::setFaultProbability(1.0);
            injected->store(true);
        }
        else if (rec.phase == gcPhaseName(GcPhase::DeleteScheduledBlobs))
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
    ASSERT_TRUE(rows->lastRowHas(GcKey::blob_delete_jobs_scheduled));
    EXPECT_EQ(rows->total(GcKey::blob_delete_jobs_scheduled), 0u);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), kBlobs);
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
    untimeBlobDeletes(gc);
    publishThenDrop(*backend, store, gc);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));

    SCOPE_EXIT({ DB::FailPointInjection::disableFailPoint(DB::FailPoints::thread_group_switcher_post_attach_failure); });
    std::atomic<bool> armed{false};
    gc.setPhaseSink([&](const GcPhaseRecord & rec)
    {
        /// Armed after the round's own attach and its read-ahead, so a re-delete worker's switch is the one that fails.
        if (rec.phase == gcPhaseName(GcPhase::WriteFoldSeal))
        {
            DB::FailPointInjection::enableFailPoint(DB::FailPoints::thread_group_switcher_post_attach_failure);
            armed = true;
        }
        else if (rec.phase == gcPhaseName(GcPhase::DeleteScheduledBlobs))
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
    untimeBlobDeletes(gc);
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
    EXPECT_EQ(rows->total(GcKey::blob_delete_jobs_scheduled), 1u);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 1u);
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
    untimeBlobDeletes(gc);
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
    EXPECT_EQ(rows->total(GcKey::blob_delete_jobs_scheduled), 0u);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 1u) << "an inline chunk's failed row counts too";
    EXPECT_EQ(rows->total("delete_chunk_jobs_failed"), 1u);
    EXPECT_EQ(rows->total("delete_chunks"), 1u);
}

TEST(CASGCRedeleteConcurrency, ShardedPoolDeletesEveryShard)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolWithIoConcurrency(backend, 4, kShards);
    Gc gc(store, kGc);
    untimeBlobDeletes(gc);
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
    untimeBlobDeletes(gc);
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
    EXPECT_LT(state->applied, kBlobs) << "the fault stopped the apply walk";
    /// The attempt counts each answer when it arrives, so the counts keep the deletes the apply walk did not reach.
    EXPECT_EQ(progress.bodies_deleted, kBlobs);
    EXPECT_EQ(progress.deleted, kBlobs);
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

String blobHashOf(uint64_t blob)
{
    return blobIdOf(BlobRef{BlobHashAlgo::CityHash128, BlobDigest::fromU128(numberedBlobHash(blob))});
}

using DeleteClass = std::pair<CasEventStatus, CasReasonCode>;
constexpr DeleteClass kDeleted{CasEventStatus::Ok, CasReasonCode::None};
constexpr DeleteClass kFoundAbsent{CasEventStatus::Skipped, CasReasonCode::ObjectAbsent};
constexpr DeleteClass kReplaced{CasEventStatus::Conflict, CasReasonCode::None};

struct BlobDeleteEvents
{
    std::mutex mutex;
    std::map<String, DeleteClass> class_by_blob;
    size_t count = 0;

    CasEventSink sink()
    {
        return [this](CasEvent event)
        {
            if (event.event_type != CasLogEventType::BlobDelete)
                return;
            std::lock_guard lock(mutex);
            class_by_blob[event.blob_hash] = {event.status, event.reason};
            ++count;
        };
    }

    std::pair<std::map<String, DeleteClass>, size_t> take()
    {
        std::lock_guard lock(mutex);
        auto result = std::make_pair(std::move(class_by_blob), count);
        class_by_blob.clear();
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
    untimeBlobDeletes(gc);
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
    EXPECT_FALSE(failed_round.contains(blobHashOf(kFaultedBlob))) << "a failed delete must not be reported";
    for (uint64_t b = 1; b <= kBlobs; ++b)
    {
        if (!failed_round.contains(blobHashOf(b)))
            continue;
        EXPECT_EQ(failed_round[blobHashOf(b)], kDeleted) << "blob " << b;
        EXPECT_FALSE(objectPresent(*backend, blobKeyOf(*store, b))) << "blob " << b;
    }

    /// The next round deletes only the bodies the failed round left; the others read absent at their HEAD and send
    /// no delete.
    runRegularRoundReclaiming(gc);
    auto [next_round, next_round_count] = events->take();
    EXPECT_EQ(next_round_count, kBlobs);
    EXPECT_EQ(next_round[blobHashOf(kFaultedBlob)], kDeleted);
    for (uint64_t b = 1; b <= kBlobs; ++b)
        EXPECT_EQ(next_round[blobHashOf(b)], failed_round.contains(blobHashOf(b)) ? kFoundAbsent : kDeleted) << "blob " << b;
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
    untimeBlobDeletes(gc);
    gc.setConditionalDeleteKeysPerChunkForTest(chunk_size);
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
    size_t replacement_key_retries = 0;
    std::optional<String> replacement_token;
    backend->delete_chunk_hook = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess & access)
    {
        ++physical_attempts;
        if (removals.size() == 1 && removals.front().key == pending[1].key)
        {
            ++replacement_key_retries;
            EXPECT_EQ(removals.front().expected_token, pending[1].token.value);
        }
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
    EXPECT_EQ(replacement_key_retries, 1u);
    /// The two-key chunk; its keys alone, the first running out of its window; then the other four keys alone, because
    /// the failure set a ceiling of one key. A failed one-key request does not stop the others.
    EXPECT_EQ(physical_attempts, 7u);
    ASSERT_EQ(rows->rows.size(), 1u);
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), chunk_size);
    EXPECT_EQ(rows->total("delete_chunks"), 7u);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 1u);
    EXPECT_EQ(rows->total("delete_chunk_jobs_failed"), 1u);
    EXPECT_EQ(progress.body_delete_failed, 1u);
    EXPECT_EQ(failedCounter() - failed_before, 1u);
    EXPECT_EQ(progress.bodies_deleted, pending.size() - 1);
    /// The report counts each answer when it is applied, so the round that threw keeps them.
    EXPECT_EQ(progress.deleted, pending.size() - 2);
    EXPECT_EQ(progress.absent, 0u);
    EXPECT_EQ(progress.replaced, 1u);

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
    std::map<String, DeleteClass> expected_events{{blobIdOf(pending[1].ref), kReplaced}};
    for (size_t i = 2; i < pending.size(); ++i)
        expected_events.emplace(blobIdOf(pending[i].ref), kDeleted);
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
            EXPECT_EQ(row.state, Gc::PreviewBlobState::Pending);
            EXPECT_EQ(row.key, entry.key);
            EXPECT_EQ(row.token.value, *replacement_token);
            ASSERT_TRUE(body);
            EXPECT_EQ(PersistedEtag::capture(body->etag).value, *replacement_token);
            ASSERT_TRUE(body->etag.canonical());
            EXPECT_TRUE(objectPresent(*backend, layout.blobIntentKey(entry.ref, *body->etag.canonical())));
        }
        else
        {
            EXPECT_EQ(row.state, Gc::PreviewBlobState::Standing);
            EXPECT_EQ(row.key, old_intent);
            EXPECT_FALSE(body) << entry.key;
        }
        EXPECT_EQ(objectPresent(*backend, old_intent), i != 1) << entry.key;
    }
    /// The five absent bodies are recorded as found absent; no delete was sent.
    auto [next_events, next_event_count] = events->take();
    EXPECT_EQ(next_event_count, pending.size() - 1);
    for (size_t i = 0; i < pending.size(); ++i)
        if (i != 1)
            EXPECT_EQ(next_events[blobIdOf(pending[i].ref)], kFoundAbsent) << pending[i].key;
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

/// With no redelete cap one round answers every pending delete, and its counters follow the store's answers, not the
/// capped audit rows. One body disappears and one is replaced between the `HEAD` and the delete.
TEST(CASGCRedeleteConcurrency, CountersMatchTheAnswersOfAWaveAboveFiveThousandDeletes)
{
    constexpr uint64_t kWave = 5010;
    constexpr uint64_t kGone = 2001;
    constexpr uint64_t kReplacedInWave = 3003;
    constexpr uint64_t kAuditRows = 3;
    auto backend = std::make_shared<RedeleteDiagnosticsBackend>();
    backend->pinConditionalBatchDeleteSupport(true);
    auto store = openPoolWithIoConcurrency(backend, 4, /*gc_shards*/ 1, kAuditRows);
    ASSERT_EQ(store->poolConfig().gc_round_redelete_budget, 0u);
    Gc gc(store, kGc);
    untimeBlobDeletes(gc);
    ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc, kWave));

    bool pending = false;
    for (int i = 0; i < 8 && !pending; ++i)
    {
        const RoundReport rep = runRegularRoundReclaiming(gc);
        store->renewWatermarkOnce();
        ASSERT_EQ(rep.bodies_deleted, 0u);
        pending = rep.intent_confirmed == kWave;
    }
    ASSERT_TRUE(pending) << "the bodies never became pending together";

    const String gone_key = blobKeyOf(*store, kGone);
    const String replaced_key = blobKeyOf(*store, kReplacedInWave);
    backend->delete_chunk_hook = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess & access)
    {
        for (const auto & removal : removals)
        {
            if (removal.key == gone_key)
                EXPECT_EQ(backend->remove(removal.key, removal.expected_token, access), Backend::RawRemoval::Removed);
            else if (removal.key == replaced_key)
                EXPECT_TRUE(backend->write(removal.key, "a new body", removal.expected_token, access).has_value());
        }
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    gc.setPhaseSink(recordPendingDeletes(rows));
    const RoundReport rep = runRegularRoundReclaiming(gc);
    gc.setPhaseSink({});
    backend->delete_chunk_hook = {};

    EXPECT_EQ(rep.deleted, kWave - 1) << "every answer except the replaced one, the absent one included";
    EXPECT_EQ(rep.absent, 1u);
    EXPECT_EQ(rep.replaced, 1u);
    EXPECT_EQ(rep.bodies_deleted, kWave) << "every pending delete was answered in one round";
    EXPECT_EQ(rep.body_delete_failed, 0u);
    EXPECT_EQ(rep.spared, 0u);

    ASSERT_EQ(rows->rows.size(), 1u);
    EXPECT_EQ(rows->last(GcKey::blob_delete_errors), 0u);
    EXPECT_EQ(rows->last(GcKey::outcome_rows_dropped), kWave - kAuditRows);
    std::map<String, std::vector<OutcomeRow>> logs;
    collectOutcomeLogs(*backend, logs);
    size_t audit_rows = 0;
    for (const auto & [key, log] : logs)
        audit_rows += log.size();
    EXPECT_EQ(audit_rows, kAuditRows);

    OperationForTest op(*backend);
    const auto replacement = (*op).read(replaced_key, Retry::standard());
    ASSERT_TRUE(replacement.has_value());
    EXPECT_EQ(replacement->bytes, "a new body");
    size_t survivors = 0;
    for (uint64_t blob = 1; blob <= kWave; ++blob)
        survivors += objectPresent(*backend, blobKeyOf(*store, blob));
    EXPECT_EQ(survivors, 1u);
}

TEST(CASGCRedeleteConcurrency, RoundsWithoutRedeletesWriteNoOutcomeLog)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = openPoolWithIoConcurrency(backend, 4, kShards);
    Gc gc(store, kGc);
    untimeBlobDeletes(gc);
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
constexpr size_t kLimit = 1000;
/// More keys than any trial admission threshold of these tests.
constexpr size_t kManyKeys = 1'000'000;
constexpr size_t kAnyShare = std::numeric_limits<size_t>::max();

std::chrono::microseconds millis(uint64_t ms)
{
    return std::chrono::milliseconds(static_cast<int64_t>(ms));
}

/// What a simulated store does with one request: it answers, fails or fails for good after `elapsed_us`.
struct StoreAnswer
{
    uint64_t elapsed_us = 0;
    bool failed = false;
    bool abandoned = false;
};

/// `keys_in_flight` counts the keys of every request in flight, this one included.
using StoreModel = std::function<StoreAnswer(const AdaptiveDeleteChunkSize::ChunkParams & chunk, size_t keys_in_flight)>;

/// A store whose time per key, in microseconds, depends only on the keys of the request.
StoreModel perKeyUs(std::function<uint64_t(size_t keys)> cost_per_key)
{
    return [cost = std::move(cost_per_key)](const AdaptiveDeleteChunkSize::ChunkParams & chunk, size_t)
    {
        return StoreAnswer{.elapsed_us = cost(chunk.keys) * chunk.keys};
    };
}

/// Time per key inside one request on AWS S3 with 48 threads, in microseconds.
uint64_t s3UsPerKey(size_t keys)
{
    static const std::map<size_t, uint64_t> ms_per_key{{1, 59}, {4, 52}, {8, 49}, {16, 38}, {32, 33}, {64, 23}};
    const auto it = ms_per_key.find(keys);
    if (it == ms_per_key.end())
    {
        ADD_FAILURE() << "no S3 figure for " << keys << " keys";
        return 0;
    }
    return it->second * 1000;
}

/// `workers` workers; each takes its next request as soon as its last one ended. Requests end in the order of their end
/// times on one simulated clock, ties in the order they were taken, so every run is the same.
class Simulation
{
public:
    Simulation(AdaptiveDeleteChunkSize & size_, size_t workers_, StoreModel store_, size_t limit_ = kLimit)
        : size(size_)
        , workers(workers_)
        , store(std::move(store_))
        , limit(limit_)
    {
        size.configureForWave(limit, workers, kManyKeys);
    }

    /// Ends the next request and returns it.
    AdaptiveDeleteChunkSize::ChunkParams step()
    {
        fill();
        const InFlight ended = in_flight.top();
        in_flight.pop();
        now_us = ended.end_us;
        keys_in_flight -= ended.chunk.keys;
        if (ended.chunk.trial())
            --trials_in_flight[ended.chunk.kind];
        const bool running = size.trialRunning();
        if (ended.answer.abandoned)
            size.onAbandoned(ended.chunk);
        else if (ended.answer.failed)
            size.onFailed(ended.chunk);
        else
            size.onAnswered(ended.chunk, std::chrono::microseconds(static_cast<int64_t>(ended.answer.elapsed_us)), kTimeoutMs);
        if (!ended.chunk.trial() && !ended.answer.failed && !ended.answer.abandoned)
            ++regular_answers;
        if (running && !size.trialRunning())
            round_ends.push_back(regular_answers);
        if (sizes.empty() || sizes.back() != size.next(limit))
        {
            sizes.push_back(size.next(limit));
            changes_at.push_back(regular_answers);
        }
        last_ended = ended.chunk;
        return ended.chunk;
    }

    /// Steps until `done` holds after a step; fails the test when it does not within `max_steps`.
    void runUntil(const std::function<bool()> & done, size_t max_steps = 100'000)
    {
        for (size_t i = 0; i < max_steps; ++i)
        {
            step();
            if (done())
                return;
        }
        ADD_FAILURE() << "the condition did not hold after " << max_steps << " requests";
    }

    void run(size_t steps)
    {
        for (size_t i = 0; i < steps; ++i)
            step();
    }

    /// Every request taken so far, in order, and the one that ended last.
    std::vector<AdaptiveDeleteChunkSize::ChunkParams> taken;
    AdaptiveDeleteChunkSize::ChunkParams last_ended;
    /// The size after the start and after every change.
    std::vector<size_t> sizes;
    /// Regular requests answered before each change of the size.
    std::vector<size_t> changes_at;
    /// Regular requests answered before each round started and before each round ended.
    std::vector<size_t> round_starts;
    std::vector<size_t> round_ends;
    size_t regular_answers = 0;
    std::map<AdaptiveDeleteChunkSize::Kind, size_t> peak_trials_in_flight;

private:
    struct InFlight
    {
        uint64_t end_us;
        uint64_t order;
        AdaptiveDeleteChunkSize::ChunkParams chunk;
        StoreAnswer answer;

        bool operator>(const InFlight & other) const { return std::pair{end_us, order} > std::pair{other.end_us, other.order}; }
    };

    void fill()
    {
        if (sizes.empty())
            sizes.push_back(size.next(limit));
        while (in_flight.size() < workers)
        {
            const bool running = size.trialRunning();
            const AdaptiveDeleteChunkSize::ChunkParams chunk = size.take(kLimit, kAnyShare, kManyKeys);
            if (!running && size.trialRunning())
                round_starts.push_back(regular_answers);
            keys_in_flight += chunk.keys;
            if (chunk.trial())
            {
                size_t & now = trials_in_flight[chunk.kind];
                peak_trials_in_flight[chunk.kind] = std::max(peak_trials_in_flight[chunk.kind], ++now);
            }
            const StoreAnswer answer = store(chunk, keys_in_flight);
            in_flight.push(InFlight{now_us + answer.elapsed_us, order++, chunk, answer});
            taken.push_back(chunk);
        }
    }

    AdaptiveDeleteChunkSize & size;
    size_t workers;
    StoreModel store;
    size_t limit;
    uint64_t now_us = 0;
    uint64_t order = 0;
    size_t keys_in_flight = 0;
    std::map<AdaptiveDeleteChunkSize::Kind, size_t> trials_in_flight;
    std::priority_queue<InFlight, std::vector<InFlight>, std::greater<>> in_flight;
};

size_t countTaken(const Simulation & sim, AdaptiveDeleteChunkSize::Kind kind, size_t keys)
{
    return static_cast<size_t>(std::ranges::count_if(
        sim.taken, [&](const AdaptiveDeleteChunkSize::ChunkParams & chunk) { return chunk.kind == kind && chunk.keys == keys; }));
}

void answer(AdaptiveDeleteChunkSize & size, const AdaptiveDeleteChunkSize::ChunkParams & chunk, uint64_t us_per_key)
{
    size.onAnswered(chunk, std::chrono::microseconds(static_cast<int64_t>(us_per_key * chunk.keys)), kTimeoutMs);
}

/// Times per key of one trial round, in microseconds.
struct RoundTimes
{
    uint64_t regular_us = 0;
    uint64_t larger_us = 0;
    uint64_t single_us = 0;
};

/// Half of a trial round by hand: takes two requests of each of the `arms` tried sizes, runs `after_trials_taken`,
/// answers `regular` regular requests taken with `regular_available` keys and a share of `regular_share`, then answers
/// the trial requests.
void runHalfRound(AdaptiveDeleteChunkSize & size, const RoundTimes & times, size_t arms = 2, size_t regular = 8,
                  size_t regular_available = kLimit, size_t regular_share = kAnyShare,
                  const std::function<void()> & after_trials_taken = {})
{
    std::vector<AdaptiveDeleteChunkSize::ChunkParams> trials;
    for (size_t i = 0; i < arms * kBlobTrialWorkersPerSize; ++i)
    {
        trials.push_back(size.take(kLimit, kAnyShare, kManyKeys));
        ASSERT_TRUE(trials.back().trial()) << "request " << i;
    }
    if (after_trials_taken)
        after_trials_taken();
    for (size_t i = 0; i < regular; ++i)
    {
        const AdaptiveDeleteChunkSize::ChunkParams chunk = size.take(regular_available, regular_share, kManyKeys);
        ASSERT_FALSE(chunk.trial());
        answer(size, chunk, times.regular_us);
    }
    for (const AdaptiveDeleteChunkSize::ChunkParams & chunk : trials)
        answer(size, chunk, chunk.kind == AdaptiveDeleteChunkSize::Kind::TrialLarger ? times.larger_us : times.single_us);
}

/// A whole trial round by hand: two halves, so each tried size gets its `kBlobTrialSamples` answers.
void runRound(AdaptiveDeleteChunkSize & size, const RoundTimes & times, size_t arms = 2, size_t regular = 8,
              size_t regular_available = kLimit, size_t regular_share = kAnyShare)
{
    for (size_t half = 0; half < 2; ++half)
        ASSERT_NO_FATAL_FAILURE(runHalfRound(size, times, arms, regular, regular_available, regular_share));
    EXPECT_FALSE(size.trialRunning()) << "the round needs " << kBlobTrialSamples << " answers per tried size";
}

AdaptiveDeleteChunkSize largeWave(size_t initial_keys, size_t workers = 48, size_t limit = kLimit)
{
    AdaptiveDeleteChunkSize size{initial_keys};
    size.configureForWave(limit, workers, kManyKeys);
    return size;
}

/// Takes and answers one request at a time, at the time per key of its kind, until `done` holds.
void driveUntil(AdaptiveDeleteChunkSize & size, const RoundTimes & times, const std::function<bool()> & done, size_t max_requests = 10'000)
{
    for (size_t i = 0; i < max_requests; ++i)
    {
        const AdaptiveDeleteChunkSize::ChunkParams chunk = size.take(kLimit, kAnyShare, kManyKeys);
        if (chunk.kind == AdaptiveDeleteChunkSize::Kind::TrialLarger)
            answer(size, chunk, times.larger_us);
        else if (chunk.kind == AdaptiveDeleteChunkSize::Kind::TrialSingle)
            answer(size, chunk, times.single_us);
        else
            answer(size, chunk, times.regular_us);
        if (done())
            return;
    }
    ADD_FAILURE() << "the condition did not hold after " << max_requests << " requests";
}

/// Answers `count` regular requests in a wave that runs no trial round.
void answerRegular(AdaptiveDeleteChunkSize & size, size_t count)
{
    for (size_t i = 0; i < count; ++i)
    {
        const AdaptiveDeleteChunkSize::ChunkParams chunk = size.take(kLimit, kAnyShare, kManyKeys);
        ASSERT_EQ(chunk.kind, AdaptiveDeleteChunkSize::Kind::Regular) << i;
        answer(size, chunk, 10'000);
    }
}

}

/// AWS S3 costs less per key in larger requests: the size moves 8, 32, 64 in two rounds and stays at the bound of 48
/// workers. Later rounds try single deletes only, and they lose.
TEST(CASGCAdaptiveDeleteChunkSize, S3CurveMovesTheSizeFromEightTo32To64)
{
    AdaptiveDeleteChunkSize size{8};
    Simulation sim(size, 48, perKeyUs(s3UsPerKey));
    sim.run(20'000);
    EXPECT_EQ(sim.sizes, (std::vector<size_t>{8, 32, 64}));
    EXPECT_EQ(size.ceiling(), 0u);
    EXPECT_EQ(size.lowerings(), 0u);
    EXPECT_GE(sim.round_ends.size(), 10u) << "rounds that change nothing go on";
    for (const AdaptiveDeleteChunkSize::ChunkParams & chunk : sim.taken)
        EXPECT_LE(chunk.keys, 64u);
}

/// A store whose batches cost twice a single delete per key: the first round moves the size from 8 to 1. Then every
/// round tries 4 keys in 4 requests, loses, and the next one comes 256 regular answers later; no hold grows.
TEST(CASGCAdaptiveDeleteChunkSize, StoreWhereBatchesCostMoreSwitchesToSingleDeletesInOneRound)
{
    AdaptiveDeleteChunkSize size{8};
    Simulation sim(size, 48, perKeyUs([](size_t keys) { return keys == 1 ? uint64_t{10'000} : 20'000; }));
    sim.run(20'000);
    EXPECT_EQ(sim.sizes, (std::vector<size_t>{8, 1}));
    ASSERT_GE(sim.round_ends.size(), 10u);
    for (size_t i = 1; i + 1 < sim.round_starts.size(); ++i)
        EXPECT_EQ(sim.round_starts[i + 1] - sim.round_ends[i], kBlobTrialPause) << i;
    const size_t rounds_at_one = sim.round_ends.size() - 1;
    const size_t trials_of_four = countTaken(sim, AdaptiveDeleteChunkSize::Kind::TrialLarger, 4);
    EXPECT_GE(trials_of_four, kBlobTrialSamples * rounds_at_one);
    EXPECT_LE(trials_of_four, kBlobTrialSamples * (rounds_at_one + 1));
    EXPECT_EQ(countTaken(sim, AdaptiveDeleteChunkSize::Kind::TrialSingle, 1), kBlobTrialSamples) << "only the first round tries 1";
    EXPECT_EQ(size.ceiling(), 0u);
    EXPECT_EQ(size.lowerings(), 0u);
    EXPECT_EQ(size.nextHold(), kBlobChunkCeilingHoldMin);
}

/// At a limit of 8 only single deletes are tried, and their four answers come long before the first regular request of
/// 8 keys answers. The round waits for regular answers and moves the size to 1.
TEST(CASGCAdaptiveDeleteChunkSize, SingleDeletesTriedAtTheLimitWinTheFirstRound)
{
    constexpr size_t limit = 8;
    AdaptiveDeleteChunkSize size{8};
    Simulation sim(size, 48, perKeyUs([](size_t keys) { return keys == 1 ? uint64_t{1'000} : 2'000; }), limit);
    sim.runUntil([&] { return !sim.round_ends.empty(); });
    EXPECT_EQ(sim.round_starts.size(), 1u);
    EXPECT_EQ(sim.sizes, (std::vector<size_t>{8, 1}));
}

/// Every tried size has its answers before any regular request of the round: the round takes no more trial requests,
/// and the answer that completes its regular sample decides it.
TEST(CASGCAdaptiveDeleteChunkSize, RoundWhoseRegularAnswersComeLastIsDecidedByTheLastOne)
{
    AdaptiveDeleteChunkSize size = largeWave(8);
    std::vector<AdaptiveDeleteChunkSize::ChunkParams> regular;
    for (size_t half = 0; half < 2; ++half)
    {
        std::vector<AdaptiveDeleteChunkSize::ChunkParams> trials;
        for (size_t i = 0; i < 4; ++i)
        {
            trials.push_back(size.take(kLimit, kAnyShare, kManyKeys));
            ASSERT_TRUE(trials.back().trial()) << half << " " << i;
        }
        for (size_t i = 0; i < 4; ++i)
        {
            regular.push_back(size.take(kLimit, kAnyShare, kManyKeys));
            ASSERT_FALSE(regular.back().trial()) << half << " " << i;
        }
        for (const AdaptiveDeleteChunkSize::ChunkParams & chunk : trials)
            answer(size, chunk, chunk.kind == AdaptiveDeleteChunkSize::Kind::TrialLarger ? 5'000 : 20'000);
    }
    EXPECT_TRUE(size.trialRunning()) << "no regular request has answered";
    regular.push_back(size.take(kLimit, kAnyShare, kManyKeys));
    EXPECT_FALSE(regular.back().trial());

    for (size_t i = 0; i + 1 < kBlobTrialRegularSamples; ++i)
        answer(size, regular[i], 10'000);
    EXPECT_TRUE(size.trialRunning());
    EXPECT_EQ(size.next(kLimit), 8u);
    answer(size, regular[kBlobTrialRegularSamples - 1], 10'000);
    EXPECT_FALSE(size.trialRunning());
    EXPECT_EQ(size.next(kLimit), 32u);
}

/// 0.38 s per key at any size and an attempt timeout of 5 s. Requests of 8 keys take 3.04 s, a bad answer: the size and
/// the ceiling drop to 2. One key against two moves nothing. After the hold a trial of 8 is bad again and holds 1024.
TEST(CASGCAdaptiveDeleteChunkSize, SlowStoreDropsToTwoAndATrialAboveHoldsLonger)
{
    AdaptiveDeleteChunkSize size{8};
    Simulation sim(size, 48, perKeyUs([](size_t) { return uint64_t{380'000}; }));
    sim.runUntil([&] { return size.lowerings() == 1; });
    EXPECT_EQ(size.next(kLimit), 2u);
    EXPECT_EQ(size.ceiling(), 2u);
    EXPECT_EQ(size.ceilingHold(), kBlobChunkCeilingHoldMin);

    sim.runUntil([&] { return size.ceiling() == 0 || size.lowerings() > 1; });
    EXPECT_EQ(size.lowerings(), 1u);
    EXPECT_EQ(size.next(kLimit), 2u) << "with trials the end of the hold moves nothing";
    EXPECT_GE(countTaken(sim, AdaptiveDeleteChunkSize::Kind::TrialSingle, 1), 2 * kBlobTrialSamples) << "1 against 8, then against 2";

    sim.runUntil([&] { return size.lowerings() == 2; });
    EXPECT_EQ(sim.last_ended.kind, AdaptiveDeleteChunkSize::Kind::TrialLarger);
    EXPECT_EQ(sim.last_ended.keys, 8u);
    EXPECT_EQ(size.next(kLimit), 2u);
    EXPECT_EQ(size.ceiling(), 2u);
    EXPECT_EQ(size.ceilingHold(), 4 * kBlobChunkCeilingHoldMin);
    EXPECT_EQ(sim.sizes, (std::vector<size_t>{8, 2}));
}

/// A store whose best size is 8: 32 and single deletes both lose, round after round.
TEST(CASGCAdaptiveDeleteChunkSize, BestSizeStaysWhenBothTriedSizesLose)
{
    AdaptiveDeleteChunkSize size{8};
    Simulation sim(size, 48, perKeyUs([](size_t keys) { return keys == 1 ? uint64_t{50'000} : keys == 8 ? 30'000 : 40'000; }));
    sim.run(10'000);
    EXPECT_EQ(sim.sizes, (std::vector<size_t>{8}));
    EXPECT_GE(sim.round_ends.size(), 3u);
}

/// A tried size wins at 80% of the regular time per key and loses at 81%. When both win, the cheaper one moves the
/// size, the larger one on a tie.
TEST(CASGCAdaptiveDeleteChunkSize, TriedSizeWinsAtEightyPercentOfTheRegularTimePerKey)
{
    struct Case
    {
        const char * name;
        RoundTimes times;
        size_t expected;
    };
    const Case cases[] = {
        {"larger at 80%", {.regular_us = 10'000, .larger_us = 8'000, .single_us = 20'000}, 32},
        {"larger at 81%", {.regular_us = 10'000, .larger_us = 8'100, .single_us = 20'000}, 8},
        {"single at 80%", {.regular_us = 10'000, .larger_us = 20'000, .single_us = 8'000}, 1},
        {"single at 81%", {.regular_us = 10'000, .larger_us = 20'000, .single_us = 8'100}, 8},
        {"both win, larger cheaper", {.regular_us = 10'000, .larger_us = 6'000, .single_us = 7'000}, 32},
        {"both win, single cheaper", {.regular_us = 10'000, .larger_us = 7'000, .single_us = 6'000}, 1},
        {"both win, a tie", {.regular_us = 10'000, .larger_us = 7'000, .single_us = 7'000}, 32},
    };
    for (const Case & c : cases)
    {
        SCOPED_TRACE(c.name);
        AdaptiveDeleteChunkSize size = largeWave(8);
        ASSERT_NO_FATAL_FAILURE(runRound(size, c.times));
        EXPECT_EQ(size.next(kLimit), c.expected);
        EXPECT_EQ(size.lowerings(), 0u);
    }
}

/// A trial of 32 passes beside regular requests of 8, but 32 keys from every worker overload the store. The bad answer
/// brings back 8, the size the move started from, with a hold of 256. The same after the next move holds 1024, then
/// 4096: the clean trial in between does not shorten the hold.
TEST(CASGCAdaptiveDeleteChunkSize, AdoptedSizeThatFailsUnderFullLoadFallsBackAndHoldsLongerEachTime)
{
    constexpr size_t limit = 32;
    AdaptiveDeleteChunkSize size{8};
    const StoreModel store = [](const AdaptiveDeleteChunkSize::ChunkParams & chunk, size_t keys_in_flight)
    {
        if (chunk.keys == 32 && keys_in_flight > 1000)
            return StoreAnswer{.elapsed_us = 3'000'000};
        return StoreAnswer{.elapsed_us = s3UsPerKey(chunk.keys) * chunk.keys};
    };
    Simulation sim(size, 48, store, limit);
    std::vector<size_t> holds;
    while (holds.size() < 3)
    {
        const uint64_t lowerings = size.lowerings();
        sim.runUntil([&] { return size.lowerings() > lowerings; });
        if (size.lowerings() == lowerings)
            break;
        EXPECT_EQ(size.next(limit), 8u);
        EXPECT_EQ(size.ceiling(), 8u);
        holds.push_back(size.ceilingHold());
    }
    EXPECT_EQ(holds, (std::vector<size_t>{256, 1024, 4096}));
    EXPECT_EQ(sim.sizes, (std::vector<size_t>{8, 32, 8, 32, 8, 32, 8}));
}

/// A trial request of 32 keys fails: the round ends at once, the ceiling is 8, and its keys go back at most 16 at a
/// time. The other trial requests of the round end later and move nothing, however cheap they were.
TEST(CASGCAdaptiveDeleteChunkSize, FailedTrialRequestEndsTheRound)
{
    AdaptiveDeleteChunkSize size = largeWave(8);
    const AdaptiveDeleteChunkSize::ChunkParams larger_one = size.take(kLimit, kAnyShare, kManyKeys);
    const AdaptiveDeleteChunkSize::ChunkParams single_one = size.take(kLimit, kAnyShare, kManyKeys);
    const AdaptiveDeleteChunkSize::ChunkParams larger_two = size.take(kLimit, kAnyShare, kManyKeys);
    const AdaptiveDeleteChunkSize::ChunkParams single_two = size.take(kLimit, kAnyShare, kManyKeys);
    ASSERT_EQ(larger_one.kind, AdaptiveDeleteChunkSize::Kind::TrialLarger);
    ASSERT_EQ(larger_one.keys, 32u);
    ASSERT_EQ(single_one.kind, AdaptiveDeleteChunkSize::Kind::TrialSingle);
    ASSERT_EQ(larger_two.kind, AdaptiveDeleteChunkSize::Kind::TrialLarger);
    ASSERT_EQ(single_two.kind, AdaptiveDeleteChunkSize::Kind::TrialSingle);
    for (int i = 0; i < 4; ++i)
        answer(size, size.take(kLimit, kAnyShare, kManyKeys), 10'000);

    EXPECT_EQ(size.onFailed(larger_one), 16u);
    EXPECT_FALSE(size.trialRunning());
    EXPECT_EQ(size.next(kLimit), 8u);
    EXPECT_EQ(size.ceiling(), 8u);
    EXPECT_EQ(size.ceilingHold(), kBlobChunkCeilingHoldMin);

    answer(size, larger_two, 1);
    answer(size, single_one, 1);
    answer(size, single_two, 1);
    EXPECT_EQ(size.next(kLimit), 8u);
    EXPECT_EQ(size.ceiling(), 8u);
    EXPECT_EQ(size.lowerings(), 1u);

    /// The next round tries single deletes only: 32 is above the ceiling while the hold lasts.
    for (size_t i = 0; i + 1 < kBlobChunkCeilingHoldMin; ++i)
    {
        const AdaptiveDeleteChunkSize::ChunkParams chunk = size.take(kLimit, kAnyShare, kManyKeys);
        ASSERT_LE(chunk.keys, 8u) << i;
        answer(size, chunk, 10'000);
    }
    EXPECT_EQ(size.ceiling(), 8u);
}

/// Two regular requests of 8 are in flight; the first one's bad answer lowers the size to 2. The second one's bad answer
/// was taken before that change: no second lowering, and the hold neither restarts nor grows.
TEST(CASGCAdaptiveDeleteChunkSize, BadAnswerOfARequestTakenBeforeAChangeChangesNothing)
{
    AdaptiveDeleteChunkSize size{8};
    size.configureForWave(kLimit, 4, kManyKeys);
    const AdaptiveDeleteChunkSize::ChunkParams first = size.take(kLimit, kAnyShare, kManyKeys);
    const AdaptiveDeleteChunkSize::ChunkParams late = size.take(kLimit, kAnyShare, kManyKeys);
    size.onAnswered(first, millis(kTimeoutMs / 2 + 1), kTimeoutMs);
    ASSERT_EQ(size.next(kLimit), 2u);
    answer(size, size.take(kLimit, kAnyShare, kManyKeys), 1000);
    ASSERT_EQ(size.ceilingHold(), kBlobChunkCeilingHoldMin - 1);

    size.onAnswered(late, millis(kTimeoutMs / 2 + 1), kTimeoutMs);
    EXPECT_EQ(size.onFailed(late), 4u) << "its keys still go back, at most half at a time";
    size.onPartlyAnswered(late);
    EXPECT_EQ(size.next(kLimit), 2u);
    EXPECT_EQ(size.ceiling(), 2u);
    EXPECT_EQ(size.ceilingHold(), kBlobChunkCeilingHoldMin - 1);
    EXPECT_EQ(size.nextHold(), 4 * kBlobChunkCeilingHoldMin);
    EXPECT_EQ(size.lowerings(), 1u);
}

/// A regular request taken before the round and answered during it is no sample: its slow answer would have made 32
/// look cheaper than 8.
TEST(CASGCAdaptiveDeleteChunkSize, AnswerTakenBeforeTheRoundIsNoSample)
{
    AdaptiveDeleteChunkSize size = largeWave(8);
    const RoundTimes times{.regular_us = 10'000, .larger_us = 9'000, .single_us = 20'000};
    ASSERT_NO_FATAL_FAILURE(runRound(size, times));
    ASSERT_EQ(size.next(kLimit), 8u);

    const AdaptiveDeleteChunkSize::ChunkParams before_round = size.take(kLimit, kAnyShare, kManyKeys);
    ASSERT_FALSE(before_round.trial());
    for (size_t i = 0; i + 1 < kBlobTrialPause; ++i)
        answer(size, size.take(kLimit, kAnyShare, kManyKeys), times.regular_us);
    answer(size, size.take(kLimit, kAnyShare, kManyKeys), times.regular_us);

    /// 2 s for 8 keys: counted, it would raise the regular time per key to about 24 ms against 9 ms for 32.
    ASSERT_NO_FATAL_FAILURE(runHalfRound(size, times, 2, 8, kLimit, kAnyShare, [&]
    {
        ASSERT_TRUE(size.trialRunning());
        answer(size, before_round, 250'000);
    }));
    ASSERT_NO_FATAL_FAILURE(runHalfRound(size, times));
    EXPECT_FALSE(size.trialRunning());
    EXPECT_EQ(size.next(kLimit), 8u);
}

/// A sum of zero time says only that the clock did not move: no verdict.
TEST(CASGCAdaptiveDeleteChunkSize, ZeroElapsedSumsGiveNoVerdict)
{
    const RoundTimes cases[] = {
        {.regular_us = 0, .larger_us = 0, .single_us = 0},
        {.regular_us = 10'000, .larger_us = 0, .single_us = 0},
        {.regular_us = 0, .larger_us = 10'000, .single_us = 10'000},
    };
    for (const RoundTimes & times : cases)
    {
        SCOPED_TRACE(::testing::Message() << times.regular_us << " " << times.larger_us << " " << times.single_us);
        AdaptiveDeleteChunkSize size = largeWave(8);
        ASSERT_NO_FATAL_FAILURE(runRound(size, times));
        EXPECT_EQ(size.next(kLimit), 8u);
    }
}

/// The size stays within the limit and `keys in flight / workers`, whatever is configured or would pay.
TEST(CASGCAdaptiveDeleteChunkSize, SizeStaysWithinTheLimitAndTheKeysInFlightBound)
{
    /// One request takes 100 ms whatever its keys, so the largest size always pays.
    const StoreModel flat = perKeyUs([](size_t keys) { return 100'000 / keys; });
    struct Case
    {
        const char * name;
        size_t workers;
        size_t limit;
        std::vector<size_t> sizes;
    };
    const Case cases[] = {
        {"48 workers", 48, kLimit, {8, 32, 64}},
        {"128 workers", 128, kLimit, {8, 24}},
        {"limit 16", 48, 16, {8, 16}},
    };
    for (const Case & c : cases)
    {
        SCOPED_TRACE(c.name);
        AdaptiveDeleteChunkSize size{8};
        Simulation sim(size, c.workers, flat, c.limit);
        sim.run(10'000);
        EXPECT_EQ(sim.sizes, c.sizes);
        for (const AdaptiveDeleteChunkSize::ChunkParams & chunk : sim.taken)
            EXPECT_LE(chunk.keys, c.sizes.back());
    }

    for (const auto & [workers, limit] : {std::pair<size_t, size_t>{4000, kLimit}, {48, 1}})
    {
        SCOPED_TRACE(::testing::Message() << workers << " workers, limit " << limit);
        AdaptiveDeleteChunkSize size{8};
        Simulation sim(size, workers, flat, limit);
        sim.run(10'000);
        EXPECT_EQ(sim.sizes, (std::vector<size_t>{1}));
        EXPECT_TRUE(sim.round_starts.empty());
    }

    AdaptiveDeleteChunkSize configured_above{1000};
    configured_above.configureForWave(kLimit, 48, kManyKeys);
    EXPECT_EQ(configured_above.next(kLimit), 64u);
    configured_above.configureForWave(16, 1, kManyKeys);
    EXPECT_EQ(configured_above.next(16), 16u);
    configured_above.configureForWave(kLimit, 1, kManyKeys);
    EXPECT_EQ(configured_above.next(kLimit), 1000u) << "clamped at use, not changed";
}

/// The keys in flight a `AdaptiveDeleteChunkSize` is built with divide among the wave's workers, at least 1 key per request.
TEST(CASGCAdaptiveDeleteChunkSize, KeysInFlightSettingBoundsTheRequestSize)
{
    AdaptiveDeleteChunkSize sixteen_workers{1000, 64};
    sixteen_workers.configureForWave(kLimit, 16, kManyKeys);
    EXPECT_EQ(sixteen_workers.next(kLimit), 4u);

    AdaptiveDeleteChunkSize more_workers_than_keys{1000, 64};
    more_workers_than_keys.configureForWave(kLimit, 128, kManyKeys);
    EXPECT_EQ(more_workers_than_keys.next(kLimit), 1u);

    /// 100000 / 8 workers leaves the per-request limit as the cap.
    AdaptiveDeleteChunkSize large{1000, 100000};
    large.configureForWave(500, 8, kManyKeys);
    EXPECT_EQ(large.next(500), 500u);
    large.configureForWave(kLimit, 8, kManyKeys);
    EXPECT_EQ(large.next(kLimit), 1000u);
}

/// Trial rounds need at least 8 workers and a wave of four passes at the current size plus one round of trials.
TEST(CASGCAdaptiveDeleteChunkSize, FewWorkersOrASmallWaveRunNoRound)
{
    AdaptiveDeleteChunkSize size{8};
    Simulation sim(size, kBlobTrialMinWorkers - 1, perKeyUs([](size_t keys) { return 100'000 / keys; }));
    sim.run(10'000);
    EXPECT_EQ(sim.sizes, (std::vector<size_t>{8}));
    EXPECT_TRUE(sim.round_starts.empty());

    /// 48 workers at 8 keys, a larger size of 32: 4 * 48 * 8 + 4 * (32 + 1) keys.
    constexpr size_t threshold = 1668;
    AdaptiveDeleteChunkSize below{8};
    below.configureForWave(kLimit, 48, threshold);
    EXPECT_FALSE(below.take(kLimit, kAnyShare, threshold - 1).trial());
    EXPECT_FALSE(below.trialRunning());
    EXPECT_TRUE(below.take(kLimit, kAnyShare, threshold).trial());
    EXPECT_TRUE(below.trialRunning());

    /// Admission is decided at the start of a wave: a bad answer that lowers the size to 2 lowers the threshold to
    /// 4 * (48 * 2 + 8 + 1) keys, but only a later wave runs a round.
    constexpr size_t entry_count = 1000;
    AdaptiveDeleteChunkSize rejected{8};
    rejected.configureForWave(kLimit, 48, entry_count);
    rejected.onFailed(rejected.take(kLimit, kAnyShare, entry_count));
    ASSERT_EQ(rejected.next(kLimit), 2u);
    for (size_t i = 0; i < 100; ++i)
    {
        const AdaptiveDeleteChunkSize::ChunkParams chunk = rejected.take(kLimit, kAnyShare, entry_count);
        EXPECT_FALSE(chunk.trial()) << i;
        answer(rejected, chunk, 1000);
    }
    rejected.discardIncompleteChunkSizeComparison();
    rejected.configureForWave(kLimit, 48, entry_count);
    EXPECT_TRUE(rejected.take(kLimit, kAnyShare, entry_count).trial());
}

/// Each tried size has at most two requests in flight; the other workers stay at the current size.
TEST(CASGCAdaptiveDeleteChunkSize, AtMostTwoTrialRequestsInFlightPerTriedSize)
{
    AdaptiveDeleteChunkSize size{8};
    Simulation sim(size, 48, perKeyUs([](size_t keys) { return keys == 32 ? uint64_t{60'000} : 49'000; }));
    sim.run(5'000);
    EXPECT_EQ(sim.peak_trials_in_flight[AdaptiveDeleteChunkSize::Kind::TrialLarger], kBlobTrialWorkersPerSize);
    EXPECT_EQ(sim.peak_trials_in_flight[AdaptiveDeleteChunkSize::Kind::TrialSingle], kBlobTrialWorkersPerSize);
    EXPECT_EQ(sim.sizes, (std::vector<size_t>{8}));
}

/// Regular requests cut by the keys available or by the even split are no samples: the round waits for full regular
/// answers, however cheap the tried sizes were.
TEST(CASGCAdaptiveDeleteChunkSize, ShortAndEvenSplitRegularRequestsAreNoSamples)
{
    const RoundTimes times{.regular_us = 10'000, .larger_us = 5'000, .single_us = 20'000};
    for (const auto & [available, share] : {std::pair<size_t, size_t>{5, kAnyShare}, {kLimit, 5}})
    {
        SCOPED_TRACE(::testing::Message() << available << " " << share);
        AdaptiveDeleteChunkSize size = largeWave(8);
        for (size_t half = 0; half < 2; ++half)
            ASSERT_NO_FATAL_FAILURE(runHalfRound(size, times, 2, 8, available, share));
        EXPECT_TRUE(size.trialRunning());
        EXPECT_EQ(size.next(kLimit), 8u);
        for (size_t i = 0; i < kBlobTrialRegularSamples; ++i)
            answer(size, size.take(kLimit, kAnyShare, kManyKeys), times.regular_us);
        EXPECT_FALSE(size.trialRunning());
        EXPECT_EQ(size.next(kLimit), 32u);
    }
    AdaptiveDeleteChunkSize full = largeWave(8);
    ASSERT_NO_FATAL_FAILURE(runRound(full, times));
    EXPECT_EQ(full.next(kLimit), 32u);
}

/// Every trial of 32 at size 8 fails: ceiling 8, holds of 256, 1024 and 4096, and no request above 8 while a hold
/// lasts. Once 32 works it is adopted, and 256 clean regular requests above the old ceiling bring the hold back to 256.
TEST(CASGCAdaptiveDeleteChunkSize, FailedTrialsHoldLongerEachTimeUntilALargerSizeWorks)
{
    /// The limit leaves nothing larger to try at 32.
    constexpr size_t limit = 32;
    bool larger_fails = true;
    const StoreModel store = [&](const AdaptiveDeleteChunkSize::ChunkParams & chunk, size_t)
    {
        if (chunk.keys == 32)
            return larger_fails ? StoreAnswer{.elapsed_us = 1'000'000, .failed = true} : StoreAnswer{.elapsed_us = 32 * 30'000};
        return StoreAnswer{.elapsed_us = (chunk.keys == 1 ? 80'000 : 49'000) * chunk.keys};
    };
    AdaptiveDeleteChunkSize size{8};
    Simulation sim(size, 48, store, limit);
    std::vector<size_t> holds;
    while (holds.size() < 3)
    {
        const uint64_t lowerings = size.lowerings();
        sim.runUntil([&] { return size.lowerings() > lowerings; });
        if (size.lowerings() == lowerings)
            break;
        EXPECT_EQ(size.next(limit), 8u);
        EXPECT_EQ(size.ceiling(), 8u);
        holds.push_back(size.ceilingHold());
        const size_t hold_started = sim.taken.size();
        sim.runUntil([&] { return size.ceiling() == 0; });
        for (size_t i = hold_started; i < sim.taken.size(); ++i)
            EXPECT_LE(sim.taken[i].keys, 8u) << "request " << i << " during a hold";
    }
    EXPECT_EQ(holds, (std::vector<size_t>{256, 1024, 4096}));
    EXPECT_EQ(size.nextHold(), kBlobChunkCeilingHoldMax);

    larger_fails = false;
    sim.runUntil([&] { return size.next(limit) == 32; });
    sim.runUntil([&] { return size.nextHold() == kBlobChunkCeilingHoldMin; }, 2 * kBlobChunkCeilingHoldMin);
    EXPECT_EQ(size.lowerings(), 3u);
}

/// A bad answer of a regular request of `n` keys with no move before it lowers the size and the ceiling to `n / 4`.
TEST(CASGCAdaptiveDeleteChunkSize, BadAnswerLowersTheSizeToAQuarterOfTheRequest)
{
    {
        AdaptiveDeleteChunkSize size{64};
        size.configureForWave(kLimit, 4, kManyKeys);
        size.onAnswered(size.take(kLimit, kAnyShare, kManyKeys), millis(kTimeoutMs / 2 + 1), kTimeoutMs);
        EXPECT_EQ(size.next(kLimit), 16u);
        EXPECT_EQ(size.ceiling(), 16u);
    }
    {
        AdaptiveDeleteChunkSize size{64};
        size.configureForWave(kLimit, 4, kManyKeys);
        size.onAnswered(size.take(kLimit, kAnyShare, kManyKeys), millis(kTimeoutMs / 2), kTimeoutMs);
        EXPECT_EQ(size.next(kLimit), 64u) << "exactly half the attempt timeout is not bad";
        EXPECT_EQ(size.ceiling(), 0u);
    }
    {
        AdaptiveDeleteChunkSize size{64};
        size.configureForWave(kLimit, 4, kManyKeys);
        EXPECT_EQ(size.onFailed(size.take(kLimit, kAnyShare, kManyKeys)), 32u) << "its keys go back at most half at a time";
        EXPECT_EQ(size.next(kLimit), 16u);
        EXPECT_EQ(size.ceiling(), 16u);
    }
    {
        AdaptiveDeleteChunkSize size{64};
        size.configureForWave(kLimit, 4, kManyKeys);
        size.onPartlyAnswered(size.take(kLimit, kAnyShare, kManyKeys));
        EXPECT_EQ(size.next(kLimit), 16u);
        EXPECT_EQ(size.ceiling(), 16u);
    }
    {
        /// A request cut to 10 keys lowers to a quarter of its own keys.
        AdaptiveDeleteChunkSize size{64};
        size.configureForWave(kLimit, 4, kManyKeys);
        size.onFailed(size.take(10, kAnyShare, kManyKeys));
        EXPECT_EQ(size.next(kLimit), 2u);
        EXPECT_EQ(size.ceiling(), 2u);
    }
    {
        AdaptiveDeleteChunkSize size{1};
        size.configureForWave(kLimit, 4, kManyKeys);
        size.onAnswered(size.take(kLimit, kAnyShare, kManyKeys), millis(kTimeoutMs / 2 + 1), kTimeoutMs);
        EXPECT_EQ(size.next(kLimit), 1u);
        EXPECT_EQ(size.ceiling(), 1u);
        EXPECT_EQ(size.lowerings(), 1u);
    }
}

/// Without trial rounds the end of a hold sends one request of the configured size while the other workers keep the
/// lowered size. A store that refuses it costs one bad request per hold, and the next hold is longer.
TEST(CASGCAdaptiveDeleteChunkSize, WaveWithoutTrialsGoesBackToTheConfiguredSizeAfterTheHold)
{
    AdaptiveDeleteChunkSize size{8};
    Simulation sim(size, 4, [](const AdaptiveDeleteChunkSize::ChunkParams & chunk, size_t)
    {
        return chunk.keys == 8 ? StoreAnswer{.elapsed_us = 3'000'000} : StoreAnswer{.elapsed_us = 10'000 * chunk.keys};
    });
    sim.runUntil([&] { return size.lowerings() == 1; });
    EXPECT_EQ(size.next(kLimit), 2u);
    EXPECT_EQ(size.ceiling(), 2u);
    for (const size_t hold : {4 * kBlobChunkCeilingHoldMin, kBlobChunkCeilingHoldMax})
    {
        const size_t hold_started = sim.taken.size();
        const uint64_t lowerings = size.lowerings();
        sim.runUntil([&] { return size.lowerings() > lowerings; });
        size_t of_eight = 0;
        for (size_t i = hold_started; i < sim.taken.size(); ++i)
            of_eight += sim.taken[i].keys == 8;
        EXPECT_EQ(of_eight, 1u) << "one request of the configured size per hold";
        EXPECT_EQ(sim.last_ended.keys, 8u);
        EXPECT_EQ(size.ceilingHold(), hold);
    }
    EXPECT_TRUE(sim.round_starts.empty());
    EXPECT_EQ(sim.sizes, (std::vector<size_t>{8, 2}));
}

/// The configured size comes back only when its one request after the hold is answered well; the other workers keep the
/// lowered size until then.
TEST(CASGCAdaptiveDeleteChunkSize, ConfiguredSizeComesBackOnlyAfterItsRequestAnswersWell)
{
    AdaptiveDeleteChunkSize size{8};
    size.configureForWave(kLimit, 4, kManyKeys);
    size.onAnswered(size.take(kLimit, kAnyShare, kManyKeys), millis(kTimeoutMs / 2 + 1), kTimeoutMs);
    ASSERT_EQ(size.ceiling(), 2u);
    for (size_t i = 0; i < kBlobChunkCeilingHoldMin; ++i)
        answer(size, size.take(kLimit, kAnyShare, kManyKeys), 1000);
    ASSERT_EQ(size.ceiling(), 0u);

    const AdaptiveDeleteChunkSize::ChunkParams recovery = size.take(kLimit, kAnyShare, kManyKeys);
    EXPECT_EQ(recovery.keys, 8u);
    for (size_t i = 0; i < 3; ++i)
    {
        const AdaptiveDeleteChunkSize::ChunkParams other = size.take(kLimit, kAnyShare, kManyKeys);
        EXPECT_EQ(other.keys, 2u) << i;
        answer(size, other, 1000);
    }
    EXPECT_EQ(size.next(kLimit), 2u);
    answer(size, recovery, 1000);
    EXPECT_EQ(size.next(kLimit), 8u);
    EXPECT_EQ(size.take(kLimit, kAnyShare, kManyKeys).keys, 8u);
}

/// Four workers. The first request of 8 keys fails on a transient fault: size and ceiling 2. When the hold ends, the
/// recovery request of 8 keys is refused for good while requests of 2 keys work. The refusal is no bad answer, and the
/// next recovery request waits for the end of a full hold of the current length: one recovery request per hold.
TEST(CASGCAdaptiveDeleteChunkSize, RecoveryRequestRefusedForGoodWaitsForTheNextHold)
{
    AdaptiveDeleteChunkSize size{8};
    Simulation sim(size, 4, [](const AdaptiveDeleteChunkSize::ChunkParams & chunk, size_t)
    {
        if (chunk.keys != 8)
            return StoreAnswer{.elapsed_us = 10'000 * chunk.keys};
        if (chunk.kind == AdaptiveDeleteChunkSize::Kind::Recovery)
            return StoreAnswer{.elapsed_us = 10'000, .abandoned = true};
        return StoreAnswer{.elapsed_us = 10'000, .failed = true};
    });
    sim.runUntil([&] { return size.lowerings() == 1; });
    ASSERT_EQ(size.next(kLimit), 2u);
    const size_t hold_length = size.nextHold();
    ASSERT_EQ(hold_length, 4 * kBlobChunkCeilingHoldMin);
    sim.runUntil([&] { return size.ceiling() == 0; });

    const auto recoveries = [&](size_t from)
    {
        return static_cast<size_t>(std::count_if(sim.taken.begin() + static_cast<std::ptrdiff_t>(from), sim.taken.end(),
            [](const AdaptiveDeleteChunkSize::ChunkParams & chunk) { return chunk.kind == AdaptiveDeleteChunkSize::Kind::Recovery; }));
    };
    for (size_t hold = 0; hold < 3; ++hold)
    {
        SCOPED_TRACE(hold);
        const size_t hold_ended = sim.taken.size();
        sim.runUntil([&] { return sim.last_ended.kind == AdaptiveDeleteChunkSize::Kind::Recovery; });
        EXPECT_EQ(size.ceilingHold(), hold_length) << "a full hold of the current length, not a longer one";
        EXPECT_EQ(size.nextHold(), hold_length);
        sim.runUntil([&] { return size.ceilingHold() == 0; }, 2 * hold_length);
        EXPECT_EQ(recoveries(hold_ended), 1u);
    }
    EXPECT_EQ(size.lowerings(), 1u) << "a refusal is no bad answer";
    EXPECT_EQ(size.next(kLimit), 2u);
    EXPECT_EQ(size.ceiling(), 0u);
}

/// A recovery request taken before a change of the size answers after it: its answer publishes nothing and its end
/// starts no wait. The end of the hold that the change started makes the next recovery request due.
TEST(CASGCAdaptiveDeleteChunkSize, StaleRecoveryRequestChangesNothing)
{
    for (const bool abandoned : {false, true})
    {
        SCOPED_TRACE(abandoned);
        AdaptiveDeleteChunkSize size{8};
        size.configureForWave(kLimit, 4, kManyKeys);
        size.onFailed(size.take(kLimit, kAnyShare, kManyKeys));
        ASSERT_EQ(size.next(kLimit), 2u);
        for (size_t i = 0; i < kBlobChunkCeilingHoldMin; ++i)
            answer(size, size.take(kLimit, kAnyShare, kManyKeys), 1000);
        ASSERT_EQ(size.ceiling(), 0u);

        const AdaptiveDeleteChunkSize::ChunkParams recovery = size.take(kLimit, kAnyShare, kManyKeys);
        ASSERT_EQ(recovery.kind, AdaptiveDeleteChunkSize::Kind::Recovery);
        size.onFailed(size.take(kLimit, kAnyShare, kManyKeys));
        ASSERT_EQ(size.next(kLimit), 1u);
        const size_t hold = size.ceilingHold();
        ASSERT_EQ(hold, 4 * kBlobChunkCeilingHoldMin);
        if (abandoned)
            size.onAbandoned(recovery);
        else
            answer(size, recovery, 1000);
        EXPECT_EQ(size.next(kLimit), 1u);
        EXPECT_EQ(size.ceiling(), 1u);
        EXPECT_EQ(size.ceilingHold(), hold);

        for (size_t i = 0; i < hold; ++i)
        {
            const AdaptiveDeleteChunkSize::ChunkParams chunk = size.take(kLimit, kAnyShare, kManyKeys);
            ASSERT_EQ(chunk.kind, AdaptiveDeleteChunkSize::Kind::Regular) << i;
            answer(size, chunk, 1000);
        }
        const AdaptiveDeleteChunkSize::ChunkParams next_recovery = size.take(kLimit, kAnyShare, kManyKeys);
        EXPECT_EQ(next_recovery.kind, AdaptiveDeleteChunkSize::Kind::Recovery);
        EXPECT_EQ(next_recovery.keys, 8u);
    }
}

/// A recovery request bounded by the wave below the configured size publishes the size it sent: a later wave with a
/// higher bound does not send the configured size untested.
TEST(CASGCAdaptiveDeleteChunkSize, RecoveryPublishesTheSizeItSent)
{
    AdaptiveDeleteChunkSize size{64};
    size.configureForWave(/*limit=*/16, 4, kManyKeys);
    size.onFailed(size.take(16, kAnyShare, kManyKeys));
    ASSERT_EQ(size.next(16), 4u);
    for (size_t i = 0; i < kBlobChunkCeilingHoldMin; ++i)
        answer(size, size.take(16, kAnyShare, kManyKeys), 1000);
    const AdaptiveDeleteChunkSize::ChunkParams recovery = size.take(16, kAnyShare, kManyKeys);
    ASSERT_EQ(recovery.kind, AdaptiveDeleteChunkSize::Kind::Recovery);
    ASSERT_EQ(recovery.keys, 16u);
    answer(size, recovery, 1000);
    size.discardIncompleteChunkSizeComparison();

    size.configureForWave(kLimit, 4, kManyKeys);
    EXPECT_EQ(size.next(kLimit), 16u);
}

/// The size, the ceiling and the hold outlive a wave; a running round does not, and its late answers count in no later
/// round.
TEST(CASGCAdaptiveDeleteChunkSize, StateOutlivesTheWaveAndTheRoundDoesNot)
{
    AdaptiveDeleteChunkSize size{64};
    size.configureForWave(kLimit, 4, kManyKeys);
    size.onFailed(size.take(kLimit, kAnyShare, kManyKeys));
    answer(size, size.take(kLimit, kAnyShare, kManyKeys), 1000);
    size.discardIncompleteChunkSizeComparison();
    size.configureForWave(kLimit, 4, kManyKeys);
    EXPECT_EQ(size.next(kLimit), 16u);
    EXPECT_EQ(size.ceiling(), 16u);
    EXPECT_EQ(size.ceilingHold(), kBlobChunkCeilingHoldMin - 1);

    /// The cancelled round has samples: dear regular answers and one cheap answer per tried size.
    AdaptiveDeleteChunkSize trials = largeWave(8);
    std::vector<AdaptiveDeleteChunkSize::ChunkParams> old_round;
    for (size_t i = 0; i < 4; ++i)
        old_round.push_back(trials.take(kLimit, kAnyShare, kManyKeys));
    for (size_t i = 0; i < 8; ++i)
        answer(trials, trials.take(kLimit, kAnyShare, kManyKeys), 100'000);
    answer(trials, old_round[0], 1);
    answer(trials, old_round[1], 1);
    ASSERT_TRUE(trials.trialRunning());
    const AdaptiveDeleteChunkSize::ChunkParams old_larger = old_round[2];
    const AdaptiveDeleteChunkSize::ChunkParams old_single = old_round[3];
    ASSERT_EQ(old_larger.kind, AdaptiveDeleteChunkSize::Kind::TrialLarger);
    ASSERT_EQ(old_single.kind, AdaptiveDeleteChunkSize::Kind::TrialSingle);
    trials.discardIncompleteChunkSizeComparison();
    EXPECT_FALSE(trials.trialRunning());
    trials.configureForWave(kLimit, 48, kManyKeys);
    /// Three answers per tried size in the new round; with the answers of the old round as samples, the round would
    /// have its four and a verdict.
    std::vector<AdaptiveDeleteChunkSize::ChunkParams> new_round;
    for (size_t i = 0; i < 2; ++i)
    {
        new_round.push_back(trials.take(kLimit, kAnyShare, kManyKeys));
        ASSERT_TRUE(new_round.back().trial()) << i;
    }
    for (size_t i = 0; i < 8; ++i)
        answer(trials, trials.take(kLimit, kAnyShare, kManyKeys), 10'000);
    answer(trials, old_larger, 1);
    answer(trials, old_single, 1);
    for (size_t pass = 0; pass < 2; ++pass)
    {
        for (size_t i = 0; i < 2; ++i)
        {
            new_round.push_back(trials.take(kLimit, kAnyShare, kManyKeys));
            ASSERT_TRUE(new_round.back().trial()) << pass << " " << i;
        }
        for (size_t i = new_round.size() - 2; i < new_round.size(); ++i)
            answer(trials, new_round[i], 20'000);
    }
    for (size_t i = 0; i < 2; ++i)
        answer(trials, new_round[i], 20'000);
    EXPECT_TRUE(trials.trialRunning()) << "three answers per tried size so far";
    EXPECT_EQ(trials.next(kLimit), 8u);

    /// The fourth answers end the round. With the regular answers of the old round, the regular time per key would be
    /// 55 ms and 32 keys at 20 ms would win.
    for (size_t i = 0; i < 2; ++i)
    {
        const AdaptiveDeleteChunkSize::ChunkParams chunk = trials.take(kLimit, kAnyShare, kManyKeys);
        ASSERT_TRUE(chunk.trial()) << i;
        answer(trials, chunk, 20'000);
    }
    EXPECT_FALSE(trials.trialRunning());
    EXPECT_EQ(trials.next(kLimit), 8u);
}

/// `cas_gc_bulk_delete_chunk_keys = 1`: one key per request, no round, and no answer sets a ceiling.
TEST(CASGCAdaptiveDeleteChunkSize, SingleKeyLimitLearnsNothing)
{
    AdaptiveDeleteChunkSize size{8};
    size.configureForWave(1, 48, kManyKeys);
    for (size_t i = 0; i < 1000; ++i)
    {
        const AdaptiveDeleteChunkSize::ChunkParams chunk = size.take(kLimit, kAnyShare, kManyKeys);
        ASSERT_FALSE(chunk.trial());
        ASSERT_EQ(chunk.keys, 1u);
        if (i % 3 == 0)
            size.onFailed(chunk);
        else
            size.onAnswered(chunk, millis(i % 3 == 1 ? kTimeoutMs : 1), kTimeoutMs);
    }
    EXPECT_EQ(size.next(1), 1u);
    EXPECT_EQ(size.ceiling(), 0u);
    EXPECT_EQ(size.lowerings(), 0u);
}

/// A hold from a wave with a higher limit still counts down at a limit of one key: one answer in time ends it.
TEST(CASGCAdaptiveDeleteChunkSize, SingleKeyLimitStillEndsAHoldFromAnEarlierWave)
{
    AdaptiveDeleteChunkSize size{8};
    size.configureForWave(kLimit, 4, kManyKeys);
    size.onFailed(size.take(kLimit, kAnyShare, kManyKeys));
    ASSERT_EQ(size.ceiling(), 2u);
    ASSERT_NO_FATAL_FAILURE(answerRegular(size, kBlobChunkCeilingHoldMin - 1));
    ASSERT_EQ(size.ceilingHold(), 1u);
    size.discardIncompleteChunkSizeComparison();

    size.configureForWave(1, 48, kManyKeys);
    answer(size, size.take(kLimit, kAnyShare, kManyKeys), 1000);
    EXPECT_EQ(size.ceiling(), 0u);
    EXPECT_EQ(size.ceilingHold(), 0u);
    size.onFailed(size.take(kLimit, kAnyShare, kManyKeys));
    EXPECT_EQ(size.ceiling(), 0u);
    EXPECT_EQ(size.lowerings(), 1u);
}

/// A failed trial request ends its round while the other trial request of that size is still in flight. That request
/// keeps its slot: when the hold ends and a new round tries the same size, one more request of it goes out, not two.
TEST(CASGCAdaptiveDeleteChunkSize, TrialRequestOfACancelledRoundKeepsItsSlot)
{
    AdaptiveDeleteChunkSize size = largeWave(8);
    const AdaptiveDeleteChunkSize::ChunkParams larger_one = size.take(kLimit, kAnyShare, kManyKeys);
    const AdaptiveDeleteChunkSize::ChunkParams single_one = size.take(kLimit, kAnyShare, kManyKeys);
    const AdaptiveDeleteChunkSize::ChunkParams larger_two = size.take(kLimit, kAnyShare, kManyKeys);
    const AdaptiveDeleteChunkSize::ChunkParams single_two = size.take(kLimit, kAnyShare, kManyKeys);
    ASSERT_EQ(larger_one.kind, AdaptiveDeleteChunkSize::Kind::TrialLarger);
    ASSERT_EQ(larger_two.kind, AdaptiveDeleteChunkSize::Kind::TrialLarger);
    size.onFailed(larger_one);
    ASSERT_FALSE(size.trialRunning());
    answer(size, single_one, 1000);
    answer(size, single_two, 1000);
    for (size_t i = 0; i < kBlobChunkCeilingHoldMin; ++i)
        answer(size, size.take(kLimit, kAnyShare, kManyKeys), 10'000);
    ASSERT_EQ(size.ceiling(), 0u);

    std::vector<AdaptiveDeleteChunkSize::ChunkParams> new_larger;
    for (size_t i = 0; i < 8; ++i)
        if (const AdaptiveDeleteChunkSize::ChunkParams chunk = size.take(kLimit, kAnyShare, kManyKeys);
            chunk.kind == AdaptiveDeleteChunkSize::Kind::TrialLarger)
            new_larger.push_back(chunk);
    ASSERT_TRUE(size.trialRunning());
    EXPECT_EQ(new_larger.size(), 1u) << "the request of the old round still holds a slot";
    answer(size, larger_two, 1000);
    EXPECT_EQ(size.take(kLimit, kAnyShare, kManyKeys).kind, AdaptiveDeleteChunkSize::Kind::TrialLarger) << "its answer frees the slot";
}

/// A hold that ends while a round runs ends the round: the answers of its trial requests, taken under the ceiling, are
/// no samples of the sizes the end of the hold allows.
TEST(CASGCAdaptiveDeleteChunkSize, EndOfAHoldEndsTheRunningRound)
{
    AdaptiveDeleteChunkSize size = largeWave(8);
    std::vector<AdaptiveDeleteChunkSize::ChunkParams> first_round;
    for (size_t i = 0; i < 4; ++i)
        first_round.push_back(size.take(kLimit, kAnyShare, kManyKeys));
    size.onAnswered(size.take(kLimit, kAnyShare, kManyKeys), millis(kTimeoutMs / 2 + 1), kTimeoutMs);
    ASSERT_EQ(size.next(kLimit), 2u);
    ASSERT_EQ(size.ceiling(), 2u);
    for (const AdaptiveDeleteChunkSize::ChunkParams & chunk : first_round)
        answer(size, chunk, 1000);

    /// At 2 with a ceiling of 2 the round tries single deletes only.
    const AdaptiveDeleteChunkSize::ChunkParams single_one = size.take(kLimit, kAnyShare, kManyKeys);
    const AdaptiveDeleteChunkSize::ChunkParams single_two = size.take(kLimit, kAnyShare, kManyKeys);
    ASSERT_EQ(single_one.kind, AdaptiveDeleteChunkSize::Kind::TrialSingle);
    ASSERT_EQ(single_two.kind, AdaptiveDeleteChunkSize::Kind::TrialSingle);
    for (size_t i = 0; i + 1 < kBlobChunkCeilingHoldMin; ++i)
        answer(size, size.take(kLimit, kAnyShare, kManyKeys), 10'000);
    ASSERT_TRUE(size.trialRunning());
    answer(size, size.take(kLimit, kAnyShare, kManyKeys), 10'000);
    EXPECT_EQ(size.ceiling(), 0u);
    EXPECT_FALSE(size.trialRunning());
    answer(size, single_one, 1);
    answer(size, single_two, 1);
    EXPECT_EQ(size.next(kLimit), 2u);
}

/// A ceiling set in a wave whose bound is one key holds in a later wave with fewer workers, where the size alone would
/// allow eight.
TEST(CASGCAdaptiveDeleteChunkSize, CeilingHoldsInALaterWaveWithMoreKeysPerWorker)
{
    AdaptiveDeleteChunkSize size{8};
    size.configureForWave(kLimit, 4000, kManyKeys);
    const AdaptiveDeleteChunkSize::ChunkParams chunk = size.take(kLimit, kAnyShare, kManyKeys);
    ASSERT_EQ(chunk.keys, 1u);
    size.onAnswered(chunk, millis(kTimeoutMs / 2 + 1), kTimeoutMs);
    ASSERT_EQ(size.ceiling(), 1u);
    size.discardIncompleteChunkSizeComparison();

    size.configureForWave(kLimit, 48, kManyKeys);
    EXPECT_EQ(size.next(kLimit), 1u);
    for (size_t i = 0; i < 100; ++i)
    {
        const AdaptiveDeleteChunkSize::ChunkParams next = size.take(kLimit, kAnyShare, kManyKeys);
        EXPECT_EQ(next.keys, 1u) << i;
        answer(size, next, 1000);
    }
    EXPECT_EQ(size.ceiling(), 1u);
}

/// The hold length goes back to 256 on the 256th clean regular answer above the old ceiling, not one earlier.
TEST(CASGCAdaptiveDeleteChunkSize, HoldLengthResetsOnThe256thCleanAnswerAboveTheOldCeiling)
{
    AdaptiveDeleteChunkSize size{8};
    size.configureForWave(kLimit, 4, kManyKeys);
    size.onAnswered(size.take(kLimit, kAnyShare, kManyKeys), millis(kTimeoutMs / 2 + 1), kTimeoutMs);
    ASSERT_EQ(size.nextHold(), 4 * kBlobChunkCeilingHoldMin);
    for (size_t i = 0; i < kBlobChunkCeilingHoldMin; ++i)
        answer(size, size.take(kLimit, kAnyShare, kManyKeys), 1000);
    const AdaptiveDeleteChunkSize::ChunkParams recovery = size.take(kLimit, kAnyShare, kManyKeys);
    ASSERT_EQ(recovery.keys, 8u);
    answer(size, recovery, 1000);
    ASSERT_EQ(size.next(kLimit), 8u);

    for (size_t i = 0; i + 1 < kBlobChunkCeilingHoldMin; ++i)
        answer(size, size.take(kLimit, kAnyShare, kManyKeys), 1000);
    EXPECT_EQ(size.nextHold(), 4 * kBlobChunkCeilingHoldMin) << "after 255";
    answer(size, size.take(kLimit, kAnyShare, kManyKeys), 1000);
    EXPECT_EQ(size.nextHold(), kBlobChunkCeilingHoldMin) << "after 256";
}

/// Every full regular answer of the round is a sample, not only the first eight: eight more regular answers at three
/// times the cost raise the regular time per key from 10 to 20 ms, and a larger size at 12 ms wins.
TEST(CASGCAdaptiveDeleteChunkSize, RegularAnswersAfterTheFirstEightCountInTheVerdict)
{
    for (const bool dear_answers : {false, true})
    {
        SCOPED_TRACE(dear_answers);
        AdaptiveDeleteChunkSize size = largeWave(8);
        for (size_t half = 0; half < 2; ++half)
        {
            std::vector<AdaptiveDeleteChunkSize::ChunkParams> trials;
            for (size_t i = 0; i < 4; ++i)
                trials.push_back(size.take(kLimit, kAnyShare, kManyKeys));
            for (size_t i = 0; i < 8; ++i)
                answer(size, size.take(kLimit, kAnyShare, kManyKeys), 10'000);
            if (dear_answers)
                for (size_t i = 0; i < 8; ++i)
                    answer(size, size.take(kLimit, kAnyShare, kManyKeys), 30'000);
            for (const AdaptiveDeleteChunkSize::ChunkParams & chunk : trials)
                answer(size, chunk, chunk.kind == AdaptiveDeleteChunkSize::Kind::TrialLarger ? 12'000 : 50'000);
        }
        EXPECT_FALSE(size.trialRunning());
        EXPECT_EQ(size.next(kLimit), dear_answers ? 32u : 8u);
    }
}

/// A sample counts at most 2^40 microseconds. Sixteen regular answers of 8 keys take 2^40 microseconds each, four
/// answers of 32 keys 2^43 each, and single deletes 2^62 each. Capped, 32 keys cost a quarter of the regular time per
/// key and win; uncapped, they would cost twice as much and lose. The single deletes lose either way, and their sums do
/// not wrap.
TEST(CASGCAdaptiveDeleteChunkSize, RoundSumsStayExactWithEachSampleCappedAt2Pow40Microseconds)
{
    constexpr uint64_t no_timeout = std::numeric_limits<uint64_t>::max();
    const auto us = [](int shift) { return std::chrono::microseconds(int64_t{1} << shift); };
    AdaptiveDeleteChunkSize size = largeWave(8);
    for (size_t half = 0; half < 2; ++half)
    {
        std::vector<AdaptiveDeleteChunkSize::ChunkParams> trials;
        for (size_t i = 0; i < 4; ++i)
            trials.push_back(size.take(kLimit, kAnyShare, kManyKeys));
        for (size_t i = 0; i < 8; ++i)
            size.onAnswered(size.take(kLimit, kAnyShare, kManyKeys), us(40), no_timeout);
        for (const AdaptiveDeleteChunkSize::ChunkParams & chunk : trials)
            size.onAnswered(chunk, chunk.kind == AdaptiveDeleteChunkSize::Kind::TrialLarger ? us(43) : us(62), no_timeout);
    }
    EXPECT_FALSE(size.trialRunning());
    EXPECT_EQ(size.next(kLimit), 32u);
}

/// Requests of several keys cost 5 ms per key while the store holds few keys and 20 ms when every worker sends them;
/// single deletes cost 10 ms. A trial of 4 keys beside single deletes wins, then single deletes beside requests of 4 win.
/// A verdict that undoes the last move waits for the pause, so the size changes at most once per 256 regular answers
/// instead of every round.
TEST(CASGCAdaptiveDeleteChunkSize, SizeCheapOnlyForTwoTrialWorkersDoesNotFlipEveryRound)
{
    AdaptiveDeleteChunkSize size{1};
    Simulation sim(size, 48, [](const AdaptiveDeleteChunkSize::ChunkParams & chunk, size_t keys_in_flight)
    {
        if (chunk.keys == 1)
            return StoreAnswer{.elapsed_us = 10'000};
        return StoreAnswer{.elapsed_us = (keys_in_flight > 100 ? uint64_t{20'000} : 5'000) * chunk.keys};
    });
    sim.run(20'000);
    ASSERT_GE(sim.sizes.size(), 3u) << "the size moves both ways";
    for (size_t i = 1; i < sim.changes_at.size(); ++i)
        EXPECT_GE(sim.changes_at[i] - sim.changes_at[i - 1], kBlobTrialPause) << "change " << i;
}

/// Requests of 4 keys cost 5 ms per key and of 16 keys 3.5 ms while the store holds at most 600 keys; above that, 6 and
/// 20 ms. Single deletes cost 10 ms. At 1 a trial of 4 wins, at 4 a trial of 16, and at 16 single deletes, so no verdict
/// goes back to the size the last one moved from. A verdict that moves the size the other way than the last one waits
/// for 256 regular answers after it.
TEST(CASGCAdaptiveDeleteChunkSize, SizeCyclingThroughThreeSizesTurnsOnlyAfterThePause)
{
    AdaptiveDeleteChunkSize size{1};
    Simulation sim(size, 48, [](const AdaptiveDeleteChunkSize::ChunkParams & chunk, size_t keys_in_flight)
    {
        if (chunk.keys == 1)
            return StoreAnswer{.elapsed_us = 10'000};
        const bool heavy = keys_in_flight > 600;
        const uint64_t us_per_key = chunk.keys >= 16 ? (heavy ? 20'000 : 3'500) : (heavy ? 6'000 : 5'000);
        return StoreAnswer{.elapsed_us = us_per_key * chunk.keys};
    });
    sim.run(50'000);
    /// `sizes` starts with the initial size, so `changes_at[i - 1]` is when the size became `sizes[i]`.
    size_t turns = 0;
    for (size_t i = 2; i < sim.sizes.size(); ++i)
    {
        const bool up = sim.sizes[i] > sim.sizes[i - 1];
        const bool last_up = sim.sizes[i - 1] > sim.sizes[i - 2];
        if (up == last_up)
            continue;
        ++turns;
        EXPECT_GE(sim.changes_at[i - 1] - sim.changes_at[i - 2], kBlobTrialPause)
            << "change " << i << " from " << sim.sizes[i - 1] << " to " << sim.sizes[i];
    }
    EXPECT_GE(turns, 10u) << "the size goes on moving up and down";
}

/// The end of a hold changes only the ceiling: a verdict still may not move the size back until 256 regular answers
/// after the last move. Under a ceiling of 16 the size moves 16, 1, 4; the hold ends 92 regular answers after the move to
/// 4, and single deletes that win right after it do not move the size back.
TEST(CASGCAdaptiveDeleteChunkSize, EndOfAHoldKeepsTheReversalGuard)
{
    const RoundTimes singles_win{.regular_us = 10'000, .larger_us = 20'000, .single_us = 5'000};
    const RoundTimes larger_wins{.regular_us = 10'000, .larger_us = 5'000, .single_us = 20'000};
    AdaptiveDeleteChunkSize size{64};
    /// A failed request of 64 keys, then a failed recovery request: size and ceiling 16, held for 1024 answers.
    size.configureForWave(kLimit, 4, kManyKeys);
    size.onFailed(size.take(kLimit, kAnyShare, kManyKeys));
    ASSERT_NO_FATAL_FAILURE(answerRegular(size, kBlobChunkCeilingHoldMin));
    const AdaptiveDeleteChunkSize::ChunkParams recovery = size.take(kLimit, kAnyShare, kManyKeys);
    ASSERT_EQ(recovery.kind, AdaptiveDeleteChunkSize::Kind::Recovery);
    size.onFailed(recovery);
    ASSERT_EQ(size.next(kLimit), 16u);
    ASSERT_EQ(size.ceiling(), 16u);
    ASSERT_EQ(size.ceilingHold(), 4 * kBlobChunkCeilingHoldMin);
    size.discardIncompleteChunkSizeComparison();

    size.configureForWave(kLimit, 48, kManyKeys);
    ASSERT_NO_FATAL_FAILURE(driveUntil(size, singles_win, [&] { return size.next(kLimit) == 1; }));
    size.discardIncompleteChunkSizeComparison();
    size.configureForWave(kLimit, 4, kManyKeys);
    ASSERT_NO_FATAL_FAILURE(answerRegular(size, size.ceilingHold() - 100));
    size.discardIncompleteChunkSizeComparison();

    size.configureForWave(kLimit, 48, kManyKeys);
    ASSERT_NO_FATAL_FAILURE(driveUntil(size, larger_wins, [&] { return size.next(kLimit) == 4; }));
    ASSERT_EQ(size.ceiling(), 16u);
    const size_t hold = size.ceilingHold();
    ASSERT_GT(hold, 1u);
    size.discardIncompleteChunkSizeComparison();
    size.configureForWave(kLimit, 4, kManyKeys);
    ASSERT_NO_FATAL_FAILURE(answerRegular(size, hold - 1));
    ASSERT_EQ(size.ceilingHold(), 1u);
    size.discardIncompleteChunkSizeComparison();

    size.configureForWave(kLimit, 48, kManyKeys);
    ASSERT_NO_FATAL_FAILURE(driveUntil(size, singles_win, [&] { return size.ceiling() == 0; }));
    ASSERT_FALSE(size.trialRunning());
    ASSERT_NO_FATAL_FAILURE(driveUntil(size, singles_win, [&] { return size.trialRunning(); }));
    ASSERT_NO_FATAL_FAILURE(driveUntil(size, singles_win, [&] { return !size.trialRunning(); }));
    EXPECT_EQ(size.next(kLimit), 4u);
}

/// A pause after a round that moved nothing outlives the wave: 128 regular answers in one wave and 128 in the next start
/// the next round.
TEST(CASGCAdaptiveDeleteChunkSize, PausePartlyCountedInOneWaveGoesOnInTheNext)
{
    AdaptiveDeleteChunkSize size = largeWave(8);
    ASSERT_NO_FATAL_FAILURE(runRound(size, {.regular_us = 10'000, .larger_us = 20'000, .single_us = 20'000}));
    ASSERT_EQ(size.next(kLimit), 8u);
    for (size_t wave = 0; wave < 2; ++wave)
    {
        if (wave)
        {
            size.discardIncompleteChunkSizeComparison();
            size.configureForWave(kLimit, 48, kManyKeys);
        }
        for (size_t i = 0; i < kBlobTrialPause / 2; ++i)
        {
            const AdaptiveDeleteChunkSize::ChunkParams chunk = size.take(kLimit, kAnyShare, kManyKeys);
            ASSERT_FALSE(chunk.trial()) << wave << " " << i;
            answer(size, chunk, 10'000);
        }
    }
    EXPECT_TRUE(size.take(kLimit, kAnyShare, kManyKeys).trial());
}

/// A trial request that ends without an answer about the size frees its slot and its place in the round.
TEST(CASGCAdaptiveDeleteChunkSize, AbandonedTrialRequestFreesItsSlot)
{
    AdaptiveDeleteChunkSize size = largeWave(8);
    std::vector<AdaptiveDeleteChunkSize::ChunkParams> trials;
    for (size_t i = 0; i < 4; ++i)
        trials.push_back(size.take(kLimit, kAnyShare, kManyKeys));
    ASSERT_FALSE(size.take(kLimit, kAnyShare, kManyKeys).trial()) << "both tried sizes have two requests in flight";
    ASSERT_EQ(trials[0].kind, AdaptiveDeleteChunkSize::Kind::TrialLarger);
    size.onAbandoned(trials[0]);
    const AdaptiveDeleteChunkSize::ChunkParams again = size.take(kLimit, kAnyShare, kManyKeys);
    EXPECT_EQ(again.kind, AdaptiveDeleteChunkSize::Kind::TrialLarger);
    EXPECT_TRUE(size.trialRunning());
    EXPECT_EQ(size.ceiling(), 0u);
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

/// The kind of the chunk this worker thread took last, so the store knows which request it answers.
thread_local AdaptiveDeleteChunkSize::Kind chunk_kind_on_this_thread = AdaptiveDeleteChunkSize::Kind::Regular;
/// This worker thread took a recovery chunk whose request has not reached the store yet.
thread_local bool recovery_unsent_on_this_thread = false;

/// With `hold_others`, a regular request waits at the store while a trial request is open or a taken recovery request
/// has not reached the store. Otherwise a worker descheduled after taking such a chunk lets the others send thousands of
/// requests before it, though the virtual clock times it as fast: a trial round outlives the wave, and a recovery
/// request arrives after the last regular one. A store callback that makes a trial request wait for regular ones must
/// leave `hold_others` off, or the two wait for each other.
class RequestOrderGate
{
public:
    std::atomic<bool> hold_others{false};

    void onChunk(const AdaptiveDeleteChunkSize::ChunkParams & chunk, bool ended)
    {
        std::lock_guard lock(mutex);
        if (ended)
        {
            markSent();
            open_trials -= chunk.trial();
        }
        else
        {
            chunk_kind_on_this_thread = chunk.kind;
            recovery_unsent_on_this_thread = chunk.kind == AdaptiveDeleteChunkSize::Kind::Recovery;
            unsent_recoveries += recovery_unsent_on_this_thread;
            open_trials += chunk.trial();
        }
        changed.notify_all();
    }

    void admit()
    {
        std::unique_lock lock(mutex);
        markSent();
        changed.notify_all();
        if (!hold_others || chunk_kind_on_this_thread != AdaptiveDeleteChunkSize::Kind::Regular)
            return;
        if (!changed.wait_for(lock, std::chrono::seconds(60), [&] { return open_trials == 0 && unsent_recoveries == 0; }))
            ADD_FAILURE() << "a trial request stayed open, or a recovery request unsent, for 60 seconds";
    }

private:
    std::mutex mutex;
    std::condition_variable changed;
    size_t open_trials = 0;
    size_t unsent_recoveries = 0;

    void markSent()
    {
        if (!recovery_unsent_on_this_thread)
            return;
        recovery_unsent_on_this_thread = false;
        --unsent_recoveries;
    }
};

/// Records every conditional delete request in arrival order. `on_request` runs before the store answers; it may throw
/// to fail the request. Each request takes `request_us` on the sending thread's clock first, also when it fails.
/// `reply`, when set, answers instead of the store.
class ChunkSizeRecordingBackend : public InMemoryBackend
{
public:
    RequestOrderGate gate;
    std::function<void(size_t keys)> on_request;
    /// The same time for any number of keys, so a larger request always costs less per key.
    std::function<uint64_t(size_t keys)> request_us = [](size_t) { return 1000; };
    std::function<std::vector<RawBatchRemoveResult>(const std::vector<RawConditionalRemove> &, TransportAccess &)> reply;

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
        gate.admit();
        const size_t keys = removals.size();
        {
            std::lock_guard lock(mutex);
            sizes.push_back(keys);
            std::vector<String> request_keys;
            for (const auto & removal : removals)
                request_keys.push_back(removal.key);
            requests.push_back(std::move(request_keys));
            size_t & now = in_flight_by_size[keys];
            ++now;
            peak_by_size[keys] = std::max(peak_by_size[keys], now);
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
    std::vector<size_t> sizes;
    std::vector<std::vector<String>> requests;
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
        gc->setDeleteClockForTest([clock = mono_us] { return clock->load() + requests_us_on_this_thread; });
        auto request_order_gate = std::shared_ptr<RequestOrderGate>(backend, &backend->gate);
        gc->setBlobDeleteTestHooks({
            .chunk_hook = [gate = std::move(request_order_gate)](const AdaptiveDeleteChunkSize::ChunkParams & chunk, bool ended)
            {
                gate->onChunk(chunk, ended);
            }});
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

/// A new `Gc` starts from `gc_blob_delete_initial_chunk_keys`, capped by `gc_bulk_delete_chunk_keys` at use.
TEST(CASGCRedeleteConcurrency, NewGcStartsFromTheConfiguredRequestSize)
{
    struct Case
    {
        uint64_t initial_keys;
        uint64_t chunk_keys;
        size_t expected;
    };
    for (const Case & c : {Case{8, kBulkDeleteMaxKeys, 8}, Case{3, kBulkDeleteMaxKeys, 3}, Case{64, 16, 16}})
    {
        SCOPED_TRACE(c.initial_keys);
        auto backend = std::make_shared<InMemoryBackend>();
        backend->pinConditionalBatchDeleteSupport(true);
        PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
        config.gc_bulk_delete_chunk_keys = c.chunk_keys;
        config.gc_blob_delete_initial_chunk_keys = c.initial_keys;
        config.skip_access_check = true;
        auto store = Pool::open(backend, std::move(config));
        Gc gc(store, kGc);
        untimeBlobDeletes(gc);
        EXPECT_EQ(gc.conditionalDeleteKeysPerChunk(), c.expected);
    }
    EXPECT_EQ(PoolConfig{}.gc_blob_delete_initial_chunk_keys, 8u);
}

TEST(CASGCRedeleteConcurrency, FailedChunkIsResentInSmallerChunks)
{
    ChunkSizeFixture fixture(/*concurrency=*/1);
    const BlobSet failing = fixture.publish("d2", 1001, 96);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(32);

    std::atomic<bool> failed{false};
    fixture.backend->on_request = [&](size_t keys)
    {
        if (keys == 32 && !failed.exchange(true))
            throw Poco::TimeoutException("lost conditional delete response");
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));
    const auto answers = countDeleteAnswers(*fixture.store);

    /// The failure lowers the size and the ceiling to a quarter of the request, 8, below the half its keys may go back at.
    EXPECT_EQ(fixture.reclaim(failing), repeated({{1, 32}, {12, 8}}));
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), 32u);
    EXPECT_EQ(rows->total("delete_chunks"), 13u);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 0u);
    EXPECT_EQ(rows->total("delete_chunk_jobs_failed"), 0u);
    EXPECT_EQ(answers->deleted(), 96u);
    EXPECT_EQ(answers->absent(), 0u);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 8u);
    EXPECT_EQ(rows->last("delete_blob_keys_ceiling"), 8u);
}

TEST(CASGCRedeleteConcurrency, StoreFailingEveryMultiKeyRequestDeletesKeyByKey)
{
    {
        ChunkSizeFixture fixture(/*concurrency=*/1);
        const BlobSet set = fixture.publish("e1", 1, 40);
        ASSERT_NO_FATAL_FAILURE(fixture.settle());
        fixture.gc->setConditionalDeleteKeysPerChunkForTest(8);
        fixture.backend->on_request = [](size_t keys)
        {
            if (keys > 1)
                throw Poco::TimeoutException("multi-key delete lost");
        };
        auto rows = std::make_shared<PendingDeletesRows>();
        fixture.gc->setPhaseSink(recordPendingDeletes(rows));
        const auto answers = countDeleteAnswers(*fixture.store);

        /// Each failure lowers the size and the ceiling to a quarter of the request: 8, 2, then one key.
        const std::vector<size_t> expected = repeated({{1, 8}, {1, 2}, {40, 1}});
        EXPECT_EQ(fixture.reclaim(set), expected);
        EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 1u);
        EXPECT_EQ(rows->last("delete_blob_keys_ceiling"), 1u);
        /// Two keys of the first request go out again as a pair and twice more alone, its other six once more alone.
        EXPECT_EQ(rows->total("delete_blob_keys_resent"), 2u + 2 + 6);
        EXPECT_EQ(rows->total("delete_chunks"), expected.size());
        EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 0u);
        EXPECT_EQ(answers->deleted(), 40u);
    }
    {
        ChunkSizeFixture fixture(/*concurrency=*/4);
        const BlobSet set = fixture.publish("e2", 1, 40);
        ASSERT_NO_FATAL_FAILURE(fixture.settle());
        fixture.gc->setConditionalDeleteKeysPerChunkForTest(8);
        fixture.backend->on_request = [](size_t keys)
        {
            if (keys > 1)
                throw Poco::TimeoutException("multi-key delete lost");
        };
        auto rows = std::make_shared<PendingDeletesRows>();
        fixture.gc->setPhaseSink(recordPendingDeletes(rows));
        const auto answers = countDeleteAnswers(*fixture.store);
        const auto sizes = fixture.reclaim(set);
        EXPECT_EQ(static_cast<size_t>(std::ranges::count(sizes, 1u)), 40u) << "every key went out alone in the end";
        EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 0u);
        EXPECT_EQ(answers->deleted(), 40u);
    }
}

/// Eight workers and a wave large enough for a trial round. Every request of 32 keys times out: at most two of them are
/// sent, the first failure ends the round with a ceiling of 8, and the wave deletes every key.
TEST(CASGCRedeleteConcurrency, TrialSizeTheStoreNeverAnswersIsSentByAtMostTwoWorkers)
{
    ChunkSizeFixture fixture(/*concurrency=*/8);
    const BlobSet set = fixture.publish("q1", 1, 640);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    fixture.backend->on_request = [](size_t keys)
    {
        if (keys == 32)
            throw Poco::TimeoutException("lost conditional delete response");
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));
    const auto answers = countDeleteAnswers(*fixture.store);

    const auto sizes = fixture.reclaim(set);
    const size_t trials = static_cast<size_t>(std::ranges::count(sizes, 32u));
    EXPECT_GE(trials, 1u);
    EXPECT_LE(trials, kBlobTrialWorkersPerSize);
    EXPECT_LE(fixture.backend->peakInFlightOf(32), kBlobTrialWorkersPerSize);
    for (const size_t keys : sizes)
        EXPECT_TRUE(keys == 32 || keys <= 8) << keys;
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 8u);
    EXPECT_EQ(rows->last("delete_blob_keys_ceiling"), 8u);
    EXPECT_EQ(answers->deleted(), 640u);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 0u);
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), trials * 32);
}

/// Eight chunks of the current size fail together. The first failure lowers the size and sets the ceiling to a quarter
/// of the request; the seven late ones only go back to the queue.
TEST(CASGCRedeleteConcurrency, LateFailuresOfLargerChunksOnlyRequeue)
{
    constexpr size_t burst = 8;
    constexpr size_t keys = 8;
    ChunkSizeFixture fixture(/*concurrency=*/burst);
    const BlobSet set = fixture.publish("r1", 1, 4 * burst * keys);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(keys);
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
    const auto answers = countDeleteAnswers(*fixture.store);
    ScopedLogCapture capture("CasGc", "warning");

    const auto sizes = fixture.reclaim(set);
    ASSERT_GT(sizes.size(), burst);
    EXPECT_EQ(std::vector<size_t>(sizes.begin(), sizes.begin() + burst), std::vector<size_t>(burst, keys));
    for (auto it = sizes.begin() + burst; it != sizes.end(); ++it)
        EXPECT_LE(*it, keys / 4) << "no request above the ceiling";
    EXPECT_EQ(capture.count("CAS gc: 1 slow or failed blob delete requests lowered the request ceiling"), 1u)
        << "a late failure lowered the ceiling again:\n" << capture.captured();
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), keys / 4);
    EXPECT_EQ(rows->last("delete_blob_keys_ceiling"), keys / 4);
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), burst * keys);
    EXPECT_EQ(answers->deleted(), 4 * burst * keys);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 0u);
}

TEST(CASGCRedeleteConcurrency, SlowAnswerLowersTheChunkSizeToAQuarter)
{
    constexpr uint64_t attempt_timeout_ms = 1000;
    ChunkSizeFixture fixture(/*concurrency=*/1, kBulkDeleteMaxKeys, attempt_timeout_ms);
    const BlobSet set = fixture.publish("h1", 1, 300);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(32);

    /// Quick, exactly half the timeout (not slow), slower than half the timeout, then quick ones held at the new ceiling.
    const std::vector<uint64_t> answer_ms{1, attempt_timeout_ms / 2, attempt_timeout_ms / 2 + 1};
    std::atomic<size_t> request{0};
    fixture.backend->request_us = [&](size_t)
    {
        const size_t index = request++;
        return (index < answer_ms.size() ? answer_ms[index] : 1) * 1000;
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));
    ScopedLogCapture capture("CasGc", "warning");
    EXPECT_EQ(fixture.reclaim(set), repeated({{3, 32}, {25, 8}, {1, 4}}));
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 8u);
    EXPECT_EQ(rows->last("delete_blob_keys_ceiling"), 8u);
    EXPECT_EQ(capture.count("the first: a request of 32 keys was answered after 501 ms; the ceiling is 8 keys for 256 "
                            "answered requests"), 1u)
        << capture.captured();

    /// The next fold removes the 300 intents for these bodies. Only the blob controller saw the slow request.
    for (size_t round = 0; round < 8 && rows->total(GcKey::delete_intent_keys_confirmed) == 0; ++round)
    {
        runRegularRoundReclaiming(*fixture.gc);
        fixture.store->renewWatermarkOnce();
    }
    EXPECT_EQ(rows->last(GcKey::delete_intent_keys_confirmed), 300u);
    EXPECT_EQ(rows->last(GcKey::delete_intent_requests), 1u);
    EXPECT_EQ(rows->last(GcKey::delete_intent_keys_ceiling), 0u);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysCeiling(), 8u);
}

#if USE_AWS_S3
TEST(CASGCRedeleteConcurrency, PartlyAnsweredChunkResendsOnlyItsUnansweredKey)
{
    constexpr size_t keys = 16;
    ChunkSizeFixture fixture(/*concurrency=*/1);
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(keys);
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
    const auto answers = countDeleteAnswers(*fixture.store);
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
    EXPECT_EQ(answers->deleted(), keys);
    EXPECT_EQ(answers->absent(), 0u);
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), 1u);
    EXPECT_EQ(rows->total("delete_chunks"), 2u);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 0u);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), keys / 4) << "a partial answer lowers the size to a quarter";
}

TEST(CASGCRedeleteConcurrency, PermissionErrorOnAMultiKeyChunkIsFinal)
{
    constexpr size_t keys = 16;
    ChunkSizeFixture fixture(/*concurrency=*/1);
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(keys);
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
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), keys);
    EXPECT_EQ(rows->total("delete_chunk_jobs_failed"), 1u);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), keys) << "a refusal says nothing about the size";
}
#endif

/// A resend after a lost response finds the keys the lost attempt removed: the store answers `NoSuchKey`, recorded as
/// `absent`, as for a body some other delete removed.
TEST(CASGCRedeleteConcurrency, ResentKeyThatAnswersGoneAfterALostResponseIsRecordedAbsent)
{
    ChunkSizeFixture fixture(/*concurrency=*/1, /*chunk_keys=*/4);
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(2);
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
    const auto answers = countDeleteAnswers(*fixture.store);

    EXPECT_EQ(fixture.reclaim(set), (std::vector<size_t>{2, 1, 1}));
    EXPECT_EQ(answers->deleted(), 0u);
    EXPECT_EQ(answers->absent(), 2u);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 0u);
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
        {"memory limit", [] { throw DB::Exception(DB::ErrorCodes::MEMORY_LIMIT_EXCEEDED, "memory limit exceeded"); }, false},
        {"stop", [] { throw DB::Exception(DB::ErrorCodes::ABORTED, "stopped"); }, false},
    };
    for (const Case & c : cases)
    {
        SCOPED_TRACE(c.name);
        ChunkSizeFixture fixture(/*concurrency=*/1, /*chunk_keys=*/4);
        fixture.gc->setConditionalDeleteKeysPerChunkForTest(2);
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
        const auto answers = countDeleteAnswers(*fixture.store);
        if (c.requeued)
        {
            EXPECT_EQ(fixture.reclaim(set), (std::vector<size_t>{2, 1, 1}));
            EXPECT_EQ(rows->total("delete_blob_keys_resent"), 2u);
            EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 0u);
            EXPECT_EQ(answers->deleted(), 2u);
        }
        else
        {
            EXPECT_TRUE(fixture.failingRound(set));
            EXPECT_EQ(fixture.backend->takeSizes(), (std::vector<size_t>{2}));
            EXPECT_EQ(rows->total("delete_blob_keys_resent"), 0u);
            EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 2u);
            EXPECT_EQ(rows->total("delete_chunk_jobs_failed"), 1u);
            EXPECT_FALSE(blobSetAbsent(*fixture.backend, *fixture.store, set));
        }
    }
}

/// The GC request plane's admission ends at teardown, as a mount fence ends a write plane's. A chunk that fails then
/// is final: resending it smaller would only be refused again.
TEST(CASGCRedeleteConcurrency, LostAdmissionMakesAMultiKeyChunkFailureFinal)
{
    ChunkSizeFixture fixture(/*concurrency=*/1, /*chunk_keys=*/4);
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(2);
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
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 2u);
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


/// The time of a request on the measured AWS S3 curve; a size between two measured ones costs as the larger one.
uint64_t s3LikeRequestUs(size_t keys)
{
    for (const size_t measured : {1, 4, 8, 16, 32})
        if (keys <= measured)
            return s3UsPerKey(measured) * keys;
    return s3UsPerKey(64) * keys;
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

    /// 32 keys per request exceed the even share of the first two waves, which are too small for a trial round.
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(size / 2);
    EXPECT_EQ(histogram(fixture.reclaim(hundred)), (std::map<size_t, size_t>{{2, 44}, {3, 4}}));
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(size / 2);
    EXPECT_EQ(histogram(fixture.reclaim(fifteen_hundred)), (std::map<size_t, size_t>{{31, 36}, {32, 12}}));
    /// The third wave runs trial rounds. A request takes the same time whatever its keys, so 64 wins. The last keys go
    /// out as at most one request per worker, beside requests of the two sizes and single-key trial requests.
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(size / 2);
    fixture.backend->gate.hold_others = true;
    const auto sizes = fixture.reclaim(sixteen_thousand);
    EXPECT_EQ(std::accumulate(sizes.begin(), sizes.end(), size_t{0}), 16000u);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), size);
    std::vector<size_t> split;
    for (const size_t keys : sizes)
        if (keys != size && keys != size / 2 && keys != 1)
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

/// A wave of 250 keys over 8 workers at 32 keys goes out as requests of 31 and 32 keys. Requests of 31 keys, shorter than
/// the size, time out: the first timeout lowers the size and the ceiling to a quarter of 31 keys, 7, and the next wave of
/// 250 keys, well inside the hold of 256 requests, sends nothing larger.
TEST(CASGCRedeleteConcurrency, TimeoutsOfRequestsShorterThanTheSizeLowerItForTheNextWave)
{
    constexpr size_t workers = 8;
    ChunkSizeFixture fixture(workers, /*chunk_keys=*/64);
    uint64_t next_blob = 1;
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(32);
    const BlobSet first = publishNext(fixture, "o3", next_blob, 250);
    const BlobSet second = publishNext(fixture, "o4", next_blob, 250);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    fixture.backend->on_request = [](size_t keys)
    {
        if (keys == 31)
            throw Poco::TimeoutException("lost conditional delete response");
    };

    const auto first_sizes = fixture.reclaim(first);
    EXPECT_TRUE(std::ranges::find(first_sizes, 31u) != first_sizes.end());
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 7u);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysCeiling(), 7u);
    EXPECT_LE(histogram(fixture.reclaim(second)).rbegin()->first, 7u);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysCeiling(), 7u) << "the hold outlasts the second wave";
}

/// A wave below the trial threshold sends the configured size: 48 workers, 8 keys each.
TEST(CASGCRedeleteConcurrency, SmallWaveUsesTheConfiguredSize)
{
    constexpr size_t workers = 48;
    ChunkSizeFixture fixture(workers);
    uint64_t next_blob = 1;
    const BlobSet set = publishNext(fixture, "y1", next_blob, workers * 8);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());

    EXPECT_EQ(fixture.reclaim(set), std::vector<size_t>(workers, 8));
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 8u);
}

/// The wall time of the blob delete wave, on the clock the requests are timed with. With one worker it is the sum of the
/// time each request took. A single-key mount reports it too, and a round without blob deletes reports zero.
TEST(CASGCRedeleteConcurrency, BlobWaveTimeIsTheWallTimeOfItsRequests)
{
    for (const uint64_t chunk_keys : {kBulkDeleteMaxKeys, uint64_t{1}})
    {
        SCOPED_TRACE(chunk_keys);
        ChunkSizeFixture fixture(/*concurrency=*/1, chunk_keys);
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

/// Both shards contribute their own chunks and time. Each accepted answer already counts towards the round.
TEST(CASGCRedeleteConcurrency, BlobWaveTimeSumsTheShards)
{
    BlobDeleteEvents events;
    ChunkSizeFixture fixture(/*concurrency=*/1, kBulkDeleteMaxKeys, /*attempt_timeout_ms=*/0, /*gc_shards=*/2);
    uint64_t next_blob = 1;
    const BlobSet set = publishNext(fixture, "v2", next_blob, 40);
    std::set<uint64_t> shards;
    std::map<String, DeleteClass> expected_deletes;
    for (uint64_t b = set.first; b < set.first + set.count; ++b)
    {
        shards.insert(blobShard(blobRefOf(b), 2));
        expected_deletes.emplace(blobHashOf(b), kDeleted);
    }
    ASSERT_EQ(shards.size(), 2u) << "both shards have keys to delete";
    ASSERT_EQ(expected_deletes.size(), set.count);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    dropRefTransition(*fixture.backend, fixture.store->layout(), set.ns, "tbl", set.ref);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*fixture.backend, *fixture.gc, fixture.store, set.first, set.count));
    ASSERT_TRUE(fixture.backend->takeRequests().empty());

    constexpr uint64_t request_ms = 7;
    fixture.backend->request_us = [&](size_t) { return request_ms * 1000; };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));
    fixture.store->setEventSink(events.sink());

    const auto report = runRegularRoundReclaiming(*fixture.gc);
    const auto requests = fixture.backend->takeRequests();
    ASSERT_GE(requests.size(), 2u);
    ASSERT_EQ(rows->rows.size(), 1u);
    /// No retries or partial answers in this run, so each assigned chunk reached the backend exactly once.
    EXPECT_EQ(rows->rows.front().at(GcKey::delete_chunks), requests.size());
    EXPECT_EQ(rows->rows.front().at(GcKey::delete_blob_wave_microseconds), requests.size() * request_ms * 1000);
    EXPECT_EQ(report.bodies_deleted, set.count);
    EXPECT_EQ(report.deleted, set.count);
    EXPECT_EQ(report.absent, 0u);
    EXPECT_EQ(report.replaced, 0u);
    EXPECT_EQ(report.body_delete_failed, 0u);
    const auto [applied, event_count] = events.take();
    EXPECT_EQ(event_count, set.count);
    EXPECT_EQ(applied, expected_deletes);
    EXPECT_TRUE(blobSetAbsent(*fixture.backend, *fixture.store, set));

    fixture.store->renewWatermarkOnce();
    const auto empty_round = runRegularRoundReclaiming(*fixture.gc);
    ASSERT_EQ(rows->rows.size(), 2u);
    EXPECT_EQ(rows->rows.back().at(GcKey::delete_chunks), 0u);
    EXPECT_EQ(rows->rows.back().at(GcKey::delete_blob_wave_microseconds), 0u);
    EXPECT_EQ(empty_round.bodies_deleted, 0u);
    EXPECT_EQ(empty_round.deleted, 0u);
    EXPECT_EQ(empty_round.body_delete_failed, 0u);
    EXPECT_TRUE(fixture.backend->takeRequests().empty());
    EXPECT_EQ(events.take().second, 0u);
}

/// A store whose batch costs twice a single delete per key: 48 workers end a large wave at one key per request, every
/// key deleted.
TEST(CASGCRedeleteConcurrency, StoreWhereBatchesCostMoreEndsALargeWaveAtOneKey)
{
    ChunkSizeFixture fixture(/*concurrency=*/48);
    uint64_t next_blob = 1;
    const BlobSet set = publishNext(fixture, "f1", next_blob, 10'000);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    fixture.backend->request_us = [](size_t keys) { return keys == 1 ? uint64_t{10'000} : uint64_t{20'000} * keys; };
    fixture.backend->gate.hold_others = true;
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));
    const auto answers = countDeleteAnswers(*fixture.store);

    fixture.reclaim(set);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 1u);
    EXPECT_EQ(answers->deleted(), 10'000u);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 0u);
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), 0u);
}

/// A store that answers like AWS S3: 48 workers move a large wave from 8 to 32 to 64 keys per request, the bound for 48
/// workers, and delete every key.
TEST(CASGCRedeleteConcurrency, S3LikeStoreEndsALargeWaveAt64Keys)
{
    ChunkSizeFixture fixture(/*concurrency=*/48);
    uint64_t next_blob = 1;
    const BlobSet set = publishNext(fixture, "f2", next_blob, 30'000);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    fixture.backend->request_us = s3LikeRequestUs;
    fixture.backend->gate.hold_others = true;
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));
    const auto answers = countDeleteAnswers(*fixture.store);

    const auto sizes = fixture.reclaim(set);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 64u);
    EXPECT_EQ(histogram(sizes).rbegin()->first, 64u);
    EXPECT_EQ(answers->deleted(), 30'000u);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 0u);
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), 0u);
}

/// Like AWS S3, but a request of 64 keys is refused when the last 48 requests carried more than 2500 keys: 48 workers
/// at 64 keys exceed that, two trial workers at 64 beside regular requests of 32 do not. Requests finish at once in real
/// time, so the keys of the last pass of requests stand for the keys in flight. The size moves to 64 and sends regular
/// requests of it until the load builds up; the first refused one brings back 32, where the move started, and the wave
/// deletes every key.
TEST(CASGCRedeleteConcurrency, SizeRefusedOnceEveryWorkerSendsItFallsBackAndTheWaveFinishes)
{
    constexpr size_t workers = 48;
    constexpr size_t overload_keys = 2500;
    ChunkSizeFixture fixture(workers);
    uint64_t next_blob = 1;
    const BlobSet set = publishNext(fixture, "f4", next_blob, 30'000);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    fixture.backend->request_us = s3LikeRequestUs;
    fixture.backend->gate.hold_others = true;
    std::mutex mutex;
    std::deque<size_t> last_pass;
    size_t last_pass_keys = 0;
    size_t answered_64_before_refusal = 0;
    size_t refused = 0;
    fixture.backend->on_request = [&](size_t keys)
    {
        std::lock_guard lock(mutex);
        last_pass.push_back(keys);
        last_pass_keys += keys;
        if (last_pass.size() > workers)
        {
            last_pass_keys -= last_pass.front();
            last_pass.pop_front();
        }
        if (keys != 64)
            return;
        if (last_pass_keys > overload_keys)
        {
            ++refused;
            throw Poco::TimeoutException("lost conditional delete response");
        }
        if (!refused)
            ++answered_64_before_refusal;
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));
    const auto answers = countDeleteAnswers(*fixture.store);
    ScopedLogCapture capture("CasGc", "warning");

    fixture.reclaim(set);
    EXPECT_GT(answered_64_before_refusal, 2 * kBlobTrialSamples) << "64 was adopted before the load built up";
    EXPECT_GT(refused, 0u);
    EXPECT_EQ(capture.count("the first: a request of 64 keys failed: "), 1u) << capture.captured();
    EXPECT_EQ(capture.count("the ceiling is 32 keys for 256 answered requests"), 1u);
    EXPECT_GE(rows->total("delete_blob_keys_resent"), 64u);
    EXPECT_EQ(answers->deleted(), 30'000u);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 0u);
}

/// Eight workers and a wave large enough for a trial round. The first trial request of single deletes times out on
/// every attempt: its key fails for this round as before, and the failure is a bad answer that ends the round with a
/// ceiling of one key. The store fails it only after it has answered every other key, so the hold it starts outlasts
/// the wave.
TEST(CASGCRedeleteConcurrency, OneKeyTrialRequestThatRunsOutOfRetriesSetsACeilingOfOneKey)
{
    ChunkSizeFixture fixture(/*concurrency=*/8);
    uint64_t next_blob = 1;
    const BlobSet set = publishNext(fixture, "t1", next_blob, 640);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    std::mutex mutex;
    std::condition_variable answered_changed;
    size_t answered = 0;
    std::optional<String> doomed;
    fixture.backend->reply = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess & access)
    {
        if (chunk_kind_on_this_thread == AdaptiveDeleteChunkSize::Kind::TrialSingle)
        {
            std::unique_lock lock(mutex);
            if (!doomed)
                doomed = removals.front().key;
            if (removals.front().key == *doomed)
            {
                if (!answered_changed.wait_for(lock, std::chrono::seconds(60), [&] { return answered == set.count - 1; }))
                    ADD_FAILURE() << "the other keys were not answered while the trial request was in flight";
                throw Poco::TimeoutException("lost conditional delete response");
            }
        }
        auto out = fixture.backend->InMemoryBackend::removeManyIfTokensMatch(removals, access);
        std::lock_guard lock(mutex);
        answered += removals.size();
        answered_changed.notify_all();
        return out;
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));
    ScopedLogCapture capture("CasGc", "warning");

    EXPECT_TRUE(fixture.failingRound(set));
    size_t present = 0;
    for (uint64_t b = set.first; b < set.first + set.count; ++b)
        present += !blobAbsent(*fixture.backend, fixture.store->layout(), numberedBlobHash(b));
    EXPECT_EQ(present, 1u);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 1u);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 1u);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysCeiling(), 1u);
    EXPECT_EQ(capture.count("the first: a trial request of 1 keys failed: "), 1u) << capture.captured();
}

/// Four workers, no trial rounds. A first wave whose first request of 8 keys fails leaves size 2, ceiling 2 and a running
/// hold. In the second wave no request of 8 keys is outstanding, so every one is a recovery request: when the hold ends one
/// worker sends 8 keys again while the others keep sending 2, and the store refuses that request only after three more
/// requests arrived. One refused request per hold, not one per worker.
TEST(CASGCRedeleteConcurrency, EndOfAHoldSendsOneRequestOfTheConfiguredSize)
{
    constexpr size_t workers = 4;
    ChunkSizeFixture fixture(workers);
    uint64_t next_blob = 1;
    const BlobSet lowering_set = publishNext(fixture, "z0", next_blob, 32);
    const BlobSet set = publishNext(fixture, "z1", next_blob, 2000);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    fixture.backend->gate.hold_others = true;

    std::atomic<bool> lowered{false};
    fixture.backend->on_request = [&](size_t keys)
    {
        if (keys == 8 && !lowered.exchange(true))
            throw Poco::TimeoutException("lost conditional delete response");
    };
    fixture.reclaim(lowering_set);
    ASSERT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 2u);
    ASSERT_EQ(fixture.gc->conditionalDeleteKeysCeiling(), 2u);

    std::mutex mutex;
    std::condition_variable arrived;
    size_t arrivals = 0;
    size_t eights = 0;
    size_t eights_in_flight = 0;
    size_t peak_eights_in_flight = 0;
    fixture.backend->on_request = [&](size_t keys)
    {
        std::unique_lock lock(mutex);
        const size_t index = arrivals++;
        arrived.notify_all();
        if (keys != 8)
            return;
        ++eights;
        peak_eights_in_flight = std::max(peak_eights_in_flight, ++eights_in_flight);
        const bool others_went_on = arrived.wait_for(lock, std::chrono::seconds(30), [&] { return arrivals >= index + workers; });
        --eights_in_flight;
        if (!others_went_on)
            ADD_FAILURE() << "the other workers sent nothing while a request of 8 keys was in flight";
        throw Poco::TimeoutException("refused under load");
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));
    const auto answers = countDeleteAnswers(*fixture.store);

    fixture.reclaim(set);
    EXPECT_EQ(eights, 1u);
    EXPECT_EQ(peak_eights_in_flight, 1u);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 2u);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysCeiling(), 2u);
    EXPECT_EQ(answers->deleted(), 2000u);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 0u);
}

TEST(CASGCRedeleteConcurrency, KeysOfAStaleFailureComeBackWithinTheirOwnSizeLimit)
{
    constexpr size_t configured_keys = 16;
    constexpr size_t lowered_keys = configured_keys / 4;
    for (const bool partly_answered : {false, true})
    {
        SCOPED_TRACE(partly_answered ? "partly answered" : "not answered");
        ChunkSizeFixture fixture(/*concurrency=*/2);
        fixture.gc->setConditionalDeleteKeysPerChunkForTest(configured_keys);
        uint64_t next_blob = 1;
        const BlobSet lowering_set = publishNext(fixture, "x1", next_blob, 2 * configured_keys);
        const BlobSet set = publishNext(fixture, "x2", next_blob, 1600);
        ASSERT_NO_FATAL_FAILURE(fixture.settle());

        std::atomic<bool> lowered{false};
        fixture.backend->on_request = [&](size_t keys)
        {
            if (keys == configured_keys && !lowered.exchange(true))
                throw Poco::TimeoutException("lost conditional delete response");
        };
        fixture.reclaim(lowering_set);
        ASSERT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), lowered_keys);
        fixture.backend->on_request = {};
        fixture.backend->takeRequests();

        ManualBarrier stale_request;
        std::atomic<bool> recovery_sent{false};
        std::atomic<bool> failed{false};
        std::vector<String> failed_request;
        fixture.gc->setBlobDeleteTestHooks({
            .chunk_hook = [&](const AdaptiveDeleteChunkSize::ChunkParams & chunk, bool ended)
            {
                if (ended && chunk.kind == AdaptiveDeleteChunkSize::Kind::Recovery)
                    stale_request.release();
            }});
        fixture.backend->reply = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess & access)
        {
            if (removals.size() == configured_keys)
            {
                recovery_sent = true;
                stale_request.waitUntilArrived();
            }
            else if (recovery_sent && !failed.exchange(true))
            {
                stale_request.arriveAndWait();
                for (const auto & removal : removals)
                    failed_request.push_back(removal.key);
                if (!partly_answered)
                    throw Poco::TimeoutException("lost conditional delete response");
                std::vector<Backend::RawBatchRemoveResult> answer;
                answer.push_back(fixture.backend->remove(removals.front().key, removals.front().expected_token, access));
                while (answer.size() < removals.size())
                    answer.push_back(std::unexpected(std::make_exception_ptr(Poco::TimeoutException("no answer for this key"))));
                return answer;
            }
            return fixture.backend->InMemoryBackend::removeManyIfTokensMatch(removals, access);
        };
        const auto answers = countDeleteAnswers(*fixture.store);

        fixture.reclaim(set);
        ASSERT_EQ(failed_request.size(), lowered_keys);
        EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), configured_keys) << "the stale failure left the size alone";
        std::vector<std::vector<String>> resent;
        for (const auto & request : fixture.backend->takeRequests())
            if (request != failed_request && std::ranges::find_first_of(request, failed_request) != request.end())
                resent.push_back(request);
        std::ranges::sort(resent, {}, [&](const auto & request) { return std::ranges::find(failed_request, request.front()); });
        const auto & keys = failed_request;
        const std::vector<std::vector<String>> expected = partly_answered
            ? std::vector<std::vector<String>>{{keys[1], keys[2], keys[3]}}
            : std::vector<std::vector<String>>{{keys[0], keys[1]}, {keys[2], keys[3]}};
        EXPECT_EQ(resent, expected);
        EXPECT_EQ(answers->deleted(), set.count);
        EXPECT_EQ(answers->absent(), 0u);
    }
}

TEST(CASGCRedeleteConcurrency, StoppedOwnerOfTheRoundStopsThePoolWorkers)
{
    constexpr size_t keys = 8;
    ChunkSizeFixture fixture(/*concurrency=*/2);
    const BlobSet set = fixture.publish("x3", 1, 8 * keys);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    std::atomic<bool> owner_stopped{false};
    ManualBarrier pool_request;
    fixture.gc->setBlobDeleteTestHooks({.wave_stopped_hook = [&] { pool_request.release(); }});
    fixture.backend->on_request = [&, round_thread = std::this_thread::get_id()](size_t)
    {
        if (std::this_thread::get_id() != round_thread)
            pool_request.arriveAndWait();
        else
        {
            pool_request.waitUntilArrived();
            owner_stopped = true;
        }
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));
    const auto answers = countDeleteAnswers(*fixture.store);

    std::exception_ptr error;
    {
        auto owner = OwnerScope::background([&]
        {
            if (owner_stopped)
                throw DB::Exception(DB::ErrorCodes::CORRUPTED_DATA, "the owner of the round stopped");
        });
        error = fixture.failingRound(set);
    }
    ASSERT_TRUE(error);
    expectThrowsCodeWithMessage(
        DB::ErrorCodes::CORRUPTED_DATA, "the owner of the round stopped", [&] { std::rethrow_exception(error); });
    EXPECT_EQ(fixture.backend->takeSizes(), std::vector<size_t>(2, keys)) << "no request after the stop";
    EXPECT_EQ(answers->deleted(), 2 * keys);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), set.count - 2 * keys);

    fixture.backend->on_request = {};
    for (int i = 0; i < 8 && !blobSetAbsent(*fixture.backend, *fixture.store, set); ++i)
    {
        fixture.store->renewWatermarkOnce();
        runRegularRoundReclaiming(*fixture.gc);
    }
    EXPECT_TRUE(blobSetAbsent(*fixture.backend, *fixture.store, set));
}

TEST(CASGCRedeleteConcurrency, FinalFailureAfterAPartialAnswerNamesTheFirstUnansweredKey)
{
    constexpr size_t keys = 4;
    constexpr size_t failed_key = 1;
    ChunkSizeFixture fixture(/*concurrency=*/1);
    const BlobSet set = fixture.publish("x4", 1, keys);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    String unanswered_key;
    fixture.backend->reply = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess & access)
    {
        std::vector<Backend::RawBatchRemoveResult> answer;
        for (size_t i = 0; i < removals.size(); ++i)
        {
            if (i == failed_key)
            {
                unanswered_key = removals[i].key;
                answer.push_back(std::unexpected(std::make_exception_ptr(std::runtime_error("local fault"))));
            }
            else
                answer.push_back(fixture.backend->remove(removals[i].key, removals[i].expected_token, access));
        }
        return answer;
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));
    const auto answers = countDeleteAnswers(*fixture.store);
    ScopedLogCapture capture("CasGc", "warning");

    EXPECT_TRUE(fixture.failingRound(set));
    EXPECT_EQ(fixture.backend->takeSizes(), std::vector<size_t>{keys});
    EXPECT_EQ(capture.count(fmt::format("row {}, 1 keys, first key '{}'", failed_key, unanswered_key)), 1u) << capture.captured();
    EXPECT_EQ(answers->deleted(), keys - 1);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 1u);
}

/// A trial request of 32 keys that fails for good, or stops the wave, frees its slot: afterwards two trial requests of 32
/// keys are in flight together. Requests cost the same per key, so no round moves the size to 32.
TEST(CASGCRedeleteConcurrency, TrialRequestsThatFailForGoodOrStopTheWaveFreeTheirSlots)
{
    for (const bool stop : {false, true})
    {
        SCOPED_TRACE(stop ? "stops the wave" : "fails for good");
        ChunkSizeFixture fixture(/*concurrency=*/8);
        uint64_t next_blob = 1;
        const BlobSet set = publishNext(fixture, "s1", next_blob, 2000);
        ASSERT_NO_FATAL_FAILURE(fixture.settle());
        fixture.backend->request_us = [](size_t keys) { return 1000 * keys; };
        fixture.backend->gate.hold_others = true;
        std::mutex mutex;
        std::condition_variable changed;
        size_t trials = 0;
        /// Trial requests that arrived after the failed one, in flight and waiting for a second one.
        size_t waiting = 0;
        bool overlapped = false;
        bool gave_up = false;
        bool failed_done = false;
        fixture.backend->on_request = [&](size_t keys)
        {
            if (keys != 32)
                return;
            std::unique_lock lock(mutex);
            if (trials++ == 0)
            {
                if (stop)
                    throw DB::Exception(DB::ErrorCodes::ABORTED, "stopped");
                throw std::runtime_error("deletes are denied");
            }
            if (!failed_done || overlapped || gave_up)
                return;
            ++waiting;
            changed.notify_all();
            if (changed.wait_for(lock, std::chrono::seconds(10), [&] { return waiting >= 2 || overlapped; }))
                overlapped = true;
            else
                gave_up = true;
            --waiting;
            changed.notify_all();
        };
        /// A wave that goes on after the failure sends its later trial requests from now on; a stopped wave sends none.
        {
            std::lock_guard lock(mutex);
            failed_done = !stop;
        }

        EXPECT_TRUE(fixture.failingRound(set));
        {
            std::lock_guard lock(mutex);
            ASSERT_GE(trials, 1u);
            failed_done = true;
        }
        for (int i = 0; i < 8 && !blobSetAbsent(*fixture.backend, *fixture.store, set); ++i)
        {
            fixture.store->renewWatermarkOnce();
            runRegularRoundReclaiming(*fixture.gc);
        }
        EXPECT_TRUE(blobSetAbsent(*fixture.backend, *fixture.store, set));
        std::lock_guard lock(mutex);
        EXPECT_TRUE(overlapped) << "two trial requests of 32 keys in flight together after the failed one";
        EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 8u);
    }
}

/// A refusal that every request gets, such as a bucket policy that denies deletes, does not stop the wave and logs one
/// warning that names the first failed request and counts the others.
TEST(CASGCRedeleteConcurrency, RefusalOfEveryRequestLogsOneWarningWithACount)
{
    ChunkSizeFixture fixture(/*concurrency=*/1, /*chunk_keys=*/2);
    uint64_t next_blob = 1;
    const BlobSet set = publishNext(fixture, "n1", next_blob, 6);
    ASSERT_NO_FATAL_FAILURE(fixture.settle());
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(1);
    fixture.backend->on_request = [](size_t) { throw std::runtime_error("deletes are denied"); };
    auto rows = std::make_shared<PendingDeletesRows>();
    fixture.gc->setPhaseSink(recordPendingDeletes(rows));
    ScopedLogCapture capture("CasGc", "warning");

    EXPECT_TRUE(fixture.failingRound(set));
    EXPECT_EQ(fixture.backend->takeSizes(), (std::vector<size_t>(6, 1)));
    EXPECT_EQ(rows->total("delete_chunk_jobs_failed"), 6u);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 6u);
    EXPECT_EQ(capture.count("CAS gc: delete chunk job failed"), 1u) << capture.captured();
    EXPECT_EQ(capture.count("row 0, 1 keys"), 1u);
    EXPECT_EQ(capture.count("deletes are denied"), 1u);
    EXPECT_EQ(capture.count("; 5 more requests failed for good with 5 keys"), 1u);
}

/// The first ceiling is a lowering, so only the warning names it, with the bad answer that set it. A debug line says
/// when the hold ends; with one worker the size then goes back to the configured value.
TEST(CASGCRedeleteConcurrency, CeilingLogLinesNameTheFirstBadAnswerAndTheEndOfTheHold)
{
    ChunkSizeFixture fixture(/*concurrency=*/1, /*chunk_keys=*/8);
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

    EXPECT_EQ(fixture.reclaim(set), repeated({{1, 8}, {kBlobChunkCeilingHoldMin, 2}, {11, 8}}));
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 8u);
    EXPECT_EQ(capture.count("CAS gc: the blob delete request ceiling of 2 keys ended"), 1u) << capture.captured();
    EXPECT_EQ(capture.count("CAS gc: 1 slow or failed blob delete requests lowered the request ceiling"), 1u);
    EXPECT_EQ(capture.count("the first: a request of 8 keys failed: "), 1u);
    EXPECT_EQ(capture.count("; the ceiling is 2 keys for 256 answered requests"), 1u);
}

/// A failed request puts its keys back while the other workers take their next requests. Which takes of the pass come
/// after the requeue depends on scheduling; for every order each key is deleted, the keys of the failed request are
/// sent once more, and no other key is sent twice.
TEST(CASGCRedeleteConcurrency, RequeuedKeysAreSentOnceMoreAndNoOtherKeyTwice)
{
    constexpr size_t workers = 4;
    ChunkSizeFixture fixture(workers);
    /// Multi-key requests, which are sent once.
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(16);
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
    const auto answers = countDeleteAnswers(*fixture.store);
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
    EXPECT_EQ(answers->deleted(), 1000u);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 0u);
}

/// 128 keys over 8 workers go out as 8 requests of 16. One of them times out after all 8 were taken: its 16 keys are
/// split evenly over the next pass, 2 per request, and no other key is sent again.
TEST(CASGCRedeleteConcurrency, RequeuedKeysAreSplitEvenlyOverTheNextPass)
{
    constexpr size_t workers = 8;
    ChunkSizeFixture fixture(workers);
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(16);
    uint64_t next_blob = 1;
    const BlobSet set = publishNext(fixture, "p2", next_blob, 128);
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
    const auto answers = countDeleteAnswers(*fixture.store);
    fixture.backend->takeRequests();

    const auto sizes = fixture.reclaim(set);
    EXPECT_EQ(sizes, repeated({{workers, 16}, {workers, 2}}));
    ASSERT_EQ(failed_keys.size(), 16u);
    std::map<String, size_t> sends;
    for (const auto & request : fixture.backend->takeRequests())
        for (const String & key : request)
            ++sends[key];
    EXPECT_EQ(sends.size(), 128u);
    for (const auto & [key, count] : sends)
        EXPECT_EQ(count, failed_keys.contains(key) ? 2u : 1u) << key;
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), 16u);
    EXPECT_EQ(answers->deleted(), 128u);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 0u);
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
        untimeBlobDeletes(gc);
        /// Requests of two keys.
        gc.setConditionalDeleteKeysPerChunkForTest(2);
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
        const auto removed = store->layout().parseBlobKey(removed_key);
        ASSERT_TRUE(removed);
        EXPECT_EQ(events->take(), std::make_pair(std::map<String, DeleteClass>{{blobIdOf(*removed), kDeleted}}, size_t{1}));
    }
}

/// Both keys in the last request were removed. A marker on an unrequested key still fails the round,
/// so the diagnostic uses the first row of that request even though it has no unanswered row.
TEST(CASGCRedeleteConcurrency, ForeignDeleteMarkerKeepsAllAnswersAndFailsTheRound)
{
    constexpr size_t chunk_size = 2;
    auto backend = std::make_shared<ChunkSizeRecordingBackend>();
    backend->pinConditionalBatchDeleteSupport(true);
    std::vector<String> applied;
    auto store = openPoolWithIoConcurrency(backend, 1, 1, 0, {}, std::nullopt, chunk_size);
    Gc gc(store, kGc);
    untimeBlobDeletes(gc);
    gc.setConditionalDeleteKeysPerChunkForTest(chunk_size);
    ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));
    const auto pending = previewPendingDeletes(gc);
    ASSERT_EQ(pending.size(), kBlobs);
    const size_t first_row = pending.size() - chunk_size;

    OperationForTest op(*backend);
    const auto read_state = [&] { return decodeGcState((*op).read(store->layout().gcStateKey(), Retry::once()).value().bytes); };
    const auto before = read_state();
    store->setEventSink([&applied](const CasEvent & event)
    {
        if (event.event_type == CasLogEventType::BlobDelete && event.status == CasEventStatus::Ok && event.reason == CasReasonCode::None)
            applied.push_back(event.blob_hash);
    });
    backend->takeRequests();
    backend->reply = [&backend, first_key = pending[first_row].key](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess & access)
    {
        auto answers = backend->InMemoryBackend::removeManyIfTokensMatch(removals, access);
        if (removals.front().key == first_key)
            throw Backend::BatchDeleteMarker(
                DB::Exception(DB::ErrorCodes::CAS_DELETE_MARKER, "delete marker on 'foreign'"), std::move(answers));
        return answers;
    };
    auto rows = std::make_shared<PendingDeletesRows>();
    gc.setPhaseSink(recordPendingDeletes(rows));
    ScopedLogCapture capture("CasGc", "warning");
    RoundReport progress;
    DB::Cas::tests::expectThrowsCodeWithMessage(DB::ErrorCodes::CAS_DELETE_MARKER, "'foreign'", [&]
    {
        gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress);
    });

    const auto requests = backend->takeRequests();
    ASSERT_EQ(requests.size(), pending.size() / chunk_size);
    for (size_t i = 0; i < requests.size(); ++i)
        EXPECT_EQ(requests[i], (std::vector<String>{pending[i * chunk_size].key, pending[i * chunk_size + 1].key}));
    EXPECT_TRUE(allBlobsAbsent(*backend, *store));
    EXPECT_EQ(progress.bodies_deleted, kBlobs);
    EXPECT_EQ(progress.deleted, kBlobs);
    EXPECT_EQ(progress.body_delete_failed, 0u);
    ASSERT_EQ(rows->rows.size(), 1u);
    EXPECT_EQ(rows->rows.front().at("delete_chunk_jobs_failed"), 1u);
    EXPECT_EQ(capture.count(fmt::format("shard 0, row {}, 0 keys, first key '{}'", first_row, pending[first_row].key)), 1u);
    std::vector<String> expected_applied;
    for (const auto & entry : pending)
        expected_applied.push_back(blobIdOf(entry.ref));
    EXPECT_EQ(applied, expected_applied);

    const auto after = read_state();
    EXPECT_EQ(after.round, before.round);
    EXPECT_EQ(after.snap_generation, before.snap_generation);
    EXPECT_EQ(after.snap_attempt, before.snap_attempt);
}

namespace
{

void checkWaveBookkeepingErrorPrecedence(DeleteWaveFaultPoint fault_point)
{
    struct ErrorCase
    {
        int request_error;
        int bookkeeping_error;
        bool request_error_wins;
    };
    const ErrorCase cases[] = {
        {DB::ErrorCodes::CAS_DELETE_MARKER, DB::ErrorCodes::LIMIT_EXCEEDED, true},
        {DB::ErrorCodes::CAS_DELETE_MARKER, DB::ErrorCodes::CAS_DELETE_MARKER, true},
        {DB::ErrorCodes::LIMIT_EXCEEDED, DB::ErrorCodes::LIMIT_EXCEEDED, false},
#ifndef DEBUG_OR_SANITIZER_BUILD
        /// Constructing LOGICAL_ERROR aborts in debug and sanitizer builds.
        {DB::ErrorCodes::LOGICAL_ERROR, DB::ErrorCodes::CAS_DELETE_MARKER, false},
        {DB::ErrorCodes::LOGICAL_ERROR, DB::ErrorCodes::LIMIT_EXCEEDED, true},
#endif
    };
    for (const auto & [request_error, bookkeeping_error, request_error_wins] : cases)
    {
        SCOPED_TRACE(fmt::format("request error {}, bookkeeping error {}", request_error, bookkeeping_error));
        constexpr size_t chunk_size = 3;
        auto backend = std::make_shared<HeldFaultsBackend>();
        backend->pinConditionalBatchDeleteSupport(true);
        size_t apply_calls = 0;
        PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
        config.gc_io_concurrency = 2;
        config.gc_shards = 1;
        config.gc_bulk_delete_chunk_keys = chunk_size;
        config.skip_access_check = true;
        config.gc_redelete_apply_hook_for_test = [&](const BlobRef &) { ++apply_calls; };
        auto store = Pool::open(backend, std::move(config));
        Gc gc(store, kGc);
        untimeBlobDeletes(gc);
        gc.setConditionalDeleteKeysPerChunkForTest(chunk_size);
        ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));
        ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));
        const auto pending = previewPendingDeletes(gc);
        ASSERT_EQ(pending.size(), 2 * chunk_size);
        ASSERT_EQ(backend->requests(), 0u);
        OperationForTest op(*backend);
        const auto read_state = [&] { return decodeGcState((*op).read(store->layout().gcStateKey(), Retry::once()).value().bytes); };
        const auto before = read_state();

        /// Both workers take a chunk. The first request fails after the backend removed all three keys in the second.
        backend->hold(1, 1, [&](const auto & removals) { return removals.front().key == pending.front().key; },
            [&](const auto &) -> std::vector<Backend::RawBatchRemoveResult> { throw DB::Exception(request_error, "original delete request"); });
        const auto round_thread = std::this_thread::get_id();
        std::atomic<size_t> pooled_chunks_ended{0};
        std::atomic<size_t> inline_chunks_ended{0};
        size_t fault_hits = 0;
        DeleteTestHooks hooks;
        hooks.chunk_hook = [&](const AdaptiveDeleteChunkSize::ChunkParams &, bool ended)
        {
            if (ended)
                ++(std::this_thread::get_id() == round_thread ? inline_chunks_ended : pooled_chunks_ended);
        };
        hooks.wave_fault_hook = [&](DeleteWaveFaultPoint point)
        {
            if (point != fault_point)
                return;
            ++fault_hits;
            EXPECT_EQ(std::this_thread::get_id(), round_thread);
            EXPECT_EQ(inline_chunks_ended.load(), 1u);
            EXPECT_EQ(pooled_chunks_ended.load(), 1u);
            throw DB::Exception(bookkeeping_error, "injected wave bookkeeping");
        };
        gc.setBlobDeleteTestHooks(std::move(hooks));

        auto rows = std::make_shared<PendingDeletesRows>();
        gc.setPhaseSink(recordPendingDeletes(rows));
        RoundReport progress;
        DB::Cas::tests::expectThrowsCodeWithMessage(request_error_wins ? request_error : bookkeeping_error,
            request_error_wins ? "original delete request" : "injected wave bookkeeping", [&]
        {
            gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress);
        });

        gc.setBlobDeleteTestHooks({});
        EXPECT_EQ(fault_hits, 1u);
        EXPECT_EQ(backend->requests(), 2u);
        for (size_t i = 0; i < pending.size(); ++i)
            EXPECT_EQ(objectPresent(*backend, pending[i].key), i < chunk_size) << pending[i].key;
        EXPECT_EQ(progress.bodies_deleted, chunk_size);
        EXPECT_EQ(progress.deleted, chunk_size);
        EXPECT_EQ(apply_calls, 0u);
        ASSERT_EQ(rows->rows.size(), 1u);
        /// Both requests reached the backend. Only `CollectJobResults` fails before `buildResult` counts the two chunks.
        EXPECT_EQ(rows->rows.front().at("delete_chunks"), fault_point == DeleteWaveFaultPoint::CollectJobResults ? 0u : 2u);
        /// Both faults precede the count of entries without a delete outcome.
        EXPECT_EQ(progress.body_delete_failed, 0u);
        const auto after = read_state();
        EXPECT_EQ(after.round, before.round);
        EXPECT_EQ(after.snap_generation, before.snap_generation);
        EXPECT_EQ(after.snap_attempt, before.snap_attempt);
    }
}

}

TEST(CASGCRedeleteConcurrency, RunnerResultFailurePreservesErrorPrecedence)
{
    checkWaveBookkeepingErrorPrecedence(DeleteWaveFaultPoint::CollectJobResults);
}

/// The detached failure list is destroyed during unwinding. The wave must still have the ranked request error.
TEST(CASGCRedeleteConcurrency, FinishFailurePreservesErrorPrecedence)
{
    checkWaveBookkeepingErrorPrecedence(DeleteWaveFaultPoint::FinishWave);
}

TEST(CASGCRedeleteConcurrency, ApplyFailurePreservesErrorPrecedence)
{
    struct ErrorCase
    {
        std::optional<int> request_error;
        int apply_error;
        bool request_error_wins;
    };
    const ErrorCase cases[] = {
        {DB::ErrorCodes::CAS_DELETE_MARKER, DB::ErrorCodes::LIMIT_EXCEEDED, true},
        {DB::ErrorCodes::CAS_DELETE_MARKER, DB::ErrorCodes::CAS_DELETE_MARKER, true},
        {DB::ErrorCodes::LIMIT_EXCEEDED, DB::ErrorCodes::CAS_DELETE_MARKER, false},
        {DB::ErrorCodes::LIMIT_EXCEEDED, DB::ErrorCodes::LIMIT_EXCEEDED, true},
        {std::nullopt, DB::ErrorCodes::LIMIT_EXCEEDED, false},
    };
    for (const auto & [request_error, apply_error, request_error_wins] : cases)
    {
        SCOPED_TRACE(fmt::format("request error {}, apply error {}", request_error.value_or(0), apply_error));
        constexpr size_t chunk_size = 3;
        bool apply_armed = false;
        std::vector<BlobRef> apply_attempts;
        auto backend = std::make_shared<ChunkSizeRecordingBackend>();
        backend->pinConditionalBatchDeleteSupport(true);
        PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
        config.gc_io_concurrency = 1;
        config.gc_shards = 1;
        config.gc_bulk_delete_chunk_keys = chunk_size;
        config.skip_access_check = true;
        config.gc_redelete_apply_hook_for_test = [&](const BlobRef & ref)
        {
            if (!apply_armed)
                return;
            apply_attempts.push_back(ref);
            if (apply_attempts.size() == 1)
                throw DB::Exception(apply_error, "injected ordered apply");
        };
        auto store = Pool::open(backend, std::move(config));
        Gc gc(store, kGc);
        untimeBlobDeletes(gc);
        gc.setConditionalDeleteKeysPerChunkForTest(chunk_size);
        ASSERT_NO_FATAL_FAILURE(publishThenDrop(*backend, store, gc));
        ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));
        const auto pending = previewPendingDeletes(gc);
        ASSERT_EQ(pending.size(), 2 * chunk_size);
        ASSERT_TRUE(backend->takeRequests().empty());
        OperationForTest op(*backend);
        const auto read_state = [&] { return decodeGcState((*op).read(store->layout().gcStateKey(), Retry::once()).value().bytes); };
        const auto before = read_state();

        /// The first request must delete its keys so ordered apply runs even if the second request stops the wave.
        size_t request_number = 0;
        backend->on_request = [&](size_t)
        {
            if (++request_number == 2 && request_error)
                throw DB::Exception(*request_error, "original delete request");
        };
        apply_armed = true;
        RoundReport progress;
        expectThrowsCodeWithMessage(request_error_wins ? request_error.value() : apply_error,
            request_error_wins ? "original delete request" : "injected ordered apply", [&]
        {
            gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress);
        });
        apply_armed = false;
        backend->on_request = {};

        EXPECT_EQ(apply_attempts, std::vector<BlobRef>{pending.front().ref});
        const size_t expected_deletes = request_error ? chunk_size : pending.size();
        std::vector<std::vector<String>> expected_requests(2);
        for (size_t i = 0; i < pending.size(); ++i)
        {
            expected_requests[i / chunk_size].push_back(pending[i].key);
            EXPECT_EQ(objectPresent(*backend, pending[i].key), i >= expected_deletes) << pending[i].key;
        }
        EXPECT_EQ(backend->takeRequests(), expected_requests);
        EXPECT_EQ(progress.bodies_deleted, expected_deletes);
        EXPECT_EQ(progress.deleted, expected_deletes);
        EXPECT_EQ(progress.body_delete_failed, pending.size() - expected_deletes);
        const auto after = read_state();
        EXPECT_EQ(after.round, before.round);
        EXPECT_EQ(after.snap_generation, before.snap_generation);
        EXPECT_EQ(after.snap_attempt, before.snap_attempt);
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
    untimeBlobDeletes(gc);
    /// Requests of two keys.
    gc.setConditionalDeleteKeysPerChunkForTest(2);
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
        auto store = Pool::open(backend, std::move(config));
        Gc gc(store, kGc);
        gc.setBlobDeleteTestHooks({.wave_stopped_hook = [&]
        {
            std::lock_guard lock(mutex);
            wave_stopped = true;
            changed.notify_all();
        }});
        untimeBlobDeletes(gc);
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

struct StoppedWaveReport
{
    int code = 0;
    String message;
    size_t requests = 0;
};

/// Two requests are in flight. The one for the greater or the lesser keys fails and stops the wave; the other fails
/// transiently after the stop, so the retry of a one-key request is refused. Returns the error the round fails with and
/// the number of requests sent.
StoppedWaveReport runWaveStoppedByOneRequest(
    const int request_error, const bool fails_on_greater_key, const bool worker_runs_out_of_memory = false,
    const size_t keys_per_request = 1)
{
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<String> arrived_keys;
    bool arrival_timed_out = false;
    bool wave_stopped = false;
    auto backend = std::make_shared<ChunkSizeRecordingBackend>();
    backend->pinConditionalBatchDeleteSupport(true);
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
    config.gc_io_concurrency = 2;
    config.gc_shards = 1;
    config.gc_bulk_delete_chunk_keys = keys_per_request;
    config.skip_access_check = true;
    auto store = Pool::open(backend, std::move(config));
    Gc gc(store, kGc);
    const auto report_wave_stopped = [&]
    {
        std::lock_guard lock(mutex);
        wave_stopped = true;
        changed.notify_all();
    };
    DeleteTestHooks hooks;
    std::atomic<bool> out_of_memory_injected{false};
    if (worker_runs_out_of_memory)
    {
        hooks.worker_hook = [&](DeleteWorkerPoint point, std::optional<DeleteQueueSnapshot>)
        {
            if (point == DeleteWorkerPoint::BeforeUnansweredReserve && !out_of_memory_injected.exchange(true))
                throw DB::Exception(DB::ErrorCodes::MEMORY_LIMIT_EXCEEDED, "injected memory limit in a worker");
        };
        hooks.chunk_hook = [&](const AdaptiveDeleteChunkSize::ChunkParams &, bool ended)
        {
            if (ended)
                report_wave_stopped();
        };
    }
    else
        hooks.wave_stopped_hook = report_wave_stopped;
    gc.setBlobDeleteTestHooks(std::move(hooks));
    untimeBlobDeletes(gc);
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
        if (arrival_timed_out || !changed.wait_for(lock, std::chrono::seconds(30), [&] { return arrived_keys.size() >= 2; }))
        {
            /// A late second request must not inject the expected error after the first one timed out.
            arrival_timed_out = true;
            ADD_FAILURE() << "timed out waiting for the second request";
            throw DB::Exception(DB::ErrorCodes::ABORTED, "timed out waiting for the second request");
        }
        const String & other = arrived_keys[0] == key ? arrived_keys[1] : arrived_keys[0];
        if ((key > other) == fails_on_greater_key)
            throw DB::Exception(request_error, "injected failure that stops the wave");
        if (!changed.wait_for(lock, std::chrono::seconds(30), [&] { return wave_stopped; }))
            ADD_FAILURE() << "the first failure did not stop the wave";
        throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "injected failure after the stop");
    };

    StoppedWaveReport report;
    try
    {
        gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative);
        ADD_FAILURE() << "the round did not fail";
    }
    catch (const DB::Exception & e)
    {
        report.code = e.code();
        report.message = e.message();
    }
    backend->reply = {};
    report.requests = backend->takeRequests().size();
    gc.setBlobDeleteTestHooks({});
    return report;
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
        const auto report = runWaveStoppedByOneRequest(DB::ErrorCodes::LOGICAL_ERROR, logical_error_on_greater_key);
        EXPECT_EQ(report.code, DB::ErrorCodes::LOGICAL_ERROR);
        EXPECT_EQ(report.requests, 2u) << "no request is sent after the stop";
    }
}
#endif

TEST(CASGCRedeleteConcurrency, RefusedRetryAfterTheStopDoesNotHideAWorkerOutOfMemory)
{
    for (const bool fails_on_greater_key : {true, false})
    {
        SCOPED_TRACE(fails_on_greater_key);
        const auto report = runWaveStoppedByOneRequest(
            DB::ErrorCodes::CORRUPTED_DATA, fails_on_greater_key, /*worker_runs_out_of_memory=*/true);
        EXPECT_EQ(report.code, DB::ErrorCodes::MEMORY_LIMIT_EXCEEDED) << report.message;
    }
}

TEST(CASGCRedeleteConcurrency, RequestFailedAfterTheStopDoesNotHideTheOneThatStoppedTheWave)
{
    for (const bool fails_on_greater_key : {true, false})
    {
        SCOPED_TRACE(fails_on_greater_key);
        const auto report = runWaveStoppedByOneRequest(
            DB::ErrorCodes::ABORTED, fails_on_greater_key, /*worker_runs_out_of_memory=*/false, /*keys_per_request=*/2);
        EXPECT_NE(report.message.find("injected failure that stops the wave"), String::npos) << report.message;
        EXPECT_EQ(report.requests, 2u) << "no request is sent after the stop";
    }
}

TEST(CASGCRedeleteConcurrencyDeathTest, LogicalErrorOfAOneKeyRequestAborts)
{
    /// GC starts workers in the child. Re-exec so it cannot inherit a thread pool without its threads.
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    CAS_EXPECT_DEATH(
        {
            Poco::AutoPtr<Poco::ConsoleChannel> channel(new Poco::ConsoleChannel(std::cerr));
            auto & logger = Poco::Logger::root();
            logger.setChannel(channel);
            logger.setLevel(Poco::Message::PRIO_FATAL);
            DB::abort_on_logical_error.store(true, std::memory_order_relaxed);
            (void)runWaveStoppedByOneRequest(DB::ErrorCodes::LOGICAL_ERROR, true);
        },
        "injected failure that stops the wave");
}

#if USE_AWS_S3
namespace
{

std::exception_ptr slowDown()
{
    return std::make_exception_ptr(DB::S3Exception(Aws::S3::S3Errors::SLOW_DOWN, "Please reduce your request rate."));
}

using WorkerPoint = DeleteWorkerPoint;

class ChunkCompletionFaultTest : public ::testing::TestWithParam<WorkerPoint> {};

TEST_P(ChunkCompletionFaultTest, ReleasesTrialSlotAndWakesWaiter)
{
    constexpr size_t workers = kBlobTrialMinWorkers;
    /// At one key per regular request, 64 rows admit two concurrent four-key trials.
    constexpr size_t blob_count = 64;
    ChunkSizeFixture fixture(workers);
    auto & gc = *fixture.gc;
    auto & backend = *fixture.backend;
    auto & store = *fixture.store;
    ASSERT_NO_FATAL_FAILURE(publishThenDrop(backend, fixture.store, gc, blob_count));
    size_t pending = 0;
    for (size_t i = 0; i < 8 && pending != blob_count; ++i)
    {
        ASSERT_EQ(runRegularRoundReclaiming(gc).bodies_deleted, 0u);
        store.renewWatermarkOnce();
        pending = previewPendingDeletes(gc).size();
    }
    ASSERT_EQ(pending, blob_count);
    gc.setConditionalDeleteKeysPerChunkForTest(1);
    ASSERT_TRUE(backend.takeRequests().empty());
    OperationForTest op(backend);
    const auto read_state = [&] { return decodeGcState((*op).read(store.layout().gcStateKey(), Retry::once()).value().bytes); };
    const auto before = read_state();
    auto metrics = std::make_shared<PendingDeletesRows>();
    gc.setPhaseSink(recordPendingDeletes(metrics));

    std::mutex mutex;
    std::condition_variable changed;
    std::thread::id faulted_worker;
    std::thread::id held_worker;
    std::array<std::thread::id, workers> waiting_workers{};
    std::thread::id last_waiter;
    size_t waiters_entered = 0;
    size_t waiters_exited = 0;
    size_t trials_taken = 0;
    size_t faulted_ends = 0;
    size_t held_ends = 0;
    size_t fault_hits = 0;
    bool held_reply_ready = false;
    std::optional<DeleteQueueSnapshot> queue_before_fault;
    std::optional<DeleteQueueSnapshot> queue_after_fault;
    std::optional<DeleteQueueSnapshot> queue_at_held_exit;
    std::vector<String> faulted_keys;
    const auto fault_point = GetParam();

    std::atomic<size_t> hook_calls{0};
    DeleteTestHooks hooks;
    hooks.chunk_hook = [&](const AdaptiveDeleteChunkSize::ChunkParams & chunk, bool ended)
    {
        ++hook_calls;
        if (chunk.kind != AdaptiveDeleteChunkSize::Kind::TrialLarger)
            return;
        std::lock_guard lock(mutex);
        const auto worker = std::this_thread::get_id();
        if (!ended)
        {
            if (trials_taken++ == 0)
                faulted_worker = worker;
            else
                held_worker = worker;
        }
        else if (worker == faulted_worker)
            ++faulted_ends;
        else if (worker == held_worker)
            ++held_ends;
    };
    hooks.worker_hook = [&](WorkerPoint point, std::optional<DeleteQueueSnapshot> queue_snapshot)
    {
        ++hook_calls;
        std::lock_guard lock(mutex);
        const auto worker = std::this_thread::get_id();
        if (point == fault_point && worker == faulted_worker)
        {
            ++fault_hits;
            throw DB::Exception(DB::ErrorCodes::LIMIT_EXCEEDED, "injected trial completion failure");
        }
        const auto waiter = std::ranges::find(waiting_workers, worker);
        if (point == WorkerPoint::WaitForWork)
        {
            if (waiter == waiting_workers.end() && waiters_entered < waiting_workers.size())
            {
                waiting_workers[waiters_entered++] = worker;
                if (waiters_entered == workers - 2)
                {
                    last_waiter = worker;
                    queue_before_fault = queue_snapshot;
                }
            }
        }
        else if (point == WorkerPoint::ExitWorker && worker == held_worker)
            queue_at_held_exit = queue_snapshot;
        else if (point == WorkerPoint::ExitWorker && waiter != waiting_workers.end())
        {
            *waiter = {};
            ++waiters_exited;
            if (worker == last_waiter)
                queue_after_fault = queue_snapshot;
        }
        changed.notify_all();
    };
    gc.setBlobDeleteTestHooks(std::move(hooks));
    backend.reply = [&](const std::vector<Backend::RawConditionalRemove> & removals, TransportAccess & access)
    {
        std::unique_lock lock(mutex);
        const auto worker = std::this_thread::get_id();
        if (worker == faulted_worker)
        {
            /// The last worker to enter the queue wait starts waiting after every ordinary completion notification.
            /// An earlier waiter could still be reacquiring the queue mutex after such a notification.
            EXPECT_TRUE(changed.wait_for(lock, std::chrono::seconds(30),
                [&] { return held_reply_ready && last_waiter != std::thread::id{}; }));
            for (const auto & removal : removals)
                faulted_keys.push_back(removal.key);
            lock.unlock();
            EXPECT_EQ(gc.blobDeleteTrialLargerSlotsForTest(), 2u);
            std::vector<Backend::RawBatchRemoveResult> reply(removals.size(), std::unexpected(slowDown()));
            reply.front() = backend.remove(removals.front().key, removals.front().expected_token, access);
            EXPECT_EQ(reply.front().value(), Backend::RawRemoval::Removed);
            return reply;
        }
        if (worker == held_worker)
        {
            held_reply_ready = true;
            changed.notify_all();
            EXPECT_TRUE(changed.wait_for(lock, std::chrono::seconds(30), [&] { return queue_after_fault.has_value(); }));
            lock.unlock();
            EXPECT_EQ(gc.blobDeleteTrialLargerSlotsForTest(), 1u);
        }
        else
            lock.unlock();
        return backend.InMemoryBackend::removeManyIfTokensMatch(removals, access);
    };

    ScopedLogCapture capture("CasGc", "warning");
    RoundReport progress;
    expectThrowsCodeWithMessage(DB::ErrorCodes::LIMIT_EXCEEDED, "injected trial completion failure", [&]
    {
        gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress);
    });
    backend.reply = {};
    gc.setBlobDeleteTestHooks({});

    EXPECT_EQ(trials_taken, 2u);
    EXPECT_EQ(fault_hits, 1u);
    EXPECT_EQ(waiters_entered, workers - 2);
    EXPECT_EQ(waiters_exited, waiters_entered);
    EXPECT_EQ(faulted_ends, 1u);
    EXPECT_EQ(held_ends, 1u);
    ASSERT_TRUE(queue_before_fault.has_value());
    ASSERT_TRUE(queue_after_fault.has_value());
    ASSERT_TRUE(queue_at_held_exit.has_value());
    EXPECT_EQ(queue_before_fault->in_flight, 2u);
    EXPECT_EQ(queue_after_fault->in_flight, 1u);
    EXPECT_EQ(queue_at_held_exit->in_flight, 0u);
    /// The last waiter must see no queued keys even if the worker failed just before requeuing the unanswered keys.
    EXPECT_EQ(queue_before_fault->queued_keys, 0u);
    EXPECT_EQ(queue_after_fault->queued_keys, 0u);
    EXPECT_EQ(gc.blobDeleteTrialLargerSlotsForTest(), 0u);
    ASSERT_GE(faulted_keys.size(), 2u);
    const size_t recorded_in_faulted_chunk = fault_point == WorkerPoint::BeforeRetryInsert ? 1 : 0;
    const size_t expected_pending = faulted_keys.size() - recorded_in_faulted_chunk;
    EXPECT_EQ(capture.count(fmt::format("CAS gc: {} re-delete entries remained pending after a failure", expected_pending)), 1u)
        << capture.captured();
    const size_t expected_recorded_deletes = blob_count - expected_pending;
    EXPECT_EQ(progress.deleted, expected_recorded_deletes);
    EXPECT_EQ(progress.bodies_deleted, expected_recorded_deletes);
    ASSERT_EQ(metrics->rows.size(), 1u);
    /// The backend removed one key and returned `SlowDown` for the rest. Both faults occur before the worker
    /// requeues those keys or adds the throttle responses to the wave statistics.
    EXPECT_EQ(metrics->total("delete_blob_throttle_answers"), 0u);
    EXPECT_EQ(metrics->total("delete_blob_keys_resent"), 0u);
    std::map<String, size_t> sends;
    for (const auto & request : backend.takeRequests())
        for (const String & key : request)
            ++sends[key];
    for (const String & key : faulted_keys)
        EXPECT_EQ(sends[key], 1u) << key;
    EXPECT_FALSE(objectPresent(backend, faulted_keys.front()));
    std::map<String, size_t> expected_recovery_sends;
    for (size_t i = 1; i < faulted_keys.size(); ++i)
    {
        EXPECT_TRUE(objectPresent(backend, faulted_keys[i]));
        expected_recovery_sends.emplace(faulted_keys[i], 1u);
    }
    const auto after = read_state();
    EXPECT_EQ(after.round, before.round);
    EXPECT_EQ(after.snap_generation, before.snap_generation);
    EXPECT_EQ(after.snap_attempt, before.snap_attempt);

    const size_t calls_before_recovery = hook_calls.load();
    store.renewWatermarkOnce();
    EXPECT_EQ(runRegularRoundReclaiming(gc).deleted, expected_recovery_sends.size());
    EXPECT_EQ(hook_calls.load(), calls_before_recovery);
    sends.clear();
    for (const auto & request : backend.takeRequests())
        for (const String & key : request)
            ++sends[key];
    EXPECT_EQ(sends, expected_recovery_sends);
    EXPECT_TRUE(allBlobsAbsent(backend, store, blob_count));
    EXPECT_EQ(read_state().round, before.round + 1);
}

INSTANTIATE_TEST_SUITE_P(CASGCRedeleteConcurrency, ChunkCompletionFaultTest,
    ::testing::Values(WorkerPoint::BeforeUnansweredReserve, WorkerPoint::BeforeRetryInsert),
    [](const ::testing::TestParamInfo<WorkerPoint> & fault_case)
    {
        return fault_case.param == WorkerPoint::BeforeUnansweredReserve ? "BeforeUnansweredReserve" : "BeforeRetryInsert";
    });

}

/// S3 refuses a request with `SlowDown` once too many keys are in flight on the prefix. A request of 128 that gets one
/// lowers the size and sets a ceiling of 32: every key is still deleted, and the ceiling outlives the round. The refusal
/// counts as a throttle answer.
TEST(CASGCRedeleteConcurrency, ThrottledRequestSetsACeilingThatOutlivesTheRound)
{
    ChunkSizeFixture fixture(/*concurrency=*/1);
    uint64_t next_blob = 1;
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
    const auto answers = countDeleteAnswers(*fixture.store);

    EXPECT_EQ(fixture.reclaim(first), repeated({{1, 128}, {31, 32}, {1, 8}}));
    EXPECT_EQ(rows->total("delete_blob_throttle_answers"), 1u);
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), 128u);
    EXPECT_EQ(answers->deleted(), 1000u);
    EXPECT_EQ(rows->total(GcKey::blob_delete_errors), 0u);
    EXPECT_EQ(rows->last("delete_blob_keys_ceiling"), 32u);

    EXPECT_EQ(fixture.reclaim(second), repeated({{9, 32}, {1, 12}}));
    EXPECT_EQ(rows->last("delete_blob_keys_ceiling"), 32u) << "the next round keeps the ceiling";
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 32u);
}

/// A reply that answers every key but one, refused with `SlowDown`: the answered keys are settled, the refused one is
/// resent alone, and the size drops to the new ceiling of a quarter of the request.
TEST(CASGCRedeleteConcurrency, PerKeySlowDownSetsTheCeilingAndKeepsTheSettledKeys)
{
    ChunkSizeFixture fixture(/*concurrency=*/1);
    uint64_t next_blob = 1;
    fixture.gc->setConditionalDeleteKeysPerChunkForTest(64);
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
    const auto answers = countDeleteAnswers(*fixture.store);
    fixture.backend->takeRequests();

    EXPECT_EQ(fixture.reclaim(set), repeated({{1, 64}, {1, 1}, {8, 16}, {1, 8}}));
    const auto requests = fixture.backend->takeRequests();
    ASSERT_GE(requests.size(), 2u);
    EXPECT_EQ(requests[1], (std::vector<String>{requests[0][throttled]})) << "the store never sees the answered keys again";
    EXPECT_EQ(rows->total("delete_blob_throttle_answers"), 1u);
    EXPECT_EQ(rows->total("delete_blob_keys_resent"), 1u);
    EXPECT_EQ(answers->deleted(), 200u);
    EXPECT_EQ(answers->absent(), 0u);
    EXPECT_EQ(rows->last("delete_blob_keys_ceiling"), 16u);
    EXPECT_EQ(fixture.gc->conditionalDeleteKeysPerChunk(), 16u);
}
#endif

/// Every delete is answered before the apply walk throws: the round fails, and both the event and the `blobs_deleted`
/// count of the attempt keep the answered deletes.
TEST(CASObjectEvents, GCFailedRoundKeepsDeletedCounts)
{
    auto state = std::make_shared<ApplyHookState>();
    auto backend = std::make_shared<InMemoryBackend>();
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
    config.gc_io_concurrency = 4;
    config.gc_redelete_apply_hook_for_test = [state](const BlobRef & ref)
    {
        if (state->armed.load() && ref == state->target)
        {
            state->armed.store(false);
            throw std::runtime_error("injected apply fault");
        }
    };
    auto store = Pool::open(backend, std::move(config));
    Gc gc(store, kGc);
    publishThenDrop(*backend, store, gc);
    ASSERT_NO_FATAL_FAILURE(driveUntilAllGraduated(*backend, gc, store, kFaultedBlob));
    state->target = blobRefOf(kFaultedBlob);
    state->armed.store(true);
    const uint64_t deleted_before = ProfileEvents::global_counters[ProfileEvents::CASBlobsDeleted];

    RoundReport progress;
    EXPECT_ANY_THROW(gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::Authoritative, &progress));

    ASSERT_TRUE(allBlobsAbsent(*backend, *store));
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASBlobsDeleted] - deleted_before, kBlobs);
    EXPECT_EQ(progress.deleted, kBlobs);
    EXPECT_EQ(progress.bodies_deleted, kBlobs);
}
