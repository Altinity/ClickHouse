#include <Storages/System/StorageSystemCasPoolMembers.h>

#include <Columns/ColumnString.h>
#include <Core/Field.h>
#include <DataTypes/DataTypeDateTime64.h>
#include <DataTypes/DataTypeEnum.h>
#include <DataTypes/DataTypeLowCardinality.h>
#include <DataTypes/DataTypeNullable.h>
#include <DataTypes/DataTypeString.h>
#include <DataTypes/DataTypeUUID.h>
#include <DataTypes/DataTypesNumber.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasServerRoot.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasTypes.h>
#include <IO/ReadHelpers.h>
#include <Interpreters/Context.h>
#include <Storages/System/SystemTableSourceRegistry.h>
#include <Storages/VirtualColumnUtils.h>
#include <Common/Exception.h>

#include <chrono>

namespace DB
{

namespace ErrorCodes
{
    extern const int INVALID_STATE;
}

namespace
{

/// The declared type of `disk_name`. The filter block and its sample must have it, or the planner's filter on
/// the column is not recognised and every disk is listed.
DataTypePtr diskNameType()
{
    return std::make_shared<DataTypeLowCardinality>(std::make_shared<DataTypeString>());
}

}

UUID casServerIdToUuid(const UInt128 & server_id)
{
    /// `UUID(server_id)` would swap the 64-bit halves: the id keeps the text's digits in numeric order.
    return parseFromString<UUID>(Cas::u128ToHex(server_id));
}

ColumnsDescription StorageSystemCasPoolMembers::getColumnsDescription()
{
    auto state_enum = std::make_shared<DataTypeEnum8>(DataTypeEnum8::Values{
        {"Live", static_cast<Int8>(Cas::MountSlotState::Live)},
        {"Expired", static_cast<Int8>(Cas::MountSlotState::Expired)},
        {"Terminated", static_cast<Int8>(Cas::MountSlotState::Terminated)},
        {"Fenced", static_cast<Int8>(Cas::MountSlotState::Fenced)},
        {"Retired", static_cast<Int8>(Cas::MountSlotState::Retired)},
        {"Corrupt", static_cast<Int8>(Cas::MountSlotState::Corrupt)}});

    return ColumnsDescription
    {
        {"disk_name", diskNameType(), "The content-addressed disk whose pool was listed."},
        {"pool_id", std::make_shared<DataTypeString>(), "Identity of the pool the slot belongs to. Tells pools apart across servers."},
        {"server_root_id", std::make_shared<DataTypeLowCardinality>(std::make_shared<DataTypeString>()), "The slot: a server root in the pool."},
        {"is_local", std::make_shared<DataTypeUInt8>(), "1 for the slot whose root id is this server's for the disk. It does not prove the stored lease belongs to this process: `server_uuid` and `writer_epoch` do."},
        {"state", state_enum,
            "State of the slot from its lease body and the pool's member list: `Live` (lease within its time plus half the lease time as clock margin), "
            "`Expired`, `Terminated` (the holder said farewell), `Fenced` (durably revoked, by GC or by the holder itself), "
            "`Retired` (a terminated or fenced slot whose member was removed from the pool by a command), `Corrupt` (the body does not decode)."},
        {"hostname", std::make_shared<DataTypeLowCardinality>(std::make_shared<DataTypeString>()), "Hostname from the lease body."},
        {"process_id", std::make_shared<DataTypeUInt64>(), "Process id from the lease body."},
        {"server_uuid", std::make_shared<DataTypeUUID>(), "UUID of the server that holds the lease, the content of its `uuid` file. It stays the same across restarts; `writer_epoch` tells the incarnations apart. The zero UUID when the lease body does not decode."},
        {"writer_epoch", std::make_shared<DataTypeUInt64>(), "Writer epoch of the incarnation."},
        {"lease_renewal_number", std::make_shared<DataTypeUInt64>(), "Number of the last write of the lease: a claim, a renewal, a farewell or a fence."},
        {"lease_renewal_time", std::make_shared<DataTypeDateTime64>(3), "Time the writer stamped at its claim, renewal or farewell. A fence write keeps it."},
        {"lease_expiration_time", std::make_shared<DataTypeDateTime64>(3), "When the lease expires unless renewed."},
        {"build_sequence_watermark", std::make_shared<DataTypeNullable>(std::make_shared<DataTypeUInt64>()),
            "Oldest build in flight; with none in flight, the number the next build gets. NULL once the holder said farewell."},
        {"is_fenced", std::make_shared<DataTypeUInt8>(), "1 if the slot is fenced. A fence is final for the incarnation, not for the slot: a new incarnation can claim it."},
        {"is_retirement_verified", std::make_shared<DataTypeUInt8>(), "1 if the removal of a retired member verified its retirement."},
    };
}

void StorageSystemCasPoolMembers::appendRow(
    MutableColumns & res_columns,
    const String & disk_name,
    const String & pool_id,
    const String & local_server_root_id,
    const Cas::MountInfo & slot)
{
    const Cas::MountLease & lease = slot.lease;
    size_t i = 0;
    res_columns[i++]->insert(disk_name);
    res_columns[i++]->insert(pool_id);
    res_columns[i++]->insert(slot.srid);
    res_columns[i++]->insert(static_cast<UInt8>(slot.srid == local_server_root_id));
    res_columns[i++]->insert(static_cast<Int8>(slot.state));
    res_columns[i++]->insert(lease.hostname);
    res_columns[i++]->insert(lease.pid);
    res_columns[i++]->insert(casServerIdToUuid(lease.server_uuid));
    res_columns[i++]->insert(lease.writer_epoch);
    res_columns[i++]->insert(lease.seq);
    res_columns[i++]->insert(DecimalField<DateTime64>(static_cast<Int64>(lease.started_at_ms), 3));
    res_columns[i++]->insert(DecimalField<DateTime64>(static_cast<Int64>(lease.expires_at_ms), 3));
    res_columns[i++]->insert(lease.isCleanRelease() ? Field() : Field(static_cast<UInt64>(lease.min_active_build_sequence)));
    res_columns[i++]->insert(static_cast<UInt8>(lease.gc_fenced));
    res_columns[i++]->insert(static_cast<UInt8>(slot.retirement_verified));
}

void StorageSystemCasPoolMembers::appendDiskRows(
    MutableColumns & res_columns, const String & disk_name, ContentAddressedMetadataStorage & storage, uint64_t now_ms)
{
    /// `store` refuses a disk that is not mounted and one whose pool is terminal: neither has slots to list.
    /// Any other exception is a fault and is not turned into an empty answer.
    Cas::PoolPtr store;
    try
    {
        store = storage.store();
    }
    catch (const Exception & e)
    {
        if (e.code() != ErrorCodes::INVALID_STATE)
            throw;
        return;
    }

    const uint64_t skew_margin_ms = static_cast<uint64_t>(store->poolConfig().mount_lease_ttl_ms.count()) / 2;
    std::vector<Cas::MountInfo> slots;
    try
    {
        /// An observation on the open fence: it must still list when the local mount fence has run down,
        /// which is the state an operator opens this table to look at.
        Cas::CasOperation op = store->openRequests().admit();
        slots = Cas::listMounts(op, store->layout(), now_ms, skew_margin_ms);
    }
    catch (Exception & e)
    {
        e.addMessage("while listing the mount slots of CAS disk '{}'", disk_name);
        throw;
    }
    catch (...)
    {
        throw Exception(
            getCurrentExceptionCode(),
            "Cannot list the mount slots of CAS disk '{}': {}",
            disk_name,
            getCurrentExceptionMessage(/*with_stacktrace=*/false));
    }

    const String pool_id = Cas::u128ToHex(store->poolMeta().pool_id);
    const String & local_server_root_id = store->poolConfig().server_root_id;
    for (const auto & slot : slots)
        appendRow(res_columns, disk_name, pool_id, local_server_root_id, slot);
}

void StorageSystemCasPoolMembers::fillFromDisks(
    MutableColumns & res_columns,
    const std::map<String, ContentAddressedMetadataStorage *> & disks,
    const ActionsDAG::Node * predicate,
    ContextPtr context)
{
    const DataTypePtr name_type = diskNameType();
    MutableColumnPtr names = name_type->createColumn();
    for (const auto & [disk_name, _] : disks)
        names->insert(disk_name);

    ColumnPtr names_to_list = std::move(names);
    {
        Block filtered{{names_to_list, name_type, "disk_name"}};
        VirtualColumnUtils::filterBlockWithPredicate(predicate, filtered, context);
        if (!filtered.rows())
            return;
        names_to_list = filtered.getByName("disk_name").column;
    }

    const uint64_t now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    for (size_t i = 0; i < names_to_list->size(); ++i)
    {
        const String disk_name = (*names_to_list)[i].safeGet<String>();
        appendDiskRows(res_columns, disk_name, *disks.at(disk_name), now_ms);
    }
}

Block StorageSystemCasPoolMembers::filterSampleBlock()
{
    return {{{}, diskNameType(), "disk_name"}};
}

Block StorageSystemCasPoolMembers::getFilterSampleBlock() const
{
    return filterSampleBlock();
}

void StorageSystemCasPoolMembers::fillData(
    MutableColumns & res_columns, ContextPtr context, const ActionsDAG::Node * predicate, std::vector<UInt8>) const
{
    std::map<String, ContentAddressedMetadataStorage *> cas_disks;
    for (const auto & [disk_name, disk] : context->getDisksMap())
        if (auto * ca = ContentAddressedMetadataStorage::tryFromOwningDisk(disk))
            cas_disks.emplace(disk_name, ca);
    fillFromDisks(res_columns, cas_disks, predicate, context);
}

}

/// Register the source file of this system table for `system.documentation`.
namespace DB { REGISTER_SYSTEM_TABLE_SOURCE(StorageSystemCasPoolMembers) }
