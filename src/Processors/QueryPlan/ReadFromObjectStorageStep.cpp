#include <Processors/QueryPlan/ReadFromObjectStorageStep.h>
#include <Processors/QueryPlan/LazilyReadFromObjectStorage.h>
#include <QueryPipeline/QueryPipelineBuilder.h>
#include <Core/Settings.h>
#include <Storages/ObjectStorage/StorageObjectStorageSource.h>
#include <Interpreters/ActionsDAG.h>
#include <Processors/Sources/NullSource.h>
#include <Processors/QueryPlan/Serialization.h>
#include <IO/WriteHelpers.h>
#include <IO/ReadHelpers.h>
#include <IO/Operators.h>
#include <Storages/ObjectStorage/S3/Configuration.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergMetadata.h>
#include <Storages/ObjectStorage/DataLakes/DataLakeConfiguration.h>
#include <Processors/QueryPlan/QueryPlanStepRegistry.h>
#include <Formats/FormatFactory.h>
#include <Formats/FormatParserSharedResources.h>
#include <IO/ReadBufferFromString.h>
#include <Interpreters/Context.h>
#include <Storages/prepareReadingFromFormat.h>
#include <Storages/VirtualColumnUtils.h>
#include <Parsers/IAST.h>
#include <Parsers/parseQuery.h>
#include <Parsers/ExpressionElementParsers.h>
#include <Parsers/ASTSelectQuery.h>
#include <TableFunctions/TableFunctionFactory.h>
#include <TableFunctions/ITableFunction.h>
#include <Storages/StorageProxy.h>
#include <Processors/QueryPlan/BuildQueryPipelineSettings.h>
#include <Processors/QueryPlan/IParameterLookup.h>
#include <Common/SipHash.h>
#include <boost/algorithm/string/predicate.hpp>

#include "config.h"

#if USE_AWS_S3
#include <IO/S3/Client.h>
#endif


namespace DB
{

namespace ErrorCodes
{
    extern const int NOT_IMPLEMENTED;
    extern const int LOGICAL_ERROR;
    extern const int ACCESS_DENIED;
}

/// Map a storage engine name to the equivalent table-function name (mirrors
/// StorageObjectStorageCluster::updateQueryForDistributedEngineIfNeeded) so the worker can
/// reconstruct the reader from the serialized args. Returns std::nullopt when the engine/storage
/// cannot be reconstructed via a table function + createArgsWithAccessData.
static std::optional<std::string> tryObjectStorageEngineToTableFunction(const StorageObjectStorageConfigurationPtr & configuration)
{
    if (!configuration || configuration->getType() == ObjectStorageType::Web)
        return std::nullopt;

    auto engine = configuration->getEngineName();
    if (engine == "Iceberg")
    {
        switch (configuration->getType())
        {
            case ObjectStorageType::S3: engine = "IcebergS3"; break;
            case ObjectStorageType::Azure: engine = "IcebergAzure"; break;
            case ObjectStorageType::HDFS: engine = "IcebergHDFS"; break;
            case ObjectStorageType::Local: engine = "IcebergLocal"; break;
            default:
                return std::nullopt;
        }
    }

    static const std::unordered_map<std::string, std::string> engine_to_function = {
        {"S3", "s3"}, {"Azure", "azureBlobStorage"}, {"HDFS", "hdfs"},
        {"Iceberg", "iceberg"}, {"IcebergS3", "icebergS3"}, {"IcebergAzure", "icebergAzure"},
        {"IcebergHDFS", "icebergHDFS"}, {"IcebergLocal", "icebergLocal"},
        {"DeltaLake", "deltaLake"}, {"DeltaLakeS3", "deltaLakeS3"}, {"DeltaLakeAzure", "deltaLakeAzure"},
        {"DeltaLakeLocal", "deltaLakeLocal"}, {"Hudi", "hudi"},
        {"COSN", "cosn"}, {"GCS", "gcs"}, {"OSS", "oss"},
    };
    auto it = engine_to_function.find(engine);
    if (it == engine_to_function.end())
        return std::nullopt;
    return it->second;
}

/// Parse `engine_name(args_str)` using `tryParseQuery` so any parse failure never echoes
/// plaintext credentials from `args_str` into exception messages or server logs.
static ASTPtr parseObjectStorageTableFunction(const String & engine_name, const String & args_str)
{
    const String func_sql = engine_name + "(" + args_str + ")";
    ParserFunction parser(/*allow_function_parameters_=*/ false);
    const char * pos = func_sql.data();
    const char * end = func_sql.data() + func_sql.size();
    String parse_error;
    ASTPtr func_ast = tryParseQuery(
        parser,
        pos,
        end,
        parse_error,
        /*hilite=*/ false,
        "object storage table function",
        /*allow_multi_statements=*/ false,
        /*max_query_size=*/ 0,
        /*max_parser_depth=*/ 0,
        /*max_parser_backtracks=*/ 0,
        /*skip_insignificant=*/ true);
    if (!func_ast)
        throw Exception(
            ErrorCodes::LOGICAL_ERROR,
            "Failed to parse serialized object storage table function '{}' for step {}",
            engine_name,
            ReadFromObjectStorageStep::STEP_NAME);
    return func_ast;
}

enum SerializationFlag : UInt32
{
    FLAG_NEED_ONLY_COUNT = 1u << 0,
    FLAG_HAS_FILTER = 1u << 1,
    FLAG_HAS_PREWHERE = 1u << 2,
    FLAG_HAS_COLUMNS_DESC = 1u << 3,
    FLAG_HAS_HIVE_COLUMNS = 1u << 4,
    FLAG_HAS_DATALAKE_STATE = 1u << 5,
    FLAG_HAS_FILE_COLUMNS = 1u << 6,
    FLAG_HAS_TABLE_FORMAT_SETTINGS = 1u << 7,
};

namespace Setting
{
    extern const SettingsBool parallelize_output_from_storages;
    extern const SettingsBool s3_validate_etag_on_read;
    extern const SettingsBool azure_validate_etag_on_read;
    extern const SettingsMaxThreads max_threads;
    extern const SettingsUInt64 max_block_size;
}

/// Wraps a file iterator so that a distributed_plan worker reads only the files that belong to its
/// bucket. Bucket membership is a pure function of the file path (`sipHash64(path) % total_buckets`),
/// which makes the partition deterministic across workers regardless of listing order or thread
/// scheduling: every file lands in exactly one bucket, so the union over all workers is the full,
/// non-overlapping file set. Thread-safe: the wrapper is stateless apart from the underlying
/// iterator, which is already safe to pull concurrently.
namespace
{
class BucketFilterObjectIterator : public IObjectIterator
{
public:
    BucketFilterObjectIterator(ObjectIterator iterator_, size_t bucket_id_, size_t total_buckets_)
        : iterator(std::move(iterator_)), bucket_id(bucket_id_), total_buckets(total_buckets_)
    {
    }

