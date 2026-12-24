#include <Storages/MergeTree/ExportPartitionUtils.h>
#include <Access/Common/AccessFlags.h>
#include <Access/Common/AccessType.h>
#include <Access/ForwardedAuthToken.h>
#include <Common/ZooKeeper/ZooKeeper.h>
#include <Common/ProfileEvents.h>
#include <Common/FailPoint.h>
#include <Common/escapeForFileName.h>
#include <Common/logger_useful.h>
#include "Storages/ExportReplicatedMergeTreePartitionManifest.h"
#include "Storages/ExportReplicatedMergeTreePartitionTaskEntry.h"
#include <Storages/MergeTree/MergeTreeData.h>
#include <Storages/MergeTree/MergeTreePartitionExportTask.h>
#if USE_AVRO
#include <Databases/DataLake/ICatalog.h>
#include <Storages/ObjectStorage/StorageObjectStorage.h>
#include <Storages/ObjectStorage/StorageObjectStorageCluster.h>
#endif
#include <Parsers/IAST.h>
#include <algorithm>
#include <limits>
#include <filesystem>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <Common/Base64.h>
#include <Common/FieldBinaryEncoding.h>
#include <Core/Block.h>
#include <Core/Settings.h>
#include <DataTypes/DataTypeFactory.h>
#include <IO/ReadBufferFromString.h>
#include <IO/WriteBufferFromString.h>
#include <Poco/JSON/Array.h>
#include <Poco/JSON/Object.h>
#include <Poco/JSON/Parser.h>
#include <DataTypes/DataTypeArray.h>
#include <DataTypes/DataTypeLowCardinality.h>
#include <DataTypes/DataTypeMap.h>
#include <DataTypes/DataTypeNullable.h>
#include <DataTypes/DataTypeTuple.h>
#include <DataTypes/Utils.h>
#include <Functions/FunctionHelpers.h>
#include <Interpreters/ActionsDAG.h>
#include <Interpreters/Context.h>
#include <Interpreters/DatabaseCatalog.h>
#include <Interpreters/ExpressionActions.h>
#include <Processors/QueryPlan/Optimizations/actionsDAGUtils.h>
#include <Storages/ColumnsDescription.h>
#include <Storages/KeyDescription.h>
#include <Storages/MergeTree/IMergeTreeDataPart.h>
#include <Parsers/ASTFunction.h>
#include <Parsers/ASTExpressionList.h>
#include <Parsers/ASTOrderByElement.h>
#include <Poco/String.h>
#include <fmt/ranges.h>
#include <Functions/CastOverloadResolver.h>
#include <Functions/IFunction.h>
#include <Interpreters/castColumn.h>
#include <Storages/ColumnsDescription.h>

#if USE_AVRO
#include <Storages/ObjectStorage/DataLakes/Iceberg/ChunkPartitioner.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Constant.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergMetadata.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/ManifestFilesPruning.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Utils.h>
#endif

namespace ProfileEvents
{
    extern const Event ExportPartitionZooKeeperRequests;
    extern const Event ExportPartitionZooKeeperGet;
    extern const Event ExportPartitionZooKeeperGetChildren;
    extern const Event ExportPartitionZooKeeperSet;
    extern const Event ExportPartitionZooKeeperCreate;
    extern const Event ExportPartitionZooKeeperMulti;
}

namespace DB
{

namespace ErrorCodes
{
    extern const int FAULT_INJECTED;
    extern const int BAD_ARGUMENTS;
    extern const int NO_SUCH_DATA_PART;
    extern const int UNKNOWN_TABLE;
    extern const int MEMORY_LIMIT_EXCEEDED;
    extern const int QUERY_WAS_CANCELLED;
    extern const int ABORTED;
    extern const int CATALOG_USER_TOKEN_NOT_AVAILABLE;
    extern const int CORRUPTED_DATA;
    extern const int NETWORK_ERROR;
    extern const int LOGICAL_ERROR;
    extern const int NOT_IMPLEMENTED;
    extern const int SUPPORT_IS_DISABLED;
    extern const int TYPE_MISMATCH;
    extern const int CANNOT_CONVERT_TYPE;
    extern const int CANNOT_INSERT_NULL_IN_ORDINARY_COLUMN;
    extern const int ILLEGAL_TYPE_OF_ARGUMENT;
    extern const int ILLEGAL_COLUMN;
    extern const int NUMBER_OF_COLUMNS_DOESNT_MATCH;
    extern const int THERE_IS_NO_COLUMN;
    extern const int INCOMPATIBLE_COLUMNS;
    extern const int NO_SUCH_COLUMN_IN_TABLE;
    extern const int FILE_ALREADY_EXISTS;
    extern const int METADATA_MISMATCH;
    extern const int CANNOT_PARSE_TEXT;
    extern const int CANNOT_PARSE_NUMBER;
    extern const int CANNOT_PARSE_DATE;
    extern const int CANNOT_PARSE_DATETIME;
    extern const int CANNOT_PARSE_BOOL;
    extern const int CANNOT_PARSE_UUID;
    extern const int CANNOT_PARSE_IPV4;
    extern const int CANNOT_PARSE_IPV6;
    extern const int CANNOT_PARSE_QUOTED_STRING;
    extern const int CANNOT_PARSE_ESCAPE_SEQUENCE;
    extern const int CANNOT_PARSE_INPUT_ASSERTION_FAILED;
    extern const int CANNOT_PARSE_DOMAIN_VALUE_FROM_STRING;
    extern const int VALUE_IS_OUT_OF_RANGE_OF_DATA_TYPE;
    extern const int ATTEMPT_TO_READ_AFTER_EOF;
    extern const int CANNOT_READ_ARRAY_FROM_TEXT;
    extern const int DECIMAL_OVERFLOW;
}

namespace Setting
{
#if USE_AVRO
    extern const SettingsBool allow_insert_into_iceberg;
    extern const SettingsTimezone iceberg_partition_timezone;
#endif
    extern const SettingsMergeTreePartExportSchemaMatchMode export_merge_tree_part_schema_match_mode;
    extern const SettingsBool export_merge_tree_part_ignore_extra_source_columns;
}

namespace FailPoints
{
    extern const char iceberg_export_after_commit_before_zk_completed[];
    extern const char export_partition_commit_always_throw[];
}

namespace fs = std::filesystem;

namespace ExportPartitionUtils
{
    bool isNonRetryableExportError(int code)
    {
        /// Deterministic failures where retrying cannot possibly succeed (schema/type
        /// incompatibilities, unsupported features, programming errors). Everything else
        /// (memory limits, network/object-storage/Keeper transient errors, ...) is retryable.
        /// `QUERY_WAS_CANCELLED` is handled separately by the caller and never reaches here.
        ///
        /// ErrorCodes values are runtime `extern const int`, not constant expressions, so they
        /// cannot be used as `switch` labels; compare against a static set instead.
        static const std::unordered_set<int> non_retryable_codes = {
            ErrorCodes::BAD_ARGUMENTS,
            ErrorCodes::TYPE_MISMATCH,
            ErrorCodes::CANNOT_CONVERT_TYPE,
            ErrorCodes::CANNOT_INSERT_NULL_IN_ORDINARY_COLUMN,
            ErrorCodes::ILLEGAL_TYPE_OF_ARGUMENT,
            ErrorCodes::ILLEGAL_COLUMN,
            ErrorCodes::NUMBER_OF_COLUMNS_DOESNT_MATCH,
            ErrorCodes::THERE_IS_NO_COLUMN,
            ErrorCodes::INCOMPATIBLE_COLUMNS,
            ErrorCodes::NO_SUCH_COLUMN_IN_TABLE,
            ErrorCodes::NOT_IMPLEMENTED,
            ErrorCodes::SUPPORT_IS_DISABLED,
            ErrorCodes::LOGICAL_ERROR,
            ErrorCodes::FILE_ALREADY_EXISTS,
            ErrorCodes::METADATA_MISMATCH,
            ErrorCodes::CANNOT_PARSE_TEXT,
            ErrorCodes::CANNOT_PARSE_NUMBER,
            ErrorCodes::CANNOT_PARSE_DATE,
            ErrorCodes::CANNOT_PARSE_DATETIME,
            ErrorCodes::CANNOT_PARSE_BOOL,
            ErrorCodes::CANNOT_PARSE_UUID,
            ErrorCodes::CANNOT_PARSE_IPV4,
            ErrorCodes::CANNOT_PARSE_IPV6,
            ErrorCodes::CANNOT_PARSE_QUOTED_STRING,
            ErrorCodes::CANNOT_PARSE_ESCAPE_SEQUENCE,
            ErrorCodes::CANNOT_PARSE_INPUT_ASSERTION_FAILED,
            ErrorCodes::CANNOT_PARSE_DOMAIN_VALUE_FROM_STRING,
            ErrorCodes::VALUE_IS_OUT_OF_RANGE_OF_DATA_TYPE,
            ErrorCodes::ATTEMPT_TO_READ_AFTER_EOF,
            ErrorCodes::CANNOT_READ_ARRAY_FROM_TEXT,
            ErrorCodes::DECIMAL_OVERFLOW,
        };
        return non_retryable_codes.contains(code);
    }

    bool isNonRetryablePlainExportError(int code)
    {
        /// There is a single server, so an unusable service identity of a catalog destination will not become usable
        /// on another replica. Failing the task tells the user right away. The replicated export keeps it retryable,
        /// because a peer replica may be set up differently.
        return isNonRetryableExportError(code)
            || code == ErrorCodes::UNKNOWN_TABLE
            || code == ErrorCodes::NO_SUCH_DATA_PART
            || code == ErrorCodes::CATALOG_USER_TOKEN_NOT_AVAILABLE;
    }

