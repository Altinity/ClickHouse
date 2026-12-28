#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcScheduler.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcCounters.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcPhaseNames.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasGcStateFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasTypes.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasExceptionLog.h>
#include <Common/CurrentThread.h>
#include <Common/Exception.h>
#include <Common/FailPoint.h>
#include <Common/ThreadGroupSwitcher.h>
#include <Common/ThreadStatus.h>
#include <Common/ProfileEvents.h>
#include <Common/logger_useful.h>
#include <Common/setThreadName.h>
#include <Common/thread_local_rng.h>
#include <Common/UniqueLock.h>
#include <base/EnumReflection.h>
#include <base/scope_guard.h>
#include <algorithm>
#include <optional>

namespace ProfileEvents
{
extern const Event CASGCRoundsFailed;
extern const Event CASGCRoundsCancelled;
}

namespace DB::ErrorCodes
{
    extern const int S3_ERROR;
    extern const int NETWORK_ERROR;
    extern const int ABORTED;
    extern const int TIMEOUT_EXCEEDED;
    extern const int QUERY_WAS_CANCELLED;
    extern const int SOCKET_TIMEOUT;
    extern const int MEMORY_LIMIT_EXCEEDED;
    extern const int FAULT_INJECTED;
    extern const int BAD_ARGUMENTS;
    extern const int UNKNOWN_FORMAT_VERSION;
}

namespace DB::FailPoints
{
    extern const char cas_gc_scheduler_fail_before_heartbeat_worker_start[];
    extern const char cas_gc_scheduler_fail_before_worker_start[];
}

namespace DB::Cas
{

bool isTransientGcRoundError(int code)
{
    /// Codes that name a condition which clears without intervention: the backend refused or timed out
    /// (`S3_ERROR`, `NETWORK_ERROR`, `TIMEOUT_EXCEEDED`, `SOCKET_TIMEOUT`), another actor legitimately
    /// moved shared state (`ABORTED` -- the round CAS's own "another leader advanced it"), or memory
    /// pressure hit a manual round running on a budgeted query thread (`MEMORY_LIMIT_EXCEEDED`).
    /// Everything else -- notably `LOGICAL_ERROR`, `CORRUPTED_DATA`, `BAD_ARGUMENTS` -- stays
    /// non-transient BY OMISSION: an unrecognised code must read as a real failure, never as noise.
    return code == ErrorCodes::S3_ERROR
        || code == ErrorCodes::NETWORK_ERROR
        || code == ErrorCodes::ABORTED
        || code == ErrorCodes::TIMEOUT_EXCEEDED
        || code == ErrorCodes::SOCKET_TIMEOUT
        || code == ErrorCodes::MEMORY_LIMIT_EXCEEDED;
}

namespace
{

/// The answer of `SYSTEM CAS GC REBUILD`: the request waits for the next round. Not a log status, so the log `Enum8`
/// does not carry it.
enum class RebuildRequestStatus : int8_t
{
    Queued,
};

ReportCell rebuildRequestStatus(const RebuildRequestReport &)
{
    return reportLabelCell(RebuildRequestStatus::Queued);
}

[[noreturn]] void refuseRebuild(std::string_view why)
{
    throw Exception(ErrorCodes::BAD_ARGUMENTS, "CAS GC rebuild refused: {}", why);
}

UInt64 elapsedMicroseconds(std::chrono::steady_clock::time_point since)
{
    return static_cast<UInt64>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - since).count());
}

}

std::span<const ReportField<RebuildRequestReport>> rebuildRequestReportFields()
{
    using R = RebuildRequestReport;
    static const std::vector<ReportField<R>> fields{
        {"gc_id", ReportKind::Text, reportText<R, &R::gc_id>},
        {"status", ReportKind::Label, rebuildRequestStatus},
        {"is_forced", ReportKind::Flag, reportFlag<R, &R::is_forced>},
    };
    return fields;
}

CasGcScheduler::CasGcScheduler(
    Cas::PoolPtr store_,
    std::chrono::seconds interval_,
    const String & log_name,
    String disk_name_,
    GcRoundLogger logger_,
    ContextPtr global_context_)
    : store(std::move(store_))
    , interval(interval_)
    /// Keep the advisory pulse comfortably inside the follower's observation window. The lower
    /// bound prevents an unusually small configured interval from creating an excessively busy
    /// heartbeat worker.
    , hb_interval(std::max<std::chrono::milliseconds>(
          std::chrono::milliseconds(50),
          std::chrono::duration_cast<std::chrono::milliseconds>(interval_) / 4))
    , log(getLogger(log_name))
    /// gc_id uniqueness across instances is the Gc caller obligation - a random u128 per scheduler.
    , gc_id((static_cast<UInt128>(thread_local_rng()) << 64) | thread_local_rng())
    , disk_name(std::move(disk_name_))
    , logger(std::move(logger_))
    , global_context(global_context_)
    /// Thread this scheduler's own disk/srid-scoped logger (built from `log_name` above) into the
    /// round engine, so `Gc`'s log lines carry the same scope as the round-outcome log records.
    , gc(store, gc_id, {}, {}, log)
{
}

CasGcScheduler::~CasGcScheduler()
{
    stop("teardown");
}

