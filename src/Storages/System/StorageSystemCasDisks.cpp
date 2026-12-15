#include <Storages/System/StorageSystemCasDisks.h>

#include <Core/Field.h>
#include <DataTypes/DataTypeDateTime.h>
#include <DataTypes/DataTypeEnum.h>
#include <DataTypes/DataTypeLowCardinality.h>
#include <DataTypes/DataTypeNullable.h>
#include <DataTypes/DataTypeString.h>
#include <DataTypes/DataTypesNumber.h>
#include <Interpreters/Context.h>
#include <Storages/System/SystemTableSourceRegistry.h>
#include <Common/Exception.h>

namespace DB
{

namespace ErrorCodes
{
    extern const int LOGICAL_ERROR;
}

namespace
{

using RenewalState = Cas::RenewalDriverState;

/// The numbers are the table's contract; they do not follow the order of the internal enum.
Int8 renewalStateValue(RenewalState state)
{
    switch (state)
    {
        case RenewalState::Dormant: return 1;
        case RenewalState::StartupCall: return 2;
        case RenewalState::DirectCall: return 3;
        case RenewalState::RemountCall: return 4;
        case RenewalState::WorkerIdle: return 5;
        case RenewalState::WorkerCall: return 6;
        case RenewalState::ParkRequested: return 7;
        case RenewalState::Parked: return 8;
        case RenewalState::Stopping: return 9;
    }
    throw Exception(ErrorCodes::LOGICAL_ERROR, "Unknown CAS renewal driver state {}", static_cast<int>(state));
}

String stateName(CasDiskState state)
{
    switch (state)
    {
        case CasDiskState::Live: return "Live";
        case CasDiskState::WritesPaused: return "WritesPaused";
        case CasDiskState::IdentityLost: return "IdentityLost";
        case CasDiskState::PoolReplaced: return "PoolReplaced";
        case CasDiskState::PoolForgotten: return "PoolForgotten";
        case CasDiskState::Constructing: return "Constructing";
        case CasDiskState::Shutdown: return "Shutdown";
    }
    throw Exception(ErrorCodes::LOGICAL_ERROR, "Unknown CAS disk state {}", static_cast<int>(state));
}

Field nullableUInt64(const std::optional<uint64_t> & value)
{
    return value ? Field(static_cast<UInt64>(*value)) : Field();
}

}

ColumnsDescription StorageSystemCasDisks::getColumnsDescription()
{
    auto lc_string = std::make_shared<DataTypeLowCardinality>(std::make_shared<DataTypeString>());
    auto renewal_state_enum = std::make_shared<DataTypeEnum8>(DataTypeEnum8::Values{
        {"Dormant", renewalStateValue(RenewalState::Dormant)},
        {"StartupCall", renewalStateValue(RenewalState::StartupCall)},
        {"DirectCall", renewalStateValue(RenewalState::DirectCall)},
        {"RemountCall", renewalStateValue(RenewalState::RemountCall)},
        {"WorkerIdle", renewalStateValue(RenewalState::WorkerIdle)},
        {"WorkerCall", renewalStateValue(RenewalState::WorkerCall)},
        {"ParkRequested", renewalStateValue(RenewalState::ParkRequested)},
        {"Parked", renewalStateValue(RenewalState::Parked)},
        {"Stopping", renewalStateValue(RenewalState::Stopping)}});

    return ColumnsDescription
    {
        {"disk_name", lc_string, "Content-addressed disk."},
        {"pool_id", std::make_shared<DataTypeString>(), "Identity of the pool the disk is mounted on. Empty before the first successful start; kept after shutdown."},
        {"server_root_id", lc_string, "This server's root in the pool."},
        {"state", lc_string,
            "Whether the disk serves requests: `Live`, `WritesPaused`, `IdentityLost`, `PoolReplaced`, `PoolForgotten`, "
            "`Constructing` (never started), `Shutdown` (torn down)."},
        {"state_detail", std::make_shared<DataTypeString>(),
            "Why the disk is not `Live`, and what clears it. Empty when the disk is `Live`, `Constructing` or `Shutdown`."},
        {"non_live_start_time", std::make_shared<DataTypeNullable>(std::make_shared<DataTypeDateTime>()),
            "When the current non-`Live` condition began; for `WritesPaused` because the lease has too little time left, when writes paused. NULL while `Live`, when no pool is mounted, and for `WritesPaused` because the mount fence is lost."},
        {"is_read_only", std::make_shared<DataTypeUInt8>(), "1 if the disk was opened without a writable incarnation."},
        {"writer_epoch", std::make_shared<DataTypeNullable>(std::make_shared<DataTypeUInt64>()),
            "Writer epoch of this server's writable incarnation. NULL on a read-only disk and when no pool is mounted."},
        {"write_admission_remaining_milliseconds", std::make_shared<DataTypeNullable>(std::make_shared<DataTypeUInt64>()),
            "How long this server still admits writes without a committed renewal. 0 once writes are paused. NULL on a read-only disk, when no pool is mounted, and in a terminal state."},
        {"lease_renewal_state", renewal_state_enum, "State of the mount lease renewal driver."},
        {"is_lease_renewal_in_progress", std::make_shared<DataTypeUInt8>(), "1 while a lease renewal runs."},
        {"lease_renewal_attempts", std::make_shared<DataTypeUInt64>(), "Conditional writes sent by the current renewal, or by the last one once it ended. 0 before the first renewal."},
        {"last_lease_renewal_error", std::make_shared<DataTypeString>(), "The last failed request of that renewal: '<VERB> <key>: <refused|transport> <code> <message>'. Empty when none failed."},
        {"namespaces_wedged", std::make_shared<DataTypeUInt64>(), "Namespaces whose ref appends are stopped until an uncertain write resolves."},
    };
}

void StorageSystemCasDisks::appendRow(MutableColumns & res_columns, const String & disk_name, const CasDiskSnapshot & snapshot)
{
    size_t i = 0;
    res_columns[i++]->insert(disk_name);
    res_columns[i++]->insert(snapshot.pool_id);
    res_columns[i++]->insert(snapshot.server_root_id);
    res_columns[i++]->insert(stateName(snapshot.state));
    res_columns[i++]->insert(snapshot.state_detail);
    res_columns[i++]->insert(snapshot.non_live_start_time ? Field(static_cast<UInt64>(*snapshot.non_live_start_time)) : Field());
    res_columns[i++]->insert(static_cast<UInt8>(snapshot.is_read_only));
    res_columns[i++]->insert(nullableUInt64(snapshot.writer_epoch));
    res_columns[i++]->insert(nullableUInt64(snapshot.write_admission_remaining_milliseconds));
    res_columns[i++]->insert(renewalStateValue(snapshot.lease_renewal_state));
    res_columns[i++]->insert(static_cast<UInt8>(snapshot.is_lease_renewal_in_progress));
    res_columns[i++]->insert(snapshot.lease_renewal_attempts);
    res_columns[i++]->insert(snapshot.last_lease_renewal_error);
    res_columns[i++]->insert(snapshot.namespaces_wedged);
}

void StorageSystemCasDisks::fillData(MutableColumns & res_columns, ContextPtr context, const ActionsDAG::Node *, std::vector<UInt8>) const
{
    for (const auto & [disk_name, disk] : context->getDisksMap())
    {
        const auto * ca = ContentAddressedMetadataStorage::tryFromOwningDisk(disk);
        if (!ca)
            continue;
        appendRow(res_columns, disk_name, ca->diskSnapshot());
    }
}

}

/// Register the source file of this system table for `system.documentation`.
namespace DB { REGISTER_SYSTEM_TABLE_SOURCE(StorageSystemCasDisks) }
