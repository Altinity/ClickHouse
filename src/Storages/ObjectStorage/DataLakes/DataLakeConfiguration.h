#pragma once

#include "config.h"

#include <Disks/DiskFromAST.h>
#include <IO/WriteBuffer.h>
#include <IO/VarInt.h>
#include <Storages/ObjectStorage/DataLakes/DeltaLakeMetadataDeltaKernel.h>

#include <Storages/IStorage.h>
#include <Storages/NamedCollectionsHelpers.h>
#include <Storages/ObjectStorage/Azure/Configuration.h>
#include <Storages/ObjectStorage/DataLakes/HudiMetadata.h>
#include <Storages/ObjectStorage/DataLakes/IDataLakeMetadata.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergMetadata.h>
#include <Storages/ObjectStorage/DataLakes/Paimon/PaimonMetadata.h>
#include <Storages/ObjectStorage/DataLakes/DataLakeStorageSettings.h>
#include <Storages/ObjectStorage/HDFS/Configuration.h>
#include <Storages/ObjectStorage/Local/Configuration.h>
#include <Storages/ObjectStorage/S3/Configuration.h>
#if USE_AWS_S3 && USE_GOOGLE_CLOUD
#include <Storages/ObjectStorage/GCS/Configuration.h>
#endif
#include <Storages/ObjectStorage/StorageObjectStorageConfiguration.h>
#include <Storages/StorageFactory.h>
#include <Storages/ColumnsDescription.h>
#include <Formats/FormatFilterInfo.h>
#include <Formats/FormatFactory.h>
#include <Parsers/ASTLiteral.h>
#include <Parsers/ASTFunction.h>
#include <Parsers/ASTIdentifier.h>
#include <Parsers/ASTSetQuery.h>
#include <optional>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <utility>

#include <Common/ErrorCodes.h>
#include <Common/filesystemHelpers.h>
#include <base/pathToString.h>
#include <Disks/DiskType.h>
#include <Disks/DiskObjectStorage/ObjectStorages/IObjectStorage.h>
#include <Storages/ObjectStorage/StorageObjectStorageConfiguration.h>
#include <Storages/ObjectStorage/Utils.h>
#include <Disks/DiskObjectStorage/DiskObjectStorage.h>
#include <Disks/DiskObjectStorage/ObjectStorages/Local/LocalObjectStorage.h>
#include <Interpreters/Context.h>
#include <Interpreters/DatabaseCatalog.h>
#include <Databases/DataLake/DatabaseDataLake.h>

#include <fmt/ranges.h>


namespace DB
{

namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int LOGICAL_ERROR;
    extern const int PATH_ACCESS_DENIED;
}

namespace DataLakeStorageSetting
{
    extern const DataLakeStorageSettingsDatabaseDataLakeCatalogType storage_catalog_type;
    extern const DataLakeStorageSettingsString object_storage_endpoint;
    extern const DataLakeStorageSettingsString storage_aws_access_key_id;
    extern const DataLakeStorageSettingsSecretString storage_aws_secret_access_key;
    extern const DataLakeStorageSettingsString storage_region;
    extern const DataLakeStorageSettingsString storage_aws_role_arn;
    extern const DataLakeStorageSettingsString storage_aws_role_session_name;
    extern const DataLakeStorageSettingsString storage_catalog_url;
    extern const DataLakeStorageSettingsString storage_warehouse;
    extern const DataLakeStorageSettingsSecretString storage_catalog_credential;

    extern const DataLakeStorageSettingsString storage_auth_scope;
    extern const DataLakeStorageSettingsSecretString storage_auth_header;
    extern const DataLakeStorageSettingsString storage_oauth_server_uri;
    extern const DataLakeStorageSettingsBool storage_oauth_server_use_request_body;
    extern const DataLakeStorageSettingsString iceberg_metadata_file_path;
}

struct FormatParserSharedResources;
using FormatParserSharedResourcesPtr = std::shared_ptr<FormatParserSharedResources>;

template <typename T>
concept StorageConfiguration = std::derived_from<T, StorageObjectStorageConfiguration>;

template <StorageConfiguration BaseStorageConfiguration, typename DataLakeMetadata, bool is_cluster_supported = true>
class DataLakeConfiguration : public BaseStorageConfiguration, public std::enable_shared_from_this<StorageObjectStorageConfiguration>
{
public:
    DataLakeConfiguration() {}

    explicit DataLakeConfiguration(
        DataLakeStorageSettingsPtr settings_,
        std::optional<std::string> catalog_namespaces_ = std::nullopt)
        : settings(settings_)
        , catalog_namespaces(catalog_namespaces_.value_or("*")) {}

    bool isDataLakeConfiguration() const override { return true; }

    bool isIcebergConfiguration() const override
    {
#if USE_AVRO
        return std::is_same_v<DataLakeMetadata, IcebergMetadata>;
#else
        return false;
#endif
    }

    bool isDeltaLakeConfiguration() const override
    {
#if USE_PARQUET && USE_DELTA_KERNEL_RS
        return std::is_same_v<DataLakeMetadata, DeltaLakeMetadataDeltaKernel>;
#else
        return false;
#endif
    }

    /// Only DeltaLake can onboard an existing table from a columnless CREATE (schema read from the
    /// `_delta_log`); Iceberg's create path still requires an explicit schema, so it keeps the default.
    bool supportsCreateFromExistingTableInCatalog() const override
    {
#if USE_PARQUET && USE_DELTA_KERNEL_RS
        return std::is_same_v<DataLakeMetadata, DeltaLakeMetadataDeltaKernel>;
#else
        return false;
#endif
    }

    DataLakeStorageSettingsPtr getDataLakeSettings() const override
    {
        std::lock_guard lock(settings_mutex);
        return settings;
    }

    void setDataLakeSettings(ContextPtr local_context, DataLakeStorageSettingsPtr new_settings) override
    {
        DataLakeStorageSettingsPtr previous_settings;
        {
            std::lock_guard lock(settings_mutex);
            previous_settings = std::exchange(settings, std::move(new_settings));
        }

        auto metadata = tryGetMetadata();
        if (!metadata)
            return;

        std::shared_ptr<IDataLakeMetadata> fresh;
        try
        {
            fresh = metadata->cloneWithNewSettings(this->shared_from_this(), local_context);
        }
        catch (...)
        {
            std::lock_guard lock(settings_mutex);
            settings = std::move(previous_settings);
            throw;
        }

        std::shared_ptr<IDataLakeMetadata> displaced;
        {
            std::lock_guard lock(metadata_mutex);
            displaced = std::exchange(current_metadata, std::move(fresh));
        }
    }

    void setExplicitMetadataFilePath(const String & path) override
    {
        if (auto metadata = tryGetMetadata())
            metadata->setExplicitMetadataFilePath(path);
    }