void CasGcScheduler::start()
{
    std::lock_guard threads_lock(threads_mutex);
    {
        std::lock_guard lock(mutex);
        if (scheduler_state == SchedulerState::Running)
            return;
    }
    /// A `requestStop` leaves its workers to the next `stop` or `start`; they exit, as the state is `Stopped`.
    if (thread.joinable())
        thread.join();
    if (hb_thread.joinable())
        hb_thread.join();
    /// The previous run may have ended by `requestStop` alone, which leaves the hint for `stop` to clear.
    i_am_leader.store(false, std::memory_order_relaxed);
    {
        std::lock_guard lock(mutex);
        scheduler_state = SchedulerState::Running;
        loop_exited = false;
        live.gc_stopped_since.reset();
        live.stopped_since.reset();
    }
    try
    {
        fiu_do_on(FailPoints::cas_gc_scheduler_fail_before_heartbeat_worker_start,
        {
            throw Exception(ErrorCodes::FAULT_INJECTED, "Injected failure before starting CAS GC heartbeat worker");
        });
        hb_thread = ThreadFromGlobalPool([this] { heartbeatLoop(); });
        fiu_do_on(FailPoints::cas_gc_scheduler_fail_before_worker_start,
        {
            throw Exception(ErrorCodes::FAULT_INJECTED, "Injected failure before starting CAS GC worker");
        });
        thread = ThreadFromGlobalPool([this] { loop(); });
    }
    catch (...)
    {
        std::optional<bool> dropped;
        {
            std::lock_guard lock(mutex);
            dropped = closeQueueAndTakeRebuild(QueueClose::Stopped);
            round_requested = false;
            live.next_tick_time.reset();
            recordStopTime();
        }
        logDroppedRebuild(dropped, "the scheduler failed to start");
        wake.notify_all();
        if (thread.joinable())
            thread.join();
        if (hb_thread.joinable())
            hb_thread.join();
        i_am_leader.store(false, std::memory_order_relaxed);
        throw;
    }
}

void CasGcScheduler::requestStop(std::string_view reason)
{
    std::optional<bool> dropped;
    {
        std::lock_guard lock(mutex);
        if (scheduler_state == SchedulerState::Stopped)
            return;
        dropped = closeQueueAndTakeRebuild(QueueClose::Stopped);
        round_requested = false;
        live.next_tick_time.reset();
        recordStopTime();
    }
    logDroppedRebuild(dropped, reason);
    wake.notify_all();
}

std::optional<bool> CasGcScheduler::closeQueueAndTakeRebuild(QueueClose how)
{
    switch (how)
    {
        case QueueClose::Stopped:
            scheduler_state = SchedulerState::Stopped;
            break;
        case QueueClose::LoopExited:
            loop_exited = true;
            break;
    }
    return std::exchange(rebuild_request, std::nullopt);
}

void CasGcScheduler::logDroppedRebuild(const std::optional<bool> & taken, std::string_view reason) const
{
    if (taken)
        LOG_WARNING(log, "CAS GC rebuild on disk '{}': the queued request{} is dropped: {}",
            disk_name, *taken ? " (FORCE)" : "", reason);
}

void CasGcScheduler::stop(std::string_view reason)
{
    std::lock_guard threads_lock(threads_mutex);
    requestStop(reason);
    if (thread.joinable())
        thread.join();
    if (hb_thread.joinable())
        hb_thread.join();
    /// Clear the in-process leadership hint AFTER both workers are joined, so it is final: no round can set
    /// it again (a round in flight is joined above and clears `round_in_flight` on the way out; clearing
    /// `i_am_leader` before the join would race a completing round that re-sets it). The durable `gc/state`
    /// lease stays authoritative and untouched here -- a restarted scheduler re-enters leadership through the
    /// next round's normal acquisition, never by inheriting a stale hint. This is what lets `SYSTEM CONTENT
    /// ADDRESSED GC STOP` keep the scheduler object alive (restartable) yet report "no longer leading".
    i_am_leader.store(false, std::memory_order_relaxed);
}

void CasGcScheduler::recordStopTime()
{
    if (live.gc_stopped_since)
        return;
    live.gc_stopped_since = std::chrono::system_clock::now();
    live.stopped_since = std::chrono::steady_clock::now();
}

bool CasGcScheduler::stopRequested()
{
    std::lock_guard lock(mutex);
    return scheduler_state == SchedulerState::Stopped;
}

void CasGcScheduler::requestRoundSoon()
{
    {
        std::lock_guard lock(mutex);
        if (scheduler_state != SchedulerState::Running)
            return;
        round_requested = true;
    }
    wake.notify_all();
}

RebuildRequestReport CasGcScheduler::queueRebuild(bool force)
{
    constexpr std::string_view stopped = "GC is stopped on this server; run SYSTEM CAS GC START first";
    RebuildRequestReport report{.gc_id = Cas::u128ToHex(gc_id)};
    {
        std::lock_guard lock(mutex);
        if (scheduler_state != SchedulerState::Running || loop_exited)
            refuseRebuild(stopped);
    }

    /// An absent or undecodable `gc/state` has no lease, so no leader: this server's round runs it.
    CasOperation op = store->openRequests().admit();
    std::optional<GcState> readable;
    if (const auto got = op.read(store->layout().gcStateKey(), Retry::standard()))
    {
        try
        {
            readable = decodeGcState(got->bytes);
        }
        catch (const Exception & e)
        {
            if (!isMalformedStoredRecordError(e) || e.code() == ErrorCodes::UNKNOWN_FORMAT_VERSION)
                throw;
        }
    }
    if (readable)
    {
        const GcState & state = *readable;
        requireGenerationFourGcState(state);
        if (!force)
            refuseRebuild("gc/state is readable; FORCE replaces a readable baseline");
        const bool never_held = state.lease.owner == UInt128(0) && state.lease.seq == 0;
        if (state.lease.owner != gc_id && !never_held)
        {
            String server_root;
            if (const auto head = gc.poolStatistics().head(); head && head->gc_id == state.lease.owner)
                server_root = fmt::format(" on server root '{}'", head->server_root_id);
            refuseRebuild(fmt::format("the GC lease is held by {}{}; either another server holds it (run the command there) "
                "or this server restarted and another server won the lease (compare gc_id with leader_gc_id in system.cas_gc on each server; "
                "leader_gc_id can be empty or stale). REBUILD needs a running scheduler on the lease holder, so run SYSTEM CAS GC START there first",
                Cas::u128ToHex(state.lease.owner), server_root));
        }
    }

    {
        std::lock_guard lock(mutex);
        if (scheduler_state != SchedulerState::Running || loop_exited)
            refuseRebuild(stopped);
        report.joined = rebuild_request.has_value();
        rebuild_request = rebuild_request.value_or(false) || force;
        report.is_forced = *rebuild_request;
        round_requested = true;
    }
    wake.notify_all();
    return report;
}

