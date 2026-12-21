#include <Storages/ObjectStorage/DataLakes/Iceberg/SnapshotSummary.h>
#include <base/defines.h>
#include <DataTypes/DataTypeAggregateFunction.h>
#include <DataTypes/DataTypeString.h>
#include <base/sleep.h>
#include "config.h"

#if USE_AVRO

#include <algorithm>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <base/arithmeticOverflow.h>
#include <Columns/ColumnConst.h>
#include <Columns/ColumnSet.h>
#include <Core/UUID.h>
#include <DataTypes/DataTypeSet.h>
#include <DataTypes/DataTypesNumber.h>
#include <Formats/FormatFilterInfo.h>
#include <Formats/FormatParserSharedResources.h>
#include <Formats/ReadSchemaUtils.h>
#include <Functions/FunctionFactory.h>
#include <Functions/IFunctionAdaptors.h>
#include <Functions/tuple.h>
#include <Processors/Formats/ISchemaReader.h>
#include <Processors/Sources/SourceFromSingleChunk.h>
#include <Processors/Formats/Impl/ParquetV3BlockInputFormat.h>
#include <Processors/Transforms/FilterTransform.h>
#include <QueryPipeline/QueryPipelineBuilder.h>
#include <Storages/ObjectStorage/StorageObjectStorageConfiguration.h>
#include <fmt/format.h>
#include <Poco/JSON/Array.h>
#include <Poco/JSON/Object.h>
#include <Poco/JSON/Stringifier.h>
#include <Common/Exception.h>

#include <Interpreters/PreparedSets.h>
#include <Interpreters/castColumn.h>
#include <Storages/ObjectStorage/Utils.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/ExternalPathResolver.h>

#include <Core/ColumnsWithTypeAndName.h>
#include <Core/ServerSettings.h>
#include <Core/Settings.h>
#include <Core/NamesAndTypes.h>
#include <Databases/DataLake/Common.h>
#include <Databases/DataLake/ICatalog.h>
#include <Disks/DiskObjectStorage/ObjectStorages/StoredObject.h>
#include <Disks/DiskType.h>
#include <Formats/FormatFactory.h>
#include <IO/ReadBufferFromFileBase.h>
#include <IO/ReadBufferFromString.h>
#include <IO/ReadHelpers.h>
#include <Parsers/ASTLiteral.h>
#include <IO/VarInt.h>
#include <Interpreters/Context.h>
#include <Interpreters/formatWithPossiblyHidingSecrets.h>
#include <Interpreters/IcebergMetadataLog.h>
#include <Interpreters/StorageID.h>

#include <Storages/ObjectStorage/DataLakes/Common/Common.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/MetadataGenerator.h>
#include <Storages/ObjectStorage/StorageObjectStorageSource.h>
#include <IO/CompressedReadBufferWrapper.h>
#include <Interpreters/ExpressionActions.h>
#include <Storages/ObjectStorage/DataLakes/DataLakeStorageSettings.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergMetadataFilesCache.h>

#include <Disks/DiskObjectStorage/ObjectStorages/IObjectStorage.h>
#include <Storages/ColumnsDescription.h>
#include <Storages/ObjectStorage/DataLakes/Common/AvroForIcebergDeserializer.h>
#include <Interpreters/ProcessList.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/BinPackRewrite.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Constant.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/AddFilesExecute.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/ExpireSnapshotsExecute.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/RemoveOrphanFilesExecute.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergDataObjectInfo.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergIterator.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergMetadata.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergTableStateSnapshot.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergWrites.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/AlterDropPartitionExecutor.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/MetadataGenerator.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/ManifestFile.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Compaction.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/ManifestFilesPruning.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Mutations.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/PositionDeleteTransform.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Snapshot.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/SnapshotFilesTraversal.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/StatelessMetadataFileGetter.h>
#include <Common/FailPoint.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Utils.h>

#include <Storages/IStorage.h>
#include <Storages/PartitionCommands.h>
#include <Common/FieldVisitorToString.h>

#include <Common/ProfileEvents.h>
#include <Common/SharedLockGuard.h>
#include <Common/logger_useful.h>

#include <IO/WriteHelpers.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/SchemaProcessor.h>

namespace ProfileEvents
{
extern const Event IcebergIteratorInitializationMicroseconds;
extern const Event IcebergMetadataUpdateMicroseconds;
extern const Event IcebergTrivialCountOptimizationApplied;
}

namespace DB
{

namespace DataLakeStorageSetting
{
extern const DataLakeStorageSettingsString iceberg_metadata_file_path;
extern const DataLakeStorageSettingsString iceberg_metadata_table_uuid;
extern const DataLakeStorageSettingsUInt32 iceberg_metadata_async_prefetch_period_ms;
extern const DataLakeStorageSettingsBool iceberg_recent_metadata_file_by_last_updated_ms_field;
extern const DataLakeStorageSettingsBool iceberg_use_version_hint;
extern const DataLakeStorageSettingsNonZeroUInt64 iceberg_format_version;
}

namespace ErrorCodes
{
extern const int ACCESS_DENIED;
extern const int BAD_ARGUMENTS;
extern const int LOGICAL_ERROR;
extern const int NOT_IMPLEMENTED;
extern const int PATH_ACCESS_DENIED;
extern const int ICEBERG_SPECIFICATION_VIOLATION;
extern const int S3_ERROR;
extern const int TABLE_ALREADY_EXISTS;
extern const int SUPPORT_IS_DISABLED;
extern const int FILE_ALREADY_EXISTS;
extern const int METADATA_MISMATCH;
extern const int UNFINISHED;
extern const int INCORRECT_DATA;
extern const int FILE_DOESNT_EXIST;
extern const int LIMIT_EXCEEDED;
extern const int QUERY_WAS_CANCELLED;
}

namespace FailPoints
{
extern const char iceberg_metadata_prefetch_pause[];
}

namespace Setting
{
extern const SettingsNonZeroUInt64 max_block_size;
extern const SettingsUInt64 max_bytes_in_set;
extern const SettingsUInt64 max_rows_in_set;
extern const SettingsOverflowMode set_overflow_mode;
extern const SettingsInt64 iceberg_timestamp_ms;
extern const SettingsInt64 iceberg_snapshot_id;
extern const SettingsBool use_iceberg_metadata_files_cache;
extern const SettingsBool use_iceberg_partition_pruning;
extern const SettingsBool write_full_path_in_iceberg_metadata;
extern const SettingsBool use_roaring_bitmap_iceberg_positional_deletes;
extern const SettingsString iceberg_metadata_compression_method;
extern const SettingsBool allow_insert_into_iceberg;
extern const SettingsBool allow_experimental_iceberg_compaction;
extern const SettingsBool allow_experimental_geo_types_in_iceberg;
extern const SettingsUInt64 export_merge_tree_part_check_destination_schema_staleness_ms;
extern const SettingsBool allow_iceberg_remove_orphan_files;
extern const SettingsBool allow_experimental_expire_snapshots;
extern const SettingsBool allow_experimental_iceberg_add_files;
extern const SettingsSeconds lock_acquire_timeout;
extern const SettingsSeconds iceberg_compaction_delay_bias;
extern const SettingsSeconds iceberg_compaction_data_cleanup;
extern const SettingsBool allow_experimental_cleanup_old_data_files_compaction;
extern const SettingsUInt64 iceberg_insert_max_rows_in_data_file;
extern const SettingsUInt64 iceberg_insert_max_bytes_in_data_file;
extern const SettingsUInt64 iceberg_max_number_datafiles_to_compact;
extern const SettingsUInt64 iceberg_data_file_size_lower_threshold_compaction;
extern const SettingsUInt64 iceberg_data_file_size_upper_threshold_compaction;
extern const SettingsBool data_lake_delete_data_on_drop;
}

static constexpr size_t MAX_TRANSACTION_RETRIES = 100;

namespace
{
String dumpMetadataObjectToString(const Poco::JSON::Object::Ptr & metadata_object)
{
    return stringifyJSON(metadata_object);
}

/// Check if a previous attempt already committed this transaction the snapshot
/// (with our transaction_id embedded in its summary) is still present in the snapshots array
/// unless an external engine ran expireSnapshots in the meantime. If found, skip re-committing.
bool isExportPartitionTransactionAlreadyCommitted(const Poco::JSON::Object::Ptr & metadata, const String & transaction_id)
{
    const auto throw_error = [&](const std::string & missing_field_name)
    {
        throw Exception(
            ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION,
            "No {} found in metadata for iceberg file while trying to commit export partition transaction",
            missing_field_name);
    };

    const auto snapshots = metadata->getArray(Iceberg::f_snapshots);

    if (!snapshots)
    {
        throw_error(Iceberg::f_snapshots);
    }

    for (size_t i = 0; i < snapshots->size(); ++i)
    {
        const auto snap = snapshots->getObject(static_cast<UInt32>(i));
        const auto summary = snap->getObject(Iceberg::f_summary);

        if (!summary)
        {
            throw_error(Iceberg::f_summary);
        }

        if (summary->has(Iceberg::f_clickhouse_export_partition_transaction_id))
        {
            const auto tid = summary->getValue<String>(Iceberg::f_clickhouse_export_partition_transaction_id);

            if (tid == transaction_id)
            {
                return true;
            }
        }
    }

    return false;
}

void checkNoUInt64(const ColumnsDescription & columns)
{
    for (const auto & column : columns.getAllPhysical())
    {
        bool has_uint64 = column.type->getTypeId() == TypeIndex::UInt64;
        column.type->forEachChild([&](const IDataType & child) { has_uint64 |= child.getTypeId() == TypeIndex::UInt64; });
        if (has_uint64)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "Column {} of type {} cannot be stored in Iceberg: the widest Iceberg integer type is the signed 64-bit `long`, "
                "which cannot represent every UInt64 value. Use Int64 or Decimal(20, 0) instead",
                column.name, column.type->getName());
    }
}

}

using namespace Iceberg;

namespace
{
Iceberg::TableStateSnapshotPtr extractIcebergSnapshotIdFromMetadataObject(StorageMetadataPtr storage_metadata)
{
    if (!storage_metadata || !storage_metadata->datalake_table_state.has_value())
        return nullptr;
    chassert(std::holds_alternative<TableStateSnapshot>(storage_metadata->datalake_table_state.value()));
    return std::make_shared<TableStateSnapshot>(std::get<TableStateSnapshot>(storage_metadata->datalake_table_state.value()));
}

}

std::pair<Iceberg::PersistentTableComponents, Iceberg::MetadataFileWithInfo> IcebergMetadata::initializePersistentTableComponents(
    ObjectStoragePtr object_storage,
    StorageObjectStorageConfigurationPtr configuration,
    IcebergMetadataFilesCachePtr cache_ptr,
    ContextPtr context_,
    LoggerPtr log)
{
    const auto latest_metadata
        = getLatestOrExplicitMetadataFileAndVersion(object_storage, configuration->getPathForRead().path, configuration->getDataLakeSettings(), cache_ptr, context_, log.get(), std::nullopt, CompressionMethod::None, /* force_fetch_latest_metadata */ false);
    const auto & [metadata_version, metadata_file_path, compression_method] = latest_metadata;
    LOG_DEBUG(log, "Latest metadata file path is {}, version {}", metadata_file_path, metadata_version);

    /// A catalog (Iceberg REST) already knows the `table-uuid` from its `LoadTable` response. With it the
    /// metadata files cache can be keyed on this very first read, so opening a table whose metadata file is
    /// cached does not read the file again. Without it (a bare path, a version hint, a catalog that does not
    /// report it) the uuid can only be learned by reading the file, and the cache is filled afterwards.
    std::optional<String> known_table_uuid;
    if (!configuration->catalog_iceberg_table_uuid.empty())
        known_table_uuid = normalizeUuid(configuration->catalog_iceberg_table_uuid);

    Poco::JSON::Object::Ptr metadata_object;
    size_t metadata_json_size = 0;
    if (known_table_uuid)
    {
        metadata_object = getMetadataJSONObject(
            metadata_file_path, object_storage, cache_ptr, context_, log, compression_method, known_table_uuid);
    }
    else
    {
        auto metadata_json_str = readMetadataJSONString(metadata_file_path, object_storage, cache_ptr != nullptr, context_, log, compression_method);
        metadata_object = parseMetadataJSONString(metadata_json_str);
        metadata_json_size = metadata_json_str.size();
    }
    Int32 format_version = metadata_object->getValue<Int32>(f_format_version);
    String table_location = metadata_object->getValue<String>(f_location);
    std::optional<String> table_uuid = std::nullopt;
    if (metadata_object->has(Iceberg::f_table_uuid))
    {
        table_uuid = normalizeUuid(metadata_object->getValue<String>(f_table_uuid));
    }
    else
    {
        if (format_version >= 2)
        {
            throw Exception(
                ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION,
                "Iceberg table metadata file '{}' doesn't contain required field '{}'",
                metadata_file_path,
                Iceberg::f_table_uuid);
        }
    }
    /// `table-uuid` is optional in a format version 1 metadata file. A file without it cannot contradict the
    /// catalog, and such a table is opened with `table_uuid` empty exactly as it is without a catalog uuid.
    if (known_table_uuid && table_uuid && *known_table_uuid != *table_uuid)
        throw Exception(
            ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION,
            "Iceberg table-uuid '{}' returned by the catalog doesn't match the one in metadata file '{}': '{}'",
            *known_table_uuid,
            metadata_file_path,
            *table_uuid);
    /// With a known uuid `getMetadataJSONObject` has already stored the entry.
    if (cache_ptr && table_uuid && !known_table_uuid)
        cache_ptr->getOrSetTableMetadata(
            IcebergMetadataFilesCache::getKey(*object_storage, *table_uuid, metadata_file_path),
            [&]() { return std::make_shared<IcebergMetadataFilesCacheCell>(metadata_object, metadata_json_size); });
    auto table_path = configuration->getPathForRead().path;
    auto root_derivation = IcebergPathResolver::deriveTableRoot(table_location, table_path, metadata_file_path);
    PersistentTableComponents persistent_components{
        .schema_processor = std::make_shared<IcebergSchemaProcessor>(
            context_,
            context_->getSettingsRef()[Setting::allow_experimental_geo_types_in_iceberg],
            getTableAllowAggregateFunctionStates(configuration->getDataLakeSettings(), context_)),
        .metadata_cache = cache_ptr,
        .format_version = format_version,
        .table_location = table_location,
        .metadata_compression_method = compression_method,
        .table_path = table_path,
        .table_uuid = table_uuid,
        .path_resolver = IcebergPathResolver(
            table_location, root_derivation.table_root, configuration->getTypeName(), configuration->getNamespace()),
        .table_root_was_derived = root_derivation.relation == IcebergPathResolver::RootRelation::AdoptedDescendant,
        .common_namespace = configuration->getNamespace(),
    };
    return {std::move(persistent_components), latest_metadata};
}

void IcebergMetadata::update(const ContextPtr &)
{
    std::lock_guard lock(cached_latest_metadata_mutex);
    cached_latest_metadata.reset();
}

Iceberg::MetadataFileWithInfo IcebergMetadata::fetchLatestMetadata(const ContextPtr & context, bool force_fetch_latest_metadata) const
{
    return getLatestOrExplicitMetadataFileAndVersion(
        object_storage,
        persistent_components.table_path,
        data_lake_settings,
        persistent_components.metadata_cache,
        context,
        log.get(),
        persistent_components.table_uuid,
        persistent_components.metadata_compression_method,
        force_fetch_latest_metadata);
}

std::pair<IcebergDataSnapshotPtr, TableStateSnapshot> IcebergMetadata::getRelevantState(
    const ContextPtr & context, bool force_fetch_latest_metadata, SchemaParsing schema_parsing) const
{
    if (!force_fetch_latest_metadata && !data_lake_settings[DataLakeStorageSetting::iceberg_metadata_file_path].changed)
    {
        std::optional<Iceberg::MetadataFileWithInfo> latest_metadata;
        {
            std::lock_guard lock(cached_latest_metadata_mutex);
            latest_metadata = cached_latest_metadata;
        }
        if (latest_metadata)
            return getState(context, latest_metadata->path, latest_metadata->version, schema_parsing);
    }

    const auto latest_metadata = fetchLatestMetadata(context, force_fetch_latest_metadata);
    return getState(context, latest_metadata.path, latest_metadata.version, schema_parsing);
}

IcebergMetadata::IcebergMetadata(
    ObjectStoragePtr object_storage_,
    StorageObjectStorageConfigurationPtr configuration_,
    Iceberg::PersistentTableComponents && persistent_components_,
    ContextPtr context_,
    std::optional<Iceberg::MetadataFileWithInfo> cached_latest_metadata_)
    : log(getLogger("IcebergMetadata"))
    , object_storage(std::move(object_storage_))
    , external_storages(std::make_shared<ExternalStorageCache>())
    , persistent_components(std::move(persistent_components_))
    , data_lake_settings(configuration_->getDataLakeSettings())
    , write_format(configuration_->getFormat())
    , cached_latest_metadata(std::move(cached_latest_metadata_))
{
    /// TODO: for now it's okay to start/stop the task via constructor/destructor. Once refactored, we'd need to plumb startup/shutdown and schedule the task from there
    if (persistent_components.metadata_cache && data_lake_settings[DataLakeStorageSetting::iceberg_metadata_async_prefetch_period_ms] != 0)
    {
        background_metadata_prefetch_task = context_->getIcebergSchedulePool()->createTask(
            StorageID("", persistent_components.table_uuid ? *persistent_components.table_uuid : persistent_components.table_path),
            "backgroundMetadataPrefetcherThread",
            [this]
            {
                this->backgroundMetadataPrefetcherThread();
            }
        );
        background_metadata_prefetch_task->activateAndSchedule();
    }
}

