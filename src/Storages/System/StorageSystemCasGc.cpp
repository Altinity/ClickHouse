#include <Storages/System/StorageSystemCasGc.h>

#include <Core/Field.h>
#include <DataTypes/DataTypeDateTime.h>
#include <DataTypes/DataTypeDateTime64.h>
#include <DataTypes/DataTypeEnum.h>
#include <DataTypes/DataTypeLowCardinality.h>
#include <DataTypes/DataTypeMap.h>
#include <DataTypes/DataTypeNullable.h>
#include <DataTypes/DataTypeString.h>
#include <DataTypes/DataTypesNumber.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/CasDiskMetrics.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Interpreters/Context.h>
#include <Interpreters/ContentAddressedGarbageCollectionLog.h>
#include <Storages/System/SystemTableSourceRegistry.h>

#include <chrono>

namespace DB
{

namespace
{

using LiveState = Cas::GcLiveState;

Field nullableDateTime(const std::optional<LiveState::SystemTime> & time)
{
    if (!time)
        return {};
    return static_cast<UInt64>(std::chrono::system_clock::to_time_t(*time));
}

/// The counts of the statistics head: one column each.
std::vector<String> statisticsCountColumns()
{
    std::vector<String> names;
    Cas::forEachPoolStatistic(Cas::FoldStatsHead{}, [&](std::string_view name, const std::optional<UInt64> &) { names.emplace_back(name); });
    return names;
}

Field microsecondsSince(std::chrono::steady_clock::time_point since, std::chrono::steady_clock::time_point now)
{
    return static_cast<UInt64>(std::chrono::duration_cast<std::chrono::microseconds>(now - since).count());
}

}

ColumnsDescription StorageSystemCasGc::getColumnsDescription()
{
    auto lc_string = std::make_shared<DataTypeLowCardinality>(std::make_shared<DataTypeString>());
    auto counters_map = std::make_shared<DataTypeMap>(lc_string, std::make_shared<DataTypeUInt64>());
    auto nullable_date_time = std::make_shared<DataTypeNullable>(std::make_shared<DataTypeDateTime>());
    auto nullable_uint64 = std::make_shared<DataTypeNullable>(std::make_shared<DataTypeUInt64>());
    auto state_enum = std::make_shared<DataTypeEnum8>(DataTypeEnum8::Values{
        {"Running", static_cast<Int8>(LiveState::State::Running)},
        {"Idle", static_cast<Int8>(LiveState::State::Idle)},
        {"Follower", static_cast<Int8>(LiveState::State::Follower)},
        {"Stopped", static_cast<Int8>(LiveState::State::Stopped)},
        {"Disabled", static_cast<Int8>(LiveState::State::Disabled)}});

    ColumnsDescription columns
    {
        {"disk_name", lc_string, "Content-addressed disk."},
        {"server_root_id", lc_string, "This server's root on the disk's pool. Empty when `Disabled`."},
        {"gc_id", std::make_shared<DataTypeString>(), "Id of this server's GC scheduler for the disk. Empty when `Disabled`."},
        {"state", state_enum,
            "The first that applies: `Disabled` (the disk has no GC scheduler), `Running` (a round runs here now), "
            "`Stopped` (the scheduler is stopped), `Idle` (this server leads GC), `Follower`."},
        {"gc_stopped_since", nullable_date_time,
            "When the scheduler of this server stopped: `SYSTEM CAS GC STOP`, or its loop exiting on its own; the first stop if there were several. "
            "NULL unless `Stopped`, and for a scheduler that was never started. The value is in memory only: a restart of the server clears it."},
        {"is_leader", std::make_shared<DataTypeUInt8>(), "1 if the scheduler of this server believes it leads GC: it is set when a round takes the lease; cleared on stop, by a round that ends without the lease, and by a scheduled round that fails for a non-transient reason (a failed manual round leaves it unchanged). A hint of this server only; confirm the owner with `leader_gc_id` on other members."},
        {"last_tick_time", nullable_date_time, "Last tick of the scheduler. A manual round is not a tick."},
        {"next_tick_time", nullable_date_time, "When the scheduler ticks next. NULL when it is stopped and while a round attempt runs."},
        {"leader_gc_id", std::make_shared<DataTypeString>(), "The GC lease owner this server last read."},
        {"leader_server_root_id", lc_string,
            "Server root of the GC lease owner, when the pool statistics this server shows were written by it. Empty otherwise."},
        {"leader_last_progress_time", nullable_date_time, "When this server last saw the lease owner renew its lease or advance the heartbeat under its own id. "
            "NULL until it read the same owner twice, and after the owner changed."},
        {"gc_round_attempt_id", std::make_shared<DataTypeString>(), "Id of the round attempt in flight, as in `system.cas_gc_log`. Empty unless `Running`."},
        {"gc_round_number", nullable_uint64, "The round number the attempt works toward. NULL until it holds the GC lease, and unless `Running`."},
        {"trigger", std::make_shared<DataTypeNullable>(ContentAddressedGarbageCollectionLogElement::triggerDataType()),
            "`Scheduled`, `Manual` or `Rebuild` for the attempt in flight. NULL unless `Running`."},
        {"query_id", std::make_shared<DataTypeString>(), "Query that runs a manual round."},
        {"round_start_time", std::make_shared<DataTypeNullable>(std::make_shared<DataTypeDateTime64>(6)), "Start of the attempt in flight."},
        {"round_elapsed_microseconds", nullable_uint64, "Time since the attempt started, at the time of the query."},
        {"phase_number", std::make_shared<DataTypeUInt8>(),
            "Place of the running phase in the phase list of its round kind, a folding round or the rebuild, from 1. 0 unless a phase runs."},
        {"phases_in_round", std::make_shared<DataTypeUInt8>(),
            "Phases in the phase list of the round kind in flight. A round can end before the last one. 0 unless `Running`."},
        {"phase", lc_string, "The GC phase running now, named as in `system.cas_gc_log`. Empty between phases."},
        {"phase_elapsed_microseconds", nullable_uint64, "Time since the phase started, at the time of the query."},
        {"phase_work_done", nullable_uint64, "Units of work the phase finished. NULL for a phase that reports none."},
        {"phase_work_total", nullable_uint64, "Units of work the phase has. NULL when not known in advance; 0 when the phase has nothing to do."},
        {"phase_metrics", counters_map, "Counts of the phase that move while it runs."},
        {"ProfileEvents", counters_map, "Counters of the attempt in flight so far; for a manual round, without what its query counted before. Empty unless `Running`."},
        {"last_round_status", ContentAddressedGarbageCollectionLogElement::statusDataType(),
            "How the last finished attempt here ended, as `status` in `system.cas_gc_log`. `Ok`: it folded and committed, or a rebuild rebuilt the GC state. "
            "`NotLeader`: another server holds the GC lease. `TooFewChanges`: it led but did not fold. `Failed`: an exception "
            "ended it, or a rebuild was refused. `Cancelled`: a stop ended it. `Queued` is the answer of `SYSTEM CAS GC REBUILD` and never appears here. "
            "Empty before one."},
        {"last_round_end_time", nullable_date_time, "End of the last finished attempt."},
        {"last_round_duration_microseconds", nullable_uint64, "Duration of the last finished attempt."},
        {"last_error_code", std::make_shared<DataTypeInt32>(), "Exception code of the last finished attempt when it was `Failed` or `Cancelled`; 0 otherwise, and for a refusal that did not throw."},
        {"last_error", std::make_shared<DataTypeString>(), "`error` of the last finished attempt, as in `system.cas_gc_log`: the exception message, or the refusal of a rebuild."},
        {"last_success_time", nullable_date_time, "End of the last attempt that led a round: `Ok` or `TooFewChanges`."},
        {"deferred_rounds", std::make_shared<DataTypeUInt64>(), "Consecutive finished attempts that deferred the fold."},
        {"statistics_generation", nullable_uint64, "GC generation of the pool statistics this server shows. NULL while it shows none."},
        {"statistics_time", nullable_date_time, "When the GC leader wrote those statistics. NULL while this server shows none."},
    };
    for (const String & name : statisticsCountColumns())
        columns.add(ColumnDescription(name, nullable_uint64, String(Cas::poolMetricDescription(name)) + " NULL while this server shows no pool statistics or the value is unknown, never 0; a text above that says absent means NULL here."));
    return columns;
}

void StorageSystemCasGc::appendRow(MutableColumns & res_columns, const String & disk_name, const std::optional<Cas::GcLiveState> & state,
    const std::optional<Cas::FoldStatsHead> & statistics)
{
    const LiveState s = state.value_or(LiveState{});
    const bool running = s.attempt_in_flight;
    const bool in_phase = running && !s.phase.name.empty();
    const auto now = std::chrono::steady_clock::now();
    const auto optional_uint64 = [](const std::optional<UInt64> & value) { return value ? Field(*value) : Field(); };
    const auto map_of = [](const auto & entries)
    {
        Map map;
        map.reserve(entries.size());
        for (const auto & [key, value] : entries)
            map.push_back(Tuple{key, value});
        return map;
    };

    size_t i = 0;
    res_columns[i++]->insert(disk_name);
    res_columns[i++]->insert(s.server_root_id);
    res_columns[i++]->insert(s.gc_id);
    res_columns[i++]->insert(static_cast<Int8>(state ? s.state : LiveState::State::Disabled));
    res_columns[i++]->insert(nullableDateTime(s.state == LiveState::State::Stopped ? s.gc_stopped_since : std::nullopt));
    res_columns[i++]->insert(static_cast<UInt8>(s.is_leader));
    res_columns[i++]->insert(nullableDateTime(s.last_tick_time));
    res_columns[i++]->insert(nullableDateTime(s.next_tick_time));
    res_columns[i++]->insert(s.leader_gc_id);
    res_columns[i++]->insert(statistics && !s.leader_gc_id.empty() && Cas::u128ToHex(statistics->gc_id) == s.leader_gc_id
        ? statistics->server_root_id : String());
    res_columns[i++]->insert(nullableDateTime(s.leader_last_progress_time));
    res_columns[i++]->insert(running ? s.gc_round_attempt_id : String());
    res_columns[i++]->insert(running ? optional_uint64(s.gc_round_number) : Field());
    res_columns[i++]->insert(running ? Field(static_cast<Int8>(s.trigger)) : Field());
    res_columns[i++]->insert(running ? s.query_id : String());
    if (running && s.round_start_time)
    {
        const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(s.round_start_time->time_since_epoch()).count();
        res_columns[i++]->insert(DecimalField<DateTime64>(micros, 6));
    }
    else
        res_columns[i++]->insert(Field());
    res_columns[i++]->insert(running ? microsecondsSince(s.round_start, now) : Field());
    res_columns[i++]->insert(in_phase ? s.phase.number : UInt8{0});
    res_columns[i++]->insert(running ? s.phases_in_round : UInt8{0});
    res_columns[i++]->insert(in_phase ? s.phase.name : String());
    res_columns[i++]->insert(in_phase ? microsecondsSince(s.phase.start, now) : Field());
    res_columns[i++]->insert(in_phase ? optional_uint64(s.phase.work_done) : Field());
    res_columns[i++]->insert(in_phase ? optional_uint64(s.phase.work_total) : Field());
    res_columns[i++]->insert(in_phase ? map_of(s.phase.keys) : Map());
    res_columns[i++]->insert(running ? map_of(s.roundProfileEvents()) : Map());
    res_columns[i++]->insert(s.last_round_status ? ContentAddressedGarbageCollectionLogElement::statusName(*s.last_round_status) : String());
    res_columns[i++]->insert(nullableDateTime(s.last_round_end_time));
    res_columns[i++]->insert(optional_uint64(s.last_round_duration_microseconds));
    res_columns[i++]->insert(s.last_error_code);
    res_columns[i++]->insert(s.last_error);
    res_columns[i++]->insert(nullableDateTime(s.last_success_time));
    res_columns[i++]->insert(s.deferred_rounds);
    res_columns[i++]->insert(statistics ? Field(statistics->generation) : Field());
    res_columns[i++]->insert(statistics ? Field(static_cast<UInt64>(statistics->written_at_ms / 1000)) : Field());
    if (statistics)
        Cas::forEachPoolStatistic(*statistics, [&](std::string_view, const std::optional<UInt64> & count)
        {
            res_columns[i++]->insert(optional_uint64(count));
        });
    else
        for (size_t count_column = 0; count_column < statisticsCountColumns().size(); ++count_column)
            res_columns[i++]->insert(Field());
}

void StorageSystemCasGc::fillData(MutableColumns & res_columns, ContextPtr context, const ActionsDAG::Node *, std::vector<UInt8>) const
{
    for (const auto & [disk_name, disk] : context->getDisksMap())
    {
        const auto * ca = ContentAddressedMetadataStorage::tryFromOwningDisk(disk);
        if (!ca)
            continue;
        const auto view = ca->poolStatisticsView();
        appendRow(res_columns, disk_name, ca->gcLiveState(), view ? view->head : std::nullopt);
    }
}

}

/// Register the source file of this system table for `system.documentation`.
namespace DB { REGISTER_SYSTEM_TABLE_SOURCE(StorageSystemCasGc) }