    std::string getEngineName() const override { return DataLakeMetadata::name + BaseStorageConfiguration::getEngineName(); }

    StorageObjectStorageConfiguration::Path getRawPath() const override
    {
        auto result = BaseStorageConfiguration::getRawPath().path;
        if (result.empty())
            return StorageObjectStorageConfiguration::Path("");

        return StorageObjectStorageConfiguration::Path(result.ends_with('/') ? result : result + "/");
    }
    void setRawPath(const StorageObjectStorageConfiguration::Path & path) override { BaseStorageConfiguration::setRawPath(path); }

    void update(ObjectStoragePtr object_storage, ContextPtr local_context) override
    {
        BaseStorageConfiguration::update(object_storage, local_context);
        assertLocalPathCorrect(object_storage, local_context);
        if (auto metadata = tryGetMetadata(); metadata && metadata->supportsUpdate())
        {
            metadata->update(local_context);
            return;
        }
        auto fresh = DataLakeMetadata::create(object_storage, weak_from_this(), local_context);
        /// Destroyed after the lock is released: ~IcebergMetadata waits for its background
        /// prefetch task, so it must never run while metadata_mutex is held.
        std::shared_ptr<IDataLakeMetadata> displaced;
        {
            std::lock_guard lock(metadata_mutex);
            displaced = std::exchange(current_metadata, std::move(fresh));
        }
    }

    void lazyInitializeIfNeeded(ObjectStoragePtr object_storage, ContextPtr local_context) override
    {
        if (tryGetMetadata())
            return;
        BaseStorageConfiguration::update(object_storage, local_context);
        assertLocalPathCorrect(object_storage, local_context);
        auto fresh = DataLakeMetadata::create(object_storage, weak_from_this(), local_context);
        std::shared_ptr<IDataLakeMetadata> displaced;
        {
            std::lock_guard lock(metadata_mutex);
            /// Compare-and-set: another thread may have published fresher metadata meanwhile.
            if (!current_metadata)
                current_metadata = std::move(fresh);
            else
                displaced = std::move(fresh);
        }
    }

    void create(
        ObjectStoragePtr object_storage,
        ContextPtr local_context,
        const std::optional<ColumnsDescription> & columns,
        ASTPtr partition_by,
        ASTPtr order_by,
        bool if_not_exists,
        std::shared_ptr<DataLake::ICatalog> catalog,
        const StorageID & table_id_) override
    {
        BaseStorageConfiguration::update(object_storage, local_context);

        assertLocalPathCorrect(object_storage, local_context);
        DataLakeMetadata::createInitial(
            object_storage, weak_from_this(), local_context, columns, partition_by, order_by, if_not_exists, catalog, table_id_);
    }

    bool supportsDelete() const override
    {
        return getMetadata()->supportsDelete();
    }

    bool supportsTruncate() const override
    {
        return DataLakeMetadata::supportsTruncate();
    }

    bool supportsParallelInsert() const override
    {
        return getMetadata()->supportsParallelInsert();
    }

    void mutate(const MutationCommands & commands,
        ContextPtr context,
        StoragePtr storage_ptr,
        const StorageID & storage_id,
        StorageMetadataPtr metadata_snapshot,
        std::shared_ptr<DataLake::ICatalog> catalog,
        const std::optional<FormatSettings> & format_settings) override
    {
        getMetadata()->mutate(commands, storage_ptr, context, storage_id, metadata_snapshot, catalog, format_settings);
    }

    void checkMutationIsPossible(ObjectStoragePtr object_storage, ContextPtr context, const MutationCommands & commands) override
    {
        lazyInitializeIfNeeded(object_storage, context);
        getMetadata()->checkMutationIsPossible(commands);
    }

    void checkAlterIsPossible(ObjectStoragePtr object_storage, ContextPtr context, const AlterCommands & commands) override
    {
        lazyInitializeIfNeeded(object_storage, context);
        getMetadata()->checkAlterIsPossible(commands);
    }

    void checkAlterPartitionIsPossible(ObjectStoragePtr object_storage, ContextPtr context, const PartitionCommands & commands) override
    {
        lazyInitializeIfNeeded(object_storage, context);
        getMetadata()->checkAlterPartitionIsPossible(commands);
    }

    Pipe alterPartition(
        ObjectStoragePtr object_storage,
        const PartitionCommands & commands,
        ContextPtr context,
        std::shared_ptr<DataLake::ICatalog> catalog,
        StorageID storage_id) override
    {
        lazyInitializeIfNeeded(object_storage, context);
        return getMetadata()->alterPartition(commands, context, std::move(catalog), std::move(storage_id));
    }

    void alter(
        ObjectStoragePtr object_storage,
        const AlterCommands & params,
        ContextPtr context,
        const StorageID & storage_id,
        std::shared_ptr<DataLake::ICatalog> catalog) override
    {
        lazyInitializeIfNeeded(object_storage, context);
        getMetadata()->alter(params, context, storage_id, catalog);
    }

    ObjectStoragePtr createObjectStorage(ContextPtr context, bool is_readonly, StorageObjectStorageConfiguration::CredentialsConfigurationCallback refresh_credentials_callback) override
    {
        if (ready_object_storage)
            return ready_object_storage;
        return BaseStorageConfiguration::createObjectStorage(context, is_readonly, refresh_credentials_callback);
    }

    void check(ContextPtr context) override
    {
        if (ready_object_storage
            && (ready_object_storage->getType() == ObjectStorageType::S3
                || ready_object_storage->getType() == ObjectStorageType::Azure))
            this->checkFormat();
        else
            BaseStorageConfiguration::check(context);
    }

    std::optional<ColumnsDescription> tryGetTableStructureFromMetadata(ContextPtr local_context) const override
    {
        if (auto schema = getMetadata()->getTableSchema(local_context); !schema.empty())
        {
            validateLakeSchemaColumnNames(schema, DataLakeMetadata::name);
            return ColumnsDescription(std::move(schema));
        }
        return std::nullopt;
    }

    bool supportsTotalRows(ContextPtr context, ObjectStorageType storage_type) const override
    {
        return DataLakeMetadata::supportsTotalRows(context, storage_type);
    }

    std::optional<size_t> totalRows(ContextPtr local_context, const std::optional<DataLakeTableStateSnapshot> & state) override
    {
        return getMetadata()->totalRows(local_context, state);
    }

    bool supportsTotalBytes(ContextPtr context, ObjectStorageType storage_type) const override
    {
        return DataLakeMetadata::supportsTotalBytes(context, storage_type);
    }

    std::optional<size_t> totalBytes(ContextPtr local_context) override
    {
        return getMetadata()->totalBytes(local_context);
    }