    size_t computeRetryBackoffSeconds(size_t retry_count, size_t initial_backoff_seconds, size_t max_backoff_seconds)
    {
        const size_t initial = std::min(initial_backoff_seconds, max_backoff_seconds);

        if (retry_count <= 1 || initial == 0)
            return initial;

        const size_t shift = retry_count - 1;

        /// If shifting would overflow size_t, the result is certainly clamped to the cap.
        static constexpr size_t bits = sizeof(size_t) * 8;
        if (shift >= bits)
            return max_backoff_seconds;

        const size_t headroom = std::numeric_limits<size_t>::max() >> shift;
        if (initial > headroom)
            return max_backoff_seconds;

        return std::min(initial << shift, max_backoff_seconds);
    }

    bool isExportTaskTimedOut(time_t create_time, size_t timeout_seconds, time_t now)
    {
        if (timeout_seconds == 0)
            return false;
        if (now <= create_time)
            return false;

        /// Compare elapsed seconds instead of `create_time + timeout`. A UInt64 timeout that does
        /// not fit in time_t would wrap to a negative deadline and look expired on the first tick.
        return static_cast<UInt64>(now) - static_cast<UInt64>(create_time) > timeout_seconds;
    }

    Block getPartitionSourceBlock(MergeTreeData & storage, const MergeTreeData::DataPartsVector & parts, const String & partition_id)
    {
        IMergeTreeDataPart::MinMaxIndex minmax;
        for (const auto & part : parts)
            minmax.merge(*part->getMinMaxIndex());

        if (!minmax.initialized)
            throw Exception(ErrorCodes::NO_SUCH_DATA_PART,
                "Cannot find any of the exported parts for partition_id '{}' to derive Iceberg partition "
                "values. They may have been merged and cleaned up before this commit, or are not present "
                "on this replica.",
                partition_id);

        const auto metadata_snapshot = storage.getInMemoryMetadataPtr(storage.getContext(), false);
        const auto minmax_columns = MergeTreeData::getMinMaxColumns(
            *metadata_snapshot, storage.getSettings(), MergeTreePartMinMaxIndexColumns::PARTITION_KEY_ONLY);

        if (minmax.hyperrectangle.size() < minmax_columns.size())
            throw Exception(ErrorCodes::LOGICAL_ERROR,
                "Cannot derive Iceberg partition values: the exported parts of partition '{}' hold min/max "
                "statistics for {} columns, but the partition key has {}.",
                partition_id, minmax.hyperrectangle.size(), minmax_columns.size());

        /// When the query was scheduled, we validated that dst_expression(min) == dst_expression(max).
        /// Therefore, we can use only the min value, no need for the max.
        Block block;
        size_t i = 0;
        for (const auto & [column_name, column_type] : minmax_columns)
        {
            auto column = column_type->createColumn();
            column->insert(minmax.hyperrectangle[i].left);
            block.insert(ColumnWithTypeAndName(column->getPtr(), column_type, column_name));
            ++i;
        }

        return block;
    }

    String serializePartitionSourceBlock(const Block & block)
    {
        Poco::JSON::Array::Ptr columns = new Poco::JSON::Array();
        for (const auto & column : block)
        {
            if (column.column->size() != 1)
                throw Exception(ErrorCodes::LOGICAL_ERROR,
                    "The Iceberg partition source block must hold exactly one row, but column '{}' has {}",
                    column.name, column.column->size());

            const Field value = (*column.column)[0];

            WriteBufferFromOwnString value_buf;
            encodeField(value, value_buf);

            Poco::JSON::Object::Ptr entry = new Poco::JSON::Object();
            entry->set("name", column.name);
            entry->set("type", column.type->getName());
            entry->set("value", base64Encode(value_buf.str()));
            columns->add(entry);
        }

        std::ostringstream oss;     // STYLE_CHECK_ALLOW_STD_STRING_STREAM
        oss.exceptions(std::ios::failbit);
        columns->stringify(oss);
        return oss.str();
    }

    Block deserializePartitionSourceBlock(const String & serialized)
    {
        Poco::JSON::Parser parser;
        const auto parsed = parser.parse(serialized);
        if (parsed.type() != typeid(Poco::JSON::Array::Ptr))
            throw Exception(ErrorCodes::CORRUPTED_DATA,
                "The serialized Iceberg partition source of an export is not a JSON array: {}", serialized);
        const auto columns = parsed.extract<Poco::JSON::Array::Ptr>();

        Block block;
        for (size_t i = 0; i < columns->size(); ++i)
        {
            /// `getObject` returns a null pointer for an element that is not an object.
            const auto entry = columns->getObject(static_cast<unsigned>(i));
            if (!entry)
                throw Exception(ErrorCodes::CORRUPTED_DATA,
                    "Element {} of the serialized Iceberg partition source of an export is not a JSON object: {}", i, serialized);

            auto get_string = [&](const char * key)
            {
                if (!entry->has(key))
                    throw Exception(ErrorCodes::CORRUPTED_DATA,
                        "Element {} of the serialized Iceberg partition source of an export has no '{}': {}", i, key, serialized);
                return entry->getValue<String>(key);
            };

            const auto name = get_string("name");
            const auto type = DataTypeFactory::instance().get(get_string("type"));

            ReadBufferFromOwnString value_buf(base64Decode(get_string("value")));
            const Field value = decodeField(value_buf);
            if (!value_buf.eof())
                throw Exception(ErrorCodes::CORRUPTED_DATA,
                    "Trailing bytes after the value of Iceberg partition source column '{}'", name);

            auto column = type->createColumn();
            column->insert(value);
            block.insert(ColumnWithTypeAndName(column->getPtr(), type, name));
        }

        return block;
    }

    Block getPartitionSourceBlockForIcebergCommit(
        MergeTreeData & storage, const String & partition_id, const std::vector<String> & exported_part_names)
    {
        auto lock = storage.readLockParts();
        const auto parts = storage.getDataPartsVectorInPartitionForInternalUsage(
            {MergeTreeDataPartState::Active, MergeTreeDataPartState::Outdated}, partition_id, lock);

        /// Only look at the parts being exported. These parts are guaranteed to map to a single partition.
        /// Parts that were later inserted shall be ignored
        const std::unordered_set<String> exported(exported_part_names.begin(), exported_part_names.end());
        MergeTreeData::DataPartsVector exported_parts;
        for (const auto & part : parts)
            if (exported.contains(part->name))
                exported_parts.push_back(part);

        return getPartitionSourceBlock(storage, exported_parts, partition_id);
    }

    template <typename ManifestT>
    ContextPtr getContextCopyWithTaskSettings(const ContextPtr & context, const ManifestT & manifest)
    {
        auto context_copy = Context::createCopy(context);
        context_copy->makeQueryContextForExportPart();
        context_copy->setCurrentQueryId(manifest.query_id);

        /// The task runs in the background, possibly on another replica and long after the initiator's session and its
        /// token have gone, and the token is deliberately not stored in the manifest. So any catalog call made with this
        /// context (resolving the destination, loading its metadata, committing) authenticates with the catalog's own
        /// service identity. A catalog that forwards user tokens and has no service credential fails with an explicit error.
        context_copy->setForwardedAuthToken(makeServiceIdentityAuthToken("export partition task " + manifest.query_id));

        context_copy->setSetting("output_format_parallel_formatting", manifest.parallel_formatting);
        context_copy->setSetting("output_format_parquet_parallel_encoding", manifest.parquet_parallel_encoding);

        /// Backwards compatibility
        if (manifest.parquet_compression_method)
            context_copy->setSetting("output_format_parquet_compression_method", *manifest.parquet_compression_method);
        if (manifest.output_format_compression_level)
            context_copy->setSetting("output_format_compression_level", *manifest.output_format_compression_level);
        if (manifest.parquet_row_group_size)
            context_copy->setSetting("output_format_parquet_row_group_size", *manifest.parquet_row_group_size);
        if (manifest.parquet_row_group_size_bytes)
            context_copy->setSetting("output_format_parquet_row_group_size_bytes", *manifest.parquet_row_group_size_bytes);
        /// Manifests written before these settings existed have no value here; such tasks were always
        /// scheduled under the old, strict column-matching check, so an absent value must resolve to
        /// `POSITION` / `false` regardless of the ambient context's settings (which may have
        /// since been changed).
        context_copy->setSetting(
            "export_merge_tree_part_schema_match_mode",
            String(magic_enum::enum_name(manifest.schema_match_mode.value_or(MergeTreePartExportSchemaMatchMode::POSITION))));
        context_copy->setSetting(
            "export_merge_tree_part_ignore_extra_source_columns",
            manifest.ignore_extra_source_columns.value_or(false));
        context_copy->setSetting("export_merge_tree_part_check_destination_schema_staleness_ms", manifest.check_destination_schema_staleness_ms.value_or(0));

        context_copy->setSetting("max_threads", manifest.max_threads);
        context_copy->setSetting("export_merge_tree_part_file_already_exists_policy", String(magic_enum::enum_name(manifest.file_already_exists_policy)));
        context_copy->setSetting("export_merge_tree_part_max_bytes_per_file", manifest.max_bytes_per_file);
        context_copy->setSetting("export_merge_tree_part_max_rows_per_file", manifest.max_rows_per_file);
        context_copy->setSetting("iceberg_insert_max_bytes_in_data_file", manifest.max_bytes_per_file);
        context_copy->setSetting("iceberg_insert_max_rows_in_data_file", manifest.max_rows_per_file);

        /// always skip pending mutations and patch parts because we already validated the parts during query processing
        context_copy->setSetting("export_merge_tree_part_throw_on_pending_mutations", false);
        context_copy->setSetting("export_merge_tree_part_throw_on_pending_patch_parts", false);

        context_copy->setSetting("export_merge_tree_part_filename_pattern", manifest.filename_pattern);
        context_copy->setSetting("write_full_path_in_iceberg_metadata", manifest.write_full_path_in_iceberg_metadata);

        /// The request-time call to exportPartitionToTable has already validated allow_insert_into_iceberg
        /// against the initiator's settings. Once the manifest is in ZooKeeper, every replica must be
        /// able to execute the task regardless of its own profile - otherwise an export silently
        /// stalls when the setting is only set at the query level.
        context_copy->setSetting("allow_insert_into_iceberg", true);

        if (manifest.allow_aggregate_function_states_in_open_formats)
            context_copy->setSetting(
                "allow_aggregate_function_states_in_open_formats", *manifest.allow_aggregate_function_states_in_open_formats);

        if (manifest.iceberg_partition_timezone)
        {
            context_copy->setSetting("iceberg_partition_timezone", *manifest.iceberg_partition_timezone);
        }

        if (manifest.min_bytes_to_use_direct_io)
            context_copy->setSetting("min_bytes_to_use_direct_io", *manifest.min_bytes_to_use_direct_io);

        return context_copy;
    }

