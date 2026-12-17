#pragma once
#include <Interpreters/SystemLog.h>
#include <Core/NamesAndTypes.h>
#include <Core/NamesAndAliases.h>
#include <Storages/ColumnsDescription.h>

#include <map>

namespace DB
{

struct ContentAddressedGarbageCollectionLogElement
{
    /// `PHASE`: one row per GC phase, emitted between the round's `START` and `FINISH` and correlated
    /// with them by `round_id`.
    enum EventType : int8_t { START = 1, FINISH = 2, PHASE = 3 };
    /// `DEFERRED`: the round acquired the GC lease and took the skip-unchanged fast path -- no fold, no
    /// pre-CAS deletes, no `gc/state` CAS. Kept distinct from `SUCCESS` so a query against this table can
    /// tell a round that genuinely folded and found nothing apart from one that never folded at all.
    /// `ABORTED`: the round threw an exception whose code names a transient condition (backend
    /// unavailability, a lost lease, a concurrent leader); the next scheduled round retries it.
    /// `STOPPED`: a transient failure observed after the disk's teardown began -- the round was cut
    /// short by a server shutdown or the storage's destructor, so neither had to wait for it;
    /// `error` carries the engine's refusal. Decommission does not arm that flag and cannot produce
    /// this outcome.
    /// `FAILED` is everything else -- fail-closed, an unclassified error reads as real.
    enum Outcome   : int8_t { UNKNOWN = 1, SUCCESS = 2, NOT_A_LEADER = 3, FAILED = 4, DEFERRED = 5, ABORTED = 6, STOPPED = 7 };
    enum Trigger   : int8_t { SCHEDULED = 1, MANUAL = 2 };

    time_t event_time = 0;
    Decimal64 event_time_microseconds = 0;

    EventType event_type = START;
    String disk_name;
    String srid;         /// server_root_id of the mount whose GC scheduler ran this round
    String gc_id;
    Trigger trigger = SCHEDULED;

    UInt64 round = 0;
    Outcome outcome = UNKNOWN;      /// UNKNOWN on START; set to SUCCESS/NOT_A_LEADER/FAILED on FINISH
    UInt64 candidates_marked = 0;
    UInt64 objects_deleted = 0;
    UInt64 objects_absent = 0;
    UInt64 objects_replaced = 0;
    UInt64 objects_spared = 0;
    UInt64 manifests_deleted = 0;   /// owner-removed manifest bodies deleted (B11 — distinct from blob deletes)
    UInt64 entries_condemned = 0;   /// retired-cursor pipeline: entries newly condemned this round
    UInt64 entries_intent_confirmed = 0;   /// rows committed `pending` this round (intent created or found, and confirmed)
    UInt64 entries_bodies_deleted = 0;   /// exact-token deletes of blob bodies of `pending` rows answered this round
    /// Counts each pending row with a failed `HEAD` or body-delete job, plus one per refused job enqueue.
    UInt64 entries_body_delete_failed = 0;
    UInt64 fence_outs = 0;          /// expired mounts fenced-out by the round's heartbeat floor
    UInt64 anomalies = 0;           /// fold clamps surfaced this round
    UInt64 duration_ms = 0;
    String error;
    Int32 error_code = 0;           /// exception code on an Aborted/Error FINISH; 0 otherwise
    std::map<String, UInt64> profile_events;   /// per-round delta (FINISH); per-phase delta (PHASE)

    String round_id;                           /// correlator for every row of one round attempt
    String phase;                              /// empty on START/FINISH
    UInt64 phase_duration_microseconds = 0;              /// PHASE rows only
    std::map<String, UInt64> phase_metrics;    /// PHASE rows only

    static std::string name() { return "ContentAddressedGarbageCollectionLog"; }
    static ColumnsDescription getColumnsDescription();
    static NamesAndAliases getNamesAndAliases();
    void appendToBlock(MutableColumns & columns) const;
};

class ContentAddressedGarbageCollectionLog : public SystemLog<ContentAddressedGarbageCollectionLogElement>
{
public:
    using Queue = SystemLogQueue<ContentAddressedGarbageCollectionLogElement>;

    ContentAddressedGarbageCollectionLog(ContextPtr context_, const SystemLogSettings & settings_);

    /// The process-wide queue, created with `settings` if none exists. Defined out of line: a static local in a
    /// header gives every shared object its own copy.
    static std::shared_ptr<Queue> getLogQueue(const SystemLogQueueSettings & settings);
    /// The queue, or null if none was created. Producers add rows only through it.
    static std::shared_ptr<Queue> tryGetLogQueue();
    /// True once the queue exists. Takes no lock and does not throw.
    static bool hasLogQueue() noexcept;
    /// Called when a CAS disk builds its GC round logger, which can be before the system logs exist: creates the
    /// queue in a server whose config has the `cas_gc_log` section, so rows emitted before the log starts are kept.
    static void createLogQueueEarly(const Context & context_);
};

}