IcebergMetadata::~IcebergMetadata()
{
    if (background_metadata_prefetch_task)
        background_metadata_prefetch_task->deactivate();
}

void IcebergMetadata::backgroundMetadataPrefetcherThread()
{
    size_t interval = data_lake_settings[DataLakeStorageSetting::iceberg_metadata_async_prefetch_period_ms];
    SCOPE_EXIT({
        background_metadata_prefetch_task->scheduleAfter(interval);
    });

    try
    {
        /// Lets a test hold the refresher before it reads the latest metadata
        FailPointInjection::pauseFailPoint(FailPoints::iceberg_metadata_prefetch_pause);

        if (!Context::getGlobalContextInstance())
        {
            /// Should never happen, but if seen, this is clear indicator that the task should be started/stopped via startup/shutdown mechanism (check TODOs above)
            LOG_DEBUG(log, "backgroundMetadataPrefetcherThread: no global context - skipping");
            return;
        }

        Stopwatch watch;

        /// TODO: also we'd want to run all these download operations as separate scheduled tasks - to parallelize it and
        ///       to prevent running a heavy multi-step operation as: IO > deserialization > parsing > IO > deserialization > parsing > ...
        ///       We'll be able to achieve that after getting asyncIterator refactoring

        /// first, we fetch the latest metadata version and cache it;
        /// as a part of the same method, we download metadata.json of the latest metadata version
        /// and after parsing it, we fetch manifest lists, parse and cache them
        ///
        /// Schema parsing depends on query settings, which a background prefetch has no authority to apply.
        auto ctx = Context::createCopy(Context::getGlobalContextInstance());
        auto [actual_data_snapshot, actual_table_state_snapshot] = getRelevantState(ctx, true, SchemaParsing::Skip);
        if (actual_data_snapshot)
        {
            for (const auto & entry : actual_data_snapshot->manifest_list_entries)
            {
                /// second, we fetch, parse and cache each manifest file
                auto manifest_file_ptr = Iceberg::getManifestFile(
                    object_storage, persistent_components, ctx, log,
                    entry.manifest_file_path,
                    *external_storages);
            }
        }

        LOG_TRACE(log, "backgroundMetadataPrefetcherThread: interval={} prefetch_time_ms={} table_path={}/{} latest_metadata={}/{}",
                 interval,
                 watch.elapsedMilliseconds(),
                 persistent_components.table_path,
                 persistent_components.table_uuid ? *(persistent_components.table_uuid) : "no_uuid",
                 actual_table_state_snapshot.metadata_version,
                 actual_table_state_snapshot.metadata_file_path);
    }
    catch (...)
    {
        DB::tryLogCurrentException(log);
    }
}

Int32 IcebergMetadata::parseTableSchema(
    const Poco::JSON::Object::Ptr & metadata_object,
    IcebergSchemaProcessor & schema_processor,
    ContextPtr context_,
    LoggerPtr metadata_logger,
    SchemaParsing schema_parsing)
{
    const auto format_version = metadata_object->getValue<Int32>(f_format_version);

    if (metadata_object->has(f_last_column_id) && !metadata_object->isNull(f_last_column_id))
        schema_processor.updateLastColumnId(metadata_object->getValue<Int32>(f_last_column_id));

    auto add_schema = [&](const Poco::JSON::Object::Ptr & schema)
    {
        if (schema_parsing == SchemaParsing::Parse)
            schema_processor.addIcebergTableSchema(
                schema, context_, getClickHouseTypeAnnotations(metadata_object, schema->getValue<Int32>(f_schema_id)));
    };

    /// v2 and v3 (and later) store schemas in the `schemas` array. Only v1 has a top-level `schema`.
    /// Using the v1 parser first for v3 looks like a spec violation and logs a false warning.
    if (format_version >= 2)
    {
        auto [schema, current_schema_id] = parseTableSchemaV2Method(metadata_object);
        add_schema(schema);
        return current_schema_id;
    }
    else
    {
        try
        {
            auto [schema, current_schema_id] = parseTableSchemaV1Method(metadata_object);
            add_schema(schema);
            return current_schema_id;
        }
        catch (const Exception & first_error)
        {
            if (first_error.code() != ErrorCodes::BAD_ARGUMENTS)
                throw;
            try
            {
                auto [schema, current_schema_id] = parseTableSchemaV2Method(metadata_object);
                add_schema(schema);
                LOG_WARNING(
                    metadata_logger,
                    "Iceberg table schema was parsed using v2 specification, but it was impossible to parse it using v1 "
                    "specification. Be "
                    "aware that you Iceberg writing engine violates Iceberg specification. Error during parsing {}",
                    first_error.displayText());
                return current_schema_id;
            }
            catch (const Exception & second_error)
            {
                if (first_error.code() != ErrorCodes::BAD_ARGUMENTS)
                    throw;
                throw Exception(
                    ErrorCodes::BAD_ARGUMENTS,
                    "Cannot parse Iceberg table schema both with v1 and v2 methods. Old method error: {}. New method error: {}",
                    first_error.displayText(),
                    second_error.displayText());
            }
        }
    }
}

static Poco::JSON::Object::Ptr traverseMetadataAndFindNecessarySnapshotObject(
    Poco::JSON::Object::Ptr metadata_object,
    Int64 snapshot_id,
    IcebergSchemaProcessorPtr schema_processor,
    ContextPtr local_context,
    IcebergMetadata::SchemaParsing schema_parsing)
{
    if (!metadata_object->has(f_snapshots))
        throw Exception(ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION, "No snapshot set found in metadata for iceberg file");
    if (metadata_object->has(f_last_column_id) && !metadata_object->isNull(f_last_column_id))
        schema_processor->updateLastColumnId(metadata_object->getValue<Int32>(f_last_column_id));
    if (schema_parsing == IcebergMetadata::SchemaParsing::Parse)
        addIcebergTableSchemasFromMetadata(metadata_object, *schema_processor, local_context);
    Poco::JSON::Object::Ptr current_snapshot = nullptr;
    auto snapshots = metadata_object->get(f_snapshots).extract<Poco::JSON::Array::Ptr>();
    for (size_t i = 0; i < snapshots->size(); ++i)
    {
        const auto snapshot = snapshots->getObject(static_cast<UInt32>(i));
        auto current_snapshot_id = snapshot->getValue<Int64>(f_metadata_snapshot_id);
        auto current_schema_id = snapshot->getValue<Int32>(f_schema_id);
        schema_processor->registerSnapshotWithSchemaId(current_snapshot_id, current_schema_id);
        if (snapshot->getValue<Int64>(f_metadata_snapshot_id) == snapshot_id)
        {
            current_snapshot = snapshot;
        }
    }
    return current_snapshot;
}

IcebergDataSnapshotPtr IcebergMetadata::createIcebergDataSnapshotFromSnapshotJSON(
    Poco::JSON::Object::Ptr metadata_object, Poco::JSON::Object::Ptr snapshot_object, Int64 snapshot_id, ContextPtr local_context) const
{
    if (!snapshot_object->has(f_manifest_list))
        throw Exception(
            ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION,
            "Snapshot object doesn't contain a manifest list path for snapshot with id `{}`",
            snapshot_id);
    IcebergPathFromMetadata manifest_list_file_path = IcebergPathFromMetadata::deserialize(snapshot_object->getValue<String>(f_manifest_list));
    std::optional<size_t> total_rows;
    std::optional<size_t> total_bytes;
    std::optional<size_t> total_position_deletes;
    std::optional<size_t> total_equality_deletes;

    if (snapshot_object->has(f_summary))
    {
        auto summary_object = snapshot_object->get(f_summary).extract<Poco::JSON::Object::Ptr>();
        if (summary_object->has(f_total_records))
            total_rows = summary_object->getValue<Int64>(f_total_records);

        if (summary_object->has(f_total_files_size))
            total_bytes = summary_object->getValue<Int64>(f_total_files_size);

        if (summary_object->has(f_total_position_deletes))
        {
            total_position_deletes = summary_object->getValue<Int64>(f_total_position_deletes);
        }

        if (summary_object->has(f_total_equality_deletes))
            total_equality_deletes = summary_object->getValue<Int64>(f_total_equality_deletes);
    }

    if (!snapshot_object->has(f_schema_id))
        throw Exception(ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION, "No schema id found for snapshot id `{}`", snapshot_id);
    Int32 schema_id = snapshot_object->getValue<Int32>(f_schema_id);

    auto data_snapshot = std::make_shared<IcebergDataSnapshot>(
        getManifestList(object_storage, persistent_components, local_context, manifest_list_file_path, log, *external_storages),
        snapshot_id,
        schema_id,
        total_rows,
        total_bytes,
        total_position_deletes,
        total_equality_deletes,
        /* partition_key */ std::nullopt,
        /* sorting_key */ std::nullopt,
        metadata_object->has(f_partition_specs) ? metadata_object->get(f_partition_specs).extract<Poco::JSON::Array::Ptr>() : nullptr);
    data_snapshot->name_mapping = getMetadataNameMapping(metadata_object);
    if (data_snapshot->name_mapping)
        data_snapshot->name_mapping_schema_id
            = parseTableSchema(metadata_object, *persistent_components.schema_processor, local_context, log, SchemaParsing::Skip);
    return data_snapshot;
}

IcebergDataSnapshotPtr IcebergMetadata::getIcebergDataSnapshot(
    Poco::JSON::Object::Ptr metadata_object, Int64 snapshot_id, ContextPtr local_context, SchemaParsing schema_parsing) const
{
    auto object = traverseMetadataAndFindNecessarySnapshotObject(
        metadata_object,
        snapshot_id,
        persistent_components.schema_processor,
        local_context,
        schema_parsing);
    if (!object)
        throw Exception(ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION, "No snapshot found for id `{}`", snapshot_id);

    return createIcebergDataSnapshotFromSnapshotJSON(metadata_object, object, snapshot_id, local_context);
}

bool IcebergMetadata::optimize(
    [[maybe_unused]] const StorageMetadataPtr & metadata_snapshot,
    [[maybe_unused]] ContextPtr context,
    [[maybe_unused]] const std::optional<FormatSettings> & format_settings,
    [[maybe_unused]] std::shared_ptr<DataLake::ICatalog> catalog,
    [[maybe_unused]] const StorageID & storage_id)
{
    checkTableRootIsQueriedPath("OPTIMIZE");

#if CLICKHOUSE_CLOUD
    if (!compaction_enabled)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS, "Enable `allow_experimental_iceberg_compaction` setting to call OPTIMIZE for Iceberg tables.");

    if (!iceberg_compaction_metadata_generator)
        throw Exception(
            ErrorCodes::LOGICAL_ERROR, "Background compaction is not initialized. This is a bug.");

    iceberg_compaction_metadata_generator->waitUntilUpdated();
    return true;
#else
    if (!context->getSettingsRef()[Setting::allow_experimental_iceberg_compaction])
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS, "Enable 'allow_experimental_iceberg_compaction' setting to call optimize for iceberg tables.");

    /// Format version 3 requires row lineage to be carried into rewritten files, which neither
    /// compaction path does yet. The cached version may be stale, so both paths check the latest
    /// metadata again; this only rejects early.
    if (persistent_components.format_version != 2)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "OPTIMIZE TABLE is supported only for Iceberg format_version 2, got {}",
            persistent_components.format_version);

    auto invalidate_metadata_cache = [&]()
    {
        if (persistent_components.metadata_cache)
        {
            persistent_components.metadata_cache->remove(persistent_components.table_path);
            if (persistent_components.table_uuid)
                persistent_components.metadata_cache->remove(*persistent_components.table_uuid);
        }
    };

    /// Bin-packing never rewrites a file a position delete applies to, so it cannot remove them.
    if (Iceberg::hasLivePositionDeletes(
            persistent_components, object_storage, *external_storages, data_lake_settings, context, catalog, storage_id))
    {
        LOG_INFO(log, "Table has live position delete files, applying them with a full compaction");
        compactIcebergTable(
            getHistory(context),
            persistent_components,
            object_storage,
            external_storages,
            data_lake_settings,
            format_settings,
            std::make_shared<const Block>(metadata_snapshot->getSampleBlock()),
            context,
            write_format);
        invalidate_metadata_cache();
        return true;
    }

    /// Each attempt rewrites data files, so a conflict is retried only a few times.
    static constexpr size_t MAX_BIN_PACK_RETRIES = 5;

    for (size_t attempt = 0; attempt < MAX_BIN_PACK_RETRIES; ++attempt)
    {
        if (auto elem = context->getProcessListElement(); elem && elem->isKilled())
            throw Exception(ErrorCodes::QUERY_WAS_CANCELLED, "OPTIMIZE TABLE cancelled during bin-pack retry loop");

        if (attempt > 0)
            LOG_INFO(log, "Retrying bin-pack compaction (attempt {}/{})", attempt + 1, MAX_BIN_PACK_RETRIES);

        const auto result = Iceberg::executeBinPackCompaction(
            persistent_components,
            object_storage,
            *external_storages,
            data_lake_settings,
            context,
            write_format,
            format_settings,
            catalog,
            storage_id);

        if (result == Iceberg::BinPackCommitResult::Committed)
        {
            invalidate_metadata_cache();
            return true;
        }
    }

    throw Exception(ErrorCodes::LIMIT_EXCEEDED,
        "Bin-pack compaction did not commit after {} attempts because of concurrent modifications", MAX_BIN_PACK_RETRIES);
#endif
}

bool IcebergMetadata::optimizeManifestFiles(
       const StorageMetadataPtr & metadata_snapshot,
       ContextPtr context,
       std::shared_ptr<DataLake::ICatalog> catalog,
       const StorageID & storage_id)
{
    checkTableRootIsQueriedPath("OPTIMIZE TABLE ... MANIFEST");

    if (context->getSettingsRef()[Setting::allow_experimental_iceberg_compaction])
    {
        /// Reject manifest compaction on format-version 3: the writer does not yet round-trip the row-lineage `first_row_id`, so a rewrite would drop row ids (fail-close).
        if (persistent_components.format_version >= 3)
            throw Exception(
                ErrorCodes::NOT_IMPLEMENTED,
                "OPTIMIZE TABLE ... MANIFEST is not yet supported for Iceberg format-version 3: "
                "row-lineage 'first_row_id' round-trip is not implemented");

        const auto sample_block = std::make_shared<const Block>(metadata_snapshot->getSampleBlock());

        // Perform manifest-only compaction using the current snapshot from the metadata file
        compactIcebergManifests(
            persistent_components,
            object_storage,
            data_lake_settings,
            sample_block,
            context,
            write_format,
            catalog,
            storage_id,
            *external_storages);

        return true;
    }
    else
    {
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS, "Enable 'allow_experimental_iceberg_compaction' setting to call OPTIMIZE TABLE ... MANIFEST for iceberg tables.");
    }
}

std::pair<IcebergDataSnapshotPtr, Int32>
IcebergMetadata::getStateImpl(const ContextPtr & local_context, Poco::JSON::Object::Ptr metadata_object, SchemaParsing schema_parsing) const
{
    std::optional<String> manifest_list_file;

    bool timestamp_changed = local_context->getSettingsRef()[Setting::iceberg_timestamp_ms].changed;
    bool snapshot_id_changed = local_context->getSettingsRef()[Setting::iceberg_snapshot_id].changed;
    if (timestamp_changed && snapshot_id_changed)
    {
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "Time travel with timestamp and snapshot id for iceberg table by path {} cannot be changed simultaneously",
            persistent_components.table_path);
    }
    if (timestamp_changed)
    {
        if (!metadata_object->has(f_snapshot_log))
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "No snapshot log found in metadata for iceberg table {} so it is impossible to get relevant snapshot id using timestamp",
                persistent_components.table_path);
        std::optional<Int64> current_snapshot_id = std::nullopt;
        {
            Int64 closest_timestamp = 0;
            Int64 query_timestamp = local_context->getSettingsRef()[Setting::iceberg_timestamp_ms];
            auto snapshot_log = metadata_object->get(f_snapshot_log).extract<Poco::JSON::Array::Ptr>();
            for (size_t i = 0; i < snapshot_log->size(); ++i)
            {
                const auto snapshot = snapshot_log->getObject(static_cast<UInt32>(i));
                Int64 snapshot_timestamp = snapshot->getValue<Int64>(f_timestamp_ms);
                if (snapshot_timestamp <= query_timestamp && snapshot_timestamp > closest_timestamp)
                {
                    closest_timestamp = snapshot_timestamp;
                    current_snapshot_id = snapshot->getValue<Int64>(f_metadata_snapshot_id);
                }
            }
        }
        if (!current_snapshot_id)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "No snapshot found in snapshot log before requested timestamp for iceberg table {}",
                persistent_components.table_path);
        auto data_snapshot = getIcebergDataSnapshot(metadata_object, *current_snapshot_id, local_context, schema_parsing);
        return {data_snapshot, static_cast<Int32>(data_snapshot->schema_id_on_snapshot_commit)};
    }
    else if (snapshot_id_changed)
    {
        Int64 current_snapshot_id = local_context->getSettingsRef()[Setting::iceberg_snapshot_id];
        auto data_snapshot = getIcebergDataSnapshot(metadata_object, current_snapshot_id, local_context, schema_parsing);
        return {data_snapshot, static_cast<Int32>(data_snapshot->schema_id_on_snapshot_commit)};
    }
    else
    {
        auto schema_id = parseTableSchema(metadata_object, *persistent_components.schema_processor, local_context, log, schema_parsing);
        if (!metadata_object->has(f_current_snapshot_id))
        {
            return {nullptr, schema_id};
        }
        Int64 current_snapshot_id = metadata_object->isNull(f_current_snapshot_id)
            ? -1
            : metadata_object->getValue<Int64>(f_current_snapshot_id);
        if (current_snapshot_id < 0)
        {
            return {nullptr, schema_id};
        }
        auto data_snapshot = getIcebergDataSnapshot(metadata_object, current_snapshot_id, local_context, schema_parsing);
        return {data_snapshot, schema_id};
    }
}