    ContextMutablePtr makeServiceIdentityContext(const ContextPtr & query_context, const String & initiator)
    {
        auto context = Context::createCopy(query_context);
        context->setForwardedAuthToken(makeServiceIdentityAuthToken(initiator));
        return context;
    }

    bool usesServiceIdentity(const StoragePtr & dest_storage)
    {
#if USE_AVRO
        std::shared_ptr<DataLake::ICatalog> catalog;
        if (const auto * object_storage = dynamic_cast<const StorageObjectStorage *>(dest_storage.get()))
            catalog = object_storage->getCatalog();
        else if (const auto * object_storage_cluster = dynamic_cast<const StorageObjectStorageCluster *>(dest_storage.get()))
            catalog = object_storage_cluster->getCatalog();

        return catalog && catalog->forwardsUserTokens() && catalog->hasServiceIdentity();
#else
        /// Exporting into a data lake needs Avro (see `getDestinationIcebergMetadataJsonIfDataLake`), so there is no
        /// catalog destination to carve out in this build.
        (void)dest_storage;
        return false;
#endif
    }

    void checkServiceIdentityAccess(const StoragePtr & dest_storage, const ContextPtr & query_context)
    {
        if (usesServiceIdentity(dest_storage))
            query_context->checkAccess(AccessType::USE_SERVICE_IDENTITY, dest_storage->getStorageID());
    }

    void verifyDestinationReachableInBackground(const StorageID & destination_storage_id, const ContextPtr & query_context)
    {
        auto background_context = makeServiceIdentityContext(
            query_context, "export request " + query_context->getCurrentQueryId());

        try
        {
            DatabaseCatalog::instance().getTable(destination_storage_id, background_context);
        }
        catch (Exception & e)
        {
            e.addMessage(
                "while checking that the background export tasks, which have no user session, can reach the destination table {}",
                destination_storage_id.getNameForLogs());
            throw;
        }
    }

    template ContextPtr getContextCopyWithTaskSettings<ExportReplicatedMergeTreePartitionManifest>(
        const ContextPtr &, const ExportReplicatedMergeTreePartitionManifest &);
    template ContextPtr getContextCopyWithTaskSettings<MergeTreePartitionExportTask>(
        const ContextPtr &, const MergeTreePartitionExportTask &);

#if USE_AVRO
    std::string getDestinationIcebergMetadataJson(const StoragePtr & dest_storage, const ContextPtr & context)
    {
        if (!context->getSettingsRef()[Setting::allow_insert_into_iceberg])
            throw Exception(ErrorCodes::SUPPORT_IS_DISABLED,
                "Iceberg writes are experimental. "
                "To allow its usage, enable the setting `allow_insert_into_iceberg` on the initiator (query, session or profile) - replicas inherit it from the scheduled task.");

        auto * object_storage = dynamic_cast<StorageObjectStorage *>(dest_storage.get());
        auto * object_storage_cluster = dynamic_cast<StorageObjectStorageCluster *>(dest_storage.get());

        /// in theory this should never happen, but just in case
        if (!object_storage && !object_storage_cluster)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Destination storage {} is not a StorageObjectStorage", dest_storage->getName());

        std::shared_ptr<IcebergMetadata> iceberg_metadata;
        if (object_storage)
            iceberg_metadata = std::dynamic_pointer_cast<IcebergMetadata>(object_storage->getExternalMetadata(context));
        else if (object_storage_cluster)
            iceberg_metadata = std::dynamic_pointer_cast<IcebergMetadata>(object_storage_cluster->getExternalMetadata(context));
        if (!iceberg_metadata)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Destination storage {} is a data lake but not an iceberg table", dest_storage->getName());

        const auto metadata_object = iceberg_metadata->getMetadataJSON(context);

        std::ostringstream oss;     // STYLE_CHECK_ALLOW_STD_STRING_STREAM
        oss.exceptions(std::ios::failbit);
        metadata_object->stringify(oss);
        return oss.str();
    }

    void verifyDestinationIcebergPartitionCompatibility(
        const std::string & iceberg_metadata_json,
        const StorageMetadataPtr & source_metadata,
        const StorageMetadataPtr & destination_metadata,
        const MergeTreeData::DataPartsVector & parts,
        const String & partition_id,
        const ContextPtr & context)
    {
        Poco::JSON::Parser parser; /// For some reason base/base/JSON.h can not parse this json file
        const auto metadata_object = parser.parse(iceberg_metadata_json).extract<Poco::JSON::Object::Ptr>();

        verifyIcebergPartitionCompatibility(
            metadata_object, source_metadata, destination_metadata, parts, partition_id, context);
    }
#endif

    std::optional<std::string> getDestinationIcebergMetadataJsonIfDataLake(const StoragePtr & dest_storage, const ContextPtr & context)
    {
        if (!dest_storage->isDataLake())
            return std::nullopt;
#if USE_AVRO
        return getDestinationIcebergMetadataJson(dest_storage, context);
#else
        (void)context;
        throw Exception(ErrorCodes::NOT_IMPLEMENTED, "Data lake export requires Avro support");
#endif
    }

    IStorage::ExportPartitionCommitInfo commitExportOnDestination(
        const String & transaction_id,
        const String & partition_id,
        const String & iceberg_metadata_json,
        bool write_full_path_in_iceberg_metadata,
        const std::optional<String> & iceberg_partition_timezone,
        const std::vector<std::string> & exported_paths,
        const Block & iceberg_partition_source_block,
        const StoragePtr & destination_storage,
        const ContextPtr & context_in)
    {
        auto context = Context::createCopy(context_in);
        context->setSetting("write_full_path_in_iceberg_metadata", write_full_path_in_iceberg_metadata);

        if (iceberg_partition_timezone)
            context->setSetting("iceberg_partition_timezone", *iceberg_partition_timezone);

        IStorage::IcebergCommitExportPartitionArguments iceberg_args;

        if (!iceberg_metadata_json.empty())
        {
            iceberg_args.metadata_json_string = iceberg_metadata_json;
            iceberg_args.partition_source_block = iceberg_partition_source_block;
        }

        return destination_storage->commitExportPartitionTransaction(
            transaction_id, partition_id, exported_paths, iceberg_args, context);
    }

    Block getIcebergPartitionSourceBlockForCommit(
        const std::optional<String> & serialized_partition_source,
        const String & iceberg_metadata_json,
        const String & partition_id,
        const std::vector<String> & exported_part_names,
        MergeTreeData & source_storage,
        const ContextPtr & context)
    {
        if (iceberg_metadata_json.empty())
            return {};

        /// The normal case: the values were derived from the exported parts when the export was scheduled.
        if (serialized_partition_source)
            return deserializePartitionSourceBlock(*serialized_partition_source);

        /// A task scheduled by a version that did not store them: the values can only be read back from the exported
        /// parts, which have to still be on this replica. It is kept only so that such tasks still in flight survive an upgrade.
        const auto source_metadata = source_storage.getInMemoryMetadataPtr(context, false);
        if (source_metadata->hasPartitionKey())
            return getPartitionSourceBlockForIcebergCommit(source_storage, partition_id, exported_part_names);

        return {};
    }

    /// Collect all the exported paths from the processed parts
    /// If multiRead is supported by the keeper implementation, it is done in a single request
    /// Otherwise, multiple async requests are sent
    ExportedPaths getExportedPaths(const LoggerPtr & log, const zkutil::ZooKeeperPtr & zk, const std::string & export_path)
    {
        LOG_DEBUG(log, "ExportPartition: Getting exported paths for {}", export_path);

        const auto processed_parts_path = fs::path(export_path) / "processed";

        ProfileEvents::increment(ProfileEvents::ExportPartitionZooKeeperRequests);
        ProfileEvents::increment(ProfileEvents::ExportPartitionZooKeeperGetChildren);
        std::vector<std::string> processed_parts;
        if (const auto code = zk->tryGetChildren(processed_parts_path, processed_parts); code != Coordination::Error::ZOK)
            throw Coordination::Exception::fromPath(code, processed_parts_path);

        std::vector<std::string> get_paths;
        get_paths.reserve(processed_parts.size());

        for (const auto & processed_part : processed_parts)
        {
            get_paths.emplace_back(processed_parts_path / processed_part);
        }

        auto responses = zk->tryGet(get_paths);
        ProfileEvents::increment(ProfileEvents::ExportPartitionZooKeeperRequests);
        ProfileEvents::increment(ProfileEvents::ExportPartitionZooKeeperGet, get_paths.size());

        responses.waitForResponses();

        ExportedPaths result;
        result.processed_parts_count = processed_parts.size();

        for (size_t i = 0; i < responses.size(); ++i)
        {
            if (responses[i].error != Coordination::Error::ZOK)
                throw Coordination::Exception::fromPath(responses[i].error, get_paths[i]);

            const auto processed_part_entry = ExportReplicatedMergeTreePartitionProcessedPartEntry::fromJsonString(responses[i].data);

            for (const auto & path_in_destination : processed_part_entry.paths_in_destination)
            {
                result.paths.emplace_back(path_in_destination);
            }
        }

        return result;
    }