void CasGcScheduler::onLeaseAcquired()
{
    /// Only the leader deletes blobs, so the limit the mount probe settled is logged when a mount starts leading.
    if (!i_am_leader.exchange(true, std::memory_order_relaxed))
        LOG_INFO(log, "CA GC: this mount leads GC; a conditional blob-delete request carries at most {} keys",
            gc.conditionalDeleteKeyLimit());
    try
    {
        Cas::Gc::pulseHeartbeat(*store, gc_id);
    }
    catch (...)
    {
        /// Advisory, same as heartbeatLoop's own pulse: a lost pulse is harmless, the next
        /// one (from heartbeatLoop, hb_interval later) retries. Must never fail the round.
        logCurrentExceptionNoThrow(log, "CA GC acquire-time heartbeat pulse failed (advisory; will retry)");
    }
}

CasGcScheduler::Round CasGcScheduler::regularRound(bool allow_steal)
{
    return {Cas::GcRoundKind::Folding, [this, allow_steal](Cas::RoundReport & report, const String & round_attempt_id, String &, bool &)
    {
        (void)gc.runRegularRound([this] { onLeaseAcquired(); }, allow_steal, Cas::UniversePolicy::kDefault, &report,
            round_attempt_id);
        return Cas::roundVerdict(report);
    }};
}

CasGcScheduler::Round CasGcScheduler::rebuildRound(bool force)
{
    return {Cas::GcRoundKind::Rebuild,
        [this, force](Cas::RoundReport & report, const String & round_attempt_id, String & error, bool & is_refused_before_lease)
    {
        const Cas::RebuildReport rebuilt = gc.runRebuildRound(force, [this] { onLeaseAcquired(); }, &report, round_attempt_id);
        if (rebuilt.is_lease_held_elsewhere)
            LOG_WARNING(log, "CAS GC rebuild on disk '{}': the rebuild did not run, this server no longer holds the GC lease", disk_name);
        else if (!rebuilt.performed)
            LOG_WARNING(log, "CAS GC rebuild on disk '{}': the rebuild did not run: {}", disk_name, rebuilt.refusal);
        if (!rebuilt.performed)
            error = rebuilt.refusal;
        is_refused_before_lease = rebuilt.is_refused_before_lease;
        return Cas::rebuildRoundVerdict(rebuilt);
    }};
}

