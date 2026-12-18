#pragma once

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcLiveState.h>
#include <Storages/System/IStorageSystemOneBlock.h>

#include <optional>

namespace DB
{

class Context;

/// `system.cas_gc`: one row per content-addressed disk saying what its GC does now. No store I/O: each row is a
/// copy of the scheduler's state, taken under the scheduler's short mutex.
class StorageSystemCasGc final : public IStorageSystemOneBlock
{
public:
    std::string getName() const override { return "SystemCasGc"; }

    static ColumnsDescription getColumnsDescription();

    /// Appends the row of one disk; a `Disabled` row when `state` is empty. Durations are computed now.
    static void appendRow(MutableColumns & res_columns, const String & disk_name, const std::optional<Cas::GcLiveState> & state);

protected:
    using IStorageSystemOneBlock::IStorageSystemOneBlock;

    void fillData(MutableColumns & res_columns, ContextPtr context, const ActionsDAG::Node *, std::vector<UInt8>) const override;
};

}
