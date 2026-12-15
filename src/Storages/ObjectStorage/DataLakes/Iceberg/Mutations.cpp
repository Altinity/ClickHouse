#include <Columns/ColumnLowCardinality.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/ExternalPathResolver.h>
#include <Columns/ColumnNullable.h>
#include <Columns/ColumnString.h>
#include <Core/ColumnsWithTypeAndName.h>
#include <Core/Settings.h>
#include <Core/UUID.h>
#include <DataTypes/DataTypeLowCardinality.h>
#include <DataTypes/DataTypeNullable.h>
#include <DataTypes/DataTypeString.h>
#include <DataTypes/DataTypesNumber.h>
#include <Databases/DataLake/Common.h>
#include <Databases/DataLake/ICatalog.h>
#include <Disks/DiskObjectStorage/ObjectStorages/StoredObject.h>
#include <Formats/FormatFactory.h>
#include <IO/CompressionMethod.h>
#include <Interpreters/Context.h>
#include <Interpreters/ProcessList.h>
#include <Processors/Chunk.h>
#include <Processors/Executors/PullingPipelineExecutor.h>
#include <QueryPipeline/QueryPipelineBuilder.h>
#include <Storages/AlterCommands.h>
#include <Storages/MutationCommands.h>
#include <Storages/StorageInMemoryMetadata.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/AlterDropPartitionExecutor.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Constant.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/DeletionVectorWriter.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergWrites.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/ManifestFile.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/MetadataGenerator.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/NameMapping.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Mutations.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/PersistentTableComponents.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/PositionDeleteTransform.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/StatelessMetadataFileGetter.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Utils.h>
#include <Storages/ObjectStorage/StorageObjectStorage.h>
#include <Storages/ObjectStorage/StorageObjectStorageSource.h>
#include <Storages/VirtualColumnUtils.h>
#include <Poco/JSON/Array.h>
#include <Poco/JSON/Object.h>
#include <Common/Exception.h>
#include <Common/FailPoint.h>
#include <Common/logger_useful.h>
#include <limits>
#include <unordered_set>

namespace DB::ErrorCodes
{
extern const int BAD_ARGUMENTS;
extern const int LOGICAL_ERROR;
extern const int LIMIT_EXCEEDED;
extern const int NOT_IMPLEMENTED;
extern const int SUPPORT_IS_DISABLED;
extern const int QUERY_WAS_CANCELLED;
}

namespace DB::DataLakeStorageSetting
{
extern const DataLakeStorageSettingsBool iceberg_use_version_hint;
extern const DataLakeStorageSettingsString iceberg_metadata_file_path;
}

namespace DB::FailPoints
{
extern const char iceberg_writes_cleanup[];
}