Cas::RoundReport CasGcScheduler::runRoundLogged(GcRoundLogRecord::Trigger trigger, const Round & round)
{
    using Rec = GcRoundLogRecord;

    /// Mark a round in flight for the whole body (success AND exception paths). `isQuiescent` reads this;
    /// the FORGET / `GC STOP` tests use it to prove the scheduler's workers were joined (no round can be
    /// mid-flight once `stop()` returned). See `isQuiescent`.
    round_in_flight.store(true, std::memory_order_release);
    SCOPE_EXIT({ round_in_flight.store(false, std::memory_order_release); });

    /// Best-effort: the table row must never break GC. A throwing sink is swallowed.
    auto emit = [&](const Rec & r)
    {
        if (logger)
        {
            try
            {
                logger(r);
            }
            catch (...) // NOLINT(bugprone-empty-catch)
            {
            }
        }
    };

    const String round_attempt_id = Cas::u128ToHex(
        (static_cast<UInt128>(thread_local_rng()) << 64) | thread_local_rng());

    /// GC I/O workers join the round thread's group, so a scheduled round needs one for their requests to
    /// be counted. A manual round keeps its query's group: the workers' owner-stop checks compare with it.
    /// Destroyed after the snapshots and the phase sink guard below, so both differences are taken in it.
    ThreadGroupPtr attempt_group;
    std::optional<ThreadGroupSwitcher> attempt_group_switcher;
    if (CurrentThread::isInitialized() && !CurrentThread::getGroup())
    {
        if (const ContextPtr context = global_context.lock())
        {
            attempt_group = ThreadGroup::createForBackgroundOperation(context, nullptr);
            attempt_group_switcher.emplace(attempt_group, getThreadName());
            /// The switcher logs and swallows an attach failure; the round then counts this thread only.
            if (CurrentThread::getGroup() != attempt_group && !attempt_group_attach_failure_logged.exchange(true))
                LOG_WARNING(log, "CA GC round could not join its thread group; `ProfileEvents` of its `system.cas_gc_log` "
                    "rows count the round thread only");
        }
    }

    /// A difference of two snapshots of the attempt's counters rather than a `ProfileEventsScope`, which
    /// sees only this thread.
    const ProfileEvents::Counters * const round_counters = gcAttemptCounters();
    ProfileEvents::Counters::Snapshot round_baseline;
    if (round_counters)
        round_baseline = round_counters->getPartiallyAtomicSnapshot();

    Rec start;
    start.event_type = Rec::EventType::RoundStart;
    start.trigger = trigger;
    start.query_id = trigger == Rec::Trigger::Manual ? String(CurrentThread::getQueryId()) : String();
    start.disk_name = disk_name;
    start.server_root_id = store->poolConfig().server_root_id;
    start.gc_id = Cas::u128ToHex(gc_id);
    start.gc_round_attempt_id = round_attempt_id;

    /// Published by the round once it holds the lease; read on the round's thread.
    const auto known_round_number = [this]
    {
        std::lock_guard lock(mutex);
        return live.gc_round_number.value_or(0);
    };

    /// The phase sink handed to the round engine for the duration of THIS round. Same best-effort
    /// discipline as `emit`: a throwing sink must never break GC. Cleared on the way out (on the
    /// exception path too), so it never outlives the locals it captures -- this guard is declared after
    /// them, so it is destroyed before them.
    UInt64 keys_listed = 0;
    gc.setPhaseSink([&](const Cas::GcPhaseRecord & p)
    {
        if (p.phase == gcPhaseName(Cas::GcPhase::PlanFold))
        {
            if (const auto it = p.metrics.find(Cas::GcKey::ref_keys_listed); it != p.metrics.end())
                keys_listed = it->second;
        }
        Rec row = start;
        row.event_type = Rec::EventType::PhaseFinish;
        row.gc_round_number = known_round_number();
        row.status = p.failed ? Rec::Status::Failed : Rec::Status::Ok;
        row.phase_number = Cas::gcPhaseNumber(p.kind, p.round_kind);
        row.phase = p.phase;
        row.duration_microseconds = p.duration_us;
        row.phase_metrics = Cas::publishedPhaseMetrics(p.kind, p.metrics);
        row.profile_events = p.profile_events;
        emit(row);
    });
    SCOPE_EXIT({ gc.setPhaseSink({}); });
    gc.setLivePublisher(&live_publisher);
    SCOPE_EXIT({ gc.setLivePublisher(nullptr); });

    const auto t0 = std::chrono::steady_clock::now();
    auto collect_profile_events = [&]() -> std::map<String, UInt64>
    {
        if (!round_counters)
            return {};
        return gcCountersDifference(round_baseline, round_counters->getPartiallyAtomicSnapshot());
    };

    Rec fin = start;
    fin.event_type = Rec::EventType::RoundFinish;
    /// Lives OUTSIDE the try and is filled progressively by the round (the `progress` out-parameter of
    /// `runRegularRound`), so the RoundFinish row of a THROWING round still carries everything the round
    /// durably did before it died.
    Cas::RoundReport rep;
    const auto fill_counters = [&]
    {
        fin.gc_round_number = known_round_number();
        fin.gc_generation = rep.committed_generation;
        fin.blobs_newly_condemned = rep.condemned;
        fin.blobs_scheduled_for_deletion = rep.intent_confirmed;
        fin.blobs_deleted = rep.deleted;
        fin.blobs_already_absent = rep.absent;
        fin.blobs_replaced = rep.replaced;
        fin.blobs_spared = rep.spared;
        fin.blob_delete_failures = rep.body_delete_failed;
        fin.blob_deletes_answered = rep.bodies_deleted;
        fin.manifests_deleted = rep.manifests_deleted;
        fin.mounts_fenced = rep.fence_outs;
        fin.anomalies = rep.anomalies.size();
        fin.is_deletion_suppressed = rep.deletion_suppressed;
        fin.namespaces_held = rep.namespaces_held;
        fin.namespaces_in_frontier = rep.namespaces_in_frontier;
        fin.namespaces_proven = rep.namespaces_proven;
        fin.blobs_pending_delete = rep.blobs_pending_delete;
    };
    /// A follower ticks every interval and a deferred round did no work, so neither is worth an `Information` line.
    const auto log_finish = [&]
    {
        if (fin.status == Rec::Status::NotLeader || fin.status == Rec::Status::TooFewChanges)
            return;
        LOG_INFO(log, "GC round finished: gc_round_number={} status={} trigger={} duration_microseconds={} "
            "blobs_deleted={} blobs_newly_condemned={} error_code={} keys_listed={}",
            fin.gc_round_number, magic_enum::enum_name(fin.status), magic_enum::enum_name(fin.trigger), fin.duration_microseconds,
            fin.blobs_deleted, fin.blobs_newly_condemned,
            fin.error_code, keys_listed);
    };
    {
        /// Without memory for them the attempt is shown without its ids or counters; the round still runs.
        String live_round_attempt_id;
        String query_id;
        ThreadGroupPtr group;
        std::shared_ptr<const ProfileEvents::Counters::Snapshot> baseline;
        try
        {
            live_round_attempt_id = round_attempt_id;
            query_id = start.query_id;
            /// Only a group's counters outlive the attempt and include its I/O workers.
            group = CurrentThread::isInitialized() ? CurrentThread::getGroup() : nullptr;
            if (group && round_counters == &group->performance_counters)
                baseline = std::make_shared<const ProfileEvents::Counters::Snapshot>(round_baseline);
        }
        catch (...) // NOLINT(bugprone-empty-catch)
        {
        }
        if (!baseline)
            group = nullptr;
        const auto start_time = std::chrono::system_clock::now();
        std::lock_guard lock(mutex);
        live.gc_round_attempt_id = std::move(live_round_attempt_id);
        live.query_id = std::move(query_id);
        live.gc_round_number.reset();
        live.trigger = trigger;
        live.round_start_time = start_time;
        live.round_start = t0;
        live.phase = {};
        live.phases_in_round = static_cast<UInt8>(Cas::gcRoundPhases(round.kind).size());
        live.round_group = std::move(group);
        live.round_baseline = std::move(baseline);
        live.attempt_in_flight = true;
    }
    /// After every step that can throw before the round, so a `RoundStart` row always gets its `RoundFinish`.
    emit(start);
    bool attempt_end_published = false;
    try
    {
        String error;
        bool is_refused_before_lease = false;
        const Rec::Status verdict = round.body(rep, round_attempt_id, error, is_refused_before_lease);
        /// A rebuild that holds the lease and refuses is not a success.
        if (verdict == Rec::Status::Ok || verdict == Rec::Status::TooFewChanges)
        {
            /// Keep health state per scheduler. Process-global gauges cannot distinguish multiple
            /// content-addressed disks in one server process.
            last_success_ms.store(
                static_cast<UInt64>(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count()),
                std::memory_order_relaxed);
        }
        fin.status = verdict;
        fin.error = std::move(error);
        fill_counters();
        fin.duration_microseconds = elapsedMicroseconds(t0);
        rep.duration_microseconds = fin.duration_microseconds;
        /// Reporting only: running out of memory here must not turn a committed round into a failed one.
        try
        {
            rep.round_attempt_id = round_attempt_id;
            fin.profile_events = collect_profile_events();
        }
        catch (...)
        {
            logCurrentExceptionNoThrow(log, "CA GC round counters dropped");
        }
        publishAttemptEnd(fin, is_refused_before_lease);
        attempt_end_published = true;
        log_finish();
        emit(fin);
        return rep;
    }
    catch (...)
    {
        fin.error_code = getCurrentExceptionCode();
        /// A stopped query ends a manual round with its verdict or with a transient code it caused, such as a
        /// sent write left unresolved. Scheduler stops use the round's recorded observation. Non-transient before
        /// the stop and teardown flags, so a bug that coincides with a stop or restart is never masked. The
        /// teardown flag is the only witness of a refused teardown fence: the engine reports it like a lost
        /// mount fence, a transient code.
        const bool query_stopped = fin.error_code == ErrorCodes::QUERY_WAS_CANCELLED
            || (isTransientGcRoundError(fin.error_code) && Cas::queryStopRequested());
        const bool stopped = query_stopped
            || (isTransientGcRoundError(fin.error_code) && (store->teardownBegun() || gc.roundStopObserved()));
        fin.status = stopped ? Rec::Status::Cancelled : Rec::Status::Failed;
        fin.duration_microseconds = elapsedMicroseconds(t0);
        /// The error text and the counters allocate; the attempt must still end exactly once, with the original exception.
        try
        {
            fin.error = getCurrentExceptionMessage(false);
            fill_counters();
            fin.profile_events = collect_profile_events();
        }
        catch (...) // NOLINT(bugprone-empty-catch)
        {
        }
        if (!attempt_end_published)
            publishAttemptEnd(fin, /*is_refused_before_lease=*/ false);
        log_finish();
        emit(fin);
        throw;
    }
}