    ObjectInfoPtr next(size_t thread) override
    {
        while (auto object_info = iterator->next(thread))
        {
            if (sipHash64(object_info->getPath()) % total_buckets == bucket_id)
                return object_info;
        }
        return nullptr;
    }

    size_t estimatedKeysCount() override
    {
        const size_t total = iterator->estimatedKeysCount();
        if (total == 0 || total == std::numeric_limits<size_t>::max())
            return total;
        return (total - 1) / total_buckets + 1;
    }

    std::optional<UInt64> getSnapshotVersion() const override { return iterator->getSnapshotVersion(); }

    void setEmitProfileEvents(bool value) override
    {
        emit_profile_events = value;
        iterator->setEmitProfileEvents(value);
    }

private:
    const ObjectIterator iterator;
    const size_t bucket_id;
    const size_t total_buckets;
};
}


ReadFromObjectStorageStep::ReadFromObjectStorageStep(
    const StorageID & storage_id_,
    ObjectStoragePtr object_storage_,
    StorageObjectStorageConfigurationPtr configuration_,
    const Names & columns_to_read,
    const NamesAndTypesList & virtual_columns_,
    const SelectQueryInfo & query_info_,
    const StorageSnapshotPtr & storage_snapshot_,
    const std::optional<DB::FormatSettings> & format_settings_,
    bool distributed_processing_,
    ReadFromFormatInfo info_,
    bool need_only_count_,
    ContextPtr context_,
    size_t max_block_size_,
    size_t num_streams_)
    : SourceStepWithFilter(std::make_shared<const Block>(info_.source_header), columns_to_read, query_info_, storage_snapshot_, context_)
    , storage_id(storage_id_)
    , object_storage(object_storage_)
    , configuration(configuration_)
    , info(std::move(info_))
    , virtual_columns(virtual_columns_)
    , format_settings(format_settings_)
    , need_only_count(need_only_count_)
    , max_block_size(max_block_size_)
    , num_streams(num_streams_)
    , max_num_streams(num_streams_)
    , distributed_processing(distributed_processing_)
{
}

QueryPlanStepPtr ReadFromObjectStorageStep::clone() const
{
    return std::make_unique<ReadFromObjectStorageStep>(*this);
}

void ReadFromObjectStorageStep::buildFilterSets()
{
    if (!filter_actions_dag)
        return;

    if (boost::iequals(configuration->getFormat(), "Parquet") || boost::iequals(configuration->getFormat(), "ORC"))
        prepareEagerKeyConditionSets(
            filter_actions_dag,
            storage_snapshot, info.source_header,
            query_info.prewhere_info, query_info.row_level_filter, getContext());

    // It is important to build the inplace sets for the filter here, before reading data from object storage.
    // If we delay building these sets until later in the pipeline, the filter can be applied after the data
    // has already been read, potentially in parallel across many streams. This can significantly reduce the
    // effectiveness of an Iceberg partition pruning, as unnecessary data may be read. Additionally, building ordered sets
    // at this stage enables the KeyCondition class to apply more efficient optimizations than for unordered sets.
    /// Idempotent — sets already built above are skipped via !future_set->get() check.
    VirtualColumnUtils::buildSetsForDAGExcludingGlobalIn(*filter_actions_dag, getContext());
}

void ReadFromObjectStorageStep::applyFilters(ActionDAGNodes added_filter_nodes)
{
    SourceStepWithFilter::applyFilters(std::move(added_filter_nodes));
    buildFilterSets();
}

void ReadFromObjectStorageStep::updatePrewhereInfo(const PrewhereInfoPtr & prewhere_info_value)
{
    info = updateFormatPrewhereInfo(info, query_info.row_level_filter, prewhere_info_value);
    query_info.prewhere_info = prewhere_info_value;
    output_header = std::make_shared<const Block>(info.source_header);
}

void ReadFromObjectStorageStep::initializePipeline(QueryPipelineBuilder & pipeline, const BuildQueryPipelineSettings & build_settings)
{
    /// When this step was deserialized on a worker, SetsSerialization populates ColumnSet
    /// FutureSets after step deserialization completes. Build any eager sets now (idempotent).
    buildFilterSets();

    createIterator();

    auto iterator = iterator_wrapper;

    /// When this step is part of a distributed query plan, each worker task is given a 'bucket_id'
    /// and 'total_buckets' parameter; keep only the files that hash to this bucket so the workers
    /// together read every file exactly once. See BucketFilterObjectIterator.
    if (distributed_read_bucket_count > 1)
    {
        if (!build_settings.parameter_lookup)
            throw Exception(
                ErrorCodes::LOGICAL_ERROR,
                "Distributed ReadFromObjectStorageStep requires task parameters for {} buckets, but parameter_lookup is not set",
                distributed_read_bucket_count);

        const size_t bucket_id = parse<UInt64>(build_settings.parameter_lookup->getParameter("bucket_id").safeGet<String>());
        const size_t num_buckets = build_settings.parameter_lookup->getParameter("total_buckets").safeGet<UInt64>();
        if (num_buckets != distributed_read_bucket_count || bucket_id >= num_buckets)
            throw Exception(
                ErrorCodes::LOGICAL_ERROR,
                "Inconsistent distributed bucket parameters for ReadFromObjectStorageStep: bucket_id={}, total_buckets={}, expected total_buckets={}",
                bucket_id,
                num_buckets,
                distributed_read_bucket_count);

        iterator = std::make_shared<BucketFilterObjectIterator>(iterator, bucket_id, num_buckets);
    }

    Pipes pipes;
    auto context = getContext();
    size_t estimated_keys_count = iterator->estimatedKeysCount();

    if (estimated_keys_count > 1)
        num_streams = std::min(num_streams, estimated_keys_count);
    else
    {
        /// The amount of keys (zero) was probably underestimated.
        /// We will keep one stream for this particular case.
        num_streams = 1;
    }

    // here create for node -> query -> level thread pool
    auto parser_shared_resources = std::make_shared<FormatParserSharedResources>(context->getSettingsRef(), num_streams);

    /// Iceberg reads the row lineage columns from the data file.
    auto format_filter_info = std::make_shared<FormatFilterInfo>(
        info.getFormatFilter(filter_actions_dag, /*keep_row_lineage_columns=*/ configuration->isIcebergConfiguration()),
        context,
        configuration->getColumnMapperForCurrentSchema(storage_snapshot->metadata, context),
        query_info.row_level_filter,
        query_info.prewhere_info);

    for (size_t i = 0; i < num_streams; ++i)
    {
        auto source = std::make_shared<StorageObjectStorageSource>(
            storage_id,
            getName(),
            object_storage,
            configuration,
            storage_snapshot,
            info,
            format_settings,
            context,
            max_block_size,
            iterator,
            parser_shared_resources,
            format_filter_info,
            need_only_count,
            lazy_row_index_registry);

        pipes.emplace_back(std::move(source));
    }
    auto pipe = Pipe::unitePipes(std::move(pipes));
    if (pipe.empty())
        pipe = Pipe(std::make_shared<NullSource>(std::make_shared<const Block>(info.source_header)));

    size_t output_ports = pipe.numOutputPorts();
    const bool parallelize_output = context->getSettingsRef()[Setting::parallelize_output_from_storages];
    if (parallelize_output
        && FormatFactory::instance().checkParallelizeOutputAfterReading(configuration->getFormat(), context)
        && output_ports > 0 && output_ports < max_num_streams)
        pipe.resize(max_num_streams);

    for (const auto & processor : pipe.getProcessors())
        processors.emplace_back(processor);

    pipeline.init(std::move(pipe));
}

void ReadFromObjectStorageStep::createIterator()
{
    if (iterator_wrapper)
        return;

    const ActionsDAG::Node * predicate = nullptr;
    if (filter_actions_dag)
        predicate = filter_actions_dag->getOutputs().at(0);

    auto context = getContext();

    iterator_wrapper = StorageObjectStorageSource::createFileIterator(
        configuration, configuration->getQuerySettings(context), object_storage, storage_snapshot->metadata, distributed_processing,
        context, predicate, filter_actions_dag.get(), virtual_columns, info.hive_partition_columns_to_read_from_file_path, nullptr, context->getFileProgressCallback(),
        /*ignore_archive_globs=*/ false, /*skip_object_metadata=*/ false, /*with_tags=*/ info.requested_virtual_columns.contains("_tags"));
}

static InputOrderInfoPtr convertSortingKeyToInputOrder(const KeyDescription & key_description)
{
    SortDescription sort_description_for_merging;
    for (size_t i = 0; i < key_description.column_names.size(); ++i)
        sort_description_for_merging.push_back(
            SortColumnDescription(key_description.column_names[i], (!key_description.reverse_flags.empty() && key_description.reverse_flags[i]) ? -1 : 1));
    return std::make_shared<const InputOrderInfo>(sort_description_for_merging, sort_description_for_merging.size(), 1, 0);
}

bool ReadFromObjectStorageStep::canUseLazyMaterialization() const
{
    if (need_only_count)
        return false;

    /// The global row index requires per-row file row numbers (ChunkInfoRowNumbers), and the lazy
    /// branch requires reading an explicit set of rows (FormatFilterInfo::rows_to_read).
    /// Only the Parquet reader supports both.
    if (!boost::iequals(configuration->format, "Parquet"))
        return false;

    /// Data lakes can have per-file formats, deletes, and schema evolution; the configuration
    /// proves against the concrete data snapshot that every file can take the lazy path.
    if (!configuration->supportsLazyMaterialization(storage_snapshot->metadata, getContext()))
        return false;

    /// The lazy pass rereads the surviving files and must prove it sees the same generation of
    /// each object (see `LazyRowsObjectIterator::validateObjectGeneration`). A backend whose
    /// metadata may carry no comparable token at all (no `ETag`, unknown size and modification
    /// time — e.g. a web origin) would fail close on that reread even without any concurrent
    /// overwrite, so keep it on the single-pass plan.
    if (!object_storage->supportsObjectGenerationComparison())
        return false;

    /// Even when the two generations are comparable, on most backends the second pass opens an
    /// unconditional read: `HDFSObjectStorage` and the local disk ignore `StoredObject::etag`, so a concurrent in-place overwrite between the metadata probe and the
    /// read could still stitch together rows of two versions of the file. The reread is only
    /// generation-safe when either:
    ///   - the data files are immutable by the format's contract — a data lake never overwrites a
    ///     data file in place, so a file identified by path is always the same generation; or
    ///   - the backend pins the actual read to the captured generation — S3 with
    ///     `s3_validate_etag_on_read` issues the GET with an `If-Match` on the captured ETag and
    ///     rejects a response whose ETag drifted from it (see `ReadBufferFromS3`), which is atomic
    ///     with respect to an overwrite; Azure with `azure_validate_etag_on_read` does the same
    ///     (see `ReadBufferFromAzureBlobStorage`).
    /// The pin only takes effect when the captured metadata actually carries a non-empty `ETag`
    /// (see `createReadBuffer`), and `GCS` accessed through the S3 API is documented to legitimately
    /// return objects without one — so a `GCS`-provider client is not pinned even with the setting
    /// on. Any other provider that unexpectedly yields an empty `ETag` at read time fails close in
    /// `LazyRowsObjectIterator::validateObjectGeneration` instead of degrading to an unpinned read.
    /// For a mutable file on a backend that cannot pin the read, keep the single-pass plan.
    bool reread_is_generation_pinned = false;
#if USE_AWS_S3
    if (object_storage->getType() == ObjectStorageType::S3
        && getContext()->getSettingsRef()[Setting::s3_validate_etag_on_read])
    {
        const auto s3_client = object_storage->tryGetS3StorageClient();
        reread_is_generation_pinned = s3_client && s3_client->getProviderType() != S3::ProviderType::GCS;
    }
#endif
    if (object_storage->getType() == ObjectStorageType::Azure
        && getContext()->getSettingsRef()[Setting::azure_validate_etag_on_read])
        reread_is_generation_pinned = true;
    if (!configuration->dataFilesAreImmutable() && !reread_is_generation_pinned)
        return false;

    /// The transformed plan is not serializable.
    if (distributed_read_bucket_count)
        return false;

    return true;
}

std::unique_ptr<LazilyReadFromObjectStorage> ReadFromObjectStorageStep::keepOnlyRequiredColumnsAndCreateLazyReadStep(const NameSet & required_names)
{
    /// `StorageObjectStorage::read` propagates a bare row policy (no PREWHERE) into
    /// `info.row_level_filter`, which the split pins to the main pass; keep this guard in case a
    /// caller constructs the step without that propagation, since the source would still evaluate
    /// the filter in the main pass via `FormatFilterInfo`.
    NameSet names_to_keep = required_names;
    if (!info.row_level_filter && query_info.row_level_filter)
        for (const auto & column : query_info.row_level_filter->actions.getRequiredColumns())
            names_to_keep.insert(column.name);

    auto lazy_info = splitLazilyReadColumnsFromFormatInfo(info, names_to_keep);
    if (!lazy_info)
        return {};

    output_header = std::make_shared<const Block>(info.source_header);

    NameSet lazy_names;
    for (const auto & column : lazy_info->source_header)
        lazy_names.insert(column.name);
    std::erase_if(required_source_columns, [&](const String & name) { return lazy_names.contains(name); });

    lazy_row_index_registry = std::make_shared<LazyObjectStorageFileRegistry>();

    auto lazy_source_header = std::make_shared<const Block>(lazy_info->source_header);
    auto lazy_step = std::make_unique<LazilyReadFromObjectStorage>(
        std::move(lazy_source_header),
        storage_id,
        object_storage,
        configuration,
        storage_snapshot,
        format_settings,
        std::move(*lazy_info),
        getContext(),
        max_block_size);

    return lazy_step;
}

bool ReadFromObjectStorageStep::requestReadingInOrder() const
{
    return configuration->isDataSortedBySortingKey(storage_snapshot->metadata, getContext());
}

InputOrderInfoPtr ReadFromObjectStorageStep::getDataOrder() const
{
    return convertSortingKeyToInputOrder(storage_snapshot->metadata->getSortingKey());
}

bool ReadFromObjectStorageStep::isSerializable() const
{
    if (distributed_processing || query_info.row_level_filter || lazy_row_index_registry)
        return false;
    /// DataLake sources must have a pinned snapshot (e.g. Iceberg, delta-kernel-rs or native DeltaLake)
    /// so every worker reads the same consistent file list; reject any DataLake configuration without
    /// a reproducible snapshot state.
    if (configuration && configuration->isDataLakeConfiguration())
    {
        if (!storage_snapshot || !storage_snapshot->metadata || !storage_snapshot->metadata->datalake_table_state.has_value())
            return false;
    }
    return tryObjectStorageEngineToTableFunction(configuration).has_value();
}

void ReadFromObjectStorageStep::setDistributedRead(size_t bucket_count)
{
    distributed_read_bucket_count = bucket_count;
}

Strings ReadFromObjectStorageStep::getShardsForDistributedRead() const
{
    if (distributed_read_bucket_count == 0)
        return {"0"};

    Strings list_of_shards;
    list_of_shards.reserve(distributed_read_bucket_count);
    for (size_t i = 0; i < distributed_read_bucket_count; ++i)
        list_of_shards.push_back(std::to_string(i));
    return list_of_shards;
}

void ReadFromObjectStorageStep::serialize(Serialization & ctx) const
{
    /// Serialize the object-storage source config faithfully by reusing the table-function args
    /// (endpoint / credentials / format / schema / iceberg metadata pointer) that
    /// object_storage_cluster already ships to workers. The worker reconstructs the reader from these.
    auto table_function_name = tryObjectStorageEngineToTableFunction(configuration);
    if (!table_function_name)
        throw Exception(
            ErrorCodes::LOGICAL_ERROR,
            "Can't find table function for engine {}",
            configuration ? configuration->getEngineName() : "null");
    writeStringBinary(*table_function_name, ctx.out);

    auto args = configuration->createArgsWithAccessData();
    writeStringBinary(args->formatWithSecretsOneLine(), ctx.out);

    /// Serialize `required_source_columns` (the pre-PREWHERE read set passed to
    /// `prepareReadingFromFormat`), not `getOutputHeader()->getNames()`, because
    /// `updatePrewhereInfo` on the worker expects PREWHERE input columns to still be
    /// present in `format_header` and prunes them when `remove_prewhere_column` is set.
    writeVarUInt(required_source_columns.size(), ctx.out);
    for (const auto & column : required_source_columns)
        writeStringBinary(column, ctx.out);

    auto prewhere_info = getPrewhereInfo();
    const bool has_columns_desc = storage_snapshot && storage_snapshot->metadata && !storage_snapshot->metadata->columns.empty();
    const bool has_hive_columns = !info.hive_partition_columns_to_read_from_file_path.empty();
    const bool has_datalake_state = storage_snapshot && storage_snapshot->metadata && storage_snapshot->metadata->datalake_table_state.has_value();
    /// For formats that do not support reading a subset of columns (e.g. CSV/TSV),
    /// unrequested Hive partition columns are absent from `info.hive_partition_columns_to_read_from_file_path`
    /// but still present in `metadata->columns`. Ship `info.format_header` as `file_columns` so
    /// `prepareReadingFromFormat` on the worker does not expect them in the physical data file.
    const bool has_file_columns = !prewhere_info && has_columns_desc && !info.format_header.empty()
        && info.format_header.columns() < storage_snapshot->metadata->getColumns().getAllPhysical().size();
    const bool has_table_format_settings = configuration->table_format_settings_changes.has_value();

    UInt32 flags = 0;
    if (need_only_count)
        flags |= FLAG_NEED_ONLY_COUNT;
    if (filter_actions_dag)
        flags |= FLAG_HAS_FILTER;
    if (prewhere_info)
        flags |= FLAG_HAS_PREWHERE;
    if (has_columns_desc)
        flags |= FLAG_HAS_COLUMNS_DESC;
    if (has_hive_columns)
        flags |= FLAG_HAS_HIVE_COLUMNS;
    if (has_datalake_state)
        flags |= FLAG_HAS_DATALAKE_STATE;
    if (has_file_columns)
        flags |= FLAG_HAS_FILE_COLUMNS;
    if (has_table_format_settings)
        flags |= FLAG_HAS_TABLE_FORMAT_SETTINGS;
    writeVarUInt(flags, ctx.out);

    writeVarUInt(max_block_size, ctx.out);
    writeVarUInt(num_streams, ctx.out);
    writeVarUInt(distributed_read_bucket_count, ctx.out);

    writeStringBinary(storage_id.database_name, ctx.out);
    writeStringBinary(storage_id.table_name, ctx.out);
    writeBinary(storage_id.uuid, ctx.out);

    if (has_columns_desc)
        writeStringBinary(storage_snapshot->metadata->columns.toString(/*include_comments=*/ false), ctx.out);

    if (has_hive_columns)
        info.hive_partition_columns_to_read_from_file_path.writeTextWithNamesInStorage(ctx.out);

    if (has_datalake_state)
        serializeDataLakeTableStateSnapshot(*storage_snapshot->metadata->datalake_table_state, ctx.out);

    if (has_file_columns)
        info.format_header.getNamesAndTypesList().writeTextWithNamesInStorage(ctx.out);

    if (has_table_format_settings)
    {
        Settings table_settings;
        table_settings.applyChanges(*configuration->table_format_settings_changes);
        table_settings.write(ctx.out);
    }

    /// Preserve the effective object path list and read_path for non-DataLake configurations
    /// (e.g. tables with multiple generated files from `s3_create_new_file_on_insert = 1`,
    /// or `partition_strategy = 'hive'` whose `read_path` has the recursive `/**.<ext>` glob).
    if (!configuration->isDataLakeConfiguration())
    {
        const auto & paths = configuration->getPaths();
        writeVarUInt(paths.size(), ctx.out);
        for (const auto & p : paths)
            writeStringBinary(p.path, ctx.out);
        writeStringBinary(configuration->getPathForRead().path, ctx.out);
    }
    else
    {
        writeVarUInt(0, ctx.out);
        writeStringBinary("", ctx.out);
    }

    if (filter_actions_dag)
        filter_actions_dag->serialize(ctx.out, ctx.registry);

    /// The optimizer can move the predicate into PREWHERE on the storage step (e.g. for Iceberg),
    /// in which case it lives here rather than in filter_actions_dag; ship it so the worker filters.
    if (prewhere_info)
        prewhere_info->serialize(ctx);
}

std::unique_ptr<IQueryPlanStep> ReadFromObjectStorageStep::deserialize(Deserialization & ctx)
{
    /// `ReadFromObjectStorageStep` carries resolved object-storage credentials, paths,
    /// schema, DataLake snapshot state, and table-level settings intended only for trusted
    /// internal distributed-plan workers. Reject client-supplied `QueryPlan` packets up front
    /// (client-serialized plans use `ReadFromTableStep` / `ReadFromTableFunctionStep` instead).
    if (ctx.from_untrusted_client)
        throw Exception(
            ErrorCodes::ACCESS_DENIED,
            "Step {} cannot be deserialized from a client-supplied query plan",
            STEP_NAME);

    String engine_name;
    readStringBinary(engine_name, ctx.in);
    String args_str;
    readStringBinary(args_str, ctx.in);

    Names column_names;
    size_t num_columns = 0;
    readVarUInt(num_columns, ctx.in);
    column_names.reserve(std::min<size_t>(num_columns, 1024));
    for (size_t i = 0; i < num_columns; ++i)
    {
        String column;
        readStringBinary(column, ctx.in);
        column_names.push_back(std::move(column));
    }

    UInt32 flags = 0;
    readVarUInt(flags, ctx.in);
    const bool step_need_only_count = flags & FLAG_NEED_ONLY_COUNT;
    const bool has_filter = flags & FLAG_HAS_FILTER;
    const bool has_prewhere = flags & FLAG_HAS_PREWHERE;
    const bool has_columns_desc = flags & FLAG_HAS_COLUMNS_DESC;
    const bool has_hive_columns = flags & FLAG_HAS_HIVE_COLUMNS;
    const bool has_datalake_state = flags & FLAG_HAS_DATALAKE_STATE;
    const bool has_file_columns = flags & FLAG_HAS_FILE_COLUMNS;
    const bool has_table_format_settings = flags & FLAG_HAS_TABLE_FORMAT_SETTINGS;

    size_t step_max_block_size = 0;
    size_t step_num_streams = 0;
    size_t bucket_count = 0;
    readVarUInt(step_max_block_size, ctx.in);
    readVarUInt(step_num_streams, ctx.in);
    readVarUInt(bucket_count, ctx.in);

    String storage_database_name;
    String storage_table_name;
    UUID storage_uuid = UUIDHelpers::Nil;
    readStringBinary(storage_database_name, ctx.in);
    readStringBinary(storage_table_name, ctx.in);
    readBinary(storage_uuid, ctx.in);
    StorageID step_storage_id(storage_database_name, storage_table_name, storage_uuid);

    const auto & worker_settings = ctx.context->getSettingsRef();
    const size_t max_allowed_streams = std::max<size_t>(worker_settings[Setting::max_threads], 1);
    const size_t max_allowed_block_size = std::max<size_t>(worker_settings[Setting::max_block_size], 1);
    step_num_streams = std::clamp<size_t>(step_num_streams, 1, max_allowed_streams);
    step_max_block_size = std::clamp<size_t>(step_max_block_size, 1, max_allowed_block_size);

    String columns_desc_str;
    if (has_columns_desc)
        readStringBinary(columns_desc_str, ctx.in);

    NamesAndTypesList hive_partition_columns;
    if (has_hive_columns)
        hive_partition_columns.readTextWithNamesInStorage(ctx.in);

    std::optional<DataLakeTableStateSnapshot> datalake_state;
    if (has_datalake_state)
        datalake_state = deserializeDataLakeTableStateSnapshot(ctx.in);

    NamesAndTypesList file_columns;
    if (has_file_columns)
        file_columns.readTextWithNamesInStorage(ctx.in);

    std::optional<Settings> table_settings;
    if (has_table_format_settings)
    {
        table_settings.emplace(ctx.context->getGlobalContext()->getSettingsCopy());
        table_settings->read(ctx.in);
    }

    StorageObjectStorageConfiguration::Paths serialized_paths;
    size_t num_paths = 0;
    readVarUInt(num_paths, ctx.in);
    serialized_paths.reserve(std::min<size_t>(num_paths, 1024));
    for (size_t i = 0; i < num_paths; ++i)
    {
        String p;
        readStringBinary(p, ctx.in);
        serialized_paths.emplace_back(std::move(p));
    }
    String serialized_read_path;
    readStringBinary(serialized_read_path, ctx.in);

    std::optional<ActionsDAG> filter_dag;
    if (has_filter)
        filter_dag = ActionsDAG::deserialize(ctx.in, ctx.registry, ctx.context, ctx.max_type_complexity);

    PrewhereInfoPtr prewhere_info;
    if (has_prewhere)
        prewhere_info = std::make_shared<PrewhereInfo>(PrewhereInfo::deserialize(ctx));

    /// Reconstruct the StorageObjectStorage from the serialized table-function form
    /// (engine + createArgsWithAccessData args) — the same faithful config object_storage_cluster
    /// ships to workers.
    ASTPtr func_ast = parseObjectStorageTableFunction(engine_name, args_str);

    auto table_function = TableFunctionFactory::instance().get(func_ast, ctx.context);
    ColumnsDescription columns_desc = has_columns_desc
        ? ColumnsDescription::parse(columns_desc_str)
        : table_function->getActualTableStructureWithAccess(ctx.context, /*is_insert_query=*/ false);
    /// Trusted internal distributed-plan workers skip redundant CREATE TEMPORARY TABLE and
    /// source-level grants because the initiator already authorized access to the source
    /// table/table-function (e.g. a user with only SELECT on a StorageS3 table).
    StoragePtr storage = table_function->execute(
        func_ast,
        ctx.context,
        table_function->getName(),
        std::move(columns_desc),
        /*use_global_context=*/ false,
        /*is_insert_query=*/ false,
        /*check_create_temporary_table=*/ false,
        /*check_source_access=*/ false);

    /// Table functions return the real storage wrapped in a lazy StorageTableFunctionProxy; unwrap it.
    StoragePtr nested = storage;
    if (auto * proxy = dynamic_cast<StorageProxy *>(storage.get()))
        nested = proxy->getNested();

    auto * object_storage_table = dynamic_cast<StorageObjectStorage *>(nested.get());
    if (!object_storage_table)
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "Deserialized storage for step {} is not a StorageObjectStorage, got '{}'",
            STEP_NAME, storage ? storage->getName() : "null");