    void commit(
        const ExportReplicatedMergeTreePartitionManifest & manifest,
        const StoragePtr & destination_storage,
        const zkutil::ZooKeeperPtr & zk,
        const LoggerPtr & log,
        const std::string & entry_path,
        const ContextPtr & context_in,
        MergeTreeData & source_storage,
        const String & replica_name)
    {
        /// Failpoint used by integration tests to force persistent commit failure and exercise
        /// the commit-attempts budget / FAILED state transition.
        fiu_do_on(FailPoints::export_partition_commit_always_throw,
        {
            throw Exception(ErrorCodes::FAULT_INJECTED,
                "Failpoint: export_partition_commit_always_throw");
        });

        /// Per-task ephemeral lock that serializes the commit phase across replicas.
        /// Without it, `handlePartExportSuccess` (post-last-part path) and `tryCleanup`
        /// (poll/recovery path) can drive `commitExportPartitionTransaction` concurrently
        /// for the same task.
        const auto commit_lock_path = fs::path(entry_path) / "commit_lock";
        auto commit_lock = zkutil::EphemeralNodeHolder::tryCreate(commit_lock_path, *zk, replica_name);
        if (!commit_lock)
        {
            LOG_DEBUG(log, "ExportPartition: commit_lock for {} is held by another replica, skipping commit on this replica", entry_path);
            return;
        }
        LOG_INFO(log, "ExportPartition: commit_lock for {} acquired by replica {}", entry_path, replica_name);

        /// Honor a concurrent KILL: commit_lock serializes us against killExportPartition,
        /// so a non-PENDING status here means cancel won the race.
        std::string status_str;
        if (!zk->tryGet(fs::path(entry_path) / "status", status_str))
            return;
        const auto status = magic_enum::enum_cast<ExportReplicatedMergeTreePartitionTaskEntry::Status>(status_str);
        if (!status || *status != ExportReplicatedMergeTreePartitionTaskEntry::Status::PENDING)
        {
            LOG_DEBUG(log, "ExportPartition: {} not PENDING, skipping commit", entry_path);
            return;
        }

        const auto exported = ExportPartitionUtils::getExportedPaths(log, zk, entry_path);

        if (exported.processed_parts_count < manifest.parts.size())
        {
            throw Exception(ErrorCodes::CORRUPTED_DATA,
                "ExportPartition: Reached the commit phase, but only {} of {} parts are marked as processed, "
                "will not commit export. This might be a bug",
                exported.processed_parts_count, manifest.parts.size());
        }

        IStorage::ExportPartitionCommitInfo destination_commit_info;

        if (exported.paths.empty())
        {
            LOG_INFO(log, "ExportPartition: {} produced no destination files, nothing to commit", entry_path);
        }
        else
        {
            const auto iceberg_partition_source_block = getIcebergPartitionSourceBlockForCommit(
                manifest.iceberg_partition_source,
                manifest.iceberg_metadata_json,
                manifest.partition_id,
                manifest.parts,
                source_storage,
                context_in);

            destination_commit_info = commitExportOnDestination(
                manifest.transaction_id,
                manifest.partition_id,
                manifest.iceberg_metadata_json,
                manifest.write_full_path_in_iceberg_metadata,
                manifest.iceberg_partition_timezone,
                exported.paths,
                iceberg_partition_source_block,
                destination_storage,
                context_in);
        }

        /// Failpoint to simulate a crash after the Iceberg commit succeeds but before
        /// ZooKeeper is updated to COMPLETED. Used by idempotency integration tests.
        fiu_do_on(FailPoints::iceberg_export_after_commit_before_zk_completed,
        {
            LOG_INFO(log, "Failpoint: simulating crash after Iceberg commit, before ZK COMPLETED");
            std::this_thread::sleep_for(std::chrono::seconds(10));
            throw Exception(ErrorCodes::FAULT_INJECTED,
                "Failpoint: simulating crash after Iceberg commit, before ZK COMPLETED");
        });

        LOG_INFO(log, "ExportPartition: Committed export, mark as completed");

        const std::string status_path = fs::path(entry_path) / "status";
        const std::string completed_name = String(magic_enum::enum_name(ExportReplicatedMergeTreePartitionTaskEntry::Status::COMPLETED)).data();

        Coordination::Requests ops;
        ops.emplace_back(zkutil::makeSetRequest(status_path, completed_name, -1));

        ExportPartitionCommitInfoEntry commit_info_entry {
            destination_commit_info.iceberg_metadata_file,
            destination_commit_info.iceberg_manifest_list,
            destination_commit_info.iceberg_manifest_file,
            destination_commit_info.commit_marker_file};

        const std::string commit_info_path = fs::path(entry_path) / "commit_info";
        ops.emplace_back(zkutil::makeCreateRequest(commit_info_path, commit_info_entry.toJsonString(), zkutil::CreateMode::Persistent));

        ProfileEvents::increment(ProfileEvents::ExportPartitionZooKeeperRequests);
        ProfileEvents::increment(ProfileEvents::ExportPartitionZooKeeperMulti);

        Coordination::Responses responses;
        const auto rc = zk->tryMulti(ops, responses);

        if (rc == Coordination::Error::ZOK)
        {
            LOG_INFO(log, "ExportPartition: Marked export as completed and persisted commit_info");
            return;
        }

        if (rc == Coordination::Error::ZNODEEXISTS)
        {
            LOG_INFO(log, "ExportPartition: commit_info already present (peer wrote it first); task already COMPLETED");
            return;
        }

        throw Exception(ErrorCodes::NETWORK_ERROR, "ExportPartition: Failed to mark export as completed (rc={}), will not try to fix it", rc);
    }

    bool handleCommitFailure(
        const zkutil::ZooKeeperPtr & zk,
        const std::string & entry_path,
        int exception_code,
        const std::string & replica_name,
        const std::string & exception_message,
        const LoggerPtr & log)
    {
        const std::string status_path = fs::path(entry_path) / "status";

        /// Read /status together with its stat so we can (a) bail early if another
        /// replica has already moved the task out of PENDING and (b) use a
        /// version-checked Set later to avoid clobbering a concurrent write
        /// (e.g. a racing successful commit that marked the task COMPLETED between
        /// our read and our tryMulti).
        Coordination::Stat status_stat;
        std::string current_status;

        ProfileEvents::increment(ProfileEvents::ExportPartitionZooKeeperRequests);
        ProfileEvents::increment(ProfileEvents::ExportPartitionZooKeeperGet);
        if (!zk->tryGet(status_path, current_status, &status_stat))
        {
            /// Task was removed (TTL cleanup or force-overwrite). Nothing to do.
            LOG_DEBUG(log, "ExportPartition: /status missing for {}, skipping commit-failure bookkeeping", entry_path);
            return false;
        }

        const auto status = magic_enum::enum_cast<ExportReplicatedMergeTreePartitionTaskEntry::Status>(current_status);
        if (!status)
        {
            LOG_WARNING(log, "ExportPartition: Invalid status {} for task {}, skipping commit-failure bookkeeping", current_status, entry_path);
            return false;
        }

        if (status != ExportReplicatedMergeTreePartitionTaskEntry::Status::PENDING)
        {
            /// Another replica already reached a terminal state (COMPLETED or FAILED).
            /// Do NOT overwrite — a successful commit by a peer must win.
            LOG_DEBUG(log,
                "ExportPartition: /status for {} is {} (not PENDING), skipping commit-failure bookkeeping",
                entry_path, current_status);
            return false;
        }

        Coordination::Requests ops;

        /// Record the exception in the same multi as the (possible) FAILED transition, so the
        /// user-visible last_exception znode is updated atomically with the state change that
        /// exposes it.
        appendExceptionOps(ops, zk, fs::path(entry_path), replica_name, /*part_name=*/"", exception_message, log);

        /// A non-retryable error (schema/spec mismatch, ...) can never succeed,
        /// so fail the task immediately
        const bool non_retryable = isNonRetryableExportError(exception_code);
        if (non_retryable)
        {
            /// Version-checked Set: if /status has changed since we read it (e.g. a peer's
            /// commit() succeeded and wrote COMPLETED), the whole multi aborts with
            /// ZBADVERSION and we safely do nothing — the winning terminal state stands.
            ops.emplace_back(zkutil::makeSetRequest(
                status_path,
                String(magic_enum::enum_name(ExportReplicatedMergeTreePartitionTaskEntry::Status::FAILED)).data(),
                status_stat.version));
        }

        ProfileEvents::increment(ProfileEvents::ExportPartitionZooKeeperRequests);
        ProfileEvents::increment(ProfileEvents::ExportPartitionZooKeeperMulti);
        Coordination::Responses responses;
        const auto rc = zk->tryMulti(ops, responses);
        if (rc != Coordination::Error::ZOK)
        {
            LOG_WARNING(log, "ExportPartition: Failed to persist commit failure bookkeeping for {}: {}", entry_path, rc);
            return false;
        }

        LOG_INFO(log,
            "ExportPartition: Commit failure recorded for {} (code {}){}",
            entry_path, exception_code,
            non_retryable ? ", task transitioned to FAILED (non-retryable)" : ", will retry until task timeout");

        return non_retryable;
    }

