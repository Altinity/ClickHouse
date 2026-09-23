#include <optional>
#include <Storages/ObjectStorage/StorageObjectStorageCluster.h>

#include <Common/Exception.h>
#include <Common/StringUtils.h>
#include <Common/parseGlobs.h>
#include <Disks/DiskType.h>
#include <Parsers/ASTExpressionList.h>
#include <Parsers/ASTLiteral.h>
#include <Parsers/ASTSetQuery.h>
#include <Databases/DatabasesCommon.h>
#include <Databases/DataLake/Common.h>
#include <Databases/DataLake/ICatalog.h>
#include <Interpreters/Context.h>
#include <Interpreters/DatabaseCatalog.h>
#include <Interpreters/parseColumnsListForTableFunction.h>
#include <Storages/AlterCommands.h>
#include <Storages/ObjectStorage/DataLakes/IDataLakeMetadata.h>
#include <TableFunctions/TableFunctionFactory.h>

#include <Core/Settings.h>
#include <Formats/FormatFactory.h>
#include <Parsers/ASTSelectQuery.h>
#include <Parsers/ASTTablesInSelectQuery.h>
#include <Parsers/ASTIdentifier.h>
#include <Parsers/ASTLiteral.h>
#include <Parsers/ASTFunction.h>
#include <Processors/Sources/RemoteSource.h>
#include <QueryPipeline/RemoteQueryExecutor.h>
#include <Storages/IPartitionStrategy.h>
#include <TableFunctions/TableFunctionFactory.h>
#include <Interpreters/ClusterProxy/SelectStreamFactory.h>

#include <Storages/VirtualColumnUtils.h>
#include <Storages/HivePartitioningUtils.h>
#include <Storages/ObjectStorage/Utils.h>
#include <Storages/ObjectStorage/StorageObjectStorageSource.h>
#include <Storages/extractTableFunctionFromSelectQuery.h>
#include <Storages/ObjectStorage/StorageObjectStorageStableTaskDistributor.h>

#include <Common/CurrentThread.h>
#include <Common/FailPoint.h>
#include <base/sleep.h>
namespace DB
{
namespace Setting
{
    extern const SettingsBool use_hive_partitioning;
    extern const SettingsBool cluster_function_process_archive_on_multiple_nodes;
    extern const SettingsMilliseconds cluster_function_wait_for_replica_ms;
    extern const SettingsObjectStorageGranularityLevel cluster_table_function_split_granularity;
    extern const SettingsBool parallel_replicas_for_cluster_engines;
    extern const SettingsString object_storage_cluster;
    extern const SettingsBool object_storage_remote_initiator;
    extern const SettingsString object_storage_remote_initiator_cluster;
    extern const SettingsInt64 delta_lake_snapshot_start_version;
    extern const SettingsInt64 delta_lake_snapshot_end_version;
    extern const SettingsUInt64 lock_object_storage_task_distribution_ms;
    extern const SettingsBool allow_experimental_iceberg_read_optimization;
}

namespace ErrorCodes
{
    extern const int ACCESS_DENIED;
    extern const int LOGICAL_ERROR;
    extern const int BAD_ARGUMENTS;
    extern const int INVALID_SETTING_VALUE;
    extern const int NOT_IMPLEMENTED;
}

namespace FailPoints
{
    extern const char storage_cluster_read_sleep[];
}

String StorageObjectStorageCluster::getPathSample(ContextPtr context)
{
    const auto path = configuration->getRawPath();

    /// An archive entry is exposed as `<archive path>::<path in archive>` (see `ObjectInfoInArchive::getPath`),
    /// so the sample path can be synthesized the same way as for a plain object as long as the member name is
    /// known. A glob in the member name requires opening the archive to enumerate its entries, but the sample
    /// path is needed only to infer hive partitioning, and `parseHivePartitioningKeysAndValues` looks only at
    /// the directory part of the path - which is fully contained in the outer archive path. So a globbed member
    /// name is simply omitted from the sample instead of disabling the fast path.
    const bool is_archive = configuration->isArchive();
    const bool member_name_is_known = !is_archive || !configuration->isPathInArchiveWithGlobs();
    const String archive_suffix = member_name_is_known && is_archive ? "::" + configuration->getPathInArchive() : "";

    /// For non-glob paths, return directly without any object storage API calls.
    /// Besides saving a request, this keeps hive partition inference working for an explicitly
    /// specified key that does not exist (or is filtered out before reading): the path string
    /// itself carries the partition columns, so it must not depend on the object being present.
    if (!path.hasGlobs())
        return path.path + archive_suffix;

    /// For pure brace expansions, one of the expanded path strings is sufficient to infer
    /// hive partition columns. Avoid probing object metadata, because all explicit keys may
    /// be absent or later filtered out.
    if (containsOnlyEnumGlobs(path.path))
    {
        /// Mirror the split in `StorageObjectStorageSource::createFileIterator`: a pattern with
        /// exactly one brace group is materialized there by `expandSelectionGlob`, so the sample
        /// path has to obey the same limits. Otherwise analysis would infer hive partitioning -
        /// and, for a table definition, persist it - from a path that the reader always refuses to
        /// enumerate. Every other shape is matched by the reader as a regexp, where the product is
        /// never built, so taking each group's first alternative is enough.
        if (configuration->getType() != ObjectStorageType::Web && hasExactlyOneBracketsExpansion(path.path))
        {
            auto expanded = expandSelectionGlob(path.path);
            if (!expanded.empty())
                return expanded.front() + archive_suffix;
        }
        /// A regexp is more permissive than a selector glob: a doubled brace like `{{a,b}}` is a
        /// literal brace around an enum for it, and a comma outside a group is literal text. It is
        /// also stricter: an empty alternative is literal text for it, and RE2 refuses an alternation
        /// too large to compile. Such a path is listed instead, the same way the reader lists it, so
        /// the sample path is never one the reader would not read.
        else if (auto first = tryExpandSelectionGlobFirstMatchedByRegexp(path.path))
            return *first + archive_suffix;
    }

    auto query_settings = configuration->getQuerySettings(context);
    /// We don't want to throw an exception if there are no files with specified path.
    query_settings.throw_on_zero_files_match = false;
<<<<<<< HEAD
    /// For an explicitly specified key, `throw_on_zero_files_match` is not enough: `KeysIterator` probes
    /// the object metadata, and that probe throws for a key that does not exist. Sampling a path is only
    /// needed to infer hive partitioning, so a missing key must leave the sample empty instead of failing
    /// the query during analysis. A key that is really needed for reading is probed again by the reader,
    /// which does report the error.
    query_settings.ignore_non_existent_file = true;
    /// Force serial listing: see StorageObjectStorage::getPathSample. The sample path must be
    /// deterministic (independent of `s3_list_object_parallelism`) so hive-partitioning detection
    /// is stable.
    query_settings.list_object_parallelism = 1;
=======

    if (!configuration->isArchive())
    {
        const auto & path = configuration->getPathForRead();
        if (!path.hasGlobs())
            return path.path;
    }

>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
    auto file_iterator = StorageObjectStorageSource::createFileIterator(
        configuration,
        query_settings,
        object_storage,
        nullptr, // storage_metadata
        false, // distributed_processing
        context,
        {}, // predicate
        {},
        {}, // virtual_columns
        {}, // hive_columns
        nullptr, // read_keys
        {}, // file_progress_callback
        false, // ignore_archive_globs
        true // skip_object_metadata
    );

    if (auto file = file_iterator->next(0))
        return file->getPath();

    return "";
}

StorageObjectStorageCluster::StorageObjectStorageCluster(
    const String & cluster_name_,
    StorageObjectStorageConfigurationPtr configuration_,
    ObjectStoragePtr object_storage_,
    const StorageID & table_id_,
    const ColumnsDescription & columns_in_table_or_function_definition,
    const ConstraintsDescription & constraints_,
    const ASTPtr & partition_by,
    const ASTPtr & order_by,
    ContextPtr context_,
    const String & comment_,
    std::optional<FormatSettings> format_settings_,
    LoadingStrictnessLevel mode_,
    std::shared_ptr<DataLake::ICatalog> catalog,
    bool if_not_exists,
    bool is_datalake_query,
    bool is_table_function,
    bool lazy_init)
    : IStorageCluster(
        cluster_name_, table_id_, getLogger(fmt::format("{}({})", configuration_->getEngineName(), table_id_.table_name)))
    , configuration{configuration_}
    , object_storage(object_storage_)
    , cluster_name_in_settings(false)
{
    configuration->initPartitionStrategy(partition_by, columns_in_table_or_function_definition, context_);
    configuration->check(context_);

    const bool need_resolve_columns_or_format = columns_in_table_or_function_definition.empty() || (configuration->getFormat() == "auto");
    const bool do_lazy_init = lazy_init && !need_resolve_columns_or_format && catalog;

    auto log = getLogger("StorageObjectStorageCluster");

    bool is_delta_lake_cdf = context_->getSettingsRef()[Setting::delta_lake_snapshot_start_version] != -1
            || context_->getSettingsRef()[Setting::delta_lake_snapshot_end_version] != -1;

    if (!is_table_function && is_delta_lake_cdf)
    {
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Delta lake CDF is allowed only for deltaLake table function");
    }

    if (!is_table_function && !columns_in_table_or_function_definition.empty() && !is_datalake_query && mode_ == LoadingStrictnessLevel::CREATE)
    {
        LOG_DEBUG(log, "Creating new storage with specified columns");
        configuration->create(
            object_storage, context_, columns_in_table_or_function_definition, partition_by, order_by, if_not_exists, catalog, table_id_);
    }

    bool updated_configuration = false;
    try
    {
        if (!do_lazy_init)
        {
            if (is_table_function)
                configuration->lazyInitializeIfNeeded(object_storage, context_);
            else
                configuration->update(object_storage, context_);
            updated_configuration = true;
        }
    }
    catch (...)
    {
        // If we don't have format or schema yet, we can't ignore failed configuration update,
        // because relevant configuration is crucial for format and schema inference
        if (mode_ <= LoadingStrictnessLevel::CREATE || need_resolve_columns_or_format)
        {
            throw;
        }
        tryLogCurrentException(log);
    }

    ColumnsDescription columns{columns_in_table_or_function_definition};

    if (configuration->getRawPath().hasSchemaHashWildcard())
    {
        if (configuration->isDataLakeConfiguration())
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "The _schema_hash placeholder is not supported for DataLake engines");

        if (configuration->getPartitionStrategyType() == PartitionStrategyFactory::StrategyType::HIVE)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "The _schema_hash placeholder is not supported with hive partition strategy");