void CasGcScheduler::publishAttemptEnd(const GcRoundLogRecord & fin, bool is_refused_before_lease) noexcept
{
    using Status = GcRoundLogRecord::Status;
    /// Copied before the lock: an allocation failure drops the text, never the end of the attempt.
    String error;
    try
    {
        error = fin.error;
    }
    catch (...) // NOLINT(bugprone-empty-catch)
    {
    }
    const auto now = std::chrono::system_clock::now();
    const bool led = fin.status == Status::Ok || fin.status == Status::TooFewChanges;
    /// Released after the lock: the last reference to a group may be this one.
    GcLivePhase ended_phase;
    ThreadGroupPtr ended_group;
    std::shared_ptr<const ProfileEvents::Counters::Snapshot> ended_baseline;
    std::lock_guard lock(mutex);
    live.attempt_in_flight = false;
    live.gc_round_attempt_id.clear();
    live.query_id.clear();
    live.gc_round_number.reset();
    live.round_start_time.reset();
    std::swap(ended_phase, live.phase);
    live.phases_in_round = 0;
    std::swap(ended_group, live.round_group);
    std::swap(ended_baseline, live.round_baseline);
    if (fin.status == Status::Failed && !is_refused_before_lease)
        ProfileEvents::incrementNoTrace(ProfileEvents::CASGCRoundsFailed);
    else if (fin.status == Status::Cancelled)
        ProfileEvents::incrementNoTrace(ProfileEvents::CASGCRoundsCancelled);
    live.last_round_status = fin.status;
    live.last_round_end_time = now;
    live.last_round_duration_microseconds = fin.duration_microseconds;
    live.last_error_code = fin.error_code;
    std::swap(live.last_error, error);
    if (led)
    {
        live.last_success_time = now;
        live.last_led_round_duration_microseconds = fin.duration_microseconds;
    }
    live.too_few_changes_rounds = fin.status == Status::TooFewChanges ? live.too_few_changes_rounds + 1 : 0;
}

void CasGcScheduler::LivePublisher::phaseStarted(Cas::GcPhase phase, Cas::GcRoundKind round_kind) noexcept
{
    current_phase = phase;
    GcLivePhase started;
    try
    {
        started.name = Cas::gcPhaseName(phase);
    }
    catch (...)
    {
        /// Ok: without memory for the name the phase is not shown; the round goes on.
        return;
    }
    started.number = Cas::gcPhaseNumber(phase, round_kind);
    started.start = std::chrono::steady_clock::now();
    std::lock_guard lock(scheduler.mutex);
    std::swap(scheduler.live.phase, started);
}

void CasGcScheduler::LivePublisher::phaseEnded() noexcept
{
    GcLivePhase ended;
    std::lock_guard lock(scheduler.mutex);
    std::swap(scheduler.live.phase, ended);
}

void CasGcScheduler::LivePublisher::roundNumberKnown(UInt64 round) noexcept
{
    std::lock_guard lock(scheduler.mutex);
    scheduler.live.gc_round_number = round;
}

void CasGcScheduler::LivePublisher::phaseProgress(std::optional<UInt64> done, std::optional<UInt64> total,
    std::initializer_list<std::pair<std::string_view, UInt64>> keys) noexcept
{
    /// Built before the lock and released after it.
    std::vector<std::pair<String, UInt64>> published;
    try
    {
        published.reserve(keys.size());
        for (const auto & [key, value] : keys)
            if (Cas::isPublishedPhaseKey(current_phase, key))
                published.emplace_back(key, value);
    }
    catch (...)
    {
        /// Ok: without memory for the keys the update is dropped; the next one replaces what is shown.
        return;
    }
    std::lock_guard lock(scheduler.mutex);
    scheduler.live.phase.work_done = done;
    scheduler.live.phase.work_total = total;
    std::swap(scheduler.live.phase.keys, published);
}

void CasGcScheduler::LivePublisher::leaderObserved(
    UInt128 owner, std::optional<std::chrono::system_clock::time_point> last_progress) noexcept
{
    String owner_hex;
    try
    {
        owner_hex = Cas::u128ToHex(owner);
    }
    catch (...)
    {
        /// Ok: without memory for the id the sighting is dropped; the next round shows its own.
        return;
    }
    std::lock_guard lock(scheduler.mutex);
    std::swap(scheduler.live.leader_gc_id, owner_hex);
    scheduler.live.leader_last_progress_time = last_progress;
}