    StoragePtr tryResolveDestinationForExport(
        const StorageID & destination_storage_id,
        const ContextPtr & context,
        const zkutil::ZooKeeperPtr & zk,
        const std::string & entry_path,
        const std::string & replica_name,
        const LoggerPtr & log)
    {
        try
        {
            return DatabaseCatalog::instance().tryGetTable(destination_storage_id, context);
        }
        catch (...)
        {
            const int code = getCurrentExceptionCode();

            /// These say nothing about this export: stop the pass and let the owning task log it and reschedule,
            /// instead of going on with the next entries while the memory tracker is firing or the server is shutting down.
            if (code == ErrorCodes::MEMORY_LIMIT_EXCEEDED || code == ErrorCodes::QUERY_WAS_CANCELLED || code == ErrorCodes::ABORTED)
                throw;

            const auto message = getCurrentExceptionMessage(/*with_stacktrace=*/ false);
            LOG_WARNING(log,
                "ExportPartition: Failed to resolve destination storage {} of export {}: {}",
                destination_storage_id.getNameForLogs(), entry_path, message);

            /// A failure here (catalog unavailable, service identity rejected, ...) is not necessarily permanent and may be
            /// specific to this replica, so it is recorded to be visible and the export stays PENDING unless the code is
            /// non-retryable, exactly like a commit failure.
            handleCommitFailure(zk, entry_path, code, replica_name, message, log);
            return nullptr;
        }
    }

    void appendExceptionOps(
        Coordination::Requests & ops,
        const zkutil::ZooKeeperPtr & zk,
        const std::filesystem::path & entry_path,
        const std::string & replica_name,
        const std::string & part_name,
        const std::string & exception_message,
        const LoggerPtr & log)
    {
        /// Per-replica leaf under the `last_exception/` container created at task setup.
        /// Each replica only ever writes its own leaf, so cross-replica updates never
        /// race on the count. Concurrent writers within the same replica still race
        /// on read+1+write (best-effort), matching the documented column semantics.
        const auto last_exception_path
            = entry_path / "last_exception" / escapeForFileName(replica_name);

        LastExceptionEntry entry;
        std::string current_data;

        ProfileEvents::increment(ProfileEvents::ExportPartitionZooKeeperRequests);
        ProfileEvents::increment(ProfileEvents::ExportPartitionZooKeeperGet);
        const bool leaf_exists = zk->tryGet(last_exception_path, current_data);
        if (leaf_exists)
        {
            try
            {
                entry = LastExceptionEntry::fromJsonString(current_data);
            }
            catch (...)
            {
                LOG_WARNING(log, "ExportPartition: last_exception JSON at {} is malformed, resetting", last_exception_path.string());
                entry = LastExceptionEntry{};
            }
        }

        entry.message = exception_message;
        entry.part = part_name;
        entry.replica = replica_name;
        entry.time = ::time(nullptr);
        entry.count += 1;

        if (!leaf_exists)
        {
            /// Materialize the leaf out-of-band (idempotently) so the op we hand back to the
            /// caller's atomic multi is always a conflict-free Set. Two failing parts on the
            /// same replica whose first failures race would both pick Create here; one of the
            /// enclosing multis would then abort with ZNODEEXISTS and roll back its own part
            /// lock removal, stranding that part behind its ephemeral lock until session loss
            /// or task timeout. A peer thread winning this create (ZNODEEXISTS) is benign.
            ProfileEvents::increment(ProfileEvents::ExportPartitionZooKeeperRequests);
            ProfileEvents::increment(ProfileEvents::ExportPartitionZooKeeperCreate);
            const auto create_code = zk->tryCreate(last_exception_path, entry.toJsonString(), zkutil::CreateMode::Persistent);
            if (create_code != Coordination::Error::ZOK && create_code != Coordination::Error::ZNODEEXISTS)
                LOG_INFO(log, "ExportPartition: could not pre-create last_exception leaf {}: {}", last_exception_path.string(), create_code);
        }

        /// Always a version -1 Set: it can neither conflict with a peer's create nor abort the
        /// enclosing multi, so the lock-release / FAILED-set ops it accompanies always commit.
        ops.emplace_back(zkutil::makeSetRequest(last_exception_path, entry.toJsonString(), -1));
    }

namespace
{
    /// Two types are interchangeable for partitioning only if their canonical names match. IDataType::equals
    /// is too weak here: it deliberately treats DateTime and DateTime64 with different time zones as equal,
    /// since they are interchangeable for INSERT, but a time zone changes what a temporal transform returns,
    /// so the same expression over the two types can produce different partitions.
    ///
    /// A destination column that is `Nullable` over a source column that is not counts as the same type: the source
    /// never produces a NULL, so every transform returns the same value for the two. An Iceberg table created by
    /// Spark has optional fields, so this is the usual case there. The other direction does not: a `Nullable` source
    /// may hold NULLs, which a non-nullable destination cannot.
    bool isSameTypeForPartitioning(const DataTypePtr & source, const DataTypePtr & destination)
    {
        if (!source->isNullable() && destination->isNullable())
            return source->getName() == removeNullable(destination)->getName();

        return source->getName() == destination->getName();
    }

    /// The structural match is kind of permissive and is matching terms by name, not by type.
    /// We also need to ensure types are the same if they are wrapped by functions.
    bool castCannotBreakStructuralMatch(
        const ActionsDAG::Node * destination_output,
        const Names & minmax_column_names,
        const DataTypes & minmax_column_types)
    {
        if (destination_output->type == ActionsDAG::ActionType::INPUT)
            return true;

        for (const auto & required : ActionsDAG::cloneSubDAG({destination_output}, /*remove_aliases=*/ true).getRequiredColumns())
        {
            const auto it = std::find(minmax_column_names.begin(), minmax_column_names.end(), required.name);
            if (it == minmax_column_names.end())
                return false;

            if (!isSameTypeForPartitioning(minmax_column_types[static_cast<size_t>(it - minmax_column_names.begin())], required.type))
                return false;
        }

        return true;
    }

    /// Dynamically verifies the destination expression maps to a single partition by checking its monotonicity over the source range.
    void verifyOutputMapsToSinglePartition(
        const ActionsDAG::Node * destination_output,
        const Names & minmax_column_names,
        const DataTypes & minmax_column_types,
        const IMergeTreeDataPart::MinMaxIndex & minmax,
        const String & partition_id,
        const ContextPtr & context)
    {
        auto chain = buildPossiblyMonotonicChain(destination_output);
        if (!chain.input_node)
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "Cannot export partition: the destination partition expression '{}' is not a chain of functions "
                "with known monotonicity over a single column, so it cannot be proven that the source partition "
                "maps to a single destination partition.", destination_output->result_name);

        const auto & column = chain.input_node->result_name;
        const auto slot_it = std::find(minmax_column_names.begin(), minmax_column_names.end(), column);
        if (slot_it == minmax_column_names.end())
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "Cannot export partition: the destination partition expression uses column '{}', which is "
                "not part of the source MergeTree partition key.", column);
        const size_t slot = static_cast<size_t>(slot_it - minmax_column_names.begin());
        const auto & source_type = minmax_column_types[slot];

        /// A NULL value forms its own destination partition, so a Nullable column may split the source
        /// partition; min/max cannot rule that out. Require a structural match for such columns.
        if (isNullableOrLowCardinalityNullable(source_type))
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "Cannot export partition: column '{}' is Nullable, so a NULL forms a separate destination "
                "partition; partition the source by the matching destination partition expression.", column);

