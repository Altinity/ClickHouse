#include <Interpreters/ContentAddressedGarbageCollectionLog.h>
#include <Interpreters/ContentAddressedEnumDataType.h>
#include <base/EnumReflection.h>
#include <base/getFQDNOrHostName.h>
#include <DataTypes/DataTypeDate.h>
#include <DataTypes/DataTypeDateTime.h>
#include <DataTypes/DataTypeDateTime64.h>
#include <DataTypes/DataTypeEnum.h>
#include <DataTypes/DataTypeLowCardinality.h>
#include <DataTypes/DataTypeMap.h>
#include <DataTypes/DataTypeNullable.h>
#include <DataTypes/DataTypeString.h>
#include <DataTypes/DataTypesNumber.h>
#include <Common/DateLUTImpl.h>

#include <cstddef>
#include <new>

namespace ProfileEvents
{
    extern const Event CASGCLogEarlyLimitReached;
}

namespace DB
{

namespace
{

using Rec = Cas::GcRoundLogRecord;

Map mapOf(const std::map<String, UInt64> & entries)
{
    Map map;
    map.reserve(entries.size());
    for (const auto & [key, value] : entries)
        map.push_back(Tuple{key, value});
    return map;
}

}

DataTypePtr ContentAddressedGarbageCollectionLogElement::statusDataType()
{
    return enumDataType<Rec::Status>();
}

DataTypePtr ContentAddressedGarbageCollectionLogElement::triggerDataType()
{
    return std::make_shared<DataTypeLowCardinality>(std::make_shared<DataTypeString>());
}

String ContentAddressedGarbageCollectionLogElement::triggerName(Cas::GcRoundLogRecord::Trigger trigger)
{
    return String(magic_enum::enum_name(trigger));
}

ColumnsDescription ContentAddressedGarbageCollectionLogElement::getColumnsDescription()
{
    auto lc_string = std::make_shared<DataTypeLowCardinality>(std::make_shared<DataTypeString>());
    auto string = std::make_shared<DataTypeString>();
    auto uint64 = std::make_shared<DataTypeUInt64>();
    auto uint8 = std::make_shared<DataTypeUInt8>();
    auto counters_map = std::make_shared<DataTypeMap>(lc_string, uint64);

    return ColumnsDescription
    {
        {"hostname", lc_string, "Host name of the server that ran the round."},
        {"event_date", std::make_shared<DataTypeDate>(), "Event date."},
        {"event_time", std::make_shared<DataTypeDateTime>(), "Event time."},
        {"event_time_microseconds", std::make_shared<DataTypeDateTime64>(6), "Event time with microseconds."},
        {"query_id", string, "The `SYSTEM CAS GC RUN` query of a manual round; empty for a scheduled round."},
        {"thread_id", uint64, "OS thread that made the row."},
        {"thread_name", string, "Name of the thread that made the row."},
        {"event_type", lc_string,
            "`RoundStart`, `PhaseFinish` (one per phase the attempt reached) or `RoundFinish`."},
        {"phase_number", uint8,
            "Position of the phase in the phase list of the round kind (a folding round or the rebuild), from 1; 0 on round rows."},
        {"phase", lc_string, "The phase a `PhaseFinish` row describes; empty on round rows."},
        {"status", statusDataType(),
            "How the round or phase ended. `Ok`: it returned; a rebuild round is `Ok` when it rebuilt the GC state. `NotLeader`: another server holds the GC lease. "
            "`TooFewChanges`: too few ref changes to fold and no row decision due. `Failed`: an exception ended it, or a rebuild was refused. "
            "`Cancelled`: `SYSTEM CAS GC STOP`, a killed query or the disk's teardown stopped it. "
            "A `RoundStart` row is `Ok`; "
            "a phase row is `Ok` or `Failed`."},
        {"error_code", std::make_shared<DataTypeInt32>(), "Exception code of a `Failed` or `Cancelled` round; 0 on other rows, on phase rows, and on a refusal that did not throw."},
        {"error", string, "Why the round failed or was refused: the exception message, or the refusal of a rebuild. A rebuild "
                          "`NotLeader` row says that another GC leader holds the lease. Empty on phase rows."},
        {"duration_microseconds", uint64, "Duration of the phase or of the round."},
        {"disk_name", lc_string, "Content-addressed disk the round ran on."},
        {"server_root_id", lc_string, "Server root of the server whose GC scheduler ran the round."},
        {"gc_id", string, "Id of the GC scheduler that ran the round."},
        {"gc_round_attempt_id", string,
            "Id of the round attempt; every row of one attempt carries it, and so do its rows in `system.cas_log`."},
        {"gc_round_number", uint64,
            "The GC round the attempt works toward; 0 until the attempt knows it: a folding round once it holds the GC lease, a "
            "rebuild after reading the owners. Attempts that did not commit can share it."},
        {"gc_generation", std::make_shared<DataTypeNullable>(uint64),
            "On a `RoundFinish` row, the generation the attempt wrote with the GC state; NULL when it wrote none. "
            "A `Failed` or `Cancelled` row can have it: the exception came after the commit."},
        {"trigger", triggerDataType(), "`Scheduled` (background tick), `Manual` (`SYSTEM CAS GC RUN`) or `Rebuild` (`SYSTEM CAS GC REBUILD`)."},
        {"blobs_condemned", uint64, "Blobs the attempt marked for deletion."},
        {"blobs_scheduled_for_deletion", uint64, "Condemned blobs whose deletion intent the attempt confirmed."},
        {"blobs_deleted", uint64, "Blob deletes the store answered as removed."},
        {"blobs_already_absent", uint64, "Blob deletes the store answered as already gone."},
        {"blobs_replaced", uint64, "Blob deletes refused because the body has a newer version."},
        {"blobs_spared", uint64, "Condemned blobs referenced again and left alone."},
        {"blob_delete_failures", uint64, "Pending rows with a failed `HEAD` or blob delete job, plus one per refused job enqueue. A failure fails the round."},
        {"blob_deletes_answered", uint64, "Blob deletes that got any answer."},
        {"manifests_deleted", uint64, "Manifests of removed parts whose delete request returned; a batch delete does not tell removed from already absent."},
        {"mounts_fenced", uint64, "Mounts with an expired lease that the attempt fenced."},
        {"anomalies", uint64, "Fold anomalies the attempt recorded; the round survives them."},
        {"is_deletion_suppressed", uint8, "1 when the fold closed the gate on deleting blobs and objects for this attempt."},
        {"namespaces_held", uint64, "Namespaces the fold holds: their ref changes are not folded until the hold clears."},
        {"namespaces_in_frontier", uint64, "Namespaces the fold had to read to the end of their ref changes."},
        {"namespaces_proven", uint64, "Namespaces of the frontier the fold read to the end. Fewer than `namespaces_in_frontier` closes the deletion gate."},
        {"blobs_pending_delete", uint64, "Blobs with a confirmed deletion intent in the GC state the fold wrote; durable only when `gc_generation` is set."},
        {"phase_metrics", counters_map, "Counts of the phase on a `PhaseFinish` row."},
        {"ProfileEvents", counters_map,
            "Counters of the attempt (`RoundFinish`) or of the phase (`PhaseFinish`), requests of GC worker threads included. "
            "Phase rows do not sum to the round row."},
    };
}

void ContentAddressedGarbageCollectionLogElement::appendToBlock(MutableColumns & columns) const
{
    const Rec & r = record;
    size_t i = 0;
    columns[i++]->insert(getFQDNOrHostName());
    columns[i++]->insert(DateLUT::instance().toDayNum(event_time).toUnderType());
    columns[i++]->insert(event_time);
    columns[i++]->insert(event_time_microseconds);
    columns[i++]->insert(r.query_id);
    columns[i++]->insert(thread_id);
    columns[i++]->insert(thread_name);
    columns[i++]->insert(String(magic_enum::enum_name(r.event_type)));
    columns[i++]->insert(r.phase_number);
    columns[i++]->insert(r.phase);
    columns[i++]->insert(static_cast<Int8>(r.status));
    columns[i++]->insert(r.error_code);
    columns[i++]->insert(r.error);
    columns[i++]->insert(r.duration_microseconds);
    columns[i++]->insert(r.disk_name);
    columns[i++]->insert(r.server_root_id);
    columns[i++]->insert(r.gc_id);
    columns[i++]->insert(r.gc_round_attempt_id);
    columns[i++]->insert(r.gc_round_number);
    columns[i++]->insert(r.gc_generation ? Field(*r.gc_generation) : Field());
    columns[i++]->insert(triggerName(r.trigger));
    columns[i++]->insert(r.blobs_condemned);
    columns[i++]->insert(r.blobs_scheduled_for_deletion);
    columns[i++]->insert(r.blobs_deleted);
    columns[i++]->insert(r.blobs_already_absent);
    columns[i++]->insert(r.blobs_replaced);
    columns[i++]->insert(r.blobs_spared);
    columns[i++]->insert(r.blob_delete_failures);
    columns[i++]->insert(r.blob_deletes_answered);
    columns[i++]->insert(r.manifests_deleted);
    columns[i++]->insert(r.mounts_fenced);
    columns[i++]->insert(r.anomalies);
    columns[i++]->insert(static_cast<UInt8>(r.is_deletion_suppressed));
    columns[i++]->insert(r.namespaces_held);
    columns[i++]->insert(r.namespaces_in_frontier);
    columns[i++]->insert(r.namespaces_proven);
    columns[i++]->insert(r.blobs_pending_delete);
    columns[i++]->insert(mapOf(r.phase_metrics));
    columns[i++]->insert(mapOf(r.profile_events));
}

ContentAddressedGarbageCollectionLog::ContentAddressedGarbageCollectionLog(ContextPtr context_, const SystemLogSettings & settings_)
    : SystemLog<ContentAddressedGarbageCollectionLogElement>(context_, settings_, logQueue().queueForLog(settings_.queue_settings))
{
}

ContentAddressedGarbageCollectionLog::~ContentAddressedGarbageCollectionLog()
{
    if (logQueue().state() == CasSystemLogQueue<ContentAddressedGarbageCollectionLogElement>::State::Consuming)
        logQueue().markClosed();
    /// The flush thread can hold `prepare_mutex`; join it before that member is destroyed.
    stopFlushThread();
}

void ContentAddressedGarbageCollectionLog::startup()
{
    SystemLog<ContentAddressedGarbageCollectionLogElement>::startup();
    logQueue().markConsuming();
}

void ContentAddressedGarbageCollectionLog::shutdown()
{
    logQueue().markClosed();
    SystemLog<ContentAddressedGarbageCollectionLogElement>::shutdown();
}

void ContentAddressedGarbageCollectionLog::prepareTable()
{
    std::lock_guard lock(prepare_mutex);
    SystemLog<ContentAddressedGarbageCollectionLogElement>::prepareTable();
}

CasSystemLogQueue<ContentAddressedGarbageCollectionLogElement> & ContentAddressedGarbageCollectionLog::logQueue()
{
    /// Never destroyed: a pool thread can still deliver a row while statics are destroyed at exit.
    alignas(CasSystemLogQueue<ContentAddressedGarbageCollectionLogElement>) static std::byte storage[sizeof(CasSystemLogQueue<ContentAddressedGarbageCollectionLogElement>)];
    static auto * const instance = new (storage) CasSystemLogQueue<ContentAddressedGarbageCollectionLogElement>("cas_gc_log", ProfileEvents::CASGCLogEarlyLimitReached);
    /// A queue no log took must not outlive statics: its logger would keep the server log channel open forever.
    static const CasSystemLogQueue<ContentAddressedGarbageCollectionLogElement>::ReleaseAtExit release_at_exit(*instance);
    return *instance;
}

}