Cas::RoundReport CasGcScheduler::runOneRoundNow(GcRoundLogRecord::Trigger trigger)
{
    std::lock_guard round_lock(gc_round_mutex);
    /// allow_steal=false: a manual round may acquire a FREE lease or renew ITS OWN, but must never
    /// steal a live incumbent — see Cas::Gc::runRegularRound's doc comment. Dead-incumbent recovery
    /// stays the loop's job (bounded ~2*interval; loop() below passes the default allow_steal=true).
    const Cas::RoundReport report = runRoundLogged(trigger, regularRound(/*allow_steal=*/false));
    i_am_leader.store(report.acquired_lease, std::memory_order_relaxed);
    return report;
}

void CasGcScheduler::loop()
{
    setThreadName(ThreadName::CAS_GC_SCHEDULER);
    size_t consecutive_backoffs = 0;
    const auto mark_loop_exited = [this](std::string_view reason)
    {
        std::optional<bool> dropped;
        {
            std::lock_guard lock(mutex);
            dropped = closeQueueAndTakeRebuild(QueueClose::LoopExited);
            live.next_tick_time.reset();
            recordStopTime();
        }
        logDroppedRebuild(dropped, reason);
    };
    /// Why the loop leaves when it does so by a `return` other than the terminal exit.
    std::string_view loop_exit_reason = "the scheduler loop exited";
    SCOPE_EXIT({ mark_loop_exited(loop_exit_reason); });
    const auto exit_if_pool_terminal = [this, &mark_loop_exited]
    {
        if (!poolTerminalOrForgetting())
            return false;
        i_am_leader.store(false, std::memory_order_relaxed);
        /// Before the test notification below, so a test that saw the exit reads `Stopped`.
        mark_loop_exited("the pool is terminal or being forgotten");
        {
            std::lock_guard exit_lock(terminal_exit_mutex);
            loop_exited_on_terminal_for_test.store(true, std::memory_order_release);
        }
        terminal_exit_cv.notify_all();
        return true;
    };
    while (true)
    {
        {
            const auto next_tick = std::chrono::system_clock::now() + interval;
            UniqueLock lock(mutex);
            live.next_tick_time = next_tick;
            wake.wait_for(lock.getUnderlyingLock(), interval, [this]() TSA_NO_THREAD_SAFETY_ANALYSIS
                { return scheduler_state == SchedulerState::Stopped || round_requested; });
            if (scheduler_state == SchedulerState::Stopped)
                return;
            round_requested = false;
            live.last_tick_time = std::chrono::system_clock::now();
        }
        /// rev.7 §3 [C1] + rev.8 §9 item 8: self-exit the pacing loop the moment the pool reaches — or is
        /// being driven toward — ANY terminal state. A NATURAL terminal transition (`VanishedReplaced` after
        /// a foreign pool took the prefix, or `IdentityLost` once the sentinels are gone) never calls
        /// `stop()` on this scheduler: only `~Pool`/FORGET join it. Without this check the loop would tick
        /// FOREVER — `acquireOrRenewLease` throws `CORRUPTED_DATA` against the vanished `gc/state` every
        /// interval (the G2 zombie: an error-log line + a Failed round row each tick), and worse, after
        /// `VanishedReplaced` the `allow_steal=true` rounds could STEAL the FOREIGN pool's `gc/state` lease
        /// and fold/condemn/delete its objects. We also exit on a published FORGET intent
        /// (`vanishedIntentPublished`, still pre-terminal) — earliest-signal discipline — and on `IdentityLost`
        /// (rev.8: a fail-loud terminal state; the last G2-zombie case — eternal `CORRUPTED_DATA` retries
        /// against a half-erased pool — closes with it). Clearing `i_am_leader` before returning keeps
        /// `gcHealth` honest (a terminal, self-exited scheduler reports it no longer leads). The thread exits
        /// its OWN loop here — no join from this context (C6-safe); `stop()`/`~CasGcScheduler` still join the
        /// finished thread cleanly.
        if (exit_if_pool_terminal())
            return;
        if (before_tick_lock_hook_for_test)
            before_tick_lock_hook_for_test();
        /// Read under the round mutex: a manual round resets the observation as soon as the mutex is free.
        bool round_stopped_by_scheduler = false;
        /// The queued rebuild this tick runs in place of a regular round.
        std::optional<bool> rebuild_force;
        /// The adopted fold of a tick that did not fold, for the follower read after the round mutex is released.
        std::optional<Cas::AdoptedFoldSighting> fold_to_follow;
        try
        {
            /// LOW/benign: if stop() flips `scheduler_state` while we're blocked here (a concurrent manual
            /// round holds gc_round_mutex), we still run one more Scheduled round once it unblocks,
            /// before the next wait_for() observes `scheduler_state` - an accepted extra round, not a
            /// correctness issue.
            std::lock_guard round_lock(gc_round_mutex);

            /// A round that starts after the pool's teardown began would emit a Start row and be
            /// refused at its first lease request -- a row that says nothing. Checked here, under the
            /// round mutex, so it also covers the tick queued behind a manual round; the extra round
            /// on a plain `stop` (above) is a different race and stays as described.
            if (store->teardownBegun())
            {
                loop_exit_reason = "teardown";
                return;
            }

            /// Before the round, so a follower runs it too. A stop request ends it before its catalog read or its
            /// next cancel.
            const auto stop_requested = [this] { return stopRequested(); };
            try
            {
                store->cancelIdleOwnCreatingRows(stop_requested);
            }
            catch (...)
            {
                /// Nothing here may throw: a failed cleanup must not skip the round.
                try
                {
                    if (store->teardownBegun() && isTransientGcRoundError(getCurrentExceptionCode()))
                        LOG_INFO(log, "CA GC cleanup of this mount's own `Creating` rows stopped by the disk's teardown: {}",
                            getCurrentExceptionMessage(false));
                    else if (stopRequested() && isTransientGcRoundError(getCurrentExceptionCode()))
                        LOG_INFO(log, "CA GC cleanup of this mount's own `Creating` rows stopped by the scheduler's stop: {}",
                            getCurrentExceptionMessage(false));
                    else
                        tryLogCurrentException(log, "CA GC cleanup of this mount's own `Creating` rows failed (will retry next tick)");
                }
                catch (...) // NOLINT(bugprone-empty-catch)
                {
                }
            }
            /// The pass can outlast a `FORGET` intent or a terminal transition, as it can a teardown.
            if (store->teardownBegun())
            {
                loop_exit_reason = "teardown";
                return;
            }
            if (exit_if_pool_terminal())
                return;

            /// runRoundLogged emits the Start + Finish table rows (incl. the per-round
            /// ProfileEvents delta) and rethrows on a round exception (after an Aborted Finish).
            /// on_lease_acquired (onLeaseAcquired, shared with runOneRoundNow) fires the instant the
            /// lease is (re)acquired, before the fold runs - a new leader's first round is otherwise
            /// unprotected (i_am_leader would only flip below, AFTER the whole round returns), so a
            /// follower observing the frozen (owner, seq) across two of its own ticks would steal
            /// deterministically once that first round outlasts them. allow_steal defaults to true here
            /// (the loop is the ONLY caller allowed to execute the steal CAS).
            /// Only the background round: a manual round runs on a stopped scheduler too.
            gc.setStopSignal(stop_requested);
            SCOPE_EXIT({ gc.setStopSignal({}); });
            {
                /// A stop drops the request: a stopped scheduler runs no rebuild.
                std::lock_guard lock(mutex);
                if (scheduler_state == SchedulerState::Running)
                    rebuild_force = std::exchange(rebuild_request, std::nullopt);
            }
            const Cas::RoundReport report = [&]
            {
                try
                {
                    if (rebuild_force)
                        return runRoundLogged(GcRoundLogRecord::Trigger::Rebuild, rebuildRound(*rebuild_force));
                    return runRoundLogged(GcRoundLogRecord::Trigger::Scheduled, regularRound(/*allow_steal=*/true));
                }
                catch (...)
                {
                    round_stopped_by_scheduler = gc.roundStopObserved();
                    throw;
                }
            }();
            i_am_leader.store(report.acquired_lease, std::memory_order_relaxed);
            fold_to_follow = report.adopted_fold_seen;
            if (report.acquired_lease)
            {
                consecutive_backoffs = 0;
                /// A deferred round never folds -- every counter below stays zero by construction
                /// (RoundReport's own doc comment), so printing them through the SAME line as a folding
                /// round reads as "GC is dead / stuck", indistinguishable from a round that genuinely
                /// folded and found nothing. Keep the deferred case on its own, clearly-worded line
                /// instead of adding a boolean to the counters line.
                if (report.deferred)
                    LOG_DEBUG(log, "CA GC round {}: deferred (skip-unchanged; no changed shard reached the "
                        "fold threshold and no row decision was due; sealed generation re-adopted, no fold ran)",
                        report.round);
                else
                    LOG_DEBUG(log, "CA GC round {}: candidates={} deleted={} absent={} replaced={} spared={} manifests_deleted={}",
                        report.round, report.candidates, report.deleted, report.absent,
                        report.replaced, report.spared, report.manifests_deleted);
            }
            else
            {
                /// NEVER silent: a follower backing off is the normal multi-mounter state, but a
                /// pool where this scheduler never leads must be observable. The lease layer
                /// handles safety, while these messages expose a liveness problem such as every
                /// round using a new scheduler identity and never accumulating the observations
                /// needed for dead-incumbent recovery.
                ++consecutive_backoffs;
                if (consecutive_backoffs % 10 == 0)
                    LOG_INFO(log, "CA GC: lease held by another mounter for {} consecutive ticks "
                        "(normal for a follower; investigate if no mounter is reclaiming)", consecutive_backoffs);
                else
                    LOG_TRACE(log, "CA GC: lease held by another mounter (tick {})", consecutive_backoffs);
            }
        }
        catch (...)
        {
            if (tick_failure_hook_for_test)
                tick_failure_hook_for_test();
            if (store->teardownBegun() && isTransientGcRoundError(getCurrentExceptionCode()))
            {
                /// The disk is being torn down and the round was cut at its next request: expected,
                /// recorded as `Stopped` by `runRoundLogged`, not an error to raise.
                LOG_INFO(log, "CA GC round stopped by the disk's teardown: {}", getCurrentExceptionMessage(false));
                continue;
            }
            if (round_stopped_by_scheduler && isTransientGcRoundError(getCurrentExceptionCode()))
            {
                /// `SYSTEM CAS GC STOP` ended the round, as asked; `runRoundLogged` recorded it as `Stopped`.
                LOG_INFO(log, "CA GC round stopped by the scheduler's stop: {}", getCurrentExceptionMessage(false));
                continue;
            }
            if (rebuild_force)
            {
                /// The request is not kept: the operator reads the outcome in the round's `RoundFinish` row and runs
                /// the command again.
                if (!isTransientGcRoundError(getCurrentExceptionCode()))
                    i_am_leader.store(false, std::memory_order_relaxed);
                logCurrentExceptionNoThrow(log, "CA GC rebuild round failed; the request is dropped");
                continue;
            }
            /// Idempotent round - the next tick retries; failures must never kill the pacing thread.
            /// runRoundLogged already emitted the classified (Aborted/Failed) Finish row before rethrowing.
            ///
            /// Leadership is dropped only on a NON-transient failure. Dropping it on every failure
            /// silenced the advisory heartbeat for a whole interval (`heartbeatLoop` gates its pulses on
            /// `i_am_leader`), and when the failure was itself a backend outage the durable lease
            /// `(owner, seq)` was frozen too -- together exactly the two-of-two dead-leader signature
            /// `acquireOrRenewLease` steals on. A live leader blocked on a flaky store was then deposed,
            /// and every handover forces the successor into a full fold: more single-attempt conditional
            /// writes against the same flaky backend, a self-reinforcing loop. Keeping the flag keeps the
            /// pulses; the lease protocol stays authoritative -- a mounter that really died stops pulsing
            /// with or without this flag. A non-transient failure still clears it: a logic-broken leader
            /// must stay depositable, and with the flag held its heartbeat would keep beating and no
            /// follower could ever steal a lease whose holder cannot complete a round.
            /// A leader deposed during a pause fails with a transient `NETWORK_ERROR` too, so it shows `is_leader = 1`
            /// and pulses until a later round finds the other lease. Its commit is still fenced by the `gc/state` token.
            if (!isTransientGcRoundError(getCurrentExceptionCode()))
                i_am_leader.store(false, std::memory_order_relaxed);
            logCurrentExceptionNoThrow(log, "CA GC round failed (will retry next tick)");
        }
        /// Outside `gc_round_mutex`, so a slow read delays neither a manual round nor the heartbeat. The next lease
        /// observation and a `stop` wait for at most one attempt of each of its two reads.
        if (fold_to_follow && !store->teardownBegun() && !stopRequested())
        {
            const OwnerScope owner = OwnerScope::background([this]
            {
                if (stopRequested())
                    throw Exception(ErrorCodes::ABORTED, "CAS GC scheduler stopped");
            });
            statistics_follower.refresh(*store, gc.poolStatistics(), *fold_to_follow);
        }
    }
}

