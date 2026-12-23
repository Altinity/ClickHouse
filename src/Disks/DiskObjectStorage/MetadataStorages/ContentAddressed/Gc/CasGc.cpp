#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasManifestEvent.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasOrphanManifestSweepSchedule.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasTextFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasBlobInDegree.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasBlobIntents.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasBlobIntentFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasEvent.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasExceptionLog.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcPhaseTimer.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasNamespaceJanitor.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcShardPlan.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasOrphanManifestSweep.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRefCkptFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasRefCatalog.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasRefProtocol.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRefLogFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRefSnapshotFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasCodecUtil.h>
#include <IO/ReadBufferFromMemory.h>
#include <IO/WriteBufferFromString.h>
#include <Common/CurrentThread.h>
#include <Common/Exception.h>
#include <Common/LockMemoryExceptionInThread.h>
#include <Common/ProfileEvents.h>
#include <Common/Stopwatch.h>
#include <Common/logger_useful.h>
#include <Common/scope_guard_safe.h>
#include <Common/threadPoolCallbackRunner.h>
#include <base/defines.h>
#include <base/scope_guard.h>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <exception>
#include <limits>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <ostream>
#include <set>
#include <span>
#include <tuple>
#include <variant>

namespace CurrentMetrics
{
    extern const Metric LocalThread;
    extern const Metric LocalThreadActive;
    extern const Metric LocalThreadScheduled;
}

namespace ProfileEvents
{
    extern const Event CASBlobsDeleted;
    extern const Event CASBlobsDeletedBytes;
    extern const Event CASManifestsDeleted;
    extern const Event CASGCFoldsSuppressed;
    extern const Event CASGCRetiredBodyDeleteFailed;
    extern const Event CASMountsFencedByGC;
    extern const Event CASGCIntentCreatesUnconfirmed;
    extern const Event CASGCUndecodableBlobBody;
    extern const Event CASGCStuckRemovals;
    extern const Event CASGCNamespaceCleanupLeaks;
    extern const Event CASGCUnappliedFoldedTransactions;
    extern const Event CASGCReadAheadHits;
    extern const Event CASGCReadAheadMisses;
    extern const Event CASGCReadAheadWasted;
    extern const Event CASRefCleanupStoppedAuthorityUnverified;
}

namespace DB
{
namespace ErrorCodes
{
    extern const int ABORTED;
    extern const int BAD_ARGUMENTS;
    extern const int CANNOT_SCHEDULE_TASK;
    extern const int CAS_DELETE_MARKER;
    extern const int CORRUPTED_DATA;
    extern const int LIMIT_EXCEEDED;
    extern const int UNKNOWN_FORMAT_VERSION;
    extern const int LOGICAL_ERROR;
    extern const int NETWORK_ERROR;
    extern const int NOT_IMPLEMENTED;
}
}

namespace DB::Cas
{

namespace
{

/// Soft limit on the namespace janitor's phase: no page starts after it, the page in progress finishes.
constexpr uint64_t kJanitorBudgetMs = 20'000;

/// Once per family per round, so the events equal the sums of the per-family phase metrics.
void incrementReadAheadEvents(const ReadFamilyStats & stats)
{
    ProfileEvents::increment(ProfileEvents::CASGCReadAheadHits, stats.takes - stats.unhinted);
    ProfileEvents::increment(ProfileEvents::CASGCReadAheadMisses, stats.unhinted);
    ProfileEvents::increment(ProfileEvents::CASGCReadAheadWasted, stats.issued - stats.takes);
}

/// `issued` and `takes` also count the reads nobody hinted, which were read inline rather than ahead.
void recordReadFamily(GcPhaseTimer & timer, const ReadFamilyKeys & keys, const ReadFamilyStats & stats)
{
    timer.metric(keys.reads_ahead, stats.issued - stats.unhinted);
    timer.metric(keys.reads_ahead_used, stats.takes - stats.unhinted);
    timer.metric(keys.reads_inline, stats.unhinted);
    timer.metric(keys.wait_microseconds, stats.wait_ns / 1000);
    incrementReadAheadEvents(stats);
}

GcState decodeGenerationFourGcState(std::string_view bytes)
{
    GcState state = decodeGcState(bytes);
    requireGenerationFourGcState(state);
    return state;
}

/// Whether a `LIST` of `gc/gen/` shows any key: one page of at most one key.
bool gcGenerationsListed(CasOperation & op, const Layout & layout)
{
    const String first_generation = layout.gcGenPrefix(0);
    const String top = first_generation.substr(0, first_generation.size() - 2);
    return !op.list(top, /*cursor=*/{}, /*limit=*/1, Retry::standard()).keys.empty();
}

/// What one janitor delete job did with its chunk.
struct WriteOnceJobResult
{
    uint64_t deleted = 0;
    uint64_t leaked = 0;
    uint64_t requests = 0;
    String error;
    /// The failure of a job whose query had stopped: the caller propagates it rather than publishing the page.
    std::exception_ptr stopped_query_failure;
};

/// Deletes `chunk` as one request. A storage that refuses the batch gets one request per key, each
/// accounted on its own, so a failure late in the chunk leaks only the keys it did not delete.
void removeChunkWriteOnceCountingKeys(CasOperation & op, const std::vector<WriteOnceKey> & chunk, WriteOnceJobResult & result)
{
    ++result.requests;
    try
    {
        op.removeManyWriteOnce(chunk, Retry::standard());
        result.deleted += chunk.size();
        return;
    }
    catch (const Exception & e)
    {
        /// A query's stored cause is no batch-capability refusal, whatever its code.
        if (e.code() != ErrorCodes::NOT_IMPLEMENTED || isQueryStoredCause(std::current_exception()))
            throw;
    }
    for (const WriteOnceKey & key : chunk)
    {
        ++result.requests;
        try
        {
            op.removeManyWriteOnce({key}, Retry::standard());
            ++result.deleted;
        }
        catch (...)
        {
            /// A stopped query sends no further delete; the job's catch accounts the rest of the chunk.
            if (queryStopRequested())
                throw;
            ++result.leaked;
            if (result.error.empty())
                result.error = getCurrentExceptionMessage(false);
        }
    }
}


/// Defined below; forward-declared so the post-CAS hand-off delete in `runRegularRound` can
/// reach the same wholesale LIST-delete helper the retention prune uses.
uint64_t deletePrefixWholesale(CasOperation & op, const String & prefix, uint64_t bounded_remaining,
                               bool * out_fully_drained = nullptr);

/// The text an incarnation carries into the event log. Persisted and live incarnations render the
/// same way, so the column speaks one vocabulary whichever half of the pipeline wrote the row.
String renderIncarnation(const PersistedEtag & token)
{
    return token.dialect + ":" + token.value;
}

/// The attempt and the incarnation of a row about one retired blob entry.
void describeRetiredBlob(CasEvent & e, const GcEventRound & event_round, const RetiredEntry & entry)
{
    event_round.stamp(e);
    e.blob_hash = blobIdOf(entry.ref);
    e.object_version = renderIncarnation(entry.token);
}

/// The `attempts` of a hold row at `position`: 1 on its first round, and two more than the carried retry count
/// while the hold stays at the same position, because that count is raised only after this round's row.
UInt64 holdAttempts(const std::optional<RefHold> & carried_hold, const RefTxnId & position)
{
    if (carried_hold && carried_hold->offending_position == position)
        return UInt64{carried_hold->retry_count} + 2;
    return 1;
}

/// The cursor a held namespace's walk reached, for the `error` of its hold row: `ref_log_id` holds the offending
/// position there.
String resolvedThroughText(const RefTxnId & resolved_through)
{
    return "resolved through " + (resolved_through == RefTxnId{} ? String("none") : renderRefTxnId(resolved_through));
}

}

std::set<UInt128> RefPlan::lifeIds() const
{
    std::set<UInt128> out;
    for (const auto & [life_id, row] : rows)
        out.insert(life_id);
    return out;
}

std::vector<NamespaceLifeId> RefPlan::lives() const
{
    std::vector<NamespaceLifeId> out;
    out.reserve(rows.size());
    for (const auto & [life_id, row] : rows)
        out.push_back(row.life);
    return out;
}

std::map<UInt128, RefLifeFoldState> RefPlan::parentFoldStates() const
{
    std::map<UInt128, RefLifeFoldState> out;
    for (const auto & [life_id, row] : rows)
        if (row.has_parent_fold_state)
            out.emplace(life_id, row.fold_state);
    return out;
}

std::map<UInt128, RefLifeFoldState> RefPlan::successorFoldStates() const
{
    std::map<UInt128, RefLifeFoldState> out;
    for (const auto & [life_id, row] : rows)
        out.emplace(life_id, row.fold_state);
    return out;
}

size_t RefPlan::changedRows() const
{
    return std::count_if(rows.begin(), rows.end(), [](const auto & item)
    {
        const RefWalkPlanRow & row = item.second;
        return row.tail_observation
            && row.fold_state.coverage.last_folded_ref_id < *row.tail_observation;
    });
}

std::optional<String> stuckRemovalWarning(
    const RefWalkPlanRow & row, uint64_t current_round, uint64_t threshold_rounds,
    const Layout & layout)
{
    if (!row.removal_started_round || row.fold_state.cleanup_evidence)
        return std::nullopt;
    const uint64_t started = *row.removal_started_round;
    if (current_round < started || current_round - started < threshold_rounds)
        return std::nullopt;

    const uint64_t age = current_round - started;
    const std::optional<RefHold> & hold = row.fold_state.coverage.hold;
    if (hold && hold->reason == HoldReason::BodyUndecodable)
        return fmt::format(
            "CAS GC namespace removal is stuck: namespace='{}', life_id={}, removal_started_round={}, "
            "current_round={}, age_rounds={}; cleanup evidence is absent because ref-log body '{}' is unreadable; "
            "restore the exact object or recreate the pool",
            row.life.ns.string(), u128ToHex(row.life.incarnation), started, current_round, age,
            layout.refLogKey(row.life, hold->offending_position));

    return fmt::format(
        "CAS GC namespace removal is stuck: namespace='{}', life_id={}, removal_started_round={}, "
        "current_round={}, age_rounds={}; cleanup evidence is absent because terminal has not folded",
        row.life.ns.string(), u128ToHex(row.life.incarnation), started, current_round, age);
}

RefPlan buildRefWalkPlan(RoundInput && round_input)
{
    RefPlan plan{std::move(round_input.ref_scan), std::move(round_input.catalog_cut)};
    const CasRefCatalog::Snapshot & catalog_cut = plan.catalog_cut;
    const RefScanSummary & ref_scan = plan.ref_scan;
    catalog_cut.life_index.throwIfAmbiguous("CAS ref walk plan");

    /// The sole admission loop. Everything below can only find one of these rows.
    for (const CatalogEntry & entry : catalog_cut.catalog.entries)
    {
        if (entry.state == NsState::Creating)
            continue;
        plan.rows.emplace(entry.incarnation, RefWalkPlanRow{
            .life = NamespaceLifeId::fromCatalogEntry(entry.ns, entry.incarnation),
            .fold_state = {},
            .removal_started_round = entry.removal_started_round,
            .has_parent_fold_state = false,
            .tail_observation = std::nullopt});
    }

    for (const auto & [life_id, state] : ref_scan.parent_ref_lives)
    {
        const auto it = plan.rows.find(life_id);
        if (it == plan.rows.end())
        {
            /// The ordinary end of a namespace's life: its removal completed, GC deleted the catalog
            /// row, and the parent seal still carries the fold state of a life the current cut no
            /// longer names. There is nothing to attach it to and nothing for anyone to do, so this
            /// is counted, not narrated -- a per-drop log line would be pure noise, and it could not
            /// discriminate the expected case from an illegitimately vanished row anyway: this site
            /// sees only the absence, never the evidence. The signal lives in the round's own
            /// `parent_namespaces_dropped` phase metric; proving that a row disappeared WITHOUT a
            /// completed removal belongs to fsck, which can compare against the removal evidence.
            ++plan.dropped_parent_rows;
            continue;
        }
        it->second.fold_state = state;
        it->second.has_parent_fold_state = true;
    }
    for (const UInt128 & life_id : ref_scan.listed_lives)
        if (!plan.rows.contains(life_id))
            ++plan.dropped_listed_lives;
    for (const auto & [life_id, tail] : ref_scan.max_log_by_life)
    {
        const auto it = plan.rows.find(life_id);
        if (it == plan.rows.end())
        {
            ++plan.dropped_tails;
            continue;
        }
        it->second.tail_observation = tail;
    }
    return plan;
}

namespace
{
/// A test hook run inside a ref-log decode. `armed` keeps production decodes off the mutex: only a test that set a
/// probe pays for it.
class DecodeProbe
{
public:
    void set(std::function<void()> probe_)
    {
        std::lock_guard lock(mutex);
        probe = std::move(probe_);
        armed.store(static_cast<bool>(probe), std::memory_order_relaxed);
    }

    void run()
    {
        if (!armed.load(std::memory_order_relaxed))
            return;
        std::function<void()> current;
        {
            std::lock_guard lock(mutex);
            current = probe;
        }
        if (current)
            current();
    }

private:
    std::atomic<bool> armed{false};
    std::mutex mutex;
    std::function<void()> probe;
};

DecodeProbe planned_record_decode_probe;
DecodeProbe walk_record_decode_probe;
}

namespace tests
{

RefPlan buildRefWalkPlanForTest(RefScanSummary ref_scan, CasRefCatalog::Snapshot catalog_cut)
{
    return buildRefWalkPlan(RoundInput{std::move(ref_scan), std::move(catalog_cut)});
}

void setPlannedRecordDecodeProbeForTest(std::function<void()> probe)
{
    planned_record_decode_probe.set(std::move(probe));
}

void setWalkRecordDecodeProbeForTest(std::function<void()> probe)
{
    walk_record_decode_probe.set(std::move(probe));
}

}

bool shouldDeferRound(size_t changed_shards, bool row_decision_due, uint64_t rounds_since_last_fold,
                      uint64_t fold_threshold, uint64_t fold_max_defer_rounds)
{
    if (row_decision_due)
        return false;
    if (changed_shards >= fold_threshold)
        return false;
    if (rounds_since_last_fold >= fold_max_defer_rounds)
        return false;
    return true;
}

Gc::Gc(PoolPtr store_, UInt128 gc_id_, std::function<uint64_t()> now_ms_fn_,
       std::function<uint64_t()> mono_ms_fn_, LoggerPtr log_)
    : store(std::move(store_))
    , gc_id(gc_id_)
    , logger(log_ ? std::move(log_) : getLogger("CasGc"))
    , now_ms_fn(std::move(now_ms_fn_))
    , mono_ms_fn(std::move(mono_ms_fn_))
{
    if (!store)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Cas::Gc: store must not be null");
    if (gc_id == UInt128(0))
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Cas::Gc: gc_id must not be 0 (reserved for 'lease never held')");
    if (store->poolConfig().gc_stuck_removal_rounds == 0)
        throw Exception(ErrorCodes::BAD_ARGUMENTS,
            "Cas::Gc: gc_stuck_removal_rounds must be nonzero");
    if (store->poolConfig().intent_sweep_list_budget_keys == 0)
        throw Exception(ErrorCodes::BAD_ARGUMENTS,
            "Cas::Gc: intent_sweep_list_budget_keys must be nonzero");
    if (!now_ms_fn)
        now_ms_fn = []() -> uint64_t
        {
            return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
        };
    /// Use `store->bootMsNow()`, not the raw static `Pool::bootMs()`
    /// -- the latter bypasses the Pool's own injectable `config.boot_ms_fn`, so a time-controlled test
    /// that fakes the mount's clock via `boot_ms_fn` (but constructs a `Gc` without an explicit
    /// `mono_ms_fn`) would silently run its GC-side threshold math against the REAL wall clock while the
    /// mount side runs against the fake one -- two desynced clocks passing for the same test.
    /// `bootMsNow()` already falls back to `bootMs()` itself when no `boot_ms_fn` is injected, so
    /// production (no test seam in play) is unaffected.
    if (!mono_ms_fn)
        mono_ms_fn = [s = store]() -> uint64_t { return s->bootMsNow(); };
    mono_us_fn = [] { return clock_gettime_ns(CLOCK_MONOTONIC) / 1000; };
    blob_chunk_size = BlobChunkSize(
        store->poolConfig().gc_blob_delete_initial_chunk_keys, store->poolConfig().gc_blob_delete_max_keys_in_flight);
    /// The GC I/O pool (read-ahead, the fold's jobs, the orphan-sweep planning reads, the `DeleteScheduledBlobs`
    /// fan-out and the namespace janitor's batch deletes), built here (ctor body), not in a member-initializer, so
    /// it can read `store->poolConfig()` after the null check above.
    /// The queue is unbounded. The fold's hint sites and jobs bound themselves by `GcReadAhead::window` and
    /// `FoldJobs::window`; `redeleteBlobs` and the janitor enqueue their whole batch.
    const size_t io_concurrency = std::max<size_t>(1, store->poolConfig().gc_io_concurrency);
    /// Keep `shutdown_on_exception` false: every task on this pool stores its exception in a promise or in its callback
    /// runner's future, and no caller invokes `wait` on this pool.
    io_pool = std::make_unique<ThreadPool>(
        CurrentMetrics::LocalThread, CurrentMetrics::LocalThreadActive, CurrentMetrics::LocalThreadScheduled,
        /*max_threads*/ io_concurrency, /*max_free_threads*/ io_concurrency, /*queue_size*/ 0,
        /*shutdown_on_exception*/ false);
    io_pool_refuse_at_for_test = store->poolConfig().gc_io_pool_refuse_at_for_test;
}

void Gc::runNamespaceJanitor(
    const GcState & leased_state, bool suppress_destructive, uint64_t cleanup_evidence_rows)
{
    GcPhaseTimer t(phase_hooks, GcPhase::DeleteRemovedNamespaceObjects);
    t.metric(GcKey::namespaces_with_cleanup_evidence, cleanup_evidence_rows);
    t.metric(GcKey::is_deletion_suppressed, suppress_destructive ? 1 : 0);
    NamespaceJanitorResult janitor_result;
    bool budget_exhausted = false;
    /// Runs before `t` emits its row, also when a stopped owner ends the pass by exception: a later pass cannot count
    /// the keys that this one deleted.
    SCOPE_EXIT_SAFE({
        if (janitor_result.leaked)
            ProfileEvents::increment(ProfileEvents::CASGCNamespaceCleanupLeaks, janitor_result.leaked);
        t.metric(GcKey::removed_namespace_pages, janitor_result.pages);
        t.metric(GcKey::removed_namespace_objects_listed, janitor_result.keys);
        t.metric(GcKey::removed_namespace_objects_deleted, janitor_result.deleted);
        t.metric(GcKey::removed_namespace_objects_leaked, janitor_result.leaked);
        t.metric(GcKey::delete_requests, janitor_result.delete_requests);
        t.metric(GcKey::is_time_budget_exhausted, budget_exhausted ? 1 : 0);
    });
    try
    {
        CasRequests & requests = store->openRequests();
        const Layout & layout = store->layout();
        NamespaceJanitor janitor(requests, layout, CasOperation::kCasListPageKeys,
            [this](CasOperation & op, const std::vector<WriteOnceKey> & keys, NamespaceJanitorResult & out)
            {
                removeWriteOnceOnIoPool(op, keys, out);
            });
        const uint64_t deadline_ms = mono_ms_fn() + kJanitorBudgetMs;
        while (true)
        {
            /// ONE authority read per page, made here rather than from the predicate: the janitor's
            /// operation samples its liveness before every request, and a page walks up to a thousand keys.
            refreshAuthority(leased_state.lease.seq);
            const NamespaceJanitorResult page = janitor.runOnePage(
                suppress_destructive, [this] { return authority_held; }, /*first_page_of_pass=*/janitor_result.pages == 0);
            janitor_result.pages += page.pages;
            janitor_result.keys += page.keys;
            janitor_result.deleted += page.deleted;
            janitor_result.leaked += page.leaked;
            janitor_result.delete_requests += page.delete_requests;
            t.publish(janitor_result.pages, std::nullopt,
                {{GcKey::removed_namespace_pages, janitor_result.pages}, {GcKey::removed_namespace_objects_listed, janitor_result.keys},
                 {GcKey::removed_namespace_objects_deleted, janitor_result.deleted}, {GcKey::delete_requests, janitor_result.delete_requests}});
            for (const String & anomaly : page.anomalies)
                LOG_WARNING(logger, "CAS namespace janitor: {}", anomaly);
            if (!page.more)
                break;
            if (mono_ms_fn() >= deadline_ms)
            {
                budget_exhausted = true;
                break;
            }
        }
    }
    catch (const std::exception & e)
    {
        rethrowIfStoppedOwnersFailure();
        LOG_WARNING(logger, "CAS namespace janitor stopped this round: {}", e.what());
    }
}

void Gc::removeWriteOnceOnIoPool(CasOperation & op, const std::vector<WriteOnceKey> & keys, NamespaceJanitorResult & out)
{
    const size_t chunk_keys = bulkDeleteChunkKeys();
    std::vector<std::vector<WriteOnceKey>> chunks;
    for (size_t begin = 0; begin < keys.size(); begin += chunk_keys)
        chunks.emplace_back(keys.begin() + begin, keys.begin() + std::min(keys.size(), begin + chunk_keys));

    /// One per chunk, written by its job and read after every job finished.
    std::vector<WriteOnceJobResult> results(chunks.size());
    ThreadPoolCallbackRunnerLocal<void> runner(*io_pool, ThreadName::CAS_GC_JANITOR);
    std::vector<std::shared_ptr<ThreadPoolCallbackRunnerLocal<void>::Task>> handles;
    handles.reserve(chunks.size());
    SCOPE_EXIT_SAFE({ ThreadPoolCallbackRunnerLocal<void>::waitForAllToFinish(handles); });
    size_t scheduled = 0;
    String refusal;
    for (; scheduled < chunks.size(); ++scheduled)
    {
        try
        {
            if (io_pool_refuse_at_for_test == scheduled)
            {
                io_pool_refuse_at_for_test.reset();
                throw Exception(ErrorCodes::CANNOT_SCHEDULE_TASK, "Injected CAS namespace janitor enqueue refusal at index {}", scheduled);
            }
            /// The round thread waits for every job before it refreshes `authority_held` again.
            handles.emplace_back(runner.enqueueAndGiveOwnership(
                [this, chunk = &chunks[scheduled], result = &results[scheduled], admitted_generation = op.generation(),
                 group = CurrentThread::getGroup()]
                {
                    /// Outside the catch: a worker that sent nothing has no leak to count, and its failure must end the page.
                    throwUnlessInThreadGroup(group, "CAS namespace janitor delete worker");
                    try
                    {
                        CasOperation job_op = store->openRequests().resume(admitted_generation, [this] { return authority_held; });
                        removeChunkWriteOnceCountingKeys(job_op, *chunk, *result);
                    }
                    catch (...)
                    {
                        result->leaked = chunk->size() - result->deleted;
                        result->error = getCurrentExceptionMessage(false);
                        if (queryStopRequested())
                            result->stopped_query_failure = std::current_exception();
                    }
                }));
        }
        catch (...)
        {
            refusal = getCurrentExceptionMessage(false);
            break;
        }
    }
    ThreadPoolCallbackRunnerLocal<void>::waitForAllToFinish(handles);

    for (size_t i = 0; i < scheduled; ++i)
    {
        handles[i]->future.get();
        out.deleted += results[i].deleted;
        out.leaked += results[i].leaked;
        out.delete_requests += results[i].requests;
        if (results[i].leaked)
            out.anomalies.push_back(fmt::format(
                "leaked {} dead-life objects starting at '{}': batch delete failed: {}",
                results[i].leaked, chunks[i].front().str(), results[i].error));
    }
    for (size_t i = 0; i < scheduled; ++i)
        if (results[i].stopped_query_failure)
            std::rethrow_exception(results[i].stopped_query_failure);
    /// Leak-only like a failed request: the keys stay for the cursor's next pass over this page.
    uint64_t unscheduled = 0;
    for (size_t i = scheduled; i < chunks.size(); ++i)
        unscheduled += chunks[i].size();
    if (unscheduled)
    {
        out.leaked += unscheduled;
        out.anomalies.push_back(fmt::format(
            "leaked {} dead-life objects starting at '{}': delete job not scheduled: {}",
            unscheduled, chunks[scheduled].front().str(), refusal));
    }
}

namespace
{
/// `removeChunkWriteOnceOrOneByOne`, calling `on_keys_deleted`, when set, with the key count of each request that completed.
uint64_t removeChunkReportingKeys(
    CasOperation & op,
    const std::vector<WriteOnceKey> & chunk,
    const Retry & policy,
    const std::function<void(size_t)> & on_keys_deleted)
{
    try
    {
        op.removeManyWriteOnce(chunk, policy);
    }
    catch (const Exception & e)
    {
        /// A query's stored cause is no batch-capability refusal, whatever its code.
        if (e.code() != ErrorCodes::NOT_IMPLEMENTED || isQueryStoredCause(std::current_exception()))
            throw;
        for (const WriteOnceKey & key : chunk)
        {
            op.removeManyWriteOnce({key}, policy);
            if (on_keys_deleted)
                on_keys_deleted(1);
        }
        /// +1: the failed bulk attempt above is itself a call this helper made.
        return 1 + chunk.size();
    }
    if (on_keys_deleted)
        on_keys_deleted(chunk.size());
    return 1;
}
}

uint64_t removeChunkWriteOnceOrOneByOne(CasOperation & op, const std::vector<WriteOnceKey> & chunk, const Retry & policy)
{
    return removeChunkReportingKeys(op, chunk, policy, {});
}

namespace
{
/// Deletes `cohort` as consecutive requests of at most `request_keys` keys; returns the call count.
/// `on_keys_deleted`, when set, gets the key count of each request that completed.
uint64_t removeCohortWriteOnce(
    CasOperation & op,
    const std::vector<WriteOnceKey> & cohort,
    size_t request_keys,
    const Retry & policy,
    const std::function<void(size_t)> & on_keys_deleted = {})
{
    uint64_t calls = 0;
    for (size_t begin = 0; begin < cohort.size(); begin += request_keys)
    {
        const size_t end = std::min(cohort.size(), begin + request_keys);
        const std::vector<WriteOnceKey> request(cohort.begin() + begin, cohort.begin() + end);
        calls += removeChunkReportingKeys(op, request, policy, on_keys_deleted);
    }
    return calls;
}
}

size_t Gc::bulkDeleteChunkKeys() const
{
    const uint64_t configured = store->poolConfig().gc_bulk_delete_chunk_keys;
    const uint64_t storage_limit = store->poolBackendPtr()->bulkDeleteKeyLimit();
    return std::clamp<size_t>(std::min(configured, storage_limit), 1, kBulkDeleteMaxKeys);
}

void BlobChunkSize::Sums::add(const uint64_t elapsed, const uint64_t chunk_keys)
{
    elapsed_us += std::min(elapsed, kMaxSampleUs);
    keys += chunk_keys;
}

void BlobChunkSize::startWave(const size_t limit, const size_t workers, const size_t rows)
{
    wave_limit = std::max<size_t>(limit, 1);
    wave_workers = std::max<size_t>(workers, 1);
    wave_bound = std::min(wave_limit, std::max<size_t>(1, max_keys_in_flight / wave_workers));
    wave_trials = wave_workers >= kBlobTrialMinWorkers && wave_limit > 1 && rows >= trialAdmissionKeys();
}

size_t BlobChunkSize::current() const
{
    const size_t held = ceiling_keys ? std::min(keys, ceiling_keys) : keys;
    return std::clamp<size_t>(held, 1, wave_bound);
}

size_t BlobChunkSize::largerTrialKeys() const
{
    return std::min(kBlobTrialStep * current(), wave_bound);
}

size_t BlobChunkSize::trialAdmissionKeys() const
{
    /// Four passes of every worker at the current size, then each tried size's samples.
    return kBlobTrialSamples * (wave_workers * current() + largerTrialKeys() + 1);
}

void BlobChunkSize::startRoundIfDue(const size_t keys_left)
{
    if (trialRunning() || pause_left || !wave_trials || keys_left < trialAdmissionKeys())
        return;
    const size_t size = current();
    const auto tried = [&](const size_t trial_keys) -> size_t
    {
        return trial_keys == size || (ceiling_keys && trial_keys > ceiling_keys) ? 0 : trial_keys;
    };
    const size_t larger_keys = tried(largerTrialKeys());
    const size_t single_keys = tried(1);
    if (!larger_keys && !single_keys)
        return;
    ++rounds;
    larger = {};
    larger.keys = larger_keys;
    single = {};
    single.keys = single_keys;
    regular = {};
    regular_answered = 0;
}

void BlobChunkSize::endRound()
{
    larger = {};
    single = {};
    regular = {};
    regular_answered = 0;
}

BlobChunkSize::Chunk BlobChunkSize::take(const size_t available, const size_t share, const size_t keys_left)
{
    startRoundIfDue(keys_left);
    const size_t fits = std::min(available, std::max<size_t>(share, 1));
    /// The tried size with fewer requests taken goes first, the larger one on a tie.
    Arm * arm = nullptr;
    Kind arm_kind = Kind::Regular;
    for (const Kind kind : {Kind::TrialLarger, Kind::TrialSingle})
    {
        Arm & candidate = kind == Kind::TrialLarger ? larger : single;
        const bool open = candidate.keys && candidate.taken < kBlobTrialSamples
            && inFlight(kind) < kBlobTrialWorkersPerSize && candidate.keys <= fits;
        if (open && (!arm || candidate.taken < arm->taken))
        {
            arm = &candidate;
            arm_kind = kind;
        }
    }
    if (arm)
    {
        ++arm->taken;
        ++inFlight(arm_kind);
        return Chunk{.keys = arm->keys, .kind = arm_kind, .changes_at_take = changes, .round_at_take = rounds};
    }
    if (const size_t recovery_keys = recoveryKeys(fits))
    {
        recovery_due = false;
        ++inFlight(Kind::Recovery);
        return Chunk{.keys = recovery_keys, .kind = Kind::Recovery, .changes_at_take = changes, .round_at_take = rounds};
    }
    const size_t size = next(wave_limit);
    const size_t keys_now = std::min(size, fits);
    return Chunk{.keys = keys_now, .kind = Kind::Regular, .full = keys_now == size, .changes_at_take = changes, .round_at_take = rounds};
}

void BlobChunkSize::release(const Chunk & chunk)
{
    if (chunk.kind == Kind::Regular)
        return;
    size_t & slots = inFlight(chunk.kind);
    chassert(slots > 0);
    if (slots)
        --slots;
}

void BlobChunkSize::onAnswered(const Chunk & chunk, const std::chrono::microseconds elapsed, const uint64_t attempt_timeout_ms)
{
    release(chunk);
    if (!fresh(chunk))
        return;
    const uint64_t elapsed_us = static_cast<uint64_t>(std::max<int64_t>(elapsed.count(), 0));
    /// Slower than half the attempt timeout; 128 bits because the timeout setting has no upper bound.
    if (static_cast<unsigned __int128>(elapsed_us) * 2 > static_cast<unsigned __int128>(attempt_timeout_ms) * 1000)
        onBadAnswer(chunk);
    else if (chunk.kind == Kind::Regular)
        countRegularAnswer(chunk, elapsed_us);
    else if (chunk.kind == Kind::Recovery)
        onRecoveryAnswered(chunk);
    else if (inRunningRound(chunk))
        countTrialAnswer(chunk, elapsed_us);
}

size_t BlobChunkSize::onFailed(const Chunk & chunk)
{
    release(chunk);
    if (fresh(chunk))
        onBadAnswer(chunk);
    return std::max<size_t>(1, chunk.keys / 2);
}

void BlobChunkSize::onPartlyAnswered(const Chunk & chunk)
{
    release(chunk);
    if (fresh(chunk))
        onBadAnswer(chunk);
}

void BlobChunkSize::onAbandoned(const Chunk & chunk)
{
    release(chunk);
    /// Another worker may take the request the round still needs.
    if (chunk.trial() && inRunningRound(chunk))
        --armOf(chunk).taken;
    /// A final failure would repeat on the next recovery request, so it waits for the end of a full hold.
    if (chunk.kind == Kind::Recovery && fresh(chunk))
        hold_left = hold_length;
}

void BlobChunkSize::countRegularAnswer(const Chunk & chunk, const uint64_t elapsed_us)
{
    const bool sample = chunk.full && inRunningRound(chunk);
    if (sample)
    {
        regular.add(elapsed_us, chunk.keys);
        ++regular_answered;
    }
    if (old_ceiling && chunk.keys > old_ceiling && ++clean_above_old_ceiling >= kBlobChunkCeilingHoldMin)
    {
        hold_length = kBlobChunkCeilingHoldMin;
        old_ceiling = 0;
        clean_above_old_ceiling = 0;
    }
    if (!trialRunning() && pause_left)
        --pause_left;
    if (reversal_guard_left)
        --reversal_guard_left;
    if (hold_left && --hold_left == 0)
        endHold();
    /// After the countdowns: this answer counts toward the reversal guard the verdict checks.
    if (sample && roundComplete())
        decideRound();
}

void BlobChunkSize::countTrialAnswer(const Chunk & chunk, const uint64_t elapsed_us)
{
    Arm & arm = armOf(chunk);
    arm.sums.add(elapsed_us, chunk.keys);
    ++arm.answered;
    if (roundComplete())
        decideRound();
}

bool BlobChunkSize::roundComplete() const
{
    const auto done = [](const Arm & a) { return !a.keys || a.answered >= kBlobTrialSamples; };
    return trialRunning() && done(larger) && done(single) && regular_answered >= kBlobTrialRegularSamples;
}

void BlobChunkSize::decideRound()
{
    using Wide = unsigned __int128;
    const auto wins = [&](const Arm & arm)
    {
        if (!arm.keys || !arm.sums.elapsed_us || !arm.sums.keys || !regular.elapsed_us || !regular.keys)
            return false;
        return Wide{kBlobTrialWinDenominator} * arm.sums.elapsed_us * regular.keys
            <= Wide{kBlobTrialWinNumerator} * regular.elapsed_us * arm.sums.keys;
    };
    const Arm * winner = nullptr;
    if (wins(larger) && wins(single))
        winner = Wide{single.sums.elapsed_us} * larger.sums.keys < Wide{larger.sums.elapsed_us} * single.sums.keys ? &single : &larger;
    else if (wins(larger))
        winner = &larger;
    else if (wins(single))
        winner = &single;

    size_t new_keys = winner ? winner->keys : 0;
    /// A size cheap for two trial workers can be dear for all of them; turning straight back would flip every round.
    if (new_keys && reversal_guard_left && (new_keys < current()) == (moved_from < keys))
        new_keys = 0;
    if (!new_keys)
    {
        endRound();
        pause_left = kBlobTrialPause;
        return;
    }
    change(new_keys, ceiling_keys, current());
    pause_left = 0;
}

void BlobChunkSize::change(const size_t new_keys, const size_t new_ceiling, const size_t verdict_from)
{
    /// A change of the ceiling alone keeps the last verdict and its guard.
    if (verdict_from || new_keys != keys)
    {
        moved_from = verdict_from;
        reversal_guard_left = verdict_from ? kBlobTrialPause : 0;
    }
    keys = new_keys;
    ceiling_keys = new_ceiling;
    recovery_due = false;
    ++changes;
    endRound();
}

void BlobChunkSize::onBadAnswer(const Chunk & chunk)
{
    if (wave_limit <= 1)
        return;
    const size_t size = current();
    /// The last size that worked below the request.
    size_t worked = std::max<size_t>(1, chunk.keys / 4);
    if (chunk.kind == Kind::TrialLarger || chunk.kind == Kind::Recovery)
        worked = size;
    else if (moved_from && moved_from < size && chunk.keys == size)
        worked = moved_from;
    const size_t new_ceiling = ceiling_keys ? std::min(ceiling_keys, worked) : worked;
    hold_left = hold_length;
    hold_length = std::min(hold_length * 4, kBlobChunkCeilingHoldMax);
    old_ceiling = 0;
    clean_above_old_ceiling = 0;
    ++ceiling_lowerings;
    /// A lower size starts the next round at once; the same size waits as after a round that moved nothing.
    pause_left = new_ceiling < size ? 0 : kBlobTrialPause;
    change(std::min(keys, new_ceiling), new_ceiling);
}

void BlobChunkSize::endHold()
{
    /// A hold after an abandoned recovery request has no ceiling and keeps the one the hold before it removed.
    if (ceiling_keys)
    {
        old_ceiling = ceiling_keys;
        clean_above_old_ceiling = 0;
    }
    change(keys, 0);
    recovery_due = keys < initial_keys;
}

size_t BlobChunkSize::recoveryKeys(const size_t fits) const
{
    if (!recovery_due || wave_trials || in_flight[static_cast<size_t>(Kind::Recovery)])
        return 0;
    const size_t configured = std::clamp<size_t>(initial_keys, 1, wave_bound);
    return configured > current() && configured <= fits ? configured : 0;
}

void BlobChunkSize::onRecoveryAnswered(const Chunk & chunk)
{
    change(chunk.keys, ceiling_keys);
}

size_t Gc::conditionalDeleteKeyLimit() const
{
    const uint64_t storage_limit = store->poolBackendPtr()->conditionalBatchDeleteKeyLimit();
    return std::clamp<uint64_t>(std::min(store->poolConfig().gc_bulk_delete_chunk_keys, storage_limit), 1, kBulkDeleteMaxKeys);
}

size_t Gc::conditionalDeleteKeysPerChunk() const
{
    const size_t limit = conditionalDeleteKeyLimit();
    std::lock_guard lock(blob_chunk_mutex);
    return blob_chunk_size.next(limit);
}

size_t Gc::conditionalDeleteKeysCeiling() const
{
    std::lock_guard lock(blob_chunk_mutex);
    return blob_chunk_size.ceiling();
}

void Gc::sendIntentDeletes(CasOperation & op, const std::vector<WriteOnceKey> & keys, size_t * delivered)
{
    const size_t request_keys = bulkDeleteChunkKeys();
    for (size_t begin = 0; begin < keys.size(); begin += request_keys)
    {
        const std::vector<WriteOnceKey> chunk(keys.begin() + begin, keys.begin() + std::min(keys.size(), begin + request_keys));
        try
        {
            removeChunkReportingKeys(op, chunk, Retry::standard(), [&](size_t deleted_keys)
            {
                if (delivered)
                    *delivered += deleted_keys;
            });
        }
        catch (Exception & e)
        {
            /// A refusal carries the store's text only; the round's error must name what it failed to delete.
            addMessageUnlessQueryStoredCause(e, fmt::format("while deleting {} blob intents starting at '{}'", chunk.size(),
                chunk.front().str()));
            throw;
        }
    }
}

void Gc::applyRedeleteOutcome(RedeleteRoundContext & ctx, const BodyDelete & body_delete, const Removal removal)
{
    const RetiredEntry & entry = body_delete.entry;
    if (const auto & hook = store->poolConfig().gc_redelete_apply_hook_for_test)
        hook(entry.ref);
    const OutcomeKind outcome_kind = removal == Removal::Removed ? OutcomeKind::Deleted
        : removal == Removal::Gone                               ? OutcomeKind::Absent
                                                                 : OutcomeKind::Replaced;
    OutcomeEntry outcome{.kind = entry.kind, .ref = entry.ref, .token = entry.token, .outcome = outcome_kind};
    /// The delete was sent: an answer of "gone" is the store's, not an absence seen before sending. A mismatch
    /// (a writer recreated the incarnation) deleted nothing; the fresh incarnation is a live object.
    EventEmitter{*store}.emit(
        [&](CasEvent & e)
        {
            switch (removal)
            {
                case Removal::Removed:
                    classifyEvent(e, CasLogEventType::BlobDelete, CasEventStatus::Ok);
                    break;
                case Removal::Gone:
                    classifyEvent(e, CasLogEventType::BlobDelete, CasEventStatus::Ok, CasReasonCode::ObjectAbsent);
                    break;
                case Removal::Mismatch:
                    classifyEvent(e, CasLogEventType::BlobDelete, CasEventStatus::Conflict);
                    break;
            }
            describeRetiredBlob(e, ctx.event_round, entry);
            e.gc_condemn_round_number = entry.condemn_round;
            /// The `HEAD` that decided the delete, not the row: a standing row's size is unknown.
            if (body_delete.observed)
            {
                e.payload_bytes = body_delete.observed->size;
                e.stored_bytes = body_delete.observed->size + store->poolMeta().blob_header_len;
            }
        });
    /// The audit row is observability only -- the conditional delete already executed
    /// regardless of this cap. Skipping it here bounds the per-shard `GcOutcomes` body without
    /// skipping or deferring any destructive work.
    ctx.outcome_tallies[ctx.shard].add(outcome_kind);
    if (ctx.round_work_budget.admitOutcomeRow(ctx.shard, outcome))
        ctx.outcomes[ctx.shard].entries.push_back(std::move(outcome));
}

Gc::IoJobsResult Gc::runRedeleteIoJobs(
    ThreadPool & pool, const size_t workers, const CasOperation & op, const Liveness & liveness,
    const std::function<void(CasOperation &)> & job)
{
    IoJobsResult result;
    ThreadPoolCallbackRunnerLocal<void> runner(pool, ThreadName::CAS_GC_REDELETE);
    std::vector<std::shared_ptr<ThreadPoolCallbackRunnerLocal<void>::Task>> handles;
    handles.reserve(workers);

    SCOPE_EXIT_SAFE({ ThreadPoolCallbackRunnerLocal<void>::waitForAllToFinish(handles); });

    const uint64_t admitted_generation = op.generation();
    try
    {
        for (; result.scheduled + 1 < workers; ++result.scheduled)
        {
            if (io_pool_refuse_at_for_test == result.scheduled)
            {
                io_pool_refuse_at_for_test.reset();
                throw Exception(
                    ErrorCodes::CANNOT_SCHEDULE_TASK, "Injected CAS GC re-delete enqueue refusal at index {}", result.scheduled);
            }
            handles.emplace_back(runner.enqueueAndGiveOwnership(
                [&job, &liveness, pool_store = store, admitted_generation, group = CurrentThread::getGroup()]
                {
                    throwUnlessInThreadGroup(group, "CAS GC re-delete worker");
                    CasOperation job_op = pool_store->openRequests().resume(admitted_generation, liveness);
                    job(job_op);
                }));
        }
    }
    catch (...)
    {
        result.job_schedule_error = IndexedException{result.scheduled, std::current_exception()};
    }

    std::exception_ptr inline_error;
    if (!result.job_schedule_error || result.scheduled > 0)
    {
        result.ran_inline = true;
        try
        {
            CasOperation job_op = store->openRequests().resume(admitted_generation, liveness);
            job(job_op);
        }
        catch (...)
        {
            inline_error = std::current_exception();
        }
    }

    ThreadPoolCallbackRunnerLocal<void>::waitForAllToFinish(handles);
    for (const auto & handle : handles)
    {
        try
        {
            handle->future.get();
        }
        catch (...)
        {
            result.job_errors.push_back(std::current_exception());
        }
    }
    if (inline_error)
        result.job_errors.push_back(inline_error);
    return result;
}

namespace
{

enum class ChunkFailure : uint8_t
{
    /// The keys left unanswered go back to the queue.
    Requeue,
    /// Final for the keys left unanswered; the other chunks go on.
    Final,
    /// A one-key chunk ran out of retries on a store or transport fault: final for its key, a bad answer for the size.
    Exhausted,
    /// Final, and no worker takes another chunk.
    StopWave,
};

/// Only a transient store or transport failure of a one-attempt request is sent again. A one-key chunk already ran out
/// of retries, and a refusal, a credential failure or a local fault would fail the same way again.
ChunkFailure classifyChunkFailure(const std::exception_ptr & error, const CasOperation & op, const size_t keys)
{
    if (ownerStopRequested() || op.lostAdmission())
        return ChunkFailure::StopWave;
    try
    {
        std::rethrow_exception(error);
    }
    catch (const Exception & e)
    {
        const int code = e.code();
        if (code == ErrorCodes::CAS_DELETE_MARKER || code == ErrorCodes::LOGICAL_ERROR || code == ErrorCodes::ABORTED)
            return ChunkFailure::StopWave;
        /// `isTransientStoreFault` accepts these, but the same request would fail the same way.
        if (code == ErrorCodes::LIMIT_EXCEEDED || isMemoryLimitExceeded(e))
            return ChunkFailure::Final;
        if (!isTransientStoreFault(e))
            return ChunkFailure::Final;
        return keys > 1 ? ChunkFailure::Requeue : ChunkFailure::Exhausted;
    }
    catch (const std::exception & e)
    {
        if (!isTransientStoreFault(e))
            return ChunkFailure::Final;
        return keys > 1 ? ChunkFailure::Requeue : ChunkFailure::Exhausted;
    }
    catch (...)
    {
        return ChunkFailure::Final;
    }
}

/// The order in which a round reports its failures. A `LOGICAL_ERROR` stops the wave, so the retries refused after the
/// stop must not hide it.
enum class ReportRank : uint8_t
{
    DeleteMarker,
    LogicalError,
    Other,
};

const char * requestKindName(const BlobChunkSize::Chunk & chunk)
{
    if (chunk.trial())
        return "trial request";
    return chunk.kind == BlobChunkSize::Kind::Recovery ? "recovery request" : "request";
}

ReportRank reportRank(const std::exception_ptr & error)
{
    try
    {
        std::rethrow_exception(error);
    }
    catch (const Exception & e)
    {
        if (e.code() == ErrorCodes::CAS_DELETE_MARKER)
            return ReportRank::DeleteMarker;
        if (e.code() == ErrorCodes::LOGICAL_ERROR)
            return ReportRank::LogicalError;
        return ReportRank::Other;
    }
    catch (...)
    {
        return ReportRank::Other;
    }
}

}

void Gc::redeleteBlobs(
    RedeleteRoundContext & ctx,
    const std::vector<BodyDelete> & entries,
    ThreadPool & pool,
    size_t concurrency,
    const Layout & layout,
    CasOperation & op)
{
    if (entries.empty())
        return;

    const size_t limit = conditionalDeleteKeyLimit();
    const uint64_t attempt_timeout_ms = store->poolConfig().cas_request_budget.attempt_timeout_ms;

    /// Rows of `entries` still to send, in fold order. Rows a failed request put back go out at most `max_keys` at a time.
    struct Batch
    {
        std::vector<size_t> rows;
        size_t next = 0;
        size_t max_keys = 0;
        bool resend = false;
    };
    enum class Row : uint8_t
    {
        Unsent,
        Answered,
        Failed,
    };
    struct FailedChunk
    {
        size_t first_row;
        size_t keys;
        std::exception_ptr error;
        ReportRank rank;
    };

    /// Everything up to `queue_changed` is guarded by `blob_chunk_mutex`, as `blob_chunk_size` is.
    std::deque<Batch> queue;
    {
        std::vector<size_t> all_rows(entries.size());
        std::iota(all_rows.begin(), all_rows.end(), size_t{0});
        queue.push_back(Batch{.rows = std::move(all_rows), .max_keys = limit});
    }
    /// Keys not yet taken, over every batch of the queue.
    size_t queued_keys = entries.size();
    size_t takes = 0;
    size_t in_flight = 0;
    /// A failure stopped the wave: no worker takes another chunk.
    bool stopped = false;
    std::vector<Row> rows(entries.size(), Row::Unsent);
    std::vector<Removal> removals(entries.size());
    std::vector<FailedChunk> failed_chunks;
    uint64_t chunks_sent = 0;
    uint64_t chunks_requeued = 0;
    std::exception_ptr first_requeue_error;
    uint64_t ceiling_lowerings = 0;
    String first_ceiling_lowering;
    ConditionalDeleteAttemptStats attempt_stats;
    /// The first delete marker or `LOGICAL_ERROR` of a request, kept before any bookkeeping that allocates: an
    /// allocation failure after it must not be what the round reports.
    std::exception_ptr ranked_error;
    std::condition_variable queue_changed;

    /// Every worker gets a request even when the wave is smaller than `workers` requests of the current size.
    const size_t workers = std::min(std::max<size_t>(concurrency, 1), entries.size());
    {
        std::lock_guard lock(blob_chunk_mutex);
        blob_chunk_size.startWave(limit, workers, entries.size());
    }
    SCOPE_EXIT({
        std::lock_guard lock(blob_chunk_mutex);
        blob_chunk_size.endWave();
    });

    const auto worker = [&](CasOperation & job_op)
    {
        while (true)
        {
            std::vector<size_t> chunk_rows;
            BlobChunkSize::Chunk chunk;
            {
                std::unique_lock lock(blob_chunk_mutex);
                /// An empty queue is not the end while chunks are in flight: a failed one puts its keys back.
                queue_changed.wait(lock, [&] { return stopped || !queue.empty() || in_flight == 0; });
                if (stopped || queue.empty())
                    return;
                Batch & batch = queue.front();
                /// Each pass of `workers` takes splits the keys left evenly, so a small wave keeps every worker busy
                /// for one round trip instead of a few workers for several.
                const size_t takes_left_in_pass = workers - takes % workers;
                const size_t share = (queued_keys + takes_left_in_pass - 1) / takes_left_in_pass;
                const size_t available = std::min(batch.max_keys, batch.rows.size() - batch.next);
                /// Allocated before `take`: a trial or recovery slot it hands out is freed only by the end of the request.
                chunk_rows.reserve(available);
                chunk = blob_chunk_size.take(available, share, queued_keys);
                const auto first = batch.rows.begin() + static_cast<std::ptrdiff_t>(batch.next);
                chunk_rows.assign(first, first + static_cast<std::ptrdiff_t>(chunk.keys));
                batch.next += chunk.keys;
                queued_keys -= chunk.keys;
                ++takes;
                if (batch.resend)
                    attempt_stats.keys_resent += chunk.keys;
                if (batch.next == batch.rows.size())
                    queue.pop_front();
                ++in_flight;
                ++chunks_sent;
                if (blob_chunk_hook)
                    blob_chunk_hook(chunk, false);
            }

            /// A worker that throws past its chunk stops the wave, so no other worker waits for that chunk forever. The
            /// chunk ends in `blob_chunk_size` exactly once, here when its answer did not reach it.
            bool settled = false;
            bool released = false;
            SCOPE_EXIT({
                if (settled)
                    return;
                {
                    std::lock_guard lock(blob_chunk_mutex);
                    --in_flight;
                    if (!released)
                        blob_chunk_size.onAbandoned(chunk);
                    if (blob_chunk_hook)
                        blob_chunk_hook(chunk, true);
                    stopped = true;
                }
                queue_changed.notify_all();
            });

            /// Counted right after the answer, before the bookkeeping that can fail the round. The event and the report
            /// are counted together, so `CASBlobsDeleted` and `blobs_deleted` of `system.cas_gc_log` count the same deletes.
            const auto count_answered_delete = [&](size_t row, Removal removal)
            {
                ++ctx.report.bodies_deleted;
                switch (removal)
                {
                    case Removal::Removed:
                        break;
                    case Removal::Gone:
                        ++ctx.report.absent;
                        break;
                    case Removal::Mismatch:
                        ++ctx.report.replaced;
                        return;
                }
                ++ctx.report.deleted;
                ProfileEvents::increment(ProfileEvents::CASBlobsDeleted);
                ProfileEvents::increment(ProfileEvents::CASBlobsDeletedBytes, entries[row].entry.size);
            };
            std::vector<Removal> answer;
            /// Filled on a throw too: the keys a reply settled before the request failed.
            std::vector<std::optional<Removal>> answered;
            ConditionalDeleteAttemptStats chunk_stats;
            std::exception_ptr error;
            ChunkFailure failure = ChunkFailure::Final;
            uint64_t elapsed_us = 0;
            try
            {
                std::vector<ConditionalRemove> request;
                request.reserve(chunk.keys);
                for (const size_t row : chunk_rows)
                {
                    /// The fold authorized this incarnation using this exact raw token.
                    chassert(entries[row].observed);
                    request.push_back({layout.blobKey(entries[row].entry.ref), entries[row].observed->etag});
                }
                /// One attempt for a multi-key chunk: what it left unanswered comes back through the queue.
                const uint64_t started_us = mono_us_fn();
                answer = job_op.removeManyByConditional(
                    request, chunk.keys == 1 ? Retry::standard() : Retry::once(), &chunk_stats, &answered);
                const uint64_t answered_us = mono_us_fn();
                elapsed_us = answered_us > started_us ? answered_us - started_us : 0;
            }
            catch (...)
            {
                error = std::current_exception();
                if (const ReportRank rank = reportRank(error); rank != ReportRank::Other)
                {
                    std::lock_guard lock(blob_chunk_mutex);
                    if (!ranked_error || rank < reportRank(ranked_error))
                        ranked_error = error;
                }
                failure = classifyChunkFailure(error, job_op, chunk.keys);
            }

            std::vector<size_t> unanswered;
            bool partly_answered = false;
            if (error)
            {
                unanswered.reserve(chunk_rows.size());
                for (size_t i = 0; i < chunk_rows.size(); ++i)
                {
                    if (i < answered.size() && answered[i])
                        partly_answered = true;
                    else
                        unanswered.push_back(chunk_rows[i]);
                }
            }
            const size_t unanswered_keys = unanswered.size();

            bool stopped_wave = false;
            size_t size_before = 0;
            size_t size_after = 0;
            size_t ceiling_before = 0;
            size_t ceiling_after = 0;
            {
                std::lock_guard lock(blob_chunk_mutex);
                size_before = blob_chunk_size.next(limit);
                ceiling_before = blob_chunk_size.ceiling();
                const uint64_t lowerings_before = blob_chunk_size.lowerings();
                if (!error)
                {
                    chassert(answer.size() == chunk_rows.size());
                    for (size_t i = 0; i < chunk_rows.size(); ++i)
                    {
                        rows[chunk_rows[i]] = Row::Answered;
                        removals[chunk_rows[i]] = answer[i];
                        count_answered_delete(chunk_rows[i], answer[i]);
                    }
                    blob_chunk_size.onAnswered(chunk, std::chrono::microseconds(static_cast<int64_t>(elapsed_us)), attempt_timeout_ms);
                    released = true;
                }
                else
                {
                    for (size_t i = 0; i < answered.size(); ++i)
                    {
                        if (!answered[i])
                            continue;
                        rows[chunk_rows[i]] = Row::Answered;
                        removals[chunk_rows[i]] = *answered[i];
                        count_answered_delete(chunk_rows[i], *answered[i]);
                    }
                    if (failure == ChunkFailure::Requeue && !unanswered.empty())
                    {
                        /// A partial answer says the store is up: only its unanswered keys go back, at the same size.
                        size_t max_keys = chunk.keys;
                        if (partly_answered)
                            blob_chunk_size.onPartlyAnswered(chunk);
                        else
                            max_keys = blob_chunk_size.onFailed(chunk);
                        released = true;
                        queued_keys += unanswered.size();
                        queue.push_front(Batch{.rows = std::move(unanswered), .max_keys = max_keys, .resend = true});
                        if (!first_requeue_error)
                            first_requeue_error = error;
                        ++chunks_requeued;
                    }
                    else
                    {
                        if (failure == ChunkFailure::Exhausted)
                            blob_chunk_size.onFailed(chunk);
                        else
                            blob_chunk_size.onAbandoned(chunk);
                        released = true;
                        failed_chunks.push_back(
                            FailedChunk{unanswered.empty() ? chunk_rows.front() : unanswered.front(), unanswered.size(), error,
                                reportRank(error)});
                        for (const size_t row : unanswered)
                            rows[row] = Row::Failed;
                        if (failure == ChunkFailure::StopWave)
                            stopped = stopped_wave = true;
                    }
                }
                attempt_stats.attempts_no_response += chunk_stats.attempts_no_response;
                attempt_stats.keys_resent += chunk_stats.keys_resent;
                attempt_stats.throttle_answers += chunk_stats.throttle_answers;
                size_after = blob_chunk_size.next(limit);
                ceiling_after = blob_chunk_size.ceiling();
                if (blob_chunk_size.lowerings() != lowerings_before && !ceiling_lowerings++)
                {
                    const String answer_text = !error ? fmt::format("was answered after {} ms", elapsed_us / 1000)
                        : partly_answered ? fmt::format("left {} keys unanswered: {}", unanswered_keys, getExceptionMessage(error, false))
                                          : fmt::format("failed: {}", getExceptionMessage(error, false));
                    first_ceiling_lowering = fmt::format("a {} of {} keys {}; the ceiling is {} keys for {} answered requests",
                        requestKindName(chunk), chunk.keys, answer_text, ceiling_after, blob_chunk_size.ceilingHold());
                }
                if (blob_chunk_hook)
                    blob_chunk_hook(chunk, true);
                --in_flight;
                settled = true;
            }
            queue_changed.notify_all();
            if (const auto & hook = store->poolConfig().gc_blob_wave_stopped_hook_for_test; stopped_wave && hook)
                hook();
            if (size_after != size_before)
                LOG_DEBUG(logger, "CAS gc: blob delete requests go from {} to {} keys after a {} {} (round {}, shard {})", size_before,
                    size_after, requestKindName(chunk), error ? "that failed" : fmt::format("answered in {} ms", elapsed_us / 1000),
                    ctx.event_round.round_number, ctx.shard);
            /// Only a hold that ends removes the ceiling; a bad answer sets or lowers it.
            if (ceiling_before && ceiling_after == 0)
                LOG_DEBUG(logger, "CAS gc: the blob delete request ceiling of {} keys ended (round {}, shard {})", ceiling_before,
                    ctx.event_round.round_number, ctx.shard);
        }
    };
    /// Refuses every attempt after the stop, a retry of a one-key request already taken included.
    const Liveness wave_running = [this, &stopped]
    {
        std::lock_guard lock(blob_chunk_mutex);
        return !stopped;
    };
    std::exception_ptr first_error;
    try
    {
        const uint64_t wave_started_us = mono_us_fn();
        const IoJobsResult jobs = runRedeleteIoJobs(pool, workers, op, wave_running, worker);
        const uint64_t wave_ended_us = mono_us_fn();
        ctx.delete_blob_wave_microseconds += wave_ended_us > wave_started_us ? wave_ended_us - wave_started_us : 0;

        ctx.delete_chunks += chunks_sent;
        ctx.delete_jobs_scheduled += jobs.scheduled;
        ctx.delete_attempt_stats.attempts_no_response += attempt_stats.attempts_no_response;
        ctx.delete_attempt_stats.keys_resent += attempt_stats.keys_resent;
        ctx.delete_attempt_stats.throttle_answers += attempt_stats.throttle_answers;
        ctx.delete_chunk_jobs_failed += failed_chunks.size();
        ctx.delete_blob_keys_per_chunk = conditionalDeleteKeysPerChunk();

        if (ceiling_lowerings)
            LOG_WARNING(logger, "CAS gc: {} slow or failed blob delete requests lowered the request ceiling (round {}, shard {}); "
                "the first: {}", ceiling_lowerings, ctx.event_round.round_number, ctx.shard, first_ceiling_lowering);
        if (chunks_requeued)
            LOG_WARNING(logger, "CAS gc: {} blob delete requests failed and their unanswered keys went back to the queue "
                "(round {}, shard {}): {}", chunks_requeued, ctx.event_round.round_number, ctx.shard, getExceptionMessage(first_requeue_error, false));

        /// The rank decides which failure the round reports, then fold order.
        std::ranges::sort(failed_chunks, {}, [](const FailedChunk & chunk) { return std::pair{chunk.rank, chunk.first_row}; });
        std::vector<std::exception_ptr> errors;
        uint64_t rows_not_deleted = 0;
        for (const FailedChunk & chunk : failed_chunks)
        {
            /// The store may already have removed some bodies. The next round rechecks every pending row.
            rows_not_deleted += chunk.keys;
            errors.push_back(chunk.error);
        }
        /// A refusal such as `AccessDenied` repeats for every request of the wave: one warning names the first.
        if (!failed_chunks.empty())
        {
            const FailedChunk & first = failed_chunks.front();
            const String others = failed_chunks.size() == 1 ? ""
                : fmt::format("; {} more requests failed for good with {} keys", failed_chunks.size() - 1, rows_not_deleted - first.keys);
            LOG_WARNING(logger, "CAS gc: delete chunk job failed (round {}, shard {}, row {}, {} keys, first key '{}'): {}{}",
                ctx.event_round.round_number, ctx.shard, first.first_row, first.keys, layout.blobKey(entries[first.first_row].entry.ref),
                getExceptionMessage(first.error, false), others);
        }
        for (const auto & error : jobs.job_errors)
        {
            LOG_WARNING(logger, "CAS gc: a blob delete worker failed (round {}, shard {}): {}", ctx.event_round.round_number, ctx.shard,
                getExceptionMessage(error, false));
            errors.push_back(error);
        }
        const auto first_unsent = std::ranges::find(rows, Row::Unsent);
        const uint64_t unsent = static_cast<uint64_t>(std::ranges::count(rows, Row::Unsent));
        if (jobs.job_schedule_error)
        {
            ++ctx.delete_chunk_job_schedule_failures;
            const String reason = getExceptionMessage(jobs.job_schedule_error->exception, false);
            if (jobs.ran_inline)
                LOG_WARNING(logger, "CAS gc: scheduling delete chunk job failed (round {}, shard {}, worker {}): {} of {} workers "
                    "delete the shard: {}", ctx.event_round.round_number, ctx.shard, jobs.job_schedule_error->index, jobs.scheduled + 1, workers, reason);
            else
                LOG_WARNING(logger, "CAS gc: scheduling delete chunk job failed (round {}, shard {}, worker {}, first key '{}'): "
                    "{} re-delete entries were not submitted: {}", ctx.event_round.round_number, ctx.shard, jobs.job_schedule_error->index,
                    layout.blobKey(entries.front().entry.ref), unsent, reason);
            errors.push_back(jobs.job_schedule_error->exception);
        }
        if (unsent && jobs.ran_inline)
            LOG_WARNING(logger, "CAS gc: {} re-delete entries were not sent after a failure (round {}, shard {}, first key '{}')",
                unsent, ctx.event_round.round_number, ctx.shard, layout.blobKey(entries[first_unsent - rows.begin()].entry.ref));
        rows_not_deleted += unsent;
        if (rows_not_deleted)
        {
            ProfileEvents::increment(ProfileEvents::CASGCRetiredBodyDeleteFailed, rows_not_deleted);
            ctx.report.body_delete_failed += rows_not_deleted;
        }

        for (const auto & error : errors)
            if (!first_error || reportRank(error) < reportRank(first_error))
                first_error = error;
        /// Missing from `errors` when recording its request failed.
        if (ranked_error && (!first_error || reportRank(ranked_error) < reportRank(first_error)))
            first_error = ranked_error;
        /// A row left unsent must fail the round before its commit, or the commit would settle it without a delete.
        if (rows_not_deleted && !first_error)
            throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS gc: {} blob delete rows were not deleted and no failure was recorded",
                rows_not_deleted);
    }
    catch (...)
    {
        /// A failure of the wave's own bookkeeping replaces a recorded delete marker or `LOGICAL_ERROR` only when it ranks
        /// before it.
        if (!ranked_error || reportRank(std::current_exception()) < reportRank(ranked_error))
            throw;
        std::rethrow_exception(ranked_error);
    }

    /// All workers have finished. Apply the answered rows in fold order before propagating a failure.
    try
    {
        for (size_t row = 0; row < entries.size(); ++row)
            if (rows[row] == Row::Answered)
                applyRedeleteOutcome(ctx, entries[row], removals[row]);
    }
    catch (...)
    {
        /// The round fails either way; report the failure that ranks first, as for the requests.
        if (!first_error || reportRank(std::current_exception()) < reportRank(first_error))
            throw;
        LOG_WARNING(logger, "CAS gc: recording the answered blob deletes failed (round {}, shard {}): {}", ctx.event_round.round_number,
            ctx.shard, getCurrentExceptionMessage(false));
    }
    if (first_error)
        std::rethrow_exception(first_error);
}

void Gc::checkMountLeases(CasOperation & op, const GcEventRound & event_round, RoundReport & report, FoldStatsHead & head,
                          const std::function<void()> & throw_if_stopped)
{
    /// Etag-guarded fence-out of dead mounts (liveness only — row decisions pace on GC
    /// rounds via the round number, not on heartbeat acks). A slot is fenced only after `mount_obs` has
    /// watched its token hold unchanged on this leader's own monotonic clock for
    /// `mountObservationThresholdMs` over the longer of this server's lease and the one the slot
    /// declares, with the full renewal period as the step.
    const uint64_t ttl_ms = static_cast<uint64_t>(store->poolConfig().mount_lease_ttl_ms.count());
    const uint64_t renew_period_ms = static_cast<uint64_t>(store->poolConfig().mount_renew_period.count());

    /// One LIST of `gc/server-roots/`, one GET per mount slot, and a fence PUT per newly-fenced mount.
    GcPhaseTimer t(phase_hooks, GcPhase::CheckMountLeases);
    /// One row per mount fenced this round, so the log tells which mount was reclaimed. Reported as each fence is
    /// written: a later failure or stop must not hide a fence that already landed.
    const auto report_fence = [&](const String & srid)
    {
        ++report.fence_outs;
        ProfileEvents::increment(ProfileEvents::CASMountsFencedByGC);
        EventEmitter{*store}.emitContained([&](CasEvent & e)
        {
            classifyEvent(e, CasLogEventType::MountFence, CasEventStatus::Ok, CasReasonCode::HolderObservedDead);
            event_round.stamp(e);
            e.server_root_id = srid;
        });
    };
    const auto throw_if_stopped_with_floor = [&](const HeartbeatFloor &) { throw_if_stopped(); };
    const HeartbeatFloor floor = computeHeartbeatFloor(op, store->layout(), now_ms_fn(), mono_ms_fn,
                                                       ttl_ms, renew_period_ms, mount_obs, lease_mismatch_warned,
                                                       throw_if_stopped_with_floor, report_fence);

    head.server_roots_live = floor.live;
    head.server_roots_fenced = floor.already_fenced + floor.fenced_now;
    t.metric(GcKey::mounts_live, floor.live);
    t.metric(GcKey::mounts_released, floor.terminated);
    t.metric(GcKey::mounts_already_fenced, floor.already_fenced);
}

RoundReport Gc::runRegularRound(std::function<void()> on_lease_acquired, bool allow_steal, UniversePolicy policy,
                                RoundReport * progress, const String & round_attempt_id)
{
    RoundReport local_report;
    RoundReport & report = progress ? *progress : local_report;
    report = RoundReport{};
    round_stop_observed = false;
    phase_hooks.round_kind = GcRoundKind::Folding;
    GcState state;
    std::optional<Etag> state_etag;

    /// Phase `AcquireLease`. Also the ONLY phase a round that does not lead emits.
    {
        GcPhaseTimer t(phase_hooks, GcPhase::AcquireLease);
        report.acquired_lease = acquireOrRenewLease(state, state_etag, allow_steal);
    }
    if (!report.acquired_lease)
    {
        if (lease_read_adopted_fold)
            report.adopted_fold_seen = AdoptedFoldSighting{
                .fold = *lease_read_adopted_fold, .statistics_revision = pool_statistics.revision()};
        return report;
    }

    /// Fire the acquire-time hook BEFORE the long fold below, not after the round
    /// returns - a new leader's first round could otherwise run for the whole fold with no
    /// heartbeat cover, letting a follower steal deterministically once it freezes (owner, seq)
    /// across two of its own ticks.
    if (on_lease_acquired)
        on_lease_acquired();

    /// ONE-PASS round. There is no crash-resume step anymore: the round commits everything in the
    /// SINGLE gc/state CAS at the end, so a crashed pass leaves only attempt-scoped debris that is
    /// never adopted (retention prunes it), and every destructive PRE-CAS action below is justified by
    /// PREVIOUSLY PUBLISHED durable state only (delete_pending entries), so replay under a fresh
    /// attempt is idempotent.

    const Layout & layout = store->layout();
    CasOperation op = store->openRequests().admit();
    const uint64_t new_round = state.round + 1;
    if (phase_hooks.live)
        phase_hooks.live->roundNumberKnown(new_round);
    const GcEventRound event_round{
        .round_attempt_id = round_attempt_id, .round_number = new_round};

    /// ONE budget instance for the WHOLE round, threaded into every destructive-or-observability-write
    /// family below: `fold` (blob intent creates and body deletes, the `GcOutcomes` audit rows, the orphan-manifest
    /// planner), `pruneSupersededGenerations`, the post-CAS hand-off reclaim (its OWN reserve, never
    /// `pruneSupersededGenerations`' shared remainder), the post-CAS manifest-body cleanup, and
    /// `cleanupRefObjects`. A cap is therefore cumulative over the round, never reset between families or
    /// shards, except the outcome log byte limit, which is per shard. See `GcRoundWorkBudget`'s own
    /// comment for the fail-closed contract each family applies on exhaustion.
    GcRoundWorkBudget round_work_budget;
    round_work_budget.intent_creates.cap = store->poolConfig().gc_round_intent_create_budget;
    round_work_budget.intent_creates.resume_after = creates_resume_after_;
    round_work_budget.redeletes.cap = store->poolConfig().gc_round_redelete_budget;
    round_work_budget.redeletes.resume_after = redeletes_resume_after_;
    round_work_budget.max_sweep_namespaces = store->poolConfig().gc_round_sweep_namespace_budget;
    round_work_budget.max_sweep_recovery_ops = store->poolConfig().gc_round_sweep_recovery_op_budget;
    round_work_budget.max_ref_cleanup_objects = store->poolConfig().gc_round_ref_cleanup_budget;
    round_work_budget.max_prefix_wholesale_objects = store->poolConfig().gc_round_prefix_wholesale_budget;
    round_work_budget.max_handoff_prefix_wholesale_objects = store->poolConfig().gc_round_handoff_prefix_wholesale_budget;
    round_work_budget.max_outcome_entries = store->poolConfig().gc_round_outcome_entry_budget;
    if (const auto limit = store->poolConfig().gc_outcome_log_byte_limit_for_test)
        round_work_budget.max_outcome_log_bytes = *limit;

    /// The helping barrier precedes heartbeat work, DEFER, the hot stream LIST, and every successor
    /// artifact. A deferred invocation therefore cannot leave a row the adopted parent already proved
    /// complete, and a folding invocation takes its catalog cut only after the deletion settles.
    const auto throw_if_round_stopped = [this]
    {
        if (!stop_signal || !stop_signal())
            return;
        round_stop_observed = true;
        throw Exception(ErrorCodes::ABORTED, "CAS GC round stopped by its scheduler");
    };
    {
        GcPhaseTimer t(phase_hooks, GcPhase::ReconcileNamespaceCatalog);
        /// The scheduler owns the drain as a background owner: every background check in the drain throws on its stop.
        std::optional<OwnerScope> scheduler_owner;
        if (stop_signal)
            scheduler_owner.emplace(OwnerScope::background(throw_if_round_stopped));
        uint64_t completed_erases = 0;
        uint64_t cancelled_creating = 0;
        /// Declared after `t`, so it runs before the timer emits its record, on a throw too.
        SCOPE_EXIT({ recordReconcileMetrics(t, completed_erases, cancelled_creating); });
        const CatalogLifecycleReconcileResult drain_result
            = drainCompletedRemoving(state, state_etag, completed_erases, cancelled_creating);
        if (drain_result.authority_status != AuthorityStatus::Authoritative
            || drain_result.catalog_resolution != CatalogResolution::DrainComplete)
            throwCasRequestRetryLater("CAS GC pre-fold drain lost authority before the catalog settled");
    }

    /// Tier A pool statistics, from what the phases below compute anyway.
    FoldStatsHead statistics_head;

    checkMountLeases(op, event_round, report, statistics_head, throw_if_round_stopped);

    /// Decide DEFER vs FOLD from cheap pre-fold signals.
    /// A DEFER round re-adopts the sealed generation — no fold, no delete, no gc/state write — so a
    /// slow idle/small-delta round no longer rebuilds the whole in-degree snapshot. Safety: a due
    /// row decision forces a FOLD (rowDecisionDue), so no destructive decision runs on a stale snapshot.
    ///
    /// `listRefPrefix` is the round's one full enumeration of `cas/ns/stream/`. Its result is retained
    /// (rather than discarded once the defer decision is taken) because `fold` regroups the very same
    /// keys instead of listing the prefix again. A deferred round simply drops it.
    ///
    /// Phase `PlanFold`. `ref_scan` OUTLIVES the timer because the fold consumes it. This phase also performs
    /// TWO of the round's reads of the adopted fold seal (`rowDecisionDue` and `listRefPrefix` each read the
    /// same key).
    std::optional<RefPlan> walk_plan;
    bool defer_round = false;
    const uint64_t orphan_manifest_sweep_decision_at_ms = now_ms_fn();
    const auto orphan_manifest_sweep_decision = orphanManifestSweepDecisionOf(
        state, store->poolConfig().orphan_manifest_sweep_interval_sec,
        store->poolConfig().manifest_sweep_list_budget_keys, orphan_manifest_sweep_decision_at_ms);
    const bool run_orphan_manifest_sweep = orphan_manifest_sweep_decision == OrphanManifestSweepDecision::StartSweep
        || orphan_manifest_sweep_decision == OrphanManifestSweepDecision::ContinueSweep;
    throw_if_round_stopped();
    {
        GcPhaseTimer t(phase_hooks, GcPhase::PlanFold);
        const bool row_decision_due = rowDecisionDue(state, new_round);
        walk_plan.emplace(buildRefWalkPlan(listRefPrefix(state, state_etag, &t, throw_if_round_stopped)));
        reportStuckRemovals(*walk_plan, state.round);
        const RefScanSummary & ref_scan = walk_plan->refScan();
        const size_t changed = walk_plan->changedRows();
        defer_round = shouldDeferRound(changed, row_decision_due, rounds_since_last_fold_,
                                       store->poolConfig().gc_fold_threshold,
                                       store->poolConfig().gc_fold_max_defer_rounds);
        uint64_t ref_log_keys = 0;
        for (const auto & [scanned_life, ids] : ref_scan.logs_by_life)
            ref_log_keys += ids.size();
        statistics_head.ref_log_objects = ref_log_keys;
        t.metric(GcKey::namespaces_changed, changed);
        t.metric(GcKey::ref_log_keys_listed, ref_log_keys);
        t.metric(GcKey::ref_keys_listed, ref_scan.keys.size());
        t.metric(GcKey::is_row_decision_due, row_decision_due ? 1 : 0);
        t.metric(GcKey::is_orphan_sweep_due, run_orphan_manifest_sweep ? 1 : 0);
        t.metric(GcKey::is_orphan_sweep_waiting_for_clock, orphan_manifest_sweep_decision == OrphanManifestSweepDecision::SkipUntilIntervalElapsed
            && orphan_manifest_sweep_decision_at_ms < state.orphan_manifest_sweep_completed_at_ms ? 1 : 0);
        t.metric(GcKey::removed_namespace_ref_lives_listed, ref_scan.dead_life_debris);
        t.metric(GcKey::walk_plan_namespaces, walk_plan->size());
        t.metric(GcKey::parent_namespaces_dropped, walk_plan->droppedParentRows());
        t.metric(GcKey::listed_ref_lives_dropped, walk_plan->droppedListedLives());
        t.metric(GcKey::listed_tails_dropped, walk_plan->droppedTails());
        /// Rounds deferred before this one; this round's own verdict is the `status` of its `RoundFinish` row.
        t.metric(GcKey::rounds_deferred_before, rounds_since_last_fold_);

        if (defer_round)
        {
            ++rounds_since_last_fold_;
            report.deferred = true;
            report.adopted_fold_seen = AdoptedFoldSighting{
                .fold = AdoptedFold{.generation = state.snap_generation, .attempt = state.snap_attempt},
                .statistics_revision = pool_statistics.revision()};
            /// The round this attempt tried, as its `system.cas_gc_log` rows say; the round CAS never runs, so
            /// the durable round stays `state.round`.
            report.round = new_round;
            /// Return after the timer scope so the independently timed janitor phase is not nested
            /// inside `PlanFold`.
        }
        else
            rounds_since_last_fold_ = 0;   /// this round folds
    }

    if (defer_round)
    {
        /// DEFER has no `FoldResult`, hence no complete global destructive verdict. The janitor still
        /// takes its bounded page and catalog cut, but suppression keeps both deletes and valid-page
        /// cursor progress at the same position for the bounded forced fold to retry.
        runNamespaceJanitor(state, /*suppress_destructive=*/true, /*cleanup_evidence_rows=*/0);
        return report;   /// no fold, no pre-CAS deletes, no gc/state CAS — sealed generation stays pinned
    }

    /// Capture the PARENT seal's run refs BEFORE fold mutates
    /// `state.snap_generation`/`snap_attempt` in-memory. We compare these against the
    /// NEW seal's refs post-CAS to detect a ref that moved OFF an already-pruned generation (the
    /// wholesale prune skipped it while it was still referenced and its cursor advanced past it), and
    /// hand-off delete that generation's now-unreferenced leftover. Absent parent seal => empty.
    ///
    /// Phase `LoadParentRuns`: the round's THIRD GET of the adopted fold seal (`rowDecisionDue`
    /// and `listRefPrefix` already read it in `PlanFold`, and `fold` reads it twice more). One
    /// small GET, given its own row rather than left untimed, because "the same key, five times a round"
    /// is only actionable if each read is attributable to a phase.
    std::vector<RunRef> parent_seal_runs;
    const AdoptedFold parent_fold{.generation = state.snap_generation, .attempt = state.snap_attempt};
    std::optional<UInt128> parent_seal_checksum;
    {
        GcPhaseTimer t(phase_hooks, GcPhase::LoadParentRuns);
        std::optional<UInt128> checksum;
        if (const auto parent_seal = readFoldSeal(state.snap_generation, state.snap_attempt, &checksum))
        {
            parent_seal_runs = parent_seal->blob_target_runs;
            parent_seal_checksum = checksum;
        }
        t.metric(GcKey::parent_seal_runs, parent_seal_runs.size());
    }

    /// The pass performs discovery, windowing, and the three-cursor merge (spare / confirm intent / condemn).
    /// It emits phases 5..10 of its own.
    FoldResult folded = fold(
        state, state_etag, report, new_round, *walk_plan, policy, round_work_budget, run_orphan_manifest_sweep, event_round);

    /// THE ROUND'S DESTRUCTIVE GATE, read once, here, and consulted at EVERY destructive site below.
    /// It is available this early because `fold` computes it (see `FoldResult::suppress_destructive`),
    /// and it has to be: the first destructive site of the post-CAS tail is the hand-off reclaim, which
    /// used to run before this value was ever read.
    const bool suppress_destructive = folded.suppress_destructive;

    const uint64_t generation = state.snap_generation;   /// set in-memory by fold; committed below
    const uint64_t attempt = state.snap_attempt;

    if (round_point_hook_for_test)
        runRoundPointHookForTest(RoundPointForTest::AfterFoldSeal);
    std::optional<StatisticsCandidate> statistics_candidate;
    std::optional<FoldStatsHead> collected_head;
    tryStatisticsStep("the collection", [&]
    {
        countCatalogStates(walk_plan->catalogCut().catalog.entries, statistics_head);
        statistics_head.namespaces_stuck_removing = countStuckRemovals(walk_plan->catalogCut().catalog.entries,
            folded.fold_seal.ref_lives, new_round, store->poolConfig().gc_stuck_removal_rounds);
        statistics_head.namespaces_held = report.namespaces_held;
        uint64_t condemned = 0;
        uint64_t oldest_candidate = std::numeric_limits<uint64_t>::max();
        for (const auto & [shard, summary] : folded.fold_seal.condemned_summary)
        {
            condemned += summary.condemned_total;
            oldest_candidate = std::min(oldest_candidate, summary.oldest_nonpending_condemn_round);
        }
        statistics_head.blobs_condemned = condemned;
        if (oldest_candidate != std::numeric_limits<uint64_t>::max())
            statistics_head.oldest_candidate_condemn_round = oldest_candidate;
        /// Only a reduced shard has rows in hand; a carried one has none, since a condemned row forces the reduce.
        const uint64_t envelope = store->poolMeta().blob_header_len;
        uint64_t condemned_bytes = 0;
        bool bytes_overflow = false;
        for (const RetiredMergeResult & merged : folded.retired_merge)
            for (const RetiredEntry & row : merged.still_retired)
                if (!row.standing)
                    bytes_overflow |= __builtin_add_overflow(condemned_bytes, row.size, &condemned_bytes)
                        || __builtin_add_overflow(condemned_bytes, envelope, &condemned_bytes);
        if (!bytes_overflow)
            statistics_head.blobs_condemned_stored_bytes = condemned_bytes;
        statistics_head.round = new_round;
        statistics_head.written_at_ms = now_ms_fn();
        statistics_head.gc_id = gc_id;
        statistics_head.server_root_id = store->poolConfig().server_root_id;
        collected_head = std::move(statistics_head);
    });
    statistics_candidate = writePoolStatistics(folded.shard_statistics, folded.seal_checksum, parent_fold, parent_seal_checksum,
        AdoptedFold{.generation = generation, .attempt = attempt}, folded.fold_seal.payload_sums, std::move(collected_head));

    /// PRE-CAS deletes: the body deletes of `pending` rows read from the adopted state, then the intent deletes
    /// of incarnations observed gone, plus outcome bookkeeping for every settled entry. THE SINGLE
    /// CONTENT-DELETE SITE. Any failed delete fails the round before its commit, so every row keeps its state.
    ///
    /// Phase `DeleteScheduledBlobs`, covering both the exact-token delete loop and the outcome-log
    /// writes it feeds. Held in an `optional` rather than a `{ }` scope purely so this long, delicate
    /// block is not reindented wholesale; `reset()` below is what emits the row, and an exception
    /// escaping before it still emits from the destructor.
    std::optional<GcPhaseTimer> pending_deletes_timer;
    pending_deletes_timer.emplace(phase_hooks, GcPhase::DeleteScheduledBlobs);
    const uint64_t bodies_deleted_before = report.bodies_deleted;
    const uint64_t body_delete_failed_before = report.body_delete_failed;
    uint64_t delete_jobs_scheduled = 0;
    uint64_t delete_chunk_jobs_failed = 0;
    uint64_t delete_chunk_job_schedule_failures = 0;
    uint64_t delete_chunks = 0;
    ConditionalDeleteAttemptStats delete_attempt_stats;
    size_t delete_blob_keys_per_chunk = 0;
    uint64_t delete_blob_wave_microseconds = 0;
    const auto record_redelete_job_metrics = [&]
    {
        pending_deletes_timer->metric(GcKey::blob_delete_jobs_scheduled, delete_jobs_scheduled);
        pending_deletes_timer->metric(GcKey::blob_delete_errors, report.body_delete_failed - body_delete_failed_before);
        pending_deletes_timer->metric(GcKey::delete_chunk_jobs_failed, delete_chunk_jobs_failed);
        pending_deletes_timer->metric(GcKey::delete_chunk_job_schedule_failures, delete_chunk_job_schedule_failures);
        pending_deletes_timer->metric(GcKey::delete_chunks, delete_chunks);
        pending_deletes_timer->metric(GcKey::delete_blob_attempts_no_response, delete_attempt_stats.attempts_no_response);
        pending_deletes_timer->metric(GcKey::delete_blob_keys_resent, delete_attempt_stats.keys_resent);
        pending_deletes_timer->metric(GcKey::delete_blob_keys_per_chunk, delete_blob_keys_per_chunk);
        pending_deletes_timer->metric(GcKey::delete_blob_keys_ceiling, conditionalDeleteKeysCeiling());
        pending_deletes_timer->metric(GcKey::delete_blob_throttle_answers, delete_attempt_stats.throttle_answers);
        pending_deletes_timer->metric(GcKey::delete_blob_wave_microseconds, delete_blob_wave_microseconds);
    };
    SCOPE_EXIT_SAFE({
        if (pending_deletes_timer)
            record_redelete_job_metrics();
    });
    /// A standing row may be an adopted intent whose body was absent or replaced, which leaves its size unknown.
    const auto knownPayloadBytes = [](const RetiredEntry & entry) -> std::optional<UInt64>
    {
        if (entry.standing)
            return std::nullopt;
        return entry.size;
    };
    std::map<uint64_t, OutcomeLog> outcomes;
    std::map<uint64_t, OutcomeTally> outcome_tallies;
    uint64_t body_deletes_decided = 0;
    if (!suppress_destructive)
        for (const RetiredMergeResult & merge : folded.retired_merge)
            body_deletes_decided += merge.body_deletes.size();
    for (uint64_t shard = 0; shard < folded.retired_merge.size(); ++shard)
    {
        RetiredMergeResult & merge = folded.retired_merge[shard];
        /// The gate, stated at the site, and scoped to the deletes alone. The merge decides no delete in a
        /// suppressed round; if the two ever disagree, the round deletes nothing rather than deleting on a
        /// frontier it cannot prove.
        static const std::vector<BodyDelete> kNothingToDelete;
        const std::vector<BodyDelete> & redelete_now =
            suppress_destructive ? kNothingToDelete : merge.body_deletes;
        RedeleteRoundContext redelete_ctx{
            .event_round = event_round,
            .shard = shard,
            .round_work_budget = round_work_budget,
            .report = report,
            .outcomes = outcomes,
            .outcome_tallies = outcome_tallies,
            .delete_jobs_scheduled = delete_jobs_scheduled,
            .delete_chunk_jobs_failed = delete_chunk_jobs_failed,
            .delete_chunk_job_schedule_failures = delete_chunk_job_schedule_failures,
            .delete_chunks = delete_chunks,
            .delete_attempt_stats = delete_attempt_stats,
            .delete_blob_keys_per_chunk = delete_blob_keys_per_chunk,
            .delete_blob_wave_microseconds = delete_blob_wave_microseconds};
        redeleteBlobs(redelete_ctx, redelete_now, *io_pool, store->poolConfig().gc_io_concurrency, layout, op);
        if (!redelete_now.empty())
        {
            const uint64_t answered = report.bodies_deleted - bodies_deleted_before;
            pending_deletes_timer->publish(answered, body_deletes_decided,
                {{GcKey::blob_deletes_answered, answered}, {GcKey::blob_delete_jobs_scheduled, delete_jobs_scheduled}});
        }
        for (const RetiredEntry & entry : merge.found_absent)
            EventEmitter{*store}.emit([&](CasEvent & e)
            {
                classifyEvent(e, CasLogEventType::BlobDelete, CasEventStatus::Skipped, CasReasonCode::ObjectAbsent);
                describeRetiredBlob(e, event_round, entry);
                e.gc_condemn_round_number = entry.condemn_round;
                e.payload_bytes = knownPayloadBytes(entry);
            });
        for (const RetiredEntry & entry : merge.adopted)
            EventEmitter{*store}.emit([&](CasEvent & e)
            {
                classifyEvent(e, CasLogEventType::BlobIntentAdopt, CasEventStatus::Ok,
                    entry.standing ? CasReasonCode::BodyAbsentOrReplaced : CasReasonCode::None);
                describeRetiredBlob(e, event_round, entry);
                e.payload_bytes = knownPayloadBytes(entry);
            });
        for (const RetiredEntry & entry : merge.spared)
        {
            /// A reference reached the blob again, so the row is dropped and its intent stays.
            EventEmitter{*store}.emit([&](CasEvent & e)
            {
                classifyEvent(e, CasLogEventType::BlobSpare, CasEventStatus::Ok);
                describeRetiredBlob(e, event_round, entry);
                e.gc_condemn_round_number = entry.condemn_round;
                e.payload_bytes = knownPayloadBytes(entry);
            });
            /// The audit row is observability only -- `settleEntry` already unconditionally spared this
            /// entry (recovery wins past any budget), so this cap can never re-condemn it;
            /// it only bounds whether the decision gets a `GcOutcomes` row.
            OutcomeEntry spared_row{.kind = entry.kind, .ref = entry.ref,
                                    .token = entry.token, .outcome = OutcomeKind::Spared};
            outcome_tallies[shard].add(OutcomeKind::Spared);
            ++report.spared;
            if (round_work_budget.admitOutcomeRow(shard, spared_row))
                outcomes[shard].entries.push_back(std::move(spared_row));
        }
        for (const RetiredEntry & entry : merge.confirmed)
        {
            ++report.intent_confirmed;
            /// The intent is confirmed; a later round whose cut shows zero deletes the body.
            EventEmitter{*store}.emit([&](CasEvent & e)
            {
                classifyEvent(e, CasLogEventType::BlobDeleteSchedule, CasEventStatus::Ok);
                describeRetiredBlob(e, event_round, entry);
                e.gc_condemn_round_number = entry.condemn_round;
                e.payload_bytes = knownPayloadBytes(entry);
            });
        }
        for (const ReplacedEntry & replaced : merge.replaced)
        {
            const RetiredEntry & entry = merge.still_retired[replaced.row];
            /// RESURRECT-REUPLOAD-ORPHAN: the current object token differed from a stale retired entry;
            /// the fold superseded that entry and re-condemned the current token in the same window.
            /// `old_object_version` names the incarnation the row named before.
            EventEmitter{*store}.emit([&](CasEvent & e)
            {
                classifyEvent(e, CasLogEventType::BlobCondemn, CasEventStatus::Ok);
                describeRetiredBlob(e, event_round, entry);
                e.old_object_version = renderIncarnation(replaced.old_token);
                e.payload_bytes = knownPayloadBytes(entry);
            });
        }
    }

    /// After every body delete answered: an intent removal never shares a job with the delete of its body.
    {
        std::vector<WriteOnceKey> intent_deletes;
        CountWithExample unconfirmed_creates;
        CountWithExample rejected_tokens;
        CountWithExample standing_anomalies;
        CountWithExample undecodable_bodies;
        CountWithExample undecodable_spares;
        for (const RetiredMergeResult & merge : folded.retired_merge)
            intent_deletes.insert(intent_deletes.end(), merge.intent_deletes.begin(), merge.intent_deletes.end());
        /// The spares' deletes share the batch and are the tail of it from here on.
        const size_t first_spare_delete = intent_deletes.size();
        for (const RetiredMergeResult & merge : folded.retired_merge)
            intent_deletes.insert(intent_deletes.end(), merge.spare_intent_deletes.begin(), merge.spare_intent_deletes.end());
        for (const RetiredMergeResult & merge : folded.retired_merge)
        {
            unconfirmed_creates.merge(merge.unconfirmed_creates);
            rejected_tokens.merge(merge.rejected_tokens);
            standing_anomalies.merge(merge.standing_anomalies);
            undecodable_bodies.merge(merge.undecodable_bodies);
            undecodable_spares.merge(merge.undecodable_spares);
        }
        if (!suppress_destructive && !intent_deletes.empty())
        {
            /// Rows for the chunks that were deleted are written even when a later chunk throws.
            size_t delivered = 0;
            const auto emit_delivered_rows = [&]
            {
                for (size_t i = 0; i < delivered; ++i)
                    EventEmitter{*store}.emitContained([&](CasEvent & e)
                    {
                        const WriteOnceKey & key = intent_deletes[i];
                        classifyEvent(e, CasLogEventType::BlobIntentDelete, CasEventStatus::Ok,
                            i >= first_spare_delete ? CasReasonCode::BlobReferencedAgain : CasReasonCode::None);
                        event_round.stamp(e);
                        if (const auto parsed = layout.parseBlobIntentKey(key.str()))
                        {
                            e.blob_hash = blobIdOf(parsed->ref);
                            if (const auto tag = opaqueTagFromHex(parsed->identity.dialect, parsed->identity.tag_hex))
                                e.object_version = String(dialectWord(parsed->identity.dialect)) + ":" + *tag;
                        }
                        else
                            e.object_key = key.str();
                    });
            };
            try
            {
                sendIntentDeletes(op, intent_deletes, &delivered);
            }
            catch (...)
            {
                emit_delivered_rows();
                throw;
            }
            emit_delivered_rows();
        }
        if (unconfirmed_creates.count)
            LOG_WARNING(logger,
                "CAS gc: {} deletion-intent creates were not confirmed this round; those blobs stay candidates and "
                "are retried in a later round. First: {}", unconfirmed_creates.count, unconfirmed_creates.example);
        if (rejected_tokens.count)
            LOG_ERROR(logger,
                "CAS gc: {} blob observations or rows this round carry a token that names no incarnation; GC never "
                "deletes such a body. First: `{}`", rejected_tokens.count, rejected_tokens.example);
        if (standing_anomalies.count)
            LOG_ERROR(logger,
                "CAS gc: {} standing rows observed their own token again after their body delete; carried, nothing "
                "deleted. First: `{}`", standing_anomalies.count, standing_anomalies.example);
        if (undecodable_bodies.count)
            LOG_ERROR(logger,
                "CAS gc: {} blob bodies this round are shorter than the pool's blob envelope; GC recorded no row for "
                "them, carried their rows and deleted nothing. First: `{}`", undecodable_bodies.count, undecodable_bodies.example);
        if (undecodable_spares.count)
            LOG_ERROR(logger,
                "CAS gc: {} blob bodies of spared rows this round are shorter than the pool's blob envelope; GC dropped "
                "their rows, kept their intents and deleted nothing. First: `{}`", undecodable_spares.count,
                undecodable_spares.example);
    }

    /// Outcome logs: write-once + byte-adopt (observation-bearing HEAD tokens — never the
    /// deterministic-artifact path). A shard whose log an earlier attempt of the same round already wrote
    /// adopts that durable log; the report counts this attempt's answers either way.
    uint64_t outcome_rows_recorded = 0;
    uint64_t outcome_decisions = 0;
    for (const auto & [shard, log] : outcomes)
        outcome_rows_recorded += log.entries.size();
    for (const auto & [shard, tally] : outcome_tallies)
        outcome_decisions += tally.total();
    for (auto & [shard, log] : outcomes)
    {
        const String key = layout.outcomesKey(generation, attempt, new_round, shard);
        if (const auto ledger = round_work_budget.outcome_log_ledgers.find(shard);
            ledger != round_work_budget.outcome_log_ledgers.end() && ledger->second.dropped > 0)
            LOG_WARNING(logger,
                "CAS gc: the outcome log of shard {} reached its {}-byte limit; {} audit rows were not recorded "
                "(the deletes and spares they describe happened)",
                shard, round_work_budget.max_outcome_log_bytes, ledger->second.dropped);
        const String body = sealObject(FormatId::GcOutcomes, encodeOutcomeLog(log));
        WriteResult written = op.create(key, body, Retry::standard());
        if (const auto * conflict = std::get_if<Conflict>(&written))
        {
            /// The conflict's observation IS the read that used to follow the refused create. Only
            /// something that read actually OBSERVED can support a verdict about the key; a resolve
            /// read that settled nothing says nothing about whether the object is there.
            if (std::holds_alternative<NotObserved>(conflict->seen))
                throw Exception(ErrorCodes::ABORTED,
                    "CAS gc: the create of the outcome log at {} was refused and its resolve read "
                    "observed nothing, so what the key holds is unknown", key);
            const auto * existing = std::get_if<Object>(&conflict->seen);
            if (!existing)
                throw Exception(ErrorCodes::ABORTED,
                    "CAS gc: outcome log at {} refused the create and its resolve read observed {}",
                    key, detail::renderObservation(conflict->seen));
            if (existing->bytes != body)
            {
                try { log = decodeOutcomeLog(openObject(FormatId::GcOutcomes, existing->bytes)); }
                catch (const Exception & e)
                {
                    throw Exception(ErrorCodes::ABORTED,
                        "CAS gc: undecodable outcome log at {} cannot be adopted: {}", key, e.message());
                }
            }
        }
        else
            orThrow(std::move(written), fmt::format("CAS gc: outcome log at {}", key));
    }
    pending_deletes_timer->metric(GcKey::outcome_rows_dropped, outcome_decisions - outcome_rows_recorded);
    record_redelete_job_metrics();
    pending_deletes_timer.reset();   /// emits the `DeleteScheduledBlobs` row

    /// Retired-in-snapshot — there is NO separate retired-list object to publish anymore. The
    /// round's surviving condemned entries were already sealed as `RunMarker::Condemned` rows inside the fold's
    /// `blob_target_runs` (durable before this CAS, via `putDeterministicArtifact`), and the per-shard
    /// `condemned_summary` the seal carries makes the next round's row-decision/carry decisions zero-I/O.

    /// The SINGLE round CAS publishes the round, adopted (generation, attempt), and retention cursor.
    ///
    /// Phase `CommitRound`. It deliberately covers BOTH the retention prune (heavy: LISTs and
    /// wholesale deletes, bounded at 64 generations a round) and the single `gc/state` CAS (trivial),
    /// because the prune's writes are only safe as a pre-CAS action and splitting the two would suggest
    /// they are independently retryable. `generations_visited` vs the prune's actual deletes is what
    /// separates the two costs inside the row.
    std::optional<GcPhaseTimer> round_commit_timer;
    round_commit_timer.emplace(phase_hooks, GcPhase::CommitRound);
    GcState next = state;
    next.round = new_round;
    if (folded.intent_sweep_next_cursor)
        next.intent_sweep_cursor = *folded.intent_sweep_next_cursor;
    /// The generations the adopted seal's runs physically live in (reference-parent carry can point a
    /// current shard's run back at an older generation's key). Retention must never reclaim these.
    std::set<uint64_t> referenced_generations;
    for (const RunRef & r : folded.fold_seal.blob_target_runs)
        referenced_generations.insert(r.key_generation);
    /// ALSO protect every generation the PARENT (currently-adopted, pre-fold) seal references
    /// (`parent_seal_runs`, captured above): this prune runs BEFORE the round's own gc/state CAS below, so
    /// a losing leader must not destroy what the winning leader's already-adopted seal still points at —
    /// pre-CAS destructive actions may only rely on PREVIOUSLY PUBLISHED state.
    for (const RunRef & r : parent_seal_runs)
        referenced_generations.insert(r.key_generation);
    /// Retention floor uses THIS round's (post-fold) `generation`, so `gc_snapshot_generations_to_keep`
    /// keeps exactly that many generations back from the current one. If this round's `gc/state` CAS
    /// then LOSES, the prune reclaimed one generation deeper than the durably-adopted generation would
    /// imply -- an accepted forensics-window slack, not a data-loss risk: every still-reachable
    /// run/blob is independently protected via `referenced_generations` (captured pre-fold above).
    const uint64_t pruned_through_before = state.snap_pruned_through;
    pruneSupersededGenerations(generation, attempt, next, referenced_generations, suppress_destructive,
                               round_work_budget, *round_commit_timer);
    round_commit_timer->metric(GcKey::generations_visited, next.snap_pruned_through - pruned_through_before);
    round_commit_timer->metric(GcKey::retention_cursor_generation, next.snap_pruned_through);
    if (!suppress_destructive && folded.orphan_sweep.orphan_manifest_sweep_page_listed)
    {
        next.manifest_sweep_cursor = folded.orphan_sweep.next_cursor;
        updateOrphanManifestSweepSchedule(next, orphan_manifest_sweep_decision, folded.orphan_sweep.wrapped, now_ms_fn());
    }
    if (round_point_hook_for_test)
        runRoundPointHookForTest(RoundPointForTest::AfterRequestsBeforeCommit);
    WriteResult commit = op.replace(layout.gcStateKey(), encodeGcState(next), *state_etag,
                                    Retry::standard());
    if (const auto * conflict = std::get_if<Conflict>(&commit))
    {
        /// A refused precondition whose resolve read settled nothing proves only that this commit did
        /// not apply -- naming a competing leader would assert something nobody observed.
        if (std::holds_alternative<NotObserved>(conflict->seen))
            throw Exception(ErrorCodes::ABORTED,
                "CAS gc round: the gc/state commit was refused and its resolve read observed nothing; "
                "retry next round");
        throw Exception(ErrorCodes::ABORTED,
            "CAS gc round: gc/state moved during the round (another leader advanced it, observed {}); "
            "retry next round", detail::renderObservation(conflict->seen));
    }
    state_etag = orThrow(std::move(commit), "CAS gc round commit");
    state = std::move(next);
    adoptStatistics(std::move(statistics_candidate));
    reportSumsTransitions(folded.sealed_sums, folded.parent_sums, generation);
    creates_resume_after_ = round_work_budget.intent_creates.nextResumeAfter();
    /// A suppressed round takes no redelete slot, so its empty budget would look like the end of the queue.
    if (!suppress_destructive)
        redeletes_resume_after_ = round_work_budget.redeletes.nextResumeAfter();
    report.round = state.round;
    report.committed_generation = generation;
    round_commit_timer.reset();   /// emits the `CommitRound` row

    /// Post-CAS reference-parent HAND-OFF DELETE. `pruneSupersededGenerations` SKIPS a
    /// generation the live seal still references AND advances `snap_pruned_through` PAST it
    /// (`pruneSupersededGenerations` computes the cursor as `g - 1` after the loop increments `g` over every skipped
    /// generation). So once a skipped generation is behind the cursor, the wholesale prune NEVER revisits
    /// it — a ref that later moves off it would strand that generation's WHOLE prefix (fold seal, retired/
    /// outcomes sets, all shards' runs), not just the single carried run object. Reclaim it HERE, now that
    /// the ref has moved: for every parent ref whose generation is already pruned-through and whose
    /// generation NO new live ref still references, wholesale-delete that generation's prefix — the exact
    /// reclaimer the normal prune would have used, deferred until the ref finally moved off. Best-effort:
    /// a crash between the CAS and here leaks the prefix to fsck (single-crash window, no permanent leak —
    /// but note the cursor already advanced, so a plain retry will NOT re-attempt it; fsck is the backstop).
    ///
    /// Phase `ReclaimUnusedGenerations`, then phase `DeleteRemovedPartManifests`, both owed: the round committed, and nothing revisits
    /// what it handed off. A stop that skipped the manifest deletes would leave them to the orphan sweep, the only
    /// backstop.
    {
        const auto owed = OwnerScope::owed();
        {
            GcPhaseTimer t(phase_hooks, GcPhase::ReclaimUnusedGenerations);
            uint64_t objects_reclaimed = 0;
            std::set<uint64_t> new_referenced_generations;
            for (const RunRef & r : folded.fold_seal.blob_target_runs)
                new_referenced_generations.insert(r.key_generation);

            std::set<uint64_t> handed_off;   /// dedupe: multiple parent refs can share one generation
            /// GATED like every other destructive site, and it is also the FIRST destructive site of the
            /// post-CAS tail -- which is why the gate is read before the tail begins rather than partway
            /// down it.
            ///
            /// UNLIKE EVERY OTHER GATED SITE, SUPPRESSION HERE LOSES THE WORK RATHER THAN POSTPONING IT.
            /// The hand-off is a one-shot DIFFERENCE between the parent seal's runs and the new seal's, and
            /// a suppressed round still FOLDS -- only the irreversible half stops -- so the ref moves off
            /// the old generation on this very round and the next round's parent seal no longer names it.
            /// Nothing revisits it: `snap_pruned_through` is already past that generation and the wholesale
            /// prune only walks forward. The prefix is left to `fsck`, which is the same outcome this site
            /// already documents for a crash in this window (see the `ReclaimUnusedGenerations` comment above). Bounded --
            /// one small run per shard per occurrence of a suppressed round that also folded a delta -- and
            /// not a correctness problem, but it is the one place where the gate costs something permanent,
            /// so it is asserted rather than left to be discovered.
            static const std::vector<RunRef> kNoRuns;
            const std::vector<RunRef> & handoff_candidates =
                suppress_destructive ? kNoRuns : parent_seal_runs;
            for (const RunRef & old_ref : handoff_candidates)
            {
                /// Only generations the wholesale prune already passed AND that no live ref still pins.
                if (old_ref.key_generation > state.snap_pruned_through)
                    continue;   /// not yet pruned-through: the normal prune will reclaim it when it ages out
                if (new_referenced_generations.contains(old_ref.key_generation))
                    continue;   /// still referenced by a (possibly different-shard) live ref: keep it
                if (!handed_off.insert(old_ref.key_generation).second)
                    continue;   /// already reclaimed this round via another shard's ref
                /// `bounded_remaining` draws from the hand-off's OWN reserve, never `UINT64_MAX` and never
                /// `pruneSupersededGenerations`' shared remainder: this hand-off is a ONE-SHOT event (see the
                /// `ReclaimUnusedGenerations` comment above) -- a generation this call reclaims only PARTIALLY is left
                /// exactly like a crash in this window already is -- to `fsck`, never revisited by a later
                /// round's hand-off (the parent-seal difference that triggers it does not recur once the ref
                /// has moved). The prune, by contrast, safely retries an under-served generation next round
                /// via its cursor, so sharing one pool would let a prune-heavy round strand this one-shot
                /// reclaim at zero every time; the separate reserve makes that impossible.
                const uint64_t remaining = round_work_budget.handoffPrefixWholesaleRemaining();
                if (remaining == 0)
                    break;
                const uint64_t reclaimed = deletePrefixWholesale(
                    op, layout.gcGenPrefix(old_ref.key_generation), remaining);
                round_work_budget.handoff_prefix_wholesale_objects_used += reclaimed;
                objects_reclaimed += reclaimed;
                t.publish(handed_off.size(), std::nullopt,
                    {{GcKey::generations_reclaim_attempted, handed_off.size()}, {GcKey::objects_delete_attempted, objects_reclaimed}});
                LOG_TRACE(logger,
                    "CAS GC hand-off: generation {} moved out of the live seal below the retention cursor "
                    "({} objects) — post-CAS wholesale reclaim (the prune had skipped it while referenced)",
                    old_ref.key_generation, reclaimed);
            }
            t.metric(GcKey::generations_reclaim_attempted, handed_off.size());
            t.metric(GcKey::objects_delete_attempted, objects_reclaimed);
            t.metric(GcKey::is_deletion_suppressed, suppress_destructive ? 1 : 0);
        }

        /// Post-CAS: owner-removed manifest bodies — deleted ONLY now, after their decrements were
        /// ADOPTED by the round CAS (delete-after-sealed-decrements). NOT durable across rounds: the
        /// ref-log intake cursor that discovered each `-1` edge is committed by THIS round's CAS above,
        /// so a log already folded is never re-visited and never re-populates `mf_cleanup`. This phase is
        /// deliberately unbudgeted: a cap would leave a declined entry unreachable from any live ref AND
        /// never re-derived by this pipeline, converting a bounded burst into a permanent leak. It drains
        /// the whole of `folded.mf_cleanup` every round it runs; only a crash (or the destructive-suppression
        /// gate below) leaves an entry for the orphan-manifest sweep to reclaim later.
        /// The bodies go in batch requests of write-once keys; see the block.
        ///
        /// Phase `DeleteRemovedPartManifests`.
        {
            GcPhaseTimer t(phase_hooks, GcPhase::DeleteRemovedPartManifests);
            const uint64_t manifests_deleted_before = report.manifests_deleted;
            /// GATED. A manifest body is content the ref graph still describes until its decrements are both
            /// sealed AND taken on a round that could prove its frontier -- an unprovable round's `-1` may
            /// itself be the observation that is missing an owner elsewhere, so deleting the body on it is
            /// exactly the irreversible step the gate exists to withhold.
            static const std::map<ManifestId, Etag> kNoManifestCleanup;
            const std::map<ManifestId, Etag> & mf_cleanup_now =
                suppress_destructive ? kNoManifestCleanup : folded.mf_cleanup;

            /// Chunks of write-once keys, one request each, with no per-key precondition: a manifest key is
            /// never written twice, so the body at it is the one the fold observed or nothing. The engine
            /// reissues a failed chunk whole; a chunk that exhausts its policy throws here, and the chunks
            /// before it are already recorded below. A key that one of the exhausted chunk's own attempts
            /// did delete is not recorded either: deletion and recording are all-or-nothing per request,
            /// never per key, so the next round's fold sees that key as already gone. The etag the fold
            /// observed rides the event as information only.
            const size_t chunk_keys = std::clamp<size_t>(store->poolConfig().gc_bulk_delete_chunk_keys, 1, kBulkDeleteMaxKeys);
            const size_t request_keys = bulkDeleteChunkKeys();
            uint64_t attempted = 0;
            uint64_t requests = 0;
            std::vector<WriteOnceKey> chunk;
            std::vector<const std::pair<const ManifestId, Etag> *> chunk_entries;
            const auto flush = [&]
            {
                if (chunk.empty())
                    return;
                /// A backend without `DeleteObjects` (GCS) falls back to one admitted delete per key here;
                /// `chunk_entries`' per-key bookkeeping below is unaffected either way -- it counts objects
                /// that are gone after this call returns, not how many requests it took to get them there.
                /// The count and the rows follow each completed request, so a later failing request leaves
                /// neither a count without rows nor rows without a count.
                size_t rows_emitted = 0;
                requests += removeCohortWriteOnce(op, chunk, request_keys, Retry::standard(), [&](size_t keys)
                {
                    ProfileEvents::increment(ProfileEvents::CASManifestsDeleted, keys);
                    report.manifests_deleted += keys;
                    for (const auto * entry : std::span(chunk_entries).subspan(rows_emitted, keys))
                    {
                        /// A batch answer does not tell a deleted key from an absent one.
                        EventEmitter{*store}.emitContained([&](CasEvent & e)
                        {
                            classifyEvent(e, CasLogEventType::ManifestDelete, CasEventStatus::Ok);
                            event_round.stamp(e);
                            e.namespace_ = entry->first.root_namespace.string();
                            e.manifest_id = manifestRefDebugString(entry->first.ref);
                            e.object_version = entry->second.render();
                        });
                    }
                    rows_emitted += keys;
                });
                chunk.clear();
                chunk_entries.clear();
                const uint64_t accepted = report.manifests_deleted - manifests_deleted_before;
                t.publish(accepted, mf_cleanup_now.size(), {{GcKey::manifests_deleted, accepted}, {GcKey::delete_requests, requests}});
            };
            for (const auto & entry : mf_cleanup_now)
            {
                ++attempted;
                chunk.push_back(layout.writeOnceManifestKey(entry.first));
                chunk_entries.push_back(&entry);
                if (chunk.size() >= chunk_keys)
                    flush();
            }
            flush();
            t.metric(GcKey::manifest_deletes_attempted, attempted);
            t.metric(GcKey::delete_requests, requests);
            t.metric(GcKey::is_deletion_suppressed, suppress_destructive ? 1 : 0);
        }
    }

    /// Removal completion has no physical pass. The terminal fold placed positive evidence in the
    /// life row; a later invocation's catalog-only pre-fold drain owns lifecycle deletion, while the
    /// perpetual janitor owns dead-life bytes.

    /// Bounded orphan-manifest backstop. The fold already exact-read each candidate, retired its exact
    /// source edges into the adopted runs and placed cursor progress in the SAME `gc/state` CAS above.
    /// Only this post-CAS tail may delete candidate bodies. It runs before the janitor and the ref cleanup:
    /// those resume next round, while the commit moved the sweep cursor past these nominations.
    /// Phase `DeleteOrphanManifests`.
    {
        GcPhaseTimer t(phase_hooks, GcPhase::DeleteOrphanManifests);
        ManifestSweepResult & sweep = folded.orphan_sweep;
        t.metric(GcKey::is_manifest_page_listed, sweep.orphan_manifest_sweep_page_listed ? 1 : 0);
        t.metric(GcKey::is_manifest_sweep_wrapped, sweep.wrapped ? 1 : 0);
        UInt64 nominations_done = 0;
        for (const ManifestSweepResult::Nomination & nomination : sweep.nominations)
        {
            /// The nominated token was recorded from an earlier read, so the body is observed and compared by version
            /// before the removal names a precondition.
            const std::optional<Meta> observed = op.head(nomination.key, Retry::standard());
            Removal outcome = Removal::Gone;
            if (observed)
                outcome = sameVersion(nomination.token, observed->etag)
                    ? op.remove(nomination.key, observed->etag, Retry::standard())
                    : Removal::Mismatch;
            const auto changed_message = [&]
            {
                return fmt::format("CAS orphan sweep: manifest key {} changed incarnation after the exact read; immutable "
                    "manifest identity suffered illegal ABA, retained replacement", nomination.key);
            };
            /// Contained: a `Mismatch` throws right after, and the row must not replace that exception.
            EventEmitter{*store}.emitContained([&](CasEvent & e)
            {
                if (!observed)
                    classifyEvent(e, CasLogEventType::ManifestDelete, CasEventStatus::Skipped, CasReasonCode::ObjectAbsent);
                else if (outcome == Removal::Removed)
                    classifyEvent(e, CasLogEventType::ManifestDelete, CasEventStatus::Ok);
                else if (outcome == Removal::Gone)
                    classifyEvent(e, CasLogEventType::ManifestDelete, CasEventStatus::Ok, CasReasonCode::ObjectAbsent);
                else
                {
                    classifyEvent(e, CasLogEventType::ManifestDelete, CasEventStatus::Failed);
                    e.error_code = ErrorCodes::CORRUPTED_DATA;
                    e.error = changed_message();
                }
                event_round.stamp(e);
                e.namespace_ = nomination.id.root_namespace.string();
                e.manifest_id = manifestRefDebugString(nomination.id.ref);
                e.object_key = nomination.key;
                e.object_version = renderIncarnation(nomination.token);
            });
            if (outcome == Removal::Mismatch)
                throw Exception(ErrorCodes::CORRUPTED_DATA, "{}", changed_message());
            /// An orphan already gone at the `HEAD` was sent no delete.
            if (observed)
                ProfileEvents::increment(ProfileEvents::CASManifestsDeleted);
            if (outcome == Removal::Removed)
                ++sweep.deleted;
            else
                ++sweep.skipped;
            t.publish(++nominations_done, sweep.nominations.size(), {{GcKey::orphan_manifests_deleted, sweep.deleted}, {GcKey::orphan_manifests_skipped, sweep.skipped}});
        }
        reportSweepRetention(sweep);
        t.metric(GcKey::is_deletion_suppressed, suppress_destructive ? 1 : 0);
        t.metric(GcKey::manifest_keys_listed, sweep.listed);
        t.metric(GcKey::orphan_manifests_deleted, sweep.deleted);
        t.metric(GcKey::orphan_manifests_skipped, sweep.skipped);
        t.metric(GcKey::manifests_undecodable, sweep.undecodable);
        /// The deletion premise's share of `orphan_manifests_skipped`, by reason class. The premise holds only for a
        /// closed-and-folded epoch, so a pass in which everything examined was retained is an ordinary outcome.
        t.metric(GcKey::retained_no_coverage, sweep.retained_no_coverage);
        t.metric(GcKey::retained_hold, sweep.retained_hold);
        t.metric(GcKey::retained_unconsumed_seal, sweep.retained_unconsumed_seal);
        t.metric(GcKey::retained_tail_removal, sweep.retained_tail_removal);
        t.metric(GcKey::retained_work_budget, sweep.retained_work_budget);
    }

    uint64_t cleanup_evidence_rows = 0;
    for (const auto & [life_id, ref_life_state] : folded.fold_seal.ref_lives)
        cleanup_evidence_rows += ref_life_state.cleanup_evidence ? 1 : 0;
    runNamespaceJanitor(state, suppress_destructive, cleanup_evidence_rows);
    /// Phase `DeleteFoldedRefObjects`. Emitted even when the whole pass is skipped, so a round that reclaimed
    /// nothing shows why.
    {
        GcPhaseTimer t(phase_hooks, GcPhase::DeleteFoldedRefObjects);
        RefCleanupPassStats cleanup_stats;
        /// Runs before `t` emits its row, also when a delete chunk throws: the pass has then already
        /// deleted objects that the row must account for.
        SCOPE_EXIT_SAFE({
            t.metric(GcKey::is_deletion_suppressed, suppress_destructive ? 1 : 0);
            t.metric(GcKey::ref_objects_planned, cleanup_stats.objects_planned);
            t.metric(GcKey::ref_objects_deleted, cleanup_stats.objects_deleted);
            t.metric(GcKey::namespaces_skipped, cleanup_stats.namespaces_skipped);
            t.metric(GcKey::is_stopped_by_lease_move, cleanup_stats.stopped_lease_moved ? 1 : 0);
            t.metric(GcKey::is_stopped_by_unverified_authority, cleanup_stats.stopped_authority_unverified ? 1 : 0);
        });
        if (trim_enabled)
            cleanupRefObjects(folded, state.lease, suppress_destructive, round_work_budget, cleanup_stats, t);
    }

    return report;
}

void Gc::reportStuckRemovals(const RefPlan & plan, uint64_t current_round)
{
    for (const UInt128 & life_id : plan.lifeIds())
    {
        const auto warning = stuckRemovalWarning(
            plan.row(life_id), current_round, store->poolConfig().gc_stuck_removal_rounds,
            store->layout());
        if (!warning)
            continue;
        ProfileEvents::increment(ProfileEvents::CASGCStuckRemovals);
        LOG_WARNING(logger, "{}", *warning);
    }
}

std::optional<ManifestFigures> Gc::foldManifestEdges(GcReadAhead & reads, const ManifestId & id, int sign, std::vector<BlobDelta> & deltas,
                                                     std::map<ManifestId, Etag> & mf_cleanup, uint32_t txn_ordinal,
                                                     std::vector<CasEvent> * staged_events)
{
    const Layout & layout = store->layout();

    const String key = layout.manifestKey(id);
    /// ONE ROUND TRIP PER EDGE. The GET alone carries the absence signal a HEAD would have carried, so
    /// the HEAD that used to precede it bought nothing and cost a second serial round trip on the
    /// hottest read path of the round (one per manifest edge, on every folded log). `!got` is the SAME
    /// absent outcome the missing HEAD used to produce -- record-and-continue, and the caller decides
    /// what an absent body means for that edge (a missing-body precommit is a barrier; a committed one
    /// fails closed). Never a throw: a 404 during the fold is an observation, not an error.
    ///
    /// The bytes may already have been fetched, when the log that named this edge or an earlier one was
    /// decoded. The absence signal, the decode and every decision below still happen HERE, in edge
    /// order, exactly as they always did.
    const auto got = reads.takeRead(key, ReadFamily::Manifest);
    if (!got)
        return std::nullopt;   /// absent body: caller decides (missing-body precommit: barrier or floor skip; committed => fail closed)
    return foldManifestBody(id, *got, sign, deltas, mf_cleanup, txn_ordinal, staged_events);
}

ManifestFigures Gc::foldManifestBody(const ManifestId & id, const Object & got, int sign, std::vector<BlobDelta> & deltas,
                                     std::map<ManifestId, Etag> & mf_cleanup, uint32_t txn_ordinal,
                                     std::vector<CasEvent> * staged_events)
{
    return foldDecodedManifest(id, got, decodeFoldedManifest(id, got), sign, deltas, mf_cleanup, txn_ordinal, staged_events);
}

PartManifest Gc::decodeFoldedManifest(const ManifestId & id, const Object & got) const
{
    const String key = store->layout().manifestKey(id);
    PartManifest body = decodePartManifest(openObject(FormatId::PartManifest, got.bytes));
    if (!refMatchesBody(id.ref, body))
        throw Exception(ErrorCodes::CORRUPTED_DATA,
            "CAS gc fold: manifest body ref mismatch at {} (refMatchesBody fail-closed)", key);
    if (!manifestNamespaceMatches(id.root_namespace, body))
        throw Exception(ErrorCodes::CORRUPTED_DATA,
            "CAS gc fold: manifest body namespace mismatch at {} (manifestNamespaceMatches fail-closed)", key);
    return body;
}

ManifestFigures Gc::foldDecodedManifest(const ManifestId & id, const Object & got, const PartManifest & body, int sign,
                                        std::vector<BlobDelta> & deltas, std::map<ManifestId, Etag> & mf_cleanup,
                                        uint32_t txn_ordinal, std::vector<CasEvent> * staged_events)
{
    /// The manifest-wide `blob_hash_len` foreign-width gate is GONE (the field
    /// itself was deleted — entries now carry their own per-entry algo/width). `decodePartManifest`
    /// already fail-closes on an algo byte this BUILD does not know (`blobHashAlgoFromWord` throws
    /// `CORRUPTED_DATA` there) -- but a known algo may still not be ADMITTED to THIS pool yet (a stale
    /// in-memory `admitted_algos` cache reading a manifest another node already admitted a new algo
    /// for). Per-entry admission validation refreshes on miss BEFORE
    /// failing closed, so a genuinely fresh admission is never mistaken for corruption.
    for (const ManifestEntry & entry : body.entries)
        if (entry.placement == EntryPlacement::Blob && !store->isAlgoAdmitted(entry.ref.algo))
        {
            const std::vector<uint8_t> refreshed = store->refreshAdmittedAlgos();
            if (!store->isAlgoAdmitted(entry.ref.algo))
            {
                String names;
                for (size_t i = 0; i < refreshed.size(); ++i)
                {
                    if (i != 0)
                        names += ", ";
                    names += blobHashAlgoName(static_cast<BlobHashAlgo>(refreshed[i]));
                }
                throw Exception(ErrorCodes::CORRUPTED_DATA,
                    "CAS gc fold: manifest entry algo {} not admitted to this pool (algos_used {{{}}})",
                    blobHashAlgoName(entry.ref.algo), names);
            }
        }

    for (const ManifestEntry & entry : body.entries)
        if (entry.placement == EntryPlacement::Blob)
        {
            /// The fold settles the FULL `BlobRef` pair natively -- no bare-digest bridge remains.
            deltas.push_back(BlobDelta{
                .ref = entry.ref,
                .source_id = sourceEdgeId(id, entry.path),
                .remove = (sign < 0),
                .txn_ordinal = txn_ordinal,
                .size = entry.blob_size});
        }

    if (staged_events && store->hasEventSink())
    {
        /// A row that cannot be built is dropped; it must not fail the fold.
        const size_t staged_before = staged_events->size();
        try
        {
            CasEvent & ev = staged_events->emplace_back();
            classifyEvent(ev, sign > 0 ? CasLogEventType::ManifestActivate : CasLogEventType::ManifestRelease, CasEventStatus::Ok);
            ev.namespace_ = id.root_namespace.string();
            ev.manifest_id = manifestRefDebugString(id.ref);
            ev.object_version = got.etag.render();
            ev.stored_bytes = got.bytes.size();
            fillManifestContents(ev, body.entries, store->maxEventFileListEntries());
        }
        catch (...)
        {
            if (staged_events->size() > staged_before)
                staged_events->pop_back();
            logDroppedEvent();
        }
    }

    if (sign < 0)
        mf_cleanup.emplace(id, got.etag);   /// owner removed: defer the exact body delete to recheck
    return manifestFiguresOf(body, got.bytes.size());
}

Gc::CheckpointWitnesses Gc::readCheckpointWitnesses(GcReadAhead & reads,
                                                    const std::map<String, RefTableListing> & ref_tables,
                                                    const CasRefCatalog::Snapshot & catalog_cut,
                                                    const std::function<void()> & throw_if_stopped)
{
    /// Read the checkpoint of every namespace in the round's catalog cut, every namespace `ref_tables`
    /// names, PLUS every namespace a HELD row in `parent_cursors` names. A catalog-only namespace is the
    /// one whose second witness matters MOST: a genuinely empty listing cannot distinguish a namespace
    /// that has no records from one whose records the same enumeration missed.
    ///
    /// EXACT KEY, ALWAYS -- never `RefTableListing::has_ckpt`. Skipping the read because the listing did
    /// not show a `_ckpt` would make the second witness a function of the first, which is precisely the
    /// dependency it exists to break: the listing is a SNAPSHOT, and a `_ckpt` that became durable after
    /// the enumeration is exactly the one whose namespace has records the same enumeration also missed.
    ///
    /// READS UNDER THE CALLER'S ADMISSION, not one of its own. This function used to admit a fresh
    /// operation, which meant that a fence moving mid-round would hand it a NEWER generation than the
    /// round holds and let it read on regardless; taking the caller's read-ahead makes the same fence
    /// movement fail this read the way it fails every other read of the round. Strictly the
    /// fail-closed direction, and it is why there is no `admit` here any more.
    const Layout & layout = store->layout();

    std::set<String> witness_namespaces;
    for (const CatalogEntry & entry : catalog_cut.catalog.entries)
        if (entry.state == NsState::Live || entry.state == NsState::Removing)
            witness_namespaces.insert(entry.ns.string());
    for (const auto & [ns_str, listing] : ref_tables)
        witness_namespaces.insert(ns_str);

    /// WHICH KEYS, decided before any of them is read. Nothing here depends on a body, so the whole
    /// set is known up front and the fetches can overlap; the decisions below still run in the
    /// `std::set` order they always ran in, one namespace at a time.
    struct WitnessKey
    {
        String ns;
        String ckpt_key;
    };
    std::vector<WitnessKey> witness_keys;
    witness_keys.reserve(witness_namespaces.size());
    for (const String & ns_str : witness_namespaces)
    {
        const RootNamespace ns{ns_str};
        /// Use the SAME complete catalog cut the round's walk resolved, never an independent
        /// catalog re-read. A namespace absent from the cut, or present only as a non-walkable
        /// `Creating` row, has no admitted witness key to read this round.
        const auto entry_it = std::lower_bound(
            catalog_cut.catalog.entries.begin(), catalog_cut.catalog.entries.end(), ns,
            [](const CatalogEntry & entry, const RootNamespace & needle) { return entry.ns < needle; });
        if (entry_it == catalog_cut.catalog.entries.end() || entry_it->ns != ns
            || (entry_it->state != NsState::Live && entry_it->state != NsState::Removing))
            continue;
        witness_keys.push_back(
            {ns_str, layout.refCkptKey(NamespaceLifeId::fromCatalogEntry(entry_it->ns, entry_it->incarnation))});
    }

    size_t next_hint = 0;
    const auto topUpWitnessHints = [&]
    {
        while (next_hint < witness_keys.size() && reads.pending() < reads.window())
            reads.hintRead(witness_keys[next_hint++].ckpt_key, ReadFamily::RefCheckpoint);
    };

    CheckpointWitnesses out;
    for (const WitnessKey & witness_key : witness_keys)
    {
        const String & ns_str = witness_key.ns;
        const String & ckpt_key = witness_key.ckpt_key;
        if (throw_if_stopped)
            throw_if_stopped();
        topUpWitnessHints();
        /// THE GET AND THE DECODE ARE SPLIT HERE, rather than taken together through `readCkpt`, so the
        /// catch below can scope to the DECODE ALONE. Wrapping the read too would turn a transport
        /// failure -- which says nothing about this object and everything about the round's ability to
        /// read anything -- into a per-namespace hold, silently narrowing a pool-wide outage to one
        /// namespace. A backend throw still propagates and fails the round, exactly as it always did --
        /// a read-ahead worker's failure is rethrown by the take below, at this same site.
        const std::optional<Object> got = reads.takeRead(ckpt_key, ReadFamily::RefCheckpoint);
        /// ABSENT IS NORMAL AND IS NOT A WITNESS: a namespace has no `_ckpt` until its first snapshot
        /// publication commits, and one that 404s mid-round is a namespace being reclaimed. Neither says
        /// anything about which ids exist, so neither may hold the walk -- and neither may throw
        /// (a GC fold never fails a round on a 404).
        if (!got)
            continue;

        RefCkpt ckpt;
        try
        {
            /// Materialized read, then decode (`readCkpt`'s rule): the object is MUTABLE, so the body
            /// must be fixed before it is parsed.
            ckpt = decodeRefCkpt(got->bytes);
        }
        catch (const Exception & e)
        {
            /// PER-NAMESPACE, NEVER ROUND-WIDE (every per-namespace failure is a clamp or a
            /// hold). This object belongs to exactly one namespace, so it can never be grounds for
            /// refusing to fold another one -- and refusing the whole round is what a single unreadable
            /// 4 KiB object used to do, stopping every namespace's cursor, seal and cleanup for as long
            /// as it stayed unrepaired. It is recorded, named, and left to the walk to hold.
            ///
            /// NAME THE OBJECT. The decode's own message says what is wrong with the bytes and nothing
            /// about WHICH bytes, so without the key an operator cannot find the object to repair.
            out.undecodable.emplace(ns_str, ckpt_key + ": " + e.message());
            continue;
        }
        /// A checkpoint without `checkpoint_snapshot_id` is silent rather than empty: the namespace has
        /// published no snapshot yet.
        if (ckpt.checkpoint_snapshot_id)
            out.witnesses.emplace(ns_str, *ckpt.checkpoint_snapshot_id);
        out.recovery_checkpoints.emplace(ns_str, CkptSample{std::move(ckpt), got->etag});
    }
    return out;
}

std::optional<std::pair<uint64_t, uint64_t>> Gc::newestFoldSealRef(bool unsealed_generations_are_debris,
                                                                     const std::function<void()> & throw_if_stopped)
{
    CasOperation op = store->openRequests().admit();
    const Layout & layout = store->layout();
    const String gen_prefix = layout.gcGenPrefix(0);
    const String top = gen_prefix.substr(0, gen_prefix.size() - 2);   /// ".../gc/gen/"

    /// THE WIDE ENUMERATION IS A HINT HERE TOO, exactly as it is in the ref walk. Trusting it for
    /// NEWEST-ness would reopen the same hole one layer up: an enumeration that omits the true newest
    /// seal hands back an older one, and every hold detected since that older seal is silently lost --
    /// an under-carry, which is the failure this whole path exists to prevent.
    std::set<uint64_t> listed_generations;
    bool listed_anything = false;
    std::optional<std::pair<uint64_t, uint64_t>> newest;
    throw_if_stopped();
    op.forEachListedKey(top, [&](const ListedKey & k)
    {
        listed_anything = true;
        if (const std::optional<uint64_t> generation = layout.generationOfGcGenKey(k.key))
            listed_generations.insert(*generation);
        return true;
    }, Retry::standard(), CasOperation::kCasListPageKeys, {}, throw_if_stopped);
    const uint64_t listed_max_generation = listed_generations.empty() ? 0 : *listed_generations.rbegin();

    /// STEP DOWN THROUGH THE GENERATIONS THE LISTING ITSELF REPORTED until one carries a seal. The
    /// newest generation routinely exists WITHOUT one: a round writes its runs during the reduce phase
    /// and its fold seal only in phase `WriteFoldSeal`, so an ordinary crash in between leaves exactly that
    /// shape. Stopping at the maximum would then refuse a pool whose holds are sitting readable one
    /// generation down -- turning a plain crash into "recreate the pool".
    ///
    /// Stepping down costs no trust that has not already been spent: these are the generations the wide
    /// listing reported, and its maximum -- which the probes above are checking -- is one of them. What
    /// is NOT weakened is the refusal above: a seal found ABOVE the maximum stays terminal, because
    /// that is the listing being caught in a lie rather than merely being incomplete about seals.
    ///
    /// "Never step PAST an unreadable seal" falls out of returning the FIRST generation that carries
    /// one: the caller decodes it and refuses if it cannot, so an undecodable seal ends the search
    /// instead of being skipped over in favour of an older, readable one.
    for (auto it = listed_generations.rbegin(); it != listed_generations.rend(); ++it)
    {
        if (const auto probe = probeGenerationForSeal(*it, throw_if_stopped); probe.seal_attempt)
        {
            newest = std::make_pair(*it, *probe.seal_attempt);
            break;
        }
    }

    /// DETECTION, NOT PROOF -- and labelled as such deliberately, in the same spirit as probe A. Two
    /// NARROW single-generation probes above the wide listing's maximum ask whether that maximum was a
    /// lie. The generation half of the question is arithmetic (generations are dense in minting: a fold
    /// takes `snap_generation + 1`, a rebuild `max_gen + 1`), but the attempt half is not and cannot be
    /// made so -- `attempt` is `lease.seq`, a global counter that advances on EVERY round including
    /// deferred ones, so consecutive generations carry attempts separated by unbounded gaps and there is
    /// no `attempt + 1` to point-read. So the step is an enumeration WITHIN ONE DIRECTORY: strictly
    /// narrower than the pool-wide listing whose maximum it is checking, and honestly not the exact
    /// read the ref walk gets.
    ///
    /// A seal found above the maximum means the wide listing lied about the very thing this path is
    /// deciding, so the answer is REFUSAL, not adoption of the newer seal: a store that misreports its
    /// own enumeration DURING DISASTER RECOVERY does not get a second guess, and silently adopting
    /// whatever the second query returned would just move the trust one query along.
    static constexpr uint64_t kProbeGenerationsAbove = 2;
    for (uint64_t above = 1; above <= kProbeGenerationsAbove; ++above)
    {
        const uint64_t generation = listed_max_generation + above;
        const GenerationSealProbe probe = probeGenerationForSeal(generation, throw_if_stopped);
        if (!probe.seal_attempt)
            continue;
        throw Exception(ErrorCodes::CORRUPTED_DATA,
            "CAS GC rebuild: a fold seal exists at generation {} (attempt {}) while the pool-wide "
            "enumeration of {} reported nothing above generation {}. The enumeration this rebuild "
            "would have taken its baseline from is demonstrably incomplete, so the holds it carries "
            "cannot be trusted to be all of them. GC refuses to rebuild; this pool must be recreated.",
            generation, *probe.seal_attempt, top, listed_max_generation);
    }

    if (newest)
        return newest;

    /// THE VIRGIN VERDICT, and everything it rests on. `gc/state` is already known to adopt no fold
    /// seal (the caller's precondition); the wide listing found no seal; and one narrow probe of
    /// generation 1 -- the first generation any pool would ever mint -- also finds nothing. That is
    /// three pieces of ENUMERATION evidence and no point read, because the seal key's attempt component
    /// has no arithmetic successor to probe. A caller that reads unsealed generations as debris gets the
    /// verdict when both found objects but no seal.
    ///
    /// NAMED RESIDUAL, and the generation-1 probe NARROWS it rather than closing it. On a pool that has
    /// been pruned, generation 1 LEGITIMATELY does not exist -- `pruneSupersededGenerations` deletes
    /// whole old generation prefixes once they age past `gc_snapshot_generations_to_keep` -- so an empty
    /// generation-1 probe proves nothing there. A total enumeration blackout on a lived-in, pruned pool
    /// therefore still reads virgin here, and grants it a clean slate with no holds. What the probe
    /// does buy is the un-pruned case: a young pool whose seals the wide listing hid is caught.
    ///
    /// No closure exists in the current key shapes, because a fold seal cannot be point-read from its
    /// generation alone. The fix is a derivable per-generation marker that CAN be point-read, and it
    /// would survive the blackout precisely because it needs no enumeration. Anything the listing DOES
    /// show above its own maximum is caught by the refusal above instead.
    const GenerationSealProbe genesis = probeGenerationForSeal(1, throw_if_stopped);
    if ((listed_anything || genesis.generation_exists) && !unsealed_generations_are_debris)
        throw Exception(ErrorCodes::CORRUPTED_DATA,
            "CAS GC rebuild: the pool-wide enumeration of {} yielded no fold seal, yet {} -- so the "
            "pool is NOT provably new and its holds cannot be enumerated. GC refuses to rebuild; this "
            "pool must be recreated.",
            top,
            listed_anything ? "that enumeration did return objects under it"
                            : "a narrow probe of generation 1 found objects the wide listing omitted");

    LOG_WARNING(logger,
        "CAS GC rebuild PROCEEDING AS NEVER-SEALED: no fold seal was found by the broad listing of {} "
        "or by the generation-1 probe{}, and gc/state adopts no fold seal (it is absent, unreadable or at "
        "generation 0), so NO durable hold is carried forward. IMPLICATION: if this pool HAS sealed and "
        "then pruned, generation 1 is gone legitimately and this verdict rests on a total enumeration "
        "blackout -- holds may be lost and "
        "GC may reclaim blobs a held namespace still protects. The verdict rests on ENUMERATION ALONE: "
        "no point read can prove it, because a fold seal key needs an attempt component that is a "
        "lease sequence number. Verify with the store operator that the object listing is complete "
        "before trusting this rebuild.",
        top,
        listed_anything || genesis.generation_exists
            ? "; the generations they found hold no seal and are taken as debris of an interrupted round" : "");
    return std::nullopt;
}

Gc::GenerationSealProbe Gc::probeGenerationForSeal(uint64_t generation, const std::function<void()> & throw_if_stopped)
{
    CasOperation op = store->openRequests().admit();
    const Layout & layout = store->layout();

    GenerationSealProbe probe;
    throw_if_stopped();
    op.forEachListedKey(layout.gcGenPrefix(generation), [&](const ListedKey & k)
    {
        probe.generation_exists = true;   /// ANY object proves this generation was minted
        /// Only a key `foldSealKey` itself would produce is a seal. A seal-named key of another shape is refused rather
        /// than read as debris: skipping it could drop the holds it carries.
        const std::optional<uint64_t> attempt = layout.foldSealAttemptOf(k.key, generation);
        if (!attempt)
        {
            if (k.key.ends_with("/fold_seal"))
                throw Exception(ErrorCodes::CORRUPTED_DATA,
                    "CAS GC rebuild: '{}' is named as a fold seal of generation {} but is not a key GC writes, so the "
                    "holds of this pool cannot be read unambiguously. GC refuses to rebuild; remove the object if it is "
                    "not a GC seal and retry.",
                    k.key, generation);
            return true;
        }
        if (!probe.seal_attempt || *probe.seal_attempt < *attempt)
            probe.seal_attempt = *attempt;
        return true;
    }, Retry::standard(), CasOperation::kCasListPageKeys, {}, throw_if_stopped);
    return probe;
}

uint64_t Gc::FoldResult::FrontierDeficit::total() const
{
    return checkpoint_unusable + held + intake_slice_cut + discovery_incomplete + probe_budget + fold_aborted + unattributed;
}

String Gc::FoldResult::FrontierDeficit::describe() const
{
    String out;
    const auto add = [&](const char * name, uint64_t count)
    {
        if (count == 0)
            return;
        if (!out.empty())
            out += ", ";
        out += fmt::format("{}={}", name, count);
    };
    add("checkpoint_unusable", checkpoint_unusable);
    add("held", held);
    add("intake_slice_cut", intake_slice_cut);
    add("discovery_incomplete", discovery_incomplete);
    add("probe_budget", probe_budget);
    add("fold_aborted", fold_aborted);
    add("unattributed", unattributed);
    return out;
}

void Gc::FoldResult::FrontierDeficit::count(FrontierUnproven reason)
{
    switch (reason)
    {
        case FrontierUnproven::Proven: return;
        case FrontierUnproven::CheckpointUnusable: ++checkpoint_unusable; return;
        case FrontierUnproven::Held: ++held; return;
        case FrontierUnproven::IntakeSliceCut: ++intake_slice_cut; return;
        case FrontierUnproven::DiscoveryIncomplete: ++discovery_incomplete; return;
        case FrontierUnproven::Unattributed: ++unattributed; return;
    }
}

namespace
{

/// The sorted `_log` ids of one physical life that the round's hint source names, possibly none. It chooses
/// which keys planning reads first and decides nothing. A view: the source outlives the planning call.
struct RefLifeHint
{
    std::span<const RefTxnId> logs;
};

RefLifeHint hintFromListing(const RefTableListing & listing)
{
    return RefLifeHint{.logs = listing.logs};
}

/// Where one life's walk ends in this attempt, fixed by exact `GET`s before the first manifest read. It is
/// never carried to another attempt: a key read absent then may be present now.
struct RefStopPlan
{
    /// Per epoch planning reached, the greatest sequence it read present; 0 when the first key it read there
    /// was absent.
    std::map<uint64_t, uint64_t> last_present;
    /// The key read absent right after the last present record of the final epoch. Unset when planning ended
    /// at a terminal record, an undecodable body or the crossing limit.
    std::optional<RefTxnId> stop;
    /// The listing named no id above the first key.
    bool hint_empty = true;
    bool first_present = false;
    uint64_t crossings = 0;
    bool crossing_limit_reached = false;

    bool isStop(const RefTxnId & id) const { return stop && id == *stop; }

    /// At or below a sequence planning read present in a reached epoch.
    bool covers(const RefTxnId & id) const
    {
        const auto it = last_present.find(id.writer_epoch);
        return it != last_present.end() && id.ref_sequence <= it->second;
    }
};

/// Seal crossings one life's planning follows. A longer chain of epochs leaves the life unproven this round and
/// the walk keeps the prefix it applied.
constexpr uint64_t kRefPlanMaxCrossings = 64;

/// Least gap between two progress lines of pass 2.
constexpr uint64_t kRefIntakeProgressIntervalMs = 60 * 1000;

/// Ref-log bodies planning read, kept by exact key for the walk under a byte cap summed over the round's lives.
class RetainedRefBodies
{
public:
    explicit RetainedRefBodies(size_t cap_bytes_) : cap_bytes(cap_bytes_) {}

    void keep(const String & key, Object object)
    {
        if (object.bytes.size() > cap_bytes - kept_bytes)
            return;
        kept_bytes += object.bytes.size();
        bodies.emplace(key, std::move(object));
    }

    std::optional<Object> take(const String & key)
    {
        const auto it = bodies.find(key);
        if (it == bodies.end())
            return std::nullopt;
        Object object = std::move(it->second);
        bodies.erase(it);
        return object;
    }

    bool contains(const String & key) const { return bodies.contains(key); }

    /// The body kept for `key`, or null; valid until `take(key)`.
    const Object * find(const String & key) const
    {
        const auto it = bodies.find(key);
        return it == bodies.end() ? nullptr : &it->second;
    }

    /// Bytes kept over the round, including bodies the walk has taken since.
    size_t keptBytes() const { return kept_bytes; }

private:
    const size_t cap_bytes;
    size_t kept_bytes = 0;
    std::unordered_map<String, Object> bodies;
};

/// How the chain continues after a record planning read present.
struct PlannedRecord
{
    enum class Kind : uint8_t
    {
        /// The successor is the next sequence of the same epoch.
        Ordinary,
        /// The successor is `head`, in a later epoch.
        Seal,
        /// A terminal record or a body the walk will hold at: planning has no key to read after it.
        End,
    };
    Kind kind = Kind::End;
    RefTxnId head{};
};

PlannedRecord classifyPlannedRecord(const Object & object, const String & key, const NamespaceLifeId & life, const RefTxnId & id)
{
    std::optional<RefTxnId> successor;
    std::optional<RefEpochTransition> transition;
    try
    {
        planned_record_decode_probe.run();
        const RefLogTxn txn = decodeRefLogTxn(openObject(FormatId::RefLog, object.bytes), life.ns.string(), id);
        successor = refChainSuccessor(txn);
        transition = refEpochTransitionOf(txn);
    }
    catch (Exception & e)
    {
        /// Planning ends at a malformed body; the walk holds the life when it decodes the same body.
        if (!isMalformedStoredRecordError(e))
        {
            e.addMessage("while GC planning decodes the ref log `{}` of namespace `{}`", key, life.ns.string());
            throw;
        }
        return {};
    }
    if (!successor)
        return {};
    if (!transition)
        return {.kind = PlannedRecord::Kind::Ordinary};
    /// A seal must lead to a later epoch; planning stops at any other and the walk validates the link.
    if (transition->next_epoch <= id.writer_epoch)
        return {};
    return {.kind = PlannedRecord::Kind::Seal, .head = *successor};
}

/// A walk's reader that serves the bodies planning kept and reads every other key inline. It hints nothing.
class RetainedRefBodiesReader final : public KeyReader
{
public:
    RetainedRefBodiesReader(CasOperation & op_, RetainedRefBodies & retained_) : op(op_), retained(retained_) {}

    void hint(const String &) override {}
    std::optional<Object> take(const String & key) override
    {
        if (std::optional<Object> kept = retained.take(key))
            return kept;
        return op.read(key, Retry::standard());
    }
    void discard(const String &) override {}
    size_t pending() const override { return 0; }
    size_t window() const override { return 0; }

private:
    CasOperation & op;
    RetainedRefBodies & retained;
};

uint64_t saturatingAdd(uint64_t a, uint64_t b)
{
    return a > std::numeric_limits<uint64_t>::max() - b ? std::numeric_limits<uint64_t>::max() : a + b;
}

/// Fixes where the walk of `life` ends in this attempt, starting at its first expected key `first`, which it
/// always reads. In each epoch it reads the greatest hinted id above the last record read present, doubles past
/// that record to the first key read absent and bisects strictly between the two; a seal sends it to the head
/// the seal's body names. Every absence it relies on is an exact `GET` answered absent, and every read error
/// propagates. Bodies it reads go to `retained`; its absent reads are added to `ref_log_absent_reads`. It asks
/// `stop_requested` before every read and returns no plan once it answers true, because what it read so far
/// fixes no stop.
std::optional<RefStopPlan> planRefStops(GcReadAhead & reads, const Layout & layout, const NamespaceLifeId & life,
                                        const RefTxnId & first, const RefLifeHint & hint, RetainedRefBodies & retained,
                                        uint64_t & absent_probes, const std::function<bool()> & stop_requested,
                                        uint64_t max_crossings = kRefPlanMaxCrossings)
{
    RefStopPlan plan;
    plan.hint_empty = std::upper_bound(hint.logs.begin(), hint.logs.end(), first) == hint.logs.end();

    bool stopped = false;
    const auto read = [&](const RefTxnId & id) -> std::optional<PlannedRecord>
    {
        if (stop_requested())
        {
            stopped = true;
            return std::nullopt;
        }
        const String key = layout.refLogKey(life, id);
        std::optional<Object> got = reads.takeRead(key, ReadFamily::RefLog);
        if (!got)
        {
            ++absent_probes;
            return std::nullopt;
        }
        const PlannedRecord record = classifyPlannedRecord(*got, key, life, id);
        retained.keep(key, std::move(*got));
        return record;
    };

    RefTxnId head = first;
    while (true)
    {
        const uint64_t epoch = head.writer_epoch;
        uint64_t & last_present = plan.last_present[epoch];
        std::optional<PlannedRecord> record = read(head);
        if (stopped)
            return std::nullopt;
        if (head == first)
            plan.first_present = record.has_value();
        if (!record)
        {
            plan.stop = head;
            return plan;
        }
        uint64_t lo = head.ref_sequence;
        last_present = lo;
        /// Set only from a key read absent.
        std::optional<uint64_t> hi;
        const auto probe = [&](uint64_t sequence)
        {
            std::optional<PlannedRecord> got = read(RefTxnId{epoch, sequence});
            if (stopped)
                return;
            if (got)
            {
                record = got;
                lo = sequence;
                last_present = sequence;
            }
            else
                hi = sequence;
        };

        const auto past_epoch = std::upper_bound(
            hint.logs.begin(), hint.logs.end(), RefTxnId{epoch, std::numeric_limits<uint64_t>::max()});
        if (record->kind == PlannedRecord::Kind::Ordinary && past_epoch != hint.logs.begin()
            && std::prev(past_epoch)->writer_epoch == epoch && lo < std::prev(past_epoch)->ref_sequence)
            probe(std::prev(past_epoch)->ref_sequence);

        const uint64_t base = lo;
        for (uint64_t step = 1; !stopped && record->kind == PlannedRecord::Kind::Ordinary && !hi; step = saturatingAdd(step, step))
        {
            const uint64_t sequence = saturatingAdd(base, step);
            if (sequence <= lo)
                break;
            probe(sequence);
        }

        while (!stopped && record->kind == PlannedRecord::Kind::Ordinary && hi && *hi - lo > 1)
            probe(lo + (*hi - lo) / 2);
        if (stopped)
            return std::nullopt;

        switch (record->kind)
        {
            case PlannedRecord::Kind::Ordinary:
                if (hi && *hi - lo == 1)
                    plan.stop = RefTxnId{epoch, *hi};
                return plan;
            case PlannedRecord::Kind::End:
                return plan;
            case PlannedRecord::Kind::Seal:
                if (plan.crossings == max_crossings)
                {
                    plan.crossing_limit_reached = true;
                    return plan;
                }
                ++plan.crossings;
                head = record->head;
                break;
        }
    }
}

}

IntentCreateResult Gc::createIntentOnWorker(CasOperation & worker, const Layout & layout, const BlobRef & ref,
                                            const CanonicalIdentity & identity) const
{
    IntentCreateResult created;
    try
    {
        created = createBlobIntent(worker, layout, ref, identity, Retry::standard());
    }
    catch (...)
    {
        LOG_WARNING(logger,
            "CAS gc: the deletion-intent create of blob {} failed; the round fails before its commit: {}",
            blobIdOf(ref), getCurrentExceptionMessage(false));
        throw;
    }
    if (created.outcome == IntentCreate::Unconfirmed)
        ProfileEvents::increment(ProfileEvents::CASGCIntentCreatesUnconfirmed);
    return created;
}

Gc::FoldResult Gc::fold(GcState & state, std::optional<Etag> & state_etag,
                        RoundReport & report,
                        uint64_t current_round, const RefPlan & walk_plan, UniversePolicy policy,
                        GcRoundWorkBudget & work_budget, bool run_orphan_manifest_sweep,
                        const GcEventRound & event_round)
{
    CasOperation op = store->openRequests().admit();
    const Layout & layout = store->layout();
    /// The fold's read-ahead and jobs. A hinted read fetches through `op`'s own admitted generation and is taken at
    /// the site, and in the order, of the inline read; only the moment of the fetch moves. At `gc_io_concurrency` 1
    /// it hints nothing and every take is the inline read.
    GcReadAhead reads(op, store->openRequests(), *io_pool, store->poolConfig().gc_io_concurrency);
    reads.enableFamilyAccounting(intake_clock_ns);
    FoldResult result;

    /// 1. Group the round's one enumeration of `cas/ns/stream/` (taken before the defer decision) into
    /// per-table immutable-object listings. That single enumeration serves the defer signal, the
    /// ref-log intake, and ref-object cleanup planning alike.
    ///
    /// THE ROUND LISTS THIS PREFIX ONCE. The intake does not need a second opinion about the listing
    /// because it does not consult the listing for completeness at all -- it walks by exact key from
    /// the cursor.
    ///
    /// Phase `GroupRefObjects`: the strict regrouping -- what this round will fold, decided before it
    /// reads a single body. No I/O: the keys are already in hand.
    std::optional<GcPhaseTimer> ref_list_timer;
    ref_list_timer.emplace(phase_hooks, GcPhase::GroupRefObjects);
    const RefScanSummary & ref_scan = walk_plan.refScan();
    const std::vector<String> & ref_object_keys = ref_scan.keys;

    /// The round's ONE catalog `GET`. `live_incarnation` names, for every
    /// namespace the catalog admits as `Live`/`Removing`, the ONE incarnation the fold may act on --
    /// `Creating` is excluded, matching `discoverUniverse` (no publication can exist yet). This is what
    /// makes the fold catalog-authoritative rather than LIST-authoritative: the pool-wide ref LIST
    /// remains the round's intra-namespace hint (what a namespace the catalog already named has
    /// listed), never the source of WHICH namespaces exist. Reused below for the catalog-only walk
    /// targets, so the round pays this GET once.
    const CasRefCatalog::Snapshot & catalog_snapshot = walk_plan.catalogCut();
    std::map<String, UInt128> live_incarnation;
    /// A `Creating` life IS named by the catalog -- `live_incarnation` excludes it
    /// only because it is not yet WALKABLE (no publication can exist), not because the
    /// namespace is unaccounted. `completeCreation` publishes `_ckpt` (step 2) strictly BEFORE the
    /// `Creating -> Live` CAS (step 3), so every ordinary namespace creation has a real window --
    /// crash-stalled or merely mid-flight -- where a `Creating` entry's own `_ckpt` is durable and
    /// listed while the entry itself is absent from `live_incarnation`. R10's un-cataloged anomaly
    /// below must tell that apart from genuine "nothing in the catalog names this at all" debris, or
    /// an ordinary or stalled creation suppresses the whole round's reclamation until someone
    /// recreates the exact name and drives `reconcileStaleCreator` -- unbounded in the stalled case.
    for (const NamespaceLifeId & life : walk_plan.lives())
        live_incarnation.emplace(life.ns.string(), life.incarnation);
    /// Carry the complete cut on the result so every later consumer this round --
    /// `cleanupRefObjects` and terminal-evidence attribution -- retains both the chosen incarnation and
    /// the lifecycle/absence distinction instead of re-reading or reducing the catalog independently.
    result.catalog_cut = catalog_snapshot;
    /// THE POSITIVE EMPTY-UNIVERSE PROOF (see the destructive gate below). `etag` is guaranteed by
    /// `CasRefCatalog::read` on every operational path -- absence there is `CORRUPTED_DATA`, never an
    /// empty snapshot -- but the check stays here so this fails closed if a bootstrap/test snapshot
    /// ever reaches this line. `entries` (not `live_incarnation`, which drops `Creating`) is the right
    /// source: a catalog holding only `Creating` rows must NOT read as an empty universe, and `entries`
    /// is the one view that still carries those rows.
    result.catalog_cut_proved_empty = catalog_snapshot.etag.has_value() && catalog_snapshot.catalog.entries.empty();

    /// A malformed ref-object key or namespace aborts ref folding for the whole round: the
    /// round produces no ref delta, advances no cursor, and authorizes no destructive work -- recorded as
    /// an anomaly (which drives `suppress_destructive`), never a throw that wedges the round.
    std::map<String, RefTableListing> ref_tables;
    bool ref_folding_aborted = false;
    try
    {
        const auto physical_tables = groupRefKeys(layout, ref_object_keys);
        for (const auto & [life_id, listing] : physical_tables)
        {
            const auto life = catalog_snapshot.life_index.resolve(life_id);
            if (!life)
                continue;   /// absent from the post-LIST cut: inert dead-life debris
            const auto live_it = live_incarnation.find(life->ns.string());
            if (live_it != live_incarnation.end() && live_it->second == life_id)
                ref_tables.emplace(life->ns.string(), listing);
        }
    }
    catch (const Exception & e)
    {
        ref_folding_aborted = true;
        report.recordAnomaly(RootNamespace{}, 0, ManifestId{},
                             "malformed ref-object key: ref folding aborted this round");
        LOG_WARNING(logger,
                    "CAS GC ref intake: {} -- aborting ref folding for the round", e.message());
    }
    for (const auto & [ns_str, listing] : ref_tables)
        result.root_shards.emplace_back(RootNamespace{ns_str}, 0);

    ref_list_timer->metric(GcKey::namespaces_with_ref_objects, ref_tables.size());
    /// The round's only whole-round ref abort: a key attributable to no namespace.
    ref_list_timer->metric(GcKey::is_ref_folding_aborted, ref_folding_aborted ? 1 : 0);
    ref_list_timer.reset();   /// emits the `GroupRefObjects` row

    /// Parent cursors — the per-(ns,shard) cursors a prior round sealed. `listRefPrefix` read them from
    /// the fold seal at the adopted (snap_generation, snap_attempt) before it built this round's one
    /// walk plan (the fold seal IS the coverage record).
    /// Absent => fresh pool (cursor 0). A folded event must never be re-folded from 0 (that double-counts
    /// blob in-degree => silent over-pin/leak).
    /// A live `gc/state` whose adopted
    /// fold seal OBJECT is MISSING is corrupt bookkeeping, never an empty baseline — treating it as
    /// empty would re-fold only journal tails and mass-condemn everything the lost snapshot
    /// protected. NOTE the distinction from a PRESENT seal with empty `ref_lives` (a legitimate
    /// empty-universe generation) — the audit keys on object absence, not coverage emptiness.
    ///
    /// Phase `LoadFoldState`. The scope reaches down to `discover_ref_seal` below, because that is
    /// a SECOND GET of the SAME key at the SAME (generation, attempt): the two reads belong on one row.
    /// Everything between them is I/O-free (a `resize`, three lambda
    /// DEFINITIONS, and plain assignments), so the duration is honestly the two GETs and their decodes.
    std::optional<GcPhaseTimer> seal_read_timer;
    seal_read_timer.emplace(phase_hooks, GcPhase::LoadFoldState);
    const std::optional<CasFoldSeal> adopted_seal = readFoldSeal(state.snap_generation, state.snap_attempt);
    if (!adopted_seal && state.snap_generation > 0)
    {
        /// A deposed leader hears only the fact: a rebuild does not repair a lost leadership.
        const String missing = fmt::format(
            "CAS GC: the adopted fold seal (generation {}, attempt {}) is missing", state.snap_generation, state.snap_attempt);
        throwIfStateMoved(op, state_etag, missing);
        throw Exception(ErrorCodes::CORRUPTED_DATA,
            "{} under a live gc/state. {}", missing, kCorruptBookkeeping);
    }
    /// Every fold decision below starts from the immutable plan, never from the raw scan that supplied
    /// it. The successor seal owns its mutable copy; this separate const snapshot remains the prior
    /// coverage/hold view while the successor earns changes later in this fold.
    const std::map<UInt128, RefLifeFoldState> parent_ref_lives = walk_plan.parentFoldStates();
    result.fold_seal.ref_lives = walk_plan.successorFoldStates();

    /// Retired-in-snapshot: the prior generation's condemned entries RIDE the source-edge run as
    /// `RunMarker::Condemned` sentinel rows, so the round no longer reads any separate retired-list object —
    /// the parent seal's `blob_target_runs` ARE the retired input. The per-gc-shard `condemned_summary`
    /// the seal carries below is distilled from the `still_retired` rows each shard re-emits, making the
    /// next round's `rowDecisionDue` / pure-carry decisions zero-I/O.
    const uint64_t condemn_round = state.round + 1;
    result.retired_merge.resize(state.gc_shards);

    /// A body shorter than the pool's envelope is not a blob GC can account for: counted and recorded, and the
    /// fold neither condemns, adopts nor deletes it, so one bad object cannot stop every round.
    const uint64_t blob_header_len = store->poolMeta().blob_header_len;
    const auto undecodableHead = [&](const BlobRef & ref, const Meta & observed, bool spared)
    {
        ProfileEvents::increment(ProfileEvents::CASGCUndecodableBlobBody);
        EventEmitter{*store}.emit([&](CasEvent & e)
        {
            classifyEvent(e, CasLogEventType::BlobHeaderValidate, CasEventStatus::Failed,
                spared ? CasReasonCode::BlobReferencedAgain : CasReasonCode::None);
            event_round.stamp(e);
            e.blob_hash = blobIdOf(ref);
            e.object_version = observed.etag.render();
            e.stored_bytes = observed.size;
            e.error_code = ErrorCodes::CORRUPTED_DATA;
            e.error = fmt::format("body of {} bytes is shorter than the blob header of {} bytes", observed.size, blob_header_len);
        });
    };
    const auto blobHeadOf = [&](const BlobRef & ref, const std::optional<Meta> & observed, bool spared = false) -> BlobHead
    {
        BlobHead head = classifyBlobBody(observed, blob_header_len);
        if (head.undecodable)
            undecodableHead(ref, *observed, spared);
        return head;
    };

    /// The decision `HEAD` of a touched key that has a row: every rule of that row in this round reads it,
    /// whatever it answers. A plain HEAD with no events and no counters. It is sent inline from the round thread,
    /// while the merge decides the row, not read ahead.
    const auto peek_head = [&](const BlobRef & ref) -> BlobHead
    {
        return blobHeadOf(ref, op.head(layout.blobKey(ref), Retry::standard()));
    };

    /// Blob keys of pending rows whose `HEAD` is hinted and not yet taken.
    std::unordered_set<String> pending_head_reserved;
    /// Blob keys of spared rows whose `HEAD` is hinted and not yet taken.
    std::unordered_set<String> spare_head_reserved;
    /// The pending row whose redelete slot the fold has taken and whose `HEAD` it takes next.
    std::optional<String> settling_pending_head;
    uint64_t pending_heads_hinted_at_settle = 0;
    uint64_t spare_heads_hinted_at_settle = 0;

    /// The `HEAD` before a pending row's body delete, taken when the merge settles the row. It is sent in the
    /// merge, so after the round's cut and before the row's run is written. A failed `HEAD` fails the round before
    /// any body delete and before its commit, so the row stays pending.
    const auto pending_head = [&](const BlobRef & ref) -> BlobHead
    {
        const String key = layout.blobKey(ref);
        pending_head_reserved.erase(key);
        settling_pending_head.reset();
        try
        {
            return blobHeadOf(ref, reads.takeHead(key, ReadFamily::PendingHead));
        }
        catch (...)
        {
            ProfileEvents::increment(ProfileEvents::CASGCRetiredBodyDeleteFailed);
            ++report.body_delete_failed;
            LOG_WARNING(logger,
                "CAS gc: the HEAD before the pending delete of blob {} (key `{}`) failed; the round fails before its "
                "commit and the row stays pending: {}",
                blobIdOf(ref), key, getCurrentExceptionMessage(false));
            throw;
        }
    };

    /// The `HEAD` of a spared row, sent in the merge, so after the round's cut. Only an answer of this round may
    /// show that the row's token is gone: one read earlier can predate the body the row names.
    const auto spare_head = [&](const BlobRef & ref) -> BlobHead
    {
        const String key = layout.blobKey(ref);
        spare_head_reserved.erase(key);
        try
        {
            return blobHeadOf(ref, reads.takeHead(key, ReadFamily::SpareHead), /*spared*/ true);
        }
        catch (...)
        {
            LOG_WARNING(logger,
                "CAS gc: the HEAD of spared blob {} (key `{}`) failed; the round fails before its commit and the row "
                "keeps its state: {}", blobIdOf(ref), key, getCurrentExceptionMessage(false));
            throw;
        }
    };

    /// The fold's jobs, this one and `fresh_request`, run inline at width 1 and otherwise on the I/O pool,
    /// `gc_io_concurrency` at a time. The fold takes an answer before it writes the row: only a confirmed create may
    /// record `pending`. Once a job throws, the round fails with that error, and `GcReadAhead::startJob` sends none
    /// of the jobs not started yet.
    const auto create_request = [this, layout_ptr = &layout](const BlobRef & ref, const CanonicalIdentity & identity)
    {
        return [this, layout_ptr, ref, identity](CasOperation & worker)
        {
            return createIntentOnWorker(worker, *layout_ptr, ref, identity);
        };
    };

    /// The job of a blob that reached in-degree zero with no row: ONE `HEAD`, the pure decision, and the intent
    /// create on `Create`, all on the worker (inline at width 1). It holds values, the `Gc` and the `Layout` only,
    /// which outlive `reads`.
    struct FreshTransitionJobAnswer
    {
        std::optional<Meta> observed;
        FreshTransitionAnswer answer;
    };
    const auto fresh_request = [this, layout_ptr = &layout, blob_header_len](const BlobRef & ref, const IntentRuleInput & input)
    {
        return [this, layout_ptr, blob_header_len, ref, input](CasOperation & worker)
        {
            FreshTransitionJobAnswer out;
            /// `createIntentOnWorker` logs its own failure, so a failed create is not logged again here.
            std::string_view stage = "head";
            try
            {
                out.answer = runFreshTransition(ref, input,
                    [&](const BlobRef &)
                    {
                        out.observed = worker.head(layout_ptr->blobKey(ref), Retry::standard());
                        stage = "decide";
                        return classifyBlobBody(out.observed, blob_header_len);
                    },
                    [&](const BlobRef & created_ref, const CanonicalIdentity & identity)
                    {
                        stage = "create";
                        return createIntentOnWorker(worker, *layout_ptr, created_ref, identity);
                    });
            }
            catch (...)
            {
                if (stage != "create")
                    LOG_WARNING(logger,
                        "CAS gc: the {} of candidate blob {} (key `{}`) failed; the round fails before its commit: {}",
                        stage == "head" ? "HEAD" : "decision", blobIdOf(ref), layout_ptr->blobKey(ref),
                        getCurrentExceptionMessage(false));
                throw;
            }
            return out;
        };
    };
    uint64_t candidate_head_takes = 0;
    FoldJobs fold_jobs;
    /// The trail and the counters of a fresh transition come from its answer, on the round thread, in start order:
    /// a job that throws leaves none.
    fold_jobs.start_fresh = [&](const BlobRef & ref, const IntentRuleInput & input) -> FreshTransitionTake
    {
        std::function<FreshTransitionJobAnswer()> taken = reads.startJob<FreshTransitionJobAnswer>(fresh_request(ref, input));
        return [&, ref, taken]
        {
            FreshTransitionJobAnswer got = taken();
            if (got.answer.head.undecodable)
                undecodableHead(ref, *got.observed, /*spared*/ false);
            else if (!got.observed || !got.answer.head.meta->etag.canonical())
            {
                EventEmitter{*store}.emit([&](CasEvent & e)
                {
                    event_round.stamp(e);
                    e.blob_hash = blobIdOf(ref);
                    if (!got.observed)
                    {
                        classifyEvent(e, CasLogEventType::BlobCondemn, CasEventStatus::Skipped, CasReasonCode::ObjectAbsent);
                        return;
                    }
                    classifyEvent(e, CasLogEventType::BlobCondemn, CasEventStatus::Skipped, CasReasonCode::VersionUnrecognized);
                    e.object_version = got.answer.head.meta->etag.render();
                    e.payload_bytes = got.answer.head.meta->size;
                    e.stored_bytes = got.answer.head.meta->size + blob_header_len;
                });
            }
            const std::optional<IntentDecision> & decision = got.answer.decision;
            if (decision && (decision->step == IntentStep::Create || decision->step == IntentStep::Candidate))
            {
                ++report.candidates;
                ++report.condemned;
                EventEmitter{*store}.emit([&](CasEvent & e)
                {
                    classifyEvent(e, CasLogEventType::BlobCondemn, CasEventStatus::Ok);
                    event_round.stamp(e);
                    e.blob_hash = blobIdOf(ref);
                    e.object_version = got.answer.head.meta->etag.render();
                    e.payload_bytes = got.answer.head.meta->size;
                    e.stored_bytes = got.answer.head.meta->size + blob_header_len;
                });
            }
            ++candidate_head_takes;
            return std::move(got.answer);
        };
    };
    fold_jobs.start_create = [&reads, &create_request](const BlobRef & ref, const CanonicalIdentity & identity)
    {
        return reads.startJob<IntentCreateResult>(create_request(ref, identity));
    };
    fold_jobs.window = reads.jobWindow();

    const uint64_t new_generation = state.snap_generation + 1;
    /// The fold mints THIS round's attempt id from `lease.seq` (the renew/steal paths bump it every
    /// round and never go back). EVERY fold-artifact WRITE below lands under this
    /// attempt; the PARENT-generation READS keep using `state.snap_attempt` (the attempt the prior round
    /// adopted). The fold-adopt CAS #1 then commits `(new_generation, attempt)` together — a deposed
    /// leader's fold lands under its own unadopted attempt and is invisible to every reader.
    const uint64_t attempt = state.lease.seq;
    result.fold_seal.generation = new_generation;
    result.fold_seal.parent_generation = state.snap_generation;

    std::vector<BlobDelta> deltas;
    /// Manifest figures of the logs folded this round; unset once a sums step failed.
    std::optional<ManifestSumsDelta> manifest_sums = ManifestSumsDelta{};
    /// APPLY-LEDGER PROBE's round-local ledger (see `TxnApplyLedger`). Grows one entry per ref log the intake
    /// opens; the reducers mark `applied` through `&ledger.applied` at the point they consume a delta.
    TxnApplyLedger ledger;
    bool folded_any = false;

    /// CURSOR-COUNT PROBE -- intake-layer identity. `logs_applied` counts, at the SINGLE cursor-advance site
    /// below, every log whose whole body folded. At seal time it is compared against a recomputation
    /// from the sealed coverage and the listing. The two are derived differently (a running counter vs
    /// a recomputation), so a control-flow bug that advances a cursor without folding breaks the
    /// equality.
    ///
    /// REACH, stated so this is not over-trusted: the recomputation reads the SAME listing the intake
    /// read, so this probe is BLIND to a record missing from that listing. It is a control-flow assertion, not
    /// a detector for the skipped-transaction defect. Nothing here checks the listing; the apply-ledger probe
    /// covers what happens below the intake.
    uint64_t logs_applied = 0;

    /// The adopted parent seal, read once at the ADOPTED (snap_generation, snap_attempt): it carries the
    /// parent generation's `blob_target_runs` (resolved below into per-gc-shard prior runs) and the parent
    /// `condemned_summary` (the pure-carry decision). A completed round leaves its fold seal there; a fresh
    /// pool has none (empty seal). Under the snapshot+log ref model there is no per-shard token-diff Skip:
    /// the "did this table change" signal is simply whether the global LIST returned any log id above the
    /// table's durable cursor, which the per-table loop below tests directly.
    /// SECOND read of the key `adopted_seal` already holds: same generation, same attempt, same bytes
    /// (nothing between the two touches `state.snap_generation` / `snap_attempt` or writes that key).
    /// One redundant GET per folding round, and the round's FIFTH GET of this one key overall --
    /// `rowDecisionDue` and `listRefPrefix` make two in `PlanFold`, `LoadParentRuns` a third,
    /// `adopted_seal` above a fourth.
    CasFoldSeal discover_ref_seal;
    if (const auto fold_seal = readFoldSeal(state.snap_generation, state.snap_attempt))
        discover_ref_seal = *fold_seal;
    seal_read_timer->metric(GcKey::parent_namespaces, parent_ref_lives.size());
    seal_read_timer.reset();   /// emits the `LoadFoldState` row

    /// Each fully-folded `remove_namespace` transaction earns terminal cleanup evidence.
    std::vector<std::pair<RootNamespace, RefTxnId>> new_removals;

    /// 2-3. Ref-log intake, along the CHAIN. For each table the walk reads exact keys in successor order
    /// (`refChainSuccessor`): the next record's id follows from the last one's body, so the round never
    /// asks the listing what to read. Each body is decoded+validated and every explicit
    /// owner-change folds into `foldManifestEdges` (which reads the manifest body and appends per-blob
    /// `BlobDelta`s to `deltas`). The durable cursor advances per FULLY folded log; a missing manifest body
    /// clamps this table below the log (barrier, re-read next round) while other tables keep folding.
    ///
    /// THE LISTING IS A HINT, and demoting it is the point of this loop. It used to be the source of
    /// truth for which records exist, so a store that omitted a durable key from an enumeration -- the
    /// observed `0x1430c`/`0x1430d` shape -- made the round skip those records' owner edges and then seal
    /// a cursor ABOVE them, which is unrecoverable (a record below the cursor is never re-read). Under
    /// chain intake such an omission is a NON-EVENT: the exact GET finds the record anyway. The hint
    /// keeps two jobs here:
    ///   (a) the WITNESS set that makes an absent key decidable:
    ///         absent, no listed id above it  => this namespace's frontier this round (normal end);
    ///         absent, a listed id above it   => impossible on the chain, so the store is lying or a
    ///                                           durable record was lost: HOLD the namespace at
    ///                                           classification `Clamped` with its cursor unmoved;
    ///   (b) where planning starts probing in an epoch; the greatest key it reads present bounds the read-ahead.
    ///
    /// An epoch is crossed only through a tombstone, to the successor its body names (`{next_epoch,1}`,
    /// or `{E+1,1}` for one without the field), and the head there must link back to it
    /// (`validateRefChainLink`). A cursor of unknown kind resumes by `resolveRefCursorSuccessor`.
    ///
    /// PER-NAMESPACE FAILURES ARE PER-NAMESPACE: an unreadable or undecodable body belongs to
    /// exactly one namespace and clamps only it. The whole-round abort survives ONLY for a key that cannot
    /// be attributed to any namespace at all (`groupRefKeys` above), which is why nothing in this loop
    /// sets `ref_folding_aborted` anymore.
    ///
    /// Phase `ReadRefChanges`: one GET per record (always owed -- the round read every body anyway),
    /// plus the exact 404 probes that fix each namespace's stop -- one for a quiet namespace, up to about
    /// `1 + log2(m + 1)` for one `m` records past its listed tail -- the reads that resolve a cold cursor,
    /// and one GET per manifest edge, which on a busy pool is where the round's object-read budget goes.
    /// It also carries the cursor-count probe's two numbers -- reported on EVERY healthy round, so
    /// "logs_accounted always equals logs_applied" becomes an observable property of the table rather than
    /// a claim in a comment.
    ///
    /// THE REQUESTS ARE THE SAME ONES; ONLY THEIR TIMING MOVED. Four sites below hand their keys to the
    /// round's `GcReadAhead` before the walk reaches them -- the checkpoints, each namespace's first walk
    /// position, this epoch's next positions, and a decoded log's manifest edges -- so the phase's round
    /// trips overlap instead of running strictly one after another. Every take happens where the inline
    /// read happened, in the same order, and increments the same counters, so this row's semantic metrics
    /// do not depend on `gc_io_concurrency` unless the slice cuts the walk: pass 1 reads one read-ahead
    /// window, whose size follows `gc_io_concurrency`. Its S3 verb counts include the workers' requests that
    /// ran during the phase.
    std::optional<GcPhaseTimer> intake_timer;
    intake_timer.emplace(phase_hooks, GcPhase::ReadRefChanges);
    /// The slice of `kRefIntakeBudgetMs` that bounds pass 2 of the walk below. It starts before planning, so
    /// planning time is taken from the walk.
    const uint64_t intake_deadline_ms = mono_ms_fn() + kRefIntakeBudgetMs;
    uint64_t intake_tables_changed = 0;
    uint64_t intake_tables_clamped = 0;
    uint64_t intake_tables_held = 0;
    uint64_t intake_absent_probes = 0;
    uint64_t intake_epoch_crossings = 0;
    uint64_t intake_cursor_resolves = 0;
    uint64_t intake_cursor_resolve_ns = 0;

    /// Cursor-count probe's raw material: per namespace, the CONTIGUOUS runs of ids this round walked, one per epoch
    /// entered, recorded as `[first, last]`. The recomputation below turns them back into a count and
    /// compares it with the counter the advance site incremented -- so a cursor that moved over a position
    /// nothing applied inflates the first number and fails the round closed.
    std::map<String, std::vector<std::pair<RefTxnId, RefTxnId>>> walked_segments;

    /// The round's SECOND witness source, independent of the listing -- see `readCheckpointWitnesses`
    /// for what it decides and why a listing alone cannot decide it. Its `undecodable` half names the
    /// namespaces whose `_ckpt` is present and unreadable; each of those is HELD below, and only those.
    const CheckpointWitnesses checkpoints = readCheckpointWitnesses(reads, ref_tables, catalog_snapshot);
    reads.closeApply();
    const std::map<String, RefTxnId> & checkpoint_witness = checkpoints.witnesses;

    /// WHICH NAMESPACES THIS ROUND WALKS -- i.e. THE ROUND'S UNIVERSE, the set the destructive gate owes
    /// a frontier proof for (`UniversePolicy` says why only the catalog can bound it): EVERY
    /// `Live`/`Removing` row of this round's frozen catalog cut, and nothing else.
    ///
    /// The listing is a HINT and cannot change that set in either direction. It cannot SHRINK it -- a
    /// store that goes quiet about a namespace, or stops listing one to clear its hold, leaves the
    /// catalog row and therefore the obligation untouched -- and it cannot GROW it either, since a
    /// physical id the catalog does not name is inert debris rather than a namespace to prove.
    ///
    /// A namespace with no hint entry walks against an EMPTY listing: it has no hint witnesses, but it
    /// still reads its next key by exact key, whose absence IS the frontier proof and whose PRESENCE
    /// means the namespace was wrongly quiet and gets walked properly this round. A
    /// carried hold additionally supplies the witness that keeps an absent below its position from
    /// reading as a frontier.
    ///
    /// COST: held namespaces are always walked (their retry is a liveness obligation, not a budgeted
    /// nicety); the merely-QUIET ones are bounded by `gc_frontier_probe_budget`, and the ones the budget
    /// does not reach are simply unproven, which suppresses the round's destruction. In a healthy pool
    /// that budget is rarely touched; dead physical lives are excluded by the catalog-built plan.

    /// WHAT MAKES A ROUND END.
    ///
    /// The walk reads by exact key, so on its own it walks WHILE RECORDS EXIST -- and a namespace whose
    /// writer appends concurrently has no last record to reach. Round time would be
    /// `backlog / (walker_rate - writer_rate)`, which diverges the moment a writer keeps up with the
    /// walker; then the fold seal, its cursors and ref-object cleanup stop too.
    ///
    /// Two things end it. The STOP: before the first manifest read, `planRefStops` fixes each life's end
    /// by exact `GET`s, and the walk ends at that key or at a terminal record without another request;
    /// nothing above it is folded this round even if it lands later. The SLICE (`kRefIntakeBudgetMs`):
    /// the slice never cuts pass 1, which gives every namespace one read window, so a round not asked to stop
    /// proves every quiet namespace; pass 2 continues the rest from `round mod n` and starts no read once the slice
    /// is over.
    /// A namespace the slice cuts keeps the cursor it reached and is unproven, which suppresses the
    /// round's destruction but not its fold.
    ///
    /// THE PROOF IS A READ. A quiet namespace costs one exact `GET` of its successor because that read
    /// IS the frontier proof: an unprovable namespace leaves `is_frontier_complete` false forever, which
    /// stops ref-object cleanup, so its listing never drains and it never becomes provable by any other
    /// route either.
    ///
    /// The listed tail bounds no walk; it is CLASSIFIED for the phase row, in three classes:
    ///   * `tail > cursor` -- the round has records to fold;
    ///   * `tail == cursor` -- the listing shows nothing new: a warm walk reads only its successor probe,
    ///     a cold one resolves its cursor first. On a wide pool this is most namespaces, most rounds;
    ///   * `tail < cursor` -- the listing's greatest id is BELOW a cursor we folded through. Cleanup
    ///     deletes logs from the bottom up, so a listed log below the cursor with none at or above it is
    ///     a stale or lying listing, not a shape cleanup produces. The cursor is the truth (the sampled
    ///     store-quality detector is this class's observer).
    struct WalkTarget
    {
        String ns;
        UInt128 life_id{};
        const RefTableListing * listing;
    };

    static const RefTableListing kNoListing;
    std::vector<WalkTarget> walk_targets;
    /// The three buckets classify the hinted, UNHELD namespaces -- the ones whose tail comparison
    /// decided how much they could fold. A held namespace folds up to a bound its HOLD also determines
    /// and is reported by `namespaces_held`, so counting it here would make `namespaces_tail_unchanged` stop meaning
    /// "namespaces with no work this round", which is the number the row exists to publish.
    uint64_t intake_tails_advanced = 0;
    uint64_t intake_tails_unchanged = 0;
    uint64_t intake_tails_below_cursor = 0;
    uint64_t intake_unhinted_held = 0;
    uint64_t intake_unhinted_quiet = 0;
    uint64_t frontier_probe_budget = store->poolConfig().gc_frontier_probe_budget;
    uint64_t intake_unprobed_budget = 0;
    for (const auto & [catalog_ns_str, catalog_incarnation] : live_incarnation)
    {
        const auto listing_it = ref_tables.find(catalog_ns_str);
        const RefTableListing * listing = listing_it != ref_tables.end() ? &listing_it->second : &kNoListing;
        const auto parent_it = parent_ref_lives.find(catalog_incarnation);
        const RefCoverage * parent_cov = parent_it != parent_ref_lives.end() ? &parent_it->second.coverage : nullptr;

        if (listing_it == ref_tables.end() && parent_cov)
        {
            if (parent_cov->hold)
                ++intake_unhinted_held;
            else if (checkpoints.recovery_checkpoints.contains(catalog_ns_str))
                ++intake_unhinted_quiet;
            else if (frontier_probe_budget == 0)
            {
                ++intake_unprobed_budget;
                continue;
            }
            else
            {
                --frontier_probe_budget;
                ++intake_unhinted_quiet;
            }
        }

        walk_targets.push_back({catalog_ns_str, catalog_incarnation, listing});
        if (listing->logs.empty() || (parent_cov && parent_cov->hold))
            continue;

        const RefTxnId tail = listing->logs.back();
        const RefTxnId cursor = parent_cov ? parent_cov->last_folded_ref_id : RefTxnId{};
        if (cursor < tail)
            ++intake_tails_advanced;
        else if (cursor == tail)
            ++intake_tails_unchanged;
        else
            ++intake_tails_below_cursor;
    }

    /// Memo entries of lives that left the catalog cut can never match a durable cursor again.
    {
        std::set<UInt128> live_lives;
        for (const auto & [live_ns, incarnation] : live_incarnation)
            live_lives.insert(incarnation);
        std::erase_if(ref_fold_memo, [&](const auto & entry) { return !live_lives.contains(entry.first); });
    }

    /// ONE NAMESPACE'S WALK, kept across the two passes of the slice.
    struct NamespaceIntake
    {
        NamespaceIntake(const WalkTarget & target_, NamespaceLifeId life_) : target(&target_), life(std::move(life_)) {}

        const WalkTarget * target;
        NamespaceLifeId life;
        RefTxnId cursor;
        std::optional<RefHold> carried_hold;
        std::optional<RefCkpt> checkpoint;
        std::optional<RecoveryGrounding> grounding;
        /// The cursor is nonzero and the memo does not name it: planning resolves its successor first.
        bool resolve_start = false;
        /// The next key on the chain. Unset once the walk ended: at an absent key, at a terminal record, or
        /// at a hold. Still set at the end of the round means the slice cut it.
        std::optional<RefTxnId> expected;
        /// The tombstone the walk last crossed, while `expected` is its successor.
        std::optional<RefEpochTransition> open_transition;
        /// The key the walk read absent, when that is how it ended.
        std::optional<RefTxnId> ended_absent_at;
        /// The hold THIS round detected, at the position it stopped. It IS the clamp signal: there is
        /// no separate boolean that could disagree with it about whether the namespace stopped.
        std::optional<RefHold> fired;
        RefTxnId resolved_through;   /// advances per fully-folded log; a clamp keeps it below the log
        bool table_changed = false;
        /// THE FRONTIER PROOF: the walk read an absent key with no witness above it, or a terminal record.
        bool frontier_proven = false;
        /// Which exit left this namespace unproven, for the round's deficit tally. It starts at
        /// `Unattributed` so that an exit which forgets to name itself is reported as such.
        FoldResult::FrontierUnproven unproven_reason = FoldResult::FrontierUnproven::Unattributed;
        /// Cursor-count probe's per-epoch contiguous run: opened at the first position folded in an epoch, closed
        /// when the walk leaves that epoch or stops.
        std::optional<RefTxnId> segment_first;
        std::vector<std::pair<RefTxnId, RefTxnId>> segments;
        /// Read-ahead hinted in `expected`'s epoch and not yet taken, in key order.
        std::deque<std::pair<RefTxnId, String>> lookahead;
        /// Manifests hinted for records after the current one and not yet taken.
        std::unordered_set<String> manifest_ahead;
        /// The last sequence of `expected`'s epoch the manifest read-ahead examined; 0 when none.
        uint64_t scan_done = 0;
        /// A record ahead that names no successor in its epoch or does not decode: nothing at or past it is hinted.
        std::optional<RefTxnId> scan_stop_at;
        /// Empty until planning ran: the walk then reads nothing.
        RefStopPlan plan;
    };

    /// The witness role: the smallest id above the absent `id` that SOMETHING says exists. An absent
    /// key means "frontier" without a witness and "impossible shape" with one, so the witness set
    /// decides whether the walk stops quietly or holds. Sources, none of them authoritative alone:
    ///   * the hint, which may omit durable records;
    ///   * `_ckpt.checkpoint_snapshot_id`: the snapshot's own log is on the chain and cleanup keeps it;
    ///   * `committed_through` of a generation 1 or 2 `_ckpt`, which counts AT `id` too: that body says
    ///     the log at its frontier is durable;
    ///   * the CARRIED HOLD's offending position, durable proof that a previous round reached that
    ///     position -- except `CheckpointUndecodable`, minted before the walk reads anything at a label
    ///     the strict comparison below never lets witness against a position this walk goes on to read.
    /// The SMALLEST wins, because the nearest witness is the one that decides the hold's reason.
    const auto witnessAbove = [&](const NamespaceIntake & s, const RefTxnId & id) -> std::optional<RefTxnId>
    {
        std::optional<RefTxnId> nearest;
        const auto consider = [&](const RefTxnId & w)
        {
            if (id < w && (!nearest || w < *nearest))
                nearest = w;
        };
        if (s.grounding && s.grounding->committed_through && *s.grounding->committed_through == id)
            nearest = id;
        const std::vector<RefTxnId> & listed = s.target->listing->logs;
        const auto it = std::upper_bound(listed.begin(), listed.end(), id);
        if (it != listed.end())
            consider(*it);
        if (const auto ck = checkpoint_witness.find(s.target->ns); ck != checkpoint_witness.end())
            consider(ck->second);
        if (s.grounding && s.grounding->committed_through)
            consider(*s.grounding->committed_through);
        if (s.carried_hold)
            consider(s.carried_hold->offending_position);
        return nearest;
    };

    /// The label of a hold above the cursor. Never read back, so it saturates at the maximum sequence
    /// rather than wrapping.
    const auto label_after = [](const RefTxnId & cursor)
    {
        if (cursor.ref_sequence == std::numeric_limits<uint64_t>::max())
            return cursor;
        return RefTxnId{cursor.writer_epoch, cursor.ref_sequence + 1};
    };

    /// The classification and identity of a hold row at `position`. A carried `ManifestBodyMissing` hold does not
    /// say whether the missing manifest belongs to an unfinished part or to a committed one, so it has a code of
    /// its own; the row of the round that found it has the exact one.
    const auto describeHold = [&](CasEvent & ev, const NamespaceIntake & s, HoldReason reason, const RefTxnId & position)
    {
        const auto failed = [&](CasReasonCode code)
        {
            classifyEvent(ev, CasLogEventType::NamespaceFoldHold, CasEventStatus::Failed, code);
            ev.error_code = ErrorCodes::CORRUPTED_DATA;
        };
        switch (reason)
        {
            case HoldReason::GapBelowWitness:
                classifyEvent(ev, CasLogEventType::NamespaceFoldHold, CasEventStatus::Deferred, CasReasonCode::RefLogGap);
                break;
            case HoldReason::UnconsumedSealCrossing:
                classifyEvent(ev, CasLogEventType::NamespaceFoldHold, CasEventStatus::Deferred, CasReasonCode::RefLogSealUnconsumed);
                break;
            case HoldReason::ManifestBodyMissing:
                classifyEvent(ev, CasLogEventType::NamespaceFoldHold, CasEventStatus::Deferred, CasReasonCode::HeldManifestMissing);
                break;
            case HoldReason::CheckpointUndecodable:
                failed(CasReasonCode::CheckpointInvalid);
                break;
            case HoldReason::BodyUndecodable:
                failed(CasReasonCode::RefLogInvalid);
                break;
            case HoldReason::WitnessDisappeared:
                failed(CasReasonCode::RefLogWitnessLost);
                break;
        }
        event_round.stamp(ev);
        ev.namespace_ = s.target->ns;
        ev.namespace_life_id = renderIncarnation(s.life.incarnation);
        ev.ref_log_id = renderRefTxnId(position);
    };

    /// Record the position an impossible shape was detected at, hold the namespace, and stop walking
    /// it. The reason is a BOUNDED enum because it is persisted in the seal: an operator reading a
    /// held row learns what stopped the namespace and exactly where, without correlating logs. The hold
    /// logs one line; `detail` is the cause the caller observed.
    const auto hold = [&](NamespaceIntake & s, const RefTxnId & at, HoldReason reason, const char * message,
                          std::string_view detail = {})
    {
        const String & ns_str = s.target->ns;
        const RootNamespace & ns = s.life.ns;
        const String life_id = renderIncarnation(s.life.incarnation);
        report.recordAnomaly(ns, 0, ManifestId{ns, {}}, message);
        EventEmitter{*store}.emit([&](CasEvent & ev)
        {
            describeHold(ev, s, reason, at);
            ev.attempts = holdAttempts(s.carried_hold, at);
            ev.error = fmt::format("{}{}{}; {}", message, detail.empty() ? "" : ": ", detail, resolvedThroughText(s.resolved_through));
        });
        LOG_ERROR(logger,
            "CAS GC ref intake: namespace {} (life {}) HELD at {} -- {}{}{}. The cursor stays at {} and this "
            "namespace folds nothing further this round.",
            ns_str, life_id, renderRefTxnId(at), message, detail.empty() ? "" : ": ", detail,
            s.resolved_through == RefTxnId{} ? "none" : renderRefTxnId(s.resolved_through));
        s.fired = RefHold{.reason = reason, .offending_position = at,
                          .retry_count = 0, .next_retry_round = 0};   /// retry fields filled in at the seal below
        s.expected.reset();
    };

    const auto closeSegment = [](NamespaceIntake & s)
    {
        if (s.segment_first)
            s.segments.emplace_back(*s.segment_first, s.resolved_through);
        s.segment_first.reset();
    };

    /// Waits for the reads already sent, so a stop request returns only after they are answered.
    const auto dropLookahead = [&](NamespaceIntake & s)
    {
        for (const auto & [id, key] : s.lookahead)
            reads.discardRead(key);
        s.lookahead.clear();
        for (const String & key : s.manifest_ahead)
            reads.discardRead(key);
        s.manifest_ahead.clear();
        s.scan_done = 0;
        s.scan_stop_at.reset();
    };

    /// Bodies planning read, which the walk takes instead of reading them again.
    RetainedRefBodies retained_ref_bodies(ref_plan_retained_bytes);

    /// READ-AHEAD of the ids in `expected`'s epoch above `expected` and at or below the greatest sequence planning
    /// read present there, skipping bodies planning kept. The stop lies above that sequence, so nothing at or past
    /// it is fetched; a seal below it can waste at most the window, dropped at the crossing. `budget` is how many more records the
    /// walk may take: neither the count of hints nor their distance from `expected` exceeds it, so a walk that
    /// pauses leaves no fetched result it would fetch again.
    const auto topUpLookahead = [&](NamespaceIntake & s, size_t budget)
    {
        const size_t limit = std::min<size_t>(reads.window(), budget);
        if (limit == 0)
            return;
        const RefTxnId at = *s.expected;
        const auto present = s.plan.last_present.find(at.writer_epoch);
        if (present == s.plan.last_present.end())
            return;
        const uint64_t bound = std::min(present->second, saturatingAdd(at.ref_sequence, budget));
        uint64_t sequence = (s.lookahead.empty() ? at : s.lookahead.back().first).ref_sequence;
        while (sequence < bound && s.lookahead.size() < limit)
        {
            ++sequence;
            const RefTxnId id{at.writer_epoch, sequence};
            String key = layout.refLogKey(s.life, id);
            if (retained_ref_bodies.contains(key))
                continue;
            reads.hintRead(key, ReadFamily::RefLog);
            s.lookahead.emplace_back(id, std::move(key));
        }
    };

    /// READ-AHEAD of the manifests of later records in `current`'s epoch whose bodies are already here (kept by planning,
    /// or read ahead and answered present), so single-edge logs do not wait for their manifests one at a time. The walk
    /// still takes each read at its own record's turn. It looks at most `min(window, turns)` records ahead and not past
    /// the last one planning read present, and stops at a body not here yet, at a record that ends the epoch and at one
    /// that does not decode. A manifest already hinted ahead or named by the current log waits for the hint of its own
    /// turn, so every edge gets its own read.
    const auto hintManifestsAhead = [&](NamespaceIntake & s, const RefTxnId & current,
                                        const std::vector<String> & current_keys, size_t turns)
    {
        const size_t window = reads.window();
        const auto present = s.plan.last_present.find(current.writer_epoch);
        if (window == 0 || present == s.plan.last_present.end())
            return;
        const uint64_t last = std::min(present->second, saturatingAdd(current.ref_sequence, std::min(window, turns)));
        uint64_t sequence = std::max(s.scan_done, current.ref_sequence);
        while (sequence < last && s.manifest_ahead.size() < window)
        {
            const RefTxnId id{current.writer_epoch, sequence + 1};
            if (id == s.scan_stop_at)
                break;
            const String key = layout.refLogKey(s.life, id);
            const Object * body = retained_ref_bodies.find(key);
            if (!body)
                body = reads.peekRead(key);
            if (!body)
                break;
            std::vector<RefManifestEdge> edges;
            std::optional<RefTxnId> successor;
            try
            {
                const RefLogTxn txn = decodeRefLogTxn(openObject(FormatId::RefLog, body->bytes), s.target->ns, id);
                edges = manifestEdgesOfTxn(txn);
                successor = refChainSuccessor(txn);
            }
            catch (Exception & e)
            {
                if (!isMalformedStoredRecordError(e))
                    throw;
                s.scan_stop_at = id;
                break;
            }
            if (!successor || successor->writer_epoch != id.writer_epoch)
            {
                s.scan_stop_at = id;
                break;
            }
            for (const RefManifestEdge & edge : edges)
            {
                String manifest_key = layout.manifestKey(edge.manifest_id);
                if (s.manifest_ahead.contains(manifest_key)
                    || std::find(current_keys.begin(), current_keys.end(), manifest_key) != current_keys.end())
                    continue;
                if (s.manifest_ahead.size() == window)
                    break;
                reads.hintRead(manifest_key, ReadFamily::Manifest);
                s.manifest_ahead.insert(std::move(manifest_key));
            }
            ++sequence;
        }
        s.scan_done = sequence;
    };

    /// SETUP, without I/O: the authority each walk starts from, and where it starts when that is known
    /// without a read.
    std::vector<NamespaceIntake> intakes;
    intakes.reserve(walk_targets.size());
    for (const WalkTarget & target : walk_targets)
    {
        if (ref_folding_aborted)
            break;
        const String & ns_str = target.ns;
        const RefTableListing & listing = *target.listing;
        const RootNamespace ns{ns_str};
        /// Every walk target came out of this round's own catalog read, so its incarnation is the REAL
        /// one and the life below is minted from a catalog entry rather than guessed from a key.
        NamespaceIntake & s = intakes.emplace_back(target, NamespaceLifeId::fromCatalogEntry(ns, target.life_id));

        /// Parent cursor = the durable last_folded_ref_id this table folded to (absent => {0,0}).
        ///
        /// Id ordering does NOT subsume remove+recreate: a namespace removed and recreated restarts its
        /// ids at or below a cursor sealed for the PREVIOUS life, so its edges would never fold and the
        /// recreated refs' manifests would look unreferenced. That is closed STRUCTURALLY, not by
        /// comparing ids: this map and the walk targets are both keyed by CATALOG INCARNATION, so a
        /// rebirth is a different key and inherits no cursor, and a life the catalog no longer names
        /// contributes no walk target and therefore re-carries no cursor into the new seal. Do not "fix"
        /// it by comparing ids.
        const auto cursor_it = parent_ref_lives.find(target.life_id);
        s.cursor = cursor_it != parent_ref_lives.end() ? cursor_it->second.coverage.last_folded_ref_id : RefTxnId{};
        s.resolved_through = s.cursor;

        /// Baseline guard: a table with NO sealed cursor whose logs at/below its
        /// newest snapshot have all been cleaned means a prior fold advanced+cleaned them and then gc/state
        /// was lost -- folding from {0,0} would miss those edges and mass-condemn their blobs. Fail closed;
        /// recover with the explicit rebuild. A fresh table (writer already snapshotted, logs still present)
        /// passes because its logs at or below the snapshot survive.
        if (cursor_it == parent_ref_lives.end() && !listing.snapshots.empty()
            && !checkpoints.recovery_checkpoints.contains(ns_str))
        {
            const RefTxnId newest_snapshot = listing.snapshots.back();
            const bool logs_below_snapshot_gone = listing.logs.empty() || newest_snapshot < listing.logs.front();
            if (logs_below_snapshot_gone)
                throw Exception(ErrorCodes::CORRUPTED_DATA,
                    "CAS GC baseline guard: table {} has snapshot {} but no surviving log at or below it and "
                    "no sealed fold cursor -- gc/state was lost after cleaning covered logs. {}",
                    ns_str, renderRefTxnId(newest_snapshot), kCorruptBookkeeping);
        }

        /// The hold the PARENT seal left on this namespace, if any. It is three things at once: the
        /// position this round must retry, a durable witness (see `witnessAbove`), and the hold that
        /// rides forward unless this round resolves that position.
        s.carried_hold = cursor_it != parent_ref_lives.end() ? cursor_it->second.coverage.hold : std::nullopt;

        /// Use the same frozen catalog row + decoded checkpoint authority as read-only recovery. The
        /// ref LIST is only a hint; it may neither choose this life's genesis nor end its chain.
        const auto catalog_entry_it = std::lower_bound(
            catalog_snapshot.catalog.entries.begin(), catalog_snapshot.catalog.entries.end(), ns,
            [](const CatalogEntry & entry, const RootNamespace & needle) { return entry.ns < needle; });
        chassert(catalog_entry_it != catalog_snapshot.catalog.entries.end());
        chassert(catalog_entry_it->ns == ns);
        chassert(catalog_entry_it->incarnation == target.life_id);
        if (const auto checkpoint_it = checkpoints.recovery_checkpoints.find(ns_str);
            checkpoint_it != checkpoints.recovery_checkpoints.end())
            s.checkpoint = checkpoint_it->second.ckpt;

        String checkpoint_failure;
        if (const auto bad_checkpoint = checkpoints.undecodable.find(ns_str);
            bad_checkpoint != checkpoints.undecodable.end())
        {
            checkpoint_failure = bad_checkpoint->second;
        }
        else
        {
            try
            {
                s.grounding = chooseRecoveryGrounding(std::optional<CatalogEntry>{*catalog_entry_it}, s.checkpoint);
            }
            catch (const Exception & e)
            {
                checkpoint_failure = e.message();
            }
        }

        /// An unavailable or invalid `_ckpt` quarantines its own namespace and nothing else. The object
        /// belongs to exactly one namespace and both of its consumers are keyed by that namespace --
        /// `witnessAbove` below, and `cleanupRefObjects`' delete boundaries via `result.checkpoints` --
        /// so the damage is confinable, and confining it is the difference between one namespace waiting
        /// for a repair and the whole pool's cursors, seals and cleanup stopping on one 4 KiB object.
        ///
        /// FOLD NOTHING FOR IT, rather than fold and merely refuse the frontier proof. The cursor
        /// advance is the one irreversible thing the walk does (nothing ever re-reads below it), and
        /// this namespace has just proved that a piece of its own durable state cannot be read.
        ///
        /// The hold sits at `cursor + 1`, a durable label that is never read. A never-folded namespace
        /// has no cursor to label; the anomaly alone carries it. The other consumer,
        /// `cleanupRefObjects`, does not run this round: the hold or anomaly recorded here sets
        /// `suppress_destructive`.
        if (!s.grounding)
        {
            if (s.cursor != RefTxnId{})
                hold(s, label_after(s.cursor), HoldReason::CheckpointUndecodable,
                     "ref intake: the namespace's `_ckpt` is unavailable or invalid -- its durable "
                     "checkpoint authority cannot be read, so nothing above the cursor is accountable",
                     checkpoint_failure);
            else
            {
                LOG_WARNING(logger,
                    "CAS GC ref intake: namespace {} has no usable checkpoint -- {}. This namespace "
                    "folds nothing and reclaims nothing until that object is repaired; every other "
                    "namespace folds normally.",
                    ns_str, checkpoint_failure);
                report.recordAnomaly(ns, 0, ManifestId{ns, {}},
                    "ref intake: the catalog life has no usable `_ckpt` (no authoritative walk position)");
            }
            s.unproven_reason = FoldResult::FrontierUnproven::CheckpointUnusable;
            continue;
        }

        /// The first key: `{life_epoch,1}` on the first fold, the remembered successor of an unchanged
        /// cursor, or else what `resolveRefCursorSuccessor` proves when planning starts on this life.
        if (s.cursor == RefTxnId{})
            s.expected = RefTxnId{*s.checkpoint->life_epoch, 1};
        else if (const auto memo_it = ref_fold_memo.find(target.life_id);
                 memo_it != ref_fold_memo.end() && memo_it->second.cursor == s.cursor)
        {
            s.expected = memo_it->second.successor_key;
            s.open_transition = memo_it->second.open_transition;
        }
        else
            s.resolve_start = true;
    }

    /// FIRST WALK POSITIONS, hinted in planning order a window deep: only the ones setup already knows. A cold
    /// cursor's `cursor + 1` is never hinted, because after a tombstone that key may be one cleanup
    /// emptied and a late create refilled.
    std::vector<String> first_walk_keys;
    first_walk_keys.reserve(intakes.size());
    for (const NamespaceIntake & s : intakes)
        if (s.expected)
            first_walk_keys.push_back(layout.refLogKey(s.life, *s.expected));
    size_t next_first_walk_hint = 0;
    const auto topUpFirstWalkHints = [&]
    {
        while (next_first_walk_hint < first_walk_keys.size() && reads.pending() < reads.window())
            reads.hintRead(first_walk_keys[next_first_walk_hint++], ReadFamily::RefLog);
    };

    /// Planning resolves where a cold cursor resumes. A cursor below the snapshot id is never read: cleanup
    /// may have emptied its key and a late create refilled it.
    const auto resolveStart = [&](NamespaceIntake & s)
    {
        s.resolve_start = false;
        const UInt64 resolve_start_ns = intake_clock_ns();
        const RefCursorResume resume = resolveRefCursorSuccessor(
            op, layout, s.life, s.cursor, s.checkpoint->checkpoint_snapshot_id);
        ++intake_cursor_resolves;
        intake_cursor_resolve_ns += intake_clock_ns() - resolve_start_ns;
        intake_absent_probes += resume.absent_probes;
        switch (resume.kind)
        {
            case RefCursorResumeKind::Key:
                s.expected = resume.next_key;
                s.open_transition = resume.open_transition;
                return;
            case RefCursorResumeKind::Terminal:
                /// The cursor's own record, read at or above the snapshot id where cleanup never deletes.
                s.frontier_proven = true;
                return;
            case RefCursorResumeKind::Hold:
                hold(s, label_after(s.cursor), HoldReason::UnconsumedSealCrossing,
                     "ref intake: the successor of the sealed cursor cannot be proved from the chain", resume.detail);
                return;
        }
    };

    /// What planning did this round.
    struct RefPlanningCounters
    {
        uint64_t lives = 0;
        uint64_t hot = 0;
        uint64_t empty_hint = 0;
        uint64_t crossings = 0;
        uint64_t crossing_limit = 0;
        uint64_t misses = 0;
        uint64_t retained_bytes = 0;
    };
    RefPlanningCounters planning;

    /// The walk reached the key planning read absent: the life's frontier, unless something witnesses a record
    /// at or above it.
    const auto endAtStop = [&](NamespaceIntake & s)
    {
        const RefTxnId absent = *s.expected;
        s.expected.reset();
        const auto witness = witnessAbove(s, absent);
        if (!witness)
        {
            s.frontier_proven = true;
            s.ended_absent_at = absent;
        }
        else if (*witness == absent)
            hold(s, absent, HoldReason::GapBelowWitness,
                 "ref intake: a checkpoint-committed ref log is absent -- its authoritative "
                 "frontier cannot be complete");
        else if (witness->writer_epoch == absent.writer_epoch)
            hold(s, absent, HoldReason::GapBelowWitness,
                 "ref intake: expected next id absent below a same-epoch witness -- "
                 "contiguity says this cannot happen, so a durable record is missing");
        else
            hold(s, absent, HoldReason::UnconsumedSealCrossing,
                 "ref intake: a later epoch's records are witnessed but the chain ends below them -- "
                 "no record links to that epoch");
    };

    /// Pass 2 only, so a long walk is visible to an operator. It paces itself and never changes a decision.
    std::optional<uint64_t> progress_logged_ms;
    const auto logProgress = [&](const NamespaceIntake & s, uint64_t now_ms)
    {
        if (!progress_logged_ms)
        {
            progress_logged_ms = now_ms;
            return;
        }
        if (now_ms - *progress_logged_ms < kRefIntakeProgressIntervalMs)
            return;
        progress_logged_ms = now_ms;
        const size_t finished = std::count_if(intakes.begin(), intakes.end(), [](const NamespaceIntake & i) { return !i.expected; });
        LOG_INFO(logger,
            "CAS GC ref intake progress: round={} namespace={} applied={} stop={} logs_applied={} lives_finished={} lives={}",
            current_round, s.target->ns, s.resolved_through == RefTxnId{} ? "none" : renderRefTxnId(s.resolved_through),
            s.plan.stop ? renderRefTxnId(*s.plan.stop) : "none", logs_applied, finished, intakes.size());
    };

    /// Only the first life the walk ends past its plan is named in the log: one cause can end every life the same way.
    bool discovery_incomplete_logged = false;

    /// Once true, stays true for the rest of the intake: no further planning or walk step starts.
    bool stop_seen = false;
    const auto stopRequested = [&]
    {
        if (!stop_seen && stop_signal && stop_signal())
        {
            stop_seen = true;
            LOG_INFO(logger, "CAS GC ref intake: round {} was asked to stop; it deletes nothing, and every namespace it "
                     "has not finished stays unproven and keeps the cursor it reached", current_round);
        }
        return stop_seen;
    };

    /// Walk `s` in successor order to the stop its plan fixed: at most `take_limit` records when it is set,
    /// and with `sliced` no read once the slice is over. Ending at the stop reads nothing. A stop request ends
    /// the walk where it is, in either pass, as the end of the slice does.
    const auto walkNamespace = [&](NamespaceIntake & s, std::optional<size_t> take_limit, bool sliced)
    {
        const String & ns_str = s.target->ns;
        const RootNamespace & ns = s.life.ns;
        const NamespaceLifeId & life = s.life;
        std::optional<RefHold> & fired = s.fired;
        RefTxnId & resolved_through = s.resolved_through;
        size_t takes = 0;
        while (s.expected && (!take_limit || takes < *take_limit))
        {
            if (stopRequested())
                break;
            if (s.plan.isStop(*s.expected))
            {
                endAtStop(s);
                break;
            }
            /// Nothing this attempt observed bounds a key past the plan, so reading on would chase writers.
            if (!s.plan.covers(*s.expected))
            {
                if (!discovery_incomplete_logged)
                {
                    discovery_incomplete_logged = true;
                    LOG_INFO(logger,
                        "CAS GC ref intake: namespace {} (life {}) reached {}, past what planning observed; it stays "
                        "unproven this round and keeps the cursor {}",
                        ns_str, renderIncarnation(s.life.incarnation), renderRefTxnId(*s.expected),
                        resolved_through == RefTxnId{} ? "none" : renderRefTxnId(resolved_through));
                }
                s.expected.reset();
                s.unproven_reason = FoldResult::FrontierUnproven::DiscoveryIncomplete;
                break;
            }
            if (sliced)
            {
                const uint64_t now_ms = mono_ms_fn();
                if (now_ms >= intake_deadline_ms)
                    break;
                logProgress(s, now_ms);
            }

            /// Take + decode the expected record. An invalid body is a per-namespace hold: the key belongs
            /// to exactly one namespace, so it can never be grounds for discarding another namespace's fold.
            topUpLookahead(s, take_limit ? *take_limit - takes - 1 : std::numeric_limits<size_t>::max());
            const String expected_key = layout.refLogKey(life, *s.expected);
            std::optional<Object> got = retained_ref_bodies.take(expected_key);
            if (!got)
            {
                got = reads.takeRead(expected_key, ReadFamily::RefLog);
            }
            ++takes;
            if (!s.lookahead.empty() && s.lookahead.front().first == *s.expected)
                s.lookahead.pop_front();
            if (!got)
            {
                /// Planning read this key or a later one of its epoch present, so a record durable then is gone:
                /// lost history, never the end of the chain.
                ++intake_absent_probes;
                const RefTxnId absent = *s.expected;
                hold(s, absent, HoldReason::GapBelowWitness,
                     "ref intake: probed present, read absent -- a ref log planning saw at or above this "
                     "position is gone, so a durable record is missing");
                break;
            }
            const RefTxnId log_id = *s.expected;

            /// Apply-ledger probe: open this transaction's ledger entry. A clamped log is opened but never
            /// committed, so it is correctly not reported unapplied.
            const uint32_t txn_ordinal = ledger.open(ns, log_id);

            RefLogTxn txn;
            std::vector<RefManifestEdge> edges;
            std::optional<RefTxnId> successor;
            std::optional<RefEpochTransition> transition;
            /// An undecodable body, a broken chain link and an unrecognized owner_transition shape
            /// (`manifestEdgesOfTxn` -> `classifyOwnerTransitionShape`) all mean this log cannot be
            /// folded, so all get the same per-namespace hold. Do NOT widen this over
            /// `foldManifestEdges`: only intake shares this discipline.
            const char * invalid_reason = nullptr;
            String invalid_detail;
            /// Called only from inside a catch: a bare `throw;` rethrows the exception being handled.
            auto hold_or_rethrow = [&](Exception & e, const char * reason)
            {
                if (!isMalformedStoredRecordError(e))
                {
                    e.addMessage("while the GC walk folds the ref log `{}` of namespace `{}`", expected_key, ns_str);
                    throw;
                }
                invalid_reason = reason;
                invalid_detail = e.message();
            };
            try
            {
                walk_record_decode_probe.run();
                txn = decodeRefLogTxn(openObject(FormatId::RefLog, got->bytes), ns_str, log_id);
            }
            catch (Exception & e)
            {
                hold_or_rethrow(e, "ref log body invalid: namespace held below it");
            }
            if (!invalid_reason)
            {
                try
                {
                    validateRefChainLink(s.open_transition, txn);
                }
                catch (Exception & e)
                {
                    hold_or_rethrow(e, "ref intake: chain link invalid -- namespace held below it");
                }
            }
            if (!invalid_reason)
            {
                try
                {
                    edges = manifestEdgesOfTxn(txn);
                    successor = refChainSuccessor(txn);
                    transition = refEpochTransitionOf(txn);
                }
                catch (Exception & e)
                {
                    hold_or_rethrow(e, "ref log body invalid: namespace held below it");
                }
            }
            if (invalid_reason)
            {
                hold(s, log_id, HoldReason::BodyUndecodable, invalid_reason,
                     fmt::format("log {}: {}", expected_key, invalid_detail));
                break;
            }

            /// Fold every explicit manifest edge of the log. A transaction applies
            /// ATOMICALLY ("either the complete transaction applies or none of it applies"): stage this
            /// log's blob deltas and owner-removed manifest cleanup in PER-LOG buffers and merge them into
            /// the round buffers only once the WHOLE log folds. A mid-log clamp DISCARDS the staged buffers
            /// so the cursor stays coherent -- merging a partially folded log's `-1` cleanup would let the
            /// post-CAS body delete remove a body whose edge is still unfolded behind the clamp, and the
            /// re-fold would then clamp on that missing body forever. A missing manifest body is a per-table
            /// CLAMP (barrier), never a round abort: keep the cursor below THIS log and re-read it next
            /// round. A removed precommit whose body is absent folds nothing: its `+1` was skipped for the same
            /// absent body, or the body was lost after that `+1` folded, and then the `+1`'s blob edges are
            /// retained (a leak, never a deletion).
            ///
            /// The decode above named every manifest key this log folds, so they are hinted together
            /// here and taken one at a time in edge order below.
            /// A clamp mid-log leaves the rest of this log's bodies fetched and untaken, which is the
            /// bounded waste the read-ahead counts.
            std::vector<String> edge_keys;
            edge_keys.reserve(edges.size());
            for (const RefManifestEdge & edge : edges)
            {
                edge_keys.push_back(layout.manifestKey(edge.manifest_id));
                reads.hintRead(edge_keys.back(), ReadFamily::Manifest);
            }
            if (successor && successor->writer_epoch == log_id.writer_epoch)
                hintManifestsAhead(s, log_id, edge_keys,
                                   take_limit ? *take_limit - takes : std::numeric_limits<size_t>::max());

            std::vector<BlobDelta> log_deltas;
            std::map<ManifestId, Etag> log_mf_cleanup;
            std::vector<CasEvent> log_manifest_events;
            ManifestSumsDelta log_manifest_sums;
            for (size_t edge_index = 0; edge_index < edges.size(); ++edge_index)
            {
                const RefManifestEdge & edge = edges[edge_index];
                s.manifest_ahead.erase(edge_keys[edge_index]);
                if (const auto figures = foldManifestEdges(reads, edge.manifest_id, edge.change, log_deltas, log_mf_cleanup,
                                                           txn_ordinal, &log_manifest_events))
                {
                    log_manifest_sums.add(edge.change, *figures);
                    continue;
                }

                if (edge.change < 0 && edge.owner_kind == RefOwnerKind::Precommit)
                    continue;   /// removed precommit with an absent body: nothing to mirror, no clamp (see above)

                /// A `+1` precommit whose body is absent holds the fold barrier. No writer appends a precommit
                /// before its manifest's PUT returns, so the body was lost after it was written: by the store,
                /// or, on pools written by early pre-release builds, by writer cleanup under an ambiguous precommit
                /// append. The barrier keeps the blobs of the lost body from being taken as free. A precommit
                /// whose build is no longer in flight by the durable watermark floor (promoted, abandoned, or
                /// its epoch superseded) -- the SAME fact the orphan sweep uses to reclaim the body -- is
                /// skipped instead (advance the log), or this table would clamp every round with no terminal
                /// resolution. After a promote, the committed ref then names the lost body, and its removal
                /// fold reports it. Fail-closed: no durable watermark keeps the barrier.
                if (edge.change > 0 && edge.owner_kind == RefOwnerKind::Precommit
                    && buildPrefixEligibleUnderFloor(*store, ns,
                           BuildPrefix{.writer_epoch = edge.manifest_id.ref.writer_epoch,
                                       .build_sequence = edge.manifest_id.ref.build_sequence}))
                {
                    EventEmitter{*store}.emit([&](CasEvent & ev)
                    {
                        classifyEvent(ev, CasLogEventType::PrecommitSkip, CasEventStatus::Skipped, CasReasonCode::WriterDead);
                        event_round.stamp(ev);
                        ev.namespace_ = ns_str;
                        ev.namespace_life_id = renderIncarnation(s.life.incarnation);
                        ev.manifest_id = manifestRefDebugString(edge.manifest_id.ref);
                        ev.ref_log_id = renderRefTxnId(log_id);
                    });
                    continue;
                }

                const char * reason = edge.change > 0
                    ? (edge.owner_kind == RefOwnerKind::Precommit
                           ? "fold barrier: live precommit names a missing manifest body (lost after it was written; "
                             "held until the build leaves the watermark floor)"
                           : "committed/promoted ref names a missing manifest body")
                    : "owner-removal: edge-bearing committed body missing at removal-fold";
                report.recordAnomaly(ns, 0, edge.manifest_id, reason);
                /// The second pass walks a namespace held here again and reaches the same edge; the hold has one row.
                const bool held_here_already = fired && fired->offending_position == log_id;
                if (!held_here_already)
                {
                    EventEmitter{*store}.emit([&](CasEvent & ev)
                    {
                        if (edge.change < 0)
                        {
                            classifyEvent(ev, CasLogEventType::NamespaceFoldHold, CasEventStatus::Failed,
                                CasReasonCode::ReleasedManifestMissing);
                            ev.error_code = ErrorCodes::CORRUPTED_DATA;
                        }
                        else if (edge.owner_kind == RefOwnerKind::Precommit)
                            classifyEvent(ev, CasLogEventType::NamespaceFoldHold, CasEventStatus::Deferred,
                                CasReasonCode::PrecommitManifestPending);
                        else
                        {
                            classifyEvent(ev, CasLogEventType::NamespaceFoldHold, CasEventStatus::Failed, CasReasonCode::ManifestMissing);
                            ev.error_code = ErrorCodes::CORRUPTED_DATA;
                        }
                        event_round.stamp(ev);
                        ev.namespace_ = ns_str;
                        ev.namespace_life_id = renderIncarnation(s.life.incarnation);
                        ev.manifest_id = manifestRefDebugString(edge.manifest_id.ref);
                        ev.ref_log_id = renderRefTxnId(log_id);
                        ev.attempts = holdAttempts(s.carried_hold, log_id);
                        ev.error = fmt::format("{}; {}", reason, resolvedThroughText(resolved_through));
                    });
                }
                /// The barrier is a HOLD like any other -- same durable shape, same clearing rule (fold
                /// through `log_id`), and the same suppression consequence. Its cause is a manifest body
                /// lost after it was written; naming it durably lets an operator see how
                /// long the namespace has been held. The anomaly and event were already
                /// emitted above with the manifest identity, which `hold` cannot carry, so this site
                /// sets the hold directly instead of calling it.
                fired = RefHold{.reason = HoldReason::ManifestBodyMissing, .offending_position = log_id,
                                .retry_count = 0, .next_retry_round = 0};
                break;   /// stop folding this log's edges; the cursor stays at resolved_through (< log_id)
            }

            if (fired)
                break;   /// discard the staged log_deltas / log_mf_cleanup / log_manifest_events (never merged) and stop this table

            /// The whole log folded: merge its staged transaction into the round buffers.
            if (!log_deltas.empty())
                ledger.markProduced(txn_ordinal);
            ledger.markCommitted(txn_ordinal);
            for (BlobDelta & d : log_deltas)
                deltas.push_back(std::move(d));
            for (const auto & [mid, tok] : log_mf_cleanup)
                result.mf_cleanup.emplace(mid, tok);
            if (manifest_sums
                && !tryStatisticsStep("the manifest sums", [&]
                {
                    runStatisticsStepHookForTest(StatisticsStepForTest::SealSums);
                    manifest_sums->merge(log_manifest_sums);
                }))
                manifest_sums.reset();
            for (CasEvent & ev : log_manifest_events)
            {
                try
                {
                    event_round.stamp(ev);
                    ev.namespace_life_id = renderIncarnation(s.life.incarnation);
                    ev.ref_log_id = renderRefTxnId(log_id);
                    store->emitEvent(std::move(ev));
                }
                catch (...)
                {
                    logDroppedEvent();
                }
            }

            /// A fully-folded `remove_namespace` transaction hands its `{ns, remove_txn_id}` to the
            /// life row's cleanup evidence; its owner-removal edges were folded above.
            if (const auto removal = removalTxnId(txn))
                new_removals.emplace_back(ns, *removal);
            if (!s.segment_first)
                s.segment_first = log_id;   /// this epoch's contiguous run opens at the first applied id
            resolved_through = log_id;      /// this log fully folded
            ++logs_applied;                 /// cursor-count probe: the SINGLE cursor-advance site
            s.table_changed = true;
            s.open_transition = transition;

            /// A terminal record ends the stream; no key after it is read. Its key lies above the cursor,
            /// where cleanup never deleted, so its only occupant is the chain's record.
            if (!successor)
            {
                s.frontier_proven = true;
                s.expected.reset();
                break;
            }
            if (successor->writer_epoch != log_id.writer_epoch)
            {
                ++intake_epoch_crossings;
                closeSegment(s);
                dropLookahead(s);
            }
            s.expected = *successor;
        }
        reads.closeApply();
        dropLookahead(s);
    };

    /// Each namespace's seal row, counters and memo, once its walk is over for this round.
    const auto finishNamespace = [&](NamespaceIntake & s)
    {
        const WalkTarget & target = *s.target;
        const String & ns_str = target.ns;
        const RootNamespace & ns = s.life.ns;
        const std::optional<RefHold> & fired = s.fired;
        const std::optional<RefHold> & carried_hold = s.carried_hold;
        const RefTxnId & resolved_through = s.resolved_through;
        bool & frontier_proven = s.frontier_proven;
        FoldResult::FrontierUnproven & unproven_reason = s.unproven_reason;
        const bool table_changed = s.table_changed;

        dropLookahead(s);
        if (s.expected || s.resolve_start)
            unproven_reason = FoldResult::FrontierUnproven::IntakeSliceCut;
        closeSegment(s);
        if (!s.segments.empty())
            walked_segments[ns_str] = std::move(s.segments);

        RefCoverage cov;
        cov.last_folded_ref_id = resolved_through;

        /// THE CLEARING RULE, and the only place it is decided. A hold clears by exactly one
        /// event: this walk RESOLVING the offending position -- folding through it and sealing a cursor
        /// at or above it. It never clears by observing another absent, because an absent is precisely
        /// what a lying store produces and precisely what made the hold necessary; and it never clears
        /// by the hint going quiet, because a quiet hint is not evidence about anything.
        ///
        /// Three cases, total and in order:
        ///   * this round detected a hold -- adopt it. It sits at or above the cursor, so any carried
        ///     hold at a HIGHER position is simply not reached yet and will be re-detected once this
        ///     one clears; a carried hold at a LOWER position was folded through, which is its
        ///     clearance.
        ///   * no new hold, but the walk stopped BELOW a carried hold's position -- it did not resolve
        ///     it, so the hold rides VERBATIM (same reason, same position).
        ///   * otherwise -- either there was no hold, or the walk folded through it. Cleared.
        std::optional<RefHold> effective;
        if (fired)
            effective = fired;
        else if (carried_hold && resolved_through < carried_hold->offending_position)
        {
            effective = carried_hold;
            /// The round produced no anomaly of its own for this namespace (the walk ended quietly),
            /// yet the namespace IS held: record one so this round's destructive work is suppressed on
            /// today's `anomalies`-based rule as well as on the hold set itself. Without it a hold
            /// carried through a quiet round would suppress nothing, which is the hole the carry exists
            /// to close.
            report.recordAnomaly(ns, 0, ManifestId{ns, {}},
                "ref intake: namespace still held below an unresolved position");
            EventEmitter{*store}.emit([&](CasEvent & ev)
            {
                describeHold(ev, s, carried_hold->reason, carried_hold->offending_position);
                ev.attempts = holdAttempts(carried_hold, carried_hold->offending_position);
                ev.error = "carried hold; " + resolvedThroughText(resolved_through);
            });
        }

        if (effective)
        {
            /// Retry bookkeeping. The count belongs to a POSITION, so it continues only while the hold
            /// stays at the same one; a hold that moved is a different stop and starts over. The count
            /// saturates rather than wrapping -- a wrapped counter would report a namespace stuck for
            /// four billion rounds as freshly held.
            const bool same_position = carried_hold
                && carried_hold->offending_position == effective->offending_position;
            effective->retry_count = same_position && carried_hold->retry_count < UINT32_MAX
                ? carried_hold->retry_count + 1
                : (same_position ? UINT32_MAX : 0);
            effective->next_retry_round = current_round + 1;
            cov.hold = effective;
            cov.classification = CoverageClass::Clamped;
            ++intake_tables_held;
            /// A held namespace is unproven BY DEFINITION -- the hold names a position the walk could
            /// not resolve, so everything at or above it is unaccounted. Stated here rather than left to
            /// the loop's control flow: a carried hold rides forward on a round whose own walk ended
            /// quietly, and that quiet end must not be mistaken for a proof.
            frontier_proven = false;
            unproven_reason = FoldResult::FrontierUnproven::Held;
        }
        else
            cov.classification = table_changed ? CoverageClass::Folded : CoverageClass::Unchanged;
        if (effective || !s.ended_absent_at)
            ref_fold_memo.erase(target.life_id);
        else
            ref_fold_memo[target.life_id] = RefFoldMemo{
                .cursor = resolved_through, .successor_key = *s.ended_absent_at, .open_transition = s.open_transition};

        result.fold_seal.ref_lives.at(target.life_id).coverage = cov;
        ++result.frontier_namespaces;
        if (frontier_proven)
            ++result.frontier_proven;
        else
            result.frontier_deficit.count(unproven_reason);
        if (table_changed)
        {
            folded_any = true;
            ++intake_tables_changed;
        }
        if (fired)
            ++intake_tables_clamped;
    };

    /// The slice never cuts PASS 1: every namespace gets one read window, which proves every quiet namespace in
    /// every round not asked to stop.
    const auto afterWalkHook = [&](uint8_t pass, const NamespaceIntake & walked, const NamespaceIntake * next)
    {
        if (round_point_hook_for_test)
            runRoundPointHookForTest({.point = RoundPointForTest::AfterNamespaceWalk, .pass = pass,
                                      .walked = walked.target->ns, .next = next ? next->target->ns : String{}});
    };

    /// PLANNING: every life that still has a key to read gets its stop before any manifest is read. A life whose
    /// planning a stop request ends keeps an empty plan and is not walked, like the lives after it.
    const std::function<bool()> planning_stop_requested = stopRequested;
    for (NamespaceIntake & s : intakes)
    {
        if (!s.expected && !s.resolve_start)
            continue;
        if (stopRequested())
            break;
        topUpFirstWalkHints();
        if (s.resolve_start)
            resolveStart(s);
        if (!s.expected)
            continue;
        const uint64_t absent_before = intake_absent_probes;
        std::optional<RefStopPlan> plan = planRefStops(reads, layout, s.life, *s.expected,
            hintFromListing(*s.target->listing), retained_ref_bodies, intake_absent_probes, planning_stop_requested);
        if (!plan)
            break;
        s.plan = std::move(*plan);
        ++planning.lives;
        planning.hot += s.plan.first_present;
        planning.empty_hint += s.plan.hint_empty;
        planning.crossings += s.plan.crossings;
        planning.crossing_limit += s.plan.crossing_limit_reached;
        planning.misses += intake_absent_probes - absent_before;
    }
    reads.closeApply();
    planning.retained_bytes = retained_ref_bodies.keptBytes();
    LOG_INFO(logger,
        "CAS GC ref intake planned: round={} lives={} quiet={} hot={} empty_hint={} crossings={} crossing_limit={} "
        "planner_misses={} retained_bytes={}",
        current_round, planning.lives, planning.lives - planning.hot, planning.hot, planning.empty_hint,
        planning.crossings, planning.crossing_limit, planning.misses, planning.retained_bytes);

    if (round_point_hook_for_test)
        runRoundPointHookForTest(RoundPointForTest::AfterDiscovery);

    /// A namespace is finished once it has nothing left to read. A walk that read nothing, such as a quiet
    /// namespace ending at its planned stop, is shown with the next walk that read.
    UInt64 intake_finished = std::count_if(intakes.begin(), intakes.end(), [](const NamespaceIntake & i) { return !i.expected; });
    UInt64 intake_finished_published = intake_finished;
    const auto publishIntake = [&]
    {
        intake_finished_published = intake_finished;
        intake_timer->publish(intake_finished, intakes.size(),
            {{GcKey::ref_logs_applied, logs_applied}, {GcKey::deltas_emitted, deltas.size()},
             {GcKey::ref_log_absent_reads, intake_absent_probes}});
    };
    const auto walkAndPublish = [&](NamespaceIntake & s, std::optional<size_t> take_limit, bool sliced)
    {
        const bool unfinished_before = s.expected.has_value();
        const uint64_t applied_before = logs_applied;
        const uint64_t absent_before = intake_absent_probes;
        walkNamespace(s, take_limit, sliced);
        if (unfinished_before && !s.expected)
            ++intake_finished;
        if (logs_applied != applied_before || intake_absent_probes != absent_before)
            publishIntake();
    };
    publishIntake();

    const size_t pass_one_takes = std::max<size_t>(reads.window(), 1);
    for (size_t i = 0; i < intakes.size(); ++i)
    {
        NamespaceIntake & s = intakes[i];
        walkAndPublish(s, pass_one_takes, /*sliced=*/false);
        if (i + 1 < intakes.size())
            afterWalkHook(1, s, &intakes[i + 1]);
    }

    /// PASS 2 continues the unfinished walks from index `round mod n`, so the slice does not always end
    /// on the same namespaces, and starts no read once the slice is over.
    std::vector<NamespaceIntake *> unfinished;
    for (NamespaceIntake & s : intakes)
        if (s.expected)
            unfinished.push_back(&s);
    const auto pass_two_at = [&](size_t i) { return unfinished[(current_round + i) % unfinished.size()]; };
    if (round_point_hook_for_test && !intakes.empty())
        afterWalkHook(1, intakes.back(), unfinished.empty() ? nullptr : pass_two_at(0));
    for (size_t i = 0; i < unfinished.size(); ++i)
    {
        NamespaceIntake & s = *pass_two_at(i);
        walkAndPublish(s, std::nullopt, /*sliced=*/true);
        afterWalkHook(2, s, i + 1 < unfinished.size() ? pass_two_at(i + 1) : nullptr);
    }
    if (intake_finished != intake_finished_published)
        publishIntake();
    /// The final intake poll. An empty catalog gives the walk nothing to poll, and a stop after the last walk would
    /// otherwise go unseen; either way the round must not delete.
    stopRequested();

    for (NamespaceIntake & s : intakes)
        finishNamespace(s);

    /// Namespaces the round KNOWS about but never probed, because the frontier-probe budget ran out
    /// before reaching them. Their cursors ride VERBATIM -- dropping a cursor because a round ran out of
    /// budget would hand the next round a namespace to re-fold from `{0,0}`, which is a far worse
    /// outcome than the unproven frontier this already is. They count toward the universe and NOT toward
    /// the proofs, which is what suppresses the round.
    ///
    /// THE DENOMINATOR IS THE SEALED SET, BY CONSTRUCTION. `frontier_namespaces` is incremented by the
    /// number of rows this loop actually ADDED to the seal, never by the count the skip loop predicted.
    /// The two are the same set under the same filters, so they agree -- but agreeing "because both
    /// filters were written the same way" is exactly the kind of coincidence that decays under editing,
    /// and `frontier_namespaces` is the denominator an operator reads as THE
    /// universe. Deriving it from the seal removes the possibility of publishing a number that
    /// describes a different universe than the round sealed. The `chassert` states the equality so a
    /// future divergence surfaces in debug rather than silently; it is metric integrity, not a safety
    /// gate, because both paths suppress the round either way.
    if (intake_unprobed_budget > 0)
    {
        result.frontier_namespaces += intake_unprobed_budget;
        result.frontier_deficit.probe_budget += intake_unprobed_budget;
        LOG_WARNING(logger,
            "CAS GC ref intake: the frontier-probe budget ({}) ran out with {} known namespace(s) "
            "unprobed; their cursors ride unchanged and ALL destructive work is suppressed this round",
            store->poolConfig().gc_frontier_probe_budget, intake_unprobed_budget);
    }

    /// All-or-nothing: a malformed key/body anywhere aborts the round's ref folding. Discard
    /// every ref delta and cursor advance already accumulated, carry each table's parent cursor verbatim,
    /// and let the recorded anomaly suppress destructive work.
    if (ref_folding_aborted)
    {
        deltas.clear();
        if (manifest_sums)
            manifest_sums = ManifestSumsDelta{};
        ledger = TxnApplyLedger{};   /// the deltas are gone, so nothing can be unapplied
        result.mf_cleanup.clear();
        folded_any = false;
        /// An abort discards this round's walk, so it discards its proofs with it: nothing this round
        /// observed may be offered as a frontier proof to the destructive gate.
        result.frontier_proven = 0;
        result.frontier_deficit = FoldResult::FrontierDeficit{};
        result.frontier_deficit.fold_aborted = result.frontier_namespaces;
        for (const WalkTarget & target : walk_targets)
        {
            RefCoverage cov;
            cov.classification = CoverageClass::Unchanged;
            if (const auto pit = parent_ref_lives.find(target.life_id); pit != parent_ref_lives.end())
            {
                cov.last_folded_ref_id = pit->second.coverage.last_folded_ref_id;
                /// An abort discards this round's work; it does not resolve anything, so a hold it
                /// found in the parent seal rides forward untouched -- not even the retry count moves,
                /// because nothing was retried.
                if (pit->second.coverage.hold)
                {
                    cov.hold = pit->second.coverage.hold;
                    cov.classification = CoverageClass::Clamped;
                }
            }
            RefLifeFoldState & ref_life_state = result.fold_seal.ref_lives.at(target.life_id);
            ref_life_state.coverage = cov;
            if (cov.hold)
                ++intake_tables_held;
        }
    }

    /// CURSOR-COUNT PROBE's recomputation, taken HERE rather than at the seal write: every input it reads
    /// (`walked_segments`, the sealed ref-life coverage) is final as of this line, and nothing
    /// between here and the seal write touches any of them. Computing it inside the intake phase is what
    /// lets the `ReadRefChanges` row carry both numbers; the comparison and its fail-closed throw stay
    /// where they were, just before the seal write. Both stay 0 on a ref-folding abort -- that path
    /// discards every cursor advance and carries the parent cursors, so the identity does not apply.
    ///
    /// It counts the CUT ARITHMETICALLY, not by listed ids. Under arithmetic intake a listed-id count is
    /// not even the right question: a hint hole means a round legitimately applies records the listing
    /// never mentioned, so the old recomputation would report fewer logs than folded and fail every
    /// healthy round on a lying store.
    ///
    /// BE HONEST ABOUT WHAT IS LEFT. The old formula could disagree with reality because it was derived
    /// from a different source (the listing) than the counter. This one is derived from the runs the
    /// single advance site produced, so for the current code shape it is close to tautological, and this probe's
    /// discriminating power went DOWN with this change rather than up. What it still asserts is worth
    /// keeping and is not free: THE SEALED CURSOR IS THE WALK'S CURSOR. The last run of each namespace is
    /// measured against the DURABLE ref-life coverage the next round will trust, not against the
    /// walk's own end, so a cursor sealed from anywhere other than this walk -- a stale carry, a mutated
    /// coverage row, a future edit that advances the cursor away from the advance site -- either fails
    /// the epoch/order check below or lands as a count that no longer matches `logs_applied`.
    logs_accounted_this_round = 0;
    logs_applied_this_round = 0;
    if (!ref_folding_aborted)
    {
        uint64_t logs_accounted = 0;
        for (const auto & [ns_str, segments] : walked_segments)
        {
            const UInt128 life_id = live_incarnation.at(ns_str);
            RefTxnId sealed{};
            if (const auto sit = result.fold_seal.ref_lives.find(life_id);
                sit != result.fold_seal.ref_lives.end())
                sealed = sit->second.coverage.last_folded_ref_id;

            for (size_t i = 0; i < segments.size(); ++i)
            {
                const auto & [first, last] = segments[i];
                /// The final run must end exactly where the seal says this namespace stopped, in the same
                /// epoch. A disagreement is a sealed cursor that did not come from this walk, so it fails
                /// closed here rather than travelling into the next round's baseline.
                const RefTxnId end = i + 1 == segments.size() ? sealed : last;
                if (end.writer_epoch != first.writer_epoch || end < first)
                    throw Exception(ErrorCodes::CORRUPTED_DATA,
                        "CAS GC fold: namespace {} sealed a cursor at {} that does not close the run it "
                        "walked (opened at {}). {}",
                        ns_str, end == RefTxnId{} ? "none" : renderRefTxnId(end), renderRefTxnId(first), kCorruptBookkeeping);
                logs_accounted += end.ref_sequence - first.ref_sequence + 1;
            }
        }
        logs_accounted_this_round = logs_accounted;
        logs_applied_this_round = logs_applied;
    }

    intake_timer->metric(GcKey::ref_logs_accounted, logs_accounted_this_round);
    intake_timer->metric(GcKey::ref_logs_applied, logs_applied_this_round);
    intake_timer->metric(GcKey::deltas_emitted, deltas.size());
    intake_timer->metric(GcKey::namespaces_with_folded_logs, intake_tables_changed);
    intake_timer->metric(GcKey::namespaces_newly_held, intake_tables_clamped);
    /// The coverage rows this round SEALED held: the ones it detected plus the ones it carried. The deletion gate
    /// keys on them. `held_namespaces_not_listed` is the subset the hint never mentioned: nonzero means the store
    /// stopped listing a namespace that is still held.
    report.namespaces_held = intake_tables_held;
    intake_timer->metric(GcKey::held_namespaces_not_listed, intake_unhinted_held);
    /// `namespaces_tail_below_cursor` is the anomaly of the three: cleanup deletes logs from the bottom up, so a
    /// listing whose greatest id is below a cursor we folded through is stale or lying.
    intake_timer->metric(GcKey::namespaces_tail_advanced, intake_tails_advanced);
    intake_timer->metric(GcKey::namespaces_tail_unchanged, intake_tails_unchanged);
    intake_timer->metric(GcKey::namespaces_tail_below_cursor, intake_tails_below_cursor);
    /// The frontier is the round's universe (hint, sealed cursors, catalog `Live`/`Removing` entries); `proven` is
    /// the part of it that reached an honest end-of-stream.
    /// An aborted fold counted no frontier; its universe is the walk targets, whose coverage it carried.
    report.namespaces_in_frontier = ref_folding_aborted ? walk_targets.size() : result.frontier_namespaces;
    report.namespaces_proven = result.frontier_proven;
    /// `catalog_rows` counts every lifecycle state, `Creating` included; `is_catalog_empty` is the verdict the
    /// deletion gate's non-vacuity term consults. Together they tell a proved-empty frontier apart from a
    /// `Creating`-only one.
    intake_timer->metric(GcKey::catalog_rows, catalog_snapshot.catalog.entries.size());
    intake_timer->metric(GcKey::is_catalog_empty, result.catalog_cut_proved_empty ? 1 : 0);
    intake_timer->metric(GcKey::quiet_namespaces_probed, intake_unhinted_quiet);
    intake_timer->metric(GcKey::namespaces_unprobed_over_budget, intake_unprobed_budget);
    /// Every `_log` read that came back absent: the key that ended a walk, and the absent reads of
    /// `resolveRefCursorSuccessor` for a cold cursor. A start that resumes in another epoch crosses no tombstone.
    intake_timer->metric(GcKey::ref_log_absent_reads, intake_absent_probes);
    intake_timer->metric(GcKey::tombstones_crossed, intake_epoch_crossings);
    intake_timer->metric(GcKey::namespace_removals_folded, new_removals.size());
    recordReadFamily(*intake_timer, checkpoint_read_keys, reads.familyStats(ReadFamily::RefCheckpoint));
    recordReadFamily(*intake_timer, ref_log_read_keys, reads.familyStats(ReadFamily::RefLog));
    recordReadFamily(*intake_timer, manifest_read_keys, reads.familyStats(ReadFamily::Manifest));
    for (const auto & [family, takes_waited, between_takes] : {
             std::tuple{ReadFamily::RefCheckpoint, GcKey::checkpoint_takes_waited, GcKey::checkpoint_between_takes_microseconds},
             std::tuple{ReadFamily::RefLog, GcKey::ref_log_takes_waited, GcKey::ref_log_between_takes_microseconds},
             std::tuple{ReadFamily::Manifest, GcKey::manifest_takes_waited, GcKey::manifest_between_takes_microseconds}})
    {
        const ReadFamilyStats & stats = reads.familyStats(family);
        intake_timer->metric(takes_waited, stats.awaited);
        intake_timer->metric(between_takes, stats.apply_ns / 1000);
    }
    intake_timer->metric(GcKey::cold_cursor_resolves, intake_cursor_resolves);
    intake_timer->metric(GcKey::cold_cursor_resolve_microseconds, intake_cursor_resolve_ns / 1000);
    intake_timer.reset();   /// emits the `ReadRefChanges` row

    result.frontier_unprobed_budget = intake_unprobed_budget;

    /// Reuse the round's single ref LIST for post-CAS ref-object cleanup: one LIST serves
    /// intake AND cleanup planning).
    result.ref_tables = ref_tables;
    /// Same reuse for the checkpoints: the intake walk already paid for them as its second witness, and
    /// the cleanup ranges below are the other consumer of the same fact.
    ///
    /// An UNDECODABLE `_ckpt` contributes no entry here and therefore grants no cleanup authority. The
    /// walk above also held (or recorded an anomaly for) every such namespace, so the round's destructive
    /// gate is shut and `cleanupRefObjects` deletes nothing at all this round. Any future change that
    /// narrows the gate from round-wide to per-namespace must carry this set with it.
    for (const auto & [ns_str, sample] : checkpoints.recovery_checkpoints)
        result.checkpoints.emplace(ns_str, sample.ckpt);

    /// Folding the terminal record earns positive cleanup evidence directly on the catalog-admitted
    /// life row. It does not claim that any physical debris was removed: `_ckpt`, stream and `_files`
    /// residue belongs to the perpetual janitor, while orphan manifests belong to the manifest sweep.
    /// Consequently namespace removal performs no physical LIST and has no Pending/Completed handshake.
    if (!ref_folding_aborted)
        for (const auto & [rns, remove_txn_id] : new_removals)
        {
            const auto life_it = live_incarnation.find(rns.string());
            if (life_it == live_incarnation.end())
                throw Exception(ErrorCodes::CORRUPTED_DATA,
                    "CAS GC fold: terminal removal for namespace '{}' has no row in the round catalog cut",
                    rns.string());
            auto row_it = result.fold_seal.ref_lives.find(life_it->second);
            if (row_it == result.fold_seal.ref_lives.end())
                throw Exception(ErrorCodes::CORRUPTED_DATA,
                    "CAS GC fold: terminal removal for namespace '{}' has no admitted ref-life row",
                    rns.string());
            row_it->second.cleanup_evidence = RefCleanupEvidence{.remove_txn_id = remove_txn_id};
        }

    /// The parent generation's per-shard run segments, resolved from
    /// the parent fold seal's `blob_target_runs` and grouped by the ref's explicit `shard`. The same seal
    /// `discover_ref_seal` the token-diff already read is the run source — consumers resolve runs THROUGH
    /// refs (a run sealed for the parent generation may physically live under an older generation's key),
    /// never by `blobTargetRunKey` construction.
    std::map<uint64_t, std::vector<RunRef>> parent_runs_by_shard;
    for (const RunRef & r : discover_ref_seal.blob_target_runs)
        parent_runs_by_shard[r.shard].push_back(r);

    /// PURE REF-CARRY: a gc-shard with an EMPTY delta bucket
    /// AND an EMPTY retired input list neither reads nor writes its run — the new fold_seal copies the
    /// parent's `RunRef`s VERBATIM (key/checksum/shard/generation) so the next round resolves them. This
    /// is deterministic (same refs for the same inputs), so seal determinism / crash-replay adoption hold.
    /// An empty delta with a NON-EMPTY retired list still runs the merge: settlement must happen every
    /// pass (carried, intent-confirmed and body-deleted entries), and that pass reads the run to recompute in-degrees.
    /// Distill one shard's `condemned_summary` entry from the `RunMarker::Condemned` rows it re-emitted this pass
    /// (`still_retired` mirrors those rows exactly). Folding shards call this; it makes the next
    /// round's `rowDecisionDue` and pure-carry decisions read only the seal, never a run.
    auto summarize = [](const std::vector<RetiredEntry> & still) -> CondemnedSummary
    {
        CondemnedSummary s;
        s.condemned_total = still.size();
        for (const RetiredEntry & e : still)
        {
            if (e.delete_pending)
                ++s.pending_total;
            else
                s.oldest_nonpending_condemn_round =
                    std::min(s.oldest_nonpending_condemn_round, e.condemn_round);
        }
        return s;
    };
    /// The parent seal's summary for a shard, used for the pure-carry DECISION (condemned_total==0) and to skip the
    /// condemned-row read-ahead sets when no parent row is pending, which costs read-ahead only.
    /// Missing => zero only on a fresh pool, which has no parent seal: `readFoldSeal` refuses a seal whose summary
    /// does not cover every shard, so the parent check below sees every shard's `pending_total`.
    auto summaryOfParent = [&](uint64_t shard) -> CondemnedSummary
    {
        const auto it = discover_ref_seal.condemned_summary.find(shard);
        return it != discover_ref_seal.condemned_summary.end() ? it->second : CondemnedSummary{};
    };
    auto carryParentRefs = [&](uint64_t shard)
    {
        const auto it = parent_runs_by_shard.find(shard);
        if (it != parent_runs_by_shard.end())
            for (const RunRef & r : it->second)
                result.fold_seal.blob_target_runs.push_back(r);   /// verbatim: parent key/checksum/gen
        /// Totality: a pure-carry shard settled nothing, so its `condemned_summary` entry is the parent's
        /// VERBATIM. On a fresh pool (no adopted parent seal) it is the explicit zero baseline; otherwise
        /// the parent seal MUST carry the entry (a live seal is total over gc_shards) — a missing entry is
        /// corrupt bookkeeping, never silently treated as zero.
        if (state.snap_generation == 0)
            result.fold_seal.condemned_summary[shard] = CondemnedSummary{};
        else
        {
            const auto sit = discover_ref_seal.condemned_summary.find(shard);
            if (sit == discover_ref_seal.condemned_summary.end())
                throw Exception(ErrorCodes::CORRUPTED_DATA,
                    "CAS gc fold: parent fold seal (generation {}, attempt {}) lacks a condemned_summary "
                    "entry for gc-shard {} — the seal is not total over gc_shards; GC bookkeeping is corrupt",
                    state.snap_generation, state.snap_attempt, shard);
            result.fold_seal.condemned_summary[shard] = sit->second;
        }
    };
    auto priorRunsFor = [&](uint64_t shard) -> const std::vector<RunRef> &
    {
        static const std::vector<RunRef> empty;
        const auto it = parent_runs_by_shard.find(shard);
        return it != parent_runs_by_shard.end() ? it->second : empty;
    };


    /// CLAMP SUPPRESSION: any clamp
    /// this pass means landed-before-cut events may be UNFOLDED behind a clamped cursor, so this pass
    /// must not delete a body or an intent. Deletes resume on the first clamp-free pass. This is the honest-mode
    /// counterpart of the model's SabotageSkipChangedShard counterexample.
    ///
    /// Phase `ReduceBlobReferences`: the prior-run streaming GETs, one HEAD per zero-transition candidate and per
    /// settled pending row, and the run PUTs -- the heaviest phase of a folding round on a pool with churn.
    std::optional<GcPhaseTimer> reduce_timer;
    const uint64_t condemned_before = report.condemned;
    uint64_t shards_pure_carry = 0;
    /// ============================ THE DESTRUCTIVE GATE ============================
    ///
    /// Computed ONCE, here, from three independent terms, and consulted at every destructive site of
    /// the round (see `FoldResult::suppress_destructive`). It sits at this point in the fold because
    /// every input is final: the coverage rows the seal will carry are written, the anomalies are
    /// recorded, and the frontier tally is closed.
    ///
    /// Term 2 is STRUCTURAL. Today every hold also records an anomaly, so term 1 happens to imply it --
    /// but that is a property of the current code, not the invariant, and a gate that relies on a
    /// coincidence opens the day the coincidence stops holding. The hold SET is the invariant, so the
    /// gate reads the seal it is about to make durable.
    const std::vector<std::pair<UInt128, RefHold>> carried_holds = result.carriedHolds();

    /// Term 3, the universe seam. `Authoritative` means the round's universe is the catalog's own
    /// `Live`/`Removing` set, so the per-namespace proofs decide on their own; `StageA_Suppressed`
    /// refuses outright, which is the posture a test asserting inertness selects. See `UniversePolicy`.
    const bool universe_authoritative = policy == UniversePolicy::Authoritative;
    /// `frontier_proven == frontier_namespaces` is `0 == 0` -- TRUE --
    /// on an empty universe, which is not a proof of anything BY ITSELF: a fresh pool, a damaged
    /// catalog, or a read that legitimately returns nothing all produce zero entries. `frontier_namespaces
    /// > 0` closes that degenerate case for the ordinary, nonempty pool -- a nonzero count still needs
    /// every namespace PROVEN, which the equality above still checks.
    ///
    /// That floor alone is unsound for a pool whose LAST namespace was removed: the catalog then reads
    /// genuinely empty forever, `frontier_namespaces` can never again exceed 0, and the equality's
    /// vacuous truth can never be licensed -- an emptied pool would stop reclaiming permanently. The
    /// floor's job was never "reject `frontier_namespaces == 0`", it was "reject the UNSUPPORTED case of
    /// it". `catalog_cut_proved_empty` is the supported case: the round's own hot-scan catalog cut,
    /// read once and reused (never a second `GET`), decoded successfully, token-bearing, and holding
    /// zero rows of every lifecycle state including `Creating`. Under this pool's protocol every live or
    /// live-precommit edge belongs to a `Live` catalog row or to a `Removing` row without a terminal
    /// record, so that cut is a positive proof that no namespace anywhere holds one -- not merely an
    /// absence of proof. A catalog holding only `Creating` rows produces the SAME `frontier_namespaces == 0`
    /// but is a birth in progress, not an empty universe, and `catalog_cut_proved_empty` is false for it
    /// (see `entries.empty()` above).
    result.frontier_complete = universe_authoritative
        && result.frontier_proven == result.frontier_namespaces
        && (result.frontier_namespaces > 0 || result.catalog_cut_proved_empty);
    const bool frontier_incomplete = !result.frontier_complete;

    const bool suppressed_by_intake
        = !report.anomalies.empty() || !carried_holds.empty() || frontier_incomplete || stop_seen;

    /// Ref-log cleanup runs after its round commits a newer `gc/state`, so the leased version, still current
    /// after the last intake read, shows that no newer leader removed a record this round read as absent.
    /// Rounds with no `pending` or `standing` parent row skip the read.
    /// That is safe: a delete that acts on a false zero needs such a row, and every other intent delete
    /// follows a `HEAD` that showed another incarnation. The summary decides it before the merge: the reader refuses
    /// a merged shard whose rows disagree with its summary, and every body and intent delete runs after the merge.
    bool parent_has_pending_rows = false;
    for (uint64_t shard = 0; shard < state.gc_shards; ++shard)
        parent_has_pending_rows = parent_has_pending_rows || summaryOfParent(shard).pending_total != 0;
    if (!suppressed_by_intake && parent_has_pending_rows)
    {
        String seen;
        try
        {
            const std::optional<Meta> current = op.head(layout.gcStateKey(), Retry::standard());
            if (!current)
                seen = "no object";
            else if (!state_etag || !sameVersion(current->etag, *state_etag))
                seen = "another version";
        }
        catch (const Exception & e)
        {
            /// A read verb that gives up throws `NETWORK_ERROR`; any other failure fails the round, as elsewhere.
            /// A lost fence or a spent lease budget throws the same code. A stopped owner's failure was not retried,
            /// so it says nothing about the leased version.
            if (e.code() != ErrorCodes::NETWORK_ERROR)
                throw;
            rethrowIfStoppedOwnersFailure();
            seen = "no answer (" + e.message() + ")";
        }
        result.parent_unconfirmed = !seen.empty();
        if (result.parent_unconfirmed)
            LOG_WARNING(logger,
                "CAS GC fold: the `HEAD` of `gc/state` after the intake shows {}, not the version this round "
                "leased (parent_unconfirmed). A newer leader may have removed records this round read as absent; "
                "no body or intent is deleted this pass.",
                seen);
    }

    result.suppress_destructive = suppressed_by_intake || result.parent_unconfirmed;
    const bool suppress_destructive = result.suppress_destructive;
    report.deletion_suppressed = suppress_destructive;
    if (suppress_destructive)
    {
        ProfileEvents::increment(ProfileEvents::CASGCFoldsSuppressed);
        /// LEVEL SPLIT, deliberately. A pass suppressed by an anomaly, a hold, an unproven namespace or
        /// an empty universe has a per-round cause an operator can chase, and that is a WARNING. A pass
        /// suppressed because the CALLER refused to supply a universe carries no such cause -- nothing on
        /// the pool explains it -- so it is reported at Info with the same numbers rather than raising an
        /// alarm nobody can act on.
        ///
        /// An AUTHORITATIVE-but-EMPTY universe that the catalog cut did NOT prove empty
        /// (`frontier_namespaces == 0 && !catalog_cut_proved_empty` -- e.g. a `Creating`-only catalog)
        /// is a per-round cause and is named explicitly here, because the bare equality
        /// `frontier_proven != frontier_namespaces` reads `0 != 0` (false) and would otherwise miss it.
        /// A catalog the cut DID prove empty is not a suppression cause at all: it satisfies
        /// `frontier_complete`, so a round reaching this block with one is suppressed by an anomaly, a hold
        /// or a stop request, never by the frontier term. A stop request alone is not a pool problem: Info.
        const bool per_round_cause = !report.anomalies.empty() || !carried_holds.empty() || result.parent_unconfirmed
            || result.frontier_proven != result.frontier_namespaces
            || (universe_authoritative && result.frontier_namespaces == 0 && !result.catalog_cut_proved_empty);
        const char * const universe_note =
            universe_authoritative ? "" : "; the caller supplied no universe";
        /// Names the real reason a `Creating`-only (or otherwise unprovable) catalog is not an empty
        /// universe, so the operator does not read a suppressed round with rows on file as "empty".
        String catalog_empty_note;
        if (universe_authoritative && result.frontier_namespaces == 0 && !result.catalog_cut_proved_empty)
        {
            std::map<NsState, size_t> by_state;
            for (const CatalogEntry & entry : catalog_snapshot.catalog.entries)
                ++by_state[entry.state];
            catalog_empty_note = fmt::format(
                "; catalog holds {} row(s), none walkable/provable: {} `Creating`, {} `Live`, {} `Removing`; "
                "`cas-fsck` names the creator of each `Creating` row and what its mount slot says",
                catalog_snapshot.catalog.entries.size(), by_state[NsState::Creating], by_state[NsState::Live],
                by_state[NsState::Removing]);
        }
        /// The per-cause breakdown of the unproven namespaces. Without it "N of M proven" names a
        /// deficit but not its cause, and the causes want opposite operator responses.
        const String deficit_note = result.frontier_deficit.total() == 0
            ? String{}
            : fmt::format("; unproven: {}", result.frontier_deficit.describe());
        const char * const parent_note = result.parent_unconfirmed ? "; the leased `gc/state` is unconfirmed" : "";
        const char * const stop_note = stop_seen ? "; the round was asked to stop" : "";
        if (per_round_cause)
            LOG_WARNING(logger,
                "CAS GC fold: destructive work SUPPRESSED this pass — {} anomaly(ies), {} held "
                "namespace(s), frontier {} ({} of {} namespace(s) proven{}{}{}){}{}. Body deletes, intent removals "
                "and the intent creates of carried candidates wait for a pass that clears every cause; fresh "
                "condemnations and transitions still create intents and write `pending` rows.",
                report.anomalies.size(), carried_holds.size(),
                result.frontier_complete ? "complete" : "INCOMPLETE",
                result.frontier_proven, result.frontier_namespaces, universe_note, catalog_empty_note,
                deficit_note, parent_note, stop_note);
        else
            LOG_INFO(logger,
                "CAS GC fold: destructive work SUPPRESSED this pass — {} anomaly(ies), {} held "
                "namespace(s), frontier {} ({} of {} namespace(s) proven{}{}{}){}. Body deletes, intent removals "
                "and the intent creates of carried candidates wait for a pass that clears every cause; fresh "
                "condemnations and transitions still create intents and write `pending` rows.",
                report.anomalies.size(), carried_holds.size(),
                result.frontier_complete ? "complete" : "INCOMPLETE",
                result.frontier_proven, result.frontier_namespaces, universe_note, catalog_empty_note,
                deficit_note, stop_note);
    }

    if (round_point_hook_for_test)
        runRoundPointHookForTest(RoundPointForTest::AfterIntake);

    /// One page of `blob-intents/` nominates intents that may have no row. It is listed after the cut, so the
    /// adoption `HEAD`s in the merge follow both. A suppressed round lists nothing. A listed key only nominates:
    /// the state comes from the `HEAD`. One nomination per blob per round.
    std::vector<std::vector<Layout::ParsedBlobIntentKey>> intent_nominations(state.gc_shards);
    if (!suppress_destructive)
    {
        GcPhaseTimer t(phase_hooks, GcPhase::ListDeletionIntents);
        const ListPage page = op.list(layout.blobIntentsPrefix(), state.intent_sweep_cursor,
                                      store->poolConfig().intent_sweep_list_budget_keys, Retry::standard());
        std::set<BlobRef> nominated;
        uint64_t unparsed = 0;
        for (const ListedKey & listed : page.keys)
        {
            if (layout.isBlobIntentProbeKey(listed.key))
                continue;   /// the capability probe's scratch object, not an intent
            const std::optional<Layout::ParsedBlobIntentKey> parsed = layout.parseBlobIntentKey(listed.key);
            if (!parsed)
            {
                ++unparsed;
                continue;
            }
            if (nominated.insert(parsed->ref).second)
                intent_nominations[blobShard(parsed->ref, state.gc_shards)].push_back(*parsed);
        }
        result.intent_sweep_next_cursor = page.next_cursor;
        t.metric(GcKey::intent_keys_listed, page.keys.size());
        t.metric(GcKey::blobs_nominated, nominated.size());
        t.metric(GcKey::intent_keys_unparsed, unparsed);
        t.metric(GcKey::is_intent_sweep_wrapped, page.next_cursor.empty() ? 1 : 0);
    }

    /// Started after the intent sweep, so the sweep's `LIST` is counted in its own phase row only.
    reduce_timer.emplace(phase_hooks, GcPhase::ReduceBlobReferences);

    std::vector<BlobSourceRetirement> orphan_source_retirements;
    if (run_orphan_manifest_sweep && !suppress_destructive)
    {
        result.orphan_sweep = planManifestCursorPage(
            *store,
            state.manifest_sweep_cursor,
            store->poolConfig().manifest_sweep_list_budget_keys,
            store->poolConfig().manifest_sweep_delete_budget_keys,
            /// The sweep may recover a catalog-named namespace's debris only from the same frozen catalog
            /// cut and `_ckpt` frontier the round's own universe came from -- which is exactly what an
            /// authoritative universe means, and is why this is the gate's term and not a separate one.
            universe_authoritative,
            &work_budget, io_pool.get(), store->poolConfig().gc_io_concurrency);
        for (const ManifestSweepResult::Nomination & nomination : result.orphan_sweep.nominations)
            orphan_source_retirements.insert(
                orphan_source_retirements.end(),
                nomination.source_retirements.begin(),
                nomination.source_retirements.end());
    }

    /// The two sets below steer the condemned-row read-ahead and are disjoint. They stay empty when nothing reads
    /// them: on the sequential setting, in a suppressed round, and when no parent row is `pending` or `standing`.
    /// Each key's last verdict decides; retirements count after the deltas, as the merge applies them. Built after
    /// the sweep decided `orphan_source_retirements`, past the cut.
    /// Blobs touched only by removals: their rows may be decided inline at zero.
    std::set<BlobRef> touched_blobs;
    /// Blobs that end this merge with a reference, from an activation that is the last verdict at its key; their
    /// rows are spared.
    std::set<BlobRef> referenced_blobs;
    if (reads.window() > 0 && !suppress_destructive && parent_has_pending_rows)
    {
        std::map<std::pair<BlobRef, UInt128>, bool> last_verdict_is_remove;
        for (const BlobDelta & delta : deltas)
            last_verdict_is_remove[{delta.ref, delta.source_id}] = delta.remove;
        for (const BlobSourceRetirement & retirement : orphan_source_retirements)
            last_verdict_is_remove[{retirement.ref, retirement.source_id}] = true;

        std::set<BlobRef> removed;
        std::set<BlobRef> surviving_add;
        for (const auto & [edge, is_remove] : last_verdict_is_remove)
            (is_remove ? removed : surviving_add).insert(edge.first);
        for (const BlobRef & ref : removed)
            if (!surviving_add.contains(ref))
                touched_blobs.insert(ref);
        referenced_blobs = std::move(surviving_add);
    }

    /// Pending-row read-ahead: hints the body `HEAD` of an untouched pending row while the redelete budget and the
    /// window have room. Hints are issued in the merge, after intake.
    const auto redeleteBudgetFull = [&]
    {
        return work_budget.redeletes.cap != 0
            && work_budget.redeletes.used + pending_head_reserved.size() >= work_budget.redeletes.cap;
    };
    const auto offerPendingHead = [&](const BlobRef & ref)
    {
        /// A touched row may be spared or superseded inline; reserving past it would let later rows take its slot.
        if (touched_blobs.contains(ref) || referenced_blobs.contains(ref))
            return false;
        const String key = layout.blobKey(ref);
        if (key == settling_pending_head || pending_head_reserved.contains(key))
            return true;
        /// A row past the budget is carried, or read inline if a reserved row is spared; it must not stop the scan.
        if (redeleteBudgetFull())
            return true;
        /// A row the rotation skips this round is carried without its `HEAD`.
        if (!work_budget.redeletes.admits(blobShard(ref, state.gc_shards), ref))
            return true;
        if (reads.pendingHeads(ReadFamily::PendingHead) >= reads.window())
            return false;
        reads.hintHead(key, ReadFamily::PendingHead);
        pending_head_reserved.insert(key);
        return true;
    };
    /// A spared row takes no redelete slot, so the scan goes on past it.
    const auto offerSpareHead = [&](const BlobRef & ref, const CondemnedRow & row)
    {
        if (!row.token.canonical())
            return true;
        const String key = layout.blobKey(ref);
        if (spare_head_reserved.contains(key))
            return true;
        if (reads.pendingHeads(ReadFamily::SpareHead) >= reads.window())
            return false;
        reads.hintHead(key, ReadFamily::SpareHead);
        spare_head_reserved.insert(key);
        return true;
    };
    const PendingHeadHints pending_head_hints{
        .offer = [&](const BlobRef & ref, const CondemnedRow & row)
        {
            if (suppress_destructive || !row.delete_pending)
                return true;
            if (referenced_blobs.contains(ref))
                return offerSpareHead(ref, row);
            if (row.standing)
                return true;
            return offerPendingHead(ref);
        },
        /// The settling row's `HEAD` goes to the pool before the scan hints the rows behind it: sent inline beside a
        /// full pool, it would be one request over `gc_io_concurrency`.
        .take_pending = [&](const BlobRef & ref)
        {
            const String key = layout.blobKey(ref);
            if (pending_head_reserved.erase(key) == 0)
            {
                reads.hintHead(key, ReadFamily::PendingHead);
                ++pending_heads_hinted_at_settle;
            }
            settling_pending_head = key;
        },
        .take_spare = [&](const BlobRef & ref)
        {
            const String key = layout.blobKey(ref);
            if (spare_head_reserved.insert(key).second)
            {
                reads.hintHead(key, ReadFamily::SpareHead);
                ++spare_heads_hinted_at_settle;
            }
        }};
    const PendingHeadHints * pending_hints = reads.window() > 0 ? &pending_head_hints : nullptr;
    /// A reservation left after a shard's merge belongs to no settlement.
    const auto discardReservedReads = [&]
    {
        for (const String & key : pending_head_reserved)
            reads.discardHead(key);
        pending_head_reserved.clear();
        for (const String & key : spare_head_reserved)
            reads.discardHead(key);
        spare_head_reserved.clear();
    };

    /// A nomination alone does not take a shard off the pure carry, or an idle pool with one intent left over a
    /// referenced blob would rewrite that shard's run every round. A merge the shard runs anyway consumes its
    /// nominations; otherwise they wait for a round whose number is a multiple of `gc_fold_max_defer_rounds + 1`,
    /// and the sweep cursor stays at their page until then.
    const uint64_t max_defer_rounds = store->poolConfig().gc_fold_max_defer_rounds;
    const uint64_t nomination_period = max_defer_rounds == std::numeric_limits<uint64_t>::max() ? max_defer_rounds : max_defer_rounds + 1;
    const bool nominations_due = current_round % nomination_period == 0;
    uint64_t nominations_waiting = 0;
    const auto pureCarry = [&](uint64_t shard, bool merges_anyway)
    {
        if (merges_anyway || (nominations_due && !intent_nominations[shard].empty()))
            return false;
        nominations_waiting += intent_nominations[shard].size();
        return true;
    };

    /// Target-sharded reducers: `blobShard(blob_hash, gc_shards)` partitions the delta stream into disjoint
    /// buckets, each folded into `blobTargetRunKey(new_generation, shard, 0)`. A promote that displaces a blob's
    /// owner emits both its `-1` and `+1` at the same source event, so each delta routes independently to the
    /// shard owning its blob and cross-shard displacement needs no fixup.
    std::vector<std::vector<BlobDelta>> buckets(state.gc_shards);
    std::vector<std::vector<BlobSourceRetirement>> retirement_buckets(state.gc_shards);
    if (state.gc_shards == 1)
    {
        buckets[0] = std::move(deltas);
        retirement_buckets[0] = std::move(orphan_source_retirements);
    }
    else
    {
        for (BlobDelta & d : deltas)
            buckets[blobShard(d.ref, state.gc_shards)].push_back(std::move(d));
        for (BlobSourceRetirement & retirement : orphan_source_retirements)
            retirement_buckets[blobShard(retirement.ref, state.gc_shards)].push_back(std::move(retirement));
    }

    /// Blob figures of the shards reduced this round; a carried shard changes none. Unset once a sums step failed.
    std::optional<BlobSumsDelta> blob_sums = BlobSumsDelta{};
    /// A shard that is only carried reads nothing, so it is shown with the next shard that merges, or after the loop.
    std::optional<UInt64> reduce_done_published;
    const auto publishReduce = [&](UInt64 shards_done)
    {
        reduce_done_published = shards_done;
        reduce_timer->publish(shards_done, state.gc_shards,
            {{GcKey::gc_shards_carried, shards_pure_carry}, {GcKey::blobs_newly_condemned, report.condemned - condemned_before}});
    };
    for (uint64_t shard = 0; shard < state.gc_shards; ++shard)
    {
        /// One shard also merges when intake changed a table but produced no delta.
        const bool has_input = state.gc_shards == 1 ? folded_any : !buckets[shard].empty();
        if (pureCarry(shard, has_input || !retirement_buckets[shard].empty() || summaryOfParent(shard).condemned_total != 0))
        {
            /// Nothing changed and no condemned entries to settle => zero run I/O. Carry the parent refs and
            /// summary into the seal so coverage and resume stay durable.
            carryParentRefs(shard);
            addShardStatistics(result.shard_statistics, FoldStatsShardInput{.source = parent_runs_by_shard.contains(shard)
                ? FoldStatsShardInput::Source::Carried : FoldStatsShardInput::Source::NoRun});
            ++shards_pure_carry;
            continue;
        }
        /// Empty deltas still settle the `RunMarker::Condemned` rows riding the parent run. Two replicas may
        /// run reducers for DIFFERENT shards concurrently (CasGcScheduler ownership); their run keys never collide.
        RunRef shard_run;
        bool absence_classified = false;
        try
        {
            shard_run = foldDeltasIntoGeneration(
                op, layout, priorRunsFor(shard),
                AdoptedRunContext{.gc_shards = state.gc_shards, .parent_round = state.round, .summary = summaryOfParent(shard),
                    .on_absent_run = [&](const String & failure)
                    {
                        absence_classified = true;
                        throwIfStateMoved(op, state_etag, failure);
                    }},
                new_generation, attempt, shard, std::move(buckets[shard]),
                ShardFoldOptions{
                    .current_round = current_round,
                    .condemn_round = condemn_round,
                    .jobs = fold_jobs,
                    .peek_head = peek_head,
                    .pending_head = pending_head,
                    .spare_head = spare_head,
                    .out_retired = &result.retired_merge[shard],
                    .suppress_destructive = suppress_destructive,
                    .out_applied_by_txn_ordinal = &ledger.applied,
                    .source_retirements = std::move(retirement_buckets[shard]),
                    .work_budget = &work_budget,
                    .pending_hints = pending_hints,
                    .intent_nominations = std::move(intent_nominations[shard])});
        }
        catch (const Exception & e)
        {
            reads.abandonJobs();
            /// The parent runs this merge streams are what a newer leader's retention removes. An absent run was
            /// classified by its own probe; a second probe could contradict it.
            if (e.code() == ErrorCodes::CORRUPTED_DATA && !absence_classified && !isQueryStoredCause(std::current_exception()))
                throwIfStateMoved(op, state_etag, e.message());
            throw;
        }
        discardReservedReads();
        result.fold_seal.blob_target_runs.push_back(std::move(shard_run));
        result.fold_seal.condemned_summary[shard] = summarize(result.retired_merge[shard].still_retired);
        addShardStatistics(result.shard_statistics, FoldStatsShardInput{.source = FoldStatsShardInput::Source::Reduced,
            .blobs_referenced = result.retired_merge[shard].blobs_referenced,
            .blob_references = result.retired_merge[shard].blob_references});
        if (blob_sums
            && !tryStatisticsStep("the blob sums of a shard", [&]
            {
                runStatisticsStepHookForTest(StatisticsStepForTest::SealSums);
                blob_sums->addShard(result.retired_merge[shard]);
            }))
            blob_sums.reset();
        publishReduce(shard + 1);
    }
    if (reduce_done_published != state.gc_shards)
        publishReduce(state.gc_shards);

    if (nominations_waiting > 0)
        result.intent_sweep_next_cursor.reset();

    /// Aggregate the unmatched-remove signal across every gc-shard this pass touched and log ONCE per
    /// round with the total plus one example, rather than from the hot per-edge inner loop that detects
    /// them (see `foldDeltasIntoGeneration`'s comment) — that loop runs over potentially millions of
    /// rows, so it only counts (`ProfileEvents::CASGCUnmatchedRemoveDeltas`, incremented per occurrence)
    /// and hands back one example; this is the bounded, once-per-round operator-visible trail.
    {
        uint64_t total_unmatched_removes = 0;
        std::optional<UnmatchedRemoveExample> example;
        for (const RetiredMergeResult & merge : result.retired_merge)
        {
            total_unmatched_removes += merge.unmatched_removes;
            if (!example && merge.unmatched_remove_example)
                example = merge.unmatched_remove_example;
        }
        if (total_unmatched_removes > 0 && example)
            LOG_WARNING(logger,
                "CAS GC fold: {} unmatched removal delta(s) this pass (matched no existing source edge; "
                "a harmless per-key no-op by design, since the in-degree model is a set, not a counter — "
                "but a persistent nonzero rate means removal deltas are reaching the reducer without "
                "their matching activation, which is a correctness signal) — example: blob {} source {}",
                total_unmatched_removes, blobIdOf(example->ref), u128ToHex(example->source_id));
    }

    /// APPLY-LEDGER PROBE's ledger verdict, computed inside the reduce phase so the row carries it; the
    /// fail-closed throw it drives stays below, at its original site before the seal write.
    const std::vector<uint32_t> unapplied_txns = ledger.unapplied();
    transactions_unapplied_this_round = unapplied_txns.size();
    {
        uint64_t spared = 0;
        uint64_t body_deletes_decided = 0;
        uint64_t adopted = 0;
        uint64_t retirements_matched = 0;
        for (const RetiredMergeResult & merge : result.retired_merge)
        {
            spared += merge.spared.size();
            body_deletes_decided += merge.body_deletes.size();
            adopted += merge.adopted.size();
            retirements_matched += merge.retirements_matched;
        }
        reduce_timer->metric(GcKey::gc_shards_carried, shards_pure_carry);
        reduce_timer->metric(GcKey::intent_nominations_waiting, nominations_waiting);
        reduce_timer->metric(GcKey::read_ahead_blobs, touched_blobs.size() + referenced_blobs.size());
        reduce_timer->metric(GcKey::blobs_spared_by_merge, spared);
        reduce_timer->metric(GcKey::blob_deletes_decided, body_deletes_decided);
        reduce_timer->metric(GcKey::intents_adopted, adopted);
        reduce_timer->metric(GcKey::retirements_matched, retirements_matched);
        /// Published separately from the deletion gate so a reader can tell the frontier term apart
        /// from the anomaly and hold terms without re-deriving the formula from the tally.
        reduce_timer->metric(GcKey::is_frontier_complete, result.frontier_complete ? 1 : 0);
        reduce_timer->metric(GcKey::is_parent_unconfirmed, result.parent_unconfirmed ? 1 : 0);
        uint64_t condemned_rows = 0;
        uint64_t pending_rows = 0;
        for (const auto & [shard, summary] : result.fold_seal.condemned_summary)
        {
            condemned_rows += summary.condemned_total;
            pending_rows += summary.pending_total;
        }
        reduce_timer->metric(GcKey::seal_blobs_condemned, condemned_rows);
        report.blobs_pending_delete = pending_rows;
        reduce_timer->metric(GcKey::candidate_head_takes, candidate_head_takes);
        const ReadFamilyStats & pending_heads = reads.familyStats(ReadFamily::PendingHead);
        reduce_timer->metric(GcKey::pending_head_reads_issued, pending_heads.issued);
        reduce_timer->metric(GcKey::pending_head_takes, pending_heads.takes);
        reduce_timer->metric(GcKey::pending_head_hinted_at_settle, pending_heads_hinted_at_settle);
        const ReadFamilyStats & spare_heads = reads.familyStats(ReadFamily::SpareHead);
        reduce_timer->metric(GcKey::spare_head_reads_ahead, spare_heads.issued - spare_heads.unhinted);
        reduce_timer->metric(GcKey::spare_head_reads_ahead_used, spare_heads.takes - spare_heads.unhinted);
        reduce_timer->metric(GcKey::spare_head_reads_inline, spare_heads.unhinted);
        reduce_timer->metric(GcKey::spare_head_hinted_at_settle, spare_heads_hinted_at_settle);
        incrementReadAheadEvents(pending_heads);
        incrementReadAheadEvents(spare_heads);
        reduce_timer->metric(GcKey::reduce_wait_microseconds,
            (reads.jobWaits().wait_ns + pending_heads.wait_ns + reads.familyStats(ReadFamily::SpareHead).wait_ns) / 1000);
    }
    reduce_timer.reset();   /// emits the `ReduceBlobReferences` row

    /// The part-manifest cleanup RUN + its fold-seal record are removed: the run
    /// object had no reader — the manifest cleanups execute inline from `result.mf_cleanup` (below /
    /// the recheck path), so the durable bundle was pure dead weight. `result.mf_cleanup` is unchanged.

    /// Write-once CasFoldSeal: its existence marks fold complete. The fold seal is DETERMINISTIC (same
    /// fold inputs => byte-identical seal), so it goes through `putDeterministicArtifact`: a byte-equal
    /// occupant is our own crash/deterministic replay (adopt, no-op); divergent bytes are impossible
    /// under correct operation and fail closed with `CORRUPTED_DATA`. A deposed leader writes under its
    /// own unadopted attempt so it never collides with the adopted seal — the occupant here is only ever
    /// our own prior attempt-scoped write.
    /// APPLY-LEDGER PROBE's verdict. A committed transaction that produced deltas but whose deltas never
    /// reached a reducer means this round LOST a durable record it had already read and decoded.
    /// Unlike a 404 during a fold (missing evidence, which must never wedge the round), this is proof
    /// of loss, so the round fails CLOSED: nothing is adopted, GC reclaims and deletes nothing, and an
    /// operator has to intervene. Thrown before the seal write, and therefore long before the single
    /// `gc/state` CAS, so the whole round evaporates.
    /// `unapplied_txns` was computed in the reduce phase above (so its row could report it); the verdict
    /// itself is unchanged and still fires here, before the seal write.
    if (!unapplied_txns.empty())
    {
        String detail;
        for (size_t i = 0; i < unapplied_txns.size() && i < 8; ++i)
        {
            if (i != 0)
                detail += ", ";
            detail += ledger.namespaces[unapplied_txns[i]] + "@"
                + renderRefTxnId(ledger.txns[unapplied_txns[i]]);
        }
        ProfileEvents::increment(ProfileEvents::CASGCUnappliedFoldedTransactions, unapplied_txns.size());
        throw Exception(ErrorCodes::CORRUPTED_DATA,
            "CAS GC fold: {} ref transaction(s) folded and merged into the round buffers but NONE of "
            "their blob deltas reached a shard reducer ({}{}). The round would have advanced its "
            "cursor past a transaction it never applied. {}",
            unapplied_txns.size(), detail, unapplied_txns.size() > 8 ? ", ..." : "", kCorruptBookkeeping);
    }

    /// CURSOR-COUNT PROBE's comparison. Both terms were derived at the end of the ref intake (see the
    /// recomputation there, which is also what the `ReadRefChanges` row reports) and are 0 on a
    /// ref-folding abort, where the identity does not apply -- so the inequality below can only fire on
    /// a round that actually folded.
    if (logs_accounted_this_round != logs_applied_this_round)
        throw Exception(ErrorCodes::CORRUPTED_DATA,
            "CAS GC fold: the round sealed coverage over {} ref log(s) but only {} fully folded -- "
            "a cursor advanced past a log this round never applied. {}",
            logs_accounted_this_round, logs_applied_this_round, kCorruptBookkeeping);

    /// A new pool has no seal to continue from, so its figures start at zero. Without a composed result all eight are unknown.
    const PoolPayloadSums parent_sums = state.snap_generation == 0 ? zeroPoolPayloadSums() : discover_ref_seal.payload_sums;
    ComposedSums composed = composeSealSums(PoolPayloadSums{}, std::nullopt, std::nullopt);
    tryStatisticsStep("the seal sums", [&]
    {
        runStatisticsStepHookForTest(StatisticsStepForTest::SealSums);
        composed = composeSealSums(parent_sums, blob_sums, manifest_sums);
    });
    result.fold_seal.payload_sums = composed.sums;

    /// Phase `WriteFoldSeal`: one PUT (or, on a deterministic replay, a byte-compare GET).
    {
        GcPhaseTimer t(phase_hooks, GcPhase::WriteFoldSeal);
        validateFoldSealForWrite(result.fold_seal, layout, store->poolConfig().gc_shards);
        const String seal_body = encodeSealFittingSums(result.fold_seal, composed);
        result.sealed_sums = composed;
        result.parent_sums = parent_sums;
        t.metric(GcKey::seal_bytes, seal_body.size());
        t.metric(GcKey::seal_runs, result.fold_seal.blob_target_runs.size());
        t.metric(GcKey::seal_namespaces, result.fold_seal.ref_lives.size());
        putDeterministicArtifact(op, layout.foldSealKey(new_generation, attempt), seal_body);
        result.seal_checksum = statisticsSealChecksum(seal_body);
    }

    /// One-pass round: the fold NO LONGER CASes gc/state. (new_generation, attempt) are adopted
    /// in-memory here and committed — together with the round, the retired refs, and the retention
    /// cursor — by the SINGLE round CAS in runRegularRound. A deposed leader's whole pass therefore
    /// evaporates at that one CAS; its attempt-scoped artifacts are never adopted.
    state.snap_generation = new_generation;
    state.snap_attempt = attempt;
    return result;
}

void Gc::reportSweepRetention(const ManifestSweepResult & result)
{
    const auto top = result.topRetainReason();
    if (top.second == 0)
    {
        /// Nothing retained by the premise. Re-arm, so that the next retention -- however far off --
        /// is reported as the change it is rather than swallowed by a repeat counter.
        last_retain_rollup.reset();
        retain_rollup_passes_since_report = 0;
        return;
    }

    const bool changed = !last_retain_rollup || *last_retain_rollup != top;
    if (!changed && ++retain_rollup_passes_since_report < kRetainRollupRepeatPasses)
        return;

    /// INFO, not WARNING: retention is the CORRECT outcome whenever rule (1) is unsatisfiable (it is
    /// satisfiable only for a closed-and-folded epoch), so warning here would alarm on healthy rounds. It is
    /// still the operator's answer to "why is manifest debris not shrinking?", which is why it is not
    /// left at DEBUG with the per-object sentences.
    /// The "X of Y" denominator is the RETAINED total, not `skipped`. `skipped` is a strictly larger
    /// population -- it also counts malformed keys, ineligible prefixes, protected owners and
    /// budget-deferred candidates -- so measuring the top class against it would understate the class's
    /// share of the very number this sentence just reported.
    const uint64_t retained = result.retained_no_coverage + result.retained_hold
        + result.retained_unconsumed_seal + result.retained_tail_removal + result.retained_work_budget;
    LOG_INFO(logger,
        "CAS gc orphan sweep: retained {} manifest body(ies) this pass, most of them ({} of {}) for "
        "'{}' -- see the fold seal's coverage for that namespace; deleted {}, listed {}, skipped {}",
        retained, top.second, retained, sweepRetainClassName(top.first),
        result.deleted, result.listed, result.skipped);

    last_retain_rollup = top;
    retain_rollup_passes_since_report = 0;
}

namespace
{
/// What the pre-chunk revalidation of `Gc::cleanupRefObjects` allows for the next chunk.
enum class RefCleanupLicence : uint8_t
{
    Delete,
    /// The namespace's own row or life changed; its plan is stale, other namespaces are unaffected.
    SkipNamespace,
    /// `gc/state` was read and its lease owner or sequence differs from the adopted one: no namespace
    /// may delete any more this pass.
    StopLeaseMoved,
    /// A mandatory read failed, `gc/state` is absent, or the catalog is ambiguous: nothing can be
    /// verified this pass.
    StopAuthorityUnverified,
};

struct RefCleanupVerdict
{
    RefCleanupLicence licence;
};
}

void Gc::cleanupRefObjects(
    const FoldResult & folded, const GcLease & adopted_lease, bool suppress_destructive,
    GcRoundWorkBudget & work_budget, RefCleanupPassStats & stats, GcPhaseTimer & progress)
{
    stats = RefCleanupPassStats{};

    /// A clamp / ref-folding abort this round may leave landed-before-cut edges unfolded behind the clamp,
    /// so a covered-log cleanup could delete a log whose delta is not yet durable -- defer to a clean pass.
    if (suppress_destructive)
        return;

    CasOperation op = store->openRequests().admit();
    const Layout & layout = store->layout();
    if (!folded.catalog_cut)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS GC ref cleanup: fold result carries no catalog cut");

    UInt64 namespaces_done = 0;
    for (const auto & [ns_str, listing] : folded.ref_tables)
    {
        SCOPE_EXIT({ ++namespaces_done; });
        const RootNamespace ns{ns_str};
        /// Look up the SAME complete cut the round's walk resolved, never re-resolve
        /// independently. A fresh read here could see a namespace dropped and recreated since the
        /// walk and delete the successor's objects using predecessor bounds. An absent or `Creating`
        /// row is skipped rather than mapped to a fabricated key.
        const auto entry_it = std::lower_bound(
            folded.catalog_cut->catalog.entries.begin(), folded.catalog_cut->catalog.entries.end(), ns,
            [](const CatalogEntry & entry, const RootNamespace & needle) { return entry.ns < needle; });
        if (entry_it == folded.catalog_cut->catalog.entries.end() || entry_it->ns != ns
            || (entry_it->state != NsState::Live && entry_it->state != NsState::Removing))
            continue;
        const CatalogEntry & observed_entry = *entry_it;
        const NamespaceLifeId life = NamespaceLifeId::fromCatalogEntry(entry_it->ns, entry_it->incarnation);

        /// Current-life ref cleanup is not the dead-life janitor: every irreversible delete is licensed by
        /// this namespace's own row and life plus the GC lease, re-read immediately before the chunk. The
        /// unit of licence is one chunk of write-once keys: a `_log` or `_snap` key is published once at a
        /// life-qualified key and never rewritten, so there is nothing to HEAD, and the plan below is
        /// derived from durable state a successor leader derives too. An ambiguous catalog still stops
        /// the pass, whichever rows alias. Churn on other namespaces' rows does not touch this life's keys.
        /// `gc/state` is read last, so the lease check is the observation nearest the delete.
        const auto licenceForChunk = [&](const String & first_key) -> RefCleanupVerdict
        {
            try
            {
                const CasRefCatalog::Snapshot current_catalog = CasRefCatalog::read(op, layout);
                current_catalog.life_index.throwIfAmbiguous("CAS GC ref cleanup revalidation");
                const auto current_entry_it = std::lower_bound(
                    current_catalog.catalog.entries.begin(), current_catalog.catalog.entries.end(), ns,
                    [](const CatalogEntry & entry, const RootNamespace & needle) { return entry.ns < needle; });
                const std::optional<NamespaceLifeId> current_life
                    = current_catalog.life_index.resolve(life.incarnation);
                if (current_entry_it == current_catalog.catalog.entries.end()
                    || current_entry_it->ns != ns || *current_entry_it != observed_entry
                    || !current_life || *current_life != life)
                {
                    LOG_DEBUG(logger,
                        "CAS GC ref cleanup skips namespace '{}' from the chunk starting at '{}': its catalog row or life moved",
                        ns_str, first_key);
                    return {RefCleanupLicence::SkipNamespace};
                }

                const auto current_state_object = op.read(layout.gcStateKey(), Retry::standard());
                if (!current_state_object)
                {
                    LOG_WARNING(logger,
                        "CAS GC ref cleanup stopped before the chunk starting at '{}': mandatory gc/state is absent",
                        first_key);
                    return {RefCleanupLicence::StopAuthorityUnverified};
                }
                const GcState current_state = decodeGcState(current_state_object->bytes);
                if (current_state.lease.owner != adopted_lease.owner
                    || current_state.lease.seq != adopted_lease.seq)
                {
                    LOG_DEBUG(logger,
                        "CAS GC ref cleanup stopped before the chunk starting at '{}': GC fence moved", first_key);
                    return {RefCleanupLicence::StopLeaseMoved};
                }
            }
            catch (const std::exception & e)
            {
                LOG_WARNING(logger,
                    "CAS GC ref cleanup stopped before the chunk starting at '{}': authority revalidation failed: {}",
                    first_key, e.what());
                return {RefCleanupLicence::StopAuthorityUnverified};
            }
            return {RefCleanupLicence::Delete};
        };

        const auto row_it = folded.fold_seal.ref_lives.find(entry_it->incarnation);
        const RefTxnId durable_cursor = row_it != folded.fold_seal.ref_lives.end()
            ? row_it->second.coverage.last_folded_ref_id
            : RefTxnId{};

        /// Only a checkpoint-named RECOVERY TRIPLE licenses deletion. A listed snapshot may have landed
        /// before its publisher's checkpoint CAS, so it must never be promoted into cleanup authority.
        /// Validate the exact same-id non-seal `_log` and `_snap` through recovery's one shared helper;
        /// failure is confined to this namespace and leaks its listed objects for a later round.
        std::optional<RefCkpt> checkpoint;
        if (const auto ckit = folded.checkpoints.find(ns_str); ckit != folded.checkpoints.end())
            checkpoint = ckit->second;
        if (!checkpoint || !checkpoint->checkpoint_snapshot_id)
            continue;
        const RefTxnId checkpoint_snapshot_id = *checkpoint->checkpoint_snapshot_id;

        std::optional<RefTxnId> retained_log_proof;
        try
        {
            retained_log_proof = readCheckpointSnapshotBase(op, layout, life, *checkpoint).predecessor_seal_id;
        }
        catch (const Exception & e)
        {
            LOG_WARNING(logger,
                "CAS GC ref cleanup retained namespace '{}': checkpoint base {} is not a valid recovery triple: {}",
                ns_str, renderRefTxnId(checkpoint_snapshot_id), e.message());
            continue;
        }

        const RefCleanupPlan plan = planRefCleanup(
            listing, durable_cursor, checkpoint_snapshot_id, retained_log_proof);
        std::vector<WriteOnceKey> cohort;
        cohort.reserve(plan.deletable_logs.size() + plan.deletable_snapshots.size());
        for (const RefTxnId & log_id : plan.deletable_logs)
            cohort.push_back(layout.writeOnceRefLogKey(life, log_id));
        for (const RefTxnId & snap_id : plan.deletable_snapshots)
        {
            /// The snapshot the checkpoint names is the one a recovering reader will sample, so it must
            /// survive every cleanup that the same checkpoint authorized.
            chassert(snap_id < checkpoint_snapshot_id);
            cohort.push_back(layout.writeOnceRefSnapshotKey(life, snap_id));
        }
        stats.objects_planned += cohort.size();

        const size_t chunk_keys = std::clamp<size_t>(store->poolConfig().gc_bulk_delete_chunk_keys, 1, kBulkDeleteMaxKeys);
        const size_t request_keys = bulkDeleteChunkKeys();
        for (size_t begin = 0; begin < cohort.size(); )
        {
            /// Cumulative per-round cap in KEYS, exactly as before; a chunk is cut to what remains. The
            /// plan recomputes the same remaining candidates from durable state next round, so nothing
            /// here needs its own cursor.
            if (!work_budget.refCleanupAvailable())
                return;
            size_t end = std::min(cohort.size(), begin + chunk_keys);
            if (work_budget.max_ref_cleanup_objects != 0)
                end = std::min<size_t>(end, begin + (work_budget.max_ref_cleanup_objects - work_budget.ref_cleanup_objects_used));
            std::vector<WriteOnceKey> chunk(cohort.begin() + begin, cohort.begin() + end);
            const RefCleanupVerdict verdict = licenceForChunk(chunk.front().str());
            if (verdict.licence == RefCleanupLicence::SkipNamespace)
            {
                ++stats.namespaces_skipped;
                break;
            }
            if (verdict.licence == RefCleanupLicence::StopLeaseMoved)
            {
                stats.stopped_lease_moved = true;
                return;
            }
            if (verdict.licence == RefCleanupLicence::StopAuthorityUnverified)
            {
                stats.stopped_authority_unverified = true;
                ProfileEvents::increment(ProfileEvents::CASRefCleanupStoppedAuthorityUnverified);
                return;
            }
            /// A backend without `DeleteObjects` (GCS) falls back to one admitted delete per key here.
            /// The budget below counts OBJECTS in `chunk`, which is the same
            /// `chunk.size()` whichever way `removeChunkWriteOnceOrOneByOne` actually sent them.
            removeCohortWriteOnce(op, chunk, request_keys, Retry::standard());
            work_budget.ref_cleanup_objects_used += chunk.size();
            stats.objects_deleted += chunk.size();
            progress.publish(namespaces_done, folded.ref_tables.size(),
                {{GcKey::ref_objects_planned, stats.objects_planned}, {GcKey::ref_objects_deleted, stats.objects_deleted}});
            /// Advance by what was actually sent, not the nominal chunk size: the budget cap above can
            /// truncate a chunk short of `chunk_keys`, and advancing by the full stride would skip the
            /// untried remainder instead of retrying it next iteration.
            begin = end;
        }
    }
}

namespace
{
/// GC-metadata wholesale delete of every object under `prefix`. Returns the number of objects deleted.
/// `bounded_remaining` caps how many objects this call may delete (0 => stop immediately, deleting none).
///
/// Precondition source: the in-memory and S3 backends surface a per-key incarnation through `list`
/// (`supportsListTokens()`), so the removal goes straight from the listed one; otherwise observe first.
///
/// An absence is FAIL-OPEN: an object that vanished between LIST and delete (a concurrent crashed
/// attempt, or a racing prune) is already reclaimed — never throw on a benign missing GC-internal object
/// during a prune (it would only wedge GC). A genuine mismatch is
/// likewise tolerated here: the object was rewritten under us (another attempt is live at this key) — the
/// safe direction during a best-effort prune is to leave it for a later round, never to force-delete.
/// `out_fully_drained`, when set, reports whether the WHOLE prefix was exhausted (every listed key
/// visited) rather than the call stopping early because `bounded_remaining` ran out. A
/// caller advancing a monotone cursor past this prefix must consult this: a `false` here means objects
/// remain, and the cursor must stay put so a later round's fresh budget can finish the same prefix
/// instead of stranding the remainder permanently. `bounded_remaining == 0` conservatively reports
/// `false` (nothing was even examined, so completeness cannot be claimed).
uint64_t deletePrefixWholesale(CasOperation & op, const String & prefix, uint64_t bounded_remaining,
                               bool * out_fully_drained)
{
    if (out_fully_drained)
        *out_fully_drained = false;
    static constexpr size_t kListPageLimit = CasOperation::kCasListPageKeys;
    uint64_t deleted = 0;
    String cursor;
    while (deleted < bounded_remaining)
    {
        ListPage page = op.list(prefix, cursor, kListPageLimit, Retry::standard());
        for (const auto & listed : page.keys)
        {
            if (deleted >= bounded_remaining)
                return deleted;
            if (listed.etag.has_value())
            {
                /// `Gone` and `Mismatch` are both benign here (already gone / rewritten by a live
                /// attempt); do not throw.
                op.remove(listed.key, *listed.etag, Retry::standard());
            }
            else if (const auto head = op.head(listed.key, Retry::standard()))
            {
                op.remove(listed.key, head->etag, Retry::standard());
            }
            ++deleted;
        }
        if (page.next_cursor.empty())
        {
            if (out_fully_drained)
                *out_fully_drained = true;
            break;
        }
        cursor = page.next_cursor;
    }
    return deleted;
}
}

void Gc::pruneSupersededGenerations(uint64_t adopted_generation, uint64_t attempt, GcState & next,
                                    const std::set<uint64_t> & referenced_generations,
                                    bool suppress_destructive, GcRoundWorkBudget & work_budget,
                                    GcPhaseTimer & progress)
{
    /// GATED, and `snap_pruned_through` stays where it is. The cursor is a high-water mark the
    /// wholesale prune never revisits, so advancing it over a generation this round declined to delete
    /// would strand that generation's whole prefix with no reclaimer left (the hand-off only covers
    /// generations a LIVE ref moved off, not ones skipped for suppression).
    if (suppress_destructive)
        return;

    const uint64_t configured_keep = store->poolConfig().gc_snapshot_generations_to_keep;
    if (configured_keep == 0)
        return;   /// keep ALL (debug/forensics — replay GC's in-degree view as-of a past round)
    /// The adopted generation's seal must survive a round that loses, so one generation is never enough.
    const uint64_t keep = std::max<uint64_t>(configured_keep, 2);

    CasOperation op = store->openRequests().admit();
    const Layout & layout = store->layout();

    static constexpr uint64_t kMaxPrunePerRound = 64;   /// bound the per-round prune burst

    /// (1) WHOLESALE generation-retention (correctness). A single generation may hold artifacts under
    /// MULTIPLE attempts: every round mints a fresh `lease.seq` (= attempt), and a deposed leader writes
    /// its fold_seal/runs/cleanup AND its attempt-scoped retired/outcomes sets under its OWN unadopted
    /// attempt before its CAS fails. The old per-key single-attempt prune (keyed on the final
    /// snap_attempt) therefore leaked every non-adopted attempt's debris. Instead, LIST the whole
    /// `gc/gen/<g>/` prefix and delete every listed object — reclaiming ALL attempts of `g`, including
    /// the retired/ and outcomes/ sets that now live under `gc/gen/<g>/attempt/<a>/`. Bounded per round
    /// by generation count (`kMaxPrunePerRound`) AND by the round's shared object-count work budget;
    /// fail-open on 404. `snap_pruned_through` advances over every generation the loop
    /// FULLY processes this round — ref-retained (skipped) generations count as fully processed (there
    /// is nothing left for THIS loop to do to them), but a generation whose delete the work budget cut
    /// short does NOT: the loop stops there, so the cursor never strands a partially-drained prefix
    /// behind it. It is a high-water cursor, NOT a proof that everything below it is gone.
    if (adopted_generation > keep)
    {
        const uint64_t prune_floor = adopted_generation - keep;   /// prune generations <= prune_floor
        const uint64_t first = next.snap_pruned_through + 1;
        const uint64_t to_visit = prune_floor >= first ? std::min(prune_floor - first + 1, kMaxPrunePerRound) : 0;
        uint64_t g = first;
        uint64_t pruned = 0;
        for (; g <= prune_floor && pruned < kMaxPrunePerRound; ++g, ++pruned)
        {
            /// A generation whose run the LIVE adopted seal still
            /// references (reference-parent carry: an idle shard's current run physically lives at an
            /// older generation's key) must NOT be reclaimed — deleting it would strand the live seal's
            /// ref. Skip its prefix delete; the run stays alive as long as it is referenced. NOTE the
            /// cursor still advances past this skipped generation (see the `g - 1` cursor note above), so
            /// the wholesale prune NEVER revisits it once it is behind the cursor. LEAK-FREEDOM therefore
            /// rests on the post-CAS hand-off in `runRegularRound`: the round that finally moves the
            /// ref OFF this generation (a later delta writes a fresh run) wholesale-deletes this whole
            /// prefix right after its CAS. So every formerly-referenced generation is eventually FULLY
            /// reclaimed — either here (if the ref moved off before the cursor reached it, WholesalePrune*
            /// test) or by the hand-off (if the cursor passed it while still referenced, HandOffDeletes*
            /// test). Until the ref moves it persists safely (bounded: one small run per shard).
            if (referenced_generations.contains(g))
            {
                LOG_TRACE(logger,
                    "CAS GC prune: retaining generation {} — still referenced by the live adopted seal",
                    g);
                continue;
            }
            /// `bounded_remaining` is the round's remainder shared across every PRUNE
            /// `deletePrefixWholesale` call this round (never `UINT64_MAX`; the post-CAS hand-off draws
            /// from its own separate reserve, never this one). A generation whose prefix
            /// this call cannot FULLY drain within the remaining budget must not let the cursor advance
            /// past it -- `snap_pruned_through` is a high-water mark this loop never revisits,
            /// so stranding a partially-drained generation behind it would leak the remainder forever.
            /// Stop the loop here; `g - 1` (the previous, fully-processed generation) is what gets
            /// persisted below.
            const uint64_t remaining = work_budget.prefixWholesaleRemaining();
            if (remaining == 0)
                break;
            bool fully_drained = false;
            const uint64_t reclaimed = deletePrefixWholesale(
                op, layout.gcGenPrefix(g), remaining, &fully_drained);
            work_budget.prefix_wholesale_objects_used += reclaimed;
            if (!fully_drained)
                break;
            progress.publish(g - first + 1, to_visit, {{GcKey::generations_visited, g - first + 1}});
        }
        next.snap_pruned_through = g - 1;   /// highest generation FULLY processed this round
    }

    /// (2) NO per-round current-generation attempt-sweep (KISS). A previous revision LISTed the FOLD
    /// generation's `gc/gen/<G_f>/` prefix EVERY completed round to delete non-adopted attempts with
    /// `a < snap_attempt` — debris a deposed leader of the just-completed round left under its own
    /// (unadopted) `lease.seq`. That per-round LIST was steady-state S3 budget spent for the RARE case
    /// of a concurrent-leader collision (the GC-DISCOVERY-LIST-QUADRATIC concern), so it is removed.
    ///
    /// The wholesale generation-retention prune in (1) is now the SOLE reclaimer of ALL attempt debris,
    /// including a deposed leader's: every artifact of generation `g` — across every attempt — lives
    /// under `gc/gen/<g>/`, and the prefix-delete in (1) reclaims the whole subtree once `g` ages past
    /// `keep`. Deposed-leader current-generation debris is therefore BOUNDED space (one collision leaves
    /// at most a handful of small objects per generation) that waits at most `keep` completion-advances
    /// to be reclaimed. This trades ~`keep` rounds of reclaim latency on (rare) concurrent-leader
    /// collisions for eliminating a per-round LIST on the common (single-leader) path. When `keep == 0`
    /// (keep-all / forensics mode) nothing is reclaimed by design — same as before.
    (void)attempt;
}

std::optional<CasFoldSeal> Gc::readFoldSeal(uint64_t generation, uint64_t attempt, std::optional<UInt128> * checksum)
{
    CasOperation op = store->openRequests().admit();
    if (const auto got = op.read(store->layout().foldSealKey(generation, attempt), Retry::standard()))
    {
        std::optional<CasFoldSeal> seal = decodeFoldSeal(
            got->bytes, store->layout(), store->poolConfig().gc_shards, generation);
        if (checksum)
            *checksum = statisticsSealChecksum(got->bytes);
        return seal;
    }
    return std::nullopt;
}

std::optional<FoldStatsHead> PoolStatisticsSlot::head() const
{
    std::lock_guard lock(mutex);
    return current;
}

bool PoolStatisticsSlot::holds(AdoptedFold fold) const
{
    std::lock_guard lock(mutex);
    return current && current->generation == fold.generation && current->attempt == fold.attempt;
}

uint64_t PoolStatisticsSlot::revision() const
{
    std::lock_guard lock(mutex);
    return current_revision;
}

void PoolStatisticsSlot::publish(FoldStatsHead head)
{
    std::lock_guard lock(mutex);
    current = std::move(head);
    ++current_revision;
}

void PoolStatisticsSlot::clear()
{
    std::optional<FoldStatsHead> dropped;
    std::lock_guard lock(mutex);
    std::swap(dropped, current);
    ++current_revision;
}

bool PoolStatisticsSlot::settleFollowed(std::optional<FoldStatsHead> head, uint64_t seen_revision)
{
    std::lock_guard lock(mutex);
    if (current_revision != seen_revision)
        return false;
    std::swap(head, current);
    ++current_revision;
    return true;
}

namespace
{

/// The statistics object of `fold`, decoded, when its body names `fold`; the seal checksum is the caller's check.
FoldStats decodeStatisticsOf(const Object & got, AdoptedFold fold)
{
    FoldStats stats = decodeFoldStats(openObject(FormatId::FoldStats, got.bytes));
    if (stats.head.generation != fold.generation || stats.head.attempt != fold.attempt)
        throw Exception(ErrorCodes::CORRUPTED_DATA, "the object describes generation {} attempt {}",
            stats.head.generation, stats.head.attempt);
    return stats;
}

void logStatisticsFailure(std::string_view what, std::string_view consequence) noexcept
{
    try
    {
        LogSeriesLimiter log(getLogger("CasGcPoolStatistics"), /*allowed_count=*/1, /*interval_s=*/60);
        LOG_WARNING(log, "CAS GC pool statistics: {} failed, {}: {}", what, consequence, getCurrentExceptionMessage(false));
    }
    catch (...) // NOLINT(bugprone-empty-catch)
    {
    }
}

}

void Gc::recordReconcileMetrics(GcPhaseTimer & t, uint64_t completed_erases, uint64_t cancelled_creating) const noexcept
{
    try
    {
        if (reconcile_metrics_hook_for_test)
            reconcile_metrics_hook_for_test();
        t.metric(GcKey::removing_rows_erased, completed_erases);
        t.metric(GcKey::creating_rows_cancelled, cancelled_creating);
    }
    catch (...)
    {
        try
        {
            LogSeriesLimiter log(logger, /*allowed_count=*/1, /*interval_s=*/60);
            LOG_WARNING(log, "CAS GC: the counts of the `ReconcileNamespaceCatalog` row are not recorded: {}",
                getCurrentExceptionMessage(false));
        }
        catch (...) // NOLINT(bugprone-empty-catch)
        {
        }
    }
}

void Gc::reportStatisticsFailure(std::string_view what, std::string_view consequence) const noexcept
{
    try
    {
        runStatisticsStepHookForTest(StatisticsStepForTest::FailureReport);
        logStatisticsFailure(what, consequence);
    }
    catch (...) // NOLINT(bugprone-empty-catch)
    {
    }
}

template <typename Step>
bool Gc::tryStatisticsStep(std::string_view what, Step && step)
{
    try
    {
        step();
        return true;
    }
    catch (...)
    {
        /// A stop asked for is honoured as by every catch that would swallow a failure, and after a teardown the round's
        /// next request is refused anyway. GC requests do not depend on the mount fence, so a lost one is not a stop.
        rethrowIfStoppedOwnersFailure();
        if (store->teardownBegun())
            throw;
        reportStatisticsFailure(what, "the statistics of this fold are unknown");
        return false;
    }
}

std::optional<UInt128> Gc::statisticsSealChecksum(std::string_view stored_bytes)
{
    std::optional<UInt128> checksum;
    tryStatisticsStep("the seal checksum", [&]
    {
        runStatisticsStepHookForTest(StatisticsStepForTest::SealChecksum);
        checksum = foldSealChecksum(stored_bytes);
    });
    return checksum;
}

void Gc::addShardStatistics(FoldStatsShardInputs & into, const FoldStatsShardInput & input)
{
    if (into.lost)
        return;
    if (!tryStatisticsStep("the input of a shard", [&]
        {
            runStatisticsStepHookForTest(StatisticsStepForTest::ShardInput);
            into.inputs.push_back(input);
        }))
    {
        into.inputs.clear();
        into.lost = true;
    }
}

uint64_t Gc::foldSealObjectCapForWrite() const
{
    return fold_seal_object_cap_for_test ? fold_seal_object_cap_for_test : foldSealCaps().object_cap;
}

String Gc::encodeSealFittingSums(CasFoldSeal & seal, ComposedSums & composed)
{
    const bool blob_sums_known_before = isBlobSumsKnown(composed.sums);
    const bool manifest_sums_known_before = isManifestSumsKnown(composed.sums);
    EncodedFoldSeal encoded = encodeFoldSealFittingSums(seal, foldSealObjectCapForWrite());
    if (encoded.is_sums_dropped)
    {
        composed.sums = seal.payload_sums;
        if (blob_sums_known_before)
            composed.blob_cause = SumsUnknownCause::SealOverCap;
        if (manifest_sums_known_before)
            composed.manifest_cause = SumsUnknownCause::SealOverCap;
    }
    return std::move(encoded.bytes);
}

void Gc::reportRebuildSumsDrift(const CasFoldSeal & adopted, const CasFoldSeal & rebuilt) noexcept
{
    try
    {
        const PoolPayloadSums & before = adopted.payload_sums;
        const PoolPayloadSums & after = rebuilt.payload_sums;
        /// Equal figures need equal ref log positions; otherwise a write since the adopted seal explains any difference.
        const bool is_same_cut = std::ranges::equal(adopted.ref_lives, rebuilt.ref_lives,
            [](const auto & a, const auto & b)
            {
                return a.first == b.first && a.second.coverage.last_folded_ref_id == b.second.coverage.last_folded_ref_id;
            });
        const auto report = [&](std::string_view figure, const std::optional<uint64_t> & was, const std::optional<uint64_t> & is)
        {
            if (was && is && *was != *is)
                LOG_WARNING(logger,
                    "CAS GC rebuild: `{}` was {} in the adopted fold seal and is {} after the rebuild over the same ref logs",
                    figure, *was, *is);
        };
        const bool is_any_known = before.blobs_referenced || before.blob_references || before.blobs_referenced_payload_bytes
            || before.blob_references_payload_bytes || before.manifests_owned || before.manifests_owned_stored_bytes
            || before.inline_files || before.inline_payload_bytes;
        if (!is_same_cut)
        {
            if (is_any_known)
                LOG_INFO(logger,
                    "CAS GC rebuild: the figures of the adopted fold seal were not compared with the rebuilt ones: "
                    "the pool changed since that seal");
            return;
        }
        report("blobs_referenced", before.blobs_referenced, after.blobs_referenced);
        report("blob_references", before.blob_references, after.blob_references);
        report("blobs_referenced_payload_bytes", before.blobs_referenced_payload_bytes, after.blobs_referenced_payload_bytes);
        report("blob_references_payload_bytes", before.blob_references_payload_bytes, after.blob_references_payload_bytes);
        report("manifests_owned", before.manifests_owned, after.manifests_owned);
        report("manifests_owned_stored_bytes", before.manifests_owned_stored_bytes, after.manifests_owned_stored_bytes);
        report("inline_files", before.inline_files, after.inline_files);
        report("inline_payload_bytes", before.inline_payload_bytes, after.inline_payload_bytes);
    }
    catch (...)
    {
        logCurrentExceptionNoThrow(logger, "CAS GC rebuild: the drift of the pool sums is not logged");
    }
}

void Gc::reportSumsTransitions(const ComposedSums & composed, const PoolPayloadSums & parent, uint64_t generation) noexcept
{
    /// A group was known when this `Gc` last logged it so, or when the parent seal says so: another leader or a
    /// rebuild may have restored it since.
    const auto report = [&](std::string_view group, bool known, bool parent_known, bool & logged_known,
                            const std::optional<SumsUnknownCause> & cause)
    {
        chassert(known || cause);
        if (!known && (logged_known || parent_known))
            LOG_WARNING(logger,
                "CAS GC: the {} sums of the pool are unknown from generation {} on, cause `{}`; "
                "`SYSTEM CAS GC REBUILD FORCE` restores them",
                group, generation, cause ? sumsUnknownCauseName(*cause) : std::string_view());
        else if (known && (!logged_known || !parent_known))
            LOG_INFO(logger, "CAS GC: the {} sums of the pool are known again from generation {} on", group, generation);
        logged_known = known;
    };
    report("blob", isBlobSumsKnown(composed.sums), isBlobSumsKnown(parent), blob_sums_logged_known, composed.blob_cause);
    report("manifest", isManifestSumsKnown(composed.sums), isManifestSumsKnown(parent), manifest_sums_logged_known,
           composed.manifest_cause);
}

std::optional<Gc::StatisticsCandidate> Gc::writePoolStatistics(const FoldStatsShardInputs & shard_statistics,
    const std::optional<UInt128> & seal_checksum, AdoptedFold parent, const std::optional<UInt128> & parent_seal_checksum,
    AdoptedFold sealed, const PoolPayloadSums & sealed_sums, std::optional<FoldStatsHead> head)
{
    GcPhaseTimer t(phase_hooks, GcPhase::WritePoolStatistics);
    std::optional<StatisticsCandidate> candidate;
    uint64_t statistics_bytes = 0;
    bool parent_used = false;
    uint64_t shards_without_counts = store->poolConfig().gc_shards;
    /// Also runs while a stop unwinds this scope, where an escaping exception would end the process.
    const auto record_phase = [&]() noexcept
    {
        try
        {
            runStatisticsStepHookForTest(StatisticsStepForTest::PhaseMetrics);
            t.metric(GcKey::statistics_bytes, statistics_bytes);
            t.metric(GcKey::is_statistics_written, candidate && candidate->is_written ? 1 : 0);
            t.metric(GcKey::is_parent_statistics_loaded, parent_used ? 1 : 0);
            t.metric(GcKey::gc_shards_without_counts, shards_without_counts);
            t.metric(GcKey::is_blob_sums_known, isBlobSumsKnown(sealed_sums) ? 1 : 0);
            t.metric(GcKey::is_manifest_sums_known, isManifestSumsKnown(sealed_sums) ? 1 : 0);
        }
        catch (...)
        {
            reportStatisticsFailure("the counts of the phase row", "the row lacks them");
        }
    };
    SCOPE_EXIT({ record_phase(); });

    if (!head || !seal_checksum || shard_statistics.lost)
        return std::nullopt;

    /// Only the snapshot this leader holds continues the fold, and only while it describes the adopted seal: another
    /// leader may have folded since, and the pair alone repeats after a claim of a never-held lease. Without it the
    /// statistics start over: reading the parent object would add a request window before the commit.
    const FoldStats * parent_stats = parent_seal_checksum && held_statistics && held_statistics->is_complete
            && isBoundTo(held_statistics->head, parent.generation, parent.attempt, *parent_seal_checksum)
        ? &*held_statistics
        : nullptr;
    parent_used = parent_stats != nullptr;

    head->generation = sealed.generation;
    head->attempt = sealed.attempt;
    head->seal_checksum = *seal_checksum;
    head->blobs_referenced = sealed_sums.blobs_referenced;
    head->blob_references = sealed_sums.blob_references;
    head->blobs_referenced_payload_bytes = sealed_sums.blobs_referenced_payload_bytes;
    head->blob_references_payload_bytes = sealed_sums.blob_references_payload_bytes;
    head->manifests_owned = sealed_sums.manifests_owned;
    head->manifests_owned_stored_bytes = sealed_sums.manifests_owned_stored_bytes;
    head->inline_files = sealed_sums.inline_files;
    head->inline_payload_bytes = sealed_sums.inline_payload_bytes;
    FoldStats next;
    String body;
    if (!tryStatisticsStep("the encode", [&]
        {
            next = continueFrom(parent_stats, std::move(*head), shard_statistics.inputs);
            body = sealObject(FormatId::FoldStats, encodeFoldStats(next));
        }))
        return std::nullopt;
    statistics_bytes = body.size();
    shards_without_counts = std::count_if(next.shards.begin(), next.shards.end(),
        [](const FoldStatsShard & shard) { return !shard.blobs_referenced.has_value(); });
    candidate.emplace(StatisticsCandidate{.stats = std::move(next)});

    /// After the seal and before the deletes and the commit, so the commit adopts the object with the seal; a round
    /// that loses its commit leaves it under an attempt nobody adopts.
    tryStatisticsStep("the write", [&]
    {
        const String key = store->layout().foldStatsKey(sealed.generation, sealed.attempt);
        CasOperation op = store->openRequests().admit();
        WriteResult result = op.create(key, body, Retry::standard());
        if (const auto * conflict = std::get_if<Conflict>(&result))
        {
            const auto * occupant = std::get_if<Object>(&conflict->seen);
            if (!occupant || occupant->bytes != body)
                throw Exception(ErrorCodes::CORRUPTED_DATA, "another body occupies {} ({})", key,
                    detail::renderObservation(conflict->seen));
        }
        else
            orThrow(std::move(result), "CAS GC: the pool statistics write");
        candidate->is_written = true;
    });
    return candidate;
}

void Gc::adoptStatistics(std::optional<StatisticsCandidate> candidate) noexcept
{
    try
    {
        /// An unwritten candidate still continues the next fold from memory; a follower cannot read it, so it is not shown.
        if (candidate && candidate->is_written)
            pool_statistics.publish(candidate->stats.head);
        else
            pool_statistics.clear();
        if (candidate)
            held_statistics = std::move(candidate->stats);
        else
            held_statistics.reset();
    }
    catch (...)
    {
        held_statistics.reset();
        pool_statistics.clear();
        reportStatisticsFailure("the adoption of the statistics", "nothing is held or shown");
    }
}

void PoolStatisticsFollower::refresh(Pool & store, PoolStatisticsSlot & slot, AdoptedFoldSighting adopted) noexcept
{
    const AdoptedFold fold = adopted.fold;
    if (settled == fold || slot.holds(fold))
        return;
    try
    {
        std::optional<FoldStatsHead> shown;
        if (fold.generation != 0)
        {
            CasOperation op = store.openRequests().admit();
            /// The request engine does not check a stop before a first attempt.
            throwIfBackgroundStopped();
            const auto got = op.read(store.layout().foldStatsKey(fold.generation, fold.attempt), Retry::once());
            std::optional<FoldStats> stats;
            if (got)
            {
                try
                {
                    stats = decodeStatisticsOf(*got, fold);
                }
                catch (...)
                {
                    logStatisticsFailure("the decode of the adopted object", "it is not shown");
                }
            }
            if (stats)
            {
                throwIfBackgroundStopped();
                const auto seal = op.read(store.layout().foldSealKey(fold.generation, fold.attempt), Retry::once());
                if (seal && isBoundTo(stats->head, fold.generation, fold.attempt, foldSealChecksum(seal->bytes)))
                    shown = std::move(stats->head);
            }
        }
        if (slot.settleFollowed(std::move(shown), adopted.statistics_revision))
            settled = fold;
    }
    catch (...)
    {
        logStatisticsFailure("the read of the adopted object", "the older head stays");
    }
}

void Gc::throwIfStateMoved(CasOperation & op, const std::optional<Etag> & state_etag, const String & failure)
{
    if (!state_etag)
        return;
    std::optional<Meta> current;
    try
    {
        current = op.head(store->layout().gcStateKey(), Retry::standard());
    }
    catch (...)
    {
        /// Without an answer nothing shows a newer leader, so the caller's own error stands.
        try
        {
            LockMemoryExceptionInThread lock_memory_tracker(VariableContext::Global);
            tryLogCurrentException(logger, "CAS GC: could not read gc/state to tell a newer leader from corruption", LogsLevel::warning);
        }
        catch (...)   // NOLINT(bugprone-empty-catch)
        {
        }
        return;
    }
    if (current && sameVersion(current->etag, *state_etag))
        return;
    throw Exception(ErrorCodes::ABORTED,
        "CAS gc round: gc/state moved during the round ({}); {}; retry next round",
        current ? "another leader advanced it, observed " + current->etag.render() : String("the object is gone"), failure);
}

namespace
{

/// `Layout::parseRefObjectKey` for a key coming from a global `cas/ns/stream/` enumeration, with the one
/// refusal it can raise absorbed into the ordinary "unrecognized" answer.
///
/// A ref object naming no life (the un-incarnated shape) is the single malformed key the parser
/// REFUSES by name instead of classifying as debris, and both global enumerations run OUTSIDE the
/// fold's catch. Letting the refusal escape one of them would not merely lose a round: GC is the only
/// thing that could ever delete the key, so every future round would die on it too, with nothing able
/// to clear it. Absorbed here, the key stays in the enumeration's raw key list, unindexed, exactly
/// like every other malformed shape, and `groupRefKeys` raises it once inside the fold's catch --
/// louder than before (an anomaly plus `suppress_destructive`), and without the wedge.
///
/// Only `CORRUPTED_DATA` is absorbed: any other exception is a real failure of the enumeration itself.
std::optional<ParsedRefObjectKey> parseRefObjectKeyForEnumeration(const Layout & layout, const String & key)
{
    try
    {
        return layout.parseRefObjectKey(key);
    }
    catch (const Exception & e)
    {
        if (e.code() != ErrorCodes::CORRUPTED_DATA)
            throw;
        return std::nullopt;
    }
}

}

std::vector<NamespaceLifeId> Gc::discoverUniverse()
{
    /// One catalog GET replaces the pool-wide `LIST(cas/ns/stream/)` this used to run to
    /// discover WHICH namespaces exist. `Creating` entries are excluded -- no publication can
    /// exist while a namespace is still being created, so there is nothing here for a discovery path to
    /// walk; `Live` and `Removing` entries are both returned. `fromCatalogEntry` mints each life directly
    /// from the row that is its own authority for both fields, never from a listed key (which could name
    /// a DEAD incarnation of the same namespace name).
    ///
    /// The filter itself lives in `CasRefCatalog::liveUniverse` -- fsck's own
    /// reachability walk needed the identical catalog-authoritative set and is not this class, so the
    /// filter moved to where both can share it rather than grow a second copy that could disagree.
    CasOperation op = store->openRequests().admit();
    return CasRefCatalog::liveUniverse(op, store->layout());
}

bool Gc::rowDecisionDue(const GcState & state, uint64_t current_round)
{
    /// Retired-in-snapshot: the signal is read from the adopted fold seal's per-shard `condemned_summary` — ZERO
    /// backend I/O beyond the single seal read. A summary distilled from this generation's `RunMarker::Condemned`
    /// rows says, per shard, how many entries are `delete_pending` (`pending` or `standing`) and the oldest
    /// condemn round of a `candidate` (due once `condemn_round < current_round`).
    if (state.snap_generation == 0)
        return false;   /// fresh pool: nothing condemned yet, nothing to decide.

    /// FAIL-CLOSED: a missing / undecodable seal, or a summary that is not TOTAL over gc_shards, is
    /// corrupt GC bookkeeping — force a FOLD so the round's own fail-closed path surfaces it, never a
    /// silent defer (matching the fold's throw-on-missing-adopted-seal treatment).
    std::optional<Object> seal_bytes;
    try
    {
        CasOperation op = store->openRequests().admit();
        seal_bytes = op.read(store->layout().foldSealKey(state.snap_generation, state.snap_attempt), Retry::standard());
    }
    catch (...)
    {
        /// A read that failed for a killed query says nothing about the seal.
        if (queryStopRequested())
            throw;
        return true;
    }
    if (!seal_bytes)
        return true;
    std::optional<CasFoldSeal> seal;
    try
    {
        seal = decodeFoldSeal(seal_bytes->bytes, store->layout(), store->poolConfig().gc_shards, state.snap_generation);
    }
    catch (...)
    {
        return true;   /// undecodable seal => fail-closed force-fold
    }
    for (uint64_t shard = 0; shard < state.gc_shards; ++shard)
    {
        const auto it = seal->condemned_summary.find(shard);
        if (it == seal->condemned_summary.end())
            return true;   /// summary not total over gc_shards => fail-closed force-fold
        if (it->second.pending_total > 0 || it->second.oldest_nonpending_condemn_round < current_round)
            return true;
    }
    return false;
}

RefScanSummary Gc::enumerateRefPrefix(GcPhaseTimer * progress, const std::function<void()> & throw_if_stopped)
{
    /// One full enumeration of `cas/ns/stream/`: the raw keys, plus a lenient per-life index of the
    /// Log-kind ids among them. Lenient is deliberate — a malformed key is kept in `keys` and left
    /// unindexed, so the STRICT validation (and the round-abort it can raise) happens exactly once, in
    /// the fold's `groupRefKeys`. That holds for EVERY malformed shape: the one the parser refuses by
    /// name is absorbed per key by `parseRefObjectKeyForEnumeration`, which is what keeps this
    /// enumeration -- which runs before the fold, outside its catch -- unable to wedge the round.
    const Layout & layout = store->layout();
    CasOperation op = store->openRequests().admit();

    RefScanSummary scan;
    static constexpr size_t kListPageLimit = CasOperation::kCasListPageKeys;
    /// The page hook fires before a page's keys are walked, so it shows the pages walked before it.
    UInt64 pages_fetched = 0;
    const auto publish_walked = [&](UInt64 pages_walked)
    {
        if (progress && pages_walked > 0)
            progress->publish(pages_walked, std::nullopt, {{GcKey::ref_keys_listed, scan.keys.size()}});
    };
    const auto on_page_fetched = [&]
    {
        publish_walked(pages_fetched++);
    };
    op.forEachListedKey(layout.casRefsPrefix(), [&](const ListedKey & lk)
    {
        scan.keys.push_back(lk.key);
        const auto parsed = parseRefObjectKeyForEnumeration(layout, lk.key);
        if (parsed)
        {
            scan.listed_lives.insert(parsed->life_id);
            if (parsed->kind == RefObjectKind::Log)
            {
                scan.logs_by_life[parsed->life_id].insert(parsed->txn_id);
                RefTxnId & g = scan.max_log_by_life[parsed->life_id];
                if (g < parsed->txn_id)
                    g = parsed->txn_id;
            }
        }
        return true;
    }, Retry::standard(), kListPageLimit, on_page_fetched, throw_if_stopped);
    publish_walked(pages_fetched);
    return scan;
}

RoundInput Gc::listRefPrefix(const GcState & state, const std::optional<Etag> & state_etag, GcPhaseTimer * progress,
                             const std::function<void()> & throw_if_stopped)
{
    /// The round's ONE hint enumeration, followed by the parent coverage and authoritative catalog cut
    /// needed to build the DEFER/FOLD walk plan. The caller computes the DEFER signal from that frozen
    /// plan. A listed id absent from the later cut is dead, inert debris: it contributes no work and
    /// cannot force DEFER.
    RefScanSummary scan = enumerateRefPrefix(progress, throw_if_stopped);
    CasOperation op = store->openRequests().admit();
    const CasRefCatalog::Snapshot catalog_cut = CasRefCatalog::read(op, store->layout());
    /// TEST SEAM: see `setPostHotScanCatalogReadHookForTest`. Moved into a local before invoking (the
    /// same reason `create_namespace_step1_pre_read_hook_for_test` is swapped rather than called
    /// directly): a hook that reassigns the member from inside its own body would otherwise reassign
    /// the very `std::function` executing it.
    if (post_hot_scan_catalog_read_hook_for_test)
    {
        std::function<void()> hook_to_run;
        std::swap(hook_to_run, post_hot_scan_catalog_read_hook_for_test);
        hook_to_run();
    }
    if (round_point_hook_for_test)
        runRoundPointHookForTest(RoundPointForTest::AfterCatalogRead);
    catalog_cut.life_index.throwIfAmbiguous("CAS GC hot scan");
    store->reconcileRefCatalogCut(catalog_cut);

    const std::optional<CasFoldSeal> seal = readFoldSeal(state.snap_generation, state.snap_attempt);
    if (!seal && state.snap_generation > 0)
    {
        const String failure = fmt::format(
            "CAS GC hot scan: adopted fold seal (generation {}, attempt {}) is missing",
            state.snap_generation, state.snap_attempt);
        throwIfStateMoved(op, state_etag, failure);
        throw Exception(ErrorCodes::CORRUPTED_DATA, "{}", failure);
    }
    if (seal)
        scan.parent_ref_lives = seal->ref_lives;

    for (const NamespaceLifePhysicalId life_id : scan.listed_lives)
        if (!catalog_cut.life_index.resolve(life_id))
            ++scan.dead_life_debris;

    return RoundInput{std::move(scan), catalog_cut};
}

namespace
{

/// The owner changes of one manifest over the records after a fold cursor.
struct OwnerChange
{
    int64_t change = 0;
    bool removed = false;
    /// The fold holds on the removal of a committed owner whose body is absent; it skips that of a precommit.
    bool removed_committed = false;
    /// The kind of the owner at the cursor, from the first record after it naming the manifest; unset when that
    /// record adds the manifest.
    std::optional<RefOwnerKind> kind_at_cursor;
};

/// The owner changes of the records of `life` after `cursor`, read the way the fold reads them, through the end
/// `replayed` reached. `nullopt`, with `why` set, when that window cannot be read to the same end.
std::optional<std::map<ManifestId, OwnerChange>> ownerChangesAbove(
    CasOperation & op, const Layout & layout, const NamespaceLifeId & life, const RefTxnId & cursor,
    const RefCkpt & checkpoint, const RecoveryGrounding & grounding, const std::optional<RefTxnId> & replay_stop,
    const RecoveredRefTable & replayed, const std::function<void()> & throw_if_stopped, String & why)
{
    std::map<ManifestId, OwnerChange> changes;
    if (!checkpoint.life_epoch)
    {
        why = "the checkpoint names no life epoch";
        return std::nullopt;
    }
    /// No checkpoint token: the logs above the adopted cursor are never cleaned, so the walk needs no base check.
    RefChainOrigin origin{
        .first_key = RefTxnId{*checkpoint.life_epoch, 1},
        .open_transition = std::nullopt,
        .ckpt_token = std::nullopt,
        .confirm_base_after_end = false,
        .old_frontier = grounding.committed_through,
        .fixed_end = replay_stop};
    try
    {
        if (cursor != RefTxnId{})
        {
            const RefCursorResume resume
                = resolveRefCursorSuccessor(op, layout, life, cursor, checkpoint.checkpoint_snapshot_id);
            if (resume.kind == RefCursorResumeKind::Hold)
            {
                why = "no successor of the cursor is provable: " + resume.detail;
                return std::nullopt;
            }
            if (resume.kind == RefCursorResumeKind::Terminal)
            {
                if (replayed.end == RefChainEnd::Terminal && replayed.next_key == cursor)
                    return changes;
                why = "the record at the cursor is terminal, and the replay ended elsewhere";
                return std::nullopt;
            }
            origin.first_key = resume.next_key;
            origin.open_transition = resume.open_transition;
        }
        const RefChainWalk walk = walkRefChain(op, layout, life, origin, [&](RefLogTxn && txn, uint64_t)
        {
            throw_if_stopped();
            const RootNamespace ns{txn.ns};
            /// A promote or a move emits no edge, so the kind at the cursor comes from the operations.
            for (const RefOp & ref_op : txn.ops)
            {
                const std::optional<RefOwnerBinding> & binding = ref_op.old_binding ? ref_op.old_binding : ref_op.new_binding;
                if (ref_op.kind != RefOpKind::OwnerTransition || !binding)
                    continue;
                const auto [it, first] = changes.try_emplace(ManifestId{ns, binding->manifest_ref});
                if (first && ref_op.old_binding)
                    it->second.kind_at_cursor = ref_op.old_binding->kind;
            }
            for (const RefManifestEdge & edge : manifestEdgesOfTxn(txn))
            {
                OwnerChange & owner = changes[edge.manifest_id];
                owner.change += edge.change;
                if (edge.change < 0)
                {
                    owner.removed = true;
                    owner.removed_committed |= edge.owner_kind == RefOwnerKind::Committed;
                }
            }
            return true;
        });
        if (walk.end != replayed.end || walk.next_key != replayed.next_key)
        {
            why = fmt::format("the walk from the cursor ended at {}-{}, the replay at {}-{}",
                walk.next_key.writer_epoch, walk.next_key.ref_sequence,
                replayed.next_key.writer_epoch, replayed.next_key.ref_sequence);
            return std::nullopt;
        }
    }
    catch (const Exception & e)
    {
        /// A record in a newer format decodes after this server's upgrade, so it fails the rebuild instead.
        if (!isMalformedStoredRecordError(e) || e.code() == ErrorCodes::UNKNOWN_FORMAT_VERSION)
            throw;
        why = e.message();
        return std::nullopt;
    }
    return changes;
}

/// One manifest body the rebuild reads for a life.
struct OwnerRead
{
    enum class Role : uint8_t
    {
        /// An owner at the chain end: a body that cannot be read refuses the rebuild.
        Committed,
        Precommit,
        /// An owner a record after the cursor removed: the next fold reads this body for the removal.
        RemovedAfterCursor,
    };
    ManifestId id;
    String ref_name;
    Role role;
    /// Counted as an owner at the life's cut; otherwise the body is only checked.
    bool counted = true;
    RefOwnerKind kind_at_cut = RefOwnerKind::Committed;
};

/// The bodies a life's rebuild reads, in the order it reads them, so the read-ahead hints them in that order. Without
/// `window` it counts the owners at the chain end. With it, it counts the owners at the cursor and checks the bodies
/// the next fold reads for a committed owner or a removal; a precommit added after the cursor is the next fold's to
/// hold on.
std::vector<OwnerRead> planOwnerReads(const RefTableState & st, const RootNamespace & ns,
                                      const std::map<ManifestId, OwnerChange> * window,
                                      std::map<ManifestId, int64_t> owners_at_cursor)
{
    std::vector<OwnerRead> plan;
    std::set<ManifestId> planned;
    /// Takes one owner of `id` at the cursor; false when none is left there.
    const auto take_at_cursor = [&](const ManifestId & id)
    {
        if (!window)
            return true;
        const auto it = owners_at_cursor.find(id);
        if (it == owners_at_cursor.end() || it->second <= 0)
            return false;
        --it->second;
        return true;
    };
    const auto kind_at_cut = [&](const ManifestId & id, RefOwnerKind kind_at_end)
    {
        if (window)
            if (const auto it = window->find(id); it != window->end() && it->second.kind_at_cursor)
                return *it->second.kind_at_cursor;
        return kind_at_end;
    };
    for (const auto [ref_name, owner] : st.getCommitted())
    {
        const ManifestId id{ns, owner.manifest_ref};
        const bool counted = take_at_cursor(id);
        plan.push_back(OwnerRead{.id = id, .ref_name = String(ref_name), .role = OwnerRead::Role::Committed,
                                 .counted = counted, .kind_at_cut = kind_at_cut(id, RefOwnerKind::Committed)});
        planned.insert(id);
    }
    for (const auto & [ref_name, manifest_ref] : st.getPrecommits())
    {
        const ManifestId id{ns, manifest_ref};
        if (!take_at_cursor(id))
            continue;
        plan.push_back(OwnerRead{.id = id, .ref_name = ref_name, .role = OwnerRead::Role::Precommit,
                                 .counted = true, .kind_at_cut = RefOwnerKind::Precommit});
        planned.insert(id);
    }
    if (!window)
        return plan;
    for (const auto & [id, change] : *window)
    {
        if (!change.removed || planned.contains(id))
            continue;
        plan.push_back(OwnerRead{.id = id, .ref_name = {}, .role = OwnerRead::Role::RemovedAfterCursor,
                                 .counted = owners_at_cursor.at(id) > 0, .kind_at_cut = kind_at_cut(id, RefOwnerKind::Committed)});
    }
    return plan;
}

}

RebuildReport Gc::runRebuildRound(bool force, std::function<void()> on_lease_acquired, RoundReport * progress,
                                  const String & round_attempt_id)
{
    RoundReport local_report;
    const RebuildAsRound as_round{
        .on_lease_acquired = std::move(on_lease_acquired),
        .progress = progress ? progress : &local_report,
        .round_attempt_id = round_attempt_id};
    *as_round.progress = RoundReport{};
    round_stop_observed = false;
    return rebuildBaselineGuarded(force, as_round);
}

RebuildReport Gc::rebuildBaselineGuarded(bool force, const RebuildAsRound & as_round)
{
    phase_hooks.round_kind = GcRoundKind::Rebuild;
    std::optional<String> state_decode_error;
    /// A read-ahead worker can end with the store's error after the scheduler asked to stop; the round is still stopped.
    const auto latch_stop = [this]
    {
        if (stop_signal && stop_signal())
            round_stop_observed = true;
    };
    try
    {
        return rebuildBaselineBody(force, state_decode_error, as_round);
    }
    catch (Exception & e)
    {
        latch_stop();
        if (state_decode_error && e.message().find(*state_decode_error) == String::npos)
            e.addMessage("gc/state did not decode: {}", *state_decode_error);
        throw;
    }
    catch (...)
    {
        latch_stop();
        throw;
    }
}

RebuildReport Gc::rebuildBaselineBody(bool force, std::optional<String> & state_decode_error,
                                          const RebuildAsRound & as_round)
{
    /// The `gc/state` disaster-recovery command.
    /// DRY: the engine is the round's own bricks — one catalog cut for the universe,
    /// foldManifestEdges(+1) for edge emission, foldDeltasIntoGeneration with EMPTY priors
    /// (attempt-iterated for O(budget) memory), computeHeartbeatFloor for the round mint.
    /// Writes ONLY the GC plane; namespace streams/state, manifests, and blobs are read-only inputs;
    /// the rebuild never deletes them.
    RebuildReport rep;
    rep.is_forced = force;
    const auto throw_if_round_stopped = [this]
    {
        if (!stop_signal || !stop_signal())
            return;
        round_stop_observed = true;
        throw Exception(ErrorCodes::ABORTED, "CAS GC rebuild stopped by its scheduler; nothing was committed");
    };
    /// The scheduler's stop and an owner's stop end the round at the same points, through these two.
    /// A scheduler stop is latched where it is seen: a `START` may withdraw the signal before the throw re-reads it.
    const auto may_continue = [&]
    {
        if (stop_signal && stop_signal())
        {
            round_stop_observed = true;
            return false;
        }
        return !backgroundStopRequested();
    };
    const auto throw_why_stopped = [&]
    {
        throw_if_round_stopped();
        throwIfBackgroundStopped();
        throw Exception(ErrorCodes::ABORTED, "CAS GC rebuild stopped; nothing was committed");
    };
    const auto throw_unless_may_continue = [&]
    {
        if (!may_continue())
            throw_why_stopped();
    };
    CasOperation op = store->openRequests().admit();
    const Layout & layout = store->layout();
    /// The fold's read-ahead: checkpoints and the owned manifests of one life are hinted before they are taken in
    /// order. At most `reads.window()` bodies are pending. No ref log is hinted.
    /// Declared before `reads`: its workers evaluate a copy of this owner's check until the destructor of `reads` joins them.
    /// The scheduler's stop ends a retry in the reads before the lease and in the reconstruction, never in the lease write.
    std::optional<OwnerScope> scheduler_owner;
    GcReadAhead reads(op, store->openRequests(), *io_pool, store->poolConfig().gc_io_concurrency);

    /// The prior seal, when `gc/state` claims one. It is the ONLY place holds live, so the rebuild
    /// either reads it and carries forward every hold its replay does not pass, or refuses (see the refusal below).
    std::optional<CasFoldSeal> prior_seal;
    /// False when the prior seal is only the newest listed one, which may be an attempt `gc/state` never adopted.
    bool prior_seal_is_adopted = false;
    uint64_t adopted_seal_attempt = 0;
    /// `gc/state` decoded before the lease step. Only a lost state numbers the generation above the listed ones.
    bool state_readable = false;
    /// No lease exists: `gc/state` does not decode, or is absent on a pool with GC history. The round then writes
    /// `gc/state` only at its commit, conditional on `lost_state_token` (a create when absent), so a stopped round
    /// leaves the lost state in place and every regular round keeps failing on it.
    bool without_lease = false;
    std::optional<Etag> lost_state_token;
    if (stop_signal)
        scheduler_owner.emplace(OwnerScope::background(throw_if_round_stopped));
    /// `readFoldSeal` with the read outside the `catch`: only bytes that were read and do not decode make the seal
    /// undecodable. A failed read and a seal in a newer format propagate unchanged, as a rerun can succeed.
    const auto read_prior_seal = [&](uint64_t seal_generation, uint64_t seal_attempt,
                                     const std::function<String(const String &)> & undecodable) -> std::optional<CasFoldSeal>
    {
        CasOperation seal_op = store->openRequests().admit();
        const auto got = seal_op.read(layout.foldSealKey(seal_generation, seal_attempt), Retry::standard());
        if (!got)
            return std::nullopt;
        try
        {
            return decodeFoldSeal(got->bytes, layout, store->poolConfig().gc_shards, seal_generation);
        }
        catch (const Exception & e)
        {
            rethrowIfStoppedOwnersFailure();
            if (!isMalformedStoredRecordError(e) || e.code() == ErrorCodes::UNKNOWN_FORMAT_VERSION)
                throw;
            throw Exception(ErrorCodes::CORRUPTED_DATA, "{}", undecodable(e.message()));
        }
    };
    {
        const auto got = op.read(layout.gcStateKey(), Retry::standard());
        /// The state's own decode stays inside its own try: an undecodable `gc/state` IS scenario (а),
        /// the disaster this command exists for. The prior-seal refusal below must NOT be swallowed by
        /// that catch, so the seal is read outside it.
        std::optional<GcState> decoded;
        if (got)
        {
            try
            {
                decoded = decodeGcState(got->bytes);
            }
            catch (const Exception & e)
            {
                /// Only undecodable bytes are scenario (а); a newer format version or a stopped owner is not.
                rethrowIfStoppedOwnersFailure();
                if (!isMalformedStoredRecordError(e) || e.code() == ErrorCodes::UNKNOWN_FORMAT_VERSION)
                    throw;
                state_decode_error = e.message();
                rep.state_decode_error = e.message();
                LOG_WARNING(logger, "CAS GC rebuild: the GC state object '{}' does not decode: {}", layout.gcStateKey(), e.message());
                without_lease = true;
                lost_state_token = got->etag;
            }
        }
        else
        {
            /// A lease this `Gc` observed is gone with the state, so the lease step would refuse it as vanished on every
            /// attempt. The round then runs without a lease, as over GC history, and creates the state at its commit.
            without_lease = has_observation || gcGenerationsListed(op, layout);
        }
        if (decoded && decoded->header_generation < G_BLOB_INTENTS)
            throw Exception(ErrorCodes::UNKNOWN_FORMAT_VERSION, "gc/state is at generation {} in a generation 4 pool",
                decoded->header_generation);
        if (decoded)
        {
            const GcState & st = *decoded;
            state_readable = true;
            if (st.snap_generation > 0)
            {
                /// THE REFUSAL. The prior seal is where every hold lives, and a rebuild
                /// rewrites coverage from owner state -- so with no readable seal it would hand back a
                /// baseline that LOOKS proven while silently discarding holds it cannot even enumerate.
                /// The alternative, a "pool-wide hold" on the rebuilt baseline, is not representable:
                /// every hold names a position the fold must fold THROUGH, and a pool-wide one would
                /// need an invented position nothing could ever resolve. So the honest branch is the
                /// already-safe one -- refuse, and name pool recreation. FORCE does not buy past this:
                /// force means "rebuild deliberately", never "drop the holds". It THROWS rather than
                /// returning `rep.refusal` because, unlike every other refusal here, no flag and no
                /// retry makes it succeed.
                std::optional<CasFoldSeal> seal = read_prior_seal(st.snap_generation, st.snap_attempt,
                    [&](const String & error)
                    {
                        return fmt::format(
                            "CAS GC rebuild: the prior fold seal (generation {}, attempt {}) is UNDECODABLE "
                            "({}), so the holds it carries cannot be read. A rebuild that dropped them would "
                            "bless a baseline whose frontier is unproven. GC refuses to rebuild; this pool "
                            "must be recreated.",
                            st.snap_generation, st.snap_attempt, error);
                    });
                if (!seal)
                    throw Exception(ErrorCodes::CORRUPTED_DATA,
                        "CAS GC rebuild: the prior fold seal (generation {}, attempt {}) is MISSING under "
                        "a gc/state that claims it, so the holds it carries cannot be read. A rebuild "
                        "that dropped them would bless a baseline whose frontier is unproven. GC refuses "
                        "to rebuild; this pool must be recreated.",
                        st.snap_generation, st.snap_attempt);
                prior_seal = std::move(seal);
                prior_seal_is_adopted = true;
                rep.adopted_seal_generation = st.snap_generation;
                adopted_seal_attempt = st.snap_attempt;
            }
        }

        /// NO ADOPTED BASELINE IS NAMED: `gc/state` is absent, undecodable, or sits at generation 0.
        /// The holds live in the SEAL, not in the pointer to it, so stopping here would make losing the
        /// pointer -- the LESSER corruption -- produce a hold-free baseline, while an unreadable seal
        /// refuses. That asymmetry is inverted, and it matters because holds are not re-derivable:
        /// `WitnessDisappeared` names a record that is gone, so the next walk reads a clean frontier
        /// and hands the namespace exactly the proof the hold exists to deny.
        ///
        /// So find the newest fold seal OBJECT by enumeration and carry ITS holds. This keeps the
        /// pool's disaster recovery intact -- losing `gc/state` on a lived-in pool is the scenario this
        /// command exists for -- while making a hold-free baseline over a pool that had holds
        /// unreachable.
        ///
        /// An unadopted deposed-leader attempt can be the newest object, and carrying its holds
        /// over-holds RATHER THAN under-holds -- but that claim needs its qualifier, because it is not
        /// universal. It holds outside the lying-store corner. The exception is a deposed attempt that
        /// FOLDED THROUGH a position on a read that was transient: its seal records the hold as
        /// cleared, the adopted leader's seal still holds it, and adopting the deposed one loses that
        /// hold. Bounded by the refusal above (a seal above the listing's maximum refuses outright) and
        /// by the fact that both attempts walked the same cursor state.
        if (!decoded || decoded->snap_generation == 0)
        {
            /// A readable generation-0 state adopted no fold, so an unsealed generation is debris of an interrupted
            /// first round or rebuild; a regular round folds over it the same way.
            const auto newest = newestFoldSealRef(/*unsealed_generations_are_debris=*/without_lease || decoded.has_value(),
                                                  throw_unless_may_continue);
            /// Absent here is the VIRGIN verdict, and it is the one path left on which a durable hold
            /// can still be dropped without anything failing, so the `ReplayOwners` phase reports it as
            /// `is_baseline_absent`: the clean slate was inferred rather than proved.
            rep.virgin_by_enumeration = !newest.has_value();
            if (newest)
            {
                std::optional<CasFoldSeal> seal = read_prior_seal(newest->first, newest->second,
                    [&](const String & error)
                    {
                        return fmt::format(
                            "CAS GC rebuild: gc/state names no adopted baseline and the newest fold seal "
                            "(generation {}, attempt {}) is UNDECODABLE ({}), so the holds this pool carries "
                            "cannot be read. A rebuild that dropped them would bless a baseline whose "
                            "frontier is unproven. GC refuses to rebuild; this pool must be recreated.",
                            newest->first, newest->second, error);
                    });
                if (!seal)
                    throw Exception(ErrorCodes::CORRUPTED_DATA,
                        "CAS GC rebuild: gc/state names no adopted baseline and the newest fold seal "
                        "(generation {}, attempt {}) vanished between the enumeration and the read, so "
                        "the holds this pool carries cannot be read. GC refuses to rebuild; this pool "
                        "must be recreated.",
                        newest->first, newest->second);
                prior_seal = std::move(seal);
                rep.adopted_seal_generation = newest->first;
            }
            /// else: no fold seal object anywhere. That is the ONE proof that dropping nothing is safe
            /// -- a pool that never sealed a baseline has no hold to lose.
        }
    }
    scheduler_owner.reset();
    /// Checked when the round runs, not only when it was queued: the state may have become readable since.
    if (state_readable && !force)
    {
        rep.refusal = "gc/state is readable; FORCE replaces a readable baseline";
        rep.is_refused_before_lease = true;
        return rep;
    }

    /// Lease: single leader vs regular rounds and other rebuilds. On an absent state with no GC history this CREATES
    /// a lease-bearing bootstrap body whose token anchors our final CAS. allow_steal=false: a rebuild
    /// never takes the lease from a live holder; dead-incumbent recovery stays the scheduler loop's job.
    GcState state;
    std::optional<Etag> state_etag;
    if (without_lease)
    {
        state.gc_shards = store->poolConfig().gc_shards;
    }
    else
    {
        bool lease_held = false;
        {
            GcPhaseTimer t(phase_hooks, GcPhase::AcquireLease);
            lease_held = acquireOrRenewLease(state, state_etag, /*allow_steal=*/false);
        }
        if (!lease_held)
        {
            rep.is_lease_held_elsewhere = true;
            rep.refusal = "another GC leader holds the lease";
            return rep;
        }
        /// The seal was read before the lease. A round that committed in between deleted the manifests its fold
        /// released, so a life rebuilt at a cursor of the older seal would hold on them at the next fold.
        if (prior_seal_is_adopted
            && (state.snap_generation != rep.adopted_seal_generation || state.snap_attempt != adopted_seal_attempt))
            throwCasRequestRetryLater("CAS GC rebuild: a GC round committed after the rebuild read the adopted fold seal; "
                                      "nothing was committed");
    }
    RoundReport & round_report = *as_round.progress;
    const auto lease_acquired = [&]
    {
        round_report.acquired_lease = true;
        if (as_round.on_lease_acquired)
            as_round.on_lease_acquired();
    };
    if (!without_lease)
        lease_acquired();

    /// Healthy `FORCE REBUILD` shares the same parent-authorized barrier as an ordinary round. A
    /// damaged-state rebuild has no adopted parent (`snap_generation == 0`) and the barrier performs
    /// zero catalog mutations. Only after that distinction is resolved do we complete the hot LIST and
    /// take the sole fresh work cut.
    /// The scheduler owns the reconstruction as a background owner: a retry inside it ends at the scheduler's stop.
    if (stop_signal)
        scheduler_owner.emplace(OwnerScope::background(throw_if_round_stopped));
    {
        GcPhaseTimer t(phase_hooks, GcPhase::ReconcileNamespaceCatalog);
        uint64_t completed_erases = 0;
        uint64_t cancelled_creating = 0;
        SCOPE_EXIT({ recordReconcileMetrics(t, completed_erases, cancelled_creating); });
        const CatalogLifecycleReconcileResult drain_result
            = drainCompletedRemoving(state, state_etag, completed_erases, cancelled_creating);
        if (drain_result.authority_status != AuthorityStatus::Authoritative
            || drain_result.catalog_resolution != CatalogResolution::DrainComplete)
            throwCasRequestRetryLater("CAS GC rebuild lost authority before the catalog settled");
    }
    throw_unless_may_continue();
    /// Held in an `optional`, so the long owner replay below is not reindented; `reset` emits its row.
    std::optional<GcPhaseTimer> replay_timer;
    replay_timer.emplace(phase_hooks, GcPhase::ReplayOwners);
    /// Known before the replay, so a rebuild that refuses or throws inside it still reports them.
    if (rep.adopted_seal_generation)
        replay_timer->metric(GcKey::adopted_seal_generation, rep.adopted_seal_generation);
    replay_timer->metric(GcKey::is_forced, force);
    replay_timer->metric(GcKey::is_baseline_absent, rep.virgin_by_enumeration);
    const RefScanSummary rebuild_ref_scan = enumerateRefPrefix(nullptr, throw_unless_may_continue);
    const CasRefCatalog::Snapshot rebuild_work_catalog_cut = CasRefCatalog::read(op, layout);

    RefScanSummary rebuild_round_scan = rebuild_ref_scan;
    if (prior_seal)
        rebuild_round_scan.parent_ref_lives = prior_seal->ref_lives;
    const RefPlan rebuild_walk_plan = buildRefWalkPlan(
        RoundInput{std::move(rebuild_round_scan), rebuild_work_catalog_cut});
    const std::vector<NamespaceLifeId> rebuild_walk_universe = rebuild_walk_plan.lives();
    /// The exact checkpoint sample is paired with the same frozen catalog cut that chose the rebuild
    /// universe. `recoverRefTableDetailedFromAuthority` deliberately has no internal catalog or
    /// checkpoint read: a later cut could admit a different life or frontier than the one every other
    /// part of this rebuild is using.
    const CheckpointWitnesses rebuild_checkpoints
        = readCheckpointWitnesses(reads, {}, rebuild_walk_plan.catalogCut(), throw_unless_may_continue);
    throw_unless_may_continue();

    /// The listed generations are a floor for the round number.
    uint64_t max_gen = state.snap_generation;
    {
        const String gen_prefix = layout.gcGenPrefix(0);
        const String top = gen_prefix.substr(0, gen_prefix.size() - 2);   /// ".../gc/gen/"
        op.forEachListedKey(top, [&](const ListedKey & k)
        {
            if (const std::optional<uint64_t> listed = layout.generationOfGcGenKey(k.key))
                max_gen = std::max(max_gen, *listed);
            return true;
        }, Retry::standard(), CasOperation::kCasListPageKeys, {}, throw_unless_may_continue);
    }
    throw_unless_may_continue();
    /// Generation: `snap_generation + 1`, as a regular fold, over a readable state that adopted a fold. Otherwise
    /// above every listed generation: a generation-0 state over a pool with history was minted again over debris of
    /// the lost era. Attempts come from the lease, below.
    const uint64_t generation = state_readable && state.snap_generation > 0 ? state.snap_generation + 1 : max_gen + 1;
    const uint64_t budget = rebuild_edge_budget_override ? rebuild_edge_budget_override
                                                         : store->poolConfig().rebuild_edge_budget;

    /// Per-gc-shard iterated fold state: each flush folds with the previous flush's runs as priors; the LAST
    /// flush's runs go into the seal.
    const uint64_t gc_shards = state.gc_shards ? state.gc_shards : store->poolConfig().gc_shards;
    rep.gc_shards = gc_shards;
    std::vector<std::vector<BlobDelta>> buckets(gc_shards);
    std::vector<std::vector<RunRef>> prior_runs(gc_shards);
    std::vector<bool> shard_flushed(gc_shards, false);
    /// Each flush runs under a `seq` this round reserved by renewing the lease, as a regular fold runs under its
    /// own. `seq` never goes back, so no later round mints the `(generation, attempt)` of a run this round wrote
    /// and did not commit. Without a lease the flushes count from 1: the generation is above every listed one,
    /// and no regular round writes under `gc/gen/` while `gc/state` is lost, as its lease step throws first.
    /// Two servers that rebuild a lost state at once mint the same `(generation, attempt)`. The slower one fails with
    /// `CORRUPTED_DATA` on divergent bytes; with byte-equal seals, the statistics object a follower reads can be the
    /// loser's, as it is created once per attempt. Accepted for this operator-run recovery: run it on one server.
    uint64_t attempts_without_lease = 0;
    const auto reserve_attempt = [&]() -> uint64_t
    {
        if (without_lease)
            return ++attempts_without_lease;
        if (!acquireOrRenewLease(state, state_etag, /*allow_steal=*/false))
            throwCasRequestRetryLater("CAS GC rebuild lost the GC lease to another leader; nothing was committed");
        return state.lease.seq;
    };
    /// The counts of the last flush of each shard: it merged every earlier flush, so they are the shard's.
    std::vector<RetiredMergeResult> shard_counts(gc_shards);
    /// Absolute figures: the byte and count deltas of every flush add up to the pool's, as the rounds' do over a parent of zero.
    std::optional<BlobSumsDelta> rebuild_blob_sums = BlobSumsDelta{};
    std::optional<ManifestSumsDelta> rebuild_manifest_sums = ManifestSumsDelta{};
    /// The fold is EDGE-ONLY here: a rebuild condemns nothing, so no head source and no create hook is
    /// supplied. Its prior runs are its own earlier flushes, which hold no row, so no blob reaches the intent
    /// rules -- this call is `foldDeltasIntoGeneration`'s pure edge form.
    auto flush_shard = [&](uint64_t shard)
    {
        if (buckets[shard].empty())
            return;
        throw_unless_may_continue();
        /// No applied-delta ledger either: the rebuild derives edges from owner state, not from ref transactions.
        shard_counts[shard] = RetiredMergeResult{};
        RunRef run = foldDeltasIntoGeneration(op, layout, prior_runs[shard],
                                              AdoptedRunContext{.gc_shards = gc_shards, .parent_round = state.round,
                                                                .summary = CondemnedSummary{}},
                                              generation, reserve_attempt(), shard, std::move(buckets[shard]),
                                              ShardFoldOptions{.out_retired = &shard_counts[shard],
                                                               .throw_if_stopped = throw_unless_may_continue});
        if (rebuild_blob_sums
            && !tryStatisticsStep("the blob sums of a shard", [&]
            {
                runStatisticsStepHookForTest(StatisticsStepForTest::SealSums);
                rebuild_blob_sums->addShard(shard_counts[shard]);
            }))
            rebuild_blob_sums.reset();
        buckets[shard].clear();
        prior_runs[shard] = {std::move(run)};
        shard_flushed[shard] = true;
    };
    auto route_deltas = [&](std::vector<BlobDelta> & deltas)
    {
        rep.edges += deltas.size();
        for (BlobDelta & d : deltas)
        {
            const uint64_t shard = blobShard(d.ref, gc_shards);
            buckets[shard].push_back(std::move(d));
            if (buckets[shard].size() >= budget)
                flush_shard(shard);
        }
        deltas.clear();
    };

    /// `rebuild_walk_plan` was frozen immediately after the completed hot LIST and sole fresh catalog
    /// cut. Listed ids absent from that later cut are inert dead-life debris and cannot mint work or
    /// refuse reconstruction.
    std::set<String> seen_ns;
    CasFoldSeal seal;
    seal.generation = generation;
    seal.parent_generation = state.snap_generation;
    seal.ref_lives = rebuild_walk_plan.successorFoldStates();
    std::map<ManifestId, Etag> mf_cleanup_unused;
    uint64_t namespaces_held = 0;
    uint64_t lives_replayed = 0;

    for (const NamespaceLifeId & life : rebuild_walk_universe)
    {
        throw_unless_may_continue();
        replay_timer->publish(lives_replayed++, rebuild_walk_universe.size());
        const RootNamespace & ns = life.ns;
        seen_ns.insert(ns.string());

        /// Recover from the exact catalog row and exact checkpoint paired with this plan, never from a stream LIST.
        const auto entry_it = std::lower_bound(
            rebuild_walk_plan.catalogCut().catalog.entries.begin(), rebuild_walk_plan.catalogCut().catalog.entries.end(), ns,
            [](const CatalogEntry & entry, const RootNamespace & needle) { return entry.ns < needle; });
        chassert(entry_it != rebuild_walk_plan.catalogCut().catalog.entries.end());
        chassert(entry_it->ns == ns);
        chassert(entry_it->incarnation == life.incarnation);
        if (const auto bad_checkpoint = rebuild_checkpoints.undecodable.find(ns.string());
            bad_checkpoint != rebuild_checkpoints.undecodable.end())
            throw Exception(ErrorCodes::CORRUPTED_DATA,
                "CAS GC rebuild: catalog life {} has an undecodable checkpoint: {}", ns.string(), bad_checkpoint->second);
        std::optional<CkptSample> checkpoint;
        if (const auto checkpoint_it = rebuild_checkpoints.recovery_checkpoints.find(ns.string());
            checkpoint_it != rebuild_checkpoints.recovery_checkpoints.end())
            checkpoint = checkpoint_it->second;
        std::vector<RefTxnId> listed_logs;
        if (const auto listed = rebuild_walk_plan.refScan().logs_by_life.find(life.incarnation);
            listed != rebuild_walk_plan.refScan().logs_by_life.end())
            listed_logs.assign(listed->second.begin(), listed->second.end());
        /// A snapshot published during the replay moves `_ckpt`: only this life is read again. The catalog row stays the
        /// one of the frozen cut, which chose this life.
        std::optional<RecoveredRefTable> recovered;
        std::optional<RecoveryGrounding> replay_grounding;
        std::optional<RefTxnId> replay_stop;
        for (size_t restarts = 0;; ++restarts)
        {
            /// The replay ends at the key `planRefStops` reads absent, as a regular round's walk does, so a writer that
            /// appends as fast as the replay reads cannot keep it going. The next round folds the records after it.
            const RecoveryGrounding grounding = chooseRecoveryGrounding(
                *entry_it, checkpoint ? std::optional<RefCkpt>{checkpoint->ckpt} : std::nullopt);
            RetainedRefBodies planned_bodies(ref_plan_retained_bytes);
            uint64_t planning_absent_reads = 0;
            const std::optional<RefStopPlan> end_plan = planRefStops(reads, layout, life, *grounding.walk_from,
                RefLifeHint{.logs = listed_logs}, planned_bodies, planning_absent_reads, [&] { return !may_continue(); },
                /*max_crossings=*/std::numeric_limits<uint64_t>::max());
            /// Epoch crossings are not capped: a writer that opens epochs faster than this reads them keeps the
            /// planning of this life going, and regular rounds wait. Only a stop or a shutdown ends it.
            if (!end_plan)
                throw_why_stopped();
            RetainedRefBodiesReader planned_reader(op, planned_bodies);
            BoundedRefRecovery recovery = recoverRefTableDetailedFromAuthorityBounded(
                op, layout, *entry_it, checkpoint, &planned_reader, may_continue, end_plan->stop);
            if (recovery.end == BoundedRefRecovery::End::Stopped)
                throw_why_stopped();
            if (recovery.end == BoundedRefRecovery::End::Recovered)
            {
                recovered = std::move(recovery.table);
                replay_grounding = grounding;
                replay_stop = end_plan->stop;
                break;
            }
            if (restarts == kRefReadOnlyRecoveryMaxRestarts)
                throwCasRequestRetryLater(fmt::format(
                    "CAS GC rebuild: the checkpoint of namespace '{}' moved {} times while its ref chain was read; "
                    "nothing was committed", ns.string(), restarts + 1));
            checkpoint = readCkpt(op, layout, life);
            if (!checkpoint)
                throwCasRequestRetryLater("CAS GC rebuild: the checkpoint of namespace '" + ns.string()
                    + "' vanished while its ref chain was read; nothing was committed");
        }
        const RefTableState & st = recovered->state;
        RefLifeFoldState & row = seal.ref_lives.at(life.incarnation);

        /// An unheld life of the adopted seal is rebuilt at its adopted cursor: the owners there are the owners at the
        /// chain end minus the changes after the cursor. Its row stays, so the next fold applies those changes, and
        /// its removals reach the blobs and manifests as they would without the rebuild. A seal found by enumeration
        /// may have cursors below the adopted ones, and a held life must be resolved here, so both keep the chain end.
        std::optional<std::map<ManifestId, OwnerChange>> window;
        std::map<ManifestId, int64_t> owners_at_cursor;
        const auto rebuild_at_chain_end = [&](const String & why)
        {
            LOG_WARNING(logger, "CAS GC rebuild: namespace '{}' is rebuilt at the end of its ref chain, so the parts "
                "removed after its fold cursor {}-{} are not reclaimed: {}", ns.string(),
                row.coverage.last_folded_ref_id.writer_epoch, row.coverage.last_folded_ref_id.ref_sequence, why);
            window.reset();
            owners_at_cursor.clear();
        };
        if (prior_seal_is_adopted && !row.coverage.hold)
        {
            String why = checkpoint ? "" : "the life has no checkpoint";
            if (checkpoint)
                window = ownerChangesAbove(op, layout, life, row.coverage.last_folded_ref_id, checkpoint->ckpt,
                                           *replay_grounding, replay_stop, *recovered, throw_unless_may_continue, why);
            if (window)
            {
                for (const auto [ref_name, owner] : st.getCommitted())
                    ++owners_at_cursor[ManifestId{ns, owner.manifest_ref}];
                for (const auto & [ref_name, manifest_ref] : st.getPrecommits())
                    ++owners_at_cursor[ManifestId{ns, manifest_ref}];
                for (const auto & [id, owner] : *window)
                {
                    int64_t & count = owners_at_cursor[id];
                    count -= owner.change;
                    /// The ref table admits one owner per manifest, so this is defensive: a removed manifest is read once,
                    /// and a second owner at the cursor would go uncounted.
                    if ((count < 0 || count > 1) && why.empty())
                        why = fmt::format("manifest {} has {} owners at the cursor", layout.manifestKey(id), count);
                }
            }
            if (!why.empty())
                rebuild_at_chain_end(why);
        }
        else if (prior_seal && prior_seal->ref_lives.contains(life.incarnation)
                 && row.coverage.last_folded_ref_id < st.getGreatestApplied())
            rebuild_at_chain_end(prior_seal_is_adopted
                ? "the last fold held the table"
                : "gc/state adopts no fold seal, so the cursor is that of the newest fold seal found by listing");

        RefCoverage cov;
        cov.classification = CoverageClass::Folded;   /// unless the prior seal's hold is carried below
        cov.last_folded_ref_id = st.getGreatestApplied();

        std::vector<BlobDelta> deltas;
        ManifestSumsDelta namespace_sums;
        const uint64_t committed_refs_before = rep.committed_refs;
        const uint64_t live_precommits_before = rep.live_precommits;
        /// At most twice: a body the next fold would hold or throw on sends the life from its cursor to the chain end.
        while (true)
        {
            const std::vector<OwnerRead> owner_reads
                = planOwnerReads(st, ns, window ? &*window : nullptr, std::move(owners_at_cursor));
            size_t next_owned_hint = 0;
            const auto hint_owned = [&]
            {
                while (next_owned_hint < owner_reads.size() && reads.pending() < reads.window())
                    reads.hintRead(layout.manifestKey(owner_reads[next_owned_hint++].id), ReadFamily::Manifest);
            };
            String unusable;
            size_t taken = 0;
            while (taken < owner_reads.size() && unusable.empty())
            {
                const OwnerRead & owner = owner_reads[taken++];
                throw_unless_may_continue();
                hint_owned();
                std::vector<BlobDelta> checked_only;
                std::optional<ManifestFigures> figures;
                /// Read outside the `try`: an error of the read says nothing about the bytes.
                const auto got = reads.takeRead(layout.manifestKey(owner.id), ReadFamily::Manifest);
                if (got)
                {
                    std::optional<PartManifest> body;
                    try
                    {
                        body = decodeFoldedManifest(owner.id, *got);
                    }
                    catch (const Exception & e)
                    {
                        /// The rebuild is the recovery command: a body that can never decode must not make it fail forever.
                        /// A body in a newer format decodes after this server's upgrade, so it fails the rebuild instead.
                        if (owner.role != OwnerRead::Role::RemovedAfterCursor || !isMalformedStoredRecordError(e)
                            || e.code() == ErrorCodes::UNKNOWN_FORMAT_VERSION)
                            throw;
                        unusable = fmt::format("the manifest {} of a part removed after the cursor does not decode: {}",
                                               layout.manifestKey(owner.id), e.message());
                        break;
                    }
                    /// Outside the `try`: the algorithm admission check may read the pool meta, and its error says
                    /// nothing about the bytes.
                    figures = foldDecodedManifest(owner.id, *got, *body, +1, owner.counted ? deltas : checked_only,
                                                  mf_cleanup_unused, /*txn_ordinal=*/0);
                }
                if (!figures)
                {
                    /// A missing body under a committed ref is DATA LOSS the rebuild must not bless.
                    if (owner.role == OwnerRead::Role::Committed)
                    {
                        rep.refusal = "committed ref '" + ns.string() + "/" + owner.ref_name
                            + "' names a missing or invalid part manifest — that is DATA LOSS the rebuild "
                              "must not bless; run fsck forensics first";
                        return rep;
                    }
                    /// A rebuild cannot hold the namespace until the precommit is removed: the precommit's log is below
                    /// the rebuilt cursor, no round re-reads it, and its promote emits no edge.
                    if (owner.role == OwnerRead::Role::Precommit)
                    {
                        rep.refusal = "live precommit '" + ns.string() + "/" + owner.ref_name + "' names part manifest "
                            + layout.manifestKey(owner.id) + ", which cannot be read, so the blobs it references cannot be "
                              "counted. Writers store the manifest before the precommit, so the manifest was lost after it "
                              "was written. Retry after the writer abandons the part, or after its server mounts the table "
                              "again and its stale-precommit sweep removes the precommit. If the writer promotes the part instead, "
                              "the next rebuild reports the committed ref as data loss. Last resort, only when that server never "
                              "returns and all of its data is to be discarded: SYSTEM CAS DROP POOL MEMBER, which drops every "
                              "table of that member; check the decommission preconditions in the CAS migration docs first";
                        return rep;
                    }
                    /// The next fold holds on the removal of a committed owner whose body is absent. A removed
                    /// precommit whose body is absent is skipped by the fold, so it is not counted here either.
                    if (window->at(owner.id).removed_committed)
                        unusable = fmt::format("the manifest {} of a part removed after the cursor is absent",
                                               layout.manifestKey(owner.id));
                    continue;
                }
                if (!owner.counted)
                    continue;
                namespace_sums.add(+1, *figures);
                if (owner.kind_at_cut == RefOwnerKind::Precommit)
                    ++rep.live_precommits;
                else
                    ++rep.committed_refs;
            }
            if (unusable.empty())
                break;
            for (size_t hinted = taken; hinted < next_owned_hint; ++hinted)
                reads.discardRead(layout.manifestKey(owner_reads[hinted].id));
            rebuild_at_chain_end(unusable);
            deltas.clear();
            namespace_sums = ManifestSumsDelta{};
            rep.committed_refs = committed_refs_before;
            rep.live_precommits = live_precommits_before;
        }
        if (rebuild_manifest_sums
            && !tryStatisticsStep("the manifest sums", [&]
            {
                runStatisticsStepHookForTest(StatisticsStepForTest::SealSums);
                rebuild_manifest_sums->merge(namespace_sums);
            }))
            rebuild_manifest_sums.reset();
        route_deltas(deltas);
        if (window)
            continue;

        /// A HOLD ABOVE THE REBUILT CURSOR RIDES THROUGH VERBATIM: the replay did not reach its position, so
        /// the rebuilt baseline has no frontier proof there. `retry_count` and `next_retry_round` ride unchanged
        /// too: the rebuild retried nothing. A hold at or below the cursor is resolved: the recovered state is
        /// the writer's owner state after that position, and every owner of it was counted above.
        if (prior_seal)
        {
            const auto pit = prior_seal->ref_lives.find(life.incarnation);
            if (pit != prior_seal->ref_lives.end() && pit->second.coverage.hold
                && cov.last_folded_ref_id < pit->second.coverage.hold->offending_position)
            {
                cov.classification = CoverageClass::Clamped;
                cov.hold = pit->second.coverage.hold;
                ++namespaces_held;
            }
        }

        row.coverage = cov;
        /// The cursor is past the removal record, so no later fold reads it: record the evidence a fold of that
        /// record records, or the catalog row is never drained.
        if (st.isTerminal())
            row.cleanup_evidence = RefCleanupEvidence{.remove_txn_id = *st.getRemoveTxnId()};
    }
    rep.namespaces = seen_ns.size();
    round_report.namespaces_held = namespaces_held;

    /// A REBUILD CONDEMNS NOTHING. Condemning every listed body under `blobs/` that the traversal did not
    /// reach would condemn the blobs of a part appended after the replay of its life.
    ///
    /// The residual this leaves: a blob whose manifest no
    /// longer exists anywhere is unreclaimable -- nothing can enumerate it safely -- until the
    /// build/upload registry can say which uploads are in flight. It is retention, not loss, and it is
    /// bounded by that registry landing. NO substitute reclamation is added in its place: any cheaper
    /// rule that reclaims from an enumeration is the same vector wearing a different hat, and a
    /// fallback that deletes on incomplete evidence is precisely what "fail closed" forbids.
    ///
    /// Numbering, part 2: the round above the state's round and every surviving generation number.
    const uint64_t round = std::max(state.round, max_gen) + 1;
    if (phase_hooks.live)
        phase_hooks.live->roundNumberKnown(round);

    for (uint64_t shard = 0; shard < gc_shards; ++shard)
        flush_shard(shard);   /// real-edge rows only: a rebuild condemns nothing, so it seeds nothing
    replay_timer->metric(GcKey::namespaces_read, rep.namespaces);
    replay_timer->metric(GcKey::gc_shards, rep.gc_shards);
    replay_timer->metric(GcKey::refs_committed, rep.committed_refs);
    replay_timer->metric(GcKey::precommits_live, rep.live_precommits);
    replay_timer->metric(GcKey::blob_references, rep.edges);
    replay_timer.reset();
    scheduler_owner.reset();
    throw_unless_may_continue();

    for (uint64_t shard = 0; shard < gc_shards; ++shard)
        for (const RunRef & r : prior_runs[shard])
            seal.blob_target_runs.push_back(r);

    const GcEventRound event_round{
        .round_attempt_id = as_round.round_attempt_id, .round_number = round};
    FoldStatsHead statistics_head;
    checkMountLeases(op, event_round, round_report, statistics_head, throw_unless_may_continue);
    throw_unless_may_continue();

    /// Retired-in-snapshot: the rebuilt seal's `condemned_summary` must be TOTAL over gc_shards so a
    /// subsequent regular round reads row-decision/carry decisions zero-I/O off it (and its `carryParentRefs`
    /// totality check does not fail closed). Every entry is EMPTY -- a rebuild condemns nothing -- and
    /// the totality is still owed: an ABSENT row and a zero row are different claims, and the round that
    /// reads this seal fails closed on the absent one.
    for (uint64_t shard = 0; shard < gc_shards; ++shard)
        seal.condemned_summary[shard] = CondemnedSummary{};

    /// Seal (deterministic artifact) + the single state CAS, under the last `seq` this round reserved.
    const uint64_t seal_attempt = without_lease ? std::max<uint64_t>(attempts_without_lease, 1) : state.lease.seq;
    std::optional<UInt128> seal_checksum;
    ComposedSums sealed_sums;
    {
        GcPhaseTimer t(phase_hooks, GcPhase::WriteFoldSeal);
        /// Absolute figures are the round's composition over a parent of zero with every owner as a delta.
        ComposedSums composed = composeSealSums(PoolPayloadSums{}, std::nullopt, std::nullopt);
        tryStatisticsStep("the seal sums", [&]
        {
            runStatisticsStepHookForTest(StatisticsStepForTest::SealSums);
            composed = composeSealSums(zeroPoolPayloadSums(), rebuild_blob_sums, rebuild_manifest_sums);
        });
        seal.payload_sums = composed.sums;
        validateFoldSealForWrite(seal, layout, gc_shards);
        const String seal_body = encodeSealFittingSums(seal, composed);
        sealed_sums = composed;
        t.metric(GcKey::seal_bytes, seal_body.size());
        t.metric(GcKey::seal_runs, seal.blob_target_runs.size());
        t.metric(GcKey::seal_namespaces, seal.ref_lives.size());
        putDeterministicArtifact(op, layout.foldSealKey(generation, seal_attempt), seal_body);
        seal_checksum = statisticsSealChecksum(seal_body);
    }
    throw_unless_may_continue();

    /// Every shard is counted: a flushed shard by its last flush, any other has no edge.
    FoldStatsShardInputs shard_statistics;
    for (uint64_t shard = 0; shard < gc_shards; ++shard)
        addShardStatistics(shard_statistics, !shard_flushed[shard]
            ? FoldStatsShardInput{.source = FoldStatsShardInput::Source::NoRun}
            : FoldStatsShardInput{.source = FoldStatsShardInput::Source::Reduced,
                                  .blobs_referenced = shard_counts[shard].blobs_referenced,
                                  .blob_references = shard_counts[shard].blob_references});
    std::optional<FoldStatsHead> collected_head;
    tryStatisticsStep("the collection", [&]
    {
        countCatalogStates(rebuild_walk_plan.catalogCut().catalog.entries, statistics_head);
        statistics_head.namespaces_stuck_removing = countStuckRemovals(rebuild_walk_plan.catalogCut().catalog.entries,
            seal.ref_lives, round, store->poolConfig().gc_stuck_removal_rounds);
        statistics_head.namespaces_held = namespaces_held;
        uint64_t ref_log_keys = 0;
        for (const auto & [scanned_life, ids] : rebuild_ref_scan.logs_by_life)
            ref_log_keys += ids.size();
        statistics_head.ref_log_objects = ref_log_keys;
        statistics_head.blobs_condemned = 0;
        statistics_head.blobs_condemned_stored_bytes = 0;
        statistics_head.round = round;
        statistics_head.written_at_ms = now_ms_fn();
        statistics_head.gc_id = gc_id;
        statistics_head.server_root_id = store->poolConfig().server_root_id;
        collected_head = std::move(statistics_head);
    });
    std::optional<StatisticsCandidate> statistics_candidate = writePoolStatistics(shard_statistics, seal_checksum,
        AdoptedFold{}, std::nullopt, AdoptedFold{.generation = generation, .attempt = seal_attempt}, seal.payload_sums, std::move(collected_head));

    GcState next = state;
    next.round = round;
    next.snap_generation = generation;
    next.snap_attempt = seal_attempt;
    /// No retired set to publish: a rebuild condemns nothing (the deletion above), so there is nothing
    /// to retire in the first place. Retired-in-snapshot removed the separate `RetiredSet` object
    /// family independently of that, and the two reasons are stated apart on purpose — a future reader
    /// must not take this line as evidence that REBUILD still produces condemnations somewhere.
    next.manifest_sweep_cursor = "";
    next.orphan_manifest_sweep_completed_at_ms = 0;
    /// The rebuilt state has no row, so every intent is an orphan again; the sweep starts over to meet each.
    next.intent_sweep_cursor = "";
    /// Every run moves to this generation, and no hand-off follows this commit. A generation the prune passed only
    /// because a run of the replaced seal lived there would never be pruned, so the cursor moves back before the
    /// earliest one and ordinary pruning takes it once it ages out.
    if (prior_seal_is_adopted)
        for (const RunRef & r : prior_seal->blob_target_runs)
            if (r.key_generation > 0 && r.key_generation <= next.snap_pruned_through)
                next.snap_pruned_through = r.key_generation - 1;
    /// The lease the next tick of this scheduler renews.
    if (without_lease)
        next.lease = GcLease{gc_id, seal_attempt};
    /// A round whose budget ran out, or that was stopped, before its commit request never adopts.
    throw_unless_may_continue();
    GcPhaseTimer commit_timer(phase_hooks, GcPhase::CommitRound);
    commit_timer.metric(GcKey::generations_visited, 0);
    commit_timer.metric(GcKey::retention_cursor_generation, next.snap_pruned_through);
    const String next_bytes = encodeGcState(next);
    WriteResult commit = !without_lease ? op.replace(layout.gcStateKey(), next_bytes, *state_etag, Retry::standard())
        : lost_state_token              ? op.replace(layout.gcStateKey(), next_bytes, *lost_state_token, Retry::standard())
                                        : op.create(layout.gcStateKey(), next_bytes, Retry::standard());
    if (std::holds_alternative<Conflict>(commit))
    {
        rep.refusal = "gc/state changed under the rebuild (a competing writer) — re-run";
        return rep;
    }
    orThrow(std::move(commit), "CAS gc rebuild: gc/state commit");
    if (without_lease)
    {
        noteLeaderSighting(next.lease, std::nullopt);
        rememberObservation(next.lease);
        lease_acquired();
    }
    adoptStatistics(std::move(statistics_candidate));
    reportSumsTransitions(sealed_sums, prior_seal ? prior_seal->payload_sums : zeroPoolPayloadSums(), generation);
    if (prior_seal_is_adopted)
        reportRebuildSumsDrift(*prior_seal, seal);
    /// They point into the replaced baseline: its cursors and its queues of condemned rows.
    ref_fold_memo.clear();
    creates_resume_after_.reset();
    redeletes_resume_after_.reset();
    rounds_since_last_fold_ = 0;
    round_report.round = round;
    round_report.committed_generation = generation;

    rep.performed = true;
    rep.round = round;
    rep.generation = generation;
    return rep;
}

namespace
{

ReportCell previewShardStatus(const Gc::PreviewShardLine & line)
{
    return reportEnumCell(line.blobs_previewed ? CasEventStatus::Ok : CasEventStatus::Failed);
}

ReportCell previewShardReason(const Gc::PreviewShardLine & line)
{
    return reportLabelCell(line.blobs_previewed ? Gc::PreviewReason::None : Gc::PreviewReason::GCRunCorrupted);
}

ReportCell previewShardCount(const Gc::PreviewShardLine & line)
{
    if (!line.blobs_previewed)
        return std::monostate{};
    return *line.blobs_previewed;
}

ReportCell previewRowState(const Gc::PreviewEntry & entry)
{
    return reportEnumCell(entry.state);
}

}

std::span<const ReportField<Gc::PreviewHeader>> Gc::previewHeaderFields()
{
    using R = PreviewHeader;
    static const std::vector<ReportField<R>> fields{
        {"blobs_previewed", ReportKind::Count, reportCount<R, &R::blobs_previewed>},
        {"is_snapshot_adopted", ReportKind::Flag, reportFlag<R, &R::is_snapshot_adopted>},
    };
    return fields;
}

std::span<const ReportField<Gc::PreviewShardLine>> Gc::previewShardFields()
{
    using R = PreviewShardLine;
    static const std::vector<ReportField<R>> fields{
        {"gc_shard", ReportKind::Count, reportCount<R, &R::gc_shard>},
        {"blobs_previewed", ReportKind::NullableCount, previewShardCount},
        {"status", ReportKind::Enum, previewShardStatus, reportEnumLabels<CasEventStatus>()},
        {"reason_code", ReportKind::Label, previewShardReason},
        {"detail", ReportKind::Text, reportText<R, &R::detail>},
    };
    return fields;
}

std::span<const ReportField<Gc::PreviewEntry>> Gc::previewRowFields()
{
    using R = PreviewEntry;
    static const std::vector<ReportField<R>> fields{
        {"blob_state", ReportKind::Enum, previewRowState, reportEnumLabels<PreviewBlobState>()},
        {"object_key", ReportKind::Text, reportText<R, &R::key>},
        {"stored_bytes", ReportKind::Count, reportCount<R, &R::size>},
    };
    return fields;
}

void Gc::DeletePreview::writeTo(std::ostream & out) const
{
    for (const auto & [name, value] : reportKeyValues(previewHeaderFields(),
             PreviewHeader{.blobs_previewed = deletes.size(), .is_snapshot_adopted = snapshot == SnapshotVerdict::Adopted}))
        out << name << "=" << value << "\n";
    size_t next_refusal = 0;
    for (const auto & [shard, count] : shard_deletes)
    {
        const PreviewShardLine line{.gc_shard = shard, .blobs_previewed = count, .detail = count ? String{} : refused_shards.at(next_refusal++)};
        String text;
        for (const auto & [name, value] : reportKeyValues(previewShardFields(), line))
        {
            if (name == "detail" && value.empty())
                continue;
            text += (text.empty() ? "" : " ") + name + "=" + value;
        }
        out << text << "\n";
    }
    for (const PreviewEntry & entry : deletes)
    {
        String row;
        for (const ReportField<PreviewEntry> & field : previewRowFields())
            row += (row.empty() ? "" : "\t") + renderReportCell(field.value(entry));
        out << row << "\n";
    }
}

Gc::DeletePreview Gc::previewDeletes()
{
    CasOperation op = store->openRequests().admit();
    const Layout & layout = store->layout();

    const auto preview_of = [&](const GcState & state)
    {
        DeletePreview preview;
        /// Resolve the run objects THROUGH the adopted seal's refs, never by
        /// `blobTargetRunKey` construction: with reference-parent carry a shard's current run may physically
        /// live under an older generation's key, and the seal ref is the only authority for the real key.
        /// Group the adopted `blob_target_runs` by the ref's explicit `shard`. No seal at generation 0 => no candidates.
        std::map<uint64_t, std::vector<RunRef>> runs_by_shard;
        std::map<uint64_t, CondemnedSummary> summaries;
        if (const auto adopted = readFoldSeal(state.snap_generation, state.snap_attempt))
        {
            preview.snapshot = SnapshotVerdict::Adopted;
            for (const RunRef & r : adopted->blob_target_runs)
                runs_by_shard[r.shard].push_back(r);
            summaries = adopted->condemned_summary;
        }
        else if (state.snap_generation > 0)
        {
            preview.snapshot = SnapshotVerdict::SealMissing;
            preview.missing_seal = fmt::format(
                "CAS GC: the adopted fold seal (generation {}, attempt {}) is missing under a live gc/state; expected key {}",
                state.snap_generation, state.snap_attempt, layout.foldSealKey(state.snap_generation, state.snap_attempt));
            return preview;
        }

        /// Every shard, read the way a round reads it: a shard the round would refuse adds no row and is named instead.
        for (uint64_t shard = 0; shard < state.gc_shards; ++shard)
        {
            const AdoptedShardPreview rows = previewAdoptedShard(op, runs_by_shard[shard], shard,
                AdoptedRunContext{.gc_shards = state.gc_shards, .parent_round = state.round, .summary = summaries[shard]});
            if (rows.refusal)
            {
                preview.refused_shards.push_back(rows.refusal->message);
                preview.shard_deletes[shard] = std::nullopt;
                continue;
            }
            const size_t rows_before = preview.deletes.size();
            for (const BlobRef & ref : rows.zero)
            {
                const std::optional<Meta> observed = op.head(layout.blobKey(ref), Retry::standard());
                if (!observed)
                    continue;
                preview.deletes.push_back(PreviewEntry{.kind = ObjectKind::Blob, .ref = ref, .key = layout.blobKey(ref),
                    .size = observed->size, .state = PreviewBlobState::Unreachable, .token = {}, .condemn_round = 0});
            }
            /// A condemned row carries the incarnation it condemned, so it needs no observation.
            for (const SourceEdgeRecord & rec : rows.condemned)
            {
                if (!rec.standing)
                {
                    /// The row holds the payload size; every other row of the preview reports stored bytes.
                    const uint64_t envelope = store->poolMeta().blob_header_len;
                    if (rec.size > std::numeric_limits<uint64_t>::max() - envelope)
                        throw Exception(ErrorCodes::CORRUPTED_DATA,
                            "CAS GC preview: persisted blob size {} overflows with the {}-byte envelope", rec.size, envelope);
                    preview.deletes.push_back(PreviewEntry{.kind = ObjectKind::Blob, .ref = rec.ref, .key = layout.blobKey(rec.ref),
                        .size = rec.size + envelope,
                        .state = rec.delete_pending ? PreviewBlobState::Pending : PreviewBlobState::Candidate,
                        .token = rec.token, .condemn_round = rec.condemn_round});
                    continue;
                }
                /// The next round removes the intent of a standing row's token, if it names one; no `HEAD` is sent here.
                const std::optional<CanonicalIdentity> identity = rec.token.canonical();
                if (!identity)
                    continue;
                preview.deletes.push_back(PreviewEntry{.kind = ObjectKind::Blob, .ref = rec.ref,
                    .key = layout.blobIntentKey(rec.ref, *identity), .size = blobIntentRecord().size(), .state = PreviewBlobState::Standing,
                    .token = rec.token, .condemn_round = rec.condemn_round});
            }
            preview.shard_deletes[shard] = preview.deletes.size() - rows_before;
        }
        return preview;
    };

    const auto unread_result = [](String why)
    {
        DeletePreview unread;
        unread.snapshot = SnapshotVerdict::Unread;
        unread.unread = std::move(why);
        return unread;
    };

    uint64_t highest_generation_seen = 0;
    for (size_t attempt = 1;; ++attempt)
    {
        const auto state_bytes = op.read(layout.gcStateKey(), Retry::standard());
        if (!state_bytes)
        {
            if (attempt == 1)
                return {};
            return unread_result("gc/state vanished while the GC snapshot was being confirmed");
        }
        const GcState state = decodeGenerationFourGcState(state_bytes->bytes);
        /// A round never lowers the generation; a lower one means the snapshot this invocation started from is gone.
        if (state.snap_generation < highest_generation_seen)
            return unread_result(fmt::format(
                "gc/state went from snapshot generation {} back to {} while the GC snapshot was being confirmed",
                highest_generation_seen, state.snap_generation));
        highest_generation_seen = state.snap_generation;
        DeletePreview preview = preview_of(state);
        if (preview.refused_shards.empty() && preview.snapshot != SnapshotVerdict::SealMissing)
            return preview;
        /// A refusal or an absent seal is the round's only under the `gc/state` it was read under: a newer round may have pruned it.
        const std::optional<Meta> state_now = op.head(layout.gcStateKey(), Retry::standard());
        if (!state_now)
            return unread_result("gc/state vanished while the GC snapshot was being confirmed");
        if (sameVersion(state_now->etag, state_bytes->etag))
            return preview;
        if (attempt == kAdoptedSnapshotReadAttempts)
            return unread_result(fmt::format(
                "gc/state moved during each of {} reads of the GC snapshot, so its rows were not read", attempt));
    }
}

void Gc::rememberObservation(const GcLease & lease)
{
    has_observation = true;
    last_seen_owner = lease.owner;
    last_seen_seq = lease.seq;
}

void Gc::noteLeaderSighting(const GcLease & lease, const std::optional<GcHeartbeat> & heartbeat) noexcept
{
    const bool same_owner = leader_sighting && leader_sighting->lease.owner == lease.owner;
    if (!same_owner)
    {
        leader_progress_time.reset();
        leader_sighting = LeaderSighting{.lease = lease, .heartbeat = heartbeat};
    }
    else
    {
        /// A heartbeat counts only under the lease owner's name: a deposed leader pulses until its next round.
        const auto & seen_heartbeat = leader_sighting->heartbeat;
        const bool heartbeat_moved = heartbeat && seen_heartbeat && heartbeat->owner == lease.owner
            && seen_heartbeat->owner == lease.owner && heartbeat->hb_seq > seen_heartbeat->hb_seq;
        if (lease.seq != leader_sighting->lease.seq || heartbeat_moved)
            leader_progress_time = std::chrono::system_clock::now();
        leader_sighting->lease = lease;
        if (heartbeat)
            leader_sighting->heartbeat = heartbeat;
    }
    if (phase_hooks.live)
        phase_hooks.live->leaderObserved(lease.owner, leader_progress_time);
}

void Gc::refreshAuthority(uint64_t admitted_generation, const Retry & policy)
{
    /// Fail-closed first, so every early exit below leaves this leader deposed.
    authority_held = false;
    try
    {
        CasOperation op = store->openRequests().admit();
        const auto got = op.read(store->layout().gcStateKey(), policy);
        if (!got)
            return;
        const GcState current = decodeGcState(got->bytes);
        authority_held = current.lease.owner == gc_id && current.lease.seq == admitted_generation;
    }
    catch (...)
    {
        rethrowIfStoppedOwnersFailure();
        logCurrentExceptionNoThrow(logger,
            "CAS gc: the leader-authority probe failed; this round's destructive operations treat the "
            "lease as lost");
    }
}

void Gc::pulseHeartbeat(Pool & store, UInt128 gc_id)
{
    CasOperation op = store.openRequests().admit();
    const String key = store.layout().gcHbKey();
    const auto got = op.read(key, Retry::standard());
    GcHeartbeat hb;
    if (got)
        hb = decodeGcHeartbeat(got->bytes);
    hb.owner = gc_id;
    ++hb.hb_seq;
    /// ONE attempt, and the outcome is discarded: a pulse that loses its race is replaced by the next
    /// one on cadence, so a deposed leader must never spend a whole retry budget fighting for this key.
    const String body = encodeGcHeartbeat(hb);
    if (got)
        op.replace(key, body, got->etag, Retry::once());
    else
        op.create(key, body, Retry::once());
}

bool Gc::acquireOrRenewLease(GcState & state, std::optional<Etag> & state_etag, bool allow_steal)
{
    CasOperation op = store->openRequests().admit();
    const String key = store->layout().gcStateKey();

    /// What the decision that actually landed wrote. `readModifyWrite` re-decides after every conflict
    /// on a read taken after its pause, so the last decision is the committed one, and a competing
    /// leader's write makes the next decision see a moved lease tuple.
    GcState decided;
    lease_read_adopted_fold.reset();
    const std::optional<Etag> committed = orThrow(op.readModifyWrite(key,
        [&](const std::optional<Object> & current_object) -> std::optional<String>
    {
        if (!current_object)
        {
            if (has_observation)
                throw Exception(ErrorCodes::CORRUPTED_DATA,
                    "CAS gc/state vanished after being observed (owner {}, seq {}); run SYSTEM CAS GC REBUILD",
                    u128ToHex(last_seen_owner), last_seen_seq);
            /// A first round creates `gc/state` here, before its first write under `gc/gen/`, so keys there belong
            /// to a lost state whose holds a fresh one would drop. A LIST that misses them only creates the fresh
            /// state; one that shows a key never refuses a pool without history, as a LIST never invents keys.
            if (gcGenerationsListed(op, store->layout()))
                throw Exception(ErrorCodes::CORRUPTED_DATA,
                    "gc/state is absent on a pool with GC history; run SYSTEM CAS GC REBUILD");

            GcState fresh;
            fresh.lease = GcLease{gc_id, 1};
            /// Creation-time only: gc_shards is set ONCE on first-ever acquire; subsequent rounds read
            /// the authoritative value from the persisted GcState (pool is authoritative on reopen).
            /// PoolConfig carries the configured value from the disk XML.
            fresh.gc_shards = store->poolConfig().gc_shards;
            decided = fresh;
            return encodeGcState(fresh);
        }

        const GcState current = decodeGenerationFourGcState(current_object->bytes);
        if (current.gc_shards != store->poolConfig().gc_shards)
            throw Exception(ErrorCodes::CORRUPTED_DATA,
                "CAS gc/state gc_shards {} disagrees with the pool-authoritative _pool_meta value {}",
                current.gc_shards, store->poolConfig().gc_shards);

        if (current.lease.owner == gc_id)
        {
            GcState next = current;
            ++next.lease.seq;
            decided = next;
            return encodeGcState(next);
        }

        /// Owner 0 with seq 0 is a lease nobody holds: the migration tool creates `gc/state` so. No incumbent can be
        /// alive, so any caller claims it, and the conditional write admits one claimant.
        if (current.lease.owner == UInt128(0) && current.lease.seq == 0)
        {
            GcState next = current;
            next.lease = GcLease{gc_id, 1};
            decided = next;
            return encodeGcState(next);
        }

        GcHeartbeat hb;
        if (const auto hb_got = op.read(store->layout().gcHbKey(), Retry::standard()))
            hb = decodeGcHeartbeat(hb_got->bytes);
        noteLeaderSighting(current.lease, hb);
        /// Observation-based heartbeat liveness, symmetric with the frozen-lease-tuple check below:
        /// ANY movement of the observed (owner, hb_seq) pair between this contender's two ticks is
        /// proof of life, and `hb_seq` values are comparable only under the SAME remembered hb owner.
        /// Deliberately NOT compared against `current.lease.owner`: a deposed leader's heartbeat
        /// thread keeps pulsing (with `owner = itself`) until its next round resets `i_am_leader`,
        /// and its writes can race out the live new leader's pulses — an hb pair that keeps moving
        /// under the OLD owner's name must still read as "alive", or a live, pulsing new leader gets
        /// its lease stolen. An hb owner change re-arms the window (this tick's pair is remembered
        /// below); a steal happens only once the lease tuple AND the hb pair are both frozen across
        /// a full window.
        const bool hb_alive = has_observation
            && (hb.owner != last_seen_hb_owner || hb.hb_seq > last_seen_hb_seq);

        const bool incumbent_renewed = !has_observation
            || current.lease.owner != last_seen_owner
            || current.lease.seq != last_seen_seq;
        if (incumbent_renewed || hb_alive || !allow_steal)
        {
            /// Only ARM the steal-decision state (last_seen_owner/seq/hb_*) when this call is itself
            /// allowed to act on a frozen tuple - i.e. the loop path. A caller with allow_steal=false
            /// (manual `SYSTEM ... GC`) reads current state for its own acquire/renew/back-off decision
            /// above, but must NOT record this foreign-incumbent observation: doing so would let the
            /// loop's own very next tick treat THIS snapshot as one half of ITS two-observation window,
            /// without the real wall-time gap (>= H) the window's safety argument requires between the
            /// loop's own ticks (a manual command can land microseconds before a scheduled tick). Leaving
            /// last_seen_* untouched here keeps the frozen-tuple comparison that can trigger a steal
            /// between two LOOP observations only, always >= interval apart.
            if (allow_steal)
            {
                rememberObservation(current.lease);
                last_seen_hb_owner = hb.owner;
                last_seen_hb_seq = hb.hb_seq;
            }
            lease_read_adopted_fold = AdoptedFold{.generation = current.snap_generation, .attempt = current.snap_attempt};
            return std::nullopt;
        }

        GcState next = current;
        next.lease.owner = gc_id;
        ++next.lease.seq;
        decided = next;
        return encodeGcState(next);
    }, Retry::standard()), "CAS gc lease");

    if (!committed)
        return false;   /// declined: a live incumbent holds the lease

    noteLeaderSighting(decided.lease, std::nullopt);
    rememberObservation(decided.lease);
    state = std::move(decided);
    state_etag = committed;
    return true;
}

void Gc::OutcomeTally::add(OutcomeKind kind)
{
    switch (kind)
    {
        case OutcomeKind::Deleted: ++deleted; break;
        case OutcomeKind::Absent: ++absent; break;
        case OutcomeKind::Replaced: ++replaced; break;
        case OutcomeKind::Spared: ++spared; break;
    }
}

CatalogLifecycleReconcileResult Gc::drainCompletedRemoving(const GcState & leased_state, const std::optional<Etag> & leased_etag)
{
    uint64_t completed_erases = 0;
    uint64_t cancelled_creating = 0;
    return drainCompletedRemoving(leased_state, leased_etag, completed_erases, cancelled_creating);
}

CatalogLifecycleReconcileResult Gc::drainCompletedRemoving(
    const GcState & leased_state, const std::optional<Etag> & leased_etag, uint64_t & completed_erases,
    uint64_t & cancelled_creating)
{
    /// Without an adopted parent this drain does not run, so a stalled `Creating` row also waits for the
    /// first round that has one. It owns no edges, so the wait costs that round and no safety.
    if (leased_state.snap_generation == 0)
        return {
            .authority_status = AuthorityStatus::Authoritative,
            .catalog_resolution = CatalogResolution::DrainComplete,
            .final_catalog_cut = std::nullopt};

    const std::optional<CasFoldSeal> parent = readFoldSeal(
        leased_state.snap_generation, leased_state.snap_attempt);
    if (!parent)
    {
        const String failure = fmt::format(
            "CAS GC pre-fold drain: adopted parent seal (generation {}, attempt {}) is missing",
            leased_state.snap_generation, leased_state.snap_attempt);
        CasOperation probe = store->openRequests().admit();
        throwIfStateMoved(probe, leased_etag, failure);
        throw Exception(ErrorCodes::CORRUPTED_DATA, "{}", failure);
    }

    /// The drain erases catalog rows, so its operation carries this leader's authority as its
    /// liveness: `CatalogLifecycleReconciler` and `deleteCompletedRemovingAtSnapshot` decide
    /// `FencedOut` from `op.admitted()`, and the GC plane's fence is open, so without this the verdict
    /// would be a constant TRUE and a deposed leader would keep erasing. The refresh below runs at the
    /// top of every erase attempt, so a leader deposed between two erases of one drain stops before the
    /// second -- the single reading taken here would otherwise authorise all of them.
    const uint64_t admitted_generation = leased_state.lease.seq;
    refreshAuthority(admitted_generation);
    CasOperation op = store->openRequests().admit([this] { return authority_held; });
    CatalogLifecycleReconciler reconciler(op, store->layout(), *parent,
        [this, &op](const CreatorFence & creator)
        {
            return probeCreatorSlot(op, store->layout(), creator.server_root_id, creator.writer_epoch);
        });
    SCOPE_EXIT({
        completed_erases = reconciler.completedErases();
        cancelled_creating = reconciler.cancelledCreating();
    });
    /// The announcement before the erase refuses admissions already in flight; a presence probe or a
    /// drop that admitted the `Removing` row after it holds a runtime that the second one detaches; without
    /// it only a writer's catalog check in `namespaceLife` would. A cancelled `Creating` life is recorded
    /// only by this, after its cancel returned, because an opener on this server may take it over first.
    const auto invalidate_retired = [&]
    {
        for (const NamespaceLifeId & life : reconciler.retiredLives())
            store->invalidateRemovedCatalogLife(life);
    };
    try
    {
        CatalogLifecycleReconcileResult result = reconciler.reconcile(
            [this, admitted_generation](const Retry & policy) { refreshAuthority(admitted_generation, policy); },
            [this](const NamespaceLifeId & life) { store->invalidateRemovedCatalogLife(life); });
        invalidate_retired();
        return result;
    }
    catch (...)
    {
        invalidate_retired();
        throw;
    }
}


GcRoundLogRecord::Status roundVerdict(const RoundReport & report)
{
    using Status = GcRoundLogRecord::Status;
    if (!report.acquired_lease)
        return Status::NotLeader;
    if (report.deferred)
        return Status::TooFewChanges;
    return Status::Ok;
}

GcRoundLogRecord::Status rebuildRoundVerdict(const RebuildReport & rebuild)
{
    using Status = GcRoundLogRecord::Status;
    if (rebuild.is_lease_held_elsewhere)
        return Status::NotLeader;
    if (!rebuild.performed)
        return Status::Failed;
    return Status::Ok;
}

namespace
{

/// A gauge is read from the `gc/state` the round committed; a round that did not fold measured none.
template <auto Member>
ReportCell roundGauge(const RoundReport & report)
{
    if (!report.acquired_lease || report.deferred)
        return std::monostate{};
    return static_cast<uint64_t>(report.*Member);
}

ReportCell roundStatus(const RoundReport & report)
{
    return reportLabelCell(roundVerdict(report));
}

/// The round this attempt tried; a round that did not take the lease established none.
ReportCell roundNumber(const RoundReport & report)
{
    if (!report.acquired_lease)
        return std::monostate{};
    return static_cast<uint64_t>(report.round);
}

ReportCell roundAnomalyCount(const RoundReport & report)
{
    return static_cast<uint64_t>(report.anomalies.size());
}

}

std::span<const ReportField<RoundReport>> roundReportFields()
{
    using R = RoundReport;
    /// The counters are in the order of `system.cas_gc_log`.
    static const std::vector<ReportField<R>> fields{
        {"gc_round_attempt_id", ReportKind::Text, reportText<R, &R::round_attempt_id>},
        {"gc_round_number", ReportKind::NullableCount, roundNumber},
        {"status", ReportKind::Label, roundStatus},
        {"duration_microseconds", ReportKind::Count, reportCount<R, &R::duration_microseconds>},
        {"blobs_newly_condemned", ReportKind::Count, reportCount<R, &R::condemned>},
        {"blobs_scheduled_for_deletion", ReportKind::Count, reportCount<R, &R::intent_confirmed>},
        {"blobs_deleted", ReportKind::Count, reportCount<R, &R::deleted>},
        {"blobs_already_absent", ReportKind::Count, reportCount<R, &R::absent>},
        {"blobs_replaced", ReportKind::Count, reportCount<R, &R::replaced>},
        {"blobs_spared", ReportKind::Count, reportCount<R, &R::spared>},
        {"blob_delete_failures", ReportKind::Count, reportCount<R, &R::body_delete_failed>},
        {"blob_deletes_answered", ReportKind::Count, reportCount<R, &R::bodies_deleted>},
        {"manifests_deleted", ReportKind::Count, reportCount<R, &R::manifests_deleted>},
        {"mounts_fenced", ReportKind::Count, reportCount<R, &R::fence_outs>},
        {"anomalies", ReportKind::Count, roundAnomalyCount},
        {"blobs_pending_delete", ReportKind::NullableCount, roundGauge<&R::blobs_pending_delete>},
    };
    return fields;
}

}