std::pair<IcebergDataSnapshotPtr, TableStateSnapshot>
IcebergMetadata::getState(
    const ContextPtr & local_context, const String & metadata_path, Int32 metadata_version, SchemaParsing schema_parsing) const
{
    IcebergDataSnapshotPtr data_snapshot;
    TableStateSnapshot table_state_snapshot;
    auto metadata_object = getMetadataJSONObject(
        metadata_path, object_storage, persistent_components.metadata_cache, local_context, log, persistent_components.metadata_compression_method, persistent_components.table_uuid);

    auto dump_metadata = [&]()->String { return dumpMetadataObjectToString(metadata_object); };
    insertRowToLogTable(
        local_context,
        dump_metadata,
        DB::IcebergMetadataLogLevel::Metadata,
        persistent_components.path_resolver.getTableRoot(),
        Iceberg::IcebergPathFromMetadata::deserialize(metadata_path),
        std::nullopt,
        std::nullopt);

    std::tie(data_snapshot, table_state_snapshot.schema_id) = getStateImpl(local_context, metadata_object, schema_parsing);
    table_state_snapshot.snapshot_id = data_snapshot ? std::optional{data_snapshot->snapshot_id} : std::nullopt;
    table_state_snapshot.metadata_version = metadata_version;
    table_state_snapshot.metadata_file_path = metadata_path;
    return {data_snapshot, table_state_snapshot};
}

Iceberg::MetadataNameMappingPtr IcebergMetadata::getNameMappingOfObject(const IcebergDataObjectInfo & object_info)
{
    /// Set by `IcebergIterator`, or from the read task on a replica of a cluster function. The mapping of the table,
    /// which the latest metadata has, could be another one than that of the metadata version the query reads.
    if (!object_info.name_mapping.has_value())
        throw Exception(
            ErrorCodes::LOGICAL_ERROR, "The name mapping of the Iceberg data file {} is unknown", object_info.getPath());
    return *object_info.name_mapping;
}

Int32 IcebergMetadata::getReadSchemaId(const IcebergDataObjectInfo & object_info) const
{
    /// The field ids of the name mapping are those of the current schema, and a file without field ids does not have the
    /// schema it was registered with (e.g. by `add_files`): a dropped and re-added column has a new field id, and a name can
    /// move to another column. So a Parquet file of a table with a name mapping is read with the schema of the query, like
    /// iceberg-java projects every file to the read schema by field id. Other formats do not use the name mapping.
    if (object_info.info.underlying_format_read_schema_id != object_info.info.schema_id_relevant_to_iterator
        && object_info.getFileFormat().has_value() && Poco::toLower(*object_info.getFileFormat()) == "parquet"
        && getNameMappingOfObject(object_info))
        return object_info.info.schema_id_relevant_to_iterator;
    return object_info.info.underlying_format_read_schema_id;
}

std::shared_ptr<NamesAndTypesList> IcebergMetadata::getInitialSchemaByPath(ContextPtr, ObjectInfoPtr object_info) const
{
    IcebergDataObjectInfo * iceberg_object_info = dynamic_cast<IcebergDataObjectInfo *>(object_info.get());
    if (!iceberg_object_info)
        return nullptr;
    /// if we need schema evolution or have equality deletes files, we need to read all the columns.
    return (iceberg_object_info->info.underlying_format_read_schema_id != iceberg_object_info->info.schema_id_relevant_to_iterator
            || (!iceberg_object_info->info.equality_deletes_objects.empty()))
        ? persistent_components.schema_processor->getClickHouseTableSchemaById(getReadSchemaId(*iceberg_object_info))
        : nullptr;
}

std::shared_ptr<const ActionsDAG> IcebergMetadata::getSchemaTransformer(ContextPtr context_, ObjectInfoPtr object_info) const
{
    IcebergDataObjectInfo * iceberg_object_info = dynamic_cast<IcebergDataObjectInfo *>(object_info.get());
    if (!iceberg_object_info)
        return nullptr;
    const Int32 read_schema_id = getReadSchemaId(*iceberg_object_info);
    return (read_schema_id != iceberg_object_info->info.schema_id_relevant_to_iterator)
        ? persistent_components.schema_processor->getSchemaTransformationDagByIds(
              context_,
              read_schema_id,
              iceberg_object_info->info.schema_id_relevant_to_iterator)
        : nullptr;
}

void IcebergMetadata::mutate(
    const MutationCommands & commands,
    StoragePtr storage_ptr,
    ContextPtr context,
    const StorageID & storage_id,
    StorageMetadataPtr metadata_snapshot,
    std::shared_ptr<DataLake::ICatalog> catalog,
    const std::optional<FormatSettings> & format_settings)
{
    if (!context->getSettingsRef()[Setting::allow_insert_into_iceberg].value)
    {
        throw Exception(
            ErrorCodes::SUPPORT_IS_DISABLED,
            "Iceberg mutations is experimental. "
            "To allow its usage, enable setting allow_insert_into_iceberg");
    }

    /// The per-data-file Parquet validation now lives inside `DB::Iceberg::mutate`'s
    /// retry loop, bound to the metadata version actually being mutated. That closes
    /// the TOCTOU gap a pre-check here would leave for concurrent writers committing
    /// non-Parquet data files between the check and the write.

    DB::Iceberg::mutate(
        commands,
        context,
        storage_ptr,
        metadata_snapshot,
        storage_id,
        object_storage,
        *external_storages,
        data_lake_settings,
        persistent_components,
        write_format,
        format_settings,
        catalog);
}

void IcebergMetadata::checkTableRootIsQueriedPath(std::string_view operation) const
{
    if (!persistent_components.table_root_was_derived)
        return;

    throw Exception(
        ErrorCodes::NOT_IMPLEMENTED,
        "{} is not supported for an Iceberg table whose directory '{}' is below the queried path '{}'. "
        "Query the table directory itself instead of naming a deeper metadata file with the "
        "iceberg_metadata_file_path setting.",
        operation,
        persistent_components.path_resolver.getTableRoot(),
        persistent_components.table_path);
}

void IcebergMetadata::truncate(ContextPtr context, std::shared_ptr<DataLake::ICatalog> catalog, const StorageID & storage_id)
{
    if (!context->getSettingsRef()[Setting::allow_insert_into_iceberg].value)
        throw Exception(
            ErrorCodes::SUPPORT_IS_DISABLED,
            "Iceberg truncate requires the allow_insert_into_iceberg setting to be enabled.");

    auto [actual_data_snapshot, actual_table_state_snapshot] = getRelevantState(context);
    auto metadata_object = deepCopy(getMetadataJSONObject(
        actual_table_state_snapshot.metadata_file_path,
        object_storage,
        persistent_components.metadata_cache,
        context,
        log,
        persistent_components.metadata_compression_method,
        persistent_components.table_uuid));

    // Use -1 as the Iceberg spec sentinel for "no parent snapshot"
    // (distinct from snapshot ID 0 which is a valid snapshot).
    Int64 parent_snapshot_id = actual_table_state_snapshot.snapshot_id.value_or(-1);

    // On antalya-26.6 all metadata paths flow through the table's IcebergPathResolver:
    // FileNamesGenerator produces IcebergPathFromMetadata values (relative to the table
    // location), and resolver.resolve() / resolveForCatalog() turn those into the storage
    // path for I/O and the fully-qualified path the catalog expects. This mirrors the
    // write path in IcebergStorageSink (see IcebergWrites.cpp) so transactional (REST) and
    // non-transactional catalogs are handled uniformly.
    const auto & resolver = persistent_components.path_resolver;

    bool is_transactional = (catalog != nullptr && catalog->isTransactional());

    FileNamesGenerator filename_generator(
        resolver.getTableLocation(),
        is_transactional,
        persistent_components.metadata_compression_method,
        write_format);

    Int32 new_metadata_version = actual_table_state_snapshot.metadata_version + 1;
    filename_generator.setVersion(new_metadata_version);

    auto metadata_info = filename_generator.generateMetadataPathWithInfo();

    auto [new_snapshot, manifest_list_path] = MetadataGenerator(metadata_object).generateNextMetadata(
        filename_generator, resolver.reverseResolve(actual_table_state_snapshot.metadata_file_path), parent_snapshot_id,
        /* added_files */ 0, /* added_records */ 0, /* added_files_size */ 0,
        /* num_partitions */ 0, /* added_delete_files */ 0, /* num_deleted_rows */ 0,
        std::nullopt, std::nullopt, MetadataGenerator::SnapshotOperation::Append, /*is_truncate=*/true);

    auto storage_manifest_list_name = resolver.resolve(manifest_list_path);

    auto write_settings = context->getWriteSettings();
    auto buf = object_storage->writeObject(
        StoredObject(storage_manifest_list_name),
        WriteMode::Rewrite, std::nullopt,
        DBMS_DEFAULT_BUFFER_SIZE, write_settings);

    // Truncate writes a metadata-only overwrite snapshot: an empty manifest list
    // (no manifest entries, no sizes) that supersedes all previous snapshots.
    generateManifestList(resolver, metadata_object, object_storage, *external_storages,
        context, {}, new_snapshot, {}, *buf, Iceberg::FileContentType::DATA, /*use_previous_snapshots=*/false);
    buf->finalize();

    String metadata_content = dumpMetadataObjectToString(metadata_object);
    writeMessageToFile(metadata_content, resolver.resolve(metadata_info.path), object_storage,
        context, "*", "", persistent_components.metadata_compression_method);

    if (catalog)
    {
        String catalog_filename = resolver.resolveForCatalog(metadata_info.path);

        const auto & [namespace_name, table_name] = DataLake::parseTableName(storage_id.getTableName());
        if (!catalog->updateMetadata(namespace_name, table_name, catalog_filename, new_snapshot, context->getForwardedAuthToken()))
            throw Exception(ErrorCodes::INCORRECT_DATA,
                "Failed to commit Iceberg truncate update to catalog.");
    }
}

void IcebergMetadata::checkMutationIsPossible(const MutationCommands & commands)
{
    checkTableRootIsQueriedPath("Mutation");

    if (commands.size() > 1)
        throw Exception(ErrorCodes::NOT_IMPLEMENTED, "Iceberg does not support multiple mutation commands in a single ALTER");

    for (const auto & command : commands)
        if (command.type != MutationCommand::DELETE && command.type != MutationCommand::UPDATE)
            throw Exception(ErrorCodes::NOT_IMPLEMENTED, "Iceberg supports only DELETE and UPDATE mutations");

    Iceberg::validateMutationWriteFormat(write_format);
}

void IcebergMetadata::checkAlterIsPossible(const AlterCommands & commands)
{
    checkTableRootIsQueriedPath("ALTER");

    for (const auto & command : commands)
    {
        if (command.type != AlterCommand::Type::ADD_COLUMN && command.type != AlterCommand::Type::DROP_COLUMN
            && command.type != AlterCommand::Type::MODIFY_COLUMN && command.type != AlterCommand::Type::RENAME_COLUMN)
            throw Exception(ErrorCodes::NOT_IMPLEMENTED, "Alter of type '{}' is not supported by Iceberg storage", command.type);

        if (command.type == AlterCommand::Type::MODIFY_COLUMN && command.to_remove != AlterCommand::RemoveProperty::NO_PROPERTY)
            throw Exception(
                ErrorCodes::NOT_IMPLEMENTED,
                "Removing column property '{}' from column '{}' is not supported by Iceberg storage", command.to_remove, command.column_name);

        if (command.type == AlterCommand::Type::ADD_COLUMN || command.type == AlterCommand::Type::MODIFY_COLUMN)
        {
            /// The Iceberg schema records only the type and the field order, so any other clause would be dropped.
            const char * unsupported_property = nullptr;
            if (command.comment)
                unsupported_property = "comment";
            else if (command.default_expression)
                unsupported_property = "default expression";
            else if (command.codec)
                unsupported_property = "codec";
            else if (command.ttl)
                unsupported_property = "TTL";
            else if (!command.settings_changes.empty() || !command.settings_resets.empty())
                unsupported_property = "settings";

            if (unsupported_property)
                throw Exception(
                    ErrorCodes::NOT_IMPLEMENTED,
                    "{} the {} of column '{}' is not supported by Iceberg storage",
                    command.type == AlterCommand::Type::ADD_COLUMN ? "Setting" : "Changing",
                    unsupported_property,
                    command.column_name);
        }

        if (command.type == AlterCommand::Type::MODIFY_COLUMN && !command.data_type
            && !command.first && command.after_column.empty())
            throw Exception(
                ErrorCodes::NOT_IMPLEMENTED,
                "Modifying column '{}' without changing its type or position is not supported by Iceberg storage", command.column_name);
    }
}

void IcebergMetadata::checkAlterPartitionIsPossible(const PartitionCommands & commands) const
{
    checkTableRootIsQueriedPath("ALTER PARTITION");

    for (const auto & command : commands)
    {
        if (command.type != PartitionCommand::Type::DROP_PARTITION)
            throw Exception(ErrorCodes::NOT_IMPLEMENTED, "Alter partition of type '{}' is not supported by Iceberg storage", command.type);
    }
}

Pipe IcebergMetadata::alterPartition(
    const PartitionCommands & commands,
    ContextPtr context,
    std::shared_ptr<DataLake::ICatalog> catalog,
    StorageID storage_id)
{
    if (!context->getSettingsRef()[Setting::allow_insert_into_iceberg].value)
    {
        throw Exception(
            ErrorCodes::SUPPORT_IS_DISABLED,
            "Alter iceberg is experimental. To allow its usage, enable setting allow_insert_into_iceberg");
    }
    if (commands.size() != 1)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "ALTER TABLE ... on Iceberg expects exactly one partition command, got {}",
            commands.size());

    const auto & command = commands.front();
    chassert(command.type == PartitionCommand::Type::DROP_PARTITION);
    if (command.part || command.detach)
        throw Exception(ErrorCodes::NOT_IMPLEMENTED, "{} is not supported by Iceberg", command.typeToString());

    alterPartitionDropImpl(command, context, std::move(catalog), storage_id);
    persistent_components.invalidateMetadataCache();
    return {};
}

void IcebergMetadata::alterPartitionDropImpl(
    const PartitionCommand & command,
    ContextPtr context,
    std::shared_ptr<DataLake::ICatalog> catalog,
    const StorageID & storage_id)
{
    Iceberg::AlterDropPartitionExecutor executor(
        command,
        *this,
        context,
        object_storage,
        *external_storages,
        persistent_components,
        data_lake_settings,
        write_format,
        log,
        std::move(catalog),
        storage_id);
    executor.run();
}

static void checkAggregateFunctionStatesAllowed(const String & column_name, const DataTypePtr & type, bool allow_aggregate_function_states)
{
    if (!type || !hasAggregateFunctionType(type))
        return;
    if (allow_aggregate_function_states)
        return;

    throw Exception(
        ErrorCodes::SUPPORT_IS_DISABLED,
        "Column '{}' has type {}, which Iceberg cannot express natively: the aggregate state is stored as "
        "binary and its ClickHouse type is recorded in the table properties. To allow this, enable setting "
        "allow_aggregate_function_states_in_open_formats in the table's SETTINGS (for a table function or a `DataLakeCatalog` "
        "table, in the query)",
        column_name,
        type->getName());
}

void IcebergMetadata::alter(
    const AlterCommands & params,
    ContextPtr context,
    const StorageID & storage_id,
    std::shared_ptr<DataLake::ICatalog> catalog)
{
    if (!context->getSettingsRef()[Setting::allow_insert_into_iceberg].value)
    {
        throw Exception(
            ErrorCodes::SUPPORT_IS_DISABLED,
            "Alter iceberg is experimental. "
            "To allow its usage, enable setting allow_insert_into_iceberg");
    }

    for (const auto & command : params)
        checkAggregateFunctionStatesAllowed(
            command.column_name, command.data_type, persistent_components.schema_processor->useClickHouseTypeAnnotations());

    Iceberg::alter(params, context, storage_id, object_storage, data_lake_settings, persistent_components, write_format, catalog);
}