        if (columns.empty())
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Cannot use _schema_hash placeholder without explicitly specifying columns");

        configuration->setSchemaHash(StorageObjectStorageConfiguration::computeSchemaHash(columns));
    }

    std::string sample_path;
    if (need_resolve_columns_or_format)
        resolveSchemaAndFormat(columns, object_storage, configuration, {}, sample_path, context_);
    else
        validateSupportedColumns(columns, *configuration);

    const bool need_resolve_sample_path = context_->getSettingsRef()[Setting::use_hive_partitioning]
        && !configuration->getPartitionStrategy()
        && !configuration->isDataLakeConfiguration();

    /// Resolving the sample path requires listing the object storage. Defer it to the first use of
    /// the table, so that CREATE, ATTACH and server startup do not depend on the endpoint.
    /// `pure_storage` carries the same deferral and performs the resolution, which updates the
    /// metadata this storage serves through `getInMemoryMetadataPtr`.
    hive_partitioning_sample_path_deferred = !is_table_function && need_resolve_sample_path && !need_resolve_columns_or_format;

    if (updated_configuration && sample_path.empty() && need_resolve_sample_path && !hive_partitioning_sample_path_deferred)
    {
        try
        {
            sample_path = getPathSample(context_);
        }
        catch (...)
        {
            LOG_WARNING(
                log,
                "Failed to list object storage, cannot use hive partitioning. "
                "Error: {}",
                getCurrentExceptionMessage(true));
        }
    }

    /// Not grabbing the file_columns because it is not necessary to do it here.
    std::tie(hive_partition_columns_to_read_from_file_path, std::ignore) = HivePartitioningUtils::setupHivePartitioningForObjectStorage(
        columns,
        configuration,
        sample_path,
        columns_in_table_or_function_definition.empty(),
        std::nullopt,
        context_);

    StorageInMemoryMetadata metadata;
    metadata.setColumns(columns);

    if (!do_lazy_init && is_table_function && configuration->isDataLakeConfiguration())
    {
        /// For datalake table functions, always pin the current snapshot version so that
        /// query execution uses the same snapshot as query analysis (logical-race fix).
        /// Additionally reload columns from the snapshot when the per-format setting is enabled.
        if (auto state = configuration->getTableStateSnapshot(context_))
        {
            metadata.setDataLakeTableState(*state);
            if (configuration->shouldReloadSchemaForConsistency(context_))
            {
                if (auto metadata_snapshot = configuration->buildStorageMetadataFromState(*state, context_))
                    metadata = *metadata_snapshot;
            }
        }
    }

    metadata.setConstraints(constraints_);

    if (configuration->getPartitionStrategy())
    {
        metadata.partition_key = configuration->getPartitionStrategy()->getPartitionKeyDescription();
    }

    metadata.setVirtuals(VirtualColumnUtils::getVirtualsForFileLikeStorage(
        metadata.columns,
        context_,
        /* format_settings */std::nullopt,
        configuration->getPartitionStrategyType(),
        sample_path));

    setInMemoryMetadata(metadata);

    const auto can_use_parallel_replicas = !cluster_name_.empty()
        && context_->getSettingsRef()[Setting::parallel_replicas_for_cluster_engines]
        && context_->canUseTaskBasedParallelReplicas()
        && !context_->isDistributed();

    bool can_use_distributed_iterator =
        context_->getClientInfo().collaborate_with_initiator &&
        can_use_parallel_replicas;

    pure_storage = std::make_shared<StorageObjectStorage>(
        configuration,
        object_storage,
        context_,
        getStorageID(),
        metadata.getColumns(),
        metadata.getConstraints(),
        comment_,
        format_settings_,
        mode_,
        catalog,
        if_not_exists,
        is_datalake_query,
        /* distributed_processing */can_use_distributed_iterator,
        partition_by,
        order_by,
        /* is_table_function */is_table_function,
        /* lazy_init */lazy_init,
        updated_configuration,
        sample_path);

    /// Virtual columns are a part of StorageInMemoryMetadata, so they are propagated together with it.
    pure_storage->setInMemoryMetadata(metadata);
}

StorageObjectStorageCluster::StorageObjectStorageCluster(
    const String & cluster_name_,
    StorageObjectStorageConfigurationPtr configuration_,
    ObjectStoragePtr object_storage_,
    const StorageID & table_id_,
    const StorageMetadataPtr & metadata_,
    NamesAndTypesList hive_partition_columns_to_read_from_file_path_,
    std::optional<FormatSettings> format_settings_,
    std::shared_ptr<DataLake::ICatalog> catalog_,
    ConstStoragePtr table_)
    : IStorageCluster(
        cluster_name_, table_id_, getLogger(fmt::format("{}({})", configuration_->getEngineName(), table_id_.table_name)))
    , configuration{configuration_}
    , object_storage(object_storage_)
    , format_settings(std::move(format_settings_))
    , catalog(std::move(catalog_))
    , hive_partition_columns_to_read_from_file_path(std::move(hive_partition_columns_to_read_from_file_path_))
    , table(std::move(table_))
{
    setInMemoryMetadata(*metadata_);
}