    std::optional<MinMaxCountStatistics> getMinMaxCountStatistics(
        const MinMaxCountColumns & columns, ContextPtr local_context, const std::optional<DataLakeTableStateSnapshot> & state) override
    {
        return getMetadata()->getMinMaxCountStatistics(columns, local_context, state);
    }

    bool isDataSortedBySortingKey(StorageMetadataPtr metadata_snapshot, ContextPtr local_context) const override
    {
        return getMetadata()->isDataSortedBySortingKey(metadata_snapshot, local_context);
    }

    std::shared_ptr<NamesAndTypesList> getInitialSchemaByPath(ContextPtr local_context, ObjectInfoPtr object_info) const override
    {
        return getMetadata()->getInitialSchemaByPath(local_context, object_info);
    }

    std::shared_ptr<const ActionsDAG> getSchemaTransformer(ContextPtr local_context, ObjectInfoPtr object_info) const override
    {
        return getMetadata()->getSchemaTransformer(local_context, object_info);
    }

    std::optional<DataLakeTableStateSnapshot> getTableStateSnapshot(ContextPtr context) const override
    {
        return getMetadata()->getTableStateSnapshot(context);
    }

    std::unique_ptr<StorageInMemoryMetadata> buildStorageMetadataFromState(
        const DataLakeTableStateSnapshot & state, ContextPtr context) const override
    {
        auto metadata = getMetadata()->buildStorageMetadataFromState(state, context);
        if (metadata)
        {
            validateLakeSchemaColumnNames(metadata->getColumns().getAll(), DataLakeMetadata::name);
            LOG_TEST(log, "Built storage metadata from state with columns: {}",
                metadata->getColumns().toString(/* include_comments */false));
        }
        return metadata;
    }

    bool shouldReloadSchemaForConsistency(ContextPtr context) const override
    {
        return getMetadata()->shouldReloadSchemaForConsistency(context);
    }

    std::shared_ptr<IDataLakeMetadata> getExternalMetadata() override
    {
        return getMetadata();
    }

    bool supportsFileIterator() const override { return true; }

    bool supportsWrites() const override
    {
        return getMetadata()->supportsWrites();
    }

    ObjectIterator iterate(
        const ActionsDAG * filter_dag,
        IDataLakeMetadata::FileProgressCallback callback,
        size_t list_batch_size,
        StorageMetadataPtr storage_metadata,
        ContextPtr context) override
    {
        if constexpr (std::is_same_v<DataLakeMetadata, HudiMetadata>)
            HudiMetadata::pauseBeforeIterate();
        return getMetadata()->iterate(filter_dag, callback, list_batch_size, storage_metadata, context);
    }

    void modifyFormatSettings(FormatSettings & settings_, const Context & local_context) const override
    {
        getMetadata()->modifyFormatSettings(settings_, local_context);
    }

    ColumnMapperPtr getColumnMapperForObject(ObjectInfoPtr object_info) const override
    {
        return getMetadata()->getColumnMapperForObject(object_info);
    }
    ColumnMapperPtr getColumnMapperForCurrentSchema(StorageMetadataPtr storage_metadata_snapshot, ContextPtr context) const override
    {
        return getMetadata()->getColumnMapperForCurrentSchema(storage_metadata_snapshot, context);
    }
    ColumnMapperPtr getCurrentSchemaColumnMapperForFilters(StorageMetadataPtr storage_metadata_snapshot, ContextPtr context) const override
    {
        return getMetadata()->getCurrentSchemaColumnMapperForFilters(storage_metadata_snapshot, context);
    }

    void drop(ContextPtr local_context) override
    {
        if (auto metadata = tryGetMetadata())
            metadata->drop(local_context);
    }

    SinkToStoragePtr write(
        SharedHeader sample_block,
        StorageMetadataPtr metadata_snapshot,
        const StorageID & table_id,
        ObjectStoragePtr object_storage,
        const std::optional<FormatSettings> & format_settings,
        ContextPtr context,
        std::shared_ptr<DataLake::ICatalog> catalog) override
    {
        lazyInitializeIfNeeded(object_storage, context);
        /// When the storage carries no format settings (table functions pass none),
        /// derive them from the context. Substituting FormatSettings{} here (struct
        /// defaults, e.g. `output_string_as_string = false`) made table-function
        /// writes produce parquet without the `String` annotation, unreadable for
        /// external Iceberg readers such as Spark.
        return getMetadata()->write(
            sample_block,
            metadata_snapshot,
            table_id,
            object_storage,
            shared_from_this(),
            format_settings.has_value() ? *format_settings : getFormatSettings(context),
            context,
            catalog);
    }

    StorageWriteSessionPtr beginWrite(
        SharedHeader sample_block,
        StorageMetadataPtr metadata_snapshot,
        const StorageID & table_id,
        ObjectStoragePtr object_storage,
        const std::optional<FormatSettings> & format_settings,
        ContextPtr context,
        std::shared_ptr<DataLake::ICatalog> catalog) override
    {
        lazyInitializeIfNeeded(object_storage, context);
        /// The same format settings as in `write`.
        return getMetadata()->beginWrite(
            sample_block,
            metadata_snapshot,
            table_id,
            object_storage,
            shared_from_this(),
            format_settings.has_value() ? *format_settings : getFormatSettings(context),
            context,
            catalog);
    }

