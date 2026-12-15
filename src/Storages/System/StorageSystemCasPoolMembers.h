#pragma once

#include <Core/UUID.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasServerRoot.h>
#include <Storages/System/IStorageSystemOneBlock.h>
#include <base/extended_types.h>

#include <map>

namespace DB
{

class Context;

/// The UUID whose text form is the 32 hex digits of `server_id`, as the server's `uuid` file writes it.
UUID casServerIdToUuid(const UInt128 & server_id);

/// `system.cas_pool_members`: one row per mount slot of the pool of each mounted content-addressed disk, read from
/// the store: one `LIST`, one `GET` per slot and one more `GET` per terminated or fenced slot. A `disk_name`
/// filter keeps the other disks from being listed. The local state of a disk is `system.cas_disks`.
class StorageSystemCasPoolMembers final : public IStorageSystemOneBlock
{
public:
    std::string getName() const override { return "SystemCasPoolMembers"; }

    static ColumnsDescription getColumnsDescription();

    /// One row of a slot. `local_server_root_id` is this server's root in the pool the slot was listed from.
    static void appendRow(
        MutableColumns & res_columns,
        const String & disk_name,
        const String & pool_id,
        const String & local_server_root_id,
        const Cas::MountInfo & slot);

    /// Appends the slots of the pool `storage` is mounted on. A disk without a mounted pool, or whose pool is
    /// terminal, has none. A failed listing throws the store's error with the disk's name added.
    static void appendDiskRows(MutableColumns & res_columns, const String & disk_name, ContentAddressedMetadataStorage & storage, uint64_t now_ms);

    /// Lists only the disks of `disks` that `predicate` keeps by `disk_name`.
    static void fillFromDisks(
        MutableColumns & res_columns,
        const std::map<String, ContentAddressedMetadataStorage *> & disks,
        const ActionsDAG::Node * predicate,
        ContextPtr context);

    /// The columns a filter may use to pick disks; their types are the table's declared ones.
    static Block filterSampleBlock();

protected:
    using IStorageSystemOneBlock::IStorageSystemOneBlock;

    void fillData(MutableColumns & res_columns, ContextPtr context, const ActionsDAG::Node * predicate, std::vector<UInt8>) const override;

    Block getFilterSampleBlock() const override;
};

}