std::string StorageObjectStorageCluster::getName() const
{
    return configuration->getEngineName();
}

<<<<<<< HEAD
std::optional<QualifiedTableName> StorageObjectStorageCluster::getTableReadOnReplicas() const
{
    if (!table)
        return {};
    const auto table_id = getStorageID();
    return QualifiedTableName{table_id.database_name, table_id.table_name};
}

void StorageObjectStorageCluster::updateConfigurationIfNeeded(ContextPtr context)
{
    /// The same per-query update as `StorageObjectStorage::read` does for the table.
    if (table && !configuration->isDataLakeConfiguration())
        configuration->update(object_storage, context);
}

SinkToStoragePtr StorageObjectStorageCluster::write(
    const ASTPtr &,
    const StorageMetadataPtr & metadata_snapshot,
    ContextPtr local_context,
    bool /* async_insert */)
{
    if (!configuration->isDataLakeConfiguration())
        configuration->update(object_storage, local_context);

    return StorageObjectStorage::createSink(
        configuration, object_storage, getStorageID(), format_settings, catalog, metadata_snapshot, local_context,
        getPartitionedWriteAccessCheck());
}

StorageWriteSessionPtr StorageObjectStorageCluster::beginWrite(
    const ASTPtr & query,
    const StorageMetadataPtr & metadata_snapshot,
    ContextPtr local_context,
    bool async_insert)
{
    if (auto session = StorageObjectStorage::createWriteSession(
            configuration, object_storage, getStorageID(), format_settings, catalog, metadata_snapshot, local_context))
        return session;
    return IStorage::beginWrite(query, metadata_snapshot, local_context, async_insert);
}

bool StorageObjectStorageCluster::supportsParallelInsert() const
{
    if (configuration->isDataLakeConfiguration())
        configuration->lazyInitializeIfNeeded(object_storage, CurrentThread::tryGetQueryContext());
    return configuration->supportsParallelInsert();
}

bool StorageObjectStorageCluster::supportsDelete() const
{
    if (configuration->isDataLakeConfiguration())
        configuration->lazyInitializeIfNeeded(object_storage, CurrentThread::tryGetQueryContext());
    return configuration->supportsDelete();
}

bool StorageObjectStorageCluster::supportsTruncate() const
{
    return configuration->supportsTruncate();
}

void StorageObjectStorageCluster::truncate(
    const ASTPtr & /* query */,
    const StorageMetadataPtr & /* metadata_snapshot */,
    ContextPtr local_context,
    TableExclusiveLockHolder & /* table_holder */)
{
    if (!configuration->supportsTruncate())
        throw Exception(ErrorCodes::NOT_IMPLEMENTED, "Truncate is not supported by storage {}", getName());

    /// The table is created lazily. Load its metadata before use.
    configuration->update(object_storage, local_context);
    configuration->getExternalMetadata()->truncate(local_context, catalog, getStorageID());
}

bool StorageObjectStorageCluster::optimize(
    const ASTPtr & /*query*/,
    const StorageMetadataPtr & metadata_snapshot,
    const ASTPtr & partition,
    bool /*final*/,
    bool deduplicate,
    const Names & /*deduplicate_by_columns*/,
    bool cleanup,
    ContextPtr context)
{
    StorageObjectStorage::checkOptimizeModifiers(partition, deduplicate, cleanup, getName());
    return configuration->optimize(object_storage, metadata_snapshot, context, format_settings, catalog);
}

void StorageObjectStorageCluster::mutate(const MutationCommands & commands, ContextPtr context)
{
    updateExternalDynamicMetadataIfExists(context);
    auto metadata_snapshot = getInMemoryMetadataPtr(context, false);
    /// The mutation's read query has no table expression, which `IStorageCluster::read` cannot distribute, so read locally.
    auto read_storage = std::make_shared<StorageObjectStorage>(
        configuration,
        object_storage,
        context,
        getStorageID(),
        metadata_snapshot->getColumns(),
        metadata_snapshot->getConstraints(),
        /* comment */ "",
        format_settings,
        LoadingStrictnessLevel::CREATE,
        catalog,
        /* if_not_exists */ true,
        /* is_datalake_query */ true,
        /* distributed_processing */ false,
        /* partition_by */ nullptr,
        /* order_by */ nullptr,
        /* is_table_function */ true,
        /* lazy_init */ true);
    configuration->mutate(commands, context, read_storage, getStorageID(), metadata_snapshot, catalog, format_settings);
}

void StorageObjectStorageCluster::checkMutationIsPossible(const MutationCommands & commands, const Settings & /*settings*/) const
{
    configuration->checkMutationIsPossible(object_storage, CurrentThread::tryGetQueryContext(), commands);
}

void StorageObjectStorageCluster::alter(const AlterCommands & params, ContextPtr context, AlterLockHolder & /*alter_lock_holder*/, DDLGuardPtr & /*ddl_guard*/)
{
    auto metadata_snapshot = getInMemoryMetadataPtr(context, false);
    StorageInMemoryMetadata new_metadata = *metadata_snapshot;
    params.apply(new_metadata, context);

    checkMetadataDoesNotExceedMaxQuerySize(getStorageID(), new_metadata, context);

    configuration->alter(object_storage, params, context, getStorageID(), catalog);

    if (catalog)
        return;

    const auto storage_id = getStorageID();
    DatabaseCatalog::instance()
        .getDatabase(storage_id.database_name)
        ->alterTable(context, storage_id, new_metadata, /*validate_new_create_query=*/true);
    setInMemoryMetadata(new_metadata);
}

void StorageObjectStorageCluster::checkAlterIsPossible(const AlterCommands & commands, ContextPtr context) const
{
    if (std::ranges::any_of(commands, [](const AlterCommand & command) { return command.isSettingsAlter(); }))
        throw Exception(ErrorCodes::NOT_IMPLEMENTED, "MODIFY SETTING and RESET SETTING are not supported by storage {}", getName());

    configuration->checkAlterIsPossible(object_storage, context, commands);
}

Pipe StorageObjectStorageCluster::alterPartition(
    const StorageMetadataPtr & /*metadata_snapshot*/, const PartitionCommands & commands, ContextPtr context)
{
    return configuration->alterPartition(object_storage, commands, std::move(context), catalog, getStorageID());
}

void StorageObjectStorageCluster::checkAlterPartitionIsPossible(
    const PartitionCommands & commands,
    const StorageMetadataPtr & /*metadata_snapshot*/,
    const Settings & /*settings*/,
    ContextPtr context) const
{
    configuration->checkAlterPartitionIsPossible(object_storage, context, commands);
}

Pipe StorageObjectStorageCluster::executeCommand(const String & command_name, const ASTPtr & args, ContextPtr context)
{
    if (!configuration->isDataLakeConfiguration())
        throw Exception(ErrorCodes::NOT_IMPLEMENTED, "EXECUTE command '{}' is not supported by this storage", command_name);

    configuration->update(object_storage, context);
    auto metadata = configuration->getExternalMetadata();
    if (!metadata)
        throw Exception(ErrorCodes::NOT_IMPLEMENTED, "EXECUTE command '{}' is not supported by this storage", command_name);

    return metadata->executeCommand(command_name, args, object_storage, configuration, catalog, context, getStorageID());
}

