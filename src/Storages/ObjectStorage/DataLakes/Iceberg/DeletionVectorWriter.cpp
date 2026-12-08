#include <Storages/ObjectStorage/DataLakes/Iceberg/DeletionVectorWriter.h>

#if USE_AVRO

#include <AggregateFunctions/AggregateFunctionGroupBitmapData.h>
#include <Core/Block.h>
#include <Disks/DiskObjectStorage/ObjectStorages/IObjectStorage.h>
#include <Disks/DiskObjectStorage/ObjectStorages/StoredObject.h>
#include <Formats/FormatParserSharedResources.h>
#include <IO/WriteBufferFromString.h>
#include <IO/WriteHelpers.h>
#include <Interpreters/Context.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Constant.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/ExternalPathResolver.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergDataObjectInfo.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergDeletionVector.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergIterator.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/PersistentTableComponents.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/PositionDeleteTransform.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/StatelessMetadataFileGetter.h>
#include <Storages/ObjectStorage/DataLakes/PuffinDeletionVectorReader.h>
#include <Common/Exception.h>
#include <Common/config_version.h>
#include <Common/logger_useful.h>

#include <Poco/JSON/Array.h>

#include <sstream>
#include <zlib.h>

namespace DB::ErrorCodes
{
extern const int BAD_ARGUMENTS;
extern const int ICEBERG_SPECIFICATION_VIOLATION;
extern const int LOGICAL_ERROR;
extern const int NOT_IMPLEMENTED;
}

