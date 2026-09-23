#pragma once
#include "Storages/ObjectStorage/DataLakes/Iceberg/ChunkPartitioner.h"
#include "Storages/ObjectStorage/DataLakes/Iceberg/FileNamesGenerator.h"
#include "config.h"

#if USE_AVRO

#include <Poco/JSON/Array.h>
#include <Poco/JSON/Object.h>
#include <Poco/JSON/Parser.h>

#include <Core/Types.h>
#include <Common/MultiVersion.h>
#include <Disks/DiskObjectStorage/ObjectStorages/IObjectStorage.h>
#include <Interpreters/Context_fwd.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/ManifestFile.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/SchemaProcessor.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Snapshot.h>

#include <optional>
#include <base/defines.h>

#include <Storages/ObjectStorage/DataLakes/IDataLakeMetadata.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergMetadataFilesCache.h>
#include <Storages/ObjectStorage/StorageObjectStorage.h>

#include <IO/CompressionMethod.h>

#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergDataFileEntry.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergDataObjectInfo.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergIterator.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergTableStateSnapshot.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/PersistentTableComponents.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/StatelessMetadataFileGetter.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Utils.h>


namespace DB
{

struct IcebergFileRecord
{
    Int64 snapshot_id = 0;
    Iceberg::FileContentType content{};
    String file_path;
    String file_format;
    Int64 record_count = 0;
    Int64 file_size_in_bytes = 0;
    String partition;
    Int32 schema_id = 0;
    Int64 sequence_number = 0;
    std::optional<Int32> sort_order_id;
    std::map<Int32, Int64> null_value_counts;
    std::map<Int32, Int64> column_sizes;
    std::map<Int32, Int64> value_counts;
    std::vector<Int32> equality_ids;
    std::optional<UInt64> first_row_id;
};

struct IcebergMetadataLogEntry
{
    DateTime64 timestamp{};
    String file;
    std::optional<Int64> latest_snapshot_id;
    std::optional<Int32> latest_schema_id;
    std::optional<Int64> latest_sequence_number;
};

class IcebergMetadata : public IDataLakeMetadata
{
public:
    using IcebergHistory = std::vector<Iceberg::IcebergHistoryRecord>;
    using IcebergFiles = std::vector<IcebergFileRecord>;
    using IcebergMetadataLogEntries = std::vector<IcebergMetadataLogEntry>;

    static constexpr auto name = "Iceberg";

    const char * getName() const override { return name; }

    IcebergMetadata(
        ObjectStoragePtr object_storage_,
        StorageObjectStorageConfigurationPtr configuration_,
        Iceberg::PersistentTableComponents && persistent_components_,
        ContextPtr context_,
        std::optional<Iceberg::MetadataFileWithInfo> cached_latest_metadata_ = std::nullopt);

    ~IcebergMetadata() override;

    /// Get table schema parsed from metadata.
    NamesAndTypesList getTableSchema(ContextPtr local_context) const override;

    std::optional<DataLakeTableStateSnapshot> getTableStateSnapshot(ContextPtr local_context) const override;
    std::unique_ptr<StorageInMemoryMetadata> buildStorageMetadataFromState(const DataLakeTableStateSnapshot &, ContextPtr local_context) const override;
    SettingsChanges getSettingsToResolveState(const DataLakeTableStateSnapshot & state) const override;
    bool shouldReloadSchemaForConsistency(ContextPtr local_context) const override;

    bool operator==(const IDataLakeMetadata & /*other*/) const override { return false; }

    static void createInitial(
        const ObjectStoragePtr & object_storage,
        const StorageObjectStorageConfigurationWeakPtr & configuration,
        const ContextPtr & local_context,
        const std::optional<ColumnsDescription> & columns,
        ASTPtr partition_by,
        ASTPtr order_by,
        bool if_not_exists,
        std::shared_ptr<DataLake::ICatalog> catalog,
        const StorageID & table_id_);

    static DataLakeMetadataPtr create(
        const ObjectStoragePtr & object_storage,
        const StorageObjectStorageConfigurationWeakPtr & configuration,
        const ContextPtr & local_context);

    std::shared_ptr<NamesAndTypesList> getInitialSchemaByPath(ContextPtr local_context, ObjectInfoPtr object_info) const override;
    std::shared_ptr<const ActionsDAG> getSchemaTransformer(ContextPtr local_context, ObjectInfoPtr object_info) const override;

<<<<<<< HEAD
    static Int32 parseTableSchema(const Poco::JSON::Object::Ptr & metadata_object, Iceberg::IcebergSchemaProcessor & schema_processor);
=======
    static Int32 parseTableSchema(
        const Poco::JSON::Object::Ptr & metadata_object,
        Iceberg::IcebergSchemaProcessor & schema_processor,
        ContextPtr context_,
        LoggerPtr metadata_logger);
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)