void StorageObjectStorageCluster::drop()
{
    StorageObjectStorage::dropTable(configuration, catalog, getStorageID());
}

std::optional<UInt64> StorageObjectStorageCluster::totalRows(ContextPtr query_context) const
{
    return totalRowsInSnapshot(nullptr, query_context);
}

std::optional<UInt64> StorageObjectStorageCluster::totalRowsInSnapshot(const StorageSnapshotPtr & storage_snapshot, ContextPtr query_context) const
{
    if (query_context->totalsWithoutStorageAccess())
        return std::nullopt;

=======
std::optional<UInt64> StorageObjectStorageCluster::totalRows(ContextPtr query_context) const
{
    if (pure_storage)
        return pure_storage->totalRows(query_context);
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
    configuration->lazyInitializeIfNeeded(
        object_storage,
        query_context);

    std::optional<DataLakeTableStateSnapshot> state;
    if (storage_snapshot && storage_snapshot->metadata)
        state = storage_snapshot->metadata->datalake_table_state;

    return configuration->totalRows(query_context, state);
}

std::optional<MinMaxCountStatistics>
StorageObjectStorageCluster::getMinMaxCountStatistics(
    const MinMaxCountColumns & columns, const StorageSnapshotPtr & storage_snapshot, ContextPtr query_context) const
{
    if (!configuration->isDataLakeConfiguration())
        return std::nullopt;

    configuration->lazyInitializeIfNeeded(object_storage, query_context);

    std::optional<DataLakeTableStateSnapshot> state;
    if (storage_snapshot && storage_snapshot->metadata)
        state = storage_snapshot->metadata->datalake_table_state;

    return configuration->getMinMaxCountStatistics(columns, query_context, state);
}

std::optional<UInt64> StorageObjectStorageCluster::totalBytes(ContextPtr query_context) const
{
<<<<<<< HEAD
    if (query_context->totalsWithoutStorageAccess())
        return std::nullopt;

=======
    if (pure_storage)
        return pure_storage->totalBytes(query_context);
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
    configuration->lazyInitializeIfNeeded(
        object_storage,
        query_context);
    return configuration->totalBytes(query_context);
}

<<<<<<< HEAD
bool StorageObjectStorageCluster::canSendToNodes(
    const StorageObjectStorageConfiguration & configuration, const ContextPtr & context, const String & cluster_name)
{
    if (!configuration.isSourceAccessFiltered())
        return true;
    const auto cluster = cluster_name.empty() ? nullptr : context->tryGetCluster(cluster_name);
    return cluster && !cluster->getSecret().empty();
=======
bool StorageObjectStorageCluster::updateQueryForDistributedEngineIfNeeded(ASTPtr & query, ContextPtr context, bool make_cluster_function)
{
    // Change table engine on table function for distributed request
    // CREATE TABLE t (...) ENGINE=IcebergS3(...)
    // SELECT * FROM t
    // change on
    // SELECT * FROM icebergS3(...)
    // to execute on cluster nodes

    auto * select_query = query->as<ASTSelectQuery>();
    if (!select_query || !select_query->tables())
        return false;

    auto * tables = select_query->tables()->as<ASTTablesInSelectQuery>();

    if (tables->children.empty())
        throw Exception(
            ErrorCodes::LOGICAL_ERROR,
            "Expected SELECT query from table with engine {}, got '{}'",
            configuration->getEngineName(), query->formatForLogging());

    auto * table_expression = tables->children[0]->as<ASTTablesInSelectQueryElement>()->table_expression->as<ASTTableExpression>();

    if (!table_expression)
        return false;

    if (!table_expression->database_and_table_name)
        return false;

    auto & table_identifier_typed = table_expression->database_and_table_name->as<ASTTableIdentifier &>();

    auto table_alias = table_identifier_typed.tryGetAlias();

    auto storage_engine_name = configuration->getEngineName();
    if (storage_engine_name == "Iceberg")
    {
        switch (configuration->getType())
        {
            case ObjectStorageType::S3:
                storage_engine_name = "IcebergS3";
                break;
            case ObjectStorageType::Azure:
                storage_engine_name = "IcebergAzure";
                break;
            case ObjectStorageType::HDFS:
                storage_engine_name = "IcebergHDFS";
                break;
            default:
                throw Exception(
                    ErrorCodes::LOGICAL_ERROR,
                    "Can't find table function for engine {}",
                    storage_engine_name
                );
        }
    }

    static std::unordered_map<std::string, std::string> engine_to_function = {
        {"S3", "s3"},
        {"Azure", "azureBlobStorage"},
        {"HDFS", "hdfs"},
        {"Iceberg", "iceberg"},
        {"IcebergS3", "icebergS3"},
        {"IcebergAzure", "icebergAzure"},
        {"IcebergHDFS", "icebergHDFS"},
        {"IcebergLocal", "icebergLocal"},
        {"DeltaLake", "deltaLake"},
        {"DeltaLakeS3", "deltaLakeS3"},
        {"DeltaLakeAzure", "deltaLakeAzure"},
        {"DeltaLakeLocal", "deltaLakeLocal"},
        {"Hudi", "hudi"},
        {"COSN", "cosn"},
        {"GCS", "gcs"},
        {"OSS", "oss"},
    };

    auto p = engine_to_function.find(storage_engine_name);
    if (p == engine_to_function.end())
    {
        throw Exception(
            ErrorCodes::LOGICAL_ERROR,
            "Can't find table function for engine {}",
            storage_engine_name
        );
    }

    std::string table_function_name = p->second;

    auto function_ast = make_intrusive<ASTFunction>();
    function_ast->name = table_function_name;

    function_ast->arguments = configuration->createArgsWithAccessData();
    function_ast->children.push_back(function_ast->arguments);
    function_ast->setAlias(table_alias);

    ASTPtr function_ast_ptr(function_ast);

    table_expression->database_and_table_name = nullptr;
    table_expression->table_function = function_ast_ptr;
    table_expression->children[0] = function_ast_ptr;

    if (!make_cluster_function)
        return false;

    auto cluster_name = getClusterName(context);

    if (cluster_name.empty())
    {
        throw Exception(
            ErrorCodes::LOGICAL_ERROR,
            "Can't be here without cluster name, no cluster name in query {}",
            query->formatForLogging());
    }

    auto settings = select_query->settings();
    if (settings)
    {
        auto & settings_ast = settings->as<ASTSetQuery &>();
        settings_ast.changes.insertSetting("object_storage_cluster", cluster_name);
    }
    else
    {
        auto settings_ast_ptr = make_intrusive<ASTSetQuery>();
        settings_ast_ptr->is_standalone = false;
        settings_ast_ptr->changes.setSetting("object_storage_cluster", cluster_name);
        select_query->setExpression(ASTSelectQuery::Expression::SETTINGS, std::move(settings_ast_ptr));
    }

    return true;
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
}

void StorageObjectStorageCluster::updateQueryToSendIfNeeded(
    ASTPtr & query,
    const DB::StorageSnapshotPtr & storage_snapshot,
    const ContextPtr & context,
<<<<<<< HEAD
    const String & target_cluster_name,
    bool add_structure_and_format)
{
    if (!canSendToNodes(*configuration, context, target_cluster_name))
        throw Exception(
            ErrorCodes::ACCESS_DENIED,
            "Not enough privileges. To execute this query, it's necessary to have the grant on the source without a filter: "
            "the nodes of the cluster without an interserver secret read the table as the cluster user");
=======
    bool make_cluster_function)
{
    bool cluster_name_added_to_settings = updateQueryForDistributedEngineIfNeeded(query, context, make_cluster_function);
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)

    auto * table_function = extractTableFunctionFromSelectQuery(query);
    if (!table_function)
        return;
    auto * expression_list = table_function->arguments->as<ASTExpressionList>();
    if (!expression_list)
    {
        throw Exception(
            ErrorCodes::LOGICAL_ERROR,
            "Expected SELECT query from table function {}, got '{}'",
            configuration->getEngineName(), query->formatForErrorMessage());
    }

    ASTs & args = expression_list->children;
    const auto & columns = storage_snapshot->metadata->getColumns();
    /// The `DEFAULT`s of an `'auto'` structure are the insertion table's, those of a written one are resolved against it alone.
    const auto * insertion_columns = configuration->structure == "auto" ? context->getInsertionTableColumnsDescription().get() : nullptr;
    const String structure = !add_structure_and_format ? String{}
        : configuration->isDataLakeConfiguration() ? columns.getAll().toNamesAndTypesDescription()
        : getStructureToSend(columns, insertion_columns);
    if (args.empty())
    {
        throw Exception(
            ErrorCodes::LOGICAL_ERROR,
            "Unexpected empty list of arguments for {}Cluster table function",
            configuration->getEngineName());
    }

    ASTPtr object_storage_type_arg;
    configuration->extractDynamicStorageType(args, context, &object_storage_type_arg, !cluster_name_in_settings && !cluster_name_added_to_settings);

    ASTPtr settings_temporary_storage = nullptr;
    for (auto it = args.begin(); it != args.end(); ++it)
    {
        ASTSetQuery * settings_ast = (*it)->as<ASTSetQuery>();
        if (settings_ast)
        {
            settings_temporary_storage = std::move(*it);
            args.erase(it);
            break;
        }
    }

    if (cluster_name_in_settings || cluster_name_added_to_settings || !endsWith(table_function->name, "Cluster"))
    {
<<<<<<< HEAD
        if (add_structure_and_format)
            configuration->addStructureAndFormatToArgsIfNeeded(args, structure, configuration->format, context, /*with_structure=*/true);
=======
        configuration->addStructureAndFormatToArgsIfNeeded(args, structure, configuration->getFormat(), context, /*with_structure=*/true);
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)

        if (make_cluster_function)
        {
<<<<<<< HEAD
            args.insert(args.begin(), make_intrusive<ASTLiteral>(target_cluster_name));
            table_function->name = cluster_function_name;
        }
    }
    else
    {
        /// The function is already the `*Cluster` variant, so it carries a cluster name the user wrote.
        /// Replace it with the cluster whose nodes will actually run the query - the two differ when the
        /// destination drives the fan-out, and those nodes reject a name their own `remote_servers` does not
        /// define even though they take their share of the work from the initiator rather than dispatching
        /// by it.
        ASTPtr cluster_name_arg = args.front();
        args.erase(args.begin());
        if (add_structure_and_format)
            configuration->addStructureAndFormatToArgsIfNeeded(args, structure, configuration->format, context, /*with_structure=*/true);
        if (!target_cluster_name.empty())
            cluster_name_arg = make_intrusive<ASTLiteral>(target_cluster_name);
        args.insert(args.begin(), std::move(cluster_name_arg));
=======
            /// Convert to old-stype *Cluster table function.
            /// This allows to use old clickhouse versions in cluster.
            static std::unordered_map<std::string, std::string> function_to_cluster_function = {
                {"s3", "s3Cluster"},
                {"azureBlobStorage", "azureBlobStorageCluster"},
                {"hdfs", "hdfsCluster"},
                {"iceberg", "icebergCluster"},
                {"icebergS3", "icebergS3Cluster"},
                {"icebergAzure", "icebergAzureCluster"},
                {"icebergHDFS", "icebergHDFSCluster"},
                {"icebergLocal", "icebergLocalCluster"},
                {"deltaLake", "deltaLakeCluster"},
                {"deltaLakeS3", "deltaLakeS3Cluster"},
                {"deltaLakeAzure", "deltaLakeAzureCluster"},
                {"hudi", "hudiCluster"},
                {"paimonS3", "paimonS3Cluster"},
                {"paimonAzure", "paimonAzureCluster"},
            };

            auto p = function_to_cluster_function.find(table_function->name);
            if (p == function_to_cluster_function.end())
            {
                throw Exception(
                    ErrorCodes::LOGICAL_ERROR,
                    "Can't find cluster variant for table function {}",
                    table_function->name);
            }

            table_function->name = p->second;

            auto cluster_name = getClusterName(context);
            auto cluster_name_arg = make_intrusive<ASTLiteral>(cluster_name);
            args.insert(args.begin(), cluster_name_arg);

            auto * select_query = query->as<ASTSelectQuery>();
            if (!select_query)
                throw Exception(
                    ErrorCodes::LOGICAL_ERROR,
                    "Expected SELECT query from table function {}",
                    configuration->getEngineName());

            auto settings = select_query->settings();
            if (settings)
            {
                auto & settings_ast = settings->as<ASTSetQuery &>();
                if (settings_ast.changes.removeSetting("object_storage_cluster") && settings_ast.changes.empty())
                {
                    select_query->setExpression(ASTSelectQuery::Expression::SETTINGS, {});
                }
                /// No throw if not found - `object_storage_cluster` can be global setting.
            }
        }
    }
    else
    { /// *Cluster function has cluster name as first argument. Temporary remove it before add structure and format
        ASTPtr cluster_name_arg = args.front();
        args.erase(args.begin());
        configuration->addStructureAndFormatToArgsIfNeeded(args, structure, configuration->getFormat(), context, /*with_structure=*/true);
        args.insert(args.begin(), cluster_name_arg);
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
    }

    /// Make the replicas read the table state this query iterates.
    const auto & table_state = storage_snapshot->metadata->datalake_table_state;
    if (configuration->isDataLakeConfiguration() && table_state.has_value())
    {
        if (auto metadata = configuration->getExternalMetadata())
        {
            if (auto changes = metadata->getSettingsToResolveState(*table_state); !changes.empty())
            {
                if (!settings_temporary_storage)
                {
                    auto settings_ast = make_intrusive<ASTSetQuery>();
                    settings_ast->is_standalone = false;
                    settings_temporary_storage = std::move(settings_ast);
                }
                for (const auto & change : changes)
                    settings_temporary_storage->as<ASTSetQuery &>().changes.setSetting(change.name, change.value);
            }
        }
    }

    if (settings_temporary_storage)
    {
        args.insert(args.end(), std::move(settings_temporary_storage));
    }
    if (object_storage_type_arg)
        args.insert(args.end(), object_storage_type_arg);
}

