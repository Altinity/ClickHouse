#pragma once
#include "Storages/ObjectStorage/DataLakes/Iceberg/ChunkPartitioner.h"
#include "Storages/ObjectStorage/DataLakes/Iceberg/FileNamesGenerator.h"
#include "config.h"

#if USE_AVRO

#include <Poco/JSON/Array.h>
#include <Poco/JSON/Object.h>
#include <Poco/JSON/Parser.h>

#include <Core/Types.h>
#include <Disks/DiskObjectStorage/ObjectStorages/IObjectStorage.h>
#include <Interpreters/Context_fwd.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/ManifestFile.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/SchemaProcessor.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Snapshot.h>

#include <atomic>
#include <mutex>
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
#include <Storages/ObjectStorage/Utils.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/ExternalPathResolver.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/SnapshotFilesTraversal.h>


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

class IcebergMetadata : public IDataLakeMetadata
{
public:
    using IcebergHistory = std::vector<Iceberg::IcebergHistoryRecord>;
    using IcebergFiles = std::vector<IcebergFileRecord>;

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

    enum class SchemaParsing
    {
        Parse,
        Skip,
    };

    static Int32 parseTableSchema(
        const Poco::JSON::Object::Ptr & metadata_object,
        Iceberg::IcebergSchemaProcessor & schema_processor,
        ContextPtr context_,
        LoggerPtr metadata_logger,
        SchemaParsing schema_parsing = SchemaParsing::Parse);

    bool supportsUpdate() const override { return true; }

    void update(const ContextPtr & context) override;

    bool supportsWrites() const override { return true; }
    bool supportsParallelInsert() const override { return true; }
    bool supportsTruncate() const override { return true; }
    void truncate(ContextPtr context, std::shared_ptr<DataLake::ICatalog> catalog, const StorageID & storage_id) override;

    IcebergHistory getHistory(ContextPtr local_context) const;

    /// Returns file records contributed by a single manifest list entry of `data_snapshot`.
    IcebergFiles getFilesForManifest(
        const Iceberg::IcebergDataSnapshotPtr & data_snapshot,
        const Iceberg::TableStateSnapshot & table_state,
        size_t manifest_index,
        ContextPtr local_context) const;

    static bool supportsTotalRows(ContextPtr, ObjectStorageType) { return true; }

    /// Live DATA files with identity partition values (including SQL NULL) and `record_count`.
    /// Resolved from `datalake_table_state` on `storage_metadata`, the snapshot pinned at analysis.
    /// nullopt when that state is missing or an exact answer is impossible: equality or position deletes,
    /// deletion vectors, an unreadable path, or a negative `record_count`. An empty snapshot is an empty vector.
    std::optional<std::vector<IdentityPartitionFile>> getDataFileIdentityPartitions(
        StorageMetadataPtr storage_metadata, const Names & required_columns, ContextPtr local_context) const;
    std::optional<size_t> totalRows(ContextPtr local_context, const std::optional<DataLakeTableStateSnapshot> & state) const override;
    static bool supportsTotalBytes(ContextPtr, ObjectStorageType) { return true; }
    std::optional<size_t> totalBytes(ContextPtr Local_context) const override;

    bool isDataSortedBySortingKey(StorageMetadataPtr storage_metadata_snapshot, ContextPtr context) const override;

    bool supportsLazyMaterialization(StorageMetadataPtr storage_metadata_snapshot, ContextPtr context) const override;

    ColumnMapperPtr getColumnMapperForObject(ObjectInfoPtr object_info) const override;

    ColumnMapperPtr getColumnMapperForCurrentSchema(StorageMetadataPtr storage_metadata_snapshot, ContextPtr context) const override;

    SinkToStoragePtr write(
        SharedHeader sample_block,
        const StorageID & table_id,
        ObjectStoragePtr object_storage,
        StorageObjectStorageConfigurationPtr /*configuration*/,
        const std::optional<FormatSettings> & format_settings,
        ContextPtr context,
        std::shared_ptr<DataLake::ICatalog> catalog) override;

    bool supportsImport(ContextPtr) const override { return true; }

    NamesAndTypesList getExportDestinationColumns(const std::string & iceberg_metadata_json_string, ContextPtr context) const override;

    void checkExportDestinationUnchanged(const std::string & iceberg_metadata_json_string, ContextPtr context) const override;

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

    std::string getTableLocation() const override { return persistent_components.table_location; }

    bool optimize(
        const StorageMetadataPtr & metadata_snapshot,
        ContextPtr context,
        const std::optional<FormatSettings> & format_settings,
        std::shared_ptr<DataLake::ICatalog> catalog,
        const StorageID & storage_id) override;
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

    void checkCanBeDropped(ContextPtr query_context) const override;
    void drop(bool delete_data) override;

    static DataLakeMetadataPtr createWithDeserialization(
        const ObjectStoragePtr & object_storage,
        const StorageObjectStorageConfigurationWeakPtr & configuration,
        const ContextPtr & local_context,
        ReadBuffer & in);

    std::pair<Iceberg::IcebergDataSnapshotPtr, Iceberg::TableStateSnapshot> getRelevantState(
        const ContextPtr & context,
        bool force_fetch_latest_metadata = false,
        SchemaParsing schema_parsing = SchemaParsing::Parse) const;

