#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcLiveState.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcRoundLogRecord.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasReportFields.h>
#include <Common/ThreadPool.h>
#include <Interpreters/Context_fwd.h>
#include <base/types.h>
#include <base/defines.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <span>

namespace DB::Cas
{

/// True when an exception code names a condition that clears by itself -- the backend was unreachable
/// or slow, or another actor legitimately moved shared state -- so the next scheduled round is the
/// retry. False for everything else, deliberately including any code not on the list: an unrecognised
/// failure must read as a real one.
bool isTransientGcRoundError(int code);

/// The answer of `SYSTEM CAS GC REBUILD`: the request this server's scheduler queued.
struct RebuildRequestReport
{
    /// The identity of the scheduler that runs the request; the `gc_id` of its `system.cas_gc_log` rows.
    String gc_id;
    /// The flag of the request now queued: the OR of the requests it joined, not the caller's own.
    bool is_forced = false;
    /// Whether a request was already queued, so this one merged into it.
    bool joined = false;
};

/// Columns of `SYSTEM CAS GC REBUILD` after `disk_name`.
std::span<const ReportField<RebuildRequestReport>> rebuildRequestReportFields();

/// Paces regular content-addressed garbage-collection rounds for one pool. The scheduler does not
/// implement the GC protocol: `Cas::Gc` owns lease acquisition, work deduplication, and the
/// split-brain-safe round operations, so schedulers on different mounters may run independently.
/// This class waits for a tick, runs one round, records its result, and retries after exceptions;
/// round operations are idempotent, while `LOGICAL_ERROR` exceptions remain visible in the log.
///
/// The `ProfileEvents` of a round's rows are differences of the attempt's thread group counters
/// (`gcAttemptCounters`), so they include the GC I/O workers. On a thread without a `ThreadStatus` they are
/// omitted rather than making the GC round fail.
class CasGcScheduler
{
public:
    CasGcScheduler(
        Cas::PoolPtr store_,
        std::chrono::seconds interval_,
        const String & log_name,
        String disk_name_,
        GcRoundLogger logger_ = {},
        ContextPtr global_context_ = nullptr);
    ~CasGcScheduler();

    /// Starts the periodic round and heartbeat workers. Calling `start` more than once while the
    /// scheduler is running is a no-op; after `stop`, it may be started again on the SAME instance --
    /// the persistent `gc` observer and `gc_id` are preserved, so the lease's observation-window
    /// protocol continues across a stop/start (`SYSTEM CAS GC START`).
    void start();

    /// Stops both workers, wakes them if they are waiting, and joins them before returning. It is
    /// safe to call `stop` when the scheduler is not running and from the destructor. It also clears
    /// the in-process `i_am_leader` hint (after the joins), so a stopped scheduler reports it no longer
    /// leads GC; the durable `gc/state` lease is untouched (`SYSTEM CAS GC STOP`). A rebuild request still queued is
    /// dropped and logged with `reason`.
    void stop(std::string_view reason);

    /// The first half of `stop`: marks the scheduler stopped and wakes its workers without waiting for them. The
    /// round in flight ends at its next stop check. A caller that must wait for a lock a manual round holds calls
    /// this first, so the rebuild that manual round waits behind ends. `stop` still joins. A rebuild request still
    /// queued is dropped and logged with `reason`.
    void requestStop(std::string_view reason);

    /// Whether `stop` was called since the last `start`. A background round asks it between ref-intake steps,
    /// so `stop` does not wait for a long intake to finish.
    bool stopRequested();

    /// Wake the periodic worker so it starts the next ordinary round promptly. This does not create a
    /// second execution path: the same worker, lease protocol, and `gc_round_mutex` remain the sole
    /// scheduled-round authority. Requests coalesce into one boolean while a round is pending.
    void requestRoundSoon();

    /// Test/diagnostics hook: run ONE round synchronously on the caller's thread. Returns the round
    /// report so the SYSTEM command / tests can inspect it. Emits a Start + Finish record.
    Cas::RoundReport runOneRoundNow(GcRoundLogRecord::Trigger trigger = GcRoundLogRecord::Trigger::Manual);

