#pragma once
#include <base/types.h>
#include <functional>
#include <map>
#include <optional>

namespace DB::Cas
{

/// One row of `system.cas_gc_log`, as the GC scheduler emits it. Plain data with no Interpreters dependency:
/// the metadata storage adds the time and thread fields and forwards it to the `SystemLog`. `EventType` and
/// `Trigger` are stored by name; the numbers of `Status` are the stored `Enum8` values and never change.
struct GcRoundLogRecord
{
    enum class EventType : int8_t
    {
        RoundStart = 1,
        PhaseFinish = 2,
        RoundFinish = 3,
    };

    /// How the round or phase ended. A phase row is `Ok` or `Failed`; `Ok` on a phase means it returned, not that it
    /// did work.
    enum class Status : int8_t
    {
        /// It returned: a folding round folded and committed, or a rebuild rebuilt the GC state.
        Ok,
        /// Another server holds the GC lease.
        NotLeader,
        /// The ref changes since the last fold are below the fold threshold and no row decision is due.
        TooFewChanges,
        /// An exception ended it, or a rebuild was refused; `error` says why, `error_code` is 0 for a refusal that did not throw.
        Failed,
        /// A stop ended the round: `SYSTEM CAS GC STOP`, a killed manual query, or the disk's teardown.
        Cancelled,
        /// The answer of `SYSTEM CAS GC REBUILD`: the request waits for the next round. No log row has it.
        Queued,
    };

    enum class Trigger : int8_t
    {
        Scheduled = 1,
        Manual = 2,
        /// The baseline rebuild that `SYSTEM CAS GC REBUILD` queued.
        Rebuild = 3,
    };

    EventType event_type = EventType::RoundStart;
    /// The query of a manual round; empty for a scheduled one.
    String query_id;
    String disk_name;
    String server_root_id;
    String gc_id;
    /// Fresh per attempt, so it exists for an attempt that never led and for one that never committed.
    String gc_round_attempt_id;
    /// The round number the attempt works toward; 0 until the lease is held.
    UInt64 gc_round_number = 0;
    /// The generation the attempt wrote with its `gc/state`; unset when it wrote none. A `RoundFinish` row can be
    /// `Failed` with it set: the failure hit the work after the commit.
    std::optional<UInt64> gc_generation;
    Trigger trigger = Trigger::Scheduled;
    Status status = Status::Ok;
    Int32 error_code = 0;
    String error;
    UInt64 duration_microseconds = 0;
    /// Position of `phase` in the phase list of the round kind, from 1; 0 on round rows.
    UInt8 phase_number = 0;
    /// Empty on round rows.
    String phase;

    /// Counters of the attempt, on `RoundFinish` rows. On a failed attempt they hold the work done before the
    /// failure.
    UInt64 blobs_condemned = 0;
    UInt64 blobs_scheduled_for_deletion = 0;
    UInt64 blobs_deleted = 0;
    UInt64 blobs_already_absent = 0;
    UInt64 blobs_replaced = 0;
    UInt64 blobs_spared = 0;
    UInt64 blob_delete_failures = 0;
    UInt64 blob_deletes_answered = 0;
    UInt64 manifests_deleted = 0;
    UInt64 mounts_fenced = 0;
    UInt64 anomalies = 0;

    /// What the fold found, on `RoundFinish` rows; zero on an attempt that did not fold that far.
    bool is_deletion_suppressed = false;
    UInt64 namespaces_held = 0;
    UInt64 namespaces_in_frontier = 0;
    UInt64 namespaces_proven = 0;
    UInt64 blobs_pending_delete = 0;

    /// On a `RoundFinish` row: the attempt's delta. On a `PhaseFinish` row: the phase's.
    std::map<String, UInt64> profile_events;
    std::map<String, UInt64> phase_metrics;
};

using GcRoundLogger = std::function<void(const GcRoundLogRecord &)>;

}