Pipe IcebergMetadata::executeCommand(
    const String & command_name,
    const ASTPtr & args,
    ObjectStoragePtr object_storage_,
    StorageObjectStorageConfigurationPtr /*configuration*/,
    std::shared_ptr<DataLake::ICatalog> catalog_,
    ContextPtr context,
    const StorageID & storage_id)
{
    if (!context->getSettingsRef()[Setting::allow_insert_into_iceberg].value)
    {
        throw Exception(
            ErrorCodes::SUPPORT_IS_DISABLED,
            "Iceberg EXECUTE commands are experimental. "
            "To allow their usage, enable setting allow_insert_into_iceberg");
    }

    if (command_name == "expire_snapshots")
    {
        if (!context->getSettingsRef()[Setting::allow_experimental_expire_snapshots].value)
        {
            throw Exception(
                ErrorCodes::SUPPORT_IS_DISABLED,
                "Iceberg expire_snapshots is experimental. "
                "To allow its usage, enable setting allow_experimental_expire_snapshots");
        }

        checkTableRootIsQueriedPath("expire_snapshots");
        return Iceberg::executeExpireSnapshots(
            args, context, object_storage_, data_lake_settings, persistent_components,
            write_format, catalog_, storage_id.getTableName(), *external_storages);
    }
    else if (command_name == "remove_orphan_files")
    {
        if (!context->getSettingsRef()[Setting::allow_iceberg_remove_orphan_files].value)
        {
            throw Exception(
                ErrorCodes::SUPPORT_IS_DISABLED,
                "remove_orphan_files is experimental. "
                "To allow its usage, enable setting allow_iceberg_remove_orphan_files");
        }

        checkTableRootIsQueriedPath("remove_orphan_files");
        return Iceberg::executeRemoveOrphanFiles(
            args, context, object_storage_, data_lake_settings, persistent_components, *external_storages);
    }
    else if (command_name == "add_files")
    {
        if (!context->getSettingsRef()[Setting::allow_experimental_iceberg_add_files].value)
        {
            throw Exception(
                ErrorCodes::SUPPORT_IS_DISABLED,
                "Iceberg add_files is experimental. "
                "To allow its usage, enable setting allow_experimental_iceberg_add_files");
        }

        checkTableRootIsQueriedPath("add_files");
        return Iceberg::executeAddFiles(
            args, context, object_storage_, data_lake_settings, persistent_components,
            write_format, catalog_, storage_id.getTableName(), *external_storages);
    }
    else
    {
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Unknown EXECUTE command '{}' for Iceberg table", command_name);
    }
}

void IcebergMetadata::createInitial(
    const ObjectStoragePtr & object_storage,
    const StorageObjectStorageConfigurationWeakPtr & configuration,
    const ContextPtr & local_context,
    const std::optional<ColumnsDescription> & columns,
    ASTPtr partition_by,
    ASTPtr order_by,
    bool if_not_exists,
    std::shared_ptr<DataLake::ICatalog> catalog,
    const StorageID & table_id_)
{
    auto configuration_ptr = configuration.lock();
    if (!configuration_ptr)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Trying to create Iceberg table, but storage configuration is expired");

    if (columns)
        checkNoUInt64(*columns);

    const bool catalog_manages_location = catalog && catalog->managesTableLocation();
    /// Either way the catalog writes the first metadata file, so the existence check and the prewrite move to it.
    const bool catalog_writes_metadata = catalog && (catalog_manages_location || catalog->isTransactional());

    String namespace_name;
    String table_name;
    if (catalog)
        std::tie(namespace_name, table_name) = DataLake::parseTableName(table_id_.getTableName());

    auto throw_leftover_metadata = [&]
    {
        throw Exception(ErrorCodes::TABLE_ALREADY_EXISTS,
            "The catalog has no table {}.{} registered, but Iceberg metadata files are already present at {}, "
            "so creating the table there would clash with them. This is usually left behind by a previous "
            "`DROP TABLE` without `data_lake_delete_data_on_drop`, which keeps the data and metadata in "
            "place: remove the leftover files, or create the table at a different location",
            namespace_name, table_name, configuration_ptr->getPathForRead().path);
    };

    if (catalog_writes_metadata)
    {
        DataLake::TableMetadata existing_table;
        if (catalog->tryGetTableMetadata(namespace_name, table_name, local_context, existing_table))
        {
            if (if_not_exists)
                return;
            throw Exception(
                ErrorCodes::TABLE_ALREADY_EXISTS, "Table {}.{} already exists in the catalog", namespace_name, table_name);
        }
    }

    if (!catalog_manages_location)
    {
        std::vector<String> metadata_files;
        try
        {
            metadata_files = listFiles(*object_storage, configuration_ptr->getPathForRead().path, "metadata", ".metadata.json");
        }
        catch (const Exception & ex)
        {
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "NoSuchBucket: {}", ex.what());
        }
        if (!metadata_files.empty())
        {
            if (!catalog)
            {
                if (if_not_exists)
                    return;
                throw Exception(
                    ErrorCodes::TABLE_ALREADY_EXISTS, "Iceberg table with path {} already exists", configuration_ptr->getPathForRead().path);
            }
            throw_leftover_metadata();
        }
    }

    for (const auto & column : columns->getAll())
        checkAggregateFunctionStatesAllowed(
            column.name, column.type, getTableAllowAggregateFunctionStates(configuration_ptr->getDataLakeSettings(), local_context));

    String location_path = configuration_ptr->getRawPath().path;
    if (!location_path.contains("://") && !location_path.starts_with('/'))
        location_path = "/" + location_path;
    if (local_context->getSettingsRef()[Setting::write_full_path_in_iceberg_metadata].value)
        location_path
            = configuration_ptr->getTypeName() + "://" + configuration_ptr->getNamespace() + "/" + configuration_ptr->getRawPath().path;

    auto [metadata_content_object, metadata_content] = createEmptyMetadataFile(
        location_path, *columns, partition_by, order_by, local_context,
        configuration_ptr->getDataLakeSettings()[DataLakeStorageSetting::iceberg_format_version], /*is_catalog_table=*/ bool(catalog));
    auto compression_method_str = local_context->getSettingsRef()[Setting::iceberg_metadata_compression_method].value;
    auto compression_method = chooseCompressionMethod(compression_method_str, compression_method_str);

    /// Use the Iceberg spec file extension (gzip -> "gz"), not the raw setting token.
    auto compression_suffix = toIcebergMetadataCompressionExtension(compression_method);
    if (!compression_suffix.empty())
        compression_suffix = "." + compression_suffix;

    auto filename = fmt::format("{}metadata/v1{}.metadata.json", configuration_ptr->getRawPath().path, compression_suffix);

    if (catalog)
    {
        /// Register the namespace before any files are written (but after all local
        /// validation, so a rejected CREATE leaves no trace in the catalog): a catalog
        /// that shares its storage view with the data (e.g. SeaweedFS) refuses to create
        /// a namespace over the plain directory those files would leave behind.
        catalog->createNamespaceIfNotExists(namespace_name, /* location */ "", local_context->getForwardedAuthToken());
    }

    if (!catalog_writes_metadata)
    {
        try
        {
            writeMessageToFile(metadata_content, filename, object_storage, local_context, "*", "", compression_method);
        }
        catch (const Exception & e)
        {
            /// The write uses `If-None-Match: *`, so S3 answers `PreconditionFailed` when the metadata
            /// file is already there: leftovers from an earlier drop, or a concurrent creation.
            const bool precondition_failed
                = (e.code() == ErrorCodes::S3_ERROR && e.message().contains("PreconditionFailed"))
                || e.code() == ErrorCodes::FILE_ALREADY_EXISTS;
            if (if_not_exists && precondition_failed)
            {
                if (!catalog)
                    return;
                throw_leftover_metadata();
            }
            throw;
        }
    }

    String filename_version_hint;
    try
    {
        if (!catalog_writes_metadata
            && configuration_ptr->getDataLakeSettings()[DataLakeStorageSetting::iceberg_use_version_hint].value)
        {
            auto version_hint_path = configuration_ptr->getRawPath().path + "metadata/version-hint.text";
            writeMessageToFile("1", version_hint_path, object_storage, local_context, "*", "");
            filename_version_hint = version_hint_path;
        }
    }
    catch (...)
    {
        if (!catalog_writes_metadata)
        {
            tryLogCurrentException(__PRETTY_FUNCTION__, "Removing the files of the Iceberg table that failed to be created");
            object_storage->removeObjectIfExists(StoredObject(filename));
            if (!filename_version_hint.empty())
                object_storage->removeObjectIfExists(StoredObject(filename_version_hint));
        }
        throw;
    }

    if (catalog)
    {
        auto catalog_filename
            = configuration_ptr->getTypeName() + "://" + configuration_ptr->getNamespace() + "/" + filename;

        /// Always ask for a conflict to be reported as `false`, so the files staged above are removed
        /// before `TABLE_ALREADY_EXISTS` is thrown, with or without `IF NOT EXISTS`.
        if (!catalog->createTable(
                namespace_name, table_name, catalog_filename, metadata_content_object, compression_method, /* if_not_exists */ true,
                local_context->getForwardedAuthToken()))
        {
            if (!catalog_writes_metadata)
            {
                LOG_INFO(
                    getLogger("IcebergMetadata"),
                    "Table {}.{} was registered in the catalog by another client, removing the initial metadata file {} "
                    "written by this `CREATE`",
                    namespace_name,
                    table_name,
                    filename);
                object_storage->removeObjectIfExists(StoredObject(filename));
                if (!filename_version_hint.empty())
                    object_storage->removeObjectIfExists(StoredObject(filename_version_hint));
            }
            throw Exception(ErrorCodes::TABLE_ALREADY_EXISTS,
                "Table {}.{} already exists in the catalog", namespace_name, table_name);
        }
    }
}

Iceberg::IcebergDataSnapshotPtr IcebergMetadata::getRelevantDataSnapshotFromTableStateSnapshot(
    Iceberg::TableStateSnapshot table_state_snapshot, ContextPtr local_context) const
{
    IcebergDataSnapshotPtr data_snapshot;
    auto metadata_object = getMetadataJSONObject(
        table_state_snapshot.metadata_file_path,
        object_storage,
        persistent_components.metadata_cache,
        local_context,
        log,
        persistent_components.metadata_compression_method,
        persistent_components.table_uuid);
    if (!table_state_snapshot.snapshot_id.has_value())
        return nullptr;
    Poco::JSON::Object::Ptr snapshot_object = traverseMetadataAndFindNecessarySnapshotObject(
        metadata_object, *table_state_snapshot.snapshot_id, persistent_components.schema_processor, local_context, SchemaParsing::Parse);

    return createIcebergDataSnapshotFromSnapshotJSON(metadata_object, snapshot_object, *table_state_snapshot.snapshot_id, local_context);
}

DataLakeMetadataPtr IcebergMetadata::create(
    const ObjectStoragePtr & object_storage,
    const StorageObjectStorageConfigurationWeakPtr & configuration,
    const ContextPtr & local_context)
{
    auto configuration_ptr = configuration.lock();
    if (!configuration_ptr)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Trying to create Iceberg table, but storage configuration is expired");

    auto log = getLogger("IcebergMetadata");

    IcebergMetadataFilesCachePtr cache_ptr = nullptr;

    if (local_context->getSettingsRef()[Setting::use_iceberg_metadata_files_cache])
        cache_ptr = local_context->getIcebergMetadataFilesCache();
    else
        LOG_TRACE(
            log, "Not using in-memory cache for iceberg metadata files, because the setting use_iceberg_metadata_files_cache is false.");
    auto [persistent_components, latest_metadata] = initializePersistentTableComponents(object_storage, configuration_ptr, cache_ptr, local_context, log);
    return std::make_unique<IcebergMetadata>(object_storage, configuration_ptr, std::move(persistent_components), local_context, latest_metadata);
}

IcebergMetadata::IcebergHistory IcebergMetadata::getHistory(ContextPtr local_context) const
{
    const auto [metadata_version, metadata_file_path, compression_method] = getLatestOrExplicitMetadataFileAndVersion(
        object_storage,
        persistent_components.table_path,
        data_lake_settings,
        persistent_components.metadata_cache,
        local_context,
        log.get(),
        persistent_components.table_uuid,
        persistent_components.metadata_compression_method);

    auto metadata_object
        = getMetadataJSONObject(metadata_file_path, object_storage, persistent_components.metadata_cache, local_context, log, compression_method, persistent_components.table_uuid);

    /// History
    std::vector<Iceberg::IcebergHistoryRecord> iceberg_history;

    auto snapshots = metadata_object->get(f_snapshots).extract<Poco::JSON::Array::Ptr>();
    /// snapshot-log is optional; treat an absent log as empty rather than throwing.
    Poco::JSON::Array::Ptr snapshot_logs
        = metadata_object->has(f_snapshot_log) ? metadata_object->getArray(f_snapshot_log) : Poco::JSON::Array::Ptr(new Poco::JSON::Array);

    std::vector<Int64> ancestors;
    std::map<Int64, Int64> parents_list;
    for (size_t i = 0; i < snapshots->size(); ++i)
    {
        const auto snapshot = snapshots->getObject(static_cast<UInt32>(i));
        auto snapshot_id = snapshot->getValue<Int64>(f_metadata_snapshot_id);

        if (snapshot->has(f_parent_snapshot_id) && !snapshot->isNull(f_parent_snapshot_id))
            parents_list[snapshot_id] = snapshot->getValue<Int64>(f_parent_snapshot_id);
        else
            parents_list[snapshot_id] = 0;
    }

    /// For empty table we may have no snapshots
    if (metadata_object->has(f_current_snapshot_id))
    {
        auto current_snapshot_id = metadata_object->getValue<Int64>(f_current_snapshot_id);
        /// Add current snapshot-id to ancestors list
        ancestors.push_back(current_snapshot_id);
        while (parents_list[current_snapshot_id] != 0)
        {
            ancestors.push_back(parents_list[current_snapshot_id]);
            current_snapshot_id = parents_list[current_snapshot_id];
        }
    }

    /// Parse an Iceberg `timestamp-ms` field (unix milliseconds) into DateTime64.
    auto parse_timestamp_ms = [](const Poco::JSON::Object::Ptr & object) -> DateTime64
    {
        auto value = object->getValue<std::string>(f_timestamp_ms);
        ReadBufferFromString in(value);
        DateTime64 time = 0;
        readDateTime64Text(time, 6, in);
        return time;
    };

    for (size_t i = 0; i < snapshots->size(); ++i)
    {
        IcebergHistoryRecord history_record;

        const auto snapshot = snapshots->getObject(static_cast<UInt32>(i));
        history_record.snapshot_id = snapshot->getValue<Int64>(f_metadata_snapshot_id);
        history_record.manifest_list_path = IcebergPathFromMetadata::deserialize(snapshot->getValue<String>(f_manifest_list));

        if (const auto summary = snapshot->getObject(f_summary))
        {
            auto snapshot_summary = SnapshotSummary::fromJSON(*summary, /*with_extra_fields=*/true);

            if (snapshot_summary)
                history_record.snapshot_summary = std::move(snapshot_summary.value());
            else
                LOG_ERROR(
                    log,
                    "Error '{}' while parsing snapshot's summary with snapshot_id={}",
                    snapshot_summary.error(),
                    history_record.snapshot_id);
        }

        if (snapshot->has(f_parent_snapshot_id) && !snapshot->isNull(f_parent_snapshot_id))
            history_record.parent_id = snapshot->getValue<Int64>(f_parent_snapshot_id);
        else
            history_record.parent_id = 0;

        bool found_in_snapshot_log = false;
        /// A snapshot-id can occur in snapshot-log more than once (a rollback makes an older
        /// snapshot current again); made_current_at is the LAST such time, so do not stop early.
        for (size_t j = 0; j < snapshot_logs->size(); ++j)
        {
            const auto snapshot_log = snapshot_logs->getObject(static_cast<UInt32>(j));
            if (snapshot_log->getValue<Int64>(f_metadata_snapshot_id) == history_record.snapshot_id)
            {
                history_record.made_current_at = parse_timestamp_ms(snapshot_log);
                found_in_snapshot_log = true;
            }
        }

        /// A retained snapshot can be missing from a trimmed snapshot-log; its log time is then
        /// unrecoverable, so fall back to the snapshot's own commit time instead of the epoch.
        /// `timestamp-ms` is required on a snapshot, so a missing one is corrupt metadata: let the
        /// parse throw rather than reporting the epoch as if it were a real time.
        if (!found_in_snapshot_log)
            history_record.made_current_at = parse_timestamp_ms(snapshot);

        if (std::find(ancestors.begin(), ancestors.end(), history_record.snapshot_id) != ancestors.end())
            history_record.is_current_ancestor = true;
        else
            history_record.is_current_ancestor = false;

        iceberg_history.push_back(history_record);
    }

    return iceberg_history;
}