namespace DB::Iceberg
{

namespace
{

std::optional<IcebergPathFromMetadata> getCurrentManifestListPath(const Poco::JSON::Object::Ptr & metadata)
{
    if (!metadata->has(f_current_snapshot_id) || metadata->isNull(f_current_snapshot_id))
        return std::nullopt;
    const Int64 current_snapshot_id = metadata->getValue<Int64>(f_current_snapshot_id);
    if (current_snapshot_id < 0 || !metadata->has(f_snapshots))
        return std::nullopt;

    auto snapshots = metadata->getArray(f_snapshots);
    for (size_t i = 0; i < snapshots->size(); ++i)
    {
        auto snapshot = snapshots->getObject(static_cast<UInt32>(i));
        if (snapshot->has(f_metadata_snapshot_id) && snapshot->getValue<Int64>(f_metadata_snapshot_id) == current_snapshot_id
            && snapshot->has(f_manifest_list))
            return IcebergPathFromMetadata::deserialize(snapshot->getValue<String>(f_manifest_list));
    }
    return std::nullopt;
}

void addPositions(roaring::Roaring64Map & positions, const DataLakeObjectMetadata::ExcludedRows & deleted)
{
    PaddedPODArray<size_t> deleted_positions;
    deleted.rb_to_array(deleted_positions);
    for (const auto position : deleted_positions)
        positions.add(static_cast<UInt64>(position));
}

/// The `deletion-vector-v1` blob: the length and the magic, the portable 64-bit Roaring bitmap and the CRC-32 of the magic
/// and the bitmap. The inverse of `extractDeletionVectorPayload` and `deserializeRoaringPositionBitmap`.
String serializeDeletionVectorBlob(roaring::Roaring64Map & positions)
{
    positions.runOptimize();
    const size_t vector_size = positions.getSizeInBytes(/* portable */ true);
    const size_t combined_length = sizeof(DELETION_VECTOR_MAGIC) + vector_size;
    if (combined_length > static_cast<size_t>(std::numeric_limits<Int32>::max()))
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Deletion vector of {} bytes does not fit into a Puffin blob", vector_size);

    String vector_bytes(vector_size, '\0');
    positions.write(vector_bytes.data(), /* portable */ true);

    WriteBufferFromOwnString buf;
    writeBinaryBigEndian(static_cast<UInt32>(combined_length), buf);
    buf.write(reinterpret_cast<const char *>(DELETION_VECTOR_MAGIC), sizeof(DELETION_VECTOR_MAGIC));
    buf.write(vector_bytes.data(), vector_bytes.size());

    const std::string_view written = buf.stringView();
    const auto crc = static_cast<UInt32>(crc32_z(
        0L, reinterpret_cast<const unsigned char *>(written.data() + sizeof(UInt32)), written.size() - sizeof(UInt32)));
    writeBinaryBigEndian(crc, buf);
    return buf.str();
}

}

DeletionVectorsPlan planDeletionVectors(
    std::map<String, roaring::Roaring64Map> positions_by_data_file,
    Poco::JSON::Object::Ptr metadata,
    ObjectStoragePtr object_storage,
    ExternalStorageCache & external_storages,
    const PersistentTableComponents & persistent_table_components,
    const std::optional<FormatSettings> & format_settings,
    ContextPtr context)
{
    auto log = getLogger("IcebergDeletionVectors");

    const auto manifest_list_path = getCurrentManifestListPath(metadata);
    if (!manifest_list_path)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Iceberg mutation deletes rows of a table without a current snapshot");

    const auto default_spec_id = metadata->getValue<Int32>(f_default_spec_id);
    const auto current_schema_id = metadata->getValue<Int32>(f_current_schema_id);
    const auto manifest_list
        = getManifestList(object_storage, persistent_table_components, context, *manifest_list_path, log, external_storages);

    std::map<String, ProcessedManifestFileEntryPtr> data_files;
    std::vector<ProcessedManifestFileEntryPtr> deletion_vectors;
    std::vector<ProcessedManifestFileEntryPtr> position_deletes;
    std::unordered_map<const ProcessedManifestFileEntry *, size_t> manifest_of_deletion_vector;
    for (size_t manifest_index = 0; manifest_index < manifest_list.size(); ++manifest_index)
    {
        const auto & manifest = manifest_list[manifest_index];
        auto files_handle = getManifestFileEntriesHandle(
            object_storage, persistent_table_components, context, log, manifest, current_schema_id, external_storages);

        for (const auto & data_file : files_handle.getFilesWithoutDeleted(FileContentType::DATA))
        {
            const String & path = data_file->parsed_entry->file_path_key.serialize();
            if (!positions_by_data_file.contains(path))
                continue;
            /// The deletion vector goes to a manifest of the default partition spec, with the partition of the deleted rows.
            if (manifest.partition_spec_id != default_spec_id)
                throw Exception(
                    ErrorCodes::NOT_IMPLEMENTED,
                    "Iceberg DELETE and UPDATE of format version 3 are not supported for data file {} of partition spec {}, "
                    "which is not the default partition spec {}",
                    path,
                    manifest.partition_spec_id,
                    default_spec_id);
            data_files.emplace(path, data_file);
        }

        for (const auto & position_delete : files_handle.getFilesWithoutDeleted(FileContentType::POSITION_DELETE))
        {
            if (position_delete->parsed_entry->isDeletionVector())
            {
                manifest_of_deletion_vector.emplace(position_delete.get(), manifest_index);
                deletion_vectors.push_back(position_delete);
            }
            else
                position_deletes.push_back(position_delete);
        }
    }
    /// `defineDeletesSpan` requires the order of `IcebergIterator`.
    std::sort(deletion_vectors.begin(), deletion_vectors.end());
    std::sort(position_deletes.begin(), position_deletes.end());

    DeletionVectorsPlan plan;
    std::map<size_t, std::unordered_set<String>> replaced_vectors_by_manifest;
    std::shared_ptr<ExternalStorageCache> external_storages_ptr(std::shared_ptr<ExternalStorageCache>{}, &external_storages);
    for (auto & [path, positions] : positions_by_data_file)
    {
        const auto data_file_it = data_files.find(path);
        if (data_file_it == data_files.end())
            throw Exception(ErrorCodes::LOGICAL_ERROR, "Iceberg mutation deletes rows of data file {}, which is not in the current snapshot", path);
        const auto & data_file = data_file_it->second;
        const auto & data_file_path = data_file->parsed_entry->file_path_key;

        /// As in `IcebergIterator::next`: a deletion vector of the data file replaces its position delete files.
        bool has_deletion_vector = false;
        for (const auto & deletion_vector : defineDeletesSpan(data_file, deletion_vectors, /* is_equality_delete */ false, log))
        {
            const auto & parsed_entry = deletion_vector->parsed_entry;
            const auto & referenced_data_file = parsed_entry->lower_reference_data_file_path;
            if (!referenced_data_file.has_value() || *referenced_data_file != data_file_path)
                continue;
            if (has_deletion_vector)
                throw Exception(ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION, "Multiple deletion vectors match data file '{}'", data_file_path);
            has_deletion_vector = true;

            auto [deletion_vector_storage, deletion_vector_key] = resolveObjectStorageForPath(
                persistent_table_components.table_location, parsed_entry->file_path_key.serialize(), object_storage, external_storages,
                context, persistent_table_components.path_resolver);
            auto deleted = loadDeletionVector(
                deletion_vector_storage,
                deletion_vector_key,
                parsed_entry->content_offset.value(),
                parsed_entry->content_size_in_bytes.value(),
                data_file_path,
                referenced_data_file,
                parsed_entry->record_count,
                data_file->parsed_entry->record_count,
                context,
                log);
            if (deleted)
                addPositions(positions, *deleted);

            replaced_vectors_by_manifest[manifest_of_deletion_vector.at(deletion_vector.get())].insert(referenced_data_file->serialize());
            ++plan.replaced_vectors;
            plan.replaced_positions += parsed_entry->record_count;
            plan.replaced_bytes += parsed_entry->content_size_in_bytes.value();
        }
        if (has_deletion_vector)
            continue;

        auto [data_file_storage, data_file_key] = resolveObjectStorageForPath(
            persistent_table_components.table_location, data_file_path.serialize(), object_storage, external_storages, context,
            persistent_table_components.path_resolver);
        auto object_info = std::make_shared<IcebergDataObjectInfo>(
            data_file, data_file_path.serialize(), current_schema_id, std::vector<std::pair<String, Field>>{}, data_file_storage, data_file_key);
        for (const auto & position_delete : defineDeletesSpan(data_file, position_deletes, /* is_equality_delete */ false, log))
        {
            const auto & lower = position_delete->parsed_entry->lower_reference_data_file_path;
            const auto & upper = position_delete->parsed_entry->upper_reference_data_file_path;
            if ((!lower.has_value() || *lower <= data_file_path) && (!upper.has_value() || *upper >= data_file_path))
                object_info->addPositionDeleteObject(position_delete, position_delete->parsed_entry->file_path_key.serialize());
        }
        if (object_info->info.position_deletes_objects.empty())
            continue;

        /// The position delete files stay: readers ignore them for a data file with a deletion vector.
        IcebergBitmapPositionDeleteTransform previous_deletes(
            std::make_shared<const Block>(),
            object_info,
            object_storage,
            format_settings,
            std::make_shared<FormatParserSharedResources>(context->getSettingsRef(), /* num_streams_ */ 1),
            context,
            persistent_table_components.path_resolver,
            external_storages_ptr);
        addPositions(positions, previous_deletes.getDeletedPositions());
    }

    for (auto & [manifest_index, data_files_with_replaced_vectors] : replaced_vectors_by_manifest)
        plan.manifests_with_replaced_vectors.emplace_back(manifest_list[manifest_index], std::move(data_files_with_replaced_vectors));
    for (const auto & manifest : manifest_list)
        plan.manifest_paths.insert(manifest.manifest_file_path.serialize());
    plan.positions_by_data_file = std::move(positions_by_data_file);
    return plan;
}

WrittenDeletionVectorsFile writeDeletionVectorsFile(
    std::map<String, roaring::Roaring64Map> & positions_by_data_file,
    const IcebergPathFromMetadata & path,
    const IcebergPathResolver & path_resolver,
    ObjectStoragePtr object_storage,
    ContextPtr context)
{
    WrittenDeletionVectorsFile result;
    result.path = path;

    const auto storage_path = path_resolver.resolve(path);
    auto buf = object_storage->writeObject(
        StoredObject(storage_path), WriteMode::Rewrite, std::nullopt, DBMS_DEFAULT_BUFFER_SIZE, context->getWriteSettings());

    /// The Puffin file: the magic, the blobs, and the footer with the magic, the JSON payload, its size, the flags and the magic.
    buf->write(reinterpret_cast<const char *>(PUFFIN_FILE_MAGIC), sizeof(PUFFIN_FILE_MAGIC));
    Int64 offset = sizeof(PUFFIN_FILE_MAGIC);

    Poco::JSON::Array::Ptr blobs = new Poco::JSON::Array;
    for (auto & [data_file, positions] : positions_by_data_file)
    {
        const String bytes = serializeDeletionVectorBlob(positions);
        const UInt64 cardinality = positions.cardinality();
        buf->write(bytes.data(), bytes.size());

        Poco::JSON::Array::Ptr fields = new Poco::JSON::Array;
        fields->add(ICEBERG_ROW_POSITION_FIELD_ID);
        Poco::JSON::Object::Ptr properties = new Poco::JSON::Object(Poco::JSON_PRESERVE_KEY_ORDER);
        properties->set("referenced-data-file", data_file);
        properties->set("cardinality", toString(cardinality));
        Poco::JSON::Object::Ptr blob = new Poco::JSON::Object(Poco::JSON_PRESERVE_KEY_ORDER);
        blob->set("type", "deletion-vector-v1");
        blob->set("fields", fields);
        /// The spec requires -1 for deletion vectors: they inherit the snapshot and the sequence number from the manifest.
        blob->set("snapshot-id", Int64{-1});
        blob->set("sequence-number", Int64{-1});
        blob->set("offset", offset);
        blob->set("length", static_cast<Int64>(bytes.size()));
        blob->set("properties", properties);
        blobs->add(blob);

        result.vectors.emplace(
            data_file,
            WrittenDeletionVector{
                .location = DeletionVectorLocation{
                    .referenced_data_file = IcebergPathFromMetadata::deserialize(data_file),
                    .content_offset = offset,
                    .content_size_in_bytes = static_cast<Int64>(bytes.size())},
                .cardinality = cardinality});
        offset += static_cast<Int64>(bytes.size());
    }

    Poco::JSON::Object::Ptr file_properties = new Poco::JSON::Object(Poco::JSON_PRESERVE_KEY_ORDER);
    file_properties->set("created-by", fmt::format("ClickHouse {}", VERSION_STRING));
    Poco::JSON::Object footer(Poco::JSON_PRESERVE_KEY_ORDER);
    footer.set("blobs", blobs);
    footer.set("properties", file_properties);
    std::ostringstream payload_stream; // STYLE_CHECK_ALLOW_STD_STRING_STREAM
    footer.stringify(payload_stream);
    const String payload = payload_stream.str();

    buf->write(reinterpret_cast<const char *>(PUFFIN_FILE_MAGIC), sizeof(PUFFIN_FILE_MAGIC));
    buf->write(payload.data(), payload.size());
    writeBinaryLittleEndian(static_cast<Int32>(payload.size()), *buf);
    writeBinaryLittleEndian(UInt32{0}, *buf);
    buf->write(reinterpret_cast<const char *>(PUFFIN_FILE_MAGIC), sizeof(PUFFIN_FILE_MAGIC));
    buf->finalize();

    result.size_in_bytes = static_cast<Int64>(buf->count());
    if (result.size_in_bytes == 0)
        result.size_in_bytes = static_cast<Int64>(object_storage->getObjectMetadata(storage_path, /* with_tags */ false).size_bytes);
    return result;
}

}

#endif