    std::shared_ptr<DataLake::ICatalog> getCatalog([[maybe_unused]] ContextPtr context, [[maybe_unused]] const StorageID & table_id) const override
    {
#if USE_AVRO && USE_PARQUET
        const auto current_settings = getDataLakeSettings();
        if ((*current_settings)[DataLakeStorageSetting::storage_catalog_type].changed
            || (*current_settings)[DataLakeStorageSetting::storage_catalog_url].changed
            || (*current_settings)[DataLakeStorageSetting::storage_aws_access_key_id].changed)
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "Don't use deprecated settings storage_catalog_type, storage_catalog_url, storage_aws_access_key_id");
        auto datalake_database = tryGetDataLakeDatabase(table_id, context);
        if (!datalake_database)
            return nullptr;
        return datalake_database->getCatalog();
#else
        return nullptr;
#endif
    }

    ASTs completeEngineArgsFromCatalog(
        [[maybe_unused]] const StorageID & table_id, [[maybe_unused]] ContextPtr context) override
    {
#if USE_AVRO && USE_PARQUET
        auto datalake_database = tryGetDataLakeDatabase(table_id, context);
        if (!datalake_database)
            return {};
        auto args = datalake_database->getEngineArgsForNewTable(table_id.table_name, this->getType());
        datalake_database->applyCatalogSpecificConfiguration(*this);
        return args;
#else
        return {};
#endif
    }

    bool optimize(
        ObjectStoragePtr object_storage,
        const StorageMetadataPtr & metadata_snapshot,
        ContextPtr context,
        const std::optional<FormatSettings> & format_settings,
        std::shared_ptr<DataLake::ICatalog> catalog) override
    {
        lazyInitializeIfNeeded(object_storage, context);
        return getMetadata()->optimize(metadata_snapshot, context, format_settings, catalog);
    }

    void addDeleteTransformers(ObjectInfoPtr object_info, QueryPipelineBuilder & builder, const std::optional<FormatSettings> & format_settings, FormatParserSharedResourcesPtr parser_shared_resources, ContextPtr local_context) const override
    {
        getMetadata()->addDeleteTransformers(object_info, builder, format_settings, parser_shared_resources, local_context);
    }

    void fromDisk(const String & disk_name, ASTs & args, ContextPtr context, bool with_structure) override
    {
        if (!Context::getGlobalContextInstance()->getAllowedDisksForTableEngines().contains(disk_name))
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Disk '{}' is not allowed for usage in storage engines. The list of allowed disks is defined by server setting `allowed_disks_for_table_engines`", disk_name);

        auto disk = context->getDisk(disk_name);
        /// The setting allows a disk by name, which may be a custom disk built for another session or against an older
        /// `remote_url_allow_hosts`. A replayed definition uses the disk of its own stored definition, so it is exempt.
        if (!this->is_replayed_definition)
            DiskFromAST::ensureDiskIsAllowed(disk, context, /* check_remote_hosts */ true);

        BaseStorageConfiguration::fromDisk(disk_name, args, context, with_structure);
        this->source_disk_name = disk_name;
        /// The table works through a private copy of the disk's object storage: the decorators
        /// (e.g. `CachedObjectStorage`), connection settings and the disk's IO scheduling resources
        /// stay in effect for the table, while per-table setting updates (see `update`) cannot
        /// corrupt the disk's own storage.
        ready_object_storage = disk->getObjectStorage()->clone();
    }

    bool supportsPrewhere() const override
    {
#if USE_AVRO
        return std::is_same_v<DataLakeMetadata, IcebergMetadata>;
#else
        return false;
#endif
    }

    bool supportsLazyMaterialization(StorageMetadataPtr storage_metadata_snapshot, ContextPtr context) const override
    {
        return getMetadata()->supportsLazyMaterialization(storage_metadata_snapshot, context);
    }

    std::optional<DataLakeReadEstimate>
    estimateRead(StorageMetadataPtr storage_metadata_snapshot, const ActionsDAG * filter, const Names & column_names, ContextPtr context) const override
    {
        return getMetadata()->estimateRead(storage_metadata_snapshot, filter, column_names, context);
    }

    /// Data lakes never overwrite an existing data file in place: a new snapshot references new
    /// files. This makes the lazy-materialization reread race-free regardless of the backend.
    bool dataFilesAreImmutable() const override
    {
        return true;
    }

    bool isClusterSupported() const override { return is_cluster_supported; }

    ASTPtr createArgsWithAccessData() const override
    {
        auto res = BaseStorageConfiguration::createArgsWithAccessData();

        std::lock_guard lock(settings_mutex);
        auto iceberg_metadata_file_path = (*settings)[DataLakeStorageSetting::iceberg_metadata_file_path];

        if (iceberg_metadata_file_path.changed)
        {
            auto * arguments = res->template as<ASTExpressionList>();
            if (!arguments)
                throw Exception(ErrorCodes::LOGICAL_ERROR, "Arguments are not an expression list");

            bool has_settings = false;

            for (auto & arg : arguments->children)
            {
                if (auto * settings_ast = arg->template as<ASTSetQuery>())
                {
                    has_settings = true;
                    settings_ast->changes.setSetting("iceberg_metadata_file_path", iceberg_metadata_file_path.value);
                    break;
                }
            }

            if (!has_settings)
            {
                boost::intrusive_ptr<ASTSetQuery> settings_ast = make_intrusive<ASTSetQuery>();
                settings_ast->is_standalone = false;
                settings_ast->changes.setSetting("iceberg_metadata_file_path", iceberg_metadata_file_path.value);
                arguments->children.push_back(settings_ast);
            }
        }

        return res;
    }

private:
    mutable std::mutex settings_mutex;
    DataLakeStorageSettingsPtr settings TSA_GUARDED_BY(settings_mutex);
    ObjectStoragePtr ready_object_storage;
    std::string catalog_namespaces;
    mutable std::mutex metadata_mutex;
    /// Readers take a copy of this pointer under the lock and use that copy, so a concurrent
    /// republish in update() cannot destroy the object they are still calling into.
    std::shared_ptr<IDataLakeMetadata> current_metadata TSA_GUARDED_BY(metadata_mutex);
    LoggerPtr log = getLogger("DataLakeConfiguration");

#if USE_AVRO && USE_PARQUET
    static std::shared_ptr<DatabaseDataLake> tryGetDataLakeDatabase(const StorageID & table_id, const ContextPtr & context)
    {
        const String db_name = table_id.hasDatabase() ? table_id.database_name : context->getCurrentDatabase();
        /// Having no associated `DataLakeDatabase` is a valid state (e.g. an `Iceberg` table in a
        /// regular `Atomic`/`Ordinary` database, or a database not currently registered during
        /// async load), so return nullptr rather than throwing. Callers treat a null catalog as
        /// "no catalog integration", the same as the base-class default.
        return std::dynamic_pointer_cast<DatabaseDataLake>(DatabaseCatalog::instance().tryGetDatabase(db_name));
    }
