#include "config.h"

#if USE_AVRO

#include <compare>
#include <limits>
#include <mutex>

#include <Storages/ObjectStorage/DataLakes/Iceberg/ManifestFile.h>

#include <Formats/FormatSettings.h>
#include <IO/ReadBufferFromMemory.h>
#include <Storages/ObjectStorage/DataLakes/Common/AvroForIcebergDeserializer.h>

#include <Common/logger_useful.h>
#include <fmt/format.h>
#include <fmt/ranges.h>


namespace DB::ErrorCodes
{
    extern const int LOGICAL_ERROR;
    extern const int ICEBERG_SPECIFICATION_VIOLATION;
    extern const int NOT_IMPLEMENTED;
}

namespace DB::Iceberg
{

void ParsedManifestFileEntry::checkNotEncrypted() const
{
    if (encrypted)
        throw Exception(
            ErrorCodes::NOT_IMPLEMENTED,
            "Cannot read the Iceberg file {}: it is encrypted (it has `key_metadata`), and reading encrypted data and delete "
            "files is not supported. Only the manifest lists and the manifests of encrypted tables can be read",
            file_path_key.serialize());
}

struct ManifestFileCacheableInfo::State
{
    State(String bytes_, const IcebergPathFromMetadata & path_, const FormatSettings & format_settings_)
        : path(path_)
        , bytes(std::move(bytes_))
        , format_settings(format_settings_)
    {
    }

    const IcebergPathFromMetadata path;
    /// Released once parsed.
    String bytes;
    std::optional<FormatSettings> format_settings;