    auto object_storage = object_storage_table->getObjectStorage();
    auto configuration = object_storage_table->getObjectStorageConfiguration();
    if (configuration->isDataLakeConfiguration())
    {
        /// Pin the table to the snapshot chosen by the initiator (replacing any metadata
        /// already populated during `table_function->execute`), so that the worker lists the
        /// same files and partition values instead of replaying the table log on its own.
        if (datalake_state.has_value())
            configuration->initializeFromTableState(object_storage, ctx.context, *datalake_state);
        else
            configuration->lazyInitializeIfNeeded(object_storage, ctx.context);
    }
    else
    {
        if (!serialized_paths.empty())
            configuration->setPaths(serialized_paths);
        if (!serialized_read_path.empty())
            configuration->setPathForRead(serialized_read_path);
    }

    DB::FormatSettings worker_format_settings = table_settings.has_value()
        ? getFormatSettings(ctx.context, *table_settings)
        : getFormatSettings(ctx.context);
    configuration->modifyFormatSettings(worker_format_settings, *ctx.context);

    auto metadata = object_storage_table->getInMemoryMetadataPtr(ctx.context, /*bypass_metadata_cache=*/ false);
    if (datalake_state.has_value())
    {
        StorageInMemoryMetadata pinned = *metadata;
        pinned.setDataLakeTableState(*datalake_state);
        /// Reload columns, sorting key, and virtuals from the pinned snapshot so a concurrent
        /// schema evolution commit between planning and worker execution cannot diverge from
        /// the pinned snapshot state (mirrors StorageObjectStorage::read).
        if (configuration->shouldReloadSchemaForConsistency(ctx.context))
        {
            if (auto rebuilt = configuration->buildStorageMetadataFromState(*datalake_state, ctx.context))
            {
                pinned = rebuilt->withVirtuals(VirtualColumnUtils::getVirtualsForFileLikeStorage(
                    rebuilt->columns, ctx.context, worker_format_settings, configuration->partition_strategy_type));
                pinned.setDataLakeTableState(*datalake_state);
            }
        }
        metadata = std::make_shared<StorageInMemoryMetadata>(std::move(pinned));
    }
    auto storage_snapshot = object_storage_table->getStorageSnapshot(metadata, ctx.context);