#endif

    void assertLocalPathCorrect(ObjectStoragePtr object_storage, ContextPtr local_context)
    {
        if (object_storage->getType() == ObjectStorageType::Local)
        {
            /// Like the `file` table function, `clickhouse-local` reads any path: its local object storage is rooted at `/`.
            if (local_context->getApplicationType() == Context::ApplicationType::LOCAL)
                return;

            auto user_files_path = local_context->getUserFilesPath();
            /// A relative path is resolved the same way the local object storage resolves the keys of data files:
            /// relative to `user_files_path` in the server and to the current directory in `clickhouse-local`.
            String table_path = this->getPathForRead().path;
            if (pathFromString(table_path).is_relative())
                table_path = pathToString(resolvePathRelativelyToBase(table_path, object_storage->getCommonKeyPrefix()));
            if (!fileOrSymlinkPathStartsWith(table_path, user_files_path) || !pathStartsWith(table_path, user_files_path))
                throw Exception(
                    ErrorCodes::PATH_ACCESS_DENIED, "File path {} is not inside {}", table_path, user_files_path);
        }
    }

    std::shared_ptr<IDataLakeMetadata> tryGetMetadata() const
    {
        std::lock_guard lock(metadata_mutex);
        return current_metadata;
    }

    std::shared_ptr<IDataLakeMetadata> getMetadata() const
    {
        BaseStorageConfiguration::assertInitialized();
        auto metadata = tryGetMetadata();
        if (!metadata)
            throw Exception(ErrorCodes::LOGICAL_ERROR, "Metadata is not initialized");
        return metadata;
    }

    ReadFromFormatInfo prepareReadingFromFormat(
        ObjectStoragePtr object_storage,
        const Strings & requested_columns,
        const StorageSnapshotPtr & storage_snapshot,
        bool supports_subset_of_columns,
        bool supports_tuple_elements,
        ContextPtr local_context,
        const PrepareReadingFromFormatHiveParams &) override
    {
        assertLocalPathCorrect(object_storage, local_context);
        auto metadata = tryGetMetadata();
        if (!metadata)
        {
            auto fresh = DataLakeMetadata::create(object_storage, weak_from_this(), local_context);
            std::shared_ptr<IDataLakeMetadata> displaced;
            {
                std::lock_guard lock(metadata_mutex);
                if (!current_metadata)
                    current_metadata = std::move(fresh);
                else
                    displaced = std::move(fresh);
                metadata = current_metadata;
            }
        }
        return metadata->prepareReadingFromFormat(
            requested_columns, storage_snapshot, local_context, supports_subset_of_columns, supports_tuple_elements);
    }
};


#if USE_AVRO
#    if USE_AWS_S3
using StorageS3IcebergConfiguration = DataLakeConfiguration<StorageS3Configuration, IcebergMetadata>;
using StorageS3PaimonConfiguration = DataLakeConfiguration<StorageS3Configuration, PaimonMetadata>;
#endif

#if USE_AWS_S3 && USE_GOOGLE_CLOUD
/// Iceberg on a native GCS backend. Reaching it requires a `gcs` disk, which can only be created with the
/// experimental `use_native_gcs` setting, so the feature gate is the disk's. An Iceberg table on GCS remains
/// reachable through `icebergS3` and the S3-compatibility API without the native backend.
using StorageGCSIcebergConfiguration = DataLakeConfiguration<StorageGCSConfiguration, IcebergMetadata>;
#endif

#    if USE_AZURE_BLOB_STORAGE
using StorageAzureIcebergConfiguration = DataLakeConfiguration<StorageAzureConfiguration, IcebergMetadata>;
using StorageAzurePaimonConfiguration = DataLakeConfiguration<StorageAzureConfiguration, PaimonMetadata>;
#endif

#    if USE_HDFS
using StorageHDFSIcebergConfiguration = DataLakeConfiguration<StorageHDFSConfiguration, IcebergMetadata>;
using StorageHDFSPaimonConfiguration = DataLakeConfiguration<StorageHDFSConfiguration, PaimonMetadata>;
#endif

using StorageLocalIcebergConfiguration = DataLakeConfiguration<StorageLocalConfiguration, IcebergMetadata>;
using StorageLocalPaimonConfiguration = DataLakeConfiguration<StorageLocalConfiguration, PaimonMetadata, /* is_cluster_supported */ false>;

/// Class detects storage type by `storage_type` parameter if exists
/// and uses appropriate implementation - S3, Azure, HDFS or Local
class StorageIcebergConfiguration : public StorageObjectStorageConfiguration, public std::enable_shared_from_this<StorageObjectStorageConfiguration>
{
    friend class StorageObjectStorageConfiguration;

public:
    StorageIcebergConfiguration() {}

    explicit StorageIcebergConfiguration(DataLakeStorageSettingsPtr settings_) : settings(settings_) {}

    void initialize(
        ASTs & engine_args,
        ContextPtr local_context,
        bool with_table_structure,
        const StorageID * table_id = nullptr) override
    {
        createDynamicConfiguration(engine_args, local_context);

        /// The state is read through the implementation, so it is handed to it before the initialization.
        auto & impl_ref = getImpl();
        impl_ref.is_replayed_definition = is_replayed_definition;
        impl_ref.arguments_from_stored_definition = arguments_from_stored_definition;
        impl_ref.is_loading_from_existing_metadata = is_loading_from_existing_metadata;
        impl_ref.is_create_query = is_create_query;
        impl_ref.force_anonymous_load_fallback = force_anonymous_load_fallback;

        impl_ref.initialize(engine_args, local_context, with_table_structure, table_id);

        named_collection_name = impl_ref.named_collection_name;
    }

    ObjectStorageType getType() const override { return getImpl().getType(); }

    std::string getTypeName() const override { return getImpl().getTypeName(); }
    std::string getEngineName() const override { return getImpl().getEngineName(); }
    std::string getNamespaceType() const override { return getImpl().getNamespaceType(); }

    SecretArgumentsSpec getSecretArgumentsSpec() const override { return getImpl().getSecretArgumentsSpec(); }

    Path getRawPath() const override { return getImpl().getRawPath(); }
    void setRawPath(const Path & path) override { getImpl().setRawPath(path); }
    String getRawURI() const override { return getImpl().getRawURI(); }
    String getURIForAccessCheck(const String & write_path) const override { return getImpl().getURIForAccessCheck(write_path); }
    const Path & getPathForRead() const override { return getImpl().getPathForRead(); }
    Path getPathForWrite(const std::string & partition_id) const override { return getImpl().getPathForWrite(partition_id); }
    Path getPathForWrite(const std::string & partition_id, const std::string & filename_override) const override
        { return getImpl().getPathForWrite(partition_id, filename_override); }

    void setPathForRead(const Path & path) override { getImpl().setPathForRead(path); }

    Paths getPaths() const override { return getImpl().getPaths(); }
    void setPaths(const Paths & paths) override { getImpl().setPaths(paths); }
    void addPath(const Path & path) override { getImpl().addPath(path); }

    String getDataSourceDescription() const override { return getImpl().getDataSourceDescription(); }
    String getNamespace() const override { return getImpl().getNamespace(); }
    String getDataSourceDescriptionForNamespace(const String & name) const override { return getImpl().getDataSourceDescriptionForNamespace(name); }

    StorageObjectStorageQuerySettings getQuerySettings(const ContextPtr & context) const override
        { return getImpl().getQuerySettings(context); }

    void addStructureAndFormatToArgsIfNeeded(
        ASTs & args, const String & structure_, const String & format_, ContextPtr context, bool with_structure) override
        { getImpl().addStructureAndFormatToArgsIfNeeded(args, structure_, format_, context, with_structure); }

    bool isNamespaceWithGlobs() const override { return getImpl().isNamespaceWithGlobs(); }

    bool isArchive() const override { return getImpl().isArchive(); }
    bool isPathInArchiveWithGlobs() const override { return getImpl().isPathInArchiveWithGlobs(); }
    std::string getPathInArchive() const override { return getImpl().getPathInArchive(); }

