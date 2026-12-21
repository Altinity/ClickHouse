#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcCounters.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcRoundLogRecord.h>
#include <Common/ProfileEvents.h>
#include <Common/ThreadStatus.h>
#include <base/types.h>
#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace DB::Cas
{

/// The GC phase a round is in now. Replaced as a whole at each phase start, so a reader never sees one phase's
/// progress under another phase's name.
struct GcLivePhase
{
    /// Empty between phases.
    String name;
    /// Place of the phase in `gcRoundPhases` of its round kind, from 1; 0 between phases.
    UInt8 number = 0;
    std::chrono::steady_clock::time_point start;
    std::optional<UInt64> work_done;
    std::optional<UInt64> work_total;
    std::vector<std::pair<String, UInt64>> keys;
};

/// What the GC scheduler of one disk is doing now: one row of `system.cas_gc`. `CasGcScheduler::liveState`
/// returns a copy; reading it does no store I/O.
struct GcLiveState
{
    enum class State : int8_t
    {
        Running = 1,
        Idle = 2,
        Follower = 3,
        Stopped = 4,
        /// The disk has no scheduler. Never returned by a scheduler.
        Disabled = 5,
    };

    using SystemTime = std::chrono::system_clock::time_point;

    /// First match: a round attempt in flight, the scheduler stopped or its loop exited, this server leads.
    State state = State::Disabled;
    String server_root_id;
    String gc_id;
    /// Whether this server held the GC lease at its last round.
    bool is_leader = false;
    String leader_gc_id;
    std::optional<SystemTime> leader_last_progress_time;
    /// Last tick of the scheduler's loop. A manual round is not a tick.
    std::optional<SystemTime> last_tick_time;
    /// Empty when the loop is not waiting for a tick, and while a round attempt runs.
    std::optional<SystemTime> next_tick_time;
    /// When the scheduler stopped, by `stop` or by its loop exiting; the first of them if both happened. Empty until it
    /// was stopped after a start, and again after the next start. `stopped_since` is the same moment on the monotonic clock.
    std::optional<SystemTime> gc_stopped_since;
    std::optional<std::chrono::steady_clock::time_point> stopped_since;

    /// The fields of the attempt in flight; all empty or zero when `attempt_in_flight` is false.
    bool attempt_in_flight = false;
    String gc_round_attempt_id;
    /// The round number the attempt works toward; empty until the lease phase ends.
    std::optional<UInt64> gc_round_number;
    GcRoundLogRecord::Trigger trigger = GcRoundLogRecord::Trigger::Scheduled;
    String query_id;
    std::optional<SystemTime> round_start_time;
    std::chrono::steady_clock::time_point round_start;
    GcLivePhase phase;
    /// Length of `gcRoundPhases` of the attempt's round kind.
    UInt8 phases_in_round = 0;
    /// The thread group the attempt counts in: its own for a scheduled round, the query's for a manual one. A copy
    /// keeps the group, and so its counters, alive after the attempt ends.
    ThreadGroupPtr round_group;
    /// The group's counters when the attempt started; a manual round's query counted before it.
    std::shared_ptr<const ProfileEvents::Counters::Snapshot> round_baseline;

    /// How the last attempt that finished here ended; empty before one.
    std::optional<GcRoundLogRecord::Status> last_round_status;
    std::optional<SystemTime> last_round_end_time;
    std::optional<UInt64> last_round_duration_microseconds;
    Int32 last_error_code = 0;
    String last_error;
    /// End and duration of the last attempt that led a round: `Ok` or `TooFewChanges`.
    std::optional<SystemTime> last_success_time;
    std::optional<UInt64> last_led_round_duration_microseconds;
    /// Consecutive finished attempts that ended `TooFewChanges`.
    UInt64 too_few_changes_rounds = 0;

    /// What the attempt counted so far; empty when no attempt is in flight. Reads the group's counters, so call it
    /// on a copy, never under the scheduler's mutex.
    std::map<String, UInt64> roundProfileEvents() const
    {
        if (!round_group || !round_baseline)
            return {};
        return gcCountersDifference(*round_baseline, round_group->performance_counters.getPartiallyAtomicSnapshot());
    }
};

}