        if (!minmax.initialized || slot >= minmax.hyperrectangle.size())
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "Cannot export partition: no min/max statistics available for column '{}' in partition "
                "'{}'; cannot validate partitioning.", column, partition_id);
        const auto & min_value = minmax.hyperrectangle[slot].left;
        const auto & max_value = minmax.hyperrectangle[slot].right;

        const auto & destination_type = chain.input_node->result_type;

        /// If the types are not the same, we need to check if the cast is monotonic
        if (!isSameTypeForPartitioning(source_type, destination_type))
        {
            const auto cast_function
                = createInternalCast({source_type, column}, destination_type, CastType::nonAccurate, {}, context);
            if (!cast_function->hasInformationAboutMonotonicity()
                || !cast_function->getMonotonicityForRange(*source_type, min_value, max_value).is_monotonic)
                throw Exception(ErrorCodes::BAD_ARGUMENTS,
                    "Cannot export partition '{}': values of column '{}' cross a non-monotonic cast boundary to "
                    "the destination type {}, so it spans multiple destination partitions.",
                    partition_id, column, destination_type->getName());
        }

        if (!isMonotonicChain(destination_output, chain))
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "Cannot export partition '{}': the destination partition expression '{}' is not monotonic in "
                "column '{}' (a hash such as icebergBucket never is), so its values at the endpoints of the "
                "partition do not bound the rows in between.",
                partition_id, destination_output->result_name, column);

        auto endpoints = source_type->createColumn();
        endpoints->insert(min_value);
        endpoints->insert(max_value);

        Block block{{castColumn({std::move(endpoints), source_type, column}, destination_type), destination_type, column}};
        ExpressionActions(ActionsDAG::cloneSubDAG({destination_output}, /*remove_aliases=*/ true)).execute(block);

        const auto & result = *block.getByName(destination_output->result_name).column;
        Field at_min;
        Field at_max;
        result.get(0, at_min);
        result.get(1, at_max);

        if (at_min != at_max)
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "Cannot export partition '{}': the source partition might span multiple destination partitions "
                "for expression '{}'. A source MergeTree partition must map to a single destination partition.",
                partition_id, destination_output->result_name);
    }

    /// A source partition is not split in the destination when every destination partition expression is
    /// single-valued over it. That holds structurally when the expression is a deterministic function of the
    /// source partition key, because rows agreeing on the source key then agree on it as well; the remaining
    /// expressions have to be proven from the partition's min/max values.
    void verifyPartitionKeyCompatibility(
        const StorageInMemoryMetadata & source_metadata,
        const KeyDescription & destination_key,
        const MergeTreeData::DataPartsVector & parts,
        const String & partition_id,
        const ContextPtr & context)
    {
        const auto & source_key = source_metadata.getPartitionKey();

        /// An unpartitioned destination holds everything in a single partition.
        if (destination_key.column_names.empty())
            return;

        const auto & destination_dag = destination_key.expression->getActionsDAG();
        const auto source_dag = ActionsDAG::cloneSubDAG(
            source_key.expression->getActionsDAG().findInOutputs(source_key.column_names), /*remove_aliases=*/ true);

        /// ARRAY JOIN turns one row into many, which neither the tree matcher nor min/max models.
        if (source_dag.hasArrayJoin() || destination_dag.hasArrayJoin())
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "Cannot export partition: a partition key containing ARRAY JOIN is not supported.");

        /// Injective functions do not group rows, so the values they are applied to are what a destination
        /// expression has to be a function of.
        const auto irreducible_source_nodes = removeInjectiveFunctionsFromResultsRecursively(source_dag);
        const auto matches = matchTrees(source_dag.getOutputs(), destination_dag);

        const auto minmax_columns = MergeTreeData::getMinMaxColumns(
            source_metadata, parts.front()->storage.getSettings(), MergeTreePartMinMaxIndexColumns::PARTITION_KEY_ONLY);
        const auto minmax_column_names = minmax_columns.getNames();
        const auto minmax_column_types = minmax_columns.getTypes();

        /// Compute the global min/max index of the parts
        IMergeTreeDataPart::MinMaxIndex minmax;
        for (const auto & part : parts)
            minmax.merge(*part->getMinMaxIndex());

        /*
            1. If there is a structural match between the source and destination key, we accept it
            2. If there is not a structural match, we check if the destination expression maps to a single partition by checking its monotonicity over the source range.
        */
        NodeMap visited;
        for (const auto * destination_output : destination_dag.findInOutputs(destination_key.column_names))
        {
            if (allOutputsDependsOnlyOnAllowedNodes(irreducible_source_nodes, matches, destination_output, visited)
                && castCannotBreakStructuralMatch(destination_output, minmax_column_names, minmax_column_types))
                continue;

            verifyOutputMapsToSinglePartition(
                destination_output, minmax_column_names, minmax_column_types, minmax, partition_id, context);
        }
    }

    enum class SortDirection
    {
        ASCENDING,
        DESCENDING,
    };

    SortDirection getSortDirection(const KeyDescription & key, size_t position)
    {
        /// An empty `reverse_flags` means that no element of the key is descending.
        return !key.reverse_flags.empty() && key.reverse_flags.at(position) ? SortDirection::DESCENDING : SortDirection::ASCENDING;
    }

    SortDirection reverseSortDirection(SortDirection direction)
    {
        return direction == SortDirection::ASCENDING ? SortDirection::DESCENDING : SortDirection::ASCENDING;
    }

    /// An export keeps the row order of a part, so the destination sort order `(d_0, ..., d_{k-1})` holds exactly when
    /// the source sorting key `(s_0, ..., s_{n-1})` has `k <= n` and every `d_i` is `s_i` or a monotonic function of it,
    /// in the same direction. A non-strict function (`day`) is only allowed as the last element. An empty destination
    /// sort order is always accepted.
    /// `destination_nulls_first`, if not empty, is the `null-order` of each destination element; `MergeTree` stores
    /// NULLs last for an ascending element and first for a descending one.
    void verifySortKeyCompatibility(
        const StorageInMemoryMetadata & source_metadata,
        const KeyDescription & destination_key,
        const std::vector<bool> & destination_nulls_first,
        const ContextPtr & context)
    {
        const auto & source_key = source_metadata.getSortingKey();
        const size_t source_size = source_key.column_names.size();
        const size_t destination_size = destination_key.column_names.size();

        if (destination_size == 0)
            return;

        if (destination_size > source_size)
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "Cannot export: the destination sort order has {} elements ({}), which is more than the {} elements "
                "of the source sorting key ({}), so the exported data is not sorted by it.",
                destination_size, fmt::join(destination_key.column_names, ", "),
                source_size, fmt::join(source_key.column_names, ", "));

        const auto & destination_dag = destination_key.expression->getActionsDAG();
        const auto source_dag = ActionsDAG::cloneSubDAG(
            source_key.expression->getActionsDAG().findInOutputs(source_key.column_names), /*remove_aliases=*/ true);

        if (source_dag.hasArrayJoin() || destination_dag.hasArrayJoin())
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "Cannot export: a sort order containing ARRAY JOIN is not supported.");

        const auto & source_outputs = source_dag.getOutputs();
        const auto matches = matchTrees(source_outputs, destination_dag);
        const auto destination_outputs = destination_dag.findInOutputs(destination_key.column_names);

        const auto & source_columns = source_metadata.getColumns();

        for (size_t i = 0; i < destination_size; ++i)
        {
            const auto * destination_output = destination_outputs[i];
            const auto & destination_name = destination_key.column_names[i];
            const auto & source_name = source_key.column_names[i];

            const auto match_it = matches.find(destination_output);
            if (match_it == matches.end() || !match_it->second.node)
                throw Exception(ErrorCodes::BAD_ARGUMENTS,
                    "Cannot export: the destination sort order element {} ('{}') is neither the source sorting key element "
                    "{} ('{}') nor a monotonic function of it, so the exported data is not sorted by it. "
                    "The destination sort order has to be a prefix of the source sorting key ({}).",
                    i, destination_name, i, source_name, fmt::join(source_key.column_names, ", "));

            const auto & match = match_it->second;

            if (match.node != source_outputs[i])
                throw Exception(ErrorCodes::BAD_ARGUMENTS,
                    "Cannot export: the destination sort order element {} ('{}') does not correspond to the source sorting key "
                    "element {} ('{}'), so the exported data is not sorted by it. "
                    "The destination sort order has to be a prefix of the source sorting key ({}).",
                    i, destination_name, i, source_name, fmt::join(source_key.column_names, ", "));

            /// The destination expression is evaluated over the destination types, so a column of another type than the
            /// source one is cast first, and a cast can reorder the values (a String column cast to an integer, for instance).
            /// It is accepted only when it is a monotonic function of a source column that is the sorting key element itself,
            /// so that it composes with the monotonicity of the destination expression, which `matchTrees` found over the
            /// destination column.
            int cast_direction = 1;
            bool cast_is_strict = true;
            const auto required_columns = ActionsDAG::cloneSubDAG({destination_output}, /*remove_aliases=*/ true).getRequiredColumns();
            for (const auto & required : required_columns)
            {
                const auto source_column = source_columns.tryGetColumnOrSubcolumn(GetColumnsOptions::All, required.name);
                if (!source_column)
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "Cannot export: the destination sort order element {} ('{}') uses the column '{}', which is not a column "
                        "of the source table.", i, destination_name, required.name);

                if (isSameTypeForPartitioning(source_column->type, required.type))
                    continue;

                if (required_columns.size() != 1 || source_outputs[i]->type != ActionsDAG::ActionType::INPUT)
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "Cannot export: the destination sort order element {} ('{}') uses the column '{}' with the type {}, which "
                        "is not the type {} of the source column, so the exported data may not be sorted by it. "
                        "A different type is only supported for a source sorting key element that is a column.",
                        i, destination_name, required.name, required.type->getName(), source_column->type->getName());

                const auto cast_function = createInternalCast(
                    {source_column->type, required.name}, required.type, CastType::nonAccurate, {}, context);
                if (!cast_function->hasInformationAboutMonotonicity())
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "Cannot export: the destination sort order element {} ('{}') casts the column '{}' from {} to {}, and the "
                        "cast is not known to keep the order of the values, so the exported data may not be sorted by it.",
                        i, destination_name, required.name, source_column->type->getName(), required.type->getName());

                const auto cast_monotonicity = cast_function->getMonotonicityForRange(*source_column->type, {}, {});
                if (!cast_monotonicity.is_monotonic)
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "Cannot export: the destination sort order element {} ('{}') casts the column '{}' from {} to {}, and the "
                        "cast does not keep the order of the values, so the exported data may not be sorted by it.",
                        i, destination_name, required.name, source_column->type->getName(), required.type->getName());

                cast_direction = cast_monotonicity.is_positive ? 1 : -1;
                cast_is_strict = cast_monotonicity.is_strict;
            }

            const int monotonicity_direction = (match.monotonicity ? match.monotonicity->direction : 1) * cast_direction;
            const bool is_strict = (match.monotonicity ? match.monotonicity->strict : true) && cast_is_strict;
            const auto source_direction = getSortDirection(source_key, i);
            const auto destination_direction = getSortDirection(destination_key, i);
            const auto effective_source_direction = monotonicity_direction < 0 ? reverseSortDirection(source_direction) : source_direction;

            if (effective_source_direction != destination_direction)
                throw Exception(ErrorCodes::BAD_ARGUMENTS,
                    "Cannot export: the destination sort order element {} ('{}') is {}, but the source sorting key element {} "
                    "('{}') makes the exported data sorted in the {} direction.",
                    i, destination_name, magic_enum::enum_name(destination_direction), i, source_name,
                    magic_enum::enum_name(effective_source_direction));

            if (!is_strict && i + 1 < destination_size)
                throw Exception(ErrorCodes::BAD_ARGUMENTS,
                    "Cannot export: the destination sort order element {} ('{}') is a non-strictly monotonic function of the "
                    "source sorting key element {} ('{}'), so the rows tied on it are not ordered by the elements that follow it "
                    "in the destination sort order. It can only be the last element.",
                    i, destination_name, i, source_name);

            if (!destination_nulls_first.empty() && isNullableOrLowCardinalityNullable(source_key.data_types.at(i)))
            {
                const bool source_nulls_first = source_direction == SortDirection::DESCENDING;
                if (destination_nulls_first.at(i) != source_nulls_first)
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "Cannot export: the source sorting key element {} ('{}') is Nullable and stores NULLs {}, but the "
                        "destination sort order element {} ('{}') declares `{}`.",
                        i, source_name, source_nulls_first ? "first" : "last", i, destination_name,
                        destination_nulls_first.at(i) ? "nulls-first" : "nulls-last");
            }
        }
    }
}

    void verifyPlainSortOrderCompatibility(
        const StorageMetadataPtr & source_metadata,
        const StorageMetadataPtr & destination_metadata,
        const ContextPtr & context)
    {
        verifySortKeyCompatibility(*source_metadata, destination_metadata->getSortingKey(), /*destination_nulls_first=*/ {}, context);
    }