    /// Queues a baseline rebuild that the loop runs as its next round, with trigger `Rebuild`, and wakes the loop.
    /// Reads `gc/state` once and throws `BAD_ARGUMENTS` with the refusal when the scheduler is stopped, when the
    /// state is readable and `force` is false, or when another identity holds the lease; a state of a newer format
    /// throws `UNKNOWN_FORMAT_VERSION`. An absent or undecodable state is queued with or without `force`. The
    /// request is held in memory only and coalesces with one already queued; `stop` drops it.
    RebuildRequestReport queueRebuild(bool force);

    /// Per-disk GC health for the `CASGC*_<disk>` asynchronous metrics; per scheduler, so disks do not share a gauge.
    struct GcHealth
    {
        bool is_leader = false;
        /// A round completed as leader, `TooFewChanges` included; gates every use of the age.
        bool ever_succeeded = false;
        UInt64 last_success_age_seconds = 0;   /// seconds since the last led round; meaningful only when `ever_succeeded`
    };
    /// Local health indicators, not durable GC state.
    GcHealth gcHealth() const;

    /// The pool statistics head this server shows, and whether it held the GC lease at its last round.
    struct PoolStatisticsView
    {
        std::optional<Cas::FoldStatsHead> head;
        bool is_leader = false;
    };
    /// For the asynchronous metrics and `system.cas_gc`. No store I/O; takes only the slot's short lock.
    PoolStatisticsView poolStatistics() const;

    /// A copy of what this scheduler does now, for `system.cas_gc`. Takes only the short `mutex`: never waits for a
    /// round, a stop or store I/O.
    GcLiveState liveState() const;

    /// Whether GC is quiescent right now: TRUE iff NO round is currently in flight on this scheduler
    /// (`round_in_flight` is held for the WHOLE round body via `SCOPE_EXIT` in `runRoundLogged`, on both the
    /// success and the exception path). Used by the `SYSTEM CAS FORGET` / `GC STOP` tests to
    /// prove the scheduler's worker threads were joined — no round can be mid-flight once `stop()` returned.
    bool isQuiescent() const { return !round_in_flight.load(std::memory_order_acquire); }

    /// Test seam: force the in-flight-round flag `isQuiescent` reads, so a test can drive
    /// "running round => not quiescent" without spinning up a real round against a live backend.
    void setRoundInFlightForTest(bool v) { round_in_flight.store(v, std::memory_order_release); }

    /// Test seam (rev.7 §3 [C1]): block up to `timeout` for BOTH the pacing and heartbeat loops to have
    /// SELF-EXITED via the terminal-lifecycle check — a `Vanished` pool or a published FORGET intent — as
    /// opposed to exiting through `stop()` transitioning `scheduler_state` to `Stopped`. Returns false on timeout. Predicate-based
    /// wait (no sleeps); the loops set their flag under `terminal_exit_mutex` before notifying, so there is
    /// no lost-wakeup window. Lets a test prove the self-exit path fired without relying on any wall-clock
    /// delay.
    bool waitForTerminalSelfExitForTest(std::chrono::milliseconds timeout);

    /// Runs `hook` on the round worker at every tick, after its stop check and before it takes the round mutex.
    /// Set it before `start`.
    void setBeforeTickLockHookForTest(std::function<void()> hook) { before_tick_lock_hook_for_test = std::move(hook); }

    /// Runs `hook` on the round worker when a tick fails, after the round mutex is released and before the
    /// failure is logged. Set it before `start`.
    void setTickFailureHookForTest(std::function<void()> hook) { tick_failure_hook_for_test = std::move(hook); }

private:
    enum class SchedulerState
    {
        Stopped,
        Running
    };

    /// Waits for the configured interval, runs scheduled rounds while the scheduler is active, and
    /// logs exceptions before continuing with the next tick. The round lock serializes this worker
    /// with `runOneRoundNow` because the persistent `gc` object is not thread-safe.
    void loop();