void StorageObjectStorageCluster::updateExternalDynamicMetadataIfExists(ContextPtr query_context)
{
    if (!configuration->isDataLakeConfiguration())
    {
        /// Resolves a deferred hive partitioning sample path. Called before query analysis, so the
        /// hive virtual columns are visible to the triggering query.
        if (pure_storage)
        {
            pure_storage->updateExternalDynamicMetadataIfExists(query_context);
            /// A clustered read builds its file iterator from this list, which stayed empty in the
            /// constructor because the sample path it comes from was resolved only now.
            if (hive_partitioning_sample_path_deferred)
                hive_partition_columns_to_read_from_file_path = pure_storage->getHivePartitionColumns();
        }
        return;
    }

    /// Always force an update to pick up the latest snapshot version.
    /// Using if_not_updated_before=true would leave latest_snapshot_version
    /// stale from the first query and silently omit new files.
    configuration->update(
        object_storage,
        query_context);

    auto state = configuration->getTableStateSnapshot(query_context);
    if (!state)
        return;

    auto current_metadata = getInMemoryMetadataPtr(query_context, false);
    auto new_metadata = *current_metadata;
    new_metadata.setDataLakeTableState(*state);

    if (configuration->shouldReloadSchemaForConsistency(query_context))
    {
        if (auto metadata_snapshot = configuration->buildStorageMetadataFromState(*state, query_context))
            new_metadata = *metadata_snapshot;
    }

    auto updated_metadata = new_metadata.withVirtuals(VirtualColumnUtils::getVirtualsForFileLikeStorage(
        new_metadata.columns,
        query_context,
        /* format_settings */ std::nullopt,
        configuration->getPartitionStrategyType()));

    setInMemoryMetadata(updated_metadata);

    if (pure_storage)
        pure_storage->setInMemoryMetadata(updated_metadata);
}