    std::pair<Iceberg::IcebergDataSnapshotPtr, Iceberg::TableStateSnapshot> getState(
        const ContextPtr & local_context,
        const String & metadata_path,
        Int32 metadata_version,
        SchemaParsing schema_parsing = SchemaParsing::Parse) const;

    const DB::Iceberg::PersistentTableComponents & getPersistentComponents() const
    {
        return persistent_components;
    }

    Poco::JSON::Object::Ptr getMetadataJSON(ContextPtr local_context) const;

    std::optional<String> partitionKey(ContextPtr) const override;
    std::optional<String> sortingKey(ContextPtr) const override;

private:
    /// The schema a data file is read with: the schema it was written with, or the schema of the query (see the definition).
    static Iceberg::MetadataNameMappingPtr getNameMappingOfObject(const IcebergDataObjectInfo & object_info);
    Int32 getReadSchemaId(const IcebergDataObjectInfo & object_info) const;

    static std::pair<Iceberg::PersistentTableComponents, Iceberg::MetadataFileWithInfo> initializePersistentTableComponents(
        ObjectStoragePtr object_storage,
        StorageObjectStorageConfigurationPtr configuration,
        IcebergMetadataFilesCachePtr cache_ptr,
        ContextPtr context_,
        LoggerPtr log);

    Iceberg::IcebergDataSnapshotPtr getIcebergDataSnapshot(
        Poco::JSON::Object::Ptr metadata_object, Int64 snapshot_id, ContextPtr local_context, SchemaParsing schema_parsing) const;

    Iceberg::IcebergDataSnapshotPtr createIcebergDataSnapshotFromSnapshotJSON(Poco::JSON::Object::Ptr metadata_object, Poco::JSON::Object::Ptr snapshot_object, Int64 snapshot_id, ContextPtr local_context) const;
    std::pair<Iceberg::IcebergDataSnapshotPtr, Int32>
    getStateImpl(const ContextPtr & local_context, Poco::JSON::Object::Ptr metadata_object, SchemaParsing schema_parsing) const;
    Iceberg::IcebergDataSnapshotPtr
    getRelevantDataSnapshotFromTableStateSnapshot(Iceberg::TableStateSnapshot table_state_snapshot, ContextPtr local_context) const;
    StorageObjectStorageConfigurationPtr getConfiguration() const;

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
        String & metadata_file_path,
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

    /// Files outside the table directory that `iceberg_delete_data_on_drop` deletes.
    std::vector<Iceberg::ExternalFile> collectExternalFilesToDeleteOnDrop(ContextPtr context) const;

    LoggerPtr log;
    const ObjectStoragePtr object_storage;
    mutable std::shared_ptr<ExternalStorageCache> external_storages;
    /// Set by `checkCanBeDropped` once the dropping user is allowed to delete the external files.
    mutable std::atomic<bool> external_files_drop_authorized = false;

    /// What an export needs from the table metadata it was scheduled against: the schema id and the partition spec id
    /// it pinned, and the columns that schema derives to. All of a task's parts carry the same metadata, so it is
    /// parsed and derived once.
    struct ExportDestinationInfo
    {
        Int64 schema_id = 0;
        Int64 spec_id = 0;
        NamesAndTypesList columns;
    };

    std::shared_ptr<const ExportDestinationInfo> getExportDestinationInfo(const std::string & iceberg_metadata_json_string, ContextPtr context) const;

    static constexpr size_t export_destination_cache_capacity = 8;
    mutable std::mutex export_destination_cache_mutex;
    /// Keyed by the metadata text itself, so an entry can never be stale. Oldest entry is dropped first.
    mutable std::vector<std::pair<String, std::shared_ptr<const ExportDestinationInfo>>> export_destination_cache TSA_GUARDED_BY(export_destination_cache_mutex);

    /// The ids of the latest metadata file `checkExportDestinationUnchanged` has read. A metadata file never changes, so
    /// they are reused for as long as the latest file is that same one.
    struct LatestExportDestinationIds
    {
        String metadata_path;
        Int64 schema_id = 0;
        Int64 spec_id = 0;
    };
    mutable std::optional<LatestExportDestinationIds> export_latest_ids TSA_GUARDED_BY(export_destination_cache_mutex);
    DB::Iceberg::PersistentTableComponents persistent_components;
    const DataLakeStorageSettings & data_lake_settings;
    const String write_format;
    BackgroundSchedulePoolTaskHolder background_metadata_prefetch_task;
    ObjectIterator prepared_iterator;

    mutable std::mutex cached_latest_metadata_mutex;
    mutable std::optional<Iceberg::MetadataFileWithInfo> cached_latest_metadata TSA_GUARDED_BY(cached_latest_metadata_mutex);

    Iceberg::MetadataFileWithInfo fetchLatestMetadata(const ContextPtr & context, bool force_fetch_latest_metadata) const;

    void backgroundMetadataPrefetcherThread();

    void alterPartitionDropImpl(
        const PartitionCommand & command,
        ContextPtr context,
        std::shared_ptr<DataLake::ICatalog> catalog,
        const StorageID & storage_id);
};

/// Find the partition spec / schema object by id inside a metadata JSON document.
/// Throws METADATA_MISMATCH if not found.
Poco::JSON::Object::Ptr lookupPartitionSpec(const Poco::JSON::Object::Ptr & metadata, Int64 spec_id);
Poco::JSON::Object::Ptr lookupSchema(const Poco::JSON::Object::Ptr & metadata, Int64 schema_id);
}

#endif