namespace
{

String formatPartitionKeyValue(const DB::Row & partition_key_value)
{
    if (partition_key_value.empty())
        return "{}";

    String result = "{";
    for (size_t i = 0; i < partition_key_value.size(); ++i)
    {
        if (i)
            result += ", ";
        result += applyVisitor(FieldVisitorToString(), partition_key_value[i]);
    }
    result += "}";
    return result;
}

IcebergFileRecord buildIcebergFileRecord(const Iceberg::ProcessedManifestFileEntryPtr & processed, Int64 inherited_snapshot_id)
{
    const auto & parsed = *processed->parsed_entry;

    IcebergFileRecord record;
    record.snapshot_id = parsed.parsed_snapshot_id.value_or(inherited_snapshot_id);
    record.content = parsed.content_type;
    record.file_path = parsed.file_path_key.serialize();
    record.file_format = parsed.file_format;
    record.record_count = parsed.record_count;
    record.file_size_in_bytes = parsed.file_size_in_bytes;
    record.partition = formatPartitionKeyValue(parsed.partition_key_value);
    record.schema_id = processed->resolved_schema_id;
    record.sequence_number = processed->sequence_number;
    record.sort_order_id = parsed.sort_order_id;
    record.first_row_id = processed->first_row_id;

    for (const auto & [column_id, info] : parsed.columns_infos)
    {
        if (info.bytes_size.has_value())
            record.column_sizes.emplace(column_id, *info.bytes_size);
        if (info.rows_count.has_value())
            record.value_counts.emplace(column_id, *info.rows_count);
        if (info.nulls_count.has_value())
            record.null_value_counts.emplace(column_id, *info.nulls_count);
    }

    record.equality_ids = parsed.equality_ids.value_or(std::vector<Int32>{});

    return record;
}

}

IcebergMetadata::IcebergFiles IcebergMetadata::getFilesForManifest(
    const Iceberg::IcebergDataSnapshotPtr & data_snapshot,
    const Iceberg::TableStateSnapshot & table_state,
    size_t manifest_index,
    ContextPtr local_context) const
{
    chassert(data_snapshot);
    chassert(manifest_index < data_snapshot->manifest_list_entries.size());

    const auto & manifest_list_entry = data_snapshot->manifest_list_entries[manifest_index];
    auto handle = getManifestFileEntriesHandle(
        object_storage, persistent_components, local_context, log, manifest_list_entry, table_state.schema_id, *external_storages);

    IcebergFiles result;
    for (auto content_type : {FileContentType::DATA, FileContentType::POSITION_DELETE, FileContentType::EQUALITY_DELETE})
    {
        for (const auto & processed : handle.getFilesWithoutDeleted(content_type))
        {
            if (!isPathReadGranted(
                    persistent_components.table_location,
                    processed->parsed_entry->file_path_key.serialize(),
                    object_storage,
                    local_context))
                continue;

            result.push_back(buildIcebergFileRecord(processed, manifest_list_entry.added_snapshot_id));
        }
    }
    return result;
}

bool IcebergMetadata::isDataSortedBySortingKey(StorageMetadataPtr storage_metadata_snapshot, ContextPtr context) const
{
    if (!storage_metadata_snapshot->hasSortingKey())
        return false;

    auto sorting_key = storage_metadata_snapshot->getSortingKey();
    if (!sorting_key.sort_order_id.has_value())
        return false;

    auto table_state_snapshot = extractIcebergSnapshotIdFromMetadataObject(storage_metadata_snapshot);
    if (table_state_snapshot == nullptr)
    {
        throw Exception(
            ErrorCodes::LOGICAL_ERROR,
            "Can't extract iceberg table state from storage snapshot for table location {}",
            persistent_components.table_location);
    }

    /// Empty table is sorted table
    auto data_snapshot = getRelevantDataSnapshotFromTableStateSnapshot(*table_state_snapshot, context);
    if (!data_snapshot)
        return true;

    for (const auto & manifest_list_entry : data_snapshot->manifest_list_entries)
    {
        auto files_handle = getManifestFileEntriesHandle(
            object_storage, persistent_components, context, log, manifest_list_entry, table_state_snapshot->schema_id, *external_storages);

        if (!files_handle.areAllDataFilesSortedBySortOrderID(sorting_key.sort_order_id.value()))
            return false;
    }
    return true;
}

bool IcebergMetadata::supportsLazyMaterialization(StorageMetadataPtr storage_metadata_snapshot, ContextPtr context) const
{
    auto table_state_snapshot = extractIcebergSnapshotIdFromMetadataObject(storage_metadata_snapshot);
    if (table_state_snapshot == nullptr)
    {
        throw Exception(
            ErrorCodes::LOGICAL_ERROR,
            "Can't extract iceberg table state from storage snapshot for table location {}",
            persistent_components.table_location);
    }

    /// An empty table trivially satisfies the requirements.
    auto data_snapshot = getRelevantDataSnapshotFromTableStateSnapshot(*table_state_snapshot, context);
    if (!data_snapshot)
        return true;

    /// The lazy branch re-reads the surviving rows by their physical row numbers, and the main
    /// read must be able to prune the deferred columns. Prove that for every file of the snapshot:
    /// all data files are Parquet, none needs schema evolution, and there are no equality deletes.
    /// The manifest files are cached, and the read itself traverses them anyway.
    for (const auto & manifest_list_entry : data_snapshot->manifest_list_entries)
    {
        auto files_handle = getManifestFileEntriesHandle(
            object_storage, persistent_components, context, log, manifest_list_entry, table_state_snapshot->schema_id, *external_storages);

        if (!files_handle.areAllDataFilesEligibleForLazyMaterialization(table_state_snapshot->schema_id))
            return false;
    }
    return true;
}

std::optional<size_t> IcebergMetadata::totalRows(ContextPtr local_context, const std::optional<DataLakeTableStateSnapshot> & state) const
{
    IcebergDataSnapshotPtr actual_data_snapshot;
    TableStateSnapshot actual_table_state_snapshot;
    if (state)
    {
        actual_table_state_snapshot = std::get<TableStateSnapshot>(*state);
        actual_data_snapshot = getRelevantDataSnapshotFromTableStateSnapshot(actual_table_state_snapshot, local_context);
    }
    else
        std::tie(actual_data_snapshot, actual_table_state_snapshot) = getRelevantState(local_context);

    if (!actual_data_snapshot)
    {
        ProfileEvents::increment(ProfileEvents::IcebergTrivialCountOptimizationApplied);
        return 0;
    }

    /// Equality deletes remove data rows by value match; summary `total-equality-deletes` counts
    /// rows in delete files, not deleted data rows. Fail closed when the field is present and > 0.
    /// If the field is absent, skip to manifests for EQUALITY_DELETE files.
    if (actual_data_snapshot->total_equality_delete_rows.has_value()
        && *actual_data_snapshot->total_equality_delete_rows > 0)
        return {};

    /// Row counts stored in the metadata layers above the manifest files are not used as
    /// data sources, because writers derive them instead of measuring them against the data:
    /// - the snapshot summary's `total-records` is maintained incrementally (parent total
    ///   plus this commit's delta), so a single corrupted commit anywhere in the table
    ///   history silently poisons every later snapshot -- observed in the wild, making
    ///   SELECT count() disagree with a full scan of the very same table;
    /// - the manifest-list per-entry `added_rows_count`/`existing_rows_count` are stamped
    ///   from snapshot summary fields by some writers (ClickHouse itself among them): a
    ///   rewritten manifest list can list every manifest with `added_rows_count = 0` taken
    ///   from a compaction snapshot's `added-records = 0`, so trusting these counts turned
    ///   count() into 0 on a perfectly healthy table.
    /// The manifest files are the ground truth: the per-data-file `record_count` is a
    /// required field in every format version, so summing it over the live data files is
    /// exact, at the cost of opening the manifest files (served from the Iceberg metadata
    /// cache on repeated queries).
    UInt64 result = 0;
    for (const auto & manifest_list_entry : actual_data_snapshot->manifest_list_entries)
    {
        auto manifest_file_ptr = getManifestFileEntriesHandle(
            object_storage, persistent_components, local_context, log, manifest_list_entry, actual_table_state_snapshot.schema_id, *external_storages);

        /// Metadata-only counts must not bypass access or path restrictions enforced by a scan.
        for (const auto & processed : manifest_file_ptr.getFilesWithoutDeleted(FileContentType::DATA))
            if (!isPathReadable(
                    persistent_components.table_location,
                    processed->parsed_entry->file_path_key.serialize(),
                    object_storage,
                    local_context))
                return {};

        /// Live delete files make an exact metadata-only count impossible:
        /// - the record count of an equality delete file is the number of delete predicates,
        ///   not the number of data rows they match;
        /// - position delete records may be duplicated across delete files (the scan
        ///   deduplicates matching (file_path, pos) pairs) and may reference data files that
        ///   are no longer part of the snapshot, so subtracting their raw record count can
        ///   miscount in both directions.
        /// Bail out to a real scan, which applies the delete transformers and counts the
        /// surviving rows exactly.
        if (!manifest_file_ptr.getFilesWithoutDeleted(FileContentType::EQUALITY_DELETE).empty()
            || !manifest_file_ptr.getFilesWithoutDeleted(FileContentType::POSITION_DELETE).empty())
            return {};

        /// nullopt means a corrupted manifest file with a negative `record_count`: fail
        /// closed to a real scan instead of returning a wrong count.
        auto manifest_rows = manifest_file_ptr.getRowsCountInAllFilesExcludingDeleted(FileContentType::DATA);
        if (!manifest_rows.has_value())
            return {};
        /// Per-manifest sums are capped at Int64::max; still guard the cross-manifest total.
        if (common::addOverflow(result, static_cast<UInt64>(*manifest_rows), result))
            return {};
    }

    const auto summary_total_rows = actual_data_snapshot->getTotalRows();
    if (summary_total_rows.has_value() && *summary_total_rows != static_cast<size_t>(result))
        LOG_WARNING(
            log,
            "Iceberg snapshot summary of table {} claims {} total rows, but its manifest files describe {} rows. "
            "The snapshot summary is inconsistent with the table data (possibly a corrupted commit in the table "
            "history), using the row count from the manifest files",
            persistent_components.table_location,
            *summary_total_rows,
            result);

    ProfileEvents::increment(ProfileEvents::IcebergTrivialCountOptimizationApplied);
    return static_cast<size_t>(result);
}

std::optional<std::vector<IdentityPartitionFile>> IcebergMetadata::getDataFileIdentityPartitions(
    StorageMetadataPtr storage_metadata, const Names & required_columns, ContextPtr local_context) const
{
    /// Same snapshot the scan uses. `getRelevantState` would read the latest metadata file instead.
    auto table_state = extractIcebergSnapshotIdFromMetadataObject(storage_metadata);
    if (!table_state)
        return std::nullopt;

    auto actual_data_snapshot = getRelevantDataSnapshotFromTableStateSnapshot(*table_state, local_context);

    if (!actual_data_snapshot)
        return std::vector<IdentityPartitionFile>{};

    /// Same fail-closed conditions as `totalRows`: deletes make `record_count` not equal to
    /// the number of surviving rows, and an unreadable path must not be answered from metadata.
    if (actual_data_snapshot->total_equality_delete_rows.has_value()
        && *actual_data_snapshot->total_equality_delete_rows > 0)
        return std::nullopt;

    if (!persistent_components.schema_processor)
        return std::nullopt;

    /// Reject early before walking manifests if no partition spec in the snapshot has
    /// all `required_columns` as `identity` partition fields. This avoids manifest reads
    /// and per-file `isPathReadable` checks on unpartitioned tables or non-partition queries.
    if (!required_columns.empty() && !actual_data_snapshot->manifest_list_entries.empty())
    {
        std::vector<Int32> required_field_ids;
        required_field_ids.reserve(required_columns.size());
        for (const auto & col_name : required_columns)
        {
            auto field_id = persistent_components.schema_processor->tryGetColumnIDByName(table_state->schema_id, col_name);
            if (!field_id.has_value())
                return std::nullopt;
            required_field_ids.push_back(*field_id);
        }

        if (actual_data_snapshot->partition_specs)
        {
            bool any_spec_matches = false;
            for (size_t i = 0; i < actual_data_snapshot->partition_specs->size(); ++i)
            {
                auto spec = actual_data_snapshot->partition_specs->getObject(static_cast<UInt32>(i));
                if (!spec || !spec->has(Iceberg::f_fields))
                    continue;
                auto fields = spec->getArray(Iceberg::f_fields);
                if (!fields)
                    continue;
                std::unordered_set<Int32> identity_source_ids;
                for (size_t j = 0; j < fields->size(); ++j)
                {
                    auto field = fields->getObject(static_cast<UInt32>(j));
                    if (!field || !field->has(Iceberg::f_transform) || !field->has(Iceberg::f_source_id))
                        continue;
                    if (Poco::toLower(field->getValue<String>(Iceberg::f_transform)) == "identity")
                        identity_source_ids.insert(field->getValue<Int32>(Iceberg::f_source_id));
                }
                bool all_present = true;
                for (Int32 field_id : required_field_ids)
                {
                    if (!identity_source_ids.contains(field_id))
                    {
                        all_present = false;
                        break;
                    }
                }
                if (all_present)
                {
                    any_spec_matches = true;
                    break;
                }
            }
            if (!any_spec_matches)
                return std::nullopt;
        }
    }

    std::vector<IdentityPartitionFile> result;
    for (const auto & manifest_list_entry : actual_data_snapshot->manifest_list_entries)
    {
        auto manifest_file_ptr = getManifestFileEntriesHandle(
            object_storage, persistent_components, local_context, log, manifest_list_entry, table_state->schema_id, *external_storages);

        for (const auto & processed : manifest_file_ptr.getFilesWithoutDeleted(FileContentType::DATA))
            if (!isPathReadable(
                    persistent_components.table_location,
                    processed->parsed_entry->file_path_key.serialize(),
                    object_storage,
                    local_context))
                return std::nullopt;

        if (!manifest_file_ptr.getFilesWithoutDeleted(FileContentType::EQUALITY_DELETE).empty()
            || !manifest_file_ptr.getFilesWithoutDeleted(FileContentType::POSITION_DELETE).empty())
            return std::nullopt;

        for (const auto & processed : manifest_file_ptr.getFilesWithoutDeleted(FileContentType::DATA))
        {
            const auto & entry = *processed->parsed_entry;
            /// A deletion vector on the data file itself, or a negative count, is not an exact row count.
            if (entry.isDeletionVector() || entry.record_count < 0)
                return std::nullopt;
            /// An empty file contributes no rows and no group.
            if (entry.record_count == 0)
                continue;
            if (!processed->common_partition_specification)
                return std::nullopt;

            auto partition_values = Iceberg::getIdentityPartitionColumnValues(
                *processed, *persistent_components.schema_processor, table_state->schema_id);

            IdentityPartitionFile file;
            file.record_count = static_cast<UInt64>(entry.record_count);
            for (auto & [column_name, column_value] : partition_values)
            {
                auto it = std::find_if(file.identity_values.begin(), file.identity_values.end(), [&](const auto & existing)
                {
                    return existing.first == column_name;
                });
                if (it != file.identity_values.end())
                {
                    if (!(it->second == column_value))
                        return std::nullopt;
                    continue;
                }
                file.identity_values.emplace_back(std::move(column_name), std::move(column_value));
            }
            result.push_back(std::move(file));
        }
    }

    return result;
}

std::optional<size_t> IcebergMetadata::totalBytes(ContextPtr local_context) const
{
    auto [actual_data_snapshot, actual_table_state_snapshot] = getRelevantState(local_context);

    if (!actual_data_snapshot)
        return 0;

    /// All these "hints" with total rows or bytes are optional both in
    /// metadata files and in manifest files, so we try all of them one by one
    if (actual_data_snapshot->total_bytes.has_value())
        return actual_data_snapshot->total_bytes;

    /// Per-manifest sums are capped at Int64::max; still guard the cross-manifest total
    /// (same fail-closed contract as `totalRows`).
    UInt64 result = 0;
    for (const auto & manifest_list_entry : actual_data_snapshot->manifest_list_entries)
    {
        auto manifest_file_ptr = getManifestFileEntriesHandle(
            object_storage, persistent_components, local_context, log, manifest_list_entry, actual_table_state_snapshot.schema_id, *external_storages);

        for (const auto & processed : manifest_file_ptr.getFilesWithoutDeleted(FileContentType::DATA))
            if (!isPathReadable(
                    persistent_components.table_location,
                    processed->parsed_entry->file_path_key.serialize(),
                    object_storage,
                    local_context))
                return {};

        auto count = manifest_file_ptr.getBytesCountInAllDataFilesExcludingDeleted();
        if (!count.has_value())
            return {};

        if (common::addOverflow(result, static_cast<UInt64>(*count), result))
            return {};
    }

    return static_cast<size_t>(result);
}

std::optional<String> IcebergMetadata::partitionKey(ContextPtr context) const
{
    auto [actual_data_snapshot, actual_table_state_snapshot] = getRelevantState(context);
    return getPartitionKey(context, actual_table_state_snapshot);
}

std::optional<String> IcebergMetadata::sortingKey(ContextPtr context) const
{
    auto [actual_data_snapshot, actual_table_state_snapshot] = getRelevantState(context);
    auto metadata_object = getMetadataJSONObject(
        actual_table_state_snapshot.metadata_file_path,
        object_storage,
        persistent_components.metadata_cache,
        context,
        log,
        persistent_components.metadata_compression_method,
        persistent_components.table_uuid);
    auto [schema, current_schema_id] = parseTableSchemaV2Method(metadata_object);
    const auto & ch_schema = *persistent_components.schema_processor->getClickHouseTableSchemaById(current_schema_id);
    auto display = getSortingKeyDisplayStringFromMetadata(metadata_object, ch_schema);
    if (display)
        return display;
    auto key = getSortingKey(context, actual_table_state_snapshot);
    if (!key.expression_list_ast)
        return std::nullopt;
    return format({context, *key.expression_list_ast});
}