    SelectQueryInfo query_info;
    /// Provide a minimal SELECT AST so plan optimizations on the worker (e.g. prewhere's
    /// SelectQueryInfo::isFinal) don't dereference a null query pointer. The predicate itself
    /// is carried by filter_actions_dag, not by this AST.
    query_info.query = make_intrusive<ASTSelectQuery>();
    auto virtual_columns = metadata->virtuals.getSampleBlock(
        VirtualsKind::All, VirtualsMaterializationPlace::Reader).getNamesAndTypesList();

    PrepareReadingFromFormatHiveParams hive_params;
    if (!hive_partition_columns.empty())
        hive_params.hive_partition_columns_to_read_from_file_path_map = hive_partition_columns.getNameToTypeMap();

    if (!file_columns.empty())
    {
        hive_params.file_columns = std::move(file_columns);
    }
    else if (!hive_partition_columns.empty())
    {
        for (const auto & col : metadata->getColumns().getAllPhysical())
        {
            if (!hive_params.hive_partition_columns_to_read_from_file_path_map.contains(col.name))
                hive_params.file_columns.push_back(col);
        }
    }

    const bool supports_subset_of_columns = FormatFactory::instance().checkIfFormatSupportsSubsetOfColumns(
        configuration->getFormat(), ctx.context, worker_format_settings);
    const bool supports_tuple_elements = FormatFactory::instance().checkIfFormatSupportsPrewhere(
        configuration->getFormat(), ctx.context, worker_format_settings);