    std::once_flag parsed;
    std::shared_ptr<AvroForIcebergDeserializer> deserializer;
};

ManifestFileCacheableInfo ManifestFileCacheableInfo::fromBytes(
    String bytes, const IcebergPathFromMetadata & path, const FormatSettings & format_settings)
{
    const size_t size = bytes.size();
    return ManifestFileCacheableInfo{std::make_shared<State>(std::move(bytes), path, format_settings), size};
}

std::shared_ptr<AvroForIcebergDeserializer> ManifestFileCacheableInfo::getDeserializer() const
{
    chassert(state);
    std::call_once(
        state->parsed,
        [&parsed_state = *state]
        {
            parsed_state.deserializer = std::make_shared<AvroForIcebergDeserializer>(
                std::make_unique<ReadBufferFromOutsideMemoryFile>(parsed_state.path.serialize(), parsed_state.bytes),
                parsed_state.path,
                *parsed_state.format_settings);
            String().swap(parsed_state.bytes);
            parsed_state.format_settings.reset();
        });
    return state->deserializer;
}

String FileContentTypeToString(FileContentType type)
{
    switch (type)
    {
        case FileContentType::DATA:
            return "data";
        case FileContentType::POSITION_DELETE:
            return "position_deletes";
        case FileContentType::EQUALITY_DELETE:
            return "equality_deletes";
    }
    throw DB::Exception(DB::ErrorCodes::LOGICAL_ERROR, "Unsupported content type: {}", static_cast<int>(type));
}

std::optional<Int64> getRecordCountInAllFilesExcludingDeleted(
    const std::vector<ProcessedManifestFileEntryPtr> & files)
{
    Int64 result = 0;
    for (const auto & file : files)
    {
        const Int64 record_count = file->parsed_entry->record_count;
        if (record_count < 0)
            return std::nullopt;

        const UInt64 record_count_u = static_cast<UInt64>(record_count);
        const UInt64 result_u = static_cast<UInt64>(result);
        if (result_u > static_cast<UInt64>(std::numeric_limits<Int64>::max()) - record_count_u)
            return std::nullopt;

        result += record_count;
    }
    return result;
}

std::optional<Int64> getBytesSizeInAllDataFilesExcludingDeleted(
    const std::vector<ProcessedManifestFileEntryPtr> & files)
{
    Int64 result = 0;
    for (const auto & file : files)
    {
        std::optional<Int64> file_bytes;
        for (const auto & [column, column_info] : file->parsed_entry->columns_infos)
        {
            if (column_info.bytes_size.has_value())
            {
                file_bytes = *column_info.bytes_size;
                break;
            }
        }

        if (!file_bytes.has_value() || *file_bytes < 0)
            return std::nullopt;

        const UInt64 file_bytes_u = static_cast<UInt64>(*file_bytes);
        const UInt64 result_u = static_cast<UInt64>(result);
        if (result_u > static_cast<UInt64>(std::numeric_limits<Int64>::max()) - file_bytes_u)
            return std::nullopt;

        result += *file_bytes;
    }
    return result;
}

void requireDirectReferencedDataFileForPuffinDeletionVector(
    bool set_from_referenced_data_file_field,
    const std::optional<IcebergPathFromMetadata> & referenced_path,
    const IcebergPathFromMetadata & manifest_file_path)
{
    if (!set_from_referenced_data_file_field || !referenced_path.has_value() || referenced_path->empty())
    {
        throw DB::Exception(
            DB::ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION,
            "Deletion vector entry in manifest file '{}' is missing referenced_data_file",
            manifest_file_path);
    }
}

static std::strong_ordering operator<=>(const PartitionSpecsEntry & lhs, const PartitionSpecsEntry & rhs)
{
    if (auto cmp = lhs.source_ids <=> rhs.source_ids; cmp != std::strong_ordering::equal)
        return cmp;
    return std::tie(lhs.transform_name, lhs.partition_name)
        <=> std::tie(rhs.transform_name, rhs.partition_name);
}

template <typename A>
bool less(const std::vector<A> & lhs, const std::vector<A> & rhs)
{
    if (lhs.size() != rhs.size())
        return lhs.size() < rhs.size();
    return std::lexicographical_compare(lhs.begin(), lhs.end(), rhs.begin(), rhs.end(), [](const A & a, const A & b) { return a < b; });
}

bool operator<(const PartitionSpecification & lhs, const PartitionSpecification & rhs)
{
    return less(lhs, rhs);
}

bool operator<(const DB::Row & lhs, const DB::Row & rhs)
{
    return less(lhs, rhs);
}

std::weak_ordering operator<=>(const ProcessedManifestFileEntryPtr & lhs, const ProcessedManifestFileEntryPtr & rhs)
{
    return std::tie(*lhs->common_partition_specification, lhs->parsed_entry->partition_key_value, lhs->sequence_number)
        <=> std::tie(*rhs->common_partition_specification, rhs->parsed_entry->partition_key_value, rhs->sequence_number);
}

PositionDeletesByDataFile groupPositionDeletesByDataFile(const std::vector<ProcessedManifestFileEntryPtr> & position_deletes)
{
    PositionDeletesByDataFile result;
    for (const auto & position_delete : position_deletes)
    {
        const auto & lower = position_delete->parsed_entry->lower_reference_data_file_path;
        if (lower.has_value() && lower == position_delete->parsed_entry->upper_reference_data_file_path)
            result.single_data_file[*lower].push_back(position_delete);
        else
            result.other.push_back(position_delete);
    }
    return result;
}

static String dumpPartitionSpecification(const PartitionSpecification & partition_specification)
{
    if (partition_specification.empty())
        return "[empty]";
    else
    {
        String answer{"["};
        for (size_t i = 0; i < partition_specification.size(); ++i)
        {
            const auto & entry = partition_specification[i];
            answer += fmt::format(
                "(source ids: [{}], transform name: {}, partition name: {})",
                fmt::join(entry.source_ids, ", "), entry.transform_name, entry.partition_name);
            if (i != partition_specification.size() - 1)
                answer += ", ";
        }
        answer += ']';
        return answer;
    }
}

static String dumpPartitionKeyValue(const DB::Row & partition_key_value)
{
    if (partition_key_value.empty())
        return "[empty]";
    else
    {
        String answer{"["};
        for (size_t i = 0; i < partition_key_value.size(); ++i)
        {
            const auto & entry = partition_key_value[i];
            answer += entry.dump();
            if (i != partition_key_value.size() - 1)
                answer += ", ";
        }
        answer += ']';
        return answer;
    }
}


String ProcessedManifestFileEntry::dumpDeletesMatchingInfo() const
{
    return fmt::format(
        "Partition specification: {}, partition key value: {}, added sequence number: {}",
        dumpPartitionSpecification(*common_partition_specification),
        dumpPartitionKeyValue(parsed_entry->partition_key_value),
        sequence_number);
}
}


#endif