ObjectIterator IcebergMetadata::iterate(
    const ActionsDAG * filter_dag,
    FileProgressCallback callback,
    size_t /* list_batch_size */,
    StorageMetadataPtr storage_metadata,
    ContextPtr local_context) const
{
    if (prepared_iterator)
    {
        return prepared_iterator;
    }
    auto iceberg_table_state = extractIcebergSnapshotIdFromMetadataObject(storage_metadata);
    if (iceberg_table_state == nullptr)
    {
        throw Exception(
            ErrorCodes::LOGICAL_ERROR,
            "Can't extract iceberg table state from storage snapshot for table location {}",
            persistent_components.table_location);
    }

    ProfileEventTimeIncrement<Microseconds> watch(ProfileEvents::IcebergIteratorInitializationMicroseconds);

    return std::make_shared<IcebergIterator>(
        object_storage,
        local_context,
        filter_dag,
        callback,
        iceberg_table_state,
        getRelevantDataSnapshotFromTableStateSnapshot(*iceberg_table_state, local_context),
        persistent_components,
        external_storages);
}

NamesAndTypesList IcebergMetadata::getTableSchema(ContextPtr local_context) const
{
    auto [actual_data_snapshot, actual_table_state_snapshot] = getRelevantState(local_context);
    return *persistent_components.schema_processor->getClickHouseTableSchemaById(actual_table_state_snapshot.schema_id);
}

std::optional<DataLakeTableStateSnapshot> IcebergMetadata::getTableStateSnapshot(ContextPtr local_context) const
{
    auto [actual_data_snapshot, actual_table_state_snapshot] = getRelevantState(local_context);
    return DataLakeTableStateSnapshot{actual_table_state_snapshot};
}

std::unique_ptr<StorageInMemoryMetadata> IcebergMetadata::buildStorageMetadataFromState(
    const DataLakeTableStateSnapshot & state, ContextPtr local_context) const
{
    ProfileEventTimeIncrement<Microseconds> watch(ProfileEvents::IcebergMetadataUpdateMicroseconds);
    chassert(std::holds_alternative<Iceberg::TableStateSnapshot>(state));
    const auto & iceberg_state = std::get<Iceberg::TableStateSnapshot>(state);
    auto result = std::make_unique<StorageInMemoryMetadata>();
    result->setColumns(
        ColumnsDescription{*persistent_components.schema_processor->getClickHouseTableSchemaById(iceberg_state.schema_id)});
    result->setDataLakeTableState(state);
    result->sorting_key = getSortingKey(local_context, iceberg_state);
    return result;
}

bool IcebergMetadata::shouldReloadSchemaForConsistency(ContextPtr) const
{
    return true;
}

void IcebergMetadata::modifyFormatSettings(FormatSettings & format_settings, const Context & local_context) const
{
    if (!local_context.getSettingsRef()[Setting::use_roaring_bitmap_iceberg_positional_deletes].value)
        /// IcebergStreamingPositionDeleteTransform requires increasing row numbers from both the
        /// data reader and the deletes reader.
        format_settings.parquet.preserve_order = true;
}

void IcebergMetadata::addDeleteTransformers(
    ObjectInfoPtr object_info,
    QueryPipelineBuilder & builder,
    const std::optional<FormatSettings> & format_settings,
    FormatParserSharedResourcesPtr parser_shared_resources,
    ContextPtr local_context) const
{
    auto iceberg_object_info = std::dynamic_pointer_cast<IcebergDataObjectInfo>(object_info);
    if (!iceberg_object_info)
        return;

    if (!iceberg_object_info->info.position_deletes_objects.empty())
    {
        LOG_DEBUG(log, "Constructing filter transform for position delete, there are {} delete objects", iceberg_object_info->info.position_deletes_objects.size());
        builder.addSimpleTransform(
            [&](const SharedHeader & header)
            { return iceberg_object_info->getPositionDeleteTransformer(object_storage, header, format_settings, parser_shared_resources, local_context, persistent_components.path_resolver, external_storages); });
    }
    const auto & delete_files = iceberg_object_info->info.equality_deletes_objects;
    if (!delete_files.empty())
        LOG_DEBUG(log, "Constructing filter transform for equality delete, there are {} delete files", delete_files.size());
    for (const EqualityDeleteObject & delete_file : delete_files)
    {
        auto simple_transform_adder = [&](const SharedHeader & header)
        {
            /// get header of delete file
            Block delete_file_header;
            auto [delete_storage_to_use, resolved_delete_key] = resolveObjectStorageForPath(
                persistent_components.table_location, delete_file.file_path, object_storage, *external_storages, local_context,
                persistent_components.path_resolver);

            RelativePathWithMetadata delete_file_object(resolved_delete_key);
            /// Equality deletes may be Parquet/ORC/Avro; only the ones that will actually seek to a
            /// footer at the tail should skip the generic from-start prefetch.
            auto read_settings = local_context->getReadSettings();
            read_settings.remote_fs_settings.random_access
                = FormatFactory::instance().checkIfFormatIsRandomAccessInput(delete_file.file_format, local_context);
            {
                auto schema_read_buffer = createReadBuffer(delete_file_object, delete_storage_to_use, local_context, log, read_settings);
                auto schema_reader = FormatFactory::instance().getSchemaReader(delete_file.file_format, *schema_read_buffer, local_context);
                auto columns_with_names = schema_reader->readSchema();
                ColumnsWithTypeAndName initial_header_data;
                for (const auto & elem : columns_with_names)
                {
                    initial_header_data.push_back(ColumnWithTypeAndName(elem.type, elem.name));
                }
                delete_file_header = Block(initial_header_data);
            }
            /// with equality ids, we can know which columns should be deleted, here we calculate the indexes.
            const std::vector<Int32> & equality_ids = *(delete_file.equality_ids);
            Block block_for_set;
            std::vector<size_t> equality_indexes_delete_file;
            for (Int32 col_id : equality_ids)
            {
                NameAndTypePair name_and_type
                    = persistent_components.schema_processor->getFieldCharacteristics(delete_file.schema_id, col_id);
                size_t position_in_delete_file = delete_file_header.getPositionByName(name_and_type.name);
                /// Take the type from the delete file header rather than from the table schema:
                /// the nullability of a column in the delete file may differ from its nullability
                /// in the table schema, and the columns read below have exactly the header's types.
                block_for_set.insert(ColumnWithTypeAndName(delete_file_header.getByPosition(position_in_delete_file).type, name_and_type.name));
                equality_indexes_delete_file.push_back(position_in_delete_file);
            }
            /// Then we read the content of the delete file.
            auto mutable_columns_for_set = block_for_set.cloneEmptyColumns();
            std::unique_ptr<ReadBuffer> data_read_buffer = createReadBuffer(delete_file_object, delete_storage_to_use, local_context, log, read_settings);
            CompressionMethod compression_method = chooseCompressionMethod(delete_file.file_path, "auto");
            auto delete_format = FormatFactory::instance().getInput(
                delete_file.file_format,
                *data_read_buffer,
                delete_file_header,
                local_context,
                local_context->getSettingsRef()[DB::Setting::max_block_size],
                format_settings,
                parser_shared_resources,
                nullptr,
                true,
                compression_method);
            /// only get the delete columns and construct a set by 'block_for_set'
            while (true)
            {
                Chunk delete_chunk = delete_format->read();
                if (!delete_chunk)
                    break;
                size_t rows = delete_chunk.getNumRows();
                Columns delete_columns = delete_chunk.detachColumns();
                for (size_t i = 0; i < equality_indexes_delete_file.size(); i++)
                {
                    mutable_columns_for_set[i]->insertRangeFrom(*delete_columns[equality_indexes_delete_file[i]], 0, rows);
                }
            }
            block_for_set.setColumns(std::move(mutable_columns_for_set));
            /// we are constructing a 'not in' expression
            const auto & settings = local_context->getSettingsRef();
            SizeLimits size_limits_for_set
                = {settings[Setting::max_rows_in_set], settings[Setting::max_bytes_in_set], settings[Setting::set_overflow_mode]};
            FutureSetPtr future_set = std::make_shared<FutureSetFromTuple>(
                CityHash_v1_0_2::uint128(), nullptr, block_for_set.getColumnsWithTypeAndName(), true, size_limits_for_set);
            ColumnConst::Ptr set_col = ColumnConst::create(ColumnSet::create(1, future_set), 0);
            ActionsDAG dag(header->getColumnsWithTypeAndName());
            /// Construct right argument of 'not in' expression, it is the column set.
            const ActionsDAG::Node * in_rhs_arg = &dag.addColumn(std::move(set_col), std::make_shared<DataTypeSet>(), "set column");
            /// Construct left argument of 'not in' expression
            ActionsDAG::NodeRawConstPtrs left_columns;
            std::unordered_map<std::string_view, const ActionsDAG::Node *> outputs;
            for (const auto & output : dag.getOutputs())
                outputs.emplace(output->result_name, output);
            /// select columns to use in 'notIn' function
            /// The header has the names of the schema the data file is read with: the schema of the query for a Parquet
            /// file of a table with a name mapping, and the schema the file was written with otherwise.
            const Int32 read_schema_id = getReadSchemaId(*iceberg_object_info);
            for (Int32 col_id : equality_ids)
            {
                NameAndTypePair name_and_type
                    = persistent_components.schema_processor->getFieldCharacteristics(read_schema_id, col_id);
                auto it = outputs.find(name_and_type.name);
                if (it == outputs.end())
                    throw Exception(ErrorCodes::LOGICAL_ERROR, "Cannot find column {} in dag outputs", name_and_type.name);
                left_columns.push_back(it->second);
            }
            FunctionOverloadResolverPtr func_tuple_builder
                = std::make_unique<FunctionToOverloadResolverAdaptor>(std::make_shared<FunctionTuple>());
            const ActionsDAG::Node * in_lhs_arg
                = left_columns.size() == 1 ? left_columns.front() : &dag.addFunction(func_tuple_builder, std::move(left_columns), {});
            /// we got the NOT IN function
            auto func_not_in = FunctionFactory::instance().get("notIn", nullptr);
            const auto & not_in_node = dag.addFunction(func_not_in, {in_lhs_arg, in_rhs_arg}, "notInResult");
            dag.getOutputs().push_back(&not_in_node);
            LOG_DEBUG(log, "Use expression {} in equality deletes", dag.dumpDAG());
            /// update_row_numbers_info = true: every transform that can precede this one (the
            /// position-delete transform, an earlier equality-delete filter) maintains
            /// `ChunkInfoRowNumbers`, so it still describes the chunk here. Keeping the physical row
            /// numbers consistent after rows are removed is what makes the `_row_number` virtual
            /// column and lazy materialization correct on top of equality deletes.
            return std::make_shared<FilterTransform>(
                header, std::make_shared<ExpressionActions>(std::move(dag)), "notInResult", true,
                /*on_totals=*/false, /*rows_filtered=*/nullptr, /*condition=*/std::nullopt,
                /*update_row_numbers_info=*/true);
        };
        builder.addSimpleTransform(simple_transform_adder);
    }
}

SinkToStoragePtr IcebergMetadata::write(
    SharedHeader sample_block,
    const StorageID & table_id,
    ObjectStoragePtr /*object_storage*/,
    StorageObjectStorageConfigurationPtr configuration,
    const std::optional<FormatSettings> & format_settings,
    ContextPtr context,
    std::shared_ptr<DataLake::ICatalog> catalog)
{
    if (context->getSettingsRef()[Setting::allow_insert_into_iceberg])
    {
        checkTableRootIsQueriedPath("INSERT");
        return std::make_shared<IcebergStorageSink>(object_storage, configuration, format_settings, sample_block, context, catalog, persistent_components, table_id, external_storages);
    }
    else
    {
        throw Exception(
            ErrorCodes::SUPPORT_IS_DISABLED,
            "Insert into iceberg is in beta."
            "To allow its usage, enable setting allow_insert_into_iceberg");
    }
}

std::vector<Iceberg::ExternalFile> IcebergMetadata::collectExternalFilesToDeleteOnDrop(ContextPtr context) const
{
    /// `drop` runs after the catalog entry is removed, so use the configured metadata head, not an uncommitted higher version.
    try
    {
        return Iceberg::collectReachableFiles(
            object_storage, persistent_components, data_lake_settings, context, log, *external_storages,
            /* scan_metadata_log_history */ false, /* ignore_explicit_metadata_file_path */ false).external_files;
    }
    catch (const Exception & e)
    {
        /// Permanent path rejections and missing metadata cannot succeed on retry; rethrow only transient failures.
        if (e.code() != ErrorCodes::BAD_ARGUMENTS && e.code() != ErrorCodes::NOT_IMPLEMENTED
            && e.code() != ErrorCodes::SUPPORT_IS_DISABLED && e.code() != ErrorCodes::PATH_ACCESS_DENIED
            && e.code() != ErrorCodes::FILE_DOESNT_EXIST)
            throw;

        LOG_ERROR(
            log,
            "Cannot enumerate the files of the Iceberg table at '{}' that live outside its directory: {}. "
            "The table directory is deleted, but those files are left behind and have to be removed manually.",
            persistent_components.table_path,
            e.displayText());
        return {};
    }
}

void IcebergMetadata::checkCanBeDropped(ContextPtr query_context) const
{
    /// `drop` runs in the background without the query context, so the dropping user's grants are checked here.
    if (!query_context->getSettingsRef()[Setting::data_lake_delete_data_on_drop].value
        || persistent_components.table_root_was_derived)
        return;

    for (const auto & file : collectExternalFilesToDeleteOnDrop(Context::getGlobalContextInstance()))
    {
        if (!isPathWriteGranted(persistent_components.table_location, file.path.serialize(), object_storage, query_context))
            throw Exception(
                ErrorCodes::ACCESS_DENIED,
                "Not enough privileges to drop the Iceberg table: `data_lake_delete_data_on_drop` deletes the file '{}' "
                "outside the table directory, which requires the `WRITE` grant on it",
                file.path);
    }
    external_files_drop_authorized = true;
}

void IcebergMetadata::drop(bool delete_data)
{
    if (!delete_data)
        return;

    /// Skipped rather than refused: this runs after the table is already marked as dropped, so
    /// throwing here only makes `DatabaseCatalog` retry the drop forever.
    if (persistent_components.table_root_was_derived)
    {
        LOG_WARNING(
            log,
            "Keeping the data of the Iceberg table at '{}': it is below the queried path '{}', which also covers "
            "other tables. Drop it while querying the table directory itself to delete the data.",
            persistent_components.path_resolver.getTableRoot(),
            persistent_components.table_path);
        return;
    }

    /// Enumerate external files before deleting the metadata needed to rediscover them on retry.
    auto external_files = collectExternalFilesToDeleteOnDrop(Context::getGlobalContextInstance());
    if (!external_files.empty() && !external_files_drop_authorized)
    {
        LOG_WARNING(
            log,
            "Keeping {} file(s) of the Iceberg table at '{}' that live outside its directory: deleting them was not "
            "authorized by a `DROP` query in this server process. They have to be removed manually.",
            external_files.size(),
            persistent_components.table_path);
        external_files.clear();
    }

    /// Delete leaves first, one per request: a partial batch failure could delete the manifest needed for retry.
    std::reverse(external_files.begin(), external_files.end());
    for (const auto & file : external_files)
    {
        LOG_DEBUG(log, "Removing external file during drop: storage={}, key={}", file.storage->getDescription(), file.key);
        file.storage->removeObjectIfExists(StoredObject(file.key));
    }

    auto files = listFiles(*object_storage, persistent_components.table_path, "", "");
    StoredObjects base_objects;
    base_objects.reserve(files.size());
    for (const auto & file : files)
        base_objects.emplace_back(file);
    const auto base_description = object_storage->getDescription();
    for (const auto & object : base_objects)
        LOG_DEBUG(log, "Removing file during drop: storage={}, key={}", base_description, object.remote_path);
    object_storage->removeObjectsIfExist(base_objects);
}

ColumnMapperPtr IcebergMetadata::getColumnMapperForObject(ObjectInfoPtr object_info) const
{
    IcebergDataObjectInfo * iceberg_object_info = dynamic_cast<IcebergDataObjectInfo *>(object_info.get());
    if (!iceberg_object_info)
        return nullptr;
    chassert(object_info->getFileFormat().has_value());
    if (Poco::toLower(*object_info->getFileFormat()) != "parquet")
        return nullptr;

    const Int32 read_schema_id = getReadSchemaId(*iceberg_object_info);
    const auto name_mapping = getNameMappingOfObject(*iceberg_object_info);
    auto column_mapper
        = persistent_components.schema_processor->getColumnMapperById(read_schema_id, name_mapping ? name_mapping->get() : nullptr);
    /// The columns of a file without field ids have the names of the schema it was written with.
    if (column_mapper && read_schema_id != iceberg_object_info->info.underlying_format_read_schema_id)
        if (auto write_schema_mapper = persistent_components.schema_processor->getColumnMapperById(
                iceberg_object_info->info.underlying_format_read_schema_id, /* name_mapping */ nullptr))
            column_mapper->setWriteSchemaEncoding(write_schema_mapper->getStorageColumnEncoding());
    /// An identity partition value of the file, even NULL, takes precedence over `initial-default`.
    if (column_mapper)
        for (const auto & [column_name, _] : iceberg_object_info->info.identity_partition_columns)
            column_mapper->removeIcebergInitialDefault(column_name);
    return column_mapper;
}