    bool supportsUpdate() const override { return true; }

    void update(const ContextPtr & context) override;

    void setExplicitMetadataFilePath(const String & path) override;

    bool supportsWrites() const override { return true; }
    bool supportsParallelInsert() const override { return true; }

    std::optional<String> getRefreshCursor(ContextPtr local_context) const override;

    IcebergHistory getHistory(ContextPtr local_context) const;
    IcebergMetadataLogEntries getMetadataLogEntries(ContextPtr local_context) const;

    /// Returns file records contributed by a single manifest list entry of `data_snapshot`.
    IcebergFiles getFilesForManifest(
        const Iceberg::IcebergDataSnapshotPtr & data_snapshot,
        const Iceberg::TableStateSnapshot & table_state,
        size_t manifest_index,
        ContextPtr local_context) const;

    static bool supportsTotalRows(ContextPtr, ObjectStorageType) { return true; }
    std::optional<size_t> totalRows(ContextPtr local_context, const std::optional<DataLakeTableStateSnapshot> & state) const override;
    static bool supportsTotalBytes(ContextPtr, ObjectStorageType) { return true; }
    std::optional<size_t> totalBytes(ContextPtr Local_context) const override;
    std::optional<MinMaxCountStatistics> getMinMaxCountStatistics(
        const MinMaxCountColumns & columns, ContextPtr local_context, const std::optional<DataLakeTableStateSnapshot> & state) const override;

    bool isDataSortedBySortingKey(StorageMetadataPtr storage_metadata_snapshot, ContextPtr context) const override;

    bool supportsLazyMaterialization(StorageMetadataPtr storage_metadata_snapshot, ContextPtr context) const override;

    std::optional<DataLakeReadEstimate>
    estimateRead(StorageMetadataPtr storage_metadata_snapshot, const ActionsDAG * filter, const Names & column_names, ContextPtr context) const override;

    ColumnMapperPtr getColumnMapperForObject(ObjectInfoPtr object_info) const override;

    ColumnMapperPtr getColumnMapperForCurrentSchema(StorageMetadataPtr storage_metadata_snapshot, ContextPtr context) const override;
    ColumnMapperPtr getCurrentSchemaColumnMapperForFilters(StorageMetadataPtr storage_metadata_snapshot, ContextPtr context) const override;

    /// The table is written only through a session: `write` is not implemented.
    StorageWriteSessionPtr beginWrite(
        SharedHeader sample_block,
        StorageMetadataPtr metadata_snapshot,
        const StorageID & table_id,
        ObjectStoragePtr object_storage,
        StorageObjectStorageConfigurationPtr configuration,
        const std::optional<FormatSettings> & format_settings,
        ContextPtr context,
        std::shared_ptr<DataLake::ICatalog> catalog) override;

    bool supportsImport(ContextPtr) const override { return true; }

    SinkToStoragePtr import(
        std::shared_ptr<DataLake::ICatalog> catalog,
        const std::function<void(const std::string &)> & new_file_path_callback,
        SharedHeader sample_block,
        const std::string & iceberg_metadata_json_string,
        const std::optional<FormatSettings> & format_settings,
        ContextPtr context) override;

    /// Commit an export-partition transaction. All parameters that are saved in ZooKeeper at the
    /// start of the export operation (schema_id, partition_spec_id, partition_values,
    /// partition_columns, partition_types) must be provided by the caller.
    /// The partition spec object is derived from the metadata using partition_spec_id.
    /// If the live metadata has diverged (schema or partition spec changed) the call throws
    /// immediately — the caller must restart from scratch.
    ///
    /// data_file_paths contains the metadata-path for each exported data file (as recorded in
    /// ZooKeeper).  For every path a co-located sidecar Avro file (same path, ".avro" extension)
    /// must exist in the object storage; it supplies record_count and file_size_in_bytes.
    IStorage::ExportPartitionCommitInfo commitExportPartitionTransaction(
        std::shared_ptr<DataLake::ICatalog> catalog,
        const StorageID & table_id,
        const String & transaction_id,
        Int64 original_schema_id,
        Int64 partition_spec_id,
        const Block & partition_source_block,
        SharedHeader sample_block,
        const std::vector<String> & data_file_paths,
        StorageObjectStorageConfigurationPtr configuration,
        ContextPtr context) override;