void CasGcScheduler::heartbeatLoop()
{
    setThreadName(ThreadName::CAS_GC_HEARTBEAT);
    /// Advance the advisory heartbeat independently of round progress. A long round updates the
    /// durable lease only when it completes, so without these pulses a follower could mistake a
    /// live leader for a dead one during the observation window. A missed pulse is harmless because
    /// the heartbeat is advisory and the next cadence retries it.
    while (true)
    {
        {
            UniqueLock lock(mutex);
            if (wake.wait_for(lock.getUnderlyingLock(), hb_interval, [this]() TSA_NO_THREAD_SAFETY_ANALYSIS
                { return scheduler_state == SchedulerState::Stopped; }))
                return;
        }
        /// rev.7 §3 [C1] + rev.8 §9 item 8: self-exit on ANY terminal (or FORGET-intent) pool, same as
        /// `loop()`. A terminal pool's advisory pulses would target a deleted `gc/hb` key (`IdentityLost`) or
        /// a FOREIGN pool's key (`VanishedReplaced`) — stop pulsing the moment the pool goes terminal.
        if (poolTerminalOrForgetting())
        {
            {
                std::lock_guard exit_lock(terminal_exit_mutex);
                hb_exited_on_terminal_for_test.store(true, std::memory_order_release);
            }
            terminal_exit_cv.notify_all();
            return;
        }
        if (!i_am_leader.load(std::memory_order_relaxed))
            continue;
        try
        {
            Cas::Gc::pulseHeartbeat(*store, gc_id);
        }
        catch (...)
        {
            /// A pulse refused by the open plane during teardown is the expected end of this loop and
            /// not a failure to report; `stop` joins it moments later. Only a TRANSIENT failure is
            /// silent, for the same fail-closed reason the round classifier refuses to relabel a
            /// non-transient one: a corrupt heartbeat that happens to coincide with a restart is an
            /// incident, and swallowing it would be the one place this teardown path hides a defect.
            const bool tearing_down = store->teardownBegun();
            if (!tearing_down || !isTransientGcRoundError(getCurrentExceptionCode()))
                logCurrentExceptionNoThrow(log, "CA GC heartbeat pulse failed (advisory; will retry)");
            if (tearing_down)
                return;
        }
    }
}

