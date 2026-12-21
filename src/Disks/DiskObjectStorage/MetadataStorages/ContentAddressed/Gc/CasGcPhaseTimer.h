#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcCounters.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcPhaseNames.h>
#include <Common/ProfileEvents.h>
#include <Common/Stopwatch.h>
#include <base/types.h>
#include <exception>
#include <initializer_list>
#include <map>
#include <optional>
#include <string_view>
#include <utility>

namespace DB::Cas
{

/// Times ONE GC phase and emits a `GcPhaseRecord` through the round's sink on destruction. Shows the phase in the
/// round's live state while it runs; the phase ends there on destruction, also while an exception unwinds.
///
/// The `ProfileEvents` delta is a snapshot difference of `gcAttemptCounters`: the attempt's thread group,
/// so it includes the requests of GC I/O workers. It holds what any thread of the group published between
/// the phase's start and end: a read-ahead job issued in one phase and run in the next is counted in the
/// next. Empty on a thread without a `ThreadStatus`.
///
/// The record is emitted from the destructor, so a phase that threw still produces its record, marked failed,
/// while the stack unwinds; the exception itself is reported by the round.
///
/// Cost per phase: one `Stopwatch` and two counters snapshots, against phases that each perform network
/// I/O. Always on; no setting, deliberately -- a knob whose default nobody remembers is how
/// instrumentation degrades to silence.
class GcPhaseTimer
{
public:
    /// `hooks` is `Gc::phase_hooks`, which outlives every timer of the round (the scheduler clears it only
    /// after `runRegularRound` returns).
    GcPhaseTimer(const GcPhaseHooks & hooks, GcPhase phase_)
        : sink(hooks.sink), live(hooks.live), kind(phase_), round_kind(hooks.round_kind), phase(gcPhaseName(phase_))
        , counters(gcAttemptCounters())
        , exceptions_at_start(std::uncaught_exceptions())
    {
        /// Instrumentation never changes the round: a phase after the round's commit must run even when its
        /// snapshot or its publication fails.
        try
        {
            if (counters)
                before.emplace(counters->getPartiallyAtomicSnapshot());
        }
        catch (...) // NOLINT(bugprone-empty-catch)
        {
        }
        try
        {
            if (live)
                live->phaseStarted(kind, round_kind);
        }
        catch (...) // NOLINT(bugprone-empty-catch)
        {
        }
    }

    GcPhaseTimer(const GcPhaseTimer &) = delete;
    GcPhaseTimer & operator=(const GcPhaseTimer &) = delete;

    /// Record one phase-specific count. Overwrites a previous value for the same key. Without memory the count is lost.
    void metric(std::string_view key, UInt64 value) noexcept
    {
        try
        {
            metrics[String(key)] = value;
        }
        catch (...) // NOLINT(bugprone-empty-catch)
        {
        }
    }

    /// Shows the phase's progress in the round's live state. Call it after a store request or once per batch of
    /// in-memory steps, never per in-memory step: each call takes the scheduler's mutex.
    void publish(std::optional<UInt64> done, std::optional<UInt64> total,
                 std::initializer_list<std::pair<std::string_view, UInt64>> keys = {}) noexcept
    {
        if (live)
            live->phaseProgress(done, total, keys);
    }

    ~GcPhaseTimer()
    {
        if (live)
            live->phaseEnded();
        if (!sink)
            return;
        /// Best-effort, exactly like the round-row sink: instrumentation must never break GC, and this
        /// runs in a destructor that may already be unwinding a round exception.
        try
        {
            GcPhaseRecord rec;
            rec.kind = kind;
            rec.round_kind = round_kind;
            rec.phase = phase;
            rec.duration_us = watch.elapsedMicroseconds();
            /// More exceptions in flight than at the start: one left the phase. A phase that runs during an
            /// unwind that began before it, and returns, did not fail.
            rec.failed = std::uncaught_exceptions() > exceptions_at_start;
            rec.metrics = std::move(metrics);
            if (counters && before)
                rec.profile_events = gcCountersDifference(*before, counters->getPartiallyAtomicSnapshot());
            sink(rec);
        }
        catch (...) // NOLINT(bugprone-empty-catch)
        {
        }
    }

private:
    const GcPhaseSink & sink;
    GcLivePublisher * const live;
    const GcPhase kind;
    const GcRoundKind round_kind;
    const char * phase;
    /// Read in both the constructor and the destructor, so both snapshots come from the same counters.
    const ProfileEvents::Counters * counters;
    const int exceptions_at_start;
    Stopwatch watch{CLOCK_MONOTONIC};
    /// Empty when the snapshot failed: a default `Snapshot` allocates, so it is not built up front.
    std::optional<ProfileEvents::Counters::Snapshot> before;
    std::map<String, UInt64> metrics;
};

}