    /// While this scheduler believes it owns the lease, periodically advances the advisory
    /// heartbeat independently of round progress. The cadence is shorter than the lease
    /// observation window, so a long round does not look like a dead leader to another scheduler.
    /// Heartbeat failures are advisory and are retried on the next cadence.
    void heartbeatLoop();

    /// The pool is terminal, or a `FORGET` has published its intent: both loops exit, and no round starts.
    bool poolTerminalOrForgetting() const;

    /// Runs synchronously when `Cas::Gc` acquires or renews the lease, before the round's potentially
    /// long fold begins. It marks this scheduler as the heartbeat owner and sends the first pulse
    /// immediately; otherwise a new leader's first round could appear inactive until it returned.
    /// The same hook is used by scheduled and manual rounds so both acquisition paths are protected.
    void onLeaseAcquired();

    /// Runs the round of one attempt into `report` and returns how it ended. Fills `error` when the round returned
    /// without doing what it was run for, and sets `is_refused_before_lease` when it refused before taking the GC lease.
    using RoundBody = std::function<GcRoundLogRecord::Status(
        Cas::RoundReport & report, const String & round_attempt_id, String & error, bool & is_refused_before_lease)>;

    /// One round attempt: the kind of round its body runs, known before the body's first request, and the body.
    struct Round
    {
        Cas::GcRoundKind kind;
        RoundBody body;
    };

    /// Run one round through the full logging path (Start record, phase records, Finish record with the
    /// attempt's `ProfileEvents` difference). Used by BOTH loop() and runOneRoundNow. Logging is best-effort - the logger sink
    /// never throws into the round. Rethrows a round exception (after emitting an Aborted Finish).
    Cas::RoundReport runRoundLogged(GcRoundLogRecord::Trigger trigger, const Round & round);

    /// A regular round: `Folding` kind and its body. `allow_steal` is forwarded to `Cas::Gc::runRegularRound` verbatim (see its doc
    /// comment).
    Round regularRound(bool allow_steal);

    /// The queued rebuild round: `Rebuild` kind and its body.
    Round rebuildRound(bool force);

    /// Writes the phase of the attempt in flight into `live`.
    class LivePublisher final : public GcLivePublisher
    {
    public:
        explicit LivePublisher(CasGcScheduler & scheduler_) : scheduler(scheduler_) {}
        void phaseStarted(Cas::GcPhase phase, Cas::GcRoundKind round_kind) noexcept override;
        void phaseEnded() noexcept override;
        void roundNumberKnown(UInt64 round) noexcept override;
        void phaseProgress(std::optional<UInt64> done, std::optional<UInt64> total,
                           std::initializer_list<std::pair<std::string_view, UInt64>> keys) noexcept override;
        void leaderObserved(UInt128 owner, std::optional<std::chrono::system_clock::time_point> last_progress) noexcept override;

    private:
        CasGcScheduler & scheduler;
        /// The phase whose keys `phaseProgress` may show.
        Cas::GcPhase current_phase = Cas::GcPhase::AcquireLease;
    };

    /// Ends the attempt in `live` and records how it finished. A `Failed` attempt counts in `CASGCRoundsFailed` unless
    /// it was refused before taking the GC lease.
    void publishAttemptEnd(const GcRoundLogRecord & fin, bool is_refused_before_lease) noexcept;

    const Cas::PoolPtr store;
    const std::chrono::seconds interval;
    const std::chrono::milliseconds hb_interval;   /// advisory heartbeat cadence, interval / 4 with a 50 ms minimum
    const LoggerPtr log;
    const UInt128 gc_id;
    const String disk_name;
    const GcRoundLogger logger;
    /// For the thread group of a round run on a thread without one. Weak, because the disk that owns this
    /// scheduler must not keep the server's context alive. Null in unit tests that build no context.
    const ContextWeakPtr global_context;
    /// A failed attach to a round's thread group is logged once per scheduler.
    std::atomic<bool> attempt_group_attach_failure_logged{false};