CasGcScheduler::GcHealth CasGcScheduler::gcHealth() const
{
    GcHealth h;
    h.is_leader = i_am_leader.load(std::memory_order_relaxed);
    const UInt64 last_ms = last_success_ms.load(std::memory_order_relaxed);
    h.ever_succeeded = last_ms != 0;
    if (last_ms != 0)
    {
        const UInt64 now_ms = static_cast<UInt64>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
        h.last_success_age_seconds = now_ms > last_ms ? (now_ms - last_ms) / 1000 : 0;
    }
    return h;
}

CasGcScheduler::PoolStatisticsView CasGcScheduler::poolStatistics() const
{
    return PoolStatisticsView{.head = gc.poolStatistics().head(), .is_leader = i_am_leader.load(std::memory_order_relaxed)};
}

GcLiveState CasGcScheduler::liveState() const
{
    GcLiveState s;
    bool stopped = false;
    {
        std::lock_guard lock(mutex);
        s = live;
        stopped = scheduler_state == SchedulerState::Stopped || loop_exited;
    }
    s.server_root_id = store->poolConfig().server_root_id;
    s.gc_id = Cas::u128ToHex(gc_id);
    s.is_leader = i_am_leader.load(std::memory_order_relaxed);
    if (s.attempt_in_flight)
    {
        s.state = GcLiveState::State::Running;
        /// The due time of the tick that started the attempt has passed, and a manual round runs while the loop waits.
        s.next_tick_time.reset();
    }
    else if (stopped)
        s.state = GcLiveState::State::Stopped;
    else
        s.state = s.is_leader ? GcLiveState::State::Idle : GcLiveState::State::Follower;
    return s;
}

bool CasGcScheduler::poolTerminalOrForgetting() const
{
    return store->isVanished() || store->vanishedIntentPublished()
        || store->lifecycle() == Cas::PoolLifecycle::IdentityLost;
}

bool CasGcScheduler::waitForTerminalSelfExitForTest(std::chrono::milliseconds timeout)
{
    std::unique_lock lock(terminal_exit_mutex);
    return terminal_exit_cv.wait_for(lock, timeout, [this]
    {
        return loop_exited_on_terminal_for_test.load(std::memory_order_acquire)
            && hb_exited_on_terminal_for_test.load(std::memory_order_acquire);
    });
}

}