    void check(ContextPtr context) override { getImpl().check(context); }
    void validateNamespace(const String & name) const override { getImpl().validateNamespace(name); }

    ObjectStoragePtr createObjectStorage(ContextPtr context, bool is_readonly, CredentialsConfigurationCallback refresh_credentials_callback) override
        { return getImpl().createObjectStorage(context, is_readonly, refresh_credentials_callback); }
    bool isStaticConfiguration() const override { return getImpl().isStaticConfiguration(); }

    bool isDataLakeConfiguration() const override { return getImpl().isDataLakeConfiguration(); }
    bool isIcebergConfiguration() const override { return getImpl().isIcebergConfiguration(); }
    bool isDeltaLakeConfiguration() const override { return getImpl().isDeltaLakeConfiguration(); }

    bool supportsFullyQualifiedPaths() const override { return getImpl().supportsFullyQualifiedPaths(); }

    void setSourceAccessCheck(SourceAccessCheck check) override { getImpl().setSourceAccessCheck(std::move(check)); }
    const SourceAccessCheck & getSourceAccessCheck() const override { return getImpl().getSourceAccessCheck(); }
    bool isSourceAccessFiltered() const override { return getImpl().isSourceAccessFiltered(); }

    bool supportsTotalRows(ContextPtr context, ObjectStorageType storage_type) const override { return getImpl().supportsTotalRows(context, storage_type); }
    std::optional<size_t> totalRows(ContextPtr context, const std::optional<DataLakeTableStateSnapshot> & state) override
        { return getImpl().totalRows(context, state); }
    std::optional<MinMaxCountStatistics> getMinMaxCountStatistics(
        const MinMaxCountColumns & columns, ContextPtr context, const std::optional<DataLakeTableStateSnapshot> & state) override
        { return getImpl().getMinMaxCountStatistics(columns, context, state); }
    bool supportsTotalBytes(ContextPtr context, ObjectStorageType storage_type) const override { return getImpl().supportsTotalBytes(context, storage_type); }
    std::optional<size_t> totalBytes(ContextPtr context) override { return getImpl().totalBytes(context); }
    bool isDataSortedBySortingKey(StorageMetadataPtr storage_metadata, ContextPtr context) const override
        { return getImpl().isDataSortedBySortingKey(storage_metadata, context); }

    std::shared_ptr<IDataLakeMetadata> getExternalMetadata() override { return getImpl().getExternalMetadata(); }

    std::shared_ptr<NamesAndTypesList> getInitialSchemaByPath(ContextPtr context, ObjectInfoPtr object_info) const override
        { return getImpl().getInitialSchemaByPath(context, object_info); }

    std::shared_ptr<const ActionsDAG> getSchemaTransformer(ContextPtr context, ObjectInfoPtr object_info) const override
        { return getImpl().getSchemaTransformer(context, object_info); }

    void modifyFormatSettings(FormatSettings & settings_, const Context & context) const override
        { getImpl().modifyFormatSettings(settings_, context); }

    void addDeleteTransformers(
        ObjectInfoPtr object_info,
        QueryPipelineBuilder & builder,
        const std::optional<FormatSettings> & format_settings,
        FormatParserSharedResourcesPtr parser_shared_resources,
        ContextPtr local_context) const override
        { getImpl().addDeleteTransformers(object_info, builder, format_settings, parser_shared_resources, local_context); }

    ReadFromFormatInfo prepareReadingFromFormat(
        ObjectStoragePtr object_storage,
        const Strings & requested_columns,
        const StorageSnapshotPtr & storage_snapshot,
        bool supports_subset_of_columns,
        bool supports_tuple_elements,
        ContextPtr local_context,
        const PrepareReadingFromFormatHiveParams & hive_parameters) override
    {
        return getImpl().prepareReadingFromFormat(
            object_storage,
            requested_columns,
            storage_snapshot,
            supports_subset_of_columns,
            supports_tuple_elements,
            local_context,
            hive_parameters);
    }

    void setSchemaHash(const String & hash) override { getImpl().setSchemaHash(hash); }

    void initPartitionStrategy(ASTPtr partition_by, const ColumnsDescription & columns, ContextPtr context) override
        { getImpl().initPartitionStrategy(partition_by, columns, context); }

    std::optional<DataLakeTableStateSnapshot> getTableStateSnapshot(ContextPtr local_context) const override { return getImpl().getTableStateSnapshot(local_context); }
    std::unique_ptr<StorageInMemoryMetadata> buildStorageMetadataFromState(const DataLakeTableStateSnapshot & state, ContextPtr local_context) const override
        { return getImpl().buildStorageMetadataFromState(state, local_context); }
    bool shouldReloadSchemaForConsistency(ContextPtr local_context) const override { return getImpl().shouldReloadSchemaForConsistency(local_context); }
    std::optional<ColumnsDescription> tryGetTableStructureFromMetadata(ContextPtr local_context) const override
        { return getImpl().tryGetTableStructureFromMetadata(local_context); }

    bool supportsFileIterator() const override { return getImpl().supportsFileIterator(); }
    bool supportsParallelInsert() const override { return getImpl().supportsParallelInsert(); }
    bool supportsWrites() const override { return getImpl().supportsWrites(); }

    bool supportsPartialPathPrefix() const override { return getImpl().supportsPartialPathPrefix(); }

    ObjectIterator iterate(
        const ActionsDAG * filter_dag,
        IDataLakeMetadata::FileProgressCallback callback,
        size_t list_batch_size,
        StorageMetadataPtr storage_metadata,
        ContextPtr context) override
    {
        return getImpl().iterate(filter_dag, callback, list_batch_size, storage_metadata, context);
    }

    void update(
        ObjectStoragePtr object_storage_ptr,
        ContextPtr context) override
    {
        getImpl().update(object_storage_ptr, context);
    }
    void lazyInitializeIfNeeded(ObjectStoragePtr object_storage, ContextPtr local_context) override
        { return getImpl().lazyInitializeIfNeeded(object_storage, local_context); }

    void create(
        ObjectStoragePtr object_storage,
        ContextPtr local_context,
        const std::optional<ColumnsDescription> & columns,
        ASTPtr partition_by,
        ASTPtr order_by,
        bool if_not_exists,
        std::shared_ptr<DataLake::ICatalog> catalog,
        const StorageID & table_id_) override
    {
        getImpl().create(object_storage, local_context, columns, partition_by, order_by, if_not_exists, catalog, table_id_);
    }

    SinkToStoragePtr write(
        SharedHeader sample_block,
        StorageMetadataPtr metadata_snapshot,
        const StorageID & table_id,
        ObjectStoragePtr object_storage,
        const std::optional<FormatSettings> & format_settings,
        ContextPtr context,
        std::shared_ptr<DataLake::ICatalog> catalog) override
    {
        return getImpl().write(sample_block, metadata_snapshot, table_id, object_storage, format_settings, context, catalog);
    }