#if USE_AVRO
    namespace
    {
        /// The default sort order of an Iceberg table as a ClickHouse key with one element per field, and the `null-order`
        /// of each field. Unlike the Iceberg read path, a field that cannot be represented is an error and not a shorter key,
        /// because the check must not take an unrepresentable sort order for a weaker one.
        KeyDescription getIcebergSortKey(
            const Poco::JSON::Object::Ptr & metadata_object,
            const ColumnsDescription & destination_columns,
            const ContextPtr & context,
            std::vector<bool> & nulls_first)
        {
            if (!metadata_object->has(Iceberg::f_default_sort_order_id) || !metadata_object->has(Iceberg::f_sort_orders))
                return {};

            const auto sort_order_id = metadata_object->getValue<Int64>(Iceberg::f_default_sort_order_id);
            const auto sort_orders = metadata_object->getArray(Iceberg::f_sort_orders);

            Poco::JSON::Object::Ptr sort_order;
            for (UInt32 i = 0; i < sort_orders->size(); ++i)
            {
                auto candidate = sort_orders->getObject(i);
                if (candidate->getValue<Int64>(Iceberg::f_order_id) == sort_order_id)
                {
                    sort_order = candidate;
                    break;
                }
            }

            if (!sort_order)
            {
                /// The order 0 stands for an unsorted table and does not have to be listed.
                if (sort_order_id == 0)
                    return {};

                throw Exception(ErrorCodes::BAD_ARGUMENTS,
                    "Cannot export to Iceberg table: the default sort order {} is not among its sort orders.", sort_order_id);
            }

            const auto fields = sort_order->getArray(Iceberg::f_fields);
            if (!fields || fields->size() == 0)
                return {};

            const auto current_schema_id = metadata_object->getValue<Int64>(Iceberg::f_current_schema_id);
            std::unordered_map<Int32, String> source_id_to_column_name;
            {
                const auto schemas = metadata_object->getArray(Iceberg::f_schemas);
                bool found_schema = false;
                for (UInt32 i = 0; i < schemas->size() && !found_schema; ++i)
                {
                    const auto schema = schemas->getObject(i);
                    if (schema->getValue<Int64>(Iceberg::f_schema_id) != current_schema_id)
                        continue;

                    found_schema = true;
                    const auto schema_fields = schema->getArray(Iceberg::f_fields);
                    for (UInt32 j = 0; j < schema_fields->size(); ++j)
                    {
                        const auto schema_field = schema_fields->getObject(j);
                        source_id_to_column_name[schema_field->getValue<Int32>(Iceberg::f_id)] = schema_field->getValue<String>(Iceberg::f_name);
                    }
                }

                if (!found_schema)
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "Cannot export to Iceberg table: current-schema-id '{}' does not resolve to a schema.", current_schema_id);
            }

            const String timezone = context->getSettingsRef()[Setting::iceberg_partition_timezone];
            /// `getKeyFromAST` only unwraps a `tuple`, any other node is taken for a single key element.
            auto order_by = make_intrusive<ASTFunction>();
            order_by->name = "tuple";
            order_by->arguments = make_intrusive<ASTExpressionList>();
            order_by->children.push_back(order_by->arguments);
            for (UInt32 i = 0; i < fields->size(); ++i)
            {
                const auto field = fields->getObject(i);

                /// Iceberg V3 multi-argument transforms use `source-ids` instead of `source-id`.
                if (field->has(Iceberg::f_source_ids) || !field->has(Iceberg::f_source_id))
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "Cannot export to Iceberg table: the destination sort order field {} uses a multi-argument transform, "
                        "which is not supported.", i);

                const auto source_id = field->getValue<Int32>(Iceberg::f_source_id);
                const auto column_it = source_id_to_column_name.find(source_id);
                if (column_it == source_id_to_column_name.end())
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "Cannot export to Iceberg table: the destination sort order field {} refers to source_id {}, "
                        "which is not part of the current schema.", i, source_id);

                const auto transform = field->getValue<String>(Iceberg::f_transform);
                /// `void` stands for a constant, which no data is sorted by.
                ASTPtr transform_ast;
                if (Poco::toLower(transform) != "void")
                    transform_ast = Iceberg::getASTFromTransform(transform, column_it->second, timezone);
                if (!transform_ast)
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "Cannot export to Iceberg table: the destination sort order field on column '{}' uses the transform "
                        "'{}', which has no ClickHouse equivalent.", column_it->second, transform);

                const auto direction = Poco::toLower(field->getValue<String>(Iceberg::f_direction));
                if (direction != "asc" && direction != "desc")
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "Cannot export to Iceberg table: the destination sort order field on column '{}' has the unknown "
                        "direction '{}'.", column_it->second, direction);

                if (!field->has("null-order"))
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "Cannot export to Iceberg table: the destination sort order field on column '{}' has no `null-order`.",
                        column_it->second);
                nulls_first.push_back(Poco::toLower(field->getValue<String>("null-order")) == "nulls-first");

                auto element = make_intrusive<ASTStorageOrderByElement>();
                element->direction = direction == "asc" ? 1 : -1;
                element->children.push_back(std::move(transform_ast));
                order_by->arguments->children.push_back(std::move(element));
            }

            return KeyDescription::getKeyFromAST(order_by, destination_columns, /*virtuals=*/ {}, context);
        }
    }

    void verifyDestinationIcebergSortOrderCompatibility(
        const std::string & iceberg_metadata_json,
        const StorageMetadataPtr & source_metadata,
        const StorageMetadataPtr & destination_metadata,
        const ContextPtr & context)
    {
        Poco::JSON::Parser parser; /// For some reason base/base/JSON.h can not parse this json file
        const auto metadata_object = parser.parse(iceberg_metadata_json).extract<Poco::JSON::Object::Ptr>();

        /// Built over the destination types the metadata defines, not the in-memory columns of the destination table.
        std::vector<bool> nulls_first;
        const auto destination_key = getIcebergSortKey(
            metadata_object,
            ColumnsDescription::fromNamesAndTypes(destination_metadata->getSampleBlockNonMaterialized().getNamesAndTypes()),
            context,
            nulls_first);

        verifySortKeyCompatibility(*source_metadata, destination_key, nulls_first, context);
    }

#endif

#if USE_AVRO
    void verifyIcebergPartitionCompatibility(
        const Poco::JSON::Object::Ptr & metadata_object,
        const StorageMetadataPtr & source_metadata,
        const StorageMetadataPtr & destination_metadata,
        const MergeTreeData::DataPartsVector & parts,
        const String & partition_id,
        const ContextPtr & context)
    {
        const auto original_schema_id = metadata_object->getValue<Int64>(Iceberg::f_current_schema_id);
        const auto partition_spec_id  = metadata_object->getValue<Int64>(Iceberg::f_default_spec_id);

        Poco::JSON::Object::Ptr current_schema_json;
        {
            const auto schemas = metadata_object->getArray(Iceberg::f_schemas);
            for (size_t i = 0; i < schemas->size(); ++i)
            {
                auto s = schemas->getObject(static_cast<UInt32>(i));
                if (s->getValue<Int32>(Iceberg::f_schema_id) == static_cast<Int32>(original_schema_id))
                {
                    current_schema_json = s;
                    break;
                }
            }
        }

        Poco::JSON::Object::Ptr partition_spec_json;
        {
            const auto specs = metadata_object->getArray(Iceberg::f_partition_specs);
            for (size_t i = 0; i < specs->size(); ++i)
            {
                auto s = specs->getObject(static_cast<UInt32>(i));
                if (s->getValue<Int64>(Iceberg::f_spec_id) == partition_spec_id)
                {
                    partition_spec_json = s;
                    break;
                }
            }
        }

        if (!current_schema_json || !partition_spec_json)
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "Cannot export partition to Iceberg table: destination metadata is malformed, "
                "current-schema-id '{}' or default-spec-id '{}' does not resolve to a schema/spec.",
                original_schema_id, partition_spec_id);

        std::unordered_map<Int32, String> source_id_to_column_name;
        {
            const auto schema_fields = current_schema_json->getArray(Iceberg::f_fields);
            for (size_t i = 0; i < schema_fields->size(); ++i)
            {
                auto f = schema_fields->getObject(static_cast<UInt32>(i));
                source_id_to_column_name[f->getValue<Int32>(Iceberg::f_id)] = f->getValue<String>(Iceberg::f_name);
            }
        }

        const auto spec_fields = partition_spec_json->getArray(Iceberg::f_fields);
        const UInt32 spec_size = spec_fields ? static_cast<UInt32>(spec_fields->size()) : 0;
        if (spec_size == 0)
            return;

        ChunkPartitioner::checkPartitionSpecSupportedForWrites(spec_fields);

        /// Rebuild the destination spec as a ClickHouse partition key, the way the Iceberg read path does in
        /// ManifestFileIterator, so the same compatibility rule applies as for a plain object storage
        /// destination and the transform arguments keep the order the writer will use.
        const String partition_timezone = context->getSettingsRef()[Setting::iceberg_partition_timezone];
        auto partition_key_ast = make_intrusive<ASTFunction>();
        partition_key_ast->name = "tuple";
        partition_key_ast->arguments = make_intrusive<ASTExpressionList>();
        partition_key_ast->children.push_back(partition_key_ast->arguments);

        for (UInt32 i = 0; i < spec_size; ++i)
        {
            const auto field = spec_fields->getObject(i);
            const auto transform = field->getValue<String>(Iceberg::f_transform);
            const auto source_id = field->getValue<Int32>(Iceberg::f_source_id);

            const auto column_it = source_id_to_column_name.find(source_id);
            if (column_it == source_id_to_column_name.end())
                throw Exception(ErrorCodes::BAD_ARGUMENTS,
                    "Cannot export partition to Iceberg table: destination partition spec refers to source_id "
                    "{}, which is not part of the current schema.", source_id);

            auto transform_ast = Iceberg::getASTFromTransform(transform, column_it->second, partition_timezone);
            if (!transform_ast)
                throw Exception(ErrorCodes::BAD_ARGUMENTS,
                    "Cannot export partition to Iceberg table: destination field on column '{}' uses transform "
                    "'{}', which has no ClickHouse equivalent.", column_it->second, transform);

            partition_key_ast->arguments->children.emplace_back(std::move(transform_ast));
        }

        const auto destination_columns = ColumnsDescription::fromNamesAndTypes(
            destination_metadata->getSampleBlockNonMaterialized().getNamesAndTypes());

        verifyPartitionKeyCompatibility(
            *source_metadata,
            KeyDescription::getKeyFromAST(partition_key_ast, destination_columns, /*virtuals=*/ {}, context),
            parts, partition_id, context);
    }
