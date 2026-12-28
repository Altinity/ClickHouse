#pragma once

#include "config.h"

#if USE_PARQUET

#include <Interpreters/Context_fwd.h>
#include <Core/Types.h>
#include <Storages/ColumnsDescription.h>
#include <Storages/ObjectStorage/StorageObjectStorage.h>
#include <Storages/ObjectStorage/DataLakes/IDataLakeMetadata.h>
#include <Storages/ObjectStorage/DataLakes/DeltaLakeMetadataDeltaKernel.h>
#include <Storages/ObjectStorage/DataLakes/DeltaLake/NativeTableStateSnapshot.h>
#include <Disks/DiskObjectStorage/ObjectStorages/IObjectStorage.h>
#include <Poco/JSON/Object.h>
#include <optional>

namespace DB
{

class DeltaLakeMetadata final : public IDataLakeMetadata
{
public:
    static constexpr auto name = "DeltaLake";
    const char * getName() const override { return name; }

    DeltaLakeMetadata(ObjectStoragePtr object_storage_, StorageObjectStorageConfigurationWeakPtr configuration_, ContextPtr context_);

    /// Builds metadata from a pinned state without replaying `_delta_log`.
    DeltaLakeMetadata(ObjectStoragePtr object_storage_, const DeltaLakeNativeTableStateSnapshot & state);

    NamesAndTypesList getTableSchema(ContextPtr /*local_context*/) const override { return schema; }

    DeltaLakePartitionColumns getPartitionColumns() const { return partition_columns; }

    bool operator==(const IDataLakeMetadata & other) const override
    {
        const auto * deltalake_metadata = dynamic_cast<const DeltaLakeMetadata *>(&other);
        return deltalake_metadata
            && !data_files.empty() && !deltalake_metadata->data_files.empty()
            && data_files == deltalake_metadata->data_files;
    }

    std::optional<DataLakeTableStateSnapshot> getTableStateSnapshot(ContextPtr) const override;

    std::unique_ptr<StorageInMemoryMetadata> buildStorageMetadataFromState(
        const DataLakeTableStateSnapshot & state, ContextPtr context) const override;

    bool shouldReloadSchemaForConsistency(ContextPtr context) const override;

    static void createInitial(
        const ObjectStoragePtr & /*object_storage*/,
        const StorageObjectStorageConfigurationWeakPtr & /*configuration*/,
        const ContextPtr & /*local_context*/,
        const std::optional<ColumnsDescription> & /*columns*/,
        ASTPtr /*partition_by*/,
        ASTPtr /*order_by*/,
        bool /*if_not_exists*/,
        std::shared_ptr<DataLake::ICatalog> /*catalog*/,
        const StorageID & /*table_id_*/)
    {
    }

    static bool supportsTotalRows(ContextPtr, ObjectStorageType);

    static bool supportsTotalBytes(ContextPtr, ObjectStorageType);

    static DataLakeMetadataPtr create(
        ObjectStoragePtr object_storage,
        StorageObjectStorageConfigurationWeakPtr configuration,
        ContextPtr local_context);

    /// Creates metadata pinned to `state` when it is a native state, so that the worker reads
    /// the same files and partition values as the initiator. Returns nullptr for DeltaKernel
    /// snapshots when DeltaKernel is enabled (caller uses `lazyInitializeIfNeeded`), and throws
    /// if DeltaKernel is disabled or `state` is not a DeltaLake snapshot.
    static DataLakeMetadataPtr createFromTableStateSnapshot(
        ObjectStoragePtr object_storage,
        StorageObjectStorageConfigurationWeakPtr configuration,
        ContextPtr local_context,
        const DataLakeTableStateSnapshot & state);

    static DataTypePtr getFieldType(const Poco::JSON::Object::Ptr & field, const String & type_key, bool is_nullable);
    static DataTypePtr getSimpleTypeByName(const String & type_name);
    static DataTypePtr getFieldValue(const Poco::JSON::Object::Ptr & field, const String & type_key, bool is_nullable);
    static Field getFieldValue(const String & value, DataTypePtr data_type);

protected:
    ObjectIterator iterate(
        const ActionsDAG * filter_dag,
        FileProgressCallback callback,
        size_t list_batch_size,
        StorageMetadataPtr storage_metadata_snapshot,
        ContextPtr context) const override;

private:
    mutable Strings data_files;
    NamesAndTypesList schema;
    DeltaLakePartitionColumns partition_columns;
    ObjectStoragePtr object_storage;

    Strings getDataFiles(const ActionsDAG *) const { return data_files; }
};

}

#endif