    auto read_from_format_info = configuration->prepareReadingFromFormat(
        object_storage, column_names, storage_snapshot,
        supports_subset_of_columns,
        supports_tuple_elements, ctx.context, hive_params);

    auto step = std::make_unique<ReadFromObjectStorageStep>(
        step_storage_id,
        object_storage,
        configuration,
        column_names,
        virtual_columns,
        query_info,
        storage_snapshot,
        std::move(worker_format_settings),
        /*distributed_processing=*/ false,
        std::move(read_from_format_info),
        step_need_only_count,
        ctx.context,
        step_max_block_size,
        step_num_streams);

    /// Re-attach PREWHERE and move the deserialized filter DAG directly without calling
    /// applyFilters: SetsSerialization populates ColumnSet FutureSets only after all steps
    /// finish deserializing, so touching FutureSets here would dereference null pointers.
    /// Eager set building runs in initializePipeline instead.
    if (prewhere_info)
        step->updatePrewhereInfo(prewhere_info);
    if (filter_dag)
        step->filter_actions_dag = std::make_shared<const ActionsDAG>(std::move(*filter_dag));
    if (bucket_count)
        step->setDistributedRead(bucket_count);

    ctx.storage_holders.push_back(storage);
    return step;
}

void registerReadFromObjectStorageStep(QueryPlanStepRegistry & registry);
void registerReadFromObjectStorageStep(QueryPlanStepRegistry & registry)
{
    registry.registerStep(ReadFromObjectStorageStep::STEP_NAME, ReadFromObjectStorageStep::deserialize);
}

}