    StorageWriteSessionPtr beginWrite(
        SharedHeader sample_block,
        StorageMetadataPtr metadata_snapshot,
        const StorageID & table_id,
        ObjectStoragePtr object_storage,
        const std::optional<FormatSettings> & format_settings,
        ContextPtr context,
        std::shared_ptr<DataLake::ICatalog> catalog) override
    {
        return getImpl().beginWrite(sample_block, metadata_snapshot, table_id, object_storage, format_settings, context, catalog);
    }

    bool supportsDelete() const override { return getImpl().supportsDelete(); }
    bool supportsTruncate() const override { return getImpl().supportsTruncate(); }
    void mutate(const MutationCommands & commands,
        ContextPtr context,
        StoragePtr storage_ptr,
        const StorageID & storage_id,
        StorageMetadataPtr metadata_snapshot,
        std::shared_ptr<DataLake::ICatalog> catalog,
        const std::optional<FormatSettings> & format_settings) override
    {
        getImpl().mutate(commands, context, storage_ptr, storage_id, metadata_snapshot, catalog, format_settings);
    }
    void checkMutationIsPossible(ObjectStoragePtr object_storage, ContextPtr context, const MutationCommands & commands) override
        { getImpl().checkMutationIsPossible(object_storage, context, commands); }

    void checkAlterIsPossible(ObjectStoragePtr object_storage, ContextPtr context, const AlterCommands & commands) override
        { getImpl().checkAlterIsPossible(object_storage, context, commands); }

    void alter(
        ObjectStoragePtr object_storage,
        const AlterCommands & params,
        ContextPtr context,
        const StorageID & storage_id,
        std::shared_ptr<DataLake::ICatalog> catalog) override
    {
        getImpl().alter(object_storage, params, context, storage_id, catalog);
    }

    DataLakeStorageSettingsPtr getDataLakeSettings() const override { return getImpl().getDataLakeSettings(); }
    void setDataLakeSettings(ContextPtr context, DataLakeStorageSettingsPtr new_settings) override
        { getImpl().setDataLakeSettings(context, std::move(new_settings)); }

    ASTPtr createArgsWithAccessData() const override
    {
        return getImpl().createArgsWithAccessData();
    }

    void fromNamedCollection(const NamedCollection & collection, ContextPtr context) override
        { getImpl().fromNamedCollection(collection, context); }
    void fromAST(ASTs & args, ContextPtr context, bool with_structure) override
        { getImpl().fromAST(args, context, with_structure); }
    void fromDisk(const String & disk_name, ASTs & args, ContextPtr context, bool with_structure) override
        { getImpl().fromDisk(disk_name, args, context, with_structure); }

    /// Find storage_type argument and remove it from args if exists.
    /// Return storage type.
    ObjectStorageType extractDynamicStorageType(ASTs & args, ContextPtr context, ASTPtr * type_arg, bool cluster_name_first) const override
    {
        static const auto * const storage_type_name = "storage_type";

        {
            auto args_copy = args;
            if (cluster_name_first)
            {
                // Remove cluster name from args to avoid confusing cluster name and named collection name
                args_copy.erase(args_copy.begin());
            }

            /// Only the type is looked up here; the overrides are checked with the spec of the engine in `initialize`.
            if (auto named_collection = tryGetNamedCollectionWithOverrides(args_copy, context, SecretArgumentsSpec{}))
            {
                if (named_collection->has(storage_type_name))
                {
                    return objectStorageTypeFromString(named_collection->get<String>(storage_type_name));
                }
            }
        }

        auto type_it = args.end();

        /// S3 by default for backward compatibility
        /// Iceberg without storage_type == IcebergS3
        ObjectStorageType type = ObjectStorageType::S3;

        for (auto arg_it = args.begin(); arg_it != args.end(); ++arg_it)
        {
            const auto * type_ast_function = (*arg_it)->as<ASTFunction>();

            if (type_ast_function && type_ast_function->name == "equals"
                && type_ast_function->arguments && type_ast_function->arguments->children.size() == 2)
            {
                auto * name = type_ast_function->arguments->children[0]->as<ASTIdentifier>();

                if (name && name->name() == storage_type_name)
                {
                    if (type_it != args.end())
                    {
                        throw Exception(
                            ErrorCodes::BAD_ARGUMENTS,
                            "DataLake can have only one key-value argument: storage_type='type'.");
                    }

                    auto * value = type_ast_function->arguments->children[1]->as<ASTLiteral>();

                    if (!value)
                    {
                        throw Exception(
                            ErrorCodes::BAD_ARGUMENTS,
                            "DataLake parameter 'storage_type' has wrong type, string literal expected.");
                    }

                    if (value->value.getType() != Field::Types::String)
                    {
                        throw Exception(
                            ErrorCodes::BAD_ARGUMENTS,
                            "DataLake parameter 'storage_type' has wrong value type, string expected.");
                    }

                    type = objectStorageTypeFromString(value->value.safeGet<String>());

                    type_it = arg_it;
                }
            }
        }

        if (type_it != args.end())
        {
            if (type_arg)
                *type_arg = *type_it;
            args.erase(type_it);
        }

        return type;
    }

    const String & getFormat() const override { return getImpl().getFormat(); }
    const String & getCompressionMethod() const override { return getImpl().getCompressionMethod(); }
    const String & getStructure() const override { return getImpl().getStructure(); }

    PartitionStrategyFactory::StrategyType getPartitionStrategyType() const override { return getImpl().getPartitionStrategyType(); }
    bool getPartitionColumnsInDataFile() const override { return getImpl().getPartitionColumnsInDataFile(); }
    std::shared_ptr<IPartitionStrategy> getPartitionStrategy() const override { return getImpl().getPartitionStrategy(); }

    void setFormat(const String & format_) override { getImpl().setFormat(format_); }
    void setCompressionMethod(const String & compression_method_) override { getImpl().setCompressionMethod(compression_method_); }
    void setStructure(const String & structure_) override { getImpl().setStructure(structure_); }

    void setPartitionStrategyType(PartitionStrategyFactory::StrategyType partition_strategy_type_) override
        { getImpl().setPartitionStrategyType(partition_strategy_type_); }
    void setPartitionColumnsInDataFile(bool partition_columns_in_data_file_) override
        { getImpl().setPartitionColumnsInDataFile(partition_columns_in_data_file_); }
    void setPartitionStrategy(const std::shared_ptr<IPartitionStrategy> & partition_strategy_) override
        { getImpl().setPartitionStrategy(partition_strategy_); }

    void assertInitialized() const override { getImpl().assertInitialized(); }