#endif

    void verifyPlainPartitionCompatibility(
        const StorageMetadataPtr & source_metadata,
        const StorageMetadataPtr & destination_metadata,
        const MergeTreeData::DataPartsVector & parts,
        const String & partition_id,
        const ContextPtr & context)
    {
        verifyPartitionKeyCompatibility(
            *source_metadata, destination_metadata->getPartitionKey(), parts, partition_id, context);
    }

    namespace
    {
        bool haveSameTupleElementLayout(const DataTypePtr & source_type, const DataTypePtr & destination_type)
        {
            const auto source_type_unwrapped = removeNullable(removeLowCardinality(source_type));
            const auto destination_type_unwrapped = removeNullable(removeLowCardinality(destination_type));

            const auto * source_tuple = checkAndGetDataType<DataTypeTuple>(source_type_unwrapped.get());
            const auto * destination_tuple = checkAndGetDataType<DataTypeTuple>(destination_type_unwrapped.get());
            if (source_tuple || destination_tuple)
            {
                if (!source_tuple || !destination_tuple)
                    return false;

                if (source_tuple->hasExplicitNames() && destination_tuple->hasExplicitNames())
                {
                    if (source_tuple->getElementNames() != destination_tuple->getElementNames())
                        return false;
                }
                else if (source_tuple->getElements().size() != destination_tuple->getElements().size())
                    return false;

                const auto & source_elements = source_tuple->getElements();
                const auto & destination_elements = destination_tuple->getElements();
                for (size_t i = 0; i < source_elements.size(); ++i)
                    if (!haveSameTupleElementLayout(source_elements[i], destination_elements[i]))
                        return false;

                return true;
            }

            const auto * source_array = checkAndGetDataType<DataTypeArray>(source_type_unwrapped.get());
            const auto * destination_array = checkAndGetDataType<DataTypeArray>(destination_type_unwrapped.get());
            if (source_array || destination_array)
            {
                if (!source_array || !destination_array)
                    return false;

                return haveSameTupleElementLayout(source_array->getNestedType(), destination_array->getNestedType());
            }

            const auto * source_map = checkAndGetDataType<DataTypeMap>(source_type_unwrapped.get());
            const auto * destination_map = checkAndGetDataType<DataTypeMap>(destination_type_unwrapped.get());
            if (source_map || destination_map)
            {
                if (!source_map || !destination_map)
                    return false;

                return haveSameTupleElementLayout(source_map->getKeyType(), destination_map->getKeyType())
                    && haveSameTupleElementLayout(source_map->getValueType(), destination_map->getValueType());
            }

            return true;
        }

        void verifyPartitionKeyColumn(
            const ColumnWithTypeAndName & source_column,
            const ColumnWithTypeAndName & destination_column,
            size_t position,
            const StorageID & destination_storage_id,
            bool match_by_name)
        {
            if (source_column.name != destination_column.name)
                throw Exception(
                    ErrorCodes::BAD_ARGUMENTS,
                    "Cannot export to {}: partition key column '{}' is at position {} in the source "
                    "table, but the destination's column at that position is named '{}'. EXPORT "
                    "PART/PARTITION {} so partition key columns must be declared {} in both tables.",
                    destination_storage_id.getFullTableName(),
                    source_column.name,
                    position,
                    destination_column.name,
                    match_by_name ? "matches columns by name" : "matches columns by position",
                    match_by_name ? "with the same name" : "at the same position");

            if (!haveSameTupleElementLayout(source_column.type, destination_column.type))
                throw Exception(
                    ErrorCodes::BAD_ARGUMENTS,
                    "Cannot export to {}: partition key column '{}' has a different Tuple element "
                    "layout in the source ({}) and destination ({}). Tuple element names must be "
                    "declared in the same order in both tables.",
                    destination_storage_id.getFullTableName(),
                    source_column.name,
                    source_column.type->getName(),
                    destination_column.type->getName());
        }
    }

    void checkExportSchemaColumnsCount(
        size_t source_columns_count,
        size_t destination_columns_count,
        bool ignore_extra_source_columns)
    {
        if (source_columns_count < destination_columns_count)
            throw Exception(
                ErrorCodes::NUMBER_OF_COLUMNS_DOESNT_MATCH,
                "Number of columns doesn't match (source: {} and result: {}): "
                "destination cannot have more columns than source",
                source_columns_count,
                destination_columns_count);

        if (source_columns_count > destination_columns_count && !ignore_extra_source_columns)
            throw Exception(
                ErrorCodes::NUMBER_OF_COLUMNS_DOESNT_MATCH,
                "Number of columns doesn't match (source: {} and result: {}): "
                "source has extra columns and the `export_merge_tree_part_ignore_extra_source_columns` setting is disabled",
                source_columns_count,
                destination_columns_count);
    }

    void verifyExportSchemaCastable(
        const StorageMetadataPtr & source_metadata,
        const StorageMetadataPtr & destination_metadata,
        const StorageID & destination_storage_id,
        const ContextPtr & context)
    {
        /// Build (and discard) the same converting DAG the export worker will build
        /// later, to surface structural mismatches (column count, untyped casts) early.
        Block source_sample_block;
        for (const auto & column : source_metadata->getColumns().getReadable())
            source_sample_block.insert({column.type->createColumn(), column.type, column.name});

        const auto destination_sample_block = destination_metadata->getSampleBlockNonMaterialized();

        auto source_columns = source_sample_block.getColumnsWithTypeAndName();
        const auto & destination_columns = destination_sample_block.getColumnsWithTypeAndName();

        const auto schema_match_mode = context->getSettingsRef()[Setting::export_merge_tree_part_schema_match_mode].value;
        const bool ignore_extra_source_columns = context->getSettingsRef()[Setting::export_merge_tree_part_ignore_extra_source_columns];
        const bool src_has_extra_columns = source_columns.size() > destination_columns.size();

        checkExportSchemaColumnsCount(source_columns.size(), destination_columns.size(), ignore_extra_source_columns);

        const ActionsDAG::MatchColumnsMode mode = schema_match_mode == MergeTreePartExportSchemaMatchMode::NAME
            ? ActionsDAG::MatchColumnsMode::Name
            : ActionsDAG::MatchColumnsMode::Position;

        // makeConvertingActions with postitional mode requires equal columns count,
        if (ActionsDAG::MatchColumnsMode::Position == mode && ignore_extra_source_columns && src_has_extra_columns)
        {
            LOG_DEBUG(
                getLogger("ExportPartitionUtils"),
                "Source has {} columns while destination has {} columns, "
                "the {} extra trailing source column(s) will be ignored",
                source_columns.size(),
                destination_columns.size(),
                source_columns.size() - destination_columns.size());

            source_columns.resize(destination_columns.size());
        }

        (void)ActionsDAG::makeConvertingActions(source_columns, destination_columns, mode, context);

        const auto & source_columns_description = source_metadata->getColumns();
        /// Collect the top-level columns that own columns or subcolumns required by `PARTITION BY`.
        /// For example, both `PARTITION BY t.a` and `PARTITION BY (t.a, t.b)` add `t`.
        std::unordered_set<String> partition_key_owner_columns;
        for (const auto & column_or_subcolumn_name : source_metadata->getColumnsRequiredForPartitionKey())
        {
            auto resolved = source_columns_description.tryGetColumnOrSubcolumn(GetColumnsOptions::All, column_or_subcolumn_name);
            const auto & column_name = resolved ? resolved->getNameInStorage() : column_or_subcolumn_name;
            partition_key_owner_columns.insert(column_name);
        }

        switch (schema_match_mode)
        {
            case MergeTreePartExportSchemaMatchMode::NAME: {
                std::unordered_map<String, size_t> source_positions_by_name;
                source_positions_by_name.reserve(source_columns.size());
                for (size_t i = 0; i < source_columns.size(); ++i)
                    source_positions_by_name.emplace(source_columns[i].name, i);

                for (const auto & destination_column : destination_columns)
                {
                    const auto source_it = source_positions_by_name.find(destination_column.name);
                    if (source_it == source_positions_by_name.end())
                        throw Exception(
                            ErrorCodes::THERE_IS_NO_COLUMN, "Cannot find column `{}` in source stream", destination_column.name);

                    const auto & source_column = source_columns[source_it->second];

                    if (partition_key_owner_columns.contains(destination_column.name))
                        verifyPartitionKeyColumn(
                            source_column,
                            destination_column,
                            source_it->second,
                            destination_storage_id,
                            /*match_by_name=*/true);
                }
                break;
            }
            case MergeTreePartExportSchemaMatchMode::POSITION: {
                const size_t num_columns = std::min(source_columns.size(), destination_columns.size());
                for (size_t i = 0; i < num_columns; ++i)
                {
                    if (partition_key_owner_columns.contains(source_columns[i].name))
                        verifyPartitionKeyColumn(
                            source_columns[i],
                            destination_columns[i],
                            i,
                            destination_storage_id,
                            /*match_by_name=*/false);
                }
                break;
            }
        }
    }
}

}