class TaskDistributor : public TaskIterator
{
public:
    TaskDistributor(std::shared_ptr<IObjectIterator> iterator,
        std::vector<std::string> && ids_of_hosts,
        bool send_over_whole_archive,
        uint64_t lock_object_storage_task_distribution_ms,
        ContextPtr context_,
        bool iceberg_read_optimization_enabled)
        : task_distributor(
            iterator,
            std::move(ids_of_hosts),
            send_over_whole_archive,
            lock_object_storage_task_distribution_ms,
            iceberg_read_optimization_enabled)
        , context(context_) {}
    ~TaskDistributor() override = default;
    bool supportRerunTask() const override { return true; }
    void rescheduleTasksFromReplica(size_t number_of_current_replica) override
    {
        task_distributor.rescheduleTasksFromReplica(number_of_current_replica);
    }

    ClusterFunctionReadTaskResponsePtr operator()(size_t number_of_current_replica) const override
    {
        fiu_do_on(FailPoints::storage_cluster_read_sleep,
        {
            sleepForSeconds(10);
        });

        auto task = task_distributor.getNextTask(number_of_current_replica);
        if (task)
            return std::make_shared<ClusterFunctionReadTaskResponse>(std::move(task), context);
        return std::make_shared<ClusterFunctionReadTaskResponse>();
    }

private:
    mutable StorageObjectStorageStableTaskDistributor task_distributor;
    ContextPtr context;
};

RemoteQueryExecutor::Extension StorageObjectStorageCluster::getTaskIteratorExtension(
    const ActionsDAG::Node * predicate,
    const ActionsDAG * filter,
    const ContextPtr & local_context,
    ClusterPtr cluster,
    StorageMetadataPtr storage_metadata_snapshot) const
{
    checkWriteAccessIfErrorsAreRecorded(local_context);
    auto iterator = StorageObjectStorageSource::createFileIterator(
        configuration,
        configuration->getQuerySettings(local_context),
        object_storage,
        storage_metadata_snapshot,
        /* distributed_processing */ false,
        local_context,
        predicate,
        filter,
        storage_metadata_snapshot->virtuals.getSampleBlock(VirtualsKind::All, VirtualsMaterializationPlace::Reader).getNamesAndTypesList(),
        getHivePartitionColumnsWithoutVirtuals(storage_metadata_snapshot),
        nullptr,
        local_context->getFileProgressCallback(),
        /*ignore_archive_globs=*/false,
        /*skip_object_metadata=*/true,
        /*with_tags=*/false,
        format_settings);

    if (local_context->getSettingsRef()[Setting::cluster_table_function_split_granularity] == ObjectStorageGranularityLevel::BUCKET)
    {
        iterator = std::make_shared<ObjectIteratorSplitByBuckets>(
            std::move(iterator),
<<<<<<< HEAD
            configuration,
=======
            configuration->getFormat(),
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
            object_storage,
            local_context,
            getStorageID());
    }

    std::vector<std::string> ids_of_hosts;
    for (const auto & shard : cluster->getShardsInfo())
    {
        if (shard.per_replica_pools.empty())
            throw Exception(ErrorCodes::LOGICAL_ERROR, "Cluster {} with empty shard {}", cluster->getName(), shard.shard_num);
        for (const auto & replica : shard.per_replica_pools)
        {
            if (!replica)
                throw Exception(ErrorCodes::LOGICAL_ERROR, "Cluster {}, shard {} with empty node", cluster->getName(), shard.shard_num);
            ids_of_hosts.push_back(replica->getAddress());
        }
    }

    uint64_t lock_object_storage_task_distribution_ms = local_context->getSettingsRef()[Setting::lock_object_storage_task_distribution_ms];

    /// Check value to avoid negative result after conversion in microseconds.
    /// Poco::Timestamp::TimeDiff is signed int 64.
    static const uint64_t lock_object_storage_task_distribution_ms_max = 0x0020000000000000ULL;
    if (lock_object_storage_task_distribution_ms > lock_object_storage_task_distribution_ms_max)
        throw Exception(ErrorCodes::INVALID_SETTING_VALUE,
            "Value lock_object_storage_task_distribution_ms is too big: {}, allowed maximum is {}",
            lock_object_storage_task_distribution_ms,
            lock_object_storage_task_distribution_ms_max
        );

    auto callback = std::make_shared<TaskDistributor>(iterator,
        std::move(ids_of_hosts),
        /* send_over_whole_archive */!local_context->getSettingsRef()[Setting::cluster_function_process_archive_on_multiple_nodes],
<<<<<<< HEAD
        /* wait_for_owner */ std::chrono::milliseconds(local_context->getSettingsRef()[Setting::cluster_function_wait_for_replica_ms].totalMilliseconds()),
        local_context->getProcessListElementSafe());

    auto callback = std::make_shared<TaskIterator>(
        [task_distributor, local_context](size_t number_of_current_replica, const std::atomic_bool & stop_waiting) mutable -> ClusterFunctionReadTaskResponsePtr
        {
            fiu_do_on(FailPoints::storage_cluster_read_sleep,
            {
                sleepForSeconds(10);
            });

            auto task = task_distributor->getNextTask(number_of_current_replica, &stop_waiting);
            if (task)
                return std::make_shared<ClusterFunctionReadTaskResponse>(std::move(task), local_context);
            return std::make_shared<ClusterFunctionReadTaskResponse>();
        });
=======
        lock_object_storage_task_distribution_ms,
        local_context,
        /* iceberg_read_optimization_enabled */local_context->getSettingsRef()[Setting::allow_experimental_iceberg_read_optimization]);
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)

    return RemoteQueryExecutor::Extension{ .task_iterator = std::move(callback) };
}

void StorageObjectStorageCluster::readFallBackToPure(
    QueryPlan & query_plan,
    const Names & column_names,
    const StorageSnapshotPtr & storage_snapshot,
    SelectQueryInfo & query_info,
    ContextPtr context,
    QueryProcessingStage::Enum processed_stage,
    size_t max_block_size,
    size_t num_streams)
{
    pure_storage->read(query_plan, column_names, storage_snapshot, query_info, context, processed_stage, max_block_size, num_streams);
}
<<<<<<< HEAD
=======

bool StorageObjectStorageCluster::isClusterSupported() const
{
    return configuration->isClusterSupported();
}

SinkToStoragePtr StorageObjectStorageCluster::writeFallBackToPure(
    const ASTPtr & query,
    const StorageMetadataPtr & metadata_snapshot,
    ContextPtr context,
    bool async_insert)
{
    return pure_storage->write(query, metadata_snapshot, context, async_insert);
}

String StorageObjectStorageCluster::getClusterName(ContextPtr context) const
{
    /// StorageObjectStorageCluster is always created for cluster or non-cluster variants.
    /// User can specify cluster name in table definition or in setting `object_storage_cluster`
    /// only for several queries. When it specified in both places, priority is given to the query setting.
    /// When it is empty, non-cluster realization is used.

    if (!isClusterSupported())
        return "";

    auto cluster_name_from_settings = context->getSettingsRef()[Setting::object_storage_cluster].value;
    if (cluster_name_from_settings.empty())
        cluster_name_from_settings = getOriginalClusterName();
    return cluster_name_from_settings;
}