    /// One persistent Gc for BOTH loop() and runOneRoundNow: the lease's observation-window steal
    /// protocol REQUIRES a stable observer (it compares the lease across consecutive runRegularRound
    /// calls of the same instance). A throwaway per call could never recover a dead-incumbent lease.
    Cas::Gc gc;
    /// Serializes the manual round against the background round so the two never touch the single
    /// (not-thread-safe) `gc` concurrently. Distinct from `mutex`: the loop releases `mutex` before
    /// the round so stop()/heartbeatLoop are not blocked, so the round cannot hold `mutex`.
    std::mutex gc_round_mutex;
    /// Used by the loop thread only, after it released `gc_round_mutex`.
    Cas::PoolStatisticsFollower statistics_follower;

    std::mutex threads_mutex;
    ThreadFromGlobalPool thread TSA_GUARDED_BY(threads_mutex);
    ThreadFromGlobalPool hb_thread TSA_GUARDED_BY(threads_mutex);

    mutable std::mutex mutex;
    std::condition_variable wake;
    SchedulerState scheduler_state TSA_GUARDED_BY(mutex) = SchedulerState::Stopped;
    bool round_requested TSA_GUARDED_BY(mutex) = false;   /// coalesced external wake request
    /// The `force` flag of the rebuild the next tick runs; empty when none is queued.
    std::optional<bool> rebuild_request TSA_GUARDED_BY(mutex);
    /// The loop returned, by `stop` or by itself on a terminal pool; `scheduler_state` stays `Running` in the latter.
    bool loop_exited TSA_GUARDED_BY(mutex) = false;
    /// Only assignments and one copy under `mutex`: no I/O, no logging. `state`, `is_leader` and the identity
    /// fields are filled by `liveState`.
    GcLiveState live TSA_GUARDED_BY(mutex);

    /// Keeps the first stop time when the scheduler stops more than once.
    void recordStopTime() TSA_REQUIRES(mutex);

    enum class QueueClose
    {
        Stopped,
        LoopExited,
    };
    /// Closes the queue and takes the rebuild request out of it, in one critical section: `queueRebuild` admits
    /// under the same `mutex` and refuses once the queue is closed, so no request can arrive after the take.
    /// The caller logs a taken request with `logDroppedRebuild`, after it released `mutex`.
    std::optional<bool> closeQueueAndTakeRebuild(QueueClose how) TSA_REQUIRES(mutex);
    void logDroppedRebuild(const std::optional<bool> & taken, std::string_view reason) const;
    LivePublisher live_publisher{*this};
    /// Set by the round worker and read by the heartbeat worker. It is only an in-process hint: the
    /// durable lease remains the authority, and a failed round clears the hint before retrying.
    std::atomic<bool> i_am_leader{false};

    /// Set true for the whole body of one round (`runRoundLogged`, held across the `gc_round_mutex`
    /// critical section a scheduled or manual round runs under) and cleared when it returns, on the
    /// success AND exception paths. Read by `isQuiescent` (the FORGET / GC-STOP join-completion signal).
    std::atomic<bool> round_in_flight{false};

    /// rev.7 §3 [C1] test-observation seam: set (under `terminal_exit_mutex`) by `loop`/`heartbeatLoop`
    /// respectively when they SELF-EXIT via the terminal-lifecycle check, NOT when `stop()` flips
    /// `scheduler_state` to `Stopped`. `waitForTerminalSelfExitForTest` waits on `terminal_exit_cv` for BOTH, so a test proves
    /// the self-exit path fired without any sleep. Purely diagnostic; production behavior never reads them.
    std::atomic<bool> loop_exited_on_terminal_for_test{false};
    std::atomic<bool> hb_exited_on_terminal_for_test{false};
    std::mutex terminal_exit_mutex;
    std::condition_variable terminal_exit_cv;
    /// See `setBeforeTickLockHookForTest`. Empty in production.
    std::function<void()> before_tick_lock_hook_for_test;
    /// See `setTickFailureHookForTest`. Empty in production.
    std::function<void()> tick_failure_hook_for_test;

    /// Steady-clock timestamp of the last round that acquired the lease; zero means never.
    std::atomic<UInt64> last_success_ms{0};
};

}
