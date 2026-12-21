#pragma once

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Storages/System/IStorageSystemOneBlock.h>

namespace DB
{

class Context;

/// `system.cas_disks`: one row per content-addressed disk, in every state. No store I/O: each row is a copy of
/// the disk's local state, taken without a lock that a store request holds.
class StorageSystemCasDisks final : public IStorageSystemOneBlock
{
public:
    std::string getName() const override { return "SystemCasDisks"; }

    static ColumnsDescription getColumnsDescription();

    static void appendRow(MutableColumns & res_columns, const String & disk_name, const CasDiskSnapshot & snapshot);

protected:
    using IStorageSystemOneBlock::IStorageSystemOneBlock;

    void fillData(MutableColumns & res_columns, ContextPtr context, const ActionsDAG::Node *, std::vector<UInt8>) const override;
};

}