bool StorageObjectStorageCluster::readsFromPureStorage(ContextPtr context) const
{
    if (!isClusterSupported())
        return true;

    return getClusterName(context).empty()  // Not cluster request
        && context->getSettingsRef()[Setting::object_storage_remote_initiator_cluster].value.empty(); // Not request with remote initiator
}

QueryProcessingStage::Enum StorageObjectStorageCluster::getQueryProcessingStage(
    ContextPtr context, QueryProcessingStage::Enum to_stage, const StorageSnapshotPtr & storage_snapshot, SelectQueryInfo & query_info) const
{
    /// Full query if fall back to pure storage.
    if (readsFromPureStorage(context))
    {
        if (isClusterSupported() && context->getSettingsRef()[Setting::object_storage_remote_initiator])
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "Setting 'object_storage_remote_initiator' can be used only with 'object_storage_remote_initiator_cluster', 'object_storage_cluster', or cluster name in arguments");

        return QueryProcessingStage::Enum::FetchColumns;
    }

    /// Distributed storage.
    return IStorageCluster::getQueryProcessingStage(context, to_stage, storage_snapshot, query_info);
}

bool StorageObjectStorageCluster::appliesRowLevelFilterInRead(ContextPtr context) const
{
    /// A clustered read only ships query text to the swarm nodes, so the filter would be lost.
    /// A fallback read is served by `pure_storage`, which lowers it into the reading step.
    return pure_storage && readsFromPureStorage(context);
}

SinkToStoragePtr StorageObjectStorageCluster::write(
    const ASTPtr & query,
    const StorageMetadataPtr & metadata_snapshot,
    ContextPtr context,
    bool async_insert)
{
    return pure_storage->write(query, metadata_snapshot, context, async_insert);
}

std::optional<QueryPipeline> StorageObjectStorageCluster::distributedWrite(
    const ASTInsertQuery & query,
    ContextPtr context)
{
    if (getClusterName(context).empty())
        return pure_storage->distributedWrite(query, context);
    return IStorageCluster::distributedWrite(query, context);
}

void StorageObjectStorageCluster::drop()
{
    if (pure_storage)
    {
        pure_storage->drop();
        return;
    }
    IStorageCluster::drop();
}

void StorageObjectStorageCluster::dropInnerTableIfAny(bool sync, ContextPtr context)
{
    if (getClusterName(context).empty())
    {
        pure_storage->dropInnerTableIfAny(sync, context);
        return;
    }
    IStorageCluster::dropInnerTableIfAny(sync, context);
}

void StorageObjectStorageCluster::truncate(
    const ASTPtr & query,
    const StorageMetadataPtr & metadata_snapshot,
    ContextPtr local_context,
    TableExclusiveLockHolder & lock_holder)
{
    /// Full query if fall back to pure storage.
    if (getClusterName(local_context).empty())
    {
        pure_storage->truncate(query, metadata_snapshot, local_context, lock_holder);
        return;
    }

    throw Exception(ErrorCodes::NOT_IMPLEMENTED, "Truncate is not supported by storage {}", getName());
}

void StorageObjectStorageCluster::checkTableCanBeRenamed(const StorageID & new_name) const
{
    if (pure_storage)
        pure_storage->checkTableCanBeRenamed(new_name);
    IStorageCluster::checkTableCanBeRenamed(new_name);
}

void StorageObjectStorageCluster::rename(const String & new_path_to_table_data, const StorageID & new_table_id)
{
    if (pure_storage)
        pure_storage->rename(new_path_to_table_data, new_table_id);
    IStorageCluster::rename(new_path_to_table_data, new_table_id);
}

void StorageObjectStorageCluster::renameInMemory(const StorageID & new_table_id)
{
    if (pure_storage)
        pure_storage->renameInMemory(new_table_id);
    IStorageCluster::renameInMemory(new_table_id);
}

void StorageObjectStorageCluster::alter(const AlterCommands & params, ContextPtr context, AlterLockHolder & alter_lock_holder)
{
    if (getClusterName(context).empty())
    {
        pure_storage->alter(params, context, alter_lock_holder);
        auto pure_metadata = pure_storage->getInMemoryMetadataPtr(context, false);
        setInMemoryMetadata(*pure_metadata);
        return;
    }
    IStorageCluster::alter(params, context, alter_lock_holder);
    auto cluster_metadata = IStorageCluster::getInMemoryMetadataPtr(context, false);
    pure_storage->setInMemoryMetadata(*cluster_metadata);
}

void StorageObjectStorageCluster::addInferredEngineArgsToCreateQuery(ASTs & args, const ContextPtr & context) const
{
    /// `pure_storage` shares this configuration and persists an implicit `partition_strategy = 'none'`,
    /// which the path shape alone cannot recover on reload.
    pure_storage->addInferredEngineArgsToCreateQuery(args, context);
}

StorageMetadataHandle StorageObjectStorageCluster::getInMemoryMetadataPtr(ContextPtr context, bool bypass_metadata_cache) const
{
    if (pure_storage)
        return pure_storage->getInMemoryMetadataPtr(context, bypass_metadata_cache);
    return IStorageCluster::getInMemoryMetadataPtr(context, bypass_metadata_cache);
}

std::shared_ptr<IDataLakeMetadata> StorageObjectStorageCluster::getExternalMetadata(ContextPtr query_context)
{
    if (getClusterName(query_context).empty())
        return pure_storage->getExternalMetadata(query_context);

    configuration->update(
        object_storage,
        query_context);

    return configuration->getExternalMetadata();
}

void StorageObjectStorageCluster::checkAlterIsPossible(const AlterCommands & commands, ContextPtr context) const
{
    if (getClusterName(context).empty())
    {
        pure_storage->checkAlterIsPossible(commands, context);
        return;
    }
    IStorageCluster::checkAlterIsPossible(commands, context);
}

void StorageObjectStorageCluster::checkMutationIsPossible(const MutationCommands & commands, const Settings & settings) const
{
    if (pure_storage)
    {
        pure_storage->checkMutationIsPossible(commands, settings);
        return;
    }
    IStorageCluster::checkMutationIsPossible(commands, settings);
}

Pipe StorageObjectStorageCluster::alterPartition(
    const StorageMetadataPtr & metadata_snapshot,
    const PartitionCommands & commands,
    ContextPtr context)
{
    if (getClusterName(context).empty())
        return pure_storage->alterPartition(metadata_snapshot, commands, context);
    return IStorageCluster::alterPartition(metadata_snapshot, commands, context);
}

void StorageObjectStorageCluster::checkAlterPartitionIsPossible(
    const PartitionCommands & commands,
    const StorageMetadataPtr & metadata_snapshot,
    const Settings & settings,
    ContextPtr context) const
{
    if (getClusterName(context).empty())
    {
        pure_storage->checkAlterPartitionIsPossible(commands, metadata_snapshot, settings, context);
        return;
    }
    IStorageCluster::checkAlterPartitionIsPossible(commands, metadata_snapshot, settings, context);
}

bool StorageObjectStorageCluster::optimize(
    const ASTPtr & query,
    const StorageMetadataPtr & metadata_snapshot,
    const ASTPtr & partition,
    bool final,
    bool deduplicate,
    const Names & deduplicate_by_columns,
    bool cleanup,
    ContextPtr context)
{
    if (getClusterName(context).empty())
        return pure_storage->optimize(query, metadata_snapshot, partition, final, deduplicate, deduplicate_by_columns, cleanup, context);
    return IStorageCluster::optimize(query, metadata_snapshot, partition, final, deduplicate, deduplicate_by_columns, cleanup, context);
}