    CompressionMethod getCompressionMethod() const { return persistent_components.metadata_compression_method; }

    bool optimize(
        const StorageMetadataPtr & metadata_snapshot,
        ContextPtr context,
        const std::optional<FormatSettings> & format_settings,
        std::shared_ptr<DataLake::ICatalog> catalog) override;
    bool optimizeManifestFiles(
        const StorageMetadataPtr & metadata_snapshot,
        ContextPtr context,
        std::shared_ptr<DataLake::ICatalog> catalog,
        const StorageID & storage_id);
    bool supportsDelete() const override { return true; }
    void mutate(
        const MutationCommands & commands,
        StoragePtr storage_ptr,
        ContextPtr context,
        const StorageID & storage_id,
        StorageMetadataPtr metadata_snapshot,
        std::shared_ptr<DataLake::ICatalog> catalog,
        const std::optional<FormatSettings> & format_settings) override;

    void checkMutationIsPossible(const MutationCommands & commands) override;

    static bool supportsTruncate() { return true; }
    void truncate(ContextPtr context, std::shared_ptr<DataLake::ICatalog> catalog, const StorageID & storage_id) override;

    void modifyFormatSettings(FormatSettings & format_settings, const Context & local_context) const override;
    void addDeleteTransformers(ObjectInfoPtr object_info, QueryPipelineBuilder & builder, const std::optional<FormatSettings> & format_settings, FormatParserSharedResourcesPtr parser_shared_resources, ContextPtr local_context) const override;
    void checkAlterIsPossible(const AlterCommands & commands) override;
    void checkAlterPartitionIsPossible(const PartitionCommands & commands) const override;
    void alter(
        const AlterCommands & params,
        ContextPtr context,
        const StorageID & storage_id,
        std::shared_ptr<DataLake::ICatalog> catalog) override;
    Pipe alterPartition(
        const PartitionCommands & commands,
        ContextPtr context,
        std::shared_ptr<DataLake::ICatalog> catalog,
        StorageID storage_id) override;

    Pipe executeCommand(
        const String & command_name,
        const ASTPtr & args,
        ObjectStoragePtr object_storage,
        StorageObjectStorageConfigurationPtr configuration,
        std::shared_ptr<DataLake::ICatalog> catalog,
        ContextPtr context,
        const StorageID & storage_id) override;

    ObjectIterator iterate(
        const ActionsDAG * filter_dag,
        FileProgressCallback callback,
        size_t list_batch_size,
        StorageMetadataPtr storage_metadata,
        ContextPtr local_context) const override;

    void drop(ContextPtr context) override;

    DataLakeMetadataPtr cloneWithNewSettings(StorageObjectStorageConfigurationPtr configuration, ContextPtr context) const override;

    static DataLakeMetadataPtr createWithDeserialization(
        const ObjectStoragePtr & object_storage,
        const StorageObjectStorageConfigurationWeakPtr & configuration,
        const ContextPtr & local_context,
        ReadBuffer & in);

    std::pair<Iceberg::IcebergDataSnapshotPtr, Iceberg::TableStateSnapshot> getRelevantState(
        const ContextPtr & context,
        bool force_fetch_latest_metadata = false,
        bool ignore_metadata_pointer_overrides = false) const;

    std::pair<Iceberg::IcebergDataSnapshotPtr, Iceberg::TableStateSnapshot> getRelevantState(
        const ContextPtr & context, const Iceberg::MetadataFileWithInfo & metadata_file) const;

    const DB::Iceberg::PersistentTableComponents & getPersistentComponents() const
    {
        return persistent_components;
    }

    Poco::JSON::Object::Ptr getMetadataJSON(ContextPtr local_context) const;

    std::optional<String> partitionKey(ContextPtr) const override;
    std::optional<String> sortingKey(ContextPtr) const override;

private:
    static std::pair<Iceberg::PersistentTableComponents, Iceberg::MetadataFileWithInfo> initializePersistentTableComponents(
        ObjectStoragePtr object_storage,
        StorageObjectStorageConfigurationPtr configuration,
        IcebergMetadataFilesCachePtr cache_ptr,
        ContextPtr context_,
        LoggerPtr log);

    Iceberg::IcebergDataSnapshotPtr
    getIcebergDataSnapshot(const IcebergMetadataFilesCacheCellPtr & metadata_cell, Int64 snapshot_id, ContextPtr local_context) const;