// (TODO): usage of this function is wrong and should be removed completely (it was done as a temporary workaround for a bug which occurred during supporting concurrent SELECTs).
ColumnMapperPtr IcebergMetadata::getColumnMapperForCurrentSchema(StorageMetadataPtr storage_metadata_snapshot, ContextPtr context) const
{
    if (Poco::toLower(write_format) != "parquet")
        return nullptr;
    auto iceberg_table_state = extractIcebergSnapshotIdFromMetadataObject(storage_metadata_snapshot);
    // This is a temporary cludge for cluster functions because now the state on replicas is not synchronized with the primary state on the coordinator
    if (!iceberg_table_state)
    {
        auto [actual_data_snapshot, actual_table_state_snapshot] = getRelevantState(context);
        iceberg_table_state = std::make_shared<TableStateSnapshot>(actual_table_state_snapshot);
    }
    /// The name mapping of the metadata version the query reads.
    const auto metadata_object = getMetadataJSONObject(
        iceberg_table_state->metadata_file_path,
        object_storage,
        persistent_components.metadata_cache,
        context,
        log,
        persistent_components.metadata_compression_method,
        persistent_components.table_uuid);
    auto name_mapping = getMetadataNameMapping(metadata_object);
    /// As in `IcebergIterator`: the mapping has the field ids of the current schema of the metadata.
    if (name_mapping
        && parseTableSchema(metadata_object, *persistent_components.schema_processor, context, log, SchemaParsing::Skip)
            != iceberg_table_state->schema_id)
        name_mapping = nullptr;
    return persistent_components.schema_processor->getColumnMapperById(
        iceberg_table_state->schema_id, name_mapping ? name_mapping->get() : nullptr);
}

std::optional<String> IcebergMetadata::getPartitionKey(ContextPtr local_context, TableStateSnapshot actual_table_state_snapshot) const
{
    auto metadata_object = getMetadataJSONObject(
        actual_table_state_snapshot.metadata_file_path,
        object_storage,
        persistent_components.metadata_cache,
        local_context,
        log,
        persistent_components.metadata_compression_method,
        persistent_components.table_uuid);
    auto [schema, current_schema_id] = parseTableSchemaV2Method(metadata_object);
    return getPartitionKeyStringFromMetadata(
        metadata_object,
        *persistent_components.schema_processor->getClickHouseTableSchemaById(current_schema_id),
        local_context);
}

KeyDescription IcebergMetadata::getSortingKey(ContextPtr local_context, TableStateSnapshot actual_table_state_snapshot) const
{
    auto metadata_object = getMetadataJSONObject(
        actual_table_state_snapshot.metadata_file_path,
        object_storage,
        persistent_components.metadata_cache,
        local_context,
        log,
        persistent_components.metadata_compression_method,
        persistent_components.table_uuid);

    auto [schema, current_schema_id] = parseTableSchemaV2Method(metadata_object);
    auto result = getSortingKeyDescriptionFromMetadata(metadata_object, *persistent_components.schema_processor->getClickHouseTableSchemaById(current_schema_id), local_context);
    /// Only attach the sort-order id when the parsed key is non-empty.  When multi-arg or
    /// unsupported transforms truncate the key to empty, pairing a stale sort_order_id with
    /// an empty key would let `isDataSortedBySortingKey` incorrectly claim data is sorted.
    if (result.definition_ast != nullptr)
    {
        auto sort_order_id = metadata_object->getValue<Int64>(f_default_sort_order_id);
        result.sort_order_id = sort_order_id;
    }
    return result;
}

DataLakeMetadataPtr IcebergMetadata::createWithDeserialization(
    const ObjectStoragePtr & object_storage,
    const StorageObjectStorageConfigurationWeakPtr & configuration,
    const ContextPtr & local_context,
    ReadBuffer & in)
{
    auto log = getLogger("IcebergMetadata");
    Int32 format_version = 0;
    String table_location;
    readVarInt(format_version, in);
    readStringBinary(table_location, in);
    Int32 metadata_compression_method_val = 0;
    readVarInt(metadata_compression_method_val, in);
    auto metadata_compression_method = static_cast<CompressionMethod>(metadata_compression_method_val);
    IcebergMetadataFilesCachePtr cache_ptr = nullptr;
    if (local_context->getSettingsRef()[Setting::use_iceberg_metadata_files_cache])
        cache_ptr = local_context->getIcebergMetadataFilesCache();
    else
        LOG_TRACE(
            log, "Not using in-memory cache for iceberg metadata files, because the setting use_iceberg_metadata_files_cache is false.");
    auto configuration_ptr = configuration.lock();
    if (!configuration_ptr)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Trying to create Iceberg table, but storage configuration is expired");
    auto [standard_persistent_components, latest_metadata]
        = initializePersistentTableComponents(object_storage, configuration_ptr, cache_ptr, local_context, log);
    auto schema_processor = standard_persistent_components.schema_processor;
    auto deserialized_persistent_components = Iceberg::PersistentTableComponents{
        .schema_processor = schema_processor,
        .metadata_cache = standard_persistent_components.metadata_cache,
        .format_version = format_version,
        .table_location = table_location,
        .metadata_compression_method = metadata_compression_method,
        .table_path = standard_persistent_components.table_path,
        .table_uuid = standard_persistent_components.table_uuid,
        .path_resolver = IcebergPathResolver(
            table_location,
            standard_persistent_components.table_path,
            configuration_ptr->getTypeName(),
            configuration_ptr->getNamespace()),
        /// Consistent with the resolver above, which is rooted at `table_path` itself.
        .table_root_was_derived = false,
        .common_namespace = configuration_ptr->getNamespace()};
    auto metadata = std::make_unique<IcebergMetadata>(object_storage, configuration.lock(), std::move(deserialized_persistent_components), local_context, latest_metadata);
    return metadata;
}

SinkToStoragePtr IcebergMetadata::import(
    std::shared_ptr<DataLake::ICatalog> catalog,
    const std::function<void(const std::string &)> & new_file_path_callback,
    SharedHeader sample_block,
    const std::string & iceberg_metadata_json_string,
    const std::optional<FormatSettings> & format_settings,
    ContextPtr context)
{
    Poco::JSON::Parser parser; /// For some reason base/base/JSON.h can not parse this json file
    Poco::Dynamic::Var json = parser.parse(iceberg_metadata_json_string);
    Poco::JSON::Object::Ptr metadata_json = json.extract<Poco::JSON::Object::Ptr>();

    return std::make_shared<IcebergImportSink>(
        catalog, persistent_components, metadata_json, object_storage,
        context, format_settings, write_format, sample_block, data_lake_settings, new_file_path_callback);
}

namespace FailPoints
{
    extern const char iceberg_writes_cleanup[];
    extern const char iceberg_writes_non_retry_cleanup[];
    extern const char iceberg_writes_post_publish_throw[];
}

Poco::JSON::Object::Ptr lookupPartitionSpec(const Poco::JSON::Object::Ptr & meta, Int64 spec_id)
{
    auto specs = meta->getArray(Iceberg::f_partition_specs);
    for (size_t i = 0; i < specs->size(); ++i)
    {
        auto spec = specs->getObject(static_cast<UInt32>(i));
        if (spec->getValue<Int64>(Iceberg::f_spec_id) == spec_id)
            return spec;
    }
    throw Exception(ErrorCodes::METADATA_MISMATCH,
        "Partition spec with id {} not found in table metadata", spec_id);
}

Poco::JSON::Object::Ptr lookupSchema(const Poco::JSON::Object::Ptr & meta, Int64 schema_id)
{
    auto schemas = meta->getArray(Iceberg::f_schemas);
    for (size_t i = 0; i < schemas->size(); ++i)
    {
        auto schema = schemas->getObject(static_cast<UInt32>(i));
        if (schema->getValue<Int32>(Iceberg::f_schema_id) == schema_id)
            return schema;
    }

    throw Exception(ErrorCodes::METADATA_MISMATCH,
        "Schema with id {} not found in table metadata", schema_id);
}

namespace
{

/// Derive the Iceberg partition tuple for an exported part from a representative source row.
/// The MergeTree `partition.value` is the source partition-key expression result; it is neither
/// cast to the destination column types nor expressed through the Iceberg transform, so it must
/// not be written to metadata directly. Within a MergeTree partition the transform result is
/// constant, so a single representative value per partition-source column (taken from the part's
/// minmax block) suffices: cast it to the destination column type and run the same transform the
/// data uses. The result is transform-correct and consistent with the exported data files.
std::vector<Field> recomputeExportPartitionValues(
    ChunkPartitioner & partitioner,
    const SharedHeader & sample_block,
    const Block & partition_source_block)
{
    const auto & partition_columns = partitioner.getColumns();
    if (partition_columns.empty())
        return {};

    for (const auto & column_name : partition_columns)
        if (!partition_source_block.has(column_name))
            throw Exception(ErrorCodes::LOGICAL_ERROR,
                "Partition source column '{}' required by the Iceberg partition transform is missing "
                "from the representative source block while committing an export.", column_name);

    Columns columns;
    columns.reserve(sample_block->columns());
    for (size_t i = 0; i < sample_block->columns(); ++i)
    {
        const auto & dest_column = sample_block->getByPosition(i);
        if (partition_source_block.has(dest_column.name))
        {
            const auto & source = partition_source_block.getByName(dest_column.name);
            ColumnWithTypeAndName representative{source.column->cut(0, 1), source.type, source.name};
            columns.push_back(castColumn(representative, dest_column.type));
        }
        else
        {
            auto column = dest_column.type->createColumn();
            column->insertDefault();
            columns.push_back(std::move(column));
        }
    }

    auto partitioned = partitioner.partitionChunk(Chunk(std::move(columns), 1));
    if (partitioned.size() != 1)
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "Recomputing Iceberg partition values produced {} partitions for a single representative row; "
            "a MergeTree partition must map to exactly one Iceberg partition.", partitioned.size());

    const auto & key = partitioned.front().first;
    return std::vector<Field>(key.begin(), key.end());
}

}

std::optional<IStorage::ExportPartitionCommitInfo> IcebergMetadata::commitImportPartitionTransactionImpl(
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
    ContextPtr context)
{
    /// this check also exists here because the metadata might have been updated upon retry attempts.
    if (isExportPartitionTransactionAlreadyCommitted(metadata, transaction_id))
    {
        LOG_INFO(log,
            "Export transaction {} already committed, skipping re-commit",
            transaction_id);
        /// Surface a sentinel so the caller treats this as a successful attempt (non-empty
        /// commit info), persists a commit_info znode, and makes the situation visible in
        /// system.partition_exports.committed_metadata_file. We do not know the
        /// original committer's paths from here.
        IStorage::ExportPartitionCommitInfo already_committed_info;
        already_committed_info.iceberg_metadata_file = "<committed in a previous run, paths unavailable>";
        return already_committed_info;
    }

    const auto & resolver = persistent_components.path_resolver;

    auto metadata_info = filename_generator.generateMetadataPathWithInfo();
    const auto storage_metadata_name = resolver.resolve(metadata_info.path);

    Int64 parent_snapshot = -1;
    if (metadata->has(Iceberg::f_current_snapshot_id))
        parent_snapshot = metadata->getValue<Int64>(Iceberg::f_current_snapshot_id);

    auto [new_snapshot, manifest_list_path] = MetadataGenerator(metadata).generateNextMetadata(
        filename_generator, resolver.reverseResolve(metadata_file_path), parent_snapshot, total_data_files, total_rows, total_chunks_size, total_data_files, /* added_delete_files */0, /* num_deleted_rows */0);
    const auto storage_manifest_list_name = resolver.resolve(manifest_list_path);

    /// Embed the stable transaction identifier in the snapshot summary so that a retry after crash
    /// can detect the commit already happened by scanning the live snapshots array, without extra S3
    /// files. The field is a ClickHouse extension; Spark/Flink readers ignore unknown summary keys.
    new_snapshot->getObject(Iceberg::f_summary)->set(
        Iceberg::f_clickhouse_export_partition_transaction_id, transaction_id);

    Iceberg::IcebergPathFromMetadata manifest_entry_path;
    String storage_manifest_entry_name;
    Int64 manifest_lengths = 0;

    /// Tracks whether the snapshot has become visible to readers.
    /// For the file-based layout that happens as soon as writeMetadataFileAndVersionHint
    /// succeeds; for a catalog layout it happens when catalog->updateMetadata succeeds.
    /// Once published, the manifest entry / manifest list are referenced by the live
    /// snapshot and must NOT be deleted by the outer failure cleanup, otherwise the
    /// already-published snapshot becomes unreadable.
    bool published = false;

    auto cleanup = [&](bool retry_because_of_metadata_conflict)
    {
        /// We can't cleanup the data files upon retry even if retry_because_of_metadata_conflict == false
        /// because this replica or some other replica might attempt to commit the same transaction later
        /// todo arthur: in the future, we should consider failing the entire task if retry_because_of_metadata_conflict = true

        object_storage->removeObjectIfExists(StoredObject(storage_manifest_entry_name));
        object_storage->removeObjectIfExists(StoredObject(storage_manifest_list_name));

        if (retry_because_of_metadata_conflict)
        {
            MetadataFileWithInfo latest_metadata_file_info;
            if (catalog && catalog->isTransactional())
            {
                const auto & [namespace_name, table_name] = DataLake::parseTableName(table_id.getTableName());
                DataLake::TableMetadata table_metadata = DataLake::TableMetadata().withLocation().withDataLakeSpecificProperties();
                catalog->getTableMetadata(namespace_name, table_name, context, table_metadata);

                auto table_specific_properties = table_metadata.getDataLakeSpecificProperties();
                if (!table_specific_properties.has_value() || table_specific_properties->iceberg_metadata_file_location.empty())
                    throw Exception(ErrorCodes::LOGICAL_ERROR, "Catalog didn't return iceberg metadata location for table {}.{}", namespace_name, table_name);

                String metadata_path = table_metadata.getMetadataLocation(table_specific_properties->iceberg_metadata_file_location);
                if (!metadata_path.starts_with(persistent_components.table_path))
                    metadata_path = std::filesystem::path(persistent_components.table_path) / metadata_path;
                latest_metadata_file_info = Iceberg::getMetadataFileAndVersion(metadata_path);
            }
            else
            {
                latest_metadata_file_info = getLatestOrExplicitMetadataFileAndVersion(
                    object_storage,
                    persistent_components.table_path,
                    data_lake_settings,
                    persistent_components.metadata_cache,
                    context,
                    getLogger("IcebergWrites").get(),
                    persistent_components.table_uuid,
                    persistent_components.metadata_compression_method,
                    true);
            }

            auto [last_version, metadata_path, compression_method] = latest_metadata_file_info;

            LOG_DEBUG(log, "Rereading metadata file {} with version {}", metadata_path, last_version);

            filename_generator.setVersion(last_version + 1);
            filename_generator.setCompressionMethod(compression_method);

            metadata = deepCopy(getMetadataJSONObject(
                metadata_path,
                object_storage,
                persistent_components.metadata_cache,
                context,
                getLogger("IcebergMetadata"),
                compression_method,
                persistent_components.table_uuid));
            metadata_file_path = metadata_path;

            /// For the export path the schema and partition spec are fixed at the start of the
            /// operation (saved in ZooKeeper). If either changed we must fail immediately —
            /// the caller has to restart the export from scratch.
            const auto new_schema_id = metadata->getValue<Int64>(Iceberg::f_current_schema_id);
            if (new_schema_id != original_schema_id)
                throw Exception(ErrorCodes::METADATA_MISMATCH,
                    "Table schema changed during export (expected schema {}, got {}). Restart the export operation.",
                    original_schema_id, new_schema_id);

            const Int64 new_partition_spec_id = metadata->getValue<Int64>(Iceberg::f_default_spec_id);
            if (new_partition_spec_id != partition_spec_id)
                throw Exception(ErrorCodes::METADATA_MISMATCH,
                    "Partition spec changed during export (expected spec {}, got {}). Restart the export operation.",
                    partition_spec_id, new_partition_spec_id);

            partition_spec = lookupPartitionSpec(metadata, partition_spec_id);

            /// partition_values, partition_columns, partition_types, and
            /// data_file_paths are all fixed from the saved state — no update needed.
        }
    };

    try
    {
        manifest_entry_path = filename_generator.generateManifestEntryName();
        storage_manifest_entry_name = resolver.resolve(manifest_entry_path);

        auto buffer_manifest_entry = object_storage->writeObject(
            StoredObject(storage_manifest_entry_name), WriteMode::Rewrite, std::nullopt, DBMS_DEFAULT_BUFFER_SIZE, context->getWriteSettings());

        try
        {
            fiu_do_on(FailPoints::iceberg_writes_non_retry_cleanup,
            {
                throw Exception(ErrorCodes::BAD_ARGUMENTS, "Failpoint for cleanup enabled");
            });

            std::vector<Iceberg::IcebergPathFromMetadata> data_file_metadata_paths;
            data_file_metadata_paths.reserve(data_file_paths.size());
            for (const auto & data_file_path : data_file_paths)
                data_file_metadata_paths.push_back(Iceberg::IcebergPathFromMetadata::deserialize(data_file_path));

            generateManifestFile(
                metadata,
                partition_columns,
                partition_values,
                partition_types,
                data_file_metadata_paths,
                /* data_file_row_counts */ {},
                /* data_file_byte_counts */ {},
                std::nullopt,  /// per_file_stats is filled, no need for the generic aggregate
                sample_block,
                new_snapshot,
                write_format,
                partition_spec,
                partition_spec_id,
                *buffer_manifest_entry,
                Iceberg::FileContentType::DATA,
                /* user_defined_sequence_number */ std::nullopt,
                /* user_defined_snapshot_id */ std::nullopt,
                /* data_file_formats */ {},
                /* per_file_statistics */ {},
                /* data_file_sort_order_ids */ {},
                /* per_file_entry_lineage */ {},
                /* schema_to_serialize */ nullptr,
                /* per_file_fresh_statistics */ nullptr,
                per_file_stats);
            buffer_manifest_entry->finalize();
            manifest_lengths += buffer_manifest_entry->count();
        }
        catch (...)
        {
            cleanup(false);
            throw;
        }

        {
            auto buffer_manifest_list = object_storage->writeObject(
                StoredObject(storage_manifest_list_name), WriteMode::Rewrite, std::nullopt, DBMS_DEFAULT_BUFFER_SIZE, context->getWriteSettings());

            try
            {
                generateManifestList(
                    resolver, metadata, object_storage, *external_storages, context, {manifest_entry_path}, new_snapshot, {manifest_lengths}, *buffer_manifest_list, Iceberg::FileContentType::DATA, true,
                    /* per_entry_content_types */ {},
                    /* entry_counts */ {},
                    /* carry_forward_manifest_paths */ {},
                    /* entry_partition_spec_ids */ {},
                    /* entry_partition_summaries */ {},
                    /* previous_manifest_actions */ {},
                    /* entry_row_counts */ {total_rows});
                buffer_manifest_list->finalize();
            }
            catch (...)
            {
                cleanup(false);
                throw;
            }
        }

        {
            std::string json_representation = stringifyJSON(metadata, 4);

            LOG_DEBUG(log, "Writing new metadata file {}", storage_metadata_name);
            auto hint_path = filename_generator.generateVersionHint();
            if (!writeMetadataFileAndVersionHint(
                    resolver,
                    metadata_info,
                    json_representation,
                    hint_path,
                    object_storage,
                    context,
                    data_lake_settings[DataLakeStorageSetting::iceberg_use_version_hint]))
            {
                LOG_DEBUG(log, "Failed to write metadata {}, retrying", storage_metadata_name);
                cleanup(true);
                return {};
            }

            LOG_DEBUG(log, "Metadata file {} written", storage_metadata_name);

            if (catalog)
            {
                String catalog_filename = metadata_info.path.serialize();
                if (!catalog_filename.starts_with(blob_storage_type_name))
                    catalog_filename = blob_storage_type_name + "://" + blob_storage_namespace_name + "/" + catalog_filename;

                const auto & [namespace_name, table_name] = DataLake::parseTableName(table_id.getTableName());
                if (!catalog->updateMetadata(namespace_name, table_name, catalog_filename, new_snapshot, context->getForwardedAuthToken()))
                {
                    cleanup(true);
                    return {};
                }

                /// Catalog has accepted the commit - the new snapshot is now live and references
                /// storage_manifest_entry_name / storage_manifest_list_name. From here on, any
                /// failure must NOT delete those files.
                published = true;
            }
            else
            {
                /// File-based layout: the snapshot becomes visible via the metadata file and
                /// version hint that were just written above. From here on, any failure must
                /// NOT delete manifest entry / manifest list.
                published = true;
            }
        }

        /// Fault-injection hook that simulates an exception in the trailing post-publish
        /// region (e.g. failure in metadata-cache invalidation). Must be placed AFTER
        /// `published = true` to exercise the exception-safety guard in the outer catch.
        fiu_do_on(FailPoints::iceberg_writes_post_publish_throw,
        {
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Failpoint iceberg_writes_post_publish_throw enabled");
        });

        if (persistent_components.metadata_cache)
        {
            /// If there's an active metadata cache
            /// We can't just cache 'our' written version as latest, because it could've been overwritten by a concurrent catalog update
            /// This is why, we are safely invalidating the cache, and the very next reader will get the most up-to-date latest version
            persistent_components.metadata_cache->remove(persistent_components.table_path);
            if (persistent_components.table_uuid)
                persistent_components.metadata_cache->remove(*persistent_components.table_uuid);
        }
    }
    catch (...)
    {
        if (published)
        {
            /// Commit has already become visible to readers. The failure is in trailing
            /// post-publish work (e.g. metadata-cache invalidation). Running cleanup()
            /// here would delete manifest files referenced by the published snapshot
            /// and corrupt it. Log and swallow - any transient state (stale cache)
            /// is self-healing on subsequent reads. Surface the published paths anyway
            /// so the partition export task can persist them in ZooKeeper.
            tryLogCurrentException(log,
                "Post-publish work failed after Iceberg snapshot was committed; "
                "skipping manifest cleanup to preserve published snapshot");
            IStorage::ExportPartitionCommitInfo published_info;
            published_info.iceberg_metadata_file = resolver.resolve(metadata_info.path);
            published_info.iceberg_manifest_list = storage_manifest_list_name;
            published_info.iceberg_manifest_file = storage_manifest_entry_name;
            return published_info;
        }

        LOG_ERROR(log, "Failed to commit import partition transaction: {}", getCurrentExceptionMessage(false));
        cleanup(false);
        throw;
    }

    /// Record the storage paths of the files we just published so the partition
    /// export task can persist them in ZooKeeper for observability. Only set here
    /// (not on the retry / "already committed" paths) so the struct reflects
    /// exactly what this attempt produced.
    IStorage::ExportPartitionCommitInfo published_info;
    published_info.iceberg_metadata_file = resolver.resolve(metadata_info.path);
    published_info.iceberg_manifest_list = storage_manifest_list_name;
    published_info.iceberg_manifest_file = storage_manifest_entry_name;
    return published_info;
}