QueryPipeline StorageObjectStorageCluster::updateLightweight(const MutationCommands & commands, ContextPtr context)
{
    if (getClusterName(context).empty())
        return pure_storage->updateLightweight(commands, context);
    return IStorageCluster::updateLightweight(commands, context);
}

void StorageObjectStorageCluster::mutate(const MutationCommands & commands, ContextPtr context)
{
    if (getClusterName(context).empty())
    {
        pure_storage->mutate(commands, context);
        return;
    }
    IStorageCluster::mutate(commands, context);
}

CancellationCode StorageObjectStorageCluster::killMutation(const String & mutation_id)
{
    if (pure_storage)
        return pure_storage->killMutation(mutation_id);
    return IStorageCluster::killMutation(mutation_id);
}

void StorageObjectStorageCluster::waitForMutation(const String & mutation_id, bool wait_for_another_mutation)
{
    if (pure_storage)
    {
        pure_storage->waitForMutation(mutation_id, wait_for_another_mutation);
        return;
    }
    IStorageCluster::waitForMutation(mutation_id, wait_for_another_mutation);
}

void StorageObjectStorageCluster::setMutationCSN(const String & mutation_id, UInt64 csn)
{
    if (pure_storage)
    {
        pure_storage->setMutationCSN(mutation_id, csn);
        return;
    }
    IStorageCluster::setMutationCSN(mutation_id, csn);
}

CancellationCode StorageObjectStorageCluster::killPartMoveToShard(const UUID & task_uuid)
{
    if (pure_storage)
        return pure_storage->killPartMoveToShard(task_uuid);
    return IStorageCluster::killPartMoveToShard(task_uuid);
}

void StorageObjectStorageCluster::startup()
{
    if (pure_storage)
    {
        pure_storage->startup();
        return;
    }
    IStorageCluster::startup();
}

void StorageObjectStorageCluster::shutdown(bool is_drop)
{
    if (pure_storage)
    {
        pure_storage->shutdown(is_drop);
        return;
    }
    IStorageCluster::shutdown(is_drop);
}

void StorageObjectStorageCluster::flushAndPrepareForShutdown()
{
    if (pure_storage)
    {
        pure_storage->flushAndPrepareForShutdown();
        return;
    }
    IStorageCluster::flushAndPrepareForShutdown();
}

ActionLock StorageObjectStorageCluster::getActionLock(StorageActionBlockType action_type)
{
    if (pure_storage)
        return pure_storage->getActionLock(action_type);
    return IStorageCluster::getActionLock(action_type);
}

void StorageObjectStorageCluster::onActionLockRemove(StorageActionBlockType action_type)
{
    if (pure_storage)
    {
        pure_storage->onActionLockRemove(action_type);
        return;
    }
    IStorageCluster::onActionLockRemove(action_type);
}

bool StorageObjectStorageCluster::supportsDelete() const
{
    if (pure_storage)
        return pure_storage->supportsDelete();
    return IStorageCluster::supportsDelete();
}

bool StorageObjectStorageCluster::supportsParallelInsert() const
{
    if (pure_storage)
        return pure_storage->supportsParallelInsert();
    return IStorageCluster::supportsParallelInsert();
}

bool StorageObjectStorageCluster::prefersLargeBlocks() const
{
    if (pure_storage)
        return pure_storage->prefersLargeBlocks();
    return IStorageCluster::prefersLargeBlocks();
}

bool StorageObjectStorageCluster::supportsPartitionBy() const
{
    if (pure_storage)
        return pure_storage->supportsPartitionBy();
    return IStorageCluster::supportsPartitionBy();
}

bool StorageObjectStorageCluster::supportsSubcolumns() const
{
    if (pure_storage)
        return pure_storage->supportsSubcolumns();
    return IStorageCluster::supportsSubcolumns();
}

bool StorageObjectStorageCluster::supportsTrivialCountOptimization(const StorageSnapshotPtr & snapshot, ContextPtr context) const
{
    if (pure_storage)
        return pure_storage->supportsTrivialCountOptimization(snapshot, context);
    return IStorageCluster::supportsTrivialCountOptimization(snapshot, context);
}

bool StorageObjectStorageCluster::supportsPrewhere() const
{
    if (pure_storage)
        return pure_storage->supportsPrewhere();
    return IStorageCluster::supportsPrewhere();
}

bool StorageObjectStorageCluster::canMoveConditionsToPrewhere() const
{
    if (pure_storage)
        return pure_storage->canMoveConditionsToPrewhere();
    return IStorageCluster::canMoveConditionsToPrewhere();
}

std::optional<NameSet> StorageObjectStorageCluster::supportedPrewhereColumns() const
{
    if (pure_storage)
        return pure_storage->supportedPrewhereColumns();
    return IStorageCluster::supportedPrewhereColumns();
}

IStorageCluster::ColumnSizeByName StorageObjectStorageCluster::getColumnSizes() const
{
    if (pure_storage)
        return pure_storage->getColumnSizes();
    return IStorageCluster::getColumnSizes();
}

bool StorageObjectStorageCluster::parallelizeOutputAfterReading(ContextPtr context) const
{
    if (pure_storage)
        return pure_storage->parallelizeOutputAfterReading(context);
    return IStorageCluster::parallelizeOutputAfterReading(context);
}

Pipe StorageObjectStorageCluster::executeCommand(const String & command_name, const ASTPtr & args, ContextPtr context)
{
    if (pure_storage)
        return pure_storage->executeCommand(command_name, args, context);
    return IStorageCluster::executeCommand(command_name, args, context);
}

bool StorageObjectStorageCluster::supportsImport(ContextPtr context) const
{
    if (pure_storage)
        return pure_storage->supportsImport(context);
    return IStorageCluster::supportsImport(context);
}

SinkToStoragePtr StorageObjectStorageCluster::import(
    const std::string & file_name,
    Block & block_with_partition_values,
    const std::function<void(const std::string &)> & new_file_path_callback,
    MergeTreePartExportFileAlreadyExistsPolicy file_already_exists_policy,
    std::size_t max_bytes_per_file,
    std::size_t max_rows_per_file,
    const std::optional<std::string> & iceberg_metadata_json_string,
    const std::optional<FormatSettings> & format_settings_,
    ContextPtr context)
{
    if (pure_storage)
        return pure_storage->import(
            file_name,
            block_with_partition_values,
            new_file_path_callback,
            file_already_exists_policy,
            max_bytes_per_file,
            max_rows_per_file,
            iceberg_metadata_json_string,
            format_settings_,
            context);
    return IStorageCluster::import(
        file_name,
        block_with_partition_values,
        new_file_path_callback,
        file_already_exists_policy,
        max_bytes_per_file,
        max_rows_per_file,
        iceberg_metadata_json_string,
        format_settings_,
        context);
}

IStorage::ExportPartitionCommitInfo StorageObjectStorageCluster::commitExportPartitionTransaction(
    const String & transaction_id,
    const String & partition_id,
    const Strings & exported_paths,
    const IcebergCommitExportPartitionArguments & iceberg_commit_export_partition_arguments,
    ContextPtr local_context)
{
    if (pure_storage)
    {
        return pure_storage->commitExportPartitionTransaction(
            transaction_id,
            partition_id,
            exported_paths,
            iceberg_commit_export_partition_arguments,
            local_context
        );
    }
    return IStorageCluster::commitExportPartitionTransaction(
        transaction_id,
        partition_id,
        exported_paths,
        iceberg_commit_export_partition_arguments,
        local_context
    );
}

}
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