    Iceberg::IcebergDataSnapshotPtr createIcebergDataSnapshotFromSnapshotJSON(Poco::JSON::Object::Ptr metadata_object, Poco::JSON::Object::Ptr snapshot_object, Int64 snapshot_id, ContextPtr local_context) const;
    std::pair<Iceberg::IcebergDataSnapshotPtr, Int32>
    getStateImpl(const ContextPtr & local_context, const IcebergMetadataFilesCacheCellPtr & metadata_cell) const;
    std::pair<Iceberg::IcebergDataSnapshotPtr, Iceberg::TableStateSnapshot>
    getState(const ContextPtr & local_context, const String & metadata_path, Int32 metadata_version) const;
    Iceberg::IcebergDataSnapshotPtr
    getRelevantDataSnapshotFromTableStateSnapshot(Iceberg::TableStateSnapshot table_state_snapshot, ContextPtr local_context) const;
    StorageObjectStorageConfigurationPtr getConfiguration() const;
    DataLakeStorageSettings getMetadataLookupSettings() const;

    /// A negative schema id is the one of a manifest schema without `schema-id`, which only a server that has read the manifest knows,
    /// and a cluster function worker does not read the manifests.
    void registerManifestSchemaIfUnknown(const ContextPtr & local_context, Int32 schema_id) const;

    /// Refuse `operation` while the table root is deeper than the queried path, because anything
    /// scoped to the queried path reaches beyond this table there.
    void checkTableRootIsQueriedPath(std::string_view operation) const;

    /// Non-empty return value means the attempt succeeded (covers both the normal
    /// publish path and the `isExportPartitionTransactionAlreadyCommitted` short-circuit).
    /// An empty `ExportPartitionCommitInfo` means the caller must retry. The
    /// short-circuit branch fills `iceberg_metadata_file` with a sentinel note since
    /// the original committer's paths are not trivially recoverable from inside this call.
    std::optional<IStorage::ExportPartitionCommitInfo> commitImportPartitionTransactionImpl(
        FileNamesGenerator & filename_generator,
        Poco::JSON::Object::Ptr & metadata,
        Poco::JSON::Object::Ptr & partition_spec,
        const String & transaction_id,
        Int64 original_schema_id,
        Int64 partition_spec_id,
        const std::vector<Field> & partition_values,
        const std::vector<String> & partition_columns,
        const DataTypes & partition_types,
        SharedHeader sample_block,
        const std::vector<String> & data_file_paths,
        const std::vector<IcebergSerializedFileStats> & per_file_stats,
        Int64 total_data_files,
        Int64 total_rows,
        Int64 total_chunks_size,
        std::shared_ptr<DataLake::ICatalog> catalog,
        const StorageID & table_id,
        const String & blob_storage_type_name,
        const String & blob_storage_namespace_name,
        ContextPtr context);

    std::optional<String> getPartitionKey(ContextPtr local_context, Iceberg::TableStateSnapshot actual_table_state_snapshot) const;
    KeyDescription getSortingKey(ContextPtr local_context, Iceberg::TableStateSnapshot actual_table_state_snapshot) const;

    LoggerPtr log;
    const ObjectStoragePtr object_storage;
    const DB::Iceberg::PersistentTableComponents persistent_components;
    const DataLakeStorageSettingsPtr data_lake_settings;
    MultiVersion<String> explicit_metadata_file_path;
    const String write_format;
    BackgroundSchedulePoolTaskHolder background_metadata_prefetch_task;
    ObjectIterator prepared_iterator;

<<<<<<< HEAD
    mutable std::mutex cached_latest_metadata_mutex;
    mutable std::optional<Iceberg::MetadataFileWithInfo> cached_latest_metadata TSA_GUARDED_BY(cached_latest_metadata_mutex);

    /// The name mapping of the `metadata.json` at the paired path.
    mutable std::mutex last_name_mapping_mutex;
    mutable std::optional<std::pair<String, IcebergNameMappingPtr>> last_name_mapping TSA_GUARDED_BY(last_name_mapping_mutex);

    IcebergNameMappingPtr getNameMappingOfMetadataFile(const String & metadata_file_path, ContextPtr local_context) const;

    Iceberg::MetadataFileWithInfo fetchLatestMetadata(
        const ContextPtr & context, bool force_fetch_latest_metadata, bool ignore_metadata_pointer_overrides) const;

    KeyDescription getSortingKey(ContextPtr local_context, Iceberg::TableStateSnapshot actual_table_state_snapshot) const;

=======
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
    void backgroundMetadataPrefetcherThread();

    void alterPartitionDropImpl(
        const PartitionCommand & command, ContextPtr context, std::shared_ptr<DataLake::ICatalog> catalog, StorageID storage_id);
};
}

#endif