    ColumnMapperPtr getColumnMapperForObject(ObjectInfoPtr obj) const override { return getImpl().getColumnMapperForObject(obj); }

    ColumnMapperPtr getColumnMapperForCurrentSchema(StorageMetadataPtr storage_metadata_snapshot, ContextPtr context) const override
        { return getImpl().getColumnMapperForCurrentSchema(storage_metadata_snapshot, context); }

    std::shared_ptr<DataLake::ICatalog> getCatalog(ContextPtr context, const StorageID & table_id) const override
        { return getImpl().getCatalog(context, table_id); }

    ColumnMapperPtr getCurrentSchemaColumnMapperForFilters(StorageMetadataPtr storage_metadata_snapshot, ContextPtr context) const override
        { return getImpl().getCurrentSchemaColumnMapperForFilters(storage_metadata_snapshot, context); }

    ASTs completeEngineArgsFromCatalog(const StorageID & table_id, ContextPtr context) override
        { return getImpl().completeEngineArgsFromCatalog(table_id, context); }

    std::string getMetadataLocationURI() const override { return getImpl().getMetadataLocationURI(); }

    bool optimize(
        ObjectStoragePtr object_storage,
        const StorageMetadataPtr & metadata_snapshot,
        ContextPtr context,
        const std::optional<FormatSettings> & format_settings,
        std::shared_ptr<DataLake::ICatalog> catalog) override
        { return getImpl().optimize(object_storage, metadata_snapshot, context, format_settings, catalog); }

    void checkAlterPartitionIsPossible(ObjectStoragePtr object_storage, ContextPtr context, const PartitionCommands & commands) override
        { getImpl().checkAlterPartitionIsPossible(object_storage, context, commands); }

    Pipe alterPartition(
        ObjectStoragePtr object_storage,
        const PartitionCommands & commands,
        ContextPtr context,
        std::shared_ptr<DataLake::ICatalog> catalog,
        StorageID storage_id) override
        { return getImpl().alterPartition(object_storage, commands, std::move(context), catalog, std::move(storage_id)); }

    void setExplicitMetadataFilePath(const String & path) override { getImpl().setExplicitMetadataFilePath(path); }
    std::map<String, String> getExplicitRequestSettings() const override { return getImpl().getExplicitRequestSettings(); }
    bool supportsCreateFromExistingTableInCatalog() const override { return getImpl().supportsCreateFromExistingTableInCatalog(); }

    bool supportsPrewhere() const override { return getImpl().supportsPrewhere(); }
    bool supportsLazyMaterialization(StorageMetadataPtr storage_metadata_snapshot, ContextPtr context) const override
        { return getImpl().supportsLazyMaterialization(storage_metadata_snapshot, context); }
    std::optional<DataLakeReadEstimate>
    estimateRead(StorageMetadataPtr storage_metadata_snapshot, const ActionsDAG * filter, const Names & column_names, ContextPtr context) const override
        { return getImpl().estimateRead(storage_metadata_snapshot, filter, column_names, context); }
    bool dataFilesAreImmutable() const override { return getImpl().dataFilesAreImmutable(); }

    void drop(ContextPtr context) override { getImpl().drop(context); }

    bool isBackgroundExecutable() const override { return getImpl().isBackgroundExecutable(); }
    bool scheduleDataProcessingJob(BackgroundJobsAssignee & assignee, StorageObjectStorage & storage_object_storage) override
        { return getImpl().scheduleDataProcessingJob(assignee, storage_object_storage); }
    void finishAllBackgroundJobs() override { getImpl().finishAllBackgroundJobs(); }
    Int32 getBiasBackoffSeconds() const override { return getImpl().getBiasBackoffSeconds(); }

    bool isClusterSupported() const override { return getImpl().isClusterSupported(); }

protected:
    /// The list of paths is kept by the implementation, see `getPaths`.
    const Paths & getPathsImpl() const override TSA_REQUIRES_SHARED(paths_mutex)
    {
        throw Exception(ErrorCodes::LOGICAL_ERROR, "The paths of a dynamic DataLake storage are kept by its implementation");
    }
    void setPathsImpl(const Paths &) override TSA_REQUIRES(paths_mutex)
    {
        throw Exception(ErrorCodes::LOGICAL_ERROR, "The paths of a dynamic DataLake storage are kept by its implementation");
    }

    void createDynamicConfiguration(ASTs & args, ContextPtr context)
    {
        ObjectStorageType type = extractDynamicStorageType(args, context, nullptr, false);
        createDynamicStorage(type);
    }

private:
    inline StorageObjectStorageConfiguration & getImpl() const
    {
        if (!impl)
            throw Exception(ErrorCodes::LOGICAL_ERROR, "Dynamic DataLake storage not initialized");

        return *impl;
    }

    void createDynamicStorage(ObjectStorageType type)
    {
        if (impl)
        {
            if (impl->getType() == type)
                return;

            throw Exception(ErrorCodes::LOGICAL_ERROR, "Can't change datalake engine storage");
        }

        switch (type)
        {
#    if USE_AWS_S3
            case ObjectStorageType::S3:
                impl = std::make_unique<StorageS3IcebergConfiguration>(settings);
                break;
#    endif
#    if USE_AZURE_BLOB_STORAGE
            case ObjectStorageType::Azure:
                impl = std::make_unique<StorageAzureIcebergConfiguration>(settings);
                break;
#    endif
#    if USE_HDFS
            case ObjectStorageType::HDFS:
                impl = std::make_unique<StorageHDFSIcebergConfiguration>(settings);
                break;
#    endif
            case ObjectStorageType::Local:
                impl = std::make_unique<StorageLocalIcebergConfiguration>(settings);
                break;
            default:
                throw Exception(ErrorCodes::LOGICAL_ERROR, "Unsuported DataLake storage {}", type);
        }
    }

    StorageObjectStorageConfigurationPtr impl;
    DataLakeStorageSettingsPtr settings;
};
#endif

#if USE_PARQUET && USE_DELTA_KERNEL_RS
#if USE_AWS_S3
using StorageS3DeltaLakeConfiguration = DataLakeConfiguration<StorageS3Configuration, DeltaLakeMetadataDeltaKernel>;
#endif

#if USE_AZURE_BLOB_STORAGE
using StorageAzureDeltaLakeConfiguration = DataLakeConfiguration<StorageAzureConfiguration, DeltaLakeMetadataDeltaKernel>;
#endif

using StorageLocalDeltaLakeConfiguration = DataLakeConfiguration<StorageLocalConfiguration, DeltaLakeMetadataDeltaKernel, /* is_cluster_supported */ false>;

#endif

#if USE_AWS_S3
using StorageS3HudiConfiguration = DataLakeConfiguration<StorageS3Configuration, HudiMetadata>;
#endif
}