namespace DB::Iceberg
{

#if USE_AVRO

static constexpr const char * block_datafile_path = "_iceberg_metadata_file_path";
static constexpr const char * block_row_number = "_row_number";
static constexpr auto MAX_TRANSACTION_RETRIES = 100;

/// Walk an Iceberg type descriptor and return the highest field id found.
static Int32 getHighestFieldIdFromType(const Poco::Dynamic::Var & type_var)
{
    if (type_var.type() != typeid(Poco::JSON::Object::Ptr))
        return 0;
    auto obj = type_var.extract<Poco::JSON::Object::Ptr>();
    Int32 result = 0;

    auto type_str = obj->optValue<String>(Iceberg::f_type, "");
    if (type_str == "struct")
    {
        auto fields = obj->getArray(Iceberg::f_fields);
        for (UInt32 i = 0; i < fields->size(); ++i)
        {
            auto field = fields->getObject(i);
            result = std::max(result, field->getValue<Int32>(Iceberg::f_id));
            result = std::max(result, getHighestFieldIdFromType(field->get(Iceberg::f_type)));
        }
    }
    else if (type_str == "list")
    {
        result = std::max(result, obj->getValue<Int32>(Iceberg::f_element_id));
        result = std::max(result, getHighestFieldIdFromType(obj->get(Iceberg::f_element)));
    }
    else if (type_str == "map")
    {
        result = std::max(result, obj->getValue<Int32>(Iceberg::f_key_id));
        result = std::max(result, obj->getValue<Int32>(Iceberg::f_value_id));
        result = std::max(result, getHighestFieldIdFromType(obj->get(Iceberg::f_key)));
        result = std::max(result, getHighestFieldIdFromType(obj->get(Iceberg::f_value)));
    }
    return result;
}

/// Whether the schema already reflects `command`. Used after a commit attempt whose outcome is
/// unknown: the catalog may have applied the update and still reported a failure, in which case
/// re-applying the same command on the refreshed metadata would fail with "Column already exists"
/// or "Not found column" for an ALTER that actually succeeded.
static bool alterAlreadyApplied(const MetadataGenerator & generator, const AlterCommand & command, bool allow_aggregate_function_states)
{
    switch (command.type)
    {
        case AlterCommand::Type::ADD_COLUMN:
            return generator.isAddColumnApplied(command.column_name, command.data_type, command.first, command.after_column);
        case AlterCommand::Type::DROP_COLUMN:
            return generator.isDropColumnApplied(command.column_name);
        case AlterCommand::Type::RENAME_COLUMN:
            return generator.isRenameColumnApplied(command.column_name, command.rename_to);
        case AlterCommand::Type::MODIFY_COLUMN:
            return generator.isModifyColumnApplied(
                command.column_name, command.data_type, command.first, command.after_column, allow_aggregate_function_states);
        default:
            return false;
    }
}

/// Return the highest field id across all fields in an Iceberg schema object.
static Int32 getHighestFieldId(Poco::JSON::Object::Ptr schema)
{
    Int32 result = 0;
    auto fields = schema->getArray(Iceberg::f_fields);
    for (UInt32 i = 0; i < fields->size(); ++i)
    {
        auto field = fields->getObject(i);
        result = std::max(result, field->getValue<Int32>(Iceberg::f_id));
        result = std::max(result, getHighestFieldIdFromType(field->get(Iceberg::f_type)));
    }
    return result;
}

struct DeleteFileWriteResult
{
    /// Metadata path (e.g. "wasb://container@account/table/data/uuid-deletes.parquet")
    Iceberg::IcebergPathFromMetadata path;
    Int64 total_rows{};
    Int64 total_bytes{};
};

using DataFileWriteResultByPartitionKey = std::unordered_map<ChunkPartitioner::PartitionKey, DeleteFileWriteResult, ChunkPartitioner::PartitionKeyHasher>;
using DataFileStatisticsByPartitionKey = std::unordered_map<ChunkPartitioner::PartitionKey, DataFileStatistics, ChunkPartitioner::PartitionKeyHasher>;

struct DataFileWriteResultWithStats
{
    DataFileWriteResultByPartitionKey files_by_partition;
    DataFileStatisticsByPartitionKey statistics_by_partition;
};

struct WriteDataFilesResult
{
    DataFileWriteResultWithStats delete_file;
    /// Empty unless this is an UPDATE, which also writes new data files.
    DataFileWriteResultWithStats data_file;
};

/// The rows a mutation of a format version 3 table deletes, which go to deletion vectors instead of position delete files.
struct DeletedPositions
{
    std::map<String, roaring::Roaring64Map> positions_by_data_file;
    std::map<String, ChunkPartitioner::PartitionKey> partition_of_data_file;
};

static Block getPositionDeleteFileSampleBlock()
{
    ColumnsWithTypeAndName delete_file_columns_desc;
    delete_file_columns_desc.push_back(
        ColumnWithTypeAndName(std::make_shared<DataTypeString>(), IcebergPositionDeleteTransform::data_file_path_column_name));
    delete_file_columns_desc.push_back(
        ColumnWithTypeAndName(std::make_shared<DataTypeInt64>(), IcebergPositionDeleteTransform::positions_column_name));

    return Block(delete_file_columns_desc);
}

static Block getNonVirtualColumns(const Block & block, bool remove_low_cardinality = false)
{
    auto virtual_columns_desc = VirtualColumnUtils::getVirtualNamesForFileLikeStorage();
    std::unordered_set<String> virtual_columns;
    for (const auto & column_desc : virtual_columns_desc)
        virtual_columns.insert(column_desc);
    ColumnsWithTypeAndName columns;
    for (size_t i = 0; i < block.getNames().size(); ++i)
    {
        if (virtual_columns.contains(block.getNames()[i]))
            continue;
        auto col_type = block.getDataTypes()[i];
        auto col_data = block.getColumns()[i];
        if (remove_low_cardinality)
        {
            col_type = removeLowCardinality(col_type);
            col_data = col_data->convertToFullColumnIfLowCardinality();
        }
        columns.push_back(ColumnWithTypeAndName(col_data, col_type, block.getNames()[i]));
    }
    return Block(columns);
}

static std::vector<std::pair<ChunkPartitioner::PartitionKey, Chunk>>
getPartitionedChunks(const Chunk & chunk, std::optional<ChunkPartitioner> & chunk_partitioner)
{
    if (chunk_partitioner.has_value())
        return chunk_partitioner->partitionChunk(chunk);
    auto unpartitioned_result = std::vector<std::pair<ChunkPartitioner::PartitionKey, Chunk>>{};
    unpartitioned_result.emplace_back(ChunkPartitioner::PartitionKey{}, chunk.clone());
    return unpartitioned_result;
}


static std::optional<WriteDataFilesResult> writeDataFiles(
    const MutationCommands & commands,
    ContextPtr context,
    StorageMetadataPtr metadata,
    StoragePtr storage_ptr,
    ObjectStoragePtr object_storage,
    String write_format,
    FileNamesGenerator & generator,
    const Iceberg::IcebergPathResolver & path_resolver,
    const std::optional<FormatSettings> & format_settings,
    std::optional<ChunkPartitioner> & chunk_partitioner,
    Poco::JSON::Object::Ptr data_schema,
    DeletedPositions * deleted_positions)
{
    chassert(commands.size() == 1);
    auto iceberg_format_settings = format_settings;
    if (!iceberg_format_settings)
        iceberg_format_settings = getFormatSettings(context);
    iceberg_format_settings->parquet.output_timestamp_adjusted_to_utc_from_timezone = true;
    DataFileWriteResultByPartitionKey delete_data_result;
    DataFileStatisticsByPartitionKey delete_data_statistics;
    std::unordered_map<ChunkPartitioner::PartitionKey, std::unique_ptr<WriteBuffer>, ChunkPartitioner::PartitionKeyHasher> delete_data_write_buffers;
    std::unordered_map<ChunkPartitioner::PartitionKey, OutputFormatPtr, ChunkPartitioner::PartitionKeyHasher> delete_data_writers;

    DataFileWriteResultByPartitionKey update_data_result;
    DataFileStatisticsByPartitionKey update_data_statistics;
    std::unordered_map<ChunkPartitioner::PartitionKey, std::unique_ptr<WriteBuffer>, ChunkPartitioner::PartitionKeyHasher> update_data_write_buffers;
    std::unordered_map<ChunkPartitioner::PartitionKey, OutputFormatPtr, ChunkPartitioner::PartitionKeyHasher> update_data_writers;

    if (commands[0].type == MutationCommand::UPDATE || commands[0].type == MutationCommand::DELETE)
    {
        MutationsInterpreter::Settings settings(true);
        settings.return_all_columns = true;
        settings.return_mutated_rows = true;

        auto delete_commands = commands;
        delete_commands[0].type = MutationCommand::DELETE;

        auto interpreter = std::make_unique<MutationsInterpreter>(storage_ptr, metadata, delete_commands, context, settings);
        auto pipeline = QueryPipelineBuilder::getPipeline(interpreter->execute());
        PullingPipelineExecutor executor(pipeline);

        auto header = interpreter->getUpdatedHeader();

        Block block;
        bool has_any_rows = false;
        while (executor.pull(block))
        {
            if (block.rows() == 0)
                continue;

            has_any_rows = true;
            Chunk chunk(block.getColumns(), block.rows());
            auto partition_result = getPartitionedChunks(chunk, chunk_partitioner);


            size_t col_data_filename_index = block.getPositionByName(block_datafile_path);
            size_t col_position_index = block.getPositionByName(block_row_number);
            ColumnWithTypeAndName col_data_filename = block.getByPosition(col_data_filename_index);
            ColumnWithTypeAndName col_position = block.getByPosition(col_position_index);

            for (const auto & [partition_key, partition_chunk] : partition_result)
            {
                if (deleted_positions)
                {
                    const auto file_paths = partition_chunk.getColumns()[col_data_filename_index]->convertToFullColumnIfLowCardinality();
                    const IColumn * positions = partition_chunk.getColumns()[col_position_index].get();
                    if (const auto * nullable = typeid_cast<const ColumnNullable *>(positions))
                    {
                        const auto & null_map = nullable->getNullMapData();
                        if (std::any_of(null_map.begin(), null_map.end(), [](UInt8 x) { return x != 0; }))
                            throw Exception(ErrorCodes::LOGICAL_ERROR, "Unexpected null _row_number");
                        positions = &nullable->getNestedColumn();
                    }
                    for (size_t row = 0; row < partition_chunk.getNumRows(); ++row)
                    {
                        const String file_path(file_paths->getDataAt(row));
                        deleted_positions->positions_by_data_file[file_path].add(positions->get64(row));
                        deleted_positions->partition_of_data_file.emplace(file_path, partition_key);
                    }
                    continue;
                }

                if (!delete_data_statistics.contains(partition_key))
                    delete_data_statistics.emplace(partition_key, DataFileStatistics(IcebergPositionDeleteTransform::getSchemaFields()));

                if (!delete_data_writers.contains(partition_key))
                {
                    auto delete_file_path = generator.generatePositionDeleteFile();

                    delete_data_result[partition_key].path = delete_file_path;
                    auto write_buffer = object_storage->writeObject(
                        StoredObject(path_resolver.resolve(delete_file_path)),
                        WriteMode::Rewrite,
                        std::nullopt,
                        DBMS_DEFAULT_BUFFER_SIZE,
                        context->getWriteSettings());

                    auto delete_file_sample_block = getPositionDeleteFileSampleBlock();
                    ColumnMapperPtr column_mapper = std::make_shared<ColumnMapper>();
                    std::unordered_map<String, Int64> field_ids;
                    field_ids[IcebergPositionDeleteTransform::positions_column_name] = IcebergPositionDeleteTransform::positions_column_field_id;
                    field_ids[IcebergPositionDeleteTransform::data_file_path_column_name] = IcebergPositionDeleteTransform::data_file_path_column_field_id;
                    column_mapper->setStorageColumnEncoding(std::move(field_ids));
                    /// `file_path` is Iceberg `string`, so mark it: without this the string-path-aware
                    /// writer would emit it as `binary` and produce spec-incompatible delete files.
                    column_mapper->setIcebergStringPaths({String(IcebergPositionDeleteTransform::data_file_path_column_name)});
                    FormatFilterInfoPtr format_filter_info = std::make_shared<FormatFilterInfo>(nullptr, context, column_mapper, nullptr, nullptr);
                    auto output_format = FormatFactory::instance().getOutputFormat(
                        write_format, *write_buffer, delete_file_sample_block, context, iceberg_format_settings, format_filter_info);

                    delete_data_write_buffers[partition_key] = std::move(write_buffer);
                    delete_data_writers[partition_key] = std::move(output_format);
                }

                col_data_filename.column = partition_chunk.getColumns()[col_data_filename_index];
                col_position.column = partition_chunk.getColumns()[col_position_index];

                /// The virtual column `_iceberg_metadata_file_path` may arrive as
                /// LowCardinality(String) from the pipeline, but the position delete
                /// file format expects plain String. Unwrap it.
                col_data_filename.column = col_data_filename.column->convertToFullColumnIfLowCardinality();
                col_data_filename.type = removeLowCardinality(col_data_filename.type);

                if (const ColumnNullable * nullable = typeid_cast<const ColumnNullable *>(col_position.column.get()))
                {
                    const auto & null_map = nullable->getNullMapData();
                    if (std::any_of(null_map.begin(), null_map.end(), [](UInt8 x) { return x != 0; }))
                        throw Exception(ErrorCodes::LOGICAL_ERROR, "Unexpected null _row_number");
                    col_position.column = nullable->getNestedColumnPtr();
                    col_position.type = removeNullable(col_position.type);
                }

                /// _iceberg_metadata_file_path already contains the correct metadata path format
                /// (e.g. wasb://container@host/.../data/xxx.parquet or /iceberg/.../data/xxx.parquet)
                /// so no transformation is needed.
                Columns chunk_pos_delete;
                chunk_pos_delete.push_back(col_data_filename.column);
                chunk_pos_delete.push_back(col_position.column);
                auto stats_chunk = Chunk(chunk_pos_delete, partition_chunk.getNumRows());
                delete_data_statistics.at(partition_key).update(stats_chunk);

                Block delete_file_block({col_data_filename, col_position});
                delete_data_result[partition_key].total_rows += delete_file_block.rows();
                delete_data_writers[partition_key]->write(delete_file_block);
            }
        }

        if (!has_any_rows)
            return std::nullopt;

        for (const auto & [partition_key, _] : delete_data_result)
        {
            delete_data_writers[partition_key]->flush();
            delete_data_writers[partition_key]->finalize();
            delete_data_statistics.at(partition_key).addColumnSizesOnDisk(
                delete_data_writers[partition_key]->getColumnSizesOnDisk(), getPositionDeleteFileSampleBlock());
            delete_data_write_buffers[partition_key]->finalize();
            {
                auto delete_bytes = delete_data_write_buffers[partition_key]->count();
                if (delete_bytes == 0)
                    delete_bytes = object_storage->getObjectMetadata(
                        path_resolver.resolve(delete_data_result[partition_key].path), /*with_tags=*/ false).size_bytes;
                delete_data_result[partition_key].total_bytes = static_cast<Int32>(delete_bytes);
            }
            delete_data_writers[partition_key].reset();
            delete_data_write_buffers[partition_key].reset();
        }
    }

    if (commands[0].type == MutationCommand::UPDATE)
    {
        MutationsInterpreter::Settings settings(true);
        settings.return_all_columns = true;
        settings.return_mutated_rows = true;

        auto interpreter = std::make_unique<MutationsInterpreter>(storage_ptr, metadata, commands, context, settings);
        auto pipeline = QueryPipelineBuilder::getPipeline(interpreter->execute());
        PullingPipelineExecutor executor(pipeline);

        auto header = interpreter->getUpdatedHeader();
        auto update_sample_block = getNonVirtualColumns(header, /*remove_low_cardinality=*/ true);

        Block block;
        while (executor.pull(block))
        {
            if (block.rows() == 0)
                continue;

            /// Strip virtual columns and unwrap LowCardinality to ensure the
            /// block types are compatible with the Avro serializer schema.
            auto data_block = getNonVirtualColumns(block, /*remove_low_cardinality=*/ true);
            Chunk chunk(data_block.getColumns(), data_block.rows());
            auto partition_result = getPartitionedChunks(chunk, chunk_partitioner);

            for (const auto & [partition_key, partition_chunk] : partition_result)
            {
                if (!update_data_statistics.contains(partition_key))
                    update_data_statistics.emplace(partition_key, DataFileStatistics(data_schema->getArray(Iceberg::f_fields)));

                auto it = update_data_writers.find(partition_key);
                if (it == update_data_writers.end())
                {
                    auto data_file_path = generator.generateDataFileName();
                    update_data_result[partition_key].path = data_file_path;
                    auto data_write_buffer = object_storage->writeObject(
                        StoredObject(path_resolver.resolve(data_file_path)),
                        WriteMode::Rewrite,
                        std::nullopt,
                        DBMS_DEFAULT_BUFFER_SIZE,
                        context->getWriteSettings());

                    ColumnMapperPtr data_column_mapper = createColumnMapper(data_schema);
                    FormatFilterInfoPtr data_format_filter_info = std::make_shared<FormatFilterInfo>(nullptr, context, data_column_mapper, nullptr, nullptr);
                    auto data_output_format = FormatFactory::instance().getOutputFormat(
                        write_format, *data_write_buffer, data_block, context, iceberg_format_settings, data_format_filter_info);

                    update_data_write_buffers[partition_key] = std::move(data_write_buffer);
                    it = update_data_writers.emplace(partition_key, std::move(data_output_format)).first;
                }

                update_data_result[partition_key].total_rows += data_block.rows();
                it->second->write(data_block);
                update_data_statistics.at(partition_key).update(chunk);
            }
        }

        for (const auto & [partition_key, _] : update_data_result)
        {
            update_data_writers[partition_key]->flush();
            update_data_writers[partition_key]->finalize();
            update_data_statistics.at(partition_key).addColumnSizesOnDisk(
                update_data_writers[partition_key]->getColumnSizesOnDisk(), update_sample_block);
            update_data_write_buffers[partition_key]->finalize();
            {
                auto update_bytes = update_data_write_buffers[partition_key]->count();
                if (update_bytes == 0)
                    update_bytes = object_storage->getObjectMetadata(
                        path_resolver.resolve(update_data_result[partition_key].path), /*with_tags=*/ false).size_bytes;
                update_data_result[partition_key].total_bytes = static_cast<Int32>(update_bytes);
            }
            update_data_writers[partition_key].reset();
            update_data_write_buffers[partition_key].reset();
        }
    }

    if (commands[0].type == MutationCommand::DELETE)
        return WriteDataFilesResult{DataFileWriteResultWithStats{delete_data_result, delete_data_statistics}, {}};
    else if (commands[0].type == MutationCommand::UPDATE)
        return WriteDataFilesResult{DataFileWriteResultWithStats{delete_data_result, delete_data_statistics}, DataFileWriteResultWithStats{update_data_result, update_data_statistics}};
    else
        return {};
}

static bool writeMetadataFiles(
    const DataFileWriteResultWithStats & delete_files,
    const DataFileWriteResultWithStats & data_files,
    ObjectStoragePtr object_storage,
    ExternalStorageCache & external_storages,
    ContextPtr context,
    FileNamesGenerator & filename_generator,
    const Iceberg::IcebergPathResolver & path_resolver,
    const DataLakeStorageSettings & data_lake_settings,
    String write_format,
    std::shared_ptr<DataLake::ICatalog> catalog,
    StorageID table_id,
    Poco::JSON::Object::Ptr metadata,
    Poco::JSON::Object::Ptr partititon_spec,
    Int32 partition_spec_id,
    std::optional<ChunkPartitioner> & chunk_partitioner,
    SharedHeader data_sample_block,
    const Iceberg::IcebergPathFromMetadata & previous_metadata_file_path,
    const PersistentTableComponents & persistent_table_components,
    DeletionVectorsPlan * deletion_vectors,
    const DeletedPositions * deleted_positions)
{
    auto delete_sample_block = std::make_shared<const Block>(getPositionDeleteFileSampleBlock());

    /// The deletion vectors of all data files go to one Puffin file, written before the snapshot because its blob sizes are in the summary.
    std::optional<WrittenDeletionVectorsFile> deletion_vectors_file;
    if (deletion_vectors)
    {
        const auto path = filename_generator.generateDeletionVectorFile();
        try
        {
            deletion_vectors_file = writeDeletionVectorsFile(
                deletion_vectors->positions_by_data_file, path, path_resolver, object_storage, context);
        }
        catch (...)
        {
            object_storage->removeObjectIfExists(StoredObject(path_resolver.resolve(path)));
            throw;
        }
    }

    auto metadata_info = filename_generator.generateMetadataPathWithInfo();
    Int64 parent_snapshot = -1;
    if (metadata->has(Iceberg::f_current_snapshot_id) && !metadata->isNull(Iceberg::f_current_snapshot_id))
        parent_snapshot = metadata->getValue<Int64>(Iceberg::f_current_snapshot_id);

    auto sum_files = [](const DataFileWriteResultWithStats & set) -> std::tuple<Int64, Int64, Int64>
    {
        Int64 rows = 0;
        Int64 bytes = 0;
        Int64 files = 0;
        for (const auto & [_, f] : set.files_by_partition)
        {
            rows += f.total_rows;
            bytes += f.total_bytes;
            ++files;
        }
        return {rows, bytes, files};
    };

    auto [delete_rows, delete_bytes, delete_files_count] = sum_files(delete_files);
    auto [data_rows, data_bytes, data_files_count] = sum_files(data_files);

    std::unordered_set<ChunkPartitioner::PartitionKey, ChunkPartitioner::PartitionKeyHasher> touched_partitions;
    for (const auto & [partition_key, _] : delete_files.files_by_partition)
        touched_partitions.insert(partition_key);
    for (const auto & [partition_key, _] : data_files.files_by_partition)
        touched_partitions.insert(partition_key);

    if (deletion_vectors_file)
    {
        /// As in iceberg-java, a deletion vector counts with the size of its blob, not of the Puffin file.
        delete_files_count = static_cast<Int64>(deletion_vectors_file->vectors.size());
        for (const auto & [data_file, vector] : deletion_vectors_file->vectors)
        {
            delete_rows += static_cast<Int64>(vector.cardinality);
            delete_bytes += vector.location.content_size_in_bytes;
            touched_partitions.insert(deleted_positions->partition_of_data_file.at(data_file));
        }
    }

    auto result = MetadataGenerator(metadata).generateNextMetadata(
        filename_generator,
        previous_metadata_file_path,
        parent_snapshot,
        /* added_files */ data_files_count,
        /* added_records */ data_rows,
        /* added_files_size */ delete_bytes + data_bytes,
        /* num_partitions */ static_cast<Int64>(touched_partitions.size()),
        /* added_delete_files */ delete_files_count,
        /* num_deleted_rows */ delete_rows);
    auto new_snapshot = result.snapshot;
    auto storage_manifest_list_name = path_resolver.resolve(result.manifest_list_path);

    /// The replaced deletion vectors leave the snapshot.
    if (deletion_vectors && deletion_vectors->replaced_vectors > 0)
    {
        auto summary = new_snapshot->getObject(Iceberg::f_summary);
        summary->set(Iceberg::f_removed_delete_files, std::to_string(deletion_vectors->replaced_vectors));
        summary->set(Iceberg::f_removed_position_delete_files, std::to_string(deletion_vectors->replaced_vectors));
        summary->set(Iceberg::f_removed_position_deletes, std::to_string(deletion_vectors->replaced_positions));
        summary->set(Iceberg::f_removed_files_size, std::to_string(deletion_vectors->replaced_bytes));
        auto subtract_from_total = [&](const char * field_name, Int64 removed)
        {
            if (summary->has(field_name))
                summary->set(field_name, std::to_string(std::stoll(summary->getValue<String>(field_name)) - removed));
        };
        subtract_from_total(Iceberg::f_total_delete_files, deletion_vectors->replaced_vectors);
        subtract_from_total(Iceberg::f_total_position_deletes, deletion_vectors->replaced_positions);
        subtract_from_total(Iceberg::f_total_files_size, deletion_vectors->replaced_bytes);
    }

    auto manifest_entries_in_storage = std::make_shared<Strings>();
    std::vector<Iceberg::IcebergPathFromMetadata> manifest_entries;
    std::vector<Int64> manifest_entry_sizes;
    std::vector<Iceberg::FileContentType> per_entry_content_types;
    std::vector<Int64> manifest_entry_row_counts;
    std::vector<Int64> manifest_entry_file_counts;
    std::vector<std::vector<std::pair<Field, DataTypePtr>>> entry_partition_summaries;
    PreviousManifestActions previous_manifest_actions;
    std::unordered_set<String> carry_forward_manifest_paths;

    auto hint_path = filename_generator.generateVersionHint();
    const bool use_version_hint = data_lake_settings[DataLakeStorageSetting::iceberg_use_version_hint];

    std::optional<String> deletion_vectors_storage_path;
    if (deletion_vectors_file)
        deletion_vectors_storage_path = path_resolver.resolve(deletion_vectors_file->path);

    auto cleanup = [object_storage, &delete_files, &data_files, &path_resolver, manifest_entries_in_storage,
                    storage_manifest_list_name, deletion_vectors_storage_path]()
    {
        try
        {
            if (deletion_vectors_storage_path)
                object_storage->removeObjectIfExists(StoredObject(*deletion_vectors_storage_path));
            for (const auto & [_, data_file] : delete_files.files_by_partition)
                object_storage->removeObjectIfExists(StoredObject(path_resolver.resolve(data_file.path)));
            for (const auto & [_, data_file] : data_files.files_by_partition)
                object_storage->removeObjectIfExists(StoredObject(path_resolver.resolve(data_file.path)));

            for (const auto & manifest_filename_in_storage : *manifest_entries_in_storage)
                object_storage->removeObjectIfExists(StoredObject(manifest_filename_in_storage));

            object_storage->removeObjectIfExists(StoredObject(storage_manifest_list_name));
        }
        catch (...)
        {
            LOG_DEBUG(getLogger("IcebergMutations"), "Iceberg cleanup failed");
        }
    };

    /// A manifest holds a single partition tuple, which becomes its manifest-list field summary.
    auto add_partition_summary = [&](const ChunkPartitioner::PartitionKey & partition_key)
    {
        if (!chunk_partitioner)
            return;
        const auto & partition_types = chunk_partitioner->getResultTypes();
        std::vector<std::pair<Field, DataTypePtr>> partition_summary;
        partition_summary.reserve(partition_key.size());
        for (size_t i = 0; i < partition_key.size(); ++i)
            partition_summary.emplace_back(partition_key[i], partition_types[i]);
        entry_partition_summaries.push_back(std::move(partition_summary));
    };

    /// One delete manifest per partition with the deletion vectors of its data files.
    auto write_deletion_vector_manifests = [&]()
    {
        std::unordered_map<ChunkPartitioner::PartitionKey, std::vector<String>, ChunkPartitioner::PartitionKeyHasher> data_files_by_partition;
        for (const auto & [data_file, _] : deletion_vectors_file->vectors)
            data_files_by_partition[deleted_positions->partition_of_data_file.at(data_file)].push_back(data_file);

        for (const auto & [partition_key, partition_data_files] : data_files_by_partition)
        {
            std::vector<Iceberg::IcebergPathFromMetadata> file_paths;
            std::vector<UInt64> row_counts;
            std::vector<UInt64> byte_counts;
            std::vector<DeletionVectorLocation> locations;
            Int64 rows = 0;
            for (const auto & data_file : partition_data_files)
            {
                const auto & vector = deletion_vectors_file->vectors.at(data_file);
                file_paths.push_back(deletion_vectors_file->path);
                row_counts.push_back(vector.cardinality);
                byte_counts.push_back(static_cast<UInt64>(deletion_vectors_file->size_in_bytes));
                locations.push_back(vector.location);
                rows += static_cast<Int64>(vector.cardinality);
            }

            auto manifest_entry_path = filename_generator.generateManifestEntryName();
            manifest_entries_in_storage->push_back(path_resolver.resolve(manifest_entry_path));
            manifest_entries.push_back(manifest_entry_path);
            per_entry_content_types.push_back(Iceberg::FileContentType::POSITION_DELETE);
            manifest_entry_row_counts.push_back(rows);
            manifest_entry_file_counts.push_back(static_cast<Int64>(partition_data_files.size()));
            add_partition_summary(partition_key);

            auto buffer = object_storage->writeObject(
                StoredObject(path_resolver.resolve(manifest_entry_path)),
                WriteMode::Rewrite,
                std::nullopt,
                DBMS_DEFAULT_BUFFER_SIZE,
                context->getWriteSettings());
            generateManifestFile(
                metadata,
                chunk_partitioner ? chunk_partitioner->getColumns() : std::vector<String>{},
                partition_key,
                chunk_partitioner ? chunk_partitioner->getResultTypes() : DataTypes{},
                file_paths,
                row_counts,
                byte_counts,
                /* data_file_statistics */ std::nullopt,
                delete_sample_block,
                new_snapshot,
                "puffin",
                partititon_spec,
                partition_spec_id,
                *buffer,
                Iceberg::FileContentType::POSITION_DELETE,
                /* user_defined_sequence_number */ std::nullopt,
                /* user_defined_snapshot_id */ std::nullopt,
                /* data_file_formats */ {},
                /* per_file_statistics */ {},
                /* data_file_sort_order_ids */ {},
                /* per_file_entry_lineage */ {},
                /* schema_to_serialize */ nullptr,
                /* per_file_fresh_statistics */ nullptr,
                /* per_file_stats */ {},
                locations);
            buffer->finalize();
            auto size = buffer->count();
            if (size == 0)
                size = object_storage->getObjectMetadata(path_resolver.resolve(manifest_entry_path), /*with_tags=*/false).size_bytes;
            manifest_entry_sizes.push_back(size);
        }
    };

    /// The delete manifests of the parent snapshot without the replaced deletion vectors.
    auto rewrite_manifests_with_replaced_vectors = [&]()
    {
        std::unordered_set<String> removed_manifest_paths;
        for (const auto & [source_manifest, data_files_with_replaced_vectors] : deletion_vectors->manifests_with_replaced_vectors)
        {
            const String source_path = source_manifest.manifest_file_path.serialize();
            auto rewritten_path = filename_generator.generateManifestEntryName();
            const auto rewritten_storage_path = path_resolver.resolve(rewritten_path);
            manifest_entries_in_storage->push_back(rewritten_storage_path);

            auto [source_storage, source_key] = resolveObjectStorageForPath(
                persistent_table_components.table_location, source_path, object_storage, external_storages, context, path_resolver);
            RelativePathWithMetadata source_object_info(source_key);
            auto source_buf = createReadBuffer(source_object_info, source_storage, context, getLogger("IcebergMutations"));
            auto rewritten_buf = object_storage->writeObject(
                StoredObject(rewritten_storage_path), WriteMode::Rewrite, std::nullopt, DBMS_DEFAULT_BUFFER_SIZE, context->getWriteSettings());
            const auto rewrite_result = rewriteManifestFileExcludingFiles(
                *source_buf,
                /* excluded_file_paths */ {},
                source_manifest.added_sequence_number,
                source_manifest.added_snapshot_id,
                *rewritten_buf,
                data_files_with_replaced_vectors);
            rewritten_buf->finalize();

            if (rewrite_result.removed_entries != static_cast<Int64>(data_files_with_replaced_vectors.size()))
                throw Exception(
                    ErrorCodes::LOGICAL_ERROR,
                    "Rewriting manifest {} removed {} deletion vectors, expected {}",
                    source_path,
                    rewrite_result.removed_entries,
                    data_files_with_replaced_vectors.size());

            if (rewrite_result.surviving_entries == 0)
            {
                object_storage->removeObjectIfExists(StoredObject(rewritten_storage_path));
                removed_manifest_paths.insert(source_path);
                continue;
            }

            auto rewritten_bytes = rewritten_buf->count();
            if (rewritten_bytes == 0)
                rewritten_bytes = object_storage->getObjectMetadata(rewritten_storage_path, /*with_tags=*/false).size_bytes;
            previous_manifest_actions.emplace(
                source_path,
                PreviousManifestAction{
                    .new_path = rewritten_path,
                    .new_length = static_cast<Int64>(rewritten_bytes),
                    .new_existing_files_count = rewrite_result.surviving_entries,
                    .new_existing_rows_count = rewrite_result.surviving_rows,
                    .new_min_sequence_number = rewrite_result.min_sequence_number,
                });
        }

        /// An empty filter copies every manifest, so it is set only when a manifest is left out.
        if (!removed_manifest_paths.empty())
            for (const auto & path : deletion_vectors->manifest_paths)
                if (!removed_manifest_paths.contains(path))
                    carry_forward_manifest_paths.insert(path);
    };

    auto write_manifest_entries = [&](const DataFileWriteResultWithStats & set, Iceberg::FileContentType content_type, SharedHeader sample_block)
    {
        for (const auto & [partition_key, data_file] : set.files_by_partition)
        {
            auto manifest_entry_path = filename_generator.generateManifestEntryName();
            manifest_entries_in_storage->push_back(path_resolver.resolve(manifest_entry_path));
            manifest_entries.push_back(manifest_entry_path);
            per_entry_content_types.push_back(content_type);
            manifest_entry_row_counts.push_back(data_file.total_rows);
            manifest_entry_file_counts.push_back(1);
            add_partition_summary(partition_key);

            auto buffer_manifest_entry = object_storage->writeObject(
                StoredObject(path_resolver.resolve(manifest_entry_path)),
                WriteMode::Rewrite,
                std::nullopt,
                DBMS_DEFAULT_BUFFER_SIZE,
                context->getWriteSettings());
            try
            {
                generateManifestFile(
                    metadata,
                    chunk_partitioner ? chunk_partitioner->getColumns() : std::vector<String>{},
                    partition_key,
                    chunk_partitioner ? chunk_partitioner->getResultTypes() : DataTypes{},
                    {data_file.path},
                    {static_cast<UInt64>(data_file.total_rows)},
                    {static_cast<UInt64>(data_file.total_bytes)},
                    set.statistics_by_partition.at(partition_key),
                    sample_block,
                    new_snapshot,
                    write_format,
                    partititon_spec,
                    partition_spec_id,
                    *buffer_manifest_entry,
                    content_type);
                buffer_manifest_entry->finalize();
                auto size = buffer_manifest_entry->count();
                if (size == 0)
                {
                    size = object_storage->getObjectMetadata(path_resolver.resolve(manifest_entry_path), /*with_tags=*/false).size_bytes;
                }
                manifest_entry_sizes.push_back(size);
            }
            catch (...)
            {
                cleanup();
                throw;
            }
        }
    };

    try
    {
        write_manifest_entries(delete_files, Iceberg::FileContentType::POSITION_DELETE, delete_sample_block);
        write_manifest_entries(data_files, Iceberg::FileContentType::DATA, data_sample_block);
        if (deletion_vectors_file)
        {
            write_deletion_vector_manifests();
            rewrite_manifests_with_replaced_vectors();
        }

        {
            auto buffer_manifest_list = object_storage->writeObject(
                StoredObject(storage_manifest_list_name),
                WriteMode::Rewrite,
                std::nullopt,
                DBMS_DEFAULT_BUFFER_SIZE,
                context->getWriteSettings());

            chassert(!per_entry_content_types.empty());
            generateManifestList(
                path_resolver,
                metadata,
                object_storage,
                external_storages,
                context,
                manifest_entries,
                new_snapshot,
                manifest_entry_sizes,
                *buffer_manifest_list,
                /* content_type */ Iceberg::FileContentType::POSITION_DELETE,
                /* use_previous_snapshots */ true,
                per_entry_content_types,
                /* entry_counts */ {},
                carry_forward_manifest_paths,
                /* entry_partition_spec_ids */ {},
                entry_partition_summaries,
                previous_manifest_actions,
                manifest_entry_row_counts,
                manifest_entry_file_counts);
            buffer_manifest_list->finalize();
        }

        std::string json_representation = stringifyJSON(metadata, 4);

        fiu_do_on(FailPoints::iceberg_writes_cleanup,
        {
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Failpoint for cleanup enabled");
        });

        const bool catalog_writes_metadata_file = catalog && catalog->isTransactional();
        if (!catalog_writes_metadata_file)
        {
            if (!writeMetadataFileAndVersionHint(
                    path_resolver,
                    metadata_info,
                    json_representation,
                    hint_path,
                    object_storage,
                    context,
                    use_version_hint))
            {
                cleanup();
                return false;
            }
        }

        if (catalog)
        {
            auto catalog_filename = path_resolver.resolveForCatalog(metadata_info.path);
            const auto & [namespace_name, table_name] = DataLake::parseTableName(table_id.getTableName());
            if (!catalog->updateMetadata(namespace_name, table_name, catalog_filename, new_snapshot, context->getForwardedAuthToken()))
            {
                cleanup();
                return false;
            }
        }
    }
    catch (...)
    {
        cleanup();
        throw;
    }
    return true;
}

void validateMutationWriteFormat(const String & write_format)
{
    /// Fast early-reject for tables whose configured `write_format` is not Parquet.
    /// The deeper per-data-file check runs inside the `mutate` retry loop below
    /// and also handles mixed-format tables where `write_format` is Parquet but
    /// existing data files are not. See issue #102508.
    if (Poco::toLower(write_format) != "parquet")
        throw Exception(
            ErrorCodes::NOT_IMPLEMENTED,
            "Iceberg DELETE and UPDATE are only supported for tables with Parquet data file format, but got {}",
            write_format);
}

namespace
{
/// Walks the data files referenced by `metadata`'s current snapshot and throws
/// `NOT_IMPLEMENTED` if any is not Parquet. Iceberg permits mixed-format tables;
/// the read side rejects position-deletes for non-Parquet data files in
/// `IcebergDataObjectInfo::addPositionDeleteObject`, so a mutation that touched
/// them would silently leave the table unreadable. Called inside the `mutate`
/// retry loop so validation is bound to the exact metadata version that will be
/// written, closing the TOCTOU gap where a concurrent writer commits non-Parquet
/// files after a pre-check. See issue #102508 and the PR #105893 review.
void validateSnapshotDataFileFormatsForMutation(
    Poco::JSON::Object::Ptr metadata,
    ObjectStoragePtr object_storage,
    const PersistentTableComponents & persistent_table_components,
    ContextPtr context,
    LoggerPtr log,
    Int32 current_schema_id,
    ExternalStorageCache & external_storages)
{
    if (!metadata->has(f_current_snapshot_id) || metadata->isNull(f_current_snapshot_id))
        return;
    Int64 current_snapshot_id = metadata->getValue<Int64>(f_current_snapshot_id);
    if (current_snapshot_id < 0)
        return;
    if (!metadata->has(f_snapshots))
        return;

    auto snapshots = metadata->getArray(f_snapshots);
    Poco::JSON::Object::Ptr current_snapshot;
    for (size_t i = 0; i < snapshots->size(); ++i)
    {
        auto snapshot_obj = snapshots->getObject(static_cast<UInt32>(i));
        if (snapshot_obj->has(f_metadata_snapshot_id)
            && snapshot_obj->getValue<Int64>(f_metadata_snapshot_id) == current_snapshot_id)
        {
            current_snapshot = snapshot_obj;
            break;
        }
    }
    if (!current_snapshot || !current_snapshot->has(f_manifest_list))
        return;

    auto manifest_list_path = IcebergPathFromMetadata::deserialize(current_snapshot->getValue<String>(f_manifest_list));
    auto manifest_list_entries = getManifestList(object_storage, persistent_table_components, context, manifest_list_path, log, external_storages);
    for (const auto & manifest_list_entry : manifest_list_entries)
    {
        auto files_handle = getManifestFileEntriesHandle(
            object_storage, persistent_table_components, context, log, manifest_list_entry, current_schema_id, external_storages);

        for (const auto & file_entry : files_handle.getFilesWithoutDeleted(FileContentType::DATA))
        {
            const String & file_format = file_entry->parsed_entry->file_format;
            if (Poco::toLower(file_format) != "parquet")
                throw Exception(
                    ErrorCodes::NOT_IMPLEMENTED,
                    "Iceberg DELETE and UPDATE require all data files in the current snapshot to be Parquet, "
                    "but data file `{}` has format `{}`",
                    file_entry->parsed_entry->file_path_key,
                    file_format);
        }
    }
}
}

void mutate(
    const MutationCommands & commands,
    ContextPtr context,
    StoragePtr storage_ptr,
    StorageMetadataPtr storage_metadata,
    StorageID storage_id,
    ObjectStoragePtr object_storage,
    ExternalStorageCache & external_storages,
    const DataLakeStorageSettings & data_lake_settings,
    const PersistentTableComponents & persistent_table_components,
    const String & write_format,
    const std::optional<FormatSettings> & format_settings,
    std::shared_ptr<DataLake::ICatalog> catalog)
{
    validateMutationWriteFormat(write_format);

    auto common_path = persistent_table_components.table_path;
    if (!common_path.starts_with('/'))
        common_path = "/" + common_path;

    int max_retries = MAX_TRANSACTION_RETRIES;
    while (--max_retries > 0)
    {
        auto log = getLogger("IcebergMutations");

        auto [last_version, metadata_path, compression_method] = getLatestMetadataFileAndVersionWithCatalog(
            object_storage,
            catalog,
            storage_id.getTableName(),
            persistent_table_components.table_path,
            data_lake_settings,
            persistent_table_components.metadata_cache,
            context,
            log.get(),
            persistent_table_components.table_uuid,
            persistent_table_components.metadata_compression_method);

        FileNamesGenerator filename_generator(persistent_table_components.path_resolver.getTableLocation(), false, CompressionMethod::None, write_format);
        filename_generator.setVersion(last_version + 1);
        filename_generator.setCompressionMethod(compression_method);

        auto metadata = deepCopy(getMetadataJSONObject(metadata_path, object_storage, persistent_table_components.metadata_cache, context, log, compression_method, persistent_table_components.table_uuid));
        auto previous_metadata_path = persistent_table_components.path_resolver.reverseResolve(metadata_path);

        /// Iceberg v3 writers must not add new position-delete files, so the deleted rows go to deletion vectors.
        const Int32 format_version = metadata->getValue<Int32>(f_format_version);
        if (format_version < 2)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Mutations are supported only for Iceberg format version 2 and later");
        if (format_version > 3)
            throw Exception(
                ErrorCodes::SUPPORT_IS_DISABLED, "Iceberg DELETE and UPDATE mutations are not supported for format version {}", format_version);
        const bool write_deletion_vectors = format_version == 3;
        auto partition_spec_id = metadata->getValue<Int64>(Iceberg::f_default_spec_id);
        auto partitions_specs = metadata->getArray(Iceberg::f_partition_specs);
        Poco::JSON::Object::Ptr partititon_spec;
        for (size_t i = 0; i < partitions_specs->size(); ++i)
        {
            auto current_partition_spec = partitions_specs->getObject(static_cast<UInt32>(i));
            if (current_partition_spec->getValue<Int64>(Iceberg::f_spec_id) == partition_spec_id)
            {
                partititon_spec = current_partition_spec;
                break;
            }
        }

        auto current_schema_id = metadata->getValue<Int64>(Iceberg::f_current_schema_id);
        Poco::JSON::Object::Ptr current_schema;
        auto schemas = metadata->getArray(Iceberg::f_schemas);
        for (size_t i = 0; i < schemas->size(); ++i)
        {
            if (schemas->getObject(static_cast<UInt32>(i))->getValue<Int32>(Iceberg::f_schema_id) == current_schema_id)
            {
                current_schema = schemas->getObject(static_cast<UInt32>(i));
            }
        }

        /// Register the metadata.json schemas before the manifest headers carry copies of them without the type annotations.
        addIcebergTableSchemasFromMetadata(metadata, *persistent_table_components.schema_processor, context);

        /// Validate against the freshly-fetched snapshot. Bound to this exact
        /// metadata version, so a concurrent writer that commits non-Parquet
        /// data files between iterations is caught by the next retry.
        validateSnapshotDataFileFormatsForMutation(
            metadata, object_storage, persistent_table_components, context, log, static_cast<Int32>(current_schema_id), external_storages);

        TableStateSnapshot current_iceberg_snapshot;
        current_iceberg_snapshot.metadata_file_path = metadata_path;
        current_iceberg_snapshot.metadata_version = last_version;
        current_iceberg_snapshot.schema_id = static_cast<Int32>(current_schema_id);
        if (metadata->has(Iceberg::f_current_snapshot_id) && !metadata->isNull(Iceberg::f_current_snapshot_id))
        {
            Int64 snapshot_id_val = metadata->getValue<Int64>(Iceberg::f_current_snapshot_id);
            if (snapshot_id_val >= 0)
                current_iceberg_snapshot.snapshot_id = snapshot_id_val;
        }
        auto fresh_storage_metadata = std::make_shared<StorageInMemoryMetadata>(*storage_metadata);
        fresh_storage_metadata->setDataLakeTableState(DataLakeTableStateSnapshot{current_iceberg_snapshot});

        const auto sample_block = std::make_shared<const Block>(fresh_storage_metadata->getSampleBlock());
        std::optional<ChunkPartitioner> chunk_partitioner;
        if (partititon_spec->has(Iceberg::f_fields) && partititon_spec->getArray(Iceberg::f_fields)->size() > 0)
            chunk_partitioner = ChunkPartitioner(partititon_spec->getArray(Iceberg::f_fields), current_schema->getArray(Iceberg::f_fields), context, sample_block);

        DeletedPositions deleted_positions;
        auto mutation_files = writeDataFiles(
            commands,
            context,
            fresh_storage_metadata,
            storage_ptr,
            object_storage,
            write_format,
            filename_generator,
            persistent_table_components.path_resolver,
            format_settings,
            chunk_partitioner,
            current_schema,
            write_deletion_vectors ? &deleted_positions : nullptr);

        std::optional<DeletionVectorsPlan> deletion_vectors;
        if (mutation_files && write_deletion_vectors)
            deletion_vectors = planDeletionVectors(
                std::move(deleted_positions.positions_by_data_file),
                metadata,
                object_storage,
                external_storages,
                persistent_table_components,
                format_settings,
                context);

        if (mutation_files)
        {
            if (!writeMetadataFiles(
                    mutation_files->delete_file,
                    mutation_files->data_file,
                    object_storage,
                    external_storages,
                    context,
                    filename_generator,
                    persistent_table_components.path_resolver,
                    data_lake_settings,
                    write_format,
                    catalog,
                    storage_id,
                    metadata,
                    partititon_spec,
                    static_cast<Int32>(partition_spec_id),
                    chunk_partitioner,
                    sample_block,
                    previous_metadata_path,
                    persistent_table_components,
                    deletion_vectors ? &*deletion_vectors : nullptr,
                    &deleted_positions))
                continue;
        }
        break;
    }

    if (max_retries == 0)
        throw Exception(ErrorCodes::LIMIT_EXCEEDED, "Too many unsuccessed retries to create iceberg snapshot");
}

void alter(
    const AlterCommands & params,
    ContextPtr context,
    StorageID storage_id,
    ObjectStoragePtr object_storage,
    const DataLakeStorageSettings & data_lake_settings,
    const PersistentTableComponents & persistent_table_components,
    const String & write_format,
    std::shared_ptr<DataLake::ICatalog> catalog)
{
    if (params.size() != 1)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Params with size 1 is not supported");

    size_t i = 0;
    bool succeeded = false;
    /// Set once we hand a commit to storage or to the catalog, i.e. once its outcome can be unknown.
    bool commit_attempted = false;
    while (i < MAX_TRANSACTION_RETRIES)
    {
        if (auto elem = context->getProcessListElement(); elem && elem->isKilled())
            throw Exception(ErrorCodes::QUERY_WAS_CANCELLED, "ALTER TABLE cancelled during retry loop");

        auto log = getLogger("IcebergMutations");
        auto [last_version, metadata_path, compression_method] = getLatestMetadataFileAndVersionWithCatalog(
            object_storage,
            catalog,
            storage_id.getTableName(),
            persistent_table_components.table_path,
            data_lake_settings,
            persistent_table_components.metadata_cache,
            context,
            log.get(),
            persistent_table_components.table_uuid,
            persistent_table_components.metadata_compression_method);

        FileNamesGenerator filename_generator(persistent_table_components.path_resolver.getTableLocation(), false, CompressionMethod::None, write_format);
        filename_generator.setVersion(last_version + 1);
        filename_generator.setCompressionMethod(compression_method);

        auto metadata = deepCopy(getMetadataJSONObject(metadata_path, object_storage, persistent_table_components.metadata_cache, context, log, compression_method, persistent_table_components.table_uuid));

        const auto previous_schema_id = metadata->getValue<Int32>(Iceberg::f_current_schema_id);
        Poco::JSON::Object::Ptr previous_properties = metadata->has(Iceberg::f_properties)
            ? new Poco::JSON::Object(*metadata->getObject(Iceberg::f_properties))
            : new Poco::JSON::Object;

        auto metadata_json_generator = MetadataGenerator(metadata);

        if (commit_attempted && alterAlreadyApplied(
                metadata_json_generator, params[0], persistent_table_components.schema_processor->useClickHouseTypeAnnotations()))
        {
            LOG_WARNING(
                log,
                "A previous ALTER TABLE commit attempt for {} was reported as failed but is present in the "
                "table metadata, treating the operation as succeeded",
                storage_id.getNameForLogs());
            succeeded = true;
            break;
        }

        switch (params[0].type)
        {
            case AlterCommand::Type::ADD_COLUMN:
                metadata_json_generator.generateAddColumnMetadata(
                    params[0].column_name,
                    params[0].data_type,
                    params[0].first,
                    params[0].after_column,
                    persistent_table_components.schema_processor->useClickHouseTypeAnnotations());
                break;
            case AlterCommand::Type::DROP_COLUMN:
                if (params[0].clear)
                    throw Exception(ErrorCodes::BAD_ARGUMENTS, "Clear column is not supported for iceberg. Please use UPDATE instead");
                metadata_json_generator.generateDropColumnMetadata(
                    params[0].column_name, persistent_table_components.schema_processor->useClickHouseTypeAnnotations());
                break;
            case AlterCommand::Type::MODIFY_COLUMN:
            {
                if (!metadata_json_generator.generateModifyColumnMetadata(
                        params[0].column_name,
                        params[0].data_type,
                        context,
                        params[0].first,
                        params[0].after_column,
                        persistent_table_components.schema_processor->useClickHouseTypeAnnotations()))
                {
                    succeeded = true;
                }
                break;
            }
            case AlterCommand::Type::RENAME_COLUMN:
                metadata_json_generator.generateRenameColumnMetadata(
                    params[0].column_name, params[0].rename_to, persistent_table_components.schema_processor->useClickHouseTypeAnnotations());
                break;
            default:
                throw Exception(ErrorCodes::LOGICAL_ERROR, "Unknown type of alter {}", params[0].type);
        }

        if (succeeded)
            break;

        metadata_json_generator.appendMetadataLog(
            persistent_table_components.path_resolver.reverseResolve(metadata_path),
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());

        const auto new_schema_id = metadata->getValue<Int32>(Iceberg::f_current_schema_id);
        Poco::JSON::Object::Ptr new_schema;
        auto schemas = metadata->getArray(Iceberg::f_schemas);
        for (auto schema_index = schemas->size(); schema_index > 0; --schema_index)
        {
            auto candidate = schemas->getObject(static_cast<unsigned>(schema_index - 1));
            if (candidate->getValue<Int32>(Iceberg::f_schema_id) == new_schema_id)
            {
                new_schema = candidate;
                break;
            }
        }

        /// Readers that resolve the columns of data files without field ids by name (Spark, `add_files` files)
        /// need the new column names in the name mapping, if the table has one. The catalog commit below
        /// carries the property too, as it builds the new metadata itself.
        if (new_schema)
            Iceberg::updateNameMappingProperty(metadata, new_schema->getArray(Iceberg::f_fields));

        std::string json_representation = stringifyJSON(metadata, 4);

        auto metadata_info = filename_generator.generateMetadataPathWithInfo();

        auto hint_path = filename_generator.generateVersionHint();

        const bool catalog_writes_metadata_file = catalog && catalog->isTransactional();
        if (!catalog_writes_metadata_file)
        {
            commit_attempted = true;
            if (!writeMetadataFileAndVersionHint(
                    persistent_table_components.path_resolver,
                    metadata_info,
                    json_representation,
                    hint_path,
                    object_storage,
                    context,
                    data_lake_settings[DataLakeStorageSetting::iceberg_use_version_hint]))
            {
                ++i;
                continue;
            }
        }

        if (catalog)
        {
            auto catalog_filename = persistent_table_components.path_resolver.resolveForCatalog(metadata_info.path);
            const auto & [namespace_name, table_name] = DataLake::parseTableName(storage_id.getTableName());
            const auto new_last_column_id = std::max(
                metadata->getValue<Int32>(Iceberg::f_last_column_id),
                getHighestFieldId(new_schema));
            commit_attempted = true;
            if (!catalog->updateSchema(
                    namespace_name, table_name, catalog_filename, new_schema, previous_schema_id, new_last_column_id, metadata,
                    previous_properties, context->getForwardedAuthToken()))
            {
                ++i;
                continue;
            }
        }

        succeeded = true;
        break;
    }

    if (!succeeded)
        throw Exception(ErrorCodes::LIMIT_EXCEEDED,
            "ALTER TABLE commit did not succeed after {} retries (concurrent modification or catalog rejection)",
            MAX_TRANSACTION_RETRIES);

    /// Invalidate the metadata files cache so that subsequent operations on this table see the
    /// schema we just wrote. See `PersistentTableComponents::invalidateMetadataCache` for the
    /// rationale.
    persistent_table_components.invalidateMetadataCache();
}

#endif

}