IStorage::ExportPartitionCommitInfo IcebergMetadata::commitExportPartitionTransaction(
    std::shared_ptr<DataLake::ICatalog> catalog,
    const StorageID & table_id,
    const String & transaction_id,
    Int64 original_schema_id,
    Int64 partition_spec_id,
    const Block & partition_source_block,
    SharedHeader sample_block,
    const std::vector<String> & data_file_paths,
    StorageObjectStorageConfigurationPtr configuration,
    ContextPtr context)
{

    MetadataFileWithInfo updated_metadata_file_info = getLatestOrExplicitMetadataFileAndVersion(
        object_storage,
        persistent_components.table_path,
        data_lake_settings,
        persistent_components.metadata_cache,
        context,
        getLogger("IcebergMetadata").get(),
        persistent_components.table_uuid,
        persistent_components.metadata_compression_method,
        true);

    /// Latest metadata is ALWAYS necessary to commit - but we abort in case schema or partition spec changed
    Poco::JSON::Object::Ptr metadata = deepCopy(getMetadataJSONObject(
        updated_metadata_file_info.path,
        object_storage,
        persistent_components.metadata_cache,
        context,
        getLogger("IcebergMetadata"),
        updated_metadata_file_info.compression_method,
        persistent_components.table_uuid));

    if (isExportPartitionTransactionAlreadyCommitted(metadata, transaction_id))
    {
        LOG_INFO(log,
            "Export transaction {} already committed, skipping re-commit",
            transaction_id);
        IStorage::ExportPartitionCommitInfo already_committed_info;
        already_committed_info.iceberg_metadata_file = "<committed in a previous run, paths unavailable>";
        return already_committed_info;
    }

    /// Fail fast if the table schema or partition spec changed between export-start and commit.
    /// The exported data files and partition values were produced against the original spec;
    const auto latest_schema_id = metadata->getValue<Int64>(Iceberg::f_current_schema_id);
    if (latest_schema_id != original_schema_id)
        throw Exception(ErrorCodes::METADATA_MISMATCH,
            "Table schema changed before export could commit (expected schema {}, got {}). "
            "Restart the export operation.",
            original_schema_id, latest_schema_id);

    const auto latest_spec_id = metadata->getValue<Int64>(Iceberg::f_default_spec_id);
    if (latest_spec_id != partition_spec_id)
        throw Exception(ErrorCodes::METADATA_MISMATCH,
            "Partition spec changed before export could commit (expected spec {}, got {}). "
            "Restart the export operation.",
            partition_spec_id, latest_spec_id);

    /// Derive partition_columns and partition_types from the schema and partition spec.
    /// The IDs are validated equal above so derivation from the latest metadata yields
    /// the same result as from the original ZK-pinned snapshot.

    const auto schema = lookupSchema(metadata, original_schema_id);

    auto partition_spec = lookupPartitionSpec(metadata, partition_spec_id);

    ChunkPartitioner partitioner(partition_spec->getArray(Iceberg::f_fields), schema->getArray(Iceberg::f_fields), context, sample_block);

    const auto partition_columns = partitioner.getColumns();
    const auto partition_types = partitioner.getResultTypes();

    /// Recompute the partition tuple via the destination transform so the metadata partition
    /// value matches the exported data (rather than the raw source MergeTree partition value).
    const auto partition_values = recomputeExportPartitionValues(partitioner, sample_block, partition_source_block);

    const auto metadata_compression_method = persistent_components.metadata_compression_method;

    /// Generated paths are always expressed relative to the table location, the conversion
    /// to a real storage path is done by `persistent_components.path_resolver`.
    FileNamesGenerator filename_generator(
        persistent_components.path_resolver.getTableLocation(),
        (catalog != nullptr && catalog->isTransactional()),
        metadata_compression_method,
        write_format);

    filename_generator.setVersion(updated_metadata_file_info.version + 1);

    /// Load per-file sidecar stats, necessary to populate the manifest file stats.
    std::vector<IcebergSerializedFileStats> per_file_stats;
    const Int64 total_data_files = static_cast<Int64>(data_file_paths.size());
    Int64 total_rows = 0;
    Int64 total_chunks_size = 0;
    per_file_stats.reserve(data_file_paths.size());
    for (const auto & path : data_file_paths)
    {
        /// The sidecar is next to the data file, at the storage key the writer resolved the registered path to.
        const auto sidecar_path = getIcebergExportPartSidecarStoragePath(
            persistent_components.path_resolver.resolve(Iceberg::IcebergPathFromMetadata::deserialize(path)));
        auto stats = readDataFileSidecar(sidecar_path, object_storage, context);
        total_rows += stats.record_count;
        total_chunks_size += stats.file_size_in_bytes;

        per_file_stats.push_back(std::move(stats));
    }

    String metadata_file_path = updated_metadata_file_info.path;
    size_t attempt = 0;
    while (attempt < MAX_TRANSACTION_RETRIES)
    {
        auto commit_info = commitImportPartitionTransactionImpl(
                filename_generator,
                metadata,
                metadata_file_path,
                partition_spec,
                transaction_id,
                original_schema_id,
                partition_spec_id,
                partition_values,
                partition_columns,
                partition_types,
                sample_block,
                data_file_paths,
                per_file_stats,
                total_data_files,
                total_rows,
                total_chunks_size,
                catalog,
                table_id,
                configuration->getTypeName(),
                configuration->getNamespace(),
                context);

        if (commit_info)
            return *commit_info;

        ++attempt;
    }

    throw Exception(ErrorCodes::UNFINISHED,
        "Failed to commit export partition transaction after {} attempts due to repeated metadata conflicts.",
        attempt);
}

Poco::JSON::Object::Ptr IcebergMetadata::getMetadataJSON(ContextPtr local_context) const
{
    auto [actual_data_snapshot, actual_table_state_snapshot] = getRelevantState(local_context);
    return getMetadataJSONObject(
        actual_table_state_snapshot.metadata_file_path,
        object_storage,
        persistent_components.metadata_cache,
        local_context,
        log,
        persistent_components.metadata_compression_method,
        persistent_components.table_uuid);
}

std::shared_ptr<const IcebergMetadata::ExportDestinationInfo>
IcebergMetadata::getExportDestinationInfo(const std::string & iceberg_metadata_json_string, ContextPtr context) const
{
    {
        std::lock_guard lock(export_destination_cache_mutex);
        for (const auto & [cached_json, cached_info] : export_destination_cache)
            if (cached_json == iceberg_metadata_json_string)
                return cached_info;
    }

    Poco::JSON::Parser parser; /// For some reason base/base/JSON.h can not parse this json file
    const auto metadata_json = parser.parse(iceberg_metadata_json_string).extract<Poco::JSON::Object::Ptr>();

    auto info = std::make_shared<ExportDestinationInfo>();
    info->schema_id = metadata_json->getValue<Int64>(Iceberg::f_current_schema_id);
    info->spec_id = metadata_json->getValue<Int64>(Iceberg::f_default_spec_id);

    /// A scratch processor: the live one of the table is not touched. It derives the columns the way a reader does, for
    /// example `int` is `Int32` and `long` is `Int64`. The table already exists with these types, so geometry and
    /// geography are accepted without `allow_experimental_geo_types_in_iceberg`, which a replica may not have set.
    IcebergSchemaProcessor schema_processor(
        context,
        /* allow_geo_parser_ */ true,
        persistent_components.schema_processor->useClickHouseTypeAnnotations());
    schema_processor.addIcebergTableSchema(
        lookupSchema(metadata_json, info->schema_id),
        context,
        getClickHouseTypeAnnotations(metadata_json, static_cast<Int32>(info->schema_id)));
    info->columns = *schema_processor.getClickHouseTableSchemaById(static_cast<Int32>(info->schema_id));

    std::lock_guard lock(export_destination_cache_mutex);
    for (const auto & [cached_json, cached_info] : export_destination_cache)
        if (cached_json == iceberg_metadata_json_string)
            return cached_info;

    if (export_destination_cache.size() >= export_destination_cache_capacity)
        export_destination_cache.erase(export_destination_cache.begin());
    export_destination_cache.emplace_back(iceberg_metadata_json_string, info);
    return info;
}

void IcebergMetadata::checkExportDestinationUnchanged(const std::string & iceberg_metadata_json_string, ContextPtr context) const
{
    const auto pinned = getExportDestinationInfo(iceberg_metadata_json_string, context);

    /// The latest metadata version is looked up through the metadata files cache, which every part task of the table on
    /// this node shares. A version younger than the staleness window is reused, so a node lists the table at most once
    /// per window however many parts it exports. A window of 0 reads the latest version for every part.
    auto window_context = Context::createCopy(context);
    window_context->setSetting("iceberg_metadata_staleness_ms", context->getSettingsRef()[Setting::export_merge_tree_part_check_destination_schema_staleness_ms].value);
    const auto latest_metadata_file = getLatestOrExplicitMetadataFileAndVersion(
        object_storage,
        persistent_components.table_path,
        data_lake_settings,
        persistent_components.metadata_cache,
        window_context,
        log.get(),
        persistent_components.table_uuid,
        persistent_components.metadata_compression_method,
        /* force_fetch_latest_metadata= */ false);

    /// A metadata file never changes, so its ids are read and parsed once, for as long as it is the latest one.
    LatestExportDestinationIds latest;
    {
        std::lock_guard lock(export_destination_cache_mutex);
        if (export_latest_ids && export_latest_ids->metadata_path == latest_metadata_file.path)
            latest = *export_latest_ids;
    }

    if (latest.metadata_path.empty())
    {
        const auto latest_metadata = getMetadataJSONObject(
            latest_metadata_file.path,
            object_storage,
            persistent_components.metadata_cache,
            context,
            log,
            latest_metadata_file.compression_method,
            persistent_components.table_uuid);

        latest.metadata_path = latest_metadata_file.path;
        latest.schema_id = latest_metadata->getValue<Int64>(Iceberg::f_current_schema_id);
        latest.spec_id = latest_metadata->getValue<Int64>(Iceberg::f_default_spec_id);

        std::lock_guard lock(export_destination_cache_mutex);
        export_latest_ids = latest;
    }

    if (latest.schema_id != pinned->schema_id)
        throw Exception(ErrorCodes::METADATA_MISMATCH,
            "Table schema changed after the export was scheduled (expected schema {}, got {}). "
            "Restart the export operation.",
            pinned->schema_id, latest.schema_id);

    if (latest.spec_id != pinned->spec_id)
        throw Exception(ErrorCodes::METADATA_MISMATCH,
            "Partition spec changed after the export was scheduled (expected spec {}, got {}). "
            "Restart the export operation.",
            pinned->spec_id, latest.spec_id);
}

NamesAndTypesList IcebergMetadata::getExportDestinationColumns(const std::string & iceberg_metadata_json_string, ContextPtr context) const
{
    return getExportDestinationInfo(iceberg_metadata_json_string, context)->columns;
}

}

#endif
