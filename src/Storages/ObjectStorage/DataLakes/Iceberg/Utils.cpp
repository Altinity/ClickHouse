
#include <charconv>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <config.h>
#include <fmt/ranges.h>
#include <Core/ColumnsWithTypeAndName.h>
#include <Core/Settings.h>
#include <Core/TypeId.h>
#include <DataTypes/DataTypeArray.h>
#include <DataTypes/DataTypeCustom.h>
#include <DataTypes/DataTypeDateTime64.h>
#include <DataTypes/DataTypeMap.h>
#include <DataTypes/DataTypeNullable.h>
#include <DataTypes/DataTypesDecimal.h>
#include <Common/assert_cast.h>
#include <DataTypes/DataTypeTuple.h>
#include <Formats/ClickHouseTypeAnnotationUtils.h>
#include <IO/CompressionMethod.h>
#include <Interpreters/Context_fwd.h>
#include <Parsers/ASTExpressionList.h>
#include <Parsers/ASTFunction.h>
#include <Parsers/ASTIdentifier.h>
#include <Parsers/ASTLiteral.h>
#include <Parsers/ASTOrderByElement.h>
#include <Parsers/ExpressionListParsers.h>
#include <Parsers/ParserCreateQuery.h>
#include <Parsers/parseQuery.h>
#include <fmt/ranges.h>
#include <Storages/ColumnsDescription.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergTableStateSnapshot.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergWrites.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/StatelessMetadataFileGetter.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/PersistentTableComponents.h>
#include <base/getThreadId.h>
#include <base/types.h>
#include <boost/algorithm/string/trim.hpp>
#include <Poco/Dynamic/Var.h>
#include <Poco/JSON/Array.h>
#include <Poco/JSON/Object.h>
#include <Poco/JSON/Stringifier.h>
#include <Poco/UUID.h>
#include <Poco/UUIDGenerator.h>
#include <Common/DateLUT.h>
#include <Common/quoteString.h>
#include <Common/StringUtils.h>
#include <Core/ColumnWithTypeAndName.h>
#include <DataTypes/DataTypesNumber.h>
#include <Disks/IStoragePolicy.h>
#include <Functions/FunctionFactory.h>
#include <Interpreters/convertFieldToType.h>
#include <Interpreters/sortBlock.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Utils.h>
#include <Poco/String.h>

#include <Storages/ObjectStorage/DataLakes/Iceberg/Constant.h>

namespace DB::ErrorCodes
{
extern const int BAD_ARGUMENTS;
}

namespace DB::Iceberg
{

/// Returns type and required
std::pair<Poco::Dynamic::Var, bool> getIcebergType(DataTypePtr type, Int32 & iter, UInt64 format_version)
{
    switch (type->getTypeId())
    {
        case TypeIndex::UInt8:
        {
            if (isBool(type))
                return {"boolean", true};
            return {"int", true};
        }
        case TypeIndex::Int8:
        case TypeIndex::UInt16:
        case TypeIndex::Int16:
        case TypeIndex::Int32:
            return {"int", true};
        case TypeIndex::UInt32:
        case TypeIndex::Int64:
            return {"long", true};
        case TypeIndex::UInt64:
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "Type {} cannot be stored in Iceberg: the widest Iceberg integer type is the signed 64-bit `long`, "
                "which cannot represent every UInt64 value. Use Int64 or Decimal(20, 0) instead",
                type->getName());
        case TypeIndex::Float32:
            return {"float", true};
        case TypeIndex::Float64:
            return {"double", true};
        case TypeIndex::Date:
        case TypeIndex::Date32:
            return {"date", true};
        case TypeIndex::DateTime:
            return {"timestamp", true};
        case TypeIndex::DateTime64:
        {
            /// Iceberg `timestamp` is microseconds; `timestamp_ns` is nanoseconds and is
            /// allowed only in format version 3. Writing it into v1/v2 metadata is invalid.
            const auto scale = getDecimalScale(*type);
            if (scale == 9)
            {
                if (format_version < 3)
                    throw Exception(
                        ErrorCodes::BAD_ARGUMENTS,
                        "Iceberg type {} requires format version 3 or higher, got version {}",
                        type->getName(),
                        format_version);

                auto date_time64 = std::static_pointer_cast<const DataTypeDateTime64>(type);
                if (date_time64->hasExplicitTimeZone())
                    return {Iceberg::f_timestamptz_ns, true};
                return {Iceberg::f_timestamp_ns, true};
            }
            if (scale <= 6)
                return {Iceberg::f_timestamp, true};
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Unsupported type for iceberg {}", type->getName());
        }
        case TypeIndex::Time:
            return {"time", true};
        case TypeIndex::Time64:
            if (getDecimalScale(*type) <= 6)
                return {"time", true};
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Unsupported type for iceberg {}", type->getName());
        case TypeIndex::String:
            return {"string", true};
        case TypeIndex::AggregateFunction:
            return {Iceberg::f_binary, true};
        case TypeIndex::UUID:
            return {"uuid", true};
        case TypeIndex::Nothing:
            return {"unknown", false};
        case TypeIndex::Decimal32:
        case TypeIndex::Decimal64:
        case TypeIndex::Decimal128:
        case TypeIndex::Decimal256:
        {
            auto precision = getDecimalPrecision(*type);
            if (precision > 38)
                throw Exception(ErrorCodes::BAD_ARGUMENTS,
                    "Iceberg decimal type supports precision up to 38, got {}", precision);
            return {"decimal(" + std::to_string(precision) + ", " + std::to_string(getDecimalScale(*type)) + ")", true};
        }
        case TypeIndex::Tuple:
        {
            auto type_tuple = std::static_pointer_cast<const DataTypeTuple>(type);
            Poco::JSON::Object::Ptr result = new Poco::JSON::Object;
            result->set(Iceberg::f_type, "struct");
            Poco::JSON::Array::Ptr fields = new Poco::JSON::Array;
            size_t iter_names = 1;
            size_t iter_fields = iter;
            iter += type_tuple->getElements().size();
            for (const auto & element : type_tuple->getElements())
            {
                Poco::JSON::Object::Ptr field = new Poco::JSON::Object;
                field->set(Iceberg::f_id, ++iter_fields);
                field->set(Iceberg::f_name, type_tuple->getNameByPosition(iter_names));
                /// Recurse on the element itself: `getNormalizedType` would rename a nested
                /// tuple's elements to "1", "2", ... (`DataTypeTuple::getNormalizedType`).
                auto child_type = getIcebergType(element, iter, format_version);
                field->set(Iceberg::f_required, child_type.second);
                field->set(Iceberg::f_type, child_type.first);
                fields->add(field);
                ++iter_names;
            }
            result->set(Iceberg::f_fields, fields);
            return {result, true};
        }
        case TypeIndex::Array:
        {
            auto type_array = std::static_pointer_cast<const DataTypeArray>(type);
            Poco::JSON::Object::Ptr field = new Poco::JSON::Object;

            field->set(Iceberg::f_type, "list");
            field->set(Iceberg::f_element_id, ++iter);
            auto child_type = getIcebergType(type_array->getNestedType(), iter, format_version);
            field->set(Iceberg::f_required, false);
            field->set(Iceberg::f_element, child_type.first);
            field->set(Iceberg::f_element_required, child_type.second);
            return {field, true};
        }
        case TypeIndex::Map:
        {
            auto type_map = std::static_pointer_cast<const DataTypeMap>(type);
            Poco::JSON::Object::Ptr field = new Poco::JSON::Object;

            field->set(Iceberg::f_type, "map");
            field->set(Iceberg::f_key_id, ++iter);
            field->set(Iceberg::f_value_id, ++iter);

            field->set(Iceberg::f_key, getIcebergType(type_map->getKeyType(), iter, format_version).first);
            auto value_type = getIcebergType(type_map->getValueType(), iter, format_version);
            field->set(Iceberg::f_value, value_type.first);
            field->set(Iceberg::f_value_required, value_type.second);
            return {field, true};
        }
        case TypeIndex::Nullable:
        {
            auto type_nullable = std::static_pointer_cast<const DataTypeNullable>(type);
            return {getIcebergType(type_nullable->getNestedType(), iter, format_version).first, false};
        }
        case TypeIndex::Variant:
        {
            if (type->getCustomName() && type->getCustomName()->getName() == "Geometry")
                return {Iceberg::f_geometry, false};
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Unsupported type for iceberg {}", type->getName());
        }
        default:
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Unsupported type for iceberg {}", type->getName());
    }
}

namespace
{

String removeASCIIWhitespace(const String & s)
{
    String result;
    result.reserve(s.size());
    for (char c : s)
    {
        if (!isWhitespaceASCII(c))
            result.push_back(c);
    }
    return result;
}

/// A missing key matches only a missing key.
bool optionalBoolsEqual(const Poco::JSON::Object::Ptr & first, const Poco::JSON::Object::Ptr & second, const char * key)
{
    const bool first_has = first->has(key);
    if (first_has != second->has(key))
        return false;
    return !first_has || first->getValue<bool>(key) == second->getValue<bool>(key);
}

/// Whether an optional field of Iceberg type `iceberg_type` still reads as the non-`Nullable` `type`, as
/// `IcebergSchemaProcessor::getFieldType` reads it: a struct, list or map, or a type that can't be inside `Nullable`.
bool readsAsRequiredWhenOptional(const Poco::Dynamic::Var & iceberg_type, const DataTypePtr & type)
{
    return !iceberg_type.isString() || !type->canBeInsideNullable();
}

/// With `annotated_type`, the ClickHouse type of the field the flag `key` applies to, a flag that is false in `old_object`
/// and true in `new_object` also matches when that field of Iceberg type `old_field_type` reads as `annotated_type` anyway.
bool requiredFlagsMatch(
    const Poco::JSON::Object::Ptr & old_object,
    const Poco::JSON::Object::Ptr & new_object,
    const char * key,
    const Poco::Dynamic::Var & old_field_type,
    const DataTypePtr & annotated_type)
{
    if (optionalBoolsEqual(old_object, new_object, key))
        return true;
    return annotated_type && old_object->has(key) && new_object->has(key) && !old_object->getValue<bool>(key)
        && new_object->getValue<bool>(key) && readsAsRequiredWhenOptional(old_field_type, annotated_type);
}

}

/// Only the properties that define the type are compared. Field ids are ignored because
/// `getIcebergType` allocates them from a running counter, so a previous attempt may have written
/// the very same type with lower ids. Other keys (`doc`, defaults, the `required` that
/// `getIcebergType` puts on a list) are ignored because other writers emit or omit them freely.
bool icebergTypesEqualIgnoringIds(Poco::Dynamic::Var old_type, Poco::Dynamic::Var new_type, const DataTypePtr & annotated_type)
{
    if (old_type.isString() || new_type.isString())
    {
        if (!old_type.isString() || !new_type.isString())
            return false;
        /// Writers differ in spacing, e.g. `decimal(10,2)` and `decimal(10, 2)`.
        return removeASCIIWhitespace(old_type.extract<String>()) == removeASCIIWhitespace(new_type.extract<String>());
    }

    if (old_type.type() != typeid(Poco::JSON::Object::Ptr) || new_type.type() != typeid(Poco::JSON::Object::Ptr))
        return false;

    auto old_object = old_type.extract<Poco::JSON::Object::Ptr>();
    auto new_object = new_type.extract<Poco::JSON::Object::Ptr>();
    if (!old_object || !new_object)
        return false;

    if (old_object->has("precision") || new_object->has("precision"))
    {
        return old_object->has("precision") && new_object->has("precision")
            && old_object->getValue<Int32>("precision") == new_object->getValue<Int32>("precision")
            && old_object->getValue<Int32>("scale") == new_object->getValue<Int32>("scale");
    }

    if (!old_object->has(Iceberg::f_type) || !new_object->has(Iceberg::f_type))
        return false;
    const auto kind = old_object->getValue<String>(Iceberg::f_type);
    if (kind != new_object->getValue<String>(Iceberg::f_type))
        return false;

    /// `new_type` is the Iceberg type of `annotated_type`, so the kinds of both match.
    const DataTypePtr annotated_nested_type = annotated_type ? removeNullable(annotated_type) : nullptr;

    if (kind == Iceberg::f_list)
    {
        const DataTypePtr element_type
            = annotated_nested_type ? assert_cast<const DataTypeArray &>(*annotated_nested_type).getNestedType() : nullptr;
        return requiredFlagsMatch(old_object, new_object, Iceberg::f_element_required, old_object->get(Iceberg::f_element), element_type)
            && icebergTypesEqualIgnoringIds(old_object->get(Iceberg::f_element), new_object->get(Iceberg::f_element), element_type);
    }

    if (kind == Iceberg::f_map)
    {
        const auto * map_type = annotated_nested_type ? &assert_cast<const DataTypeMap &>(*annotated_nested_type) : nullptr;
        const DataTypePtr key_type = map_type ? map_type->getKeyType() : nullptr;
        const DataTypePtr value_type = map_type ? map_type->getValueType() : nullptr;
        return requiredFlagsMatch(old_object, new_object, Iceberg::f_value_required, old_object->get(Iceberg::f_value), value_type)
            && icebergTypesEqualIgnoringIds(old_object->get(Iceberg::f_key), new_object->get(Iceberg::f_key), key_type)
            && icebergTypesEqualIgnoringIds(old_object->get(Iceberg::f_value), new_object->get(Iceberg::f_value), value_type);
    }

    if (kind == Iceberg::f_struct)
    {
        auto old_fields = old_object->getArray(Iceberg::f_fields);
        auto new_fields = new_object->getArray(Iceberg::f_fields);
        if (!old_fields || !new_fields || old_fields->size() != new_fields->size())
            return false;
        const auto * tuple_type = annotated_nested_type ? &assert_cast<const DataTypeTuple &>(*annotated_nested_type) : nullptr;
        for (UInt32 i = 0; i < old_fields->size(); ++i)
        {
            auto old_field = old_fields->getObject(i);
            auto new_field = new_fields->getObject(i);
            const DataTypePtr element_type = tuple_type ? tuple_type->getElement(i) : nullptr;
            if (!old_field || !new_field
                || old_field->getValue<String>(Iceberg::f_name) != new_field->getValue<String>(Iceberg::f_name)
                || !requiredFlagsMatch(old_field, new_field, Iceberg::f_required, old_field->get(Iceberg::f_type), element_type)
                || !icebergTypesEqualIgnoringIds(old_field->get(Iceberg::f_type), new_field->get(Iceberg::f_type), element_type))
                return false;
        }
        return true;
    }

    return false;
}

/// The format version affects only whether `timestamp_ns` may be written, so the latest one is used and the field's own type decides.
bool clickHouseTypeAnnotationFitsField(const DataTypePtr & annotated_type, const Poco::Dynamic::Var & iceberg_type, bool required)
{
    Int32 unused_field_id = 0;
    const auto [annotated_iceberg_type, annotated_required] = getIcebergType(annotated_type, unused_field_id, /*format_version=*/ 3);
    /// Another engine may make a field optional, at any depth, that still reads as the annotated type.
    return (annotated_required == required || (annotated_required && !required && readsAsRequiredWhenOptional(iceberg_type, annotated_type)))
        && icebergTypesEqualIgnoringIds(iceberg_type, annotated_iceberg_type, annotated_type);
}

}

#if USE_AVRO

#include <Processors/Formats/Impl/AvroRowInputFormat.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergDataObjectInfo.h>
#include <IO/ReadHelpers.h>
#include <filesystem>
#include <regex>

#include <Databases/DataLake/Common.h>
#include <Databases/DataLake/ICatalog.h>
#include <Interpreters/Context.h>
#include <Interpreters/StorageID.h>
#include <Storages/ObjectStorage/DataLakes/Common/Common.h>
#include <Storages/ObjectStorage/DataLakes/DataLakeStorageSettings.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergMetadataFilesCache.h>
#include <Storages/ObjectStorage/StorageObjectStorageSource.h>
#include <Storages/ObjectStorage/Utils.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/ExternalPathResolver.h>

#include <Common/ElapsedTimeProfileEventIncrement.h>

using namespace DB;


#include <Columns/IColumn.h>

namespace DB::ErrorCodes
{
extern const int FILE_DOESNT_EXIST;
extern const int ICEBERG_SPECIFICATION_VIOLATION;
extern const int LOGICAL_ERROR;
extern const int UNSUPPORTED_METHOD;
}

namespace DB::DataLakeStorageSetting
{
    extern const DataLakeStorageSettingsString iceberg_metadata_file_path;
    extern const DataLakeStorageSettingsString iceberg_metadata_table_uuid;
    extern const DataLakeStorageSettingsBool iceberg_recent_metadata_file_by_last_updated_ms_field;
    extern const DataLakeStorageSettingsBool iceberg_use_version_hint;
    extern const DataLakeStorageSettingsNonZeroUInt64 iceberg_format_version;
    extern const DataLakeStorageSettingsBool allow_aggregate_function_states_in_open_formats;
}

namespace DB::Setting
{
extern const SettingsString iceberg_metadata_compression_method;
extern const SettingsBool allow_aggregate_function_states_in_open_formats;
extern const SettingsBool datalake_ignore_unsupported_table_properties;
}

namespace ProfileEvents
{
    extern const Event IcebergVersionHintUsed;
    extern const Event IcebergJsonFileParsing;
    extern const Event IcebergJsonFileParsingMicroseconds;
}

namespace DB::Setting
{
    extern const SettingsUInt64 iceberg_metadata_staleness_ms;
    extern const SettingsUInt64 output_format_compression_level;
    extern const SettingsTimezone iceberg_partition_timezone;
}

/// Hard to imagine a hint file larger than 10 MB
static constexpr size_t MAX_HINT_FILE_SIZE = 10 * 1024 * 1024;
static constexpr auto MAX_TRANSACTION_RETRIES = 1000;

static constexpr size_t MAX_LIST_RETRIES = 5;

namespace DB::Iceberg
{
using namespace DB;

/// Best-effort heuristic based on ClickHouse naming conventions.
/// Files produced by other engines (Spark, Flink, Trino) may use different
/// patterns and fall through to DATA_FILE; this only affects per-category
/// reporting metrics, not deletion safety.
FileCategory inspectFileCategory(const String & relative_path)
{
    if (relative_path.contains("/metadata/") || relative_path.starts_with("metadata/"))
    {
        if (relative_path.contains(".metadata.json"))
            return FileCategory::METADATA_JSON;
        if (relative_path.ends_with(".avro"))
        {
            if (relative_path.contains("snap-"))
                return FileCategory::MANIFEST_LIST;
            return FileCategory::MANIFEST_FILE;
        }
        if (relative_path.ends_with(".puffin") || relative_path.ends_with(".stats"))
            return FileCategory::STATISTICS_FILE;
    }

    if (relative_path.contains("eq-del"))
        return FileCategory::EQUALITY_DELETE_FILE;

    if (relative_path.contains("-deletes.parquet") || relative_path.contains("-delete-"))
        return FileCategory::POSITION_DELETE_FILE;

    return FileCategory::DATA_FILE;
}

CompressionMethod getCompressionMethodFromMetadataFile(const String & path)
{
    constexpr std::string_view metadata_suffix = ".metadata.json";

    auto compression_method = chooseCompressionMethod(path, "auto");

    /// NOTE you will be surprised, but some metadata files store compression not in the end of the file name,
    /// but somewhere in the middle of the file name, before metadata.json suffix.
    /// Maybe history of Iceberg metadata files is not so long, but it is already full of surprises.
    /// Example of weird engineering decisions: 00000-85befd5a-69c7-46d4-bca6-cfbd67f0f7e6.gz.metadata.json
    if (compression_method == CompressionMethod::None && path.ends_with(metadata_suffix))
        compression_method = chooseCompressionMethod(path.substr(0, path.size() - metadata_suffix.size()), "auto");

    return compression_method;
}


static bool isTemporaryMetadataFile(const String & file_name)
{
    auto string_position = file_name.find_first_of('.');
    if (string_position == String::npos)
        return true;
    String substring = String(file_name.begin(), file_name.begin() + string_position);
    return Poco::UUID{}.tryParse(substring);
}

/// Parse an all-digit version string into Int32, mapping overflow/garbage to BAD_ARGUMENTS.
/// std::stoi throws std::out_of_range for values above INT_MAX, which would surface as an
/// opaque STD_EXCEPTION (see issue #109612) instead of a clean BAD_ARGUMENTS.
static Int32 parseMetadataVersion(const String & version_str, const String & file_name)
{
    Int32 version = 0;
    const char * begin = version_str.data();
    const char * end = begin + version_str.size();
    auto [ptr, ec] = std::from_chars(begin, end, version);
    if (ec != std::errc{} || ptr != end)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "Bad metadata file name: '{}'. Version number is not a valid 32-bit integer",
            file_name);
    return version;
}

Iceberg::MetadataFileWithInfo getMetadataFileAndVersion(const std::string & path)
{
    String file_name = std::filesystem::path(path).filename();
    if (isTemporaryMetadataFile(file_name))
    {
        throw Exception(
            ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION,
            "Temporary metadata file '{}' should not be used for reading. It is created during commit operation and should be ignored",
            path);
    }
    String version_str;
    /// `vN.metadata.json` or `vN-<uuid>.metadata.json` (the latter is what
    /// `apache/iceberg-rest-fixture` and other iceberg-java REST catalogs
    /// write when committing a new metadata file).
    if (file_name.starts_with('v'))
    {
        auto end_pos = file_name.find_first_of(".-");
        if (end_pos == String::npos || end_pos <= 1)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "Bad metadata file name: '{}'. Expected `vN.metadata.json` or `vN-<uuid>.metadata.json` or `N-<uuid>.metadata.json` where N is a version number",
                file_name);
        version_str = String(file_name.begin() + 1, file_name.begin() + end_pos);
    }
    /// <V>-<random-uuid>.metadata.json
    else
    {
        auto dash_pos = file_name.find_first_of('-');
        if (dash_pos == String::npos || dash_pos == 0)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "Bad metadata file name: '{}'. Expected `vN.metadata.json` or `vN-<uuid>.metadata.json` or `N-<uuid>.metadata.json` where N is a version number",
                file_name);
        version_str = String(file_name.begin(), file_name.begin() + dash_pos);
    }

    if (!std::all_of(version_str.begin(), version_str.end(), isdigit))
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "Bad metadata file name: '{}'. Expected `vN.metadata.json`, `vN-<uuid>.metadata.json`, or `N-<uuid>.metadata.json` where N is a version number",
            file_name);

    return MetadataFileWithInfo{
        .version = parseMetadataVersion(version_str, file_name),
        .path = path,
        .compression_method = getCompressionMethodFromMetadataFile(path)};
}

/// Resolve metadata filename from version hint content.
/// Version hint may contain just a version number (e.g. "1") or a full filename (e.g. "v1.metadata.json").
/// When only a version number is given, we try to find the actual file, which may have a compression suffix.
static std::optional<String> resolveMetadataFilenameFromVersionHint(
    const String & version_hint_content,
    const String & table_path,
    const ObjectStoragePtr & object_storage,
    CompressionMethod known_compression_method,
    const ContextPtr & local_context)
{
    String metadata_file = version_hint_content;
    if (metadata_file.ends_with(".metadata.json"))
        return metadata_file;

    if (!std::all_of(metadata_file.begin(), metadata_file.end(), isdigit))
        return metadata_file + ".metadata.json";

    /// Version hint is a number. Try to find the actual file.
    String version_number = metadata_file;

    /// First try without compression.
    String candidate = "v" + version_number + ".metadata.json";
    auto candidate_path = std::filesystem::path(table_path) / "metadata" / candidate;
    if (object_storage->exists(StoredObject(candidate_path)))
        return candidate;

    /// Try with known compression method.
    auto compression_method = known_compression_method;
    if (compression_method == CompressionMethod::None)
    {
        auto compression_method_str = local_context->getSettingsRef()[Setting::iceberg_metadata_compression_method].value;
        compression_method = chooseCompressionMethod(compression_method_str, compression_method_str);
    }
    if (compression_method != CompressionMethod::None)
    {
        /// Try the Iceberg spec extension first (gzip -> "gz"), then the legacy
        /// Content-Encoding token ("gzip") that older ClickHouse versions wrote.
        for (const auto & suffix : {toIcebergMetadataCompressionExtension(compression_method), toContentEncodingName(compression_method)})
        {
            String compressed_candidate = "v" + version_number + "." + suffix + ".metadata.json";
            auto compressed_path = std::filesystem::path(table_path) / "metadata" / compressed_candidate;
            if (object_storage->exists(StoredObject(compressed_path)))
                return compressed_candidate;
        }
    }

    /// Nothing found via direct checks.
    return std::nullopt;
}


void writeMessageToFile(
    const String & data,
    const String & filename,
    ObjectStoragePtr object_storage,
    ContextPtr context,
    const std::string & write_if_none_match,
    const std::string & write_if_match,
    CompressionMethod compression_method)
{
    auto write_settings = context->getWriteSettings();
    write_settings.object_storage_write_if_none_match = write_if_none_match;
    write_settings.object_storage_write_if_match = write_if_match;
    auto buffer_metadata = object_storage->writeObject(
        StoredObject(filename), WriteMode::Rewrite, std::nullopt, DBMS_DEFAULT_BUFFER_SIZE, write_settings);
    if (compression_method != CompressionMethod::None)
    {
        auto settings = context->getSettingsRef();
        /// Iceberg metadata snappy is always the Hadoop block format (`SnappyMode::Basic`),
        /// independent of the session `snappy_mode`. The wire format is not encoded in the
        /// `.snappy.metadata.json` suffix, so it must be deterministic for the read path (which
        /// always decodes basic, see `getMetadataJSONObject`) to round-trip its own metadata and
        /// stay interoperable with other Iceberg engines.
        auto compressed_buffer_metadata = wrapWriteBufferWithCompressionMethod(
            std::move(buffer_metadata),
            compression_method,
            static_cast<int>(settings[Setting::output_format_compression_level]),
            /*zstd_window_log=*/ 0,
            SnappyMode::Basic);
        compressed_buffer_metadata->write(data.data(), data.size());
        compressed_buffer_metadata->finalize();
    }
    else
    {
        buffer_metadata->write(data.data(), data.size());
        buffer_metadata->finalize();
    }
}

bool writeMetadataFileAndVersionHint(
    const IcebergPathResolver & resolver,
    const GeneratedMetadataFileWithInfo & metadata_file_info,
    const std::string & metadata_file_content,
    const IcebergPathFromMetadata & version_hint_path,
    DB::ObjectStoragePtr object_storage,
    DB::ContextPtr context,
    bool try_write_version_hint,
    bool * version_hint_names_metadata_file)
{
    return tryWriteMetadataFileAndVersionHint(
               resolver,
               metadata_file_info,
               metadata_file_content,
               version_hint_path,
               object_storage,
               context,
               try_write_version_hint,
               version_hint_names_metadata_file)
        == MetadataCommitResult::Committed;
}

MetadataCommitResult tryWriteMetadataFileAndVersionHint(
    const IcebergPathResolver & resolver,
    const GeneratedMetadataFileWithInfo & metadata_file_info,
    const std::string & metadata_file_content,
    const IcebergPathFromMetadata & version_hint_path,
    DB::ObjectStoragePtr object_storage,
    DB::ContextPtr context,
    bool try_write_version_hint,
    bool * version_hint_names_metadata_file)
{
    bool hint_names_metadata_file = false;

    auto storage_metadata_path = resolver.resolve(metadata_file_info.path);
    auto storage_version_hint_path = resolver.resolve(version_hint_path);

    /// A failure here is a storage error, not a lost race, so it propagates to the caller.
    if (object_storage->exists(StoredObject(storage_metadata_path)))
        return MetadataCommitResult::Conflict;

    try
    {
        Iceberg::writeMessageToFile(
            metadata_file_content,
            storage_metadata_path,
            object_storage,
            context,
            /* write-if-none-match */ "*",
            "",
            metadata_file_info.compression_method);
    }
    catch (const Exception & e)
    {
        /// A backend that cannot express the commit's compare-and-swap will never be able to, so
        /// reporting a lost race would make the caller retry an operation that can never succeed.
        /// Propagate instead; every other failure (including a genuinely lost CAS) stays retryable.
        if (e.code() == ErrorCodes::UNSUPPORTED_METHOD)
            throw;
        tryLogCurrentException(__PRETTY_FUNCTION__);
        return MetadataCommitResult::Unknown;
    }
    catch (...)
    {
        /// Covers both a lost If-None-Match race and a write whose outcome is unknown (e.g. a timeout).
        tryLogCurrentException(__PRETTY_FUNCTION__);
        return MetadataCommitResult::Unknown;
    }

    /// Once any writer has created `version-hint.text`, every subsequent writer must keep it in
    /// sync, otherwise readers with `iceberg_use_version_hint = 1` observe stale data when a
    /// writer that does not have the setting enabled advances the table.
    size_t i = 0;
    while (i < MAX_TRANSACTION_RETRIES)
    {
        StoredObject object_info(storage_version_hint_path);
        std::string version_hint_value;
        std::string etag;
        std::string write_if_none_match = "*";
        if (object_storage->exists(object_info))
        {
            auto [object_data, object_metadata] = object_storage->readSmallObjectAndGetObjectMetadata(object_info, context->getReadSettings(), MAX_HINT_FILE_SIZE);
            version_hint_value = object_data;
            boost::algorithm::trim(version_hint_value);
            etag = object_metadata.etag;
            write_if_none_match.clear();
        }
        else if (!try_write_version_hint)
        {
            /// The file does not exist and this writer was not asked to create it.
            hint_names_metadata_file = true;
            break;
        }

        Int32 old_version = 0;
        if (!version_hint_value.empty())
        {
            if (std::all_of(version_hint_value.begin(), version_hint_value.end(), isdigit))
            {
                old_version = parseMetadataVersion(version_hint_value, version_hint_value);
            }
            else
            {
                old_version = getMetadataFileAndVersion(version_hint_value).version;
            }
        }
        if (old_version < metadata_file_info.version)
        {
            try
            {
                /// Write just the version number for Spark/spec compatibility.
                Iceberg::writeMessageToFile(
                    std::to_string(metadata_file_info.version),
                    storage_version_hint_path,
                    object_storage,
                    context,
                    write_if_none_match,
                    /* write-if-match */ etag);
                hint_names_metadata_file = true;
                break;
            }
            catch (...)
            {
                tryLogCurrentException(__PRETTY_FUNCTION__);
            }
        }
        else
        {
            /// Remove the metadata file written above, otherwise version-hint resolution could later
            /// pick this uncommitted file as the latest version.
            LOG_INFO(
                getLogger("IcebergMetadataFileWriter"),
                "Removing the uncommitted Iceberg metadata file {}: the version hint is already at version {}, "
                "at or past version {} this commit tried to write, so the write did not commit",
                storage_metadata_path,
                old_version,
                metadata_file_info.version);
            object_storage->removeObjectIfExists(StoredObject(storage_metadata_path));
            return MetadataCommitResult::Conflict;
        }
        ++i;
    }

    /// The metadata file is already written with `If-None-Match: *`, which is the commit itself: reporting
    /// a failure here would make the caller retry and commit the same change a second time. A stale hint
    /// only delays readers with `iceberg_use_version_hint = 1` until the next writer advances it.
    if (i == MAX_TRANSACTION_RETRIES)
        LOG_WARNING(
            getLogger("IcebergMetadataFileWriter"),
            "Committed the Iceberg metadata file {}, but could not advance {} to version {} after {} attempts",
            storage_metadata_path,
            storage_version_hint_path,
            metadata_file_info.version,
            MAX_TRANSACTION_RETRIES);

    if (version_hint_names_metadata_file)
        *version_hint_names_metadata_file = hint_names_metadata_file;

    return MetadataCommitResult::Committed;
}


std::optional<TransformAndArgument> parseTransformAndArgument(const String & transform_name_src, const String & time_zone)
{
    std::string transform_name = Poco::toLower(transform_name_src);

    std::optional<String> time_zone_opt;
    if (!time_zone.empty())
        time_zone_opt = time_zone;

    if (transform_name == "year" || transform_name == "years")
        return TransformAndArgument{"toYearNumSinceEpoch", std::nullopt, time_zone_opt};

    if (transform_name == "month" || transform_name == "months")
        return TransformAndArgument{"toMonthNumSinceEpoch", std::nullopt, time_zone_opt};

    if (transform_name == "day" || transform_name == "date" || transform_name == "days" || transform_name == "dates")
        return TransformAndArgument{"toRelativeDayNum", std::nullopt, time_zone_opt};

    if (transform_name == "hour" || transform_name == "hours")
        return TransformAndArgument{"toRelativeHourNum", std::nullopt, time_zone_opt};

    if (transform_name == "identity")
        return TransformAndArgument{"identity", std::nullopt, std::nullopt};

    if (transform_name == "void")
        return TransformAndArgument{"tuple", std::nullopt, std::nullopt};

    if (transform_name.starts_with("truncate") || transform_name.starts_with("bucket"))
    {
        /// should look like transform[N] or bucket[N]

        if (transform_name.back() != ']')
            return std::nullopt;

        auto argument_start = transform_name.find('[');

        if (argument_start == std::string::npos)
            throw Exception(DB::ErrorCodes::BAD_ARGUMENTS, "Incorrect transform name {}", transform_name);

        auto argument_width = transform_name.length() - 2 - argument_start;
        std::string argument_string_representation = transform_name.substr(argument_start + 1, argument_width);
        size_t argument = 0;
        bool parsed = DB::tryParse<size_t>(argument, argument_string_representation);

        if (!parsed)
            return std::nullopt;

        if (transform_name.starts_with("truncate"))
        {
            return TransformAndArgument{"icebergTruncate", argument, std::nullopt};
        }
        else if (transform_name.starts_with("bucket"))
        {
            return TransformAndArgument{"icebergBucket", argument, std::nullopt};
        }
    }
    return std::nullopt;
}

enum class MostRecentMetadataFileSelectionWay
{
    BY_LAST_UPDATED_MS_FIELD,
    BY_METADATA_FILE_VERSION
};

struct ShortMetadataFileInfo
{
    Int32 version;
    UInt64 last_updated_ms;
    String path;
};

std::string normalizeUuid(const std::string & uuid)
{
    std::string result;
    result.reserve(uuid.size());
    for (char c : uuid)
    {
        if (std::isalnum(c))
        {
            result.push_back(static_cast<char>(std::tolower(c)));
        }
    }
    return result;
}

String readMetadataJSONString(
    const String & metadata_file_path,
    ObjectStoragePtr object_storage,
    bool use_metadata_cache,
    const ContextPtr & local_context,
    LoggerPtr log,
    CompressionMethod compression_method)
{
    ObjectInfo object_info(metadata_file_path);

    auto read_settings = local_context->getReadSettings();
    /// Do not utilize filesystem cache if more precise cache enabled
    if (use_metadata_cache)
        read_settings.enable_filesystem_cache = false;

    auto source_buf = createReadBuffer(object_info.relative_path_with_metadata, object_storage, local_context, log, read_settings);

    std::unique_ptr<ReadBuffer> buf;
    if (compression_method != CompressionMethod::None)
        /// Iceberg metadata snappy is always the Hadoop block format (`SnappyMode::Basic`); the
        /// write path in `writeMessageToFile` pins the same mode. The wire format cannot be
        /// inferred from the `.snappy.metadata.json` suffix, so both sides must agree statically.
        buf = wrapReadBufferWithCompressionMethod(std::move(source_buf), compression_method, /*zstd_window_log_max=*/ 0, SnappyMode::Basic);
    else
        buf = std::move(source_buf);

    String json_str;
    readJSONObjectPossiblyInvalid(json_str, *buf);
    return json_str;
}

Poco::JSON::Object::Ptr parseMetadataJSONString(const String & metadata_json_str)
{
    ProfileEvents::increment(ProfileEvents::IcebergJsonFileParsing);
    ProfileEventTimeIncrement<Microseconds> watch(ProfileEvents::IcebergJsonFileParsingMicroseconds);

    Poco::JSON::Parser parser; /// For some reason base/base/JSON.h can not parse this json file
    Poco::Dynamic::Var json = parser.parse(metadata_json_str);
    return json.extract<Poco::JSON::Object::Ptr>();
}

static Poco::Dynamic::Var deepCopyJSONValue(const Poco::Dynamic::Var & value);

static Poco::JSON::Array::Ptr deepCopy(const Poco::JSON::Array::Ptr & array)
{
    Poco::JSON::Array::Ptr result = new Poco::JSON::Array(array->getEscapeUnicode() ? Poco::JSON_ESCAPE_UNICODE : 0);
    for (const auto & element : *array)
        result->add(deepCopyJSONValue(element));
    return result;
}

static bool isJSONContainer(const Poco::Dynamic::Var & value)
{
    const auto & type = value.type();
    return type == typeid(Poco::JSON::Object::Ptr) || type == typeid(Poco::JSON::Array::Ptr)
        || type == typeid(Poco::JSON::Object) || type == typeid(Poco::JSON::Array);
}

static Poco::Dynamic::Var deepCopyJSONValue(const Poco::Dynamic::Var & value)
{
    const auto & type = value.type();
    if (type == typeid(Poco::JSON::Object::Ptr))
        return deepCopy(value.extract<Poco::JSON::Object::Ptr>());
    if (type == typeid(Poco::JSON::Array::Ptr))
        return deepCopy(value.extract<Poco::JSON::Array::Ptr>());
    if (type == typeid(Poco::JSON::Object))
        return deepCopy(Poco::JSON::Object::Ptr(new Poco::JSON::Object(value.extract<Poco::JSON::Object>())));
    if (type == typeid(Poco::JSON::Array))
        return deepCopy(Poco::JSON::Array::Ptr(new Poco::JSON::Array(value.extract<Poco::JSON::Array>())));
    return value;
}

Poco::JSON::Object::Ptr deepCopy(const Poco::JSON::Object::Ptr & object)
{
    Poco::JSON::Object::Ptr result = new Poco::JSON::Object(*object);
    for (const auto & [key, value] : *object)
    {
        if (isJSONContainer(value))
            result->set(key, deepCopyJSONValue(value));
    }
    return result;
}

Poco::JSON::Object::Ptr getMetadataJSONObject(
    const String & metadata_file_path,
    ObjectStoragePtr object_storage,
    IcebergMetadataFilesCachePtr metadata_cache,
    const ContextPtr & local_context,
    LoggerPtr log,
    CompressionMethod compression_method,
    const std::optional<String> & table_uuid)
{
    auto read_fn = [&]()
    {
        return readMetadataJSONString(metadata_file_path, object_storage, metadata_cache != nullptr, local_context, log, compression_method);
    };

    if (!metadata_cache || !table_uuid.has_value())
        return parseMetadataJSONString(read_fn());

    return metadata_cache->getOrSetTableMetadata(
        IcebergMetadataFilesCache::getKey(*object_storage, *table_uuid, metadata_file_path),
        [&]()
        {
            auto metadata_json_str = read_fn();
            return std::make_shared<IcebergMetadataFilesCacheCell>(parseMetadataJSONString(metadata_json_str), metadata_json_str.size());
        });
}

/// Iceberg stores a decimal as its unscaled value in two's-complement big-endian form, in the
/// minimum number of bytes that can hold every value of the declared precision. One bit of that
/// space is taken by the sign, hence `8 * bytes - 1`.
static size_t icebergDecimalRequiredBytes(UInt32 precision)
{
    UInt256 max_value = 1;
    for (UInt32 i = 0; i < precision; ++i)
        max_value *= 10;
    max_value -= 1;

    size_t bytes = 1;
    while (bytes < sizeof(UInt256) && (max_value >> (8 * bytes - 1)) != 0)
        ++bytes;
    return bytes;
}

void checkUnknownTypeAllowed(const String & column_name, const DataTypePtr & type, Int64 format_version)
{
    if (format_version >= 3 || Iceberg::stripNothing(type) == type)
        return;
    throw Exception(
        ErrorCodes::BAD_ARGUMENTS,
        "Column '{}' of type {} maps to the Iceberg `unknown` type, which requires format version 3, "
        "but the table uses format version {} (set `iceberg_format_version = 3`)",
        column_name, type->getName(), format_version);
}

String getClickHouseTypePropertyKey(Int32 field_id, Int32 schema_id)
{
    return fmt::format("{}.{}.{}", Iceberg::f_clickhouse_type, field_id, schema_id);
}

ClickHouseTypeAnnotations getClickHouseTypeAnnotations(const Poco::JSON::Object::Ptr & metadata_object, Int32 schema_id)
{
    ClickHouseTypeAnnotations annotations;
    if (!metadata_object->has(Iceberg::f_properties))
        return annotations;
    const auto properties = metadata_object->getObject(Iceberg::f_properties);
    const String prefix = String(Iceberg::f_clickhouse_type) + ".";
    /// For each field, the schema id of the entry in effect and its value.
    std::map<Int32, std::pair<Int32, String>> entries;
    for (const auto & [key, value] : *properties)
    {
        if (!key.starts_with(prefix))
            continue;
        /// Only keys whose suffix is `<field-id>.<schema-id>` are annotations
        const std::string_view suffix = std::string_view(key).substr(prefix.size());
        const size_t dot = suffix.find('.');
        Int32 field_id;
        Int32 entry_schema_id;
        if (dot == std::string_view::npos || !tryParse(field_id, suffix.substr(0, dot))
            || !tryParse(entry_schema_id, suffix.substr(dot + 1)) || entry_schema_id > schema_id)
            continue;
        auto [it, inserted] = entries.try_emplace(field_id, entry_schema_id, value.toString());
        if (!inserted && it->second.first < entry_schema_id)
            it->second = {entry_schema_id, value.toString()};
    }
    for (auto & [field_id, entry] : entries)
    {
        if (!entry.second.empty())
            annotations.emplace(
                field_id, ClickHouseTypeAnnotation{.type_name = std::move(entry.second), .inherited = entry.first < schema_id});
    }
    return annotations;
}

void setClickHouseTypeAnnotation(Poco::JSON::Object::Ptr metadata_object, Int32 field_id, Int32 schema_id, const String & annotation)
{
    const auto key = getClickHouseTypePropertyKey(field_id, schema_id);
    const auto inherited_annotations = getClickHouseTypeAnnotations(metadata_object, schema_id - 1);
    const auto inherited = inherited_annotations.find(field_id);
    const String & inherited_annotation = inherited == inherited_annotations.end() ? String{} : inherited->second.type_name;
    if (annotation == inherited_annotation)
    {
        if (metadata_object->has(Iceberg::f_properties))
            metadata_object->getObject(Iceberg::f_properties)->remove(key);
        return;
    }

    if (!metadata_object->has(Iceberg::f_properties))
        metadata_object->set(Iceberg::f_properties, Poco::JSON::Object::Ptr(new Poco::JSON::Object));
    metadata_object->getObject(Iceberg::f_properties)->set(key, annotation);
}

void addIcebergTableSchemasFromMetadata(
    const Poco::JSON::Object::Ptr & metadata_object, IcebergSchemaProcessor & schema_processor, ContextPtr context)
{
    auto add_schema = [&](const Poco::JSON::Object::Ptr & schema)
    {
        schema_processor.addIcebergTableSchema(
            schema, context, getClickHouseTypeAnnotations(metadata_object, schema->getValue<Int32>(f_schema_id)));
    };
    /// `schemas` is optional in format version 1, which keeps its only schema in the top-level `schema`.
    if (!metadata_object->has(f_schemas))
    {
        add_schema(parseTableSchemaV1Method(metadata_object).first);
        return;
    }
    auto schemas = metadata_object->getArray(f_schemas);
    for (UInt32 i = 0; i < schemas->size(); ++i)
        add_schema(schemas->getObject(i));
}

Poco::Dynamic::Var getAvroType(DataTypePtr type, Int32 field_id)
{
    switch (type->getTypeId())
    {
        case TypeIndex::UInt8:
        case TypeIndex::Int8:
        case TypeIndex::UInt16:
        case TypeIndex::Int16:
        case TypeIndex::Int32:
        case TypeIndex::Date:
        case TypeIndex::Date32:
            return "int";
        case TypeIndex::UInt32:
        case TypeIndex::UInt64:
        case TypeIndex::Int64:
        case TypeIndex::DateTime:
        case TypeIndex::Time:
            return "long";
        case TypeIndex::Time64:
        {
            auto scale = getDecimalScale(*type);
            if (scale <= 6)
                return "long";
            else
                throw Exception(ErrorCodes::BAD_ARGUMENTS, "Unsupported type for iceberg {}", type->getName());
        }
        case TypeIndex::DateTime64:
        {
            /// Iceberg `timestamp` is microseconds; `timestamp_ns` is nanoseconds (v3).
            /// contrib Avro has no `timestamp-nanos` enum, so it stores the logical type
            /// as `NONE` and the value as `long`; other engines still see the annotation.
            const auto scale = getDecimalScale(*type);
            if (scale != 6 && scale != 9)
                throw Exception(ErrorCodes::BAD_ARGUMENTS, "Unsupported type for iceberg {}", type->getName());

            Poco::JSON::Object::Ptr timestamp_type = new Poco::JSON::Object;
            timestamp_type->set("type", "long");
            timestamp_type->set("logicalType", scale == 9 ? "timestamp-nanos" : "timestamp-micros");
            timestamp_type->set("adjust-to-utc", assert_cast<const DataTypeDateTime64 &>(*type).hasExplicitTimeZone());
            return timestamp_type;
        }
        case TypeIndex::Float32:
            return "float";
        case TypeIndex::Float64:
            return "double";
        case TypeIndex::String:
        case TypeIndex::UUID:
            return "string";
        case TypeIndex::Decimal32:
        case TypeIndex::Decimal64:
        case TypeIndex::Decimal128:
        case TypeIndex::Decimal256:
        {
            const UInt32 precision = getDecimalPrecision(*type);
            const UInt32 scale = getDecimalScale(*type);

            Poco::JSON::Object::Ptr decimal_type = new Poco::JSON::Object;
            decimal_type->set("type", "fixed");
            decimal_type->set("size", icebergDecimalRequiredBytes(precision));
            /// `fixed` is a named Avro type, so the name must be unique within the manifest schema:
            /// two partition fields of the same decimal shape must not both define `decimal_P_S`.
            decimal_type->set("name", fmt::format("decimal_{}_{}_{}", precision, scale, field_id));
            decimal_type->set("logicalType", "decimal");
            decimal_type->set("precision", precision);
            decimal_type->set("scale", scale);
            return decimal_type;
        }
        case TypeIndex::Nullable:
        {
            /// Iceberg manifest partition fields backed by ClickHouse `Nullable(T)`
            /// must be encoded as an Avro `["null", T]` union so the manifest can
            /// distinguish NULL from the inner type's default value (issue #105852).
            auto type_nullable = std::static_pointer_cast<const DataTypeNullable>(type);
            Poco::JSON::Array::Ptr union_array = new Poco::JSON::Array;
            union_array->add("null");
            union_array->add(getAvroType(type_nullable->getNestedType(), field_id));
            return union_array;
        }
        default:
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Unsupported type for iceberg {}", type->getName());
    }
}

Poco::Dynamic::Var getAvroLogicalType(DataTypePtr type)
{
    if (type->isNullable())
    {
        auto type_nullable = std::static_pointer_cast<const DataTypeNullable>(type);
        return getAvroLogicalType(type_nullable->getNestedType());
    }

    const WhichDataType which(type);
    if (which.isTime())
        return "time-micros";
    if (which.isTime64())
    {
        auto scale = getDecimalScale(*type);
        if (scale <= 6)
            return "time-micros";
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Unsupported time precision for avro {}({})", type->getName(), scale);
    }
    return Poco::Dynamic::Var();
}

static Poco::JSON::Object::Ptr getPartitionField(
    ASTPtr partition_by_element,
    const std::unordered_map<String, Int32> & column_name_to_source_id,
    Int32 & partition_iter)
{
    const auto * partition_function = partition_by_element->as<ASTFunction>();
    if (!partition_function)
    {
        const auto * ast_identifier = partition_by_element->as<ASTIdentifier>();
        if (!ast_identifier)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Unknown expression for partitioning: {}", partition_by_element->formatForLogging());

        Poco::JSON::Object::Ptr result = new Poco::JSON::Object;
        auto field = ast_identifier->name();
        auto it = column_name_to_source_id.find(field);
        if (it == column_name_to_source_id.end())
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Unknown field to partition {}", field);
        result->set(Iceberg::f_name, field);
        result->set(Iceberg::f_source_id, it->second);
        result->set(Iceberg::f_field_id, ++partition_iter);
        result->set(Iceberg::f_transform, "identity");
        return result;
    }

    std::optional<String> field;
    std::optional<Int64> param;
    for (const auto & child : partition_function->children)
    {
        const auto * expression_list = child->as<ASTExpressionList>();
        if (!expression_list)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Unsupported partitioning for Iceberg table.");

        for (const auto & expression_list_child : expression_list->children)
        {
            const auto * identifier = expression_list_child->as<ASTIdentifier>();
            if (identifier)
            {
                if (field.has_value())
                    throw Exception(ErrorCodes::BAD_ARGUMENTS, "Functions with multiple arguments are not supported in Iceberg.");
                field = identifier->name();
            }
            const auto * literal = expression_list_child->as<ASTLiteral>();
            if (literal)
            {
                param = literal->value.safeGet<Int64>();
            }
        }
    }
    if (!field)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Functions with no arguments are not supported in Iceberg.");

    Poco::JSON::Object::Ptr result = new Poco::JSON::Object;
    result->set(Iceberg::f_name, field.value());

    if (!column_name_to_source_id.contains(*field))
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Unknown field to partition {}", *field);
    result->set(Iceberg::f_source_id, column_name_to_source_id.at(*field));
    result->set(Iceberg::f_field_id, ++partition_iter);

    if (partition_function->name == "identity")
    {
        result->set(Iceberg::f_transform, "identity");
        return result;
    }
    else if (partition_function->name == "toYearNumSinceEpoch")
    {
        result->set(Iceberg::f_transform, "year");
        return result;
    }
    else if (partition_function->name == "toMonthNumSinceEpoch")
    {
        result->set(Iceberg::f_transform, "month");
        return result;
    }
    else if (partition_function->name == "toRelativeDayNum")
    {
        result->set(Iceberg::f_transform, "days");
        return result;
    }
    else if (partition_function->name == "toRelativeHourNum")
    {
        result->set(Iceberg::f_transform, "hours");
        return result;
    }
    else if (partition_function->name == "icebergTruncate")
    {
        if (!param.has_value())
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "TRUNCATE function for iceberg partitioning requires one integer parameter");
        if (*param <= 0)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "TRUNCATE function for iceberg partitioning requires a positive width, got {}", *param);
        result->set(Iceberg::f_transform, fmt::format("truncate[{}]", *param));
        return result;
    }
    else if (partition_function->name == "icebergBucket")
    {
        if (!param.has_value())
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "BUCKET function for iceberg partitioning requires one integer parameter");
        if (*param <= 0)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "BUCKET function for iceberg partitioning requires a positive number of buckets, got {}", *param);
        result->set(Iceberg::f_transform, fmt::format("bucket[{}]", *param));
        return result;
    }

    throw Exception(ErrorCodes::BAD_ARGUMENTS, "Unsupported function for iceberg partitioning {}", partition_function->name);
}

std::pair<Poco::JSON::Object::Ptr, Int32> getPartitionSpec(
    ASTPtr partition_by,
    const std::unordered_map<String, Int32> & column_name_to_source_id)
{
    Poco::JSON::Object::Ptr result = new Poco::JSON::Object;
    result->set(Iceberg::f_spec_id, 0);

    Poco::JSON::Array::Ptr fields = new Poco::JSON::Array;
    Int32 partition_iter = 1000;
    if (partition_by)
    {
        if (const auto * partition_function = partition_by->as<ASTFunction>(); partition_function && partition_function->name == "tuple")
        {
            for (const auto & child : partition_function->children)
            {
                const auto * expression_list = child->as<ASTExpressionList>();
                for (const auto & expression_list_child : expression_list->children)
                {
                    auto partition_field = getPartitionField(expression_list_child, column_name_to_source_id, partition_iter);
                    fields->add(partition_field);
                }
            }
        }
        else
        {
            auto partition_field = getPartitionField(partition_by, column_name_to_source_id, partition_iter);
            fields->add(partition_field);
        }
    }
    else
        partition_iter = 0;

    result->set(Iceberg::f_fields, fields);
    return {result, partition_iter};
}

static String parseColumnArgument(const ASTPtr & arg_ast, const String & clickhouse_name, const String & error_suffix)
{
    const auto * identifier = arg_ast ? arg_ast->as<ASTIdentifier>() : nullptr;
    if (!identifier)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "Invalid iceberg sort order function {}: {}",
            clickhouse_name, error_suffix);
    return identifier->name();
}

static const std::unordered_map<String, String> clickhouse_name_to_iceberg
{
    {"identity", "identity"},
    {"icebergBucket", "bucket"},
    {"icebergTruncate", "truncate"},
    {"toYearNumSinceEpoch", "year"},
    {"toMonthNumSinceEpoch", "month"},
    {"toRelativeDayNum", "day"},
    {"toRelativeHourNum", "hour"}
};

static std::pair<String, String> parseFunction(const ASTPtr & func_object)
{
    const auto * func = func_object ? func_object->as<ASTFunction>() : nullptr;
    if (!func)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Invalid iceberg sort order expression, expected a function");

    const String & clickhouse_name = func->name;
    const auto it = clickhouse_name_to_iceberg.find(clickhouse_name);
    if (it == clickhouse_name_to_iceberg.end())
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Unsupported function {} for iceberg", clickhouse_name);

    const auto * args_list = func->arguments ? func->arguments->as<ASTExpressionList>() : nullptr;
    if (!args_list)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Invalid iceberg sort order function {}: arguments are missing", clickhouse_name);
    const auto & args = args_list->children;

    std::optional<size_t> arg;
    String column_name;

    if (args.size() == 1)
    {
        column_name = parseColumnArgument(args[0], clickhouse_name, "expected a column identifier as an argument");
    }
    else if (args.size() == 2)
    {
        const auto * literal = args[0] ? args[0]->as<ASTLiteral>() : nullptr;
        if (!literal)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "Invalid iceberg sort order function {}: expected (integer_literal, column_identifier), but there is no integer_literal",
                clickhouse_name);

        column_name = parseColumnArgument(args[1], clickhouse_name, "expected (integer_literal, column_identifier), but there is no column_identifier");

        UInt64 u_param = 0;
        Int64 i_param = 0;
        if (literal->value.tryGet(u_param))
            arg = static_cast<size_t>(u_param);
        else if (literal->value.tryGet(i_param) && i_param >= 0)
            arg = static_cast<size_t>(i_param);
        else
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "Invalid iceberg sort order function {}: expected a non-negative integer literal as first argument",
                clickhouse_name);
    }
    else
    {
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "Invalid iceberg sort order function {}: expected 1 or 2 arguments, but got {}",
            clickhouse_name, args.size());
    }

    String transform = it->second;
    if (arg.has_value())
        transform += "[" + std::to_string(arg.value()) + "]";

    return {transform, column_name};
}

static ASTPtr unwrapOrderByElement(ASTPtr ast)
{
    if (!ast)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Invalid iceberg sort order expression");
    if (const auto * elem = ast->as<ASTStorageOrderByElement>())
    {
        if (elem->children.size() != 1 || !elem->children.front())
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Invalid iceberg sort order expression");
        return elem->children.front();
    }
    return ast;
}


/// Parse transform and argument from input parameter
/// "x" -> {"identity", "x"}
/// "identity(x)" -> {"identity", "x"}
/// "bucket(16, x)" -> {"bucket[16]", "x"}
static std::pair<String, String> parseTransformAndColumnElement(ASTPtr element)
{
    element = unwrapOrderByElement(element);

    if (const auto * identifier = element->as<ASTIdentifier>())
        return {"identity", identifier->name()};

    if (const auto * func = element->as<ASTFunction>(); func && func->name != "tuple")
        return parseFunction(element);

    throw Exception(
        ErrorCodes::BAD_ARGUMENTS,
        "Invalid iceberg sort order expression '{}', expected a column identifier or a supported function",
        element->getColumnName());
}

static std::vector<std::pair<String, String>> parseTransformAndColumnPairs(ASTPtr object)
{
    if (!object)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Invalid iceberg sort order expression");

    std::vector<std::pair<String, String>> result;

    if (const auto * expression_list = object->as<ASTExpressionList>())
    {
        result.reserve(expression_list->children.size());
        for (const auto & child : expression_list->children)
        {
            result.push_back(parseTransformAndColumnElement(child));
        }
        return result;
    }

    if (const auto * identifier = object->as<ASTIdentifier>())
    {
        result.push_back({"identity", identifier->name()});
        return result;
    }

    if (const auto * func = object->as<ASTFunction>(); func && func->name == "tuple")
    {
        const auto * args_list = func->arguments ? func->arguments->as<ASTExpressionList>() : nullptr;
        if (!args_list)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Invalid iceberg sort order tuple expression");

        result.reserve(args_list->children.size());
        for (const auto & child : args_list->children)
        {
            result.push_back(parseTransformAndColumnElement(child));
        }
        return result;
    }

    result.push_back(parseTransformAndColumnElement(object));
    return result;
}

/// SQL expressions are validated separately; this only checks whether an Iceberg transform can encode the key.
static bool isRepresentableKey(ASTPtr key, const std::unordered_map<String, Int32> & column_name_to_source_id)
{
    key = unwrapOrderByElement(key);
    if (const auto * identifier = key->as<ASTIdentifier>())
        return column_name_to_source_id.contains(identifier->name());

    const auto * function = key->as<ASTFunction>();
    const auto * expressions = key->as<ASTExpressionList>();
    if (function && function->name == "tuple")
        expressions = function->arguments->as<ASTExpressionList>();
    if (expressions)
    {
        bool representable = true;
        for (const auto & child : expressions->children)
            representable = isRepresentableKey(child, column_name_to_source_id) && representable;
        return representable;
    }

    if (!function || !clickhouse_name_to_iceberg.contains(function->name))
        return false;

    const auto & arguments = function->arguments->children;
    const bool has_parameter = function->name == "icebergBucket" || function->name == "icebergTruncate";
    if (arguments.size() != (has_parameter ? 2 : 1))
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Invalid arguments for Iceberg transform {}", function->name);
    if (has_parameter)
    {
        const auto * parameter = arguments.front()->as<ASTLiteral>();
        if (!parameter)
            return false;
        if (parameter->value.safeGet<Int64>() <= 0)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Iceberg transform {} requires a positive parameter", function->name);
    }
    const auto * column = arguments.back()->as<ASTIdentifier>();
    return column && column_name_to_source_id.contains(column->name());
}

std::pair<Poco::JSON::Object::Ptr, String> createEmptyMetadataFile(
    String path_location,
    const ColumnsDescription & columns,
    ASTPtr partition_by,
    ASTPtr order_by,
    ContextPtr context,
    UInt64 format_version,
    bool is_catalog_table)
{
    for (const auto & column : columns)
        checkUnknownTypeAllowed(column.name, column.type, static_cast<Int64>(format_version));

    std::unordered_map<String, Int32> column_name_to_source_id;
    static Poco::UUIDGenerator uuid_generator;

    Poco::JSON::Object::Ptr new_metadata_file_content = new Poco::JSON::Object;
    new_metadata_file_content->set(Iceberg::f_format_version, format_version);
    new_metadata_file_content->set(Iceberg::f_table_uuid, uuid_generator.createRandom().toString());
    new_metadata_file_content->set(Iceberg::f_location, path_location);
    if (format_version > 1)
        new_metadata_file_content->set(Iceberg::f_last_sequence_number, 0);

    auto now = std::chrono::system_clock::now();
    auto ms = duration_cast<std::chrono::milliseconds>(now.time_since_epoch());
    new_metadata_file_content->set(Iceberg::f_last_updated_ms, ms.count());
    new_metadata_file_content->set(Iceberg::f_current_schema_id, 0);

    Poco::JSON::Object::Ptr schema_representation = new Poco::JSON::Object;
    schema_representation->set(Iceberg::f_type, "struct");
    schema_representation->set(Iceberg::f_schema_id, 0);

    Poco::JSON::Array::Ptr schema_fields = new Poco::JSON::Array;
    /// Top-level columns get ids 1..N; nested tuple/array/map children get ids
    /// N+1.. via the shared `iter`. After the loop `iter` is the max assigned
    /// field id, which is what last-column-id must record (not the top-level
    /// column count) so a later ADD COLUMN does not reuse a nested field id.
    Int32 iter = static_cast<Int32>(columns.size());
    Int32 iter_for_initial_columns = 0;
    for (const auto & column : columns)
    {
        Poco::JSON::Object::Ptr field = new Poco::JSON::Object;
        field->set(Iceberg::f_id, ++iter_for_initial_columns);
        field->set(Iceberg::f_name, column.name);
        auto type = getIcebergType(column.type, iter, format_version);
        field->set(Iceberg::f_required, type.second);
        field->set(Iceberg::f_type, type.first);
        if (auto annotation = getAggregateFunctionTypeAnnotation(column.type); !annotation.empty())
            setClickHouseTypeAnnotation(new_metadata_file_content, iter_for_initial_columns, /*schema_id=*/ 0, annotation);
        column_name_to_source_id[column.name] = iter_for_initial_columns;
        schema_fields->add(field);
    }
    new_metadata_file_content->set(Iceberg::f_last_column_id, iter);
    schema_representation->set(Iceberg::f_fields, schema_fields);
    Poco::JSON::Array::Ptr schema_array = new Poco::JSON::Array;
    schema_array->add(schema_representation);
    new_metadata_file_content->set(Iceberg::f_schemas, schema_array);

    if (is_catalog_table)
    {
        const bool ignore_unsupported_properties = context->getSettingsRef()[Setting::datalake_ignore_unsupported_table_properties];
        auto validate_key = [&](ASTPtr & key, const char * clause)
        {
            if (!key)
                return;
            /// Validate even when omissions are allowed: invalid SQL must not silently disappear.
            KeyDescription::getKeyFromAST(key, columns, {}, context);
            if (!isRepresentableKey(key, column_name_to_source_id))
            {
                if (!ignore_unsupported_properties)
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "Cannot represent {} expression {} in Iceberg. "
                        "Set datalake_ignore_unsupported_table_properties = 1 to omit unsupported properties",
                        clause, key->formatForLogging());
                key.reset();
            }
        };
        validate_key(partition_by, "PARTITION BY");
        validate_key(order_by, "ORDER BY");
    }

    new_metadata_file_content->set(Iceberg::f_default_spec_id, 0);
    Poco::JSON::Object::Ptr partition_spec = new Poco::JSON::Object;
    partition_spec->set(Iceberg::f_spec_id, 0);
    partition_spec->set(Iceberg::f_fields, Poco::JSON::Array::Ptr(new Poco::JSON::Array));
    Poco::JSON::Array::Ptr partition_specs = new Poco::JSON::Array;
    const auto & [part_spec, last_partition_id] = getPartitionSpec(partition_by, column_name_to_source_id);
    partition_specs->add(part_spec);
    new_metadata_file_content->set(Iceberg::f_partition_specs, partition_specs);
    new_metadata_file_content->set(Iceberg::f_last_partition_id, last_partition_id);
    new_metadata_file_content->set(Iceberg::f_current_snapshot_id, -1);

    Poco::JSON::Object::Ptr refs = new Poco::JSON::Object;
    Poco::JSON::Object::Ptr main_branch = new Poco::JSON::Object;
    main_branch->set(Iceberg::f_metadata_snapshot_id, -1);
    main_branch->set(Iceberg::f_type, "branch");
    refs->set(Iceberg::f_main, main_branch);

    new_metadata_file_content->set(Iceberg::f_refs, refs);
    new_metadata_file_content->set(Iceberg::f_snapshots, Poco::JSON::Array::Ptr(new Poco::JSON::Array));
    new_metadata_file_content->set(Iceberg::f_statistics, Poco::JSON::Array::Ptr(new Poco::JSON::Array));
    new_metadata_file_content->set(Iceberg::f_snapshot_log, Poco::JSON::Array::Ptr(new Poco::JSON::Array));
    new_metadata_file_content->set(Iceberg::f_metadata_log, Poco::JSON::Array::Ptr(new Poco::JSON::Array));

    new_metadata_file_content->set(Iceberg::f_default_sort_order_id, 0);
    Poco::JSON::Object::Ptr sort_order = new Poco::JSON::Object;
    sort_order->set(Iceberg::f_order_id, 0);

    if (order_by)
    {
        auto sort_columns_key_description = KeyDescription::getKeyFromAST(order_by, columns, {}, context);

        SortDescription sort_description;
        Names sort_columns = sort_columns_key_description.column_names;
        std::vector<bool> reverse_flags = sort_columns_key_description.reverse_flags;

        auto transform_and_column_pairs = parseTransformAndColumnPairs(order_by);
        if (transform_and_column_pairs.size() != sort_columns.size())
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "Invalid iceberg sort order: expected {} elements, but got {}",
                sort_columns.size(), transform_and_column_pairs.size());

        Poco::JSON::Array::Ptr sorting_fields = new Poco::JSON::Array;
        for (size_t i = 0; i < transform_and_column_pairs.size(); ++i)
        {
            const auto & [transform_name, column_name] = transform_and_column_pairs[i];
            Poco::JSON::Object::Ptr sorting_field = new Poco::JSON::Object;
            sorting_field->set(f_source_id, column_name_to_source_id[column_name]);
            sorting_field->set(f_transform, transform_name);
            if (reverse_flags.empty() || !reverse_flags[i])
                sorting_field->set(f_direction, "asc");
            else
                sorting_field->set(f_direction, "desc");
            sorting_field->set("null-order", "nulls-first");
            sorting_fields->add(sorting_field);
        }
        sort_order->set(Iceberg::f_fields, sorting_fields);
    }
    else
    {
        sort_order->set(Iceberg::f_fields, Poco::JSON::Array::Ptr(new Poco::JSON::Array));
    }

    Poco::JSON::Array::Ptr sort_orders = new Poco::JSON::Array;
    sort_orders->add(sort_order);
    new_metadata_file_content->set(Iceberg::f_sort_orders, sort_orders);

    return {new_metadata_file_content, stringifyJSON(new_metadata_file_content, 4)};
}

/**
 * Each version of table metadata is stored in a `metadata` directory and
 * has one of 2 formats:
 *   1) v<V>.metadata.json, where V - metadata version.
 *   2) <V>-<random-uuid>.metadata.json, where V - metadata version

We use table_uuid both for metadata cache queries and selection of the latest metadata file.
For legacy reasons, we keep the option to not use table_uuid for metadata file selection.
 */
static MetadataFileWithInfo getLatestMetadataFileAndVersion(
    const ObjectStoragePtr & object_storage,
    const String & table_path,
    const DataLakeStorageSettings & data_lake_settings,
    IcebergMetadataFilesCachePtr metadata_cache,
    const ContextPtr & local_context,
    std::optional<String> table_uuid,
    bool use_table_uuid_for_metadata_file_selection,
    bool force_fetch_latest_metadata)
{
    auto load_fn = [&]()
    {
        auto log = getLogger("IcebergMetadataFileResolver");
        MostRecentMetadataFileSelectionWay selection_way
            = data_lake_settings[DataLakeStorageSetting::iceberg_recent_metadata_file_by_last_updated_ms_field].value
            ? MostRecentMetadataFileSelectionWay::BY_LAST_UPDATED_MS_FIELD
            : MostRecentMetadataFileSelectionWay::BY_METADATA_FILE_VERSION;
        bool need_all_metadata_files_parsing = (selection_way == MostRecentMetadataFileSelectionWay::BY_LAST_UPDATED_MS_FIELD)
            || (table_uuid.has_value() && use_table_uuid_for_metadata_file_selection);

        std::vector<String> metadata_files;
        for (size_t attempt = 0; attempt < MAX_LIST_RETRIES; ++attempt)
        {
            metadata_files = listFiles(*object_storage, table_path, "metadata", ".metadata.json");
            if (!metadata_files.empty())
                break;
            LOG_DEBUG(
                log,
                "Listing of metadata files for Iceberg table with path {} returned no usable metadata file "
                "(attempt {} of {}), retrying",
                table_path,
                attempt + 1,
                MAX_LIST_RETRIES);
        }
        if (metadata_files.empty())
        {
            throw Exception(ErrorCodes::FILE_DOESNT_EXIST, "The metadata file for Iceberg table with path {} doesn't exist", table_path);
        }
        std::vector<ShortMetadataFileInfo> metadata_files_with_versions;
        metadata_files_with_versions.reserve(metadata_files.size());
        for (const auto & path : metadata_files)
        {
            String filename = std::filesystem::path(path).filename();
            if (isTemporaryMetadataFile(filename))
                continue;
            auto [version, metadata_file_path, compression_method] = getMetadataFileAndVersion(path);

            if (need_all_metadata_files_parsing)
            {
                auto metadata_file_object = getMetadataJSONObject(
                    metadata_file_path, object_storage, metadata_cache, local_context, log, compression_method, table_uuid);
                if (table_uuid.has_value() && use_table_uuid_for_metadata_file_selection)
                {
                    if (metadata_file_object->has(Iceberg::f_table_uuid))
                    {
                        auto current_table_uuid = metadata_file_object->getValue<String>(Iceberg::f_table_uuid);
                        if (normalizeUuid(table_uuid.value()) == normalizeUuid(current_table_uuid))
                        {
                            metadata_files_with_versions.emplace_back(
                                version, metadata_file_object->getValue<UInt64>(Iceberg::f_last_updated_ms), metadata_file_path);
                        }
                    }
                    else
                    {
                        Int64 format_version = metadata_file_object->getValue<Int64>(Iceberg::f_format_version);
                        throw Exception(
                            format_version == 1 ? ErrorCodes::BAD_ARGUMENTS : ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION,
                            "Table UUID is not specified in some metadata files for table by path {}",
                            metadata_file_path);
                    }
                }
                else
                {
                    metadata_files_with_versions.emplace_back(version, metadata_file_object->getValue<UInt64>(Iceberg::f_last_updated_ms), metadata_file_path);
                }
            }
            else
            {
                metadata_files_with_versions.emplace_back(version, 0, metadata_file_path);
            }
        }

        if (metadata_files_with_versions.empty())
        {
            if (table_uuid.has_value() && use_table_uuid_for_metadata_file_selection)
            {
                throw Exception(
                    ErrorCodes::FILE_DOESNT_EXIST,
                    "The metadata file for Iceberg table with path {} and table UUID {} doesn't exist",
                    table_path,
                    table_uuid.value());
            }
            throw Exception(
                ErrorCodes::FILE_DOESNT_EXIST,
                "The metadata file for Iceberg table with path {} doesn't exist",
                table_path);
        }

        /// Get the latest version of metadata file: v<V>.metadata.json
        const ShortMetadataFileInfo & latest_metadata_file_info = [&]()
        {
            if (selection_way == MostRecentMetadataFileSelectionWay::BY_LAST_UPDATED_MS_FIELD)
            {
                return *std::max_element(
                    metadata_files_with_versions.begin(),
                    metadata_files_with_versions.end(),
                    [](const ShortMetadataFileInfo & a, const ShortMetadataFileInfo & b) { return a.last_updated_ms < b.last_updated_ms; });
            }
            else
            {
                return *std::max_element(
                    metadata_files_with_versions.begin(),
                    metadata_files_with_versions.end(),
                    [](const ShortMetadataFileInfo & a, const ShortMetadataFileInfo & b) { return a.version < b.version; });
            }
        }();
        return MetadataFileWithInfo{latest_metadata_file_info.version, latest_metadata_file_info.path, getCompressionMethodFromMetadataFile(latest_metadata_file_info.path)};
    };

    /// We'll query latest metadata from either cache or the actual remote catalog with a certain configured tolerance of staleness
    size_t tolerated_staleness_ms = static_cast<size_t>(local_context->getSettingsRef()[Setting::iceberg_metadata_staleness_ms]);
    /// If the force is been requested (normally it's required by certain types of operations), the tolerance will be 0 and we'll go to the remote catalog
    if (force_fetch_latest_metadata)
        tolerated_staleness_ms = 0;

    if (metadata_cache)
    {
        return metadata_cache->getOrSetLatestMetadataVersion(
            table_path,
            table_uuid,
            load_fn,
            tolerated_staleness_ms
        )->latest_metadata;
    }
    return load_fn();
}

std::optional<Int32> getMaxMetadataFileVersionInDirectory(const ObjectStoragePtr & object_storage, const String & table_path)
{
    std::optional<Int32> max_version;
    for (const auto & path : listFiles(*object_storage, table_path, "metadata", ".metadata.json"))
    {
        if (isTemporaryMetadataFile(std::filesystem::path(path).filename()))
            continue;
        const Int32 version = getMetadataFileAndVersion(path).version;
        if (!max_version || version > *max_version)
            max_version = version;
    }
    return max_version;
}

bool getTableAllowAggregateFunctionStates(const DataLakeStorageSettings & data_lake_settings, const ContextPtr & context)
{
    const auto & setting = data_lake_settings[DataLakeStorageSetting::allow_aggregate_function_states_in_open_formats];
    if (setting.changed)
        return setting.value;
    return context->getSettingsRef()[Setting::allow_aggregate_function_states_in_open_formats].value;
}

MetadataFileWithInfo getLatestOrExplicitMetadataFileAndVersion(
    const ObjectStoragePtr & object_storage,
    const String & table_path,
    const DataLakeStorageSettings & data_lake_settings,
    IcebergMetadataFilesCachePtr metadata_cache,
    const ContextPtr & local_context,
    Poco::Logger * log,
    const std::optional<String> & table_uuid,
    CompressionMethod known_compression_method,
    bool force_fetch_latest_metadata,
    bool ignore_explicit_metadata_file_path)
{
    if (data_lake_settings[DataLakeStorageSetting::iceberg_metadata_file_path].changed && !ignore_explicit_metadata_file_path)
    {
        auto explicit_metadata_path = data_lake_settings[DataLakeStorageSetting::iceberg_metadata_file_path].value;
        if (explicit_metadata_path.contains('\0'))
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Iceberg metadata file path contains a null byte");
        LOG_TEST(log, "Explicit metadata file path is specified {}, will read from this metadata file", explicit_metadata_path);
        std::filesystem::path p(explicit_metadata_path);
        auto it = p.begin();
        if (it != p.end())
        {
            if (*it == "." || *it == "..")
                throw Exception(ErrorCodes::BAD_ARGUMENTS, "Relative paths are not allowed");
        }
        String resolved_path = resolvePathInsideTable(table_path, explicit_metadata_path);
        return getMetadataFileAndVersion(resolved_path);
    }
    else if (data_lake_settings[DataLakeStorageSetting::iceberg_metadata_table_uuid].changed)
    {
        String explicit_table_uuid = data_lake_settings[DataLakeStorageSetting::iceberg_metadata_table_uuid].value;
        if (table_uuid.has_value())
        {
            if (normalizeUuid(explicit_table_uuid) != table_uuid.value())
            {
                throw Exception(
                    ErrorCodes::BAD_ARGUMENTS,
                    "Explicit table UUID '{}' doesn't match the one from table properties '{}'",
                    normalizeUuid(explicit_table_uuid),
                    table_uuid.value());
            }
        }
        LOG_TEST(
            log,
            "Explicit table UUID is specified {}, will read the latest metadata file for Iceberg table at path {}",
            explicit_table_uuid,
            table_path);
        return getLatestMetadataFileAndVersion(
            object_storage, table_path, data_lake_settings, metadata_cache, local_context, normalizeUuid(explicit_table_uuid), true, force_fetch_latest_metadata);
    }
    else if (data_lake_settings[DataLakeStorageSetting::iceberg_use_version_hint].value)
    {
        auto version_hint_path = std::filesystem::path(table_path) / "metadata" / "version-hint.text";
        std::string metadata_file;
        StoredObject version_hint(version_hint_path);
        auto buf = object_storage->readObject(version_hint, ReadSettings{});
        readString(metadata_file, *buf);
        auto resolved
            = resolveMetadataFilenameFromVersionHint(metadata_file, table_path, object_storage, known_compression_method, local_context);
        if (resolved.has_value())
        {
            LOG_TEST(log, "Version hint file points to {}, will read from this metadata file", *resolved);
            ProfileEvents::increment(ProfileEvents::IcebergVersionHintUsed);
            return getMetadataFileAndVersion(std::filesystem::path(table_path) / "metadata" / fs::path(*resolved).filename());
        }
        LOG_WARNING(log, "Version hint content '{}' could not be resolved to a metadata file, falling back to listing", metadata_file);
    }

    {
        return getLatestMetadataFileAndVersion(
            object_storage, table_path, data_lake_settings, metadata_cache, local_context, table_uuid, false, force_fetch_latest_metadata);
    }
}

MetadataFileWithInfo getLatestMetadataFileAndVersionWithCatalog(
    const ObjectStoragePtr & object_storage,
    const std::shared_ptr<DataLake::ICatalog> & catalog,
    const String & table_identifier,
    const String & table_path,
    const DataLakeStorageSettings & data_lake_settings,
    IcebergMetadataFilesCachePtr metadata_cache,
    const ContextPtr & local_context,
    Poco::Logger * log,
    const std::optional<String> & table_uuid,
    CompressionMethod known_compression_method,
    bool ignore_explicit_metadata_file_path)
{
    if (!catalog)
        return getLatestOrExplicitMetadataFileAndVersion(
            object_storage,
            table_path,
            data_lake_settings,
            metadata_cache,
            local_context,
            log,
            table_uuid,
            known_compression_method,
            /* force_fetch_latest_metadata */ true,
            ignore_explicit_metadata_file_path);

    DataLake::TableMetadata table_metadata;
    table_metadata.withDataLakeSpecificProperties().withLocation();
    const auto & [namespace_name, table_name] = DataLake::parseTableName(table_identifier);
    catalog->getTableMetadata(namespace_name, table_name, local_context, table_metadata);

    auto specific_properties = table_metadata.getDataLakeSpecificProperties();
    if (!specific_properties.has_value() || specific_properties->iceberg_metadata_file_location.empty())
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "Catalog did not return a metadata file location for table '{}.{}'",
            namespace_name, table_name);

    DataLakeStorageSettings effective_settings = data_lake_settings;
    effective_settings[DataLakeStorageSetting::iceberg_metadata_file_path]
        = table_metadata.getMetadataLocation(specific_properties->iceberg_metadata_file_location);

    return getLatestOrExplicitMetadataFileAndVersion(
        object_storage,
        table_path,
        effective_settings,
        metadata_cache,
        local_context,
        log,
        table_uuid,
        known_compression_method,
        /* force_fetch_latest_metadata */ true,
        /* ignore_explicit_metadata_file_path */ false);
}

/// The metadata location exactly as the catalog reports it. `table_metadata` receives the table metadata, which
/// `getMetadataLocation` needs to turn the raw value into a storage-relative one.
static String getRawCatalogMetadataLocation(
    const DataLake::ICatalog & catalog, const StorageID & storage_id, ContextPtr context, DataLake::TableMetadata & table_metadata)
{
    table_metadata = DataLake::TableMetadata().withDataLakeSpecificProperties().withLocation();
    const auto & [namespace_name, table_name] = DataLake::parseTableName(storage_id.getTableName());
    catalog.getTableMetadata(namespace_name, table_name, context, table_metadata);

    auto specific_properties = table_metadata.getDataLakeSpecificProperties();
    if (!specific_properties.has_value() || specific_properties->iceberg_metadata_file_location.empty())
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "Catalog did not return a metadata file location for table '{}.{}'",
            namespace_name, table_name);

    return specific_properties->iceberg_metadata_file_location;
}

String getCatalogMetadataLocation(const DataLake::ICatalog & catalog, const StorageID & storage_id, ContextPtr context)
{
    DataLake::TableMetadata table_metadata;
    const auto raw_location = getRawCatalogMetadataLocation(catalog, storage_id, context, table_metadata);
    return table_metadata.getMetadataLocation(raw_location);
}

LatestMetadata readLatestMetadata(
    const PersistentTableComponents & persistent_table_components,
    ObjectStoragePtr object_storage,
    const DataLakeStorageSettings & data_lake_settings,
    ContextPtr context,
    const std::shared_ptr<DataLake::ICatalog> & catalog,
    const StorageID & storage_id,
    LoggerPtr log)
{
    if (catalog)
    {
        /// The catalog, not the newest file in the `metadata` directory, holds the current
        /// snapshot: a newer file may be left by a commit that failed before updating the catalog.
        DataLake::TableMetadata table_metadata;
        String raw_catalog_metadata_location = getRawCatalogMetadataLocation(*catalog, storage_id, context, table_metadata);
        String catalog_metadata_location = table_metadata.getMetadataLocation(raw_catalog_metadata_location);

        DataLakeStorageSettings effective_settings = data_lake_settings;
        effective_settings[DataLakeStorageSetting::iceberg_metadata_file_path] = catalog_metadata_location;
        const auto catalog_metadata = getLatestOrExplicitMetadataFileAndVersion(
            object_storage,
            persistent_table_components.table_path,
            effective_settings,
            persistent_table_components.metadata_cache,
            context,
            log.get(),
            persistent_table_components.table_uuid,
            persistent_table_components.metadata_compression_method,
            /* force_fetch_latest_metadata */ true,
            /* ignore_explicit_metadata_file_path */ false);

        auto metadata_object = deepCopy(getMetadataJSONObject(
            catalog_metadata.path,
            object_storage,
            persistent_table_components.metadata_cache,
            context,
            log,
            catalog_metadata.compression_method,
            persistent_table_components.table_uuid));

        /// The new metadata file must not reuse the name of a newer file left in the directory.
        const auto max_directory_version = getMaxMetadataFileVersionInDirectory(object_storage, persistent_table_components.table_path);
        const Int32 version = std::max(catalog_metadata.version, max_directory_version.value_or(catalog_metadata.version));

        return {version, metadata_object, std::move(catalog_metadata_location), std::move(raw_catalog_metadata_location), catalog_metadata.path};
    }

    const auto [metadata_version, metadata_file_path, _] = getLatestOrExplicitMetadataFileAndVersion(
        object_storage,
        persistent_table_components.table_path,
        data_lake_settings,
        persistent_table_components.metadata_cache,
        context,
        log.get(),
        persistent_table_components.table_uuid,
        persistent_table_components.metadata_compression_method,
        /* force_fetch_latest_metadata */ true,
        /* ignore_explicit_metadata_file_path */ true);

    auto metadata_object = deepCopy(getMetadataJSONObject(
        metadata_file_path,
        object_storage,
        persistent_table_components.metadata_cache,
        context,
        log,
        persistent_table_components.metadata_compression_method,
        persistent_table_components.table_uuid));

    return {metadata_version, metadata_object, {}, {}, metadata_file_path};
}


std::pair<Poco::JSON::Object::Ptr, Int32> parseTableSchemaV2Method(const Poco::JSON::Object::Ptr & metadata_object)
{
    Poco::JSON::Object::Ptr schema;
    if (!metadata_object->has(f_current_schema_id))
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS, "Cannot parse Iceberg table schema: '{}' field is missing in metadata", f_current_schema_id);
    auto current_schema_id = metadata_object->getValue<int>(f_current_schema_id);
    if (!metadata_object->has(f_schemas))
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Cannot parse Iceberg table schema: '{}' field is missing in metadata", f_schemas);
    auto schemas = metadata_object->get(f_schemas).extract<Poco::JSON::Array::Ptr>();
    if (schemas->size() == 0)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Cannot parse Iceberg table schema: '{}' field is empty", f_schemas);
    for (uint32_t i = 0; i != schemas->size(); ++i)
    {
        auto current_schema = schemas->getObject(i);
        if (!current_schema->has(f_schema_id))
        {
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Cannot parse Iceberg table schema: '{}' field is missing in schema", f_schema_id);
        }
        if (current_schema->getValue<int>(f_schema_id) == current_schema_id)
        {
            schema = current_schema;
        }
    }

    if (!schema)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS, R"(There is no schema with "{}" that matches "{}" in metadata)", f_schema_id, f_current_schema_id);
    if (schema->getValue<int>(f_schema_id) != current_schema_id)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS, R"(Field "{}" of the schema doesn't match "{}" in metadata)", f_schema_id, f_current_schema_id);
    return {schema, current_schema_id};
}

std::pair<Poco::JSON::Object::Ptr, Int32> parseTableSchemaV1Method(const Poco::JSON::Object::Ptr & metadata_object)
{
    /// we have two ways to get current schema id
    /// 1. check field schema, which is required in V1 format, and there is schema-id in schema
    /// 2. check "schemas" and "current-schema-id", which is required in V2 format, but can also exist in V1.
    if (!metadata_object->has(f_schema))
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Cannot parse Iceberg table schema: '{}' field is missing in metadata", f_schema);
    Poco::JSON::Object::Ptr schema = metadata_object->getObject(f_schema);
    if (!schema->has(f_schema_id))
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Cannot parse Iceberg table schema: '{}' field is missing in schema", f_schema_id);
    auto current_schema_id = schema->getValue<int>(f_schema_id);
    return {schema, current_schema_id};
}

/// Shared implementation of `getSortingKeyDescriptionFromMetadata` and `getStrictSortingKeyDescriptionFromMetadata`.
///
/// In the lenient mode (`strict == false`) a sort order that cannot be represented as a ClickHouse key is dropped
/// (or truncated to its representable prefix), because the sort order is only an optimization hint for reads.
/// In the strict mode it is an error instead: a caller that validates against the sort order must not take an
/// unrepresentable one for a weaker or an empty one. In the strict mode `nulls_first` receives, for every field, whether
/// the Iceberg `null-order` of the field is `nulls-first`.
static KeyDescription parseSortingKeyDescription(
    Poco::JSON::Object::Ptr metadata_object,
    const NamesAndTypesList & ch_schema,
    ContextPtr local_context,
    bool strict,
    std::vector<bool> * nulls_first)
{
    // sort-orders / default-sort-order-id are optional in Iceberg V1 metadata
    // (required only from V2); an unsorted table uses the no-op order-id 0.
    // Treat their absence as "no sort order" rather than dereferencing a missing field.
    if (!metadata_object->has(f_default_sort_order_id) || !metadata_object->has(f_sort_orders))
        return KeyDescription{};
    auto sort_order_id = metadata_object->getValue<Int64>(f_default_sort_order_id);
    Poco::JSON::Array::Ptr sort_orders = metadata_object->getArray(f_sort_orders);
    bool found_sort_order = false;
    std::unordered_map<Int64, String> source_id_to_column_name;
    auto [schema, current_schema_id] = parseTableSchemaV2Method(metadata_object);

    auto mapper = createColumnMapper(schema)->getStorageColumnEncoding();
    for (const auto & [col_name, source_id] : mapper)
    {
        source_id_to_column_name[source_id] = col_name;
    }

    KeyDescription key_description;
    ColumnsDescription column_description;
    for (size_t i = 0; i < ch_schema.size(); ++i)
        column_description.add(ColumnDescription(ch_schema.getNames()[i], ch_schema.getTypes()[i]));

    String order_by_str;

    for (UInt32 i = 0; i < sort_orders->size(); ++i)
    {
        auto sort_order = sort_orders->getObject(i);
        if (sort_order->getValue<Int64>(f_order_id) != sort_order_id)
            continue;
        found_sort_order = true;
        auto fields = sort_order->getArray(f_fields);
        for (UInt32 field_index = 0; field_index < fields->size(); ++field_index)
        {
            auto field = fields->getObject(field_index);

            /// Iceberg V3: multi-argument transforms use `source-ids` instead of `source-id`.
            /// We cannot evaluate multi-arg transforms.  Data sorted by (f1, f2, f3) is only
            /// guaranteed sorted by prefixes — never by a suffix — so stop at the first
            /// unrepresentable field and return only the prefix before it.
            if (field->has(f_source_ids))
            {
                if (strict)
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "The Iceberg sort order field {} uses a multi-argument transform, which is not supported", field_index);
                break;
            }

            if (!field->has(f_source_id))
            {
                if (strict)
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "The Iceberg sort order field {} has no `{}`", field_index, f_source_id);
                break;
            }

            auto source_id = field->getValue<Int64>(f_source_id);
            String column_name;
            if (strict)
            {
                const auto column_it = source_id_to_column_name.find(source_id);
                if (column_it == source_id_to_column_name.end())
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "The Iceberg sort order field {} refers to `{}` {}, which is not in the current schema",
                        field_index, f_source_id, source_id);
                column_name = column_it->second;
            }
            else
            {
                column_name = source_id_to_column_name[source_id];
            }
            int direction = field->getValue<String>(f_direction) == "asc" ? 1 : -1;
            auto iceberg_transform_name = field->getValue<String>(f_transform);
            std::optional<TransformAndArgument> clickhouse_transform_name;
            if (strict)
            {
                clickhouse_transform_name = parseTransformAndArgument(iceberg_transform_name,
                    local_context->getSettingsRef()[Setting::iceberg_partition_timezone]);
            }
            else
            {
                try
                {
                    clickhouse_transform_name = parseTransformAndArgument(iceberg_transform_name,
                        local_context->getSettingsRef()[Setting::iceberg_partition_timezone]);
                }
                catch (const Exception & e)
                {
                    if (e.code() != ErrorCodes::BAD_ARGUMENTS)
                        throw;
                }
            }
            if (!clickhouse_transform_name.has_value())
            {
                if (strict)
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "The Iceberg sort order field {} uses the transform '{}', which has no ClickHouse equivalent",
                        field_index, iceberg_transform_name);

                /// An unknown or malformed transform is not a reason to reject the table: an Iceberg
                /// sort order is only an optimization hint, so drop it and read/write the table as unsorted.
                return KeyDescription{};
            }
            if (strict && nulls_first)
            {
                if (!field->has("null-order"))
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "The Iceberg sort order field {} has no `null-order`", field_index);
                nulls_first->push_back(Poco::toLower(field->getValue<String>("null-order")) == "nulls-first");
            }
            /// Quote the column name so identifiers with special characters (e.g. `@timestamp`)
            /// produce a parseable ORDER BY clause.
            auto quoted_column_name = backQuoteIfNeed(column_name);
            String full_argument;
            if (clickhouse_transform_name->transform_name != "identity")
            {
                full_argument = clickhouse_transform_name->transform_name + "(";
                if (clickhouse_transform_name->argument)
                {
                    full_argument += std::to_string(*clickhouse_transform_name->argument) +  ", ";
                }
                full_argument += quoted_column_name;
                if (clickhouse_transform_name->time_zone)
                    full_argument += ", '" + *clickhouse_transform_name->time_zone + "'";
                full_argument += ")";
            }
            else
            {
                full_argument = quoted_column_name;
            }
            if (direction == 1)
                order_by_str += fmt::format("{} ASC,", full_argument);
            else
                order_by_str += fmt::format("{} DESC,", full_argument);
        }
        break;
    }
    /// The no-op order 0 stands for an unsorted table and does not have to be listed.
    if (strict && !found_sort_order && sort_order_id != 0)
        throw Exception(ErrorCodes::BAD_ARGUMENTS,
            "The default sort order {} of the Iceberg table is not among its sort orders", sort_order_id);
    if (order_by_str.empty())
        return KeyDescription{};
    order_by_str.pop_back();
    return KeyDescription::parse(order_by_str, column_description, {}, local_context, true);
}

KeyDescription getSortingKeyDescriptionFromMetadata(Poco::JSON::Object::Ptr metadata_object, const NamesAndTypesList & ch_schema, ContextPtr local_context)
{
    return parseSortingKeyDescription(metadata_object, ch_schema, local_context, /* strict */ false, /* nulls_first */ nullptr);
}

KeyDescription getStrictSortingKeyDescriptionFromMetadata(
    Poco::JSON::Object::Ptr metadata_object,
    const NamesAndTypesList & ch_schema,
    ContextPtr local_context,
    std::vector<bool> & nulls_first)
{
    nulls_first.clear();
    return parseSortingKeyDescription(metadata_object, ch_schema, local_context, /* strict */ true, &nulls_first);
}

/// Format a multi-argument partition field for display in Iceberg/Spark style, e.g. "bucket(16, a, b)".
static String formatPartitionFieldDisplayMultiArg(const String & iceberg_transform_name, const std::vector<String> & column_names)
{
    std::string name = Poco::toLower(iceberg_transform_name);
    String columns_joined = fmt::format("{}", fmt::join(column_names, ", "));

    if (name.starts_with("bucket") && name.back() == ']')
    {
        auto p = name.find('[');
        if (p != std::string::npos)
            return "bucket(" + name.substr(p + 1, name.size() - p - 2) + ", " + columns_joined + ")";
    }
    if (name.starts_with("truncate") && name.back() == ']')
    {
        auto p = name.find('[');
        if (p != std::string::npos)
            return "truncate(" + name.substr(p + 1, name.size() - p - 2) + ", " + columns_joined + ")";
    }
    /// Fallback for unknown multi-arg transforms: show as transform(col1, col2, ...)
    return name + "(" + columns_joined + ")";
}

/// Format one partition field for display in Iceberg/Spark style, e.g. "day(ts)" or "bucket(16, id)".
static String formatPartitionFieldDisplay(const String & iceberg_transform_name, const String & column_name)
{
    std::string name = Poco::toLower(iceberg_transform_name);
    if (name == "identity")
        return column_name;
    if (name == "year" || name == "years")
        return "year(" + column_name + ")";
    if (name == "month" || name == "months")
        return "month(" + column_name + ")";
    if (name == "day" || name == "date" || name == "days" || name == "dates")
        return "day(" + column_name + ")";
    if (name == "hour" || name == "hours")
        return "hour(" + column_name + ")";
    if (name.starts_with("truncate") && name.back() == ']')
    {
        auto p = name.find('[');
        if (p != std::string::npos)
            return "truncate(" + name.substr(p + 1, name.size() - p - 2) + ", " + column_name + ")";
    }
    if (name.starts_with("bucket") && name.back() == ']')
    {
        auto p = name.find('[');
        if (p != std::string::npos)
            return "bucket(" + name.substr(p + 1, name.size() - p - 2) + ", " + column_name + ")";
    }
    return column_name;
}

std::optional<String> getPartitionKeyStringFromMetadata(Poco::JSON::Object::Ptr metadata_object, const NamesAndTypesList & /* ch_schema */, ContextPtr /* local_context */)
{
    if (!metadata_object->has(f_partition_specs) || !metadata_object->has(f_default_spec_id))
        return std::nullopt;
    auto partition_spec_id = metadata_object->getValue<Int64>(f_default_spec_id);
    Poco::JSON::Array::Ptr partition_specs = metadata_object->getArray(f_partition_specs);
    std::unordered_map<Int64, String> source_id_to_column_name;
    auto [schema, current_schema_id] = parseTableSchemaV2Method(metadata_object);
    auto mapper = createColumnMapper(schema)->getStorageColumnEncoding();
    for (const auto & [col_name, source_id] : mapper)
        source_id_to_column_name[source_id] = col_name;

    Poco::JSON::Object::Ptr partition_spec;
    for (size_t i = 0; i < partition_specs->size(); ++i)
    {
        auto spec = partition_specs->getObject(static_cast<UInt32>(i));
        if (spec->getValue<Int64>(f_spec_id) == partition_spec_id)
        {
            partition_spec = spec;
            break;
        }
    }
    if (!partition_spec || !partition_spec->has(f_fields))
        return std::nullopt;
    auto fields = partition_spec->getArray(f_fields);
    if (fields->size() == 0)
        return std::nullopt;

    std::vector<String> part_exprs;
    for (UInt32 i = 0; i < fields->size(); ++i)
    {
        auto field = fields->getObject(i);
        auto iceberg_transform_name = field->getValue<String>(f_transform);

        /// Iceberg V3 multi-argument transform: `source-ids` is an array of column IDs.
        if (field->has(f_source_ids))
        {
            auto source_ids_array = field->getArray(f_source_ids);
            std::vector<String> column_names;
            for (UInt32 idx = 0; idx < source_ids_array->size(); ++idx)
            {
                auto sid = source_ids_array->getElement<Int64>(idx);
                auto it = source_id_to_column_name.find(sid);
                if (it == source_id_to_column_name.end())
                    return std::nullopt;
                column_names.push_back(it->second);
            }
            part_exprs.push_back(formatPartitionFieldDisplayMultiArg(iceberg_transform_name, column_names));
            continue;
        }

        if (!field->has(f_source_id))
            return std::nullopt;
        auto source_id = field->getValue<Int64>(f_source_id);
        auto it = source_id_to_column_name.find(source_id);
        if (it == source_id_to_column_name.end())
            return std::nullopt;
        String column_name = it->second;
        part_exprs.push_back(formatPartitionFieldDisplay(iceberg_transform_name, column_name));
    }
    String result;
    for (size_t i = 0; i < part_exprs.size(); ++i)
    {
        if (i != 0)
            result += ", ";
        result += part_exprs[i];
    }
    return result;
}

std::optional<String> getSortingKeyDisplayStringFromMetadata(Poco::JSON::Object::Ptr metadata_object, const NamesAndTypesList & /* ch_schema */)
{
    if (!metadata_object->has(f_sort_orders) || !metadata_object->has(f_default_sort_order_id))
        return std::nullopt;
    auto sort_order_id = metadata_object->getValue<Int64>(f_default_sort_order_id);
    Poco::JSON::Array::Ptr sort_orders = metadata_object->getArray(f_sort_orders);
    std::unordered_map<Int64, String> source_id_to_column_name;
    auto [schema, current_schema_id] = parseTableSchemaV2Method(metadata_object);
    auto mapper = createColumnMapper(schema)->getStorageColumnEncoding();
    for (const auto & [col_name, source_id] : mapper)
        source_id_to_column_name[source_id] = col_name;

    for (UInt32 i = 0; i < sort_orders->size(); ++i)
    {
        auto sort_order = sort_orders->getObject(i);
        if (sort_order->getValue<Int64>(f_order_id) != sort_order_id)
            continue;
        auto sort_fields = sort_order->getArray(f_fields);
        String result;
        for (UInt32 j = 0; j < sort_fields->size(); ++j)
        {
            auto field = sort_fields->getObject(j);
            auto iceberg_transform_name = field->getValue<String>(f_transform);
            String direction = field->getValue<String>(f_direction) == "asc" ? " asc" : " desc";
            String expr;

            /// Iceberg V3 multi-argument transform
            if (field->has(f_source_ids))
            {
                auto source_ids_array = field->getArray(f_source_ids);
                std::vector<String> column_names;
                for (UInt32 idx = 0; idx < source_ids_array->size(); ++idx)
                {
                    auto sid = source_ids_array->getElement<Int64>(idx);
                    auto it = source_id_to_column_name.find(sid);
                    if (it == source_id_to_column_name.end())
                        return std::nullopt;
                    column_names.push_back(it->second);
                }
                expr = formatPartitionFieldDisplayMultiArg(iceberg_transform_name, column_names);
            }
            else if (field->has(f_source_id))
            {
                auto source_id = field->getValue<Int64>(f_source_id);
                auto it = source_id_to_column_name.find(source_id);
                if (it == source_id_to_column_name.end())
                    return std::nullopt;
                expr = formatPartitionFieldDisplay(iceberg_transform_name, it->second);
            }
            else
            {
                return std::nullopt;
            }

            if (!result.empty())
                result += ", ";
            result += expr + direction;
        }
        return result.empty() ? std::nullopt : std::optional<String>(result);
    }
    return std::nullopt;
}

/// Returns `std::nullopt` when the field cannot be represented in `CREATE TABLE`, and an empty string for a `void` field.
static std::optional<String> formatIcebergTransformExpression(
    Poco::JSON::Object::Ptr field, const std::unordered_map<Int32, String> & source_id_to_column_name)
{
    const auto transform = parseTransformAndArgument(field->getValue<String>(f_transform), /* time_zone */ "");
    if (!transform)
        return std::nullopt;

    if (transform->transform_name == "tuple")
        return String{};

    const auto it = source_id_to_column_name.find(field->getValue<Int32>(f_source_id));
    if (it == source_id_to_column_name.end())
        return std::nullopt;

    auto column_name = backQuoteIfNeed(it->second);
    if (transform->transform_name == "identity")
        return column_name;
    if (transform->argument)
        return fmt::format("{}({}, {})", transform->transform_name, *transform->argument, column_name);
    return fmt::format("{}({})", transform->transform_name, column_name);
}

std::tuple<ASTPtr, ASTPtr, String> getPartitionAndSortingKeyASTsFromMetadata(const Poco::JSON::Object::Ptr & metadata_object)
{
    const auto schema = metadata_object->has(f_schemas) && metadata_object->has(f_current_schema_id)
        ? parseTableSchemaV2Method(metadata_object).first
        : parseTableSchemaV1Method(metadata_object).first;

    std::unordered_map<Int32, String> source_id_to_column_name;
    const auto schema_fields = schema->getArray(f_fields);
    for (UInt32 i = 0; i < schema_fields->size(); ++i)
    {
        const auto field = schema_fields->getObject(i);
        source_id_to_column_name[field->getValue<Int32>(f_id)] = field->getValue<String>(f_name);
    }

    Poco::JSON::Array::Ptr partition_fields;
    if (metadata_object->has(f_partition_specs))
    {
        const auto default_spec_id = metadata_object->getValue<Int64>(f_default_spec_id);
        const auto partition_specs = metadata_object->getArray(f_partition_specs);
        for (UInt32 i = 0; i < partition_specs->size(); ++i)
        {
            const auto partition_spec = partition_specs->getObject(i);
            if (partition_spec->getValue<Int64>(f_spec_id) == default_spec_id)
            {
                partition_fields = partition_spec->getArray(f_fields);
                break;
            }
        }
    }
    else if (metadata_object->has(f_partition_spec))
    {
        partition_fields = metadata_object->getArray(f_partition_spec);
    }

    String unsupported_properties;
    ASTPtr partition_by;
    if (partition_fields)
    {
        /// `PARTITION BY` is omitted entirely if any field cannot be represented.
        bool representable = true;
        std::vector<String> expressions;
        for (UInt32 i = 0; representable && i < partition_fields->size(); ++i)
        {
            auto expression = formatIcebergTransformExpression(partition_fields->getObject(i), source_id_to_column_name);
            if (!expression)
                representable = false;
            else if (!expression->empty())
                expressions.push_back(std::move(*expression));
        }

        if (!representable)
            unsupported_properties = "PARTITION BY";

        if (representable && !expressions.empty())
        {
            String partition_by_str = fmt::format("{}", fmt::join(expressions, ", "));
            if (expressions.size() > 1)
                partition_by_str = "(" + partition_by_str + ")";
            ParserExpression parser;
            partition_by = parseQuery(parser, partition_by_str, 0, DBMS_DEFAULT_MAX_PARSER_DEPTH, DBMS_DEFAULT_MAX_PARSER_BACKTRACKS);
        }
    }

    ASTPtr order_by;
    if (metadata_object->has(f_sort_orders))
    {
        const auto default_sort_order_id = metadata_object->getValue<Int64>(f_default_sort_order_id);
        const auto sort_orders = metadata_object->getArray(f_sort_orders);
        for (UInt32 i = 0; i < sort_orders->size(); ++i)
        {
            const auto sort_order = sort_orders->getObject(i);
            if (sort_order->getValue<Int64>(f_order_id) != default_sort_order_id)
                continue;

            /// `ORDER BY` is omitted entirely if any field cannot be represented. Table `ORDER BY` has no
            /// `NULLS FIRST/LAST`, and `CREATE TABLE` writes `nulls-first`, so any other null order is unrepresentable.
            bool representable = true;
            std::vector<String> expressions;
            const auto sort_fields = sort_order->getArray(f_fields);
            for (UInt32 field_index = 0; representable && field_index < sort_fields->size(); ++field_index)
            {
                const auto sort_field = sort_fields->getObject(field_index);
                auto expression = formatIcebergTransformExpression(sort_field, source_id_to_column_name);
                if (!expression || Poco::toLower(sort_field->getValue<String>("null-order")) != "nulls-first")
                {
                    representable = false;
                    continue;
                }
                if (expression->empty())
                    continue;
                if (Poco::toLower(sort_field->getValue<String>(f_direction)) == "desc")
                    *expression += " DESC";
                expressions.push_back(std::move(*expression));
            }

            if (!representable)
            {
                if (!unsupported_properties.empty())
                    unsupported_properties += ", ";
                unsupported_properties += "ORDER BY";
            }

            if (representable && !expressions.empty())
            {
                String order_by_str = fmt::format("{}", fmt::join(expressions, ", "));
                if (expressions.size() > 1)
                    order_by_str = "(" + order_by_str + ")";
                ParserStorageOrderByClause parser(/*allow_order_=*/ true);
                order_by = parseQuery(parser, order_by_str, 0, DBMS_DEFAULT_MAX_PARSER_DEPTH, DBMS_DEFAULT_MAX_PARSER_BACKTRACKS);
            }
            break;
        }
    }

    return {partition_by, order_by, unsupported_properties};
}

DataTypePtr getFunctionResultType(const String & iceberg_transform_name, DataTypePtr source_type)
{
    if (iceberg_transform_name.starts_with("identity") || iceberg_transform_name.starts_with("truncate"))
        return source_type;
    if (iceberg_transform_name.starts_with("year"))
        return std::make_shared<DataTypeUInt16>();
    if (iceberg_transform_name.starts_with("month") || iceberg_transform_name.starts_with("day") || iceberg_transform_name.starts_with("hour"))
        return std::make_shared<DataTypeUInt32>();
    return std::make_shared<DataTypeInt32>();
}

void sortBlockByKeyDescription(Block & block, const KeyDescription & sort_description, ContextPtr context)
{
    std::vector<String> initial_column_names;
    std::unordered_set<String> initial_column_names_set;
    for (const auto & column_name : block.getNames())
    {
        initial_column_names.push_back(column_name);
        initial_column_names_set.insert(column_name);
    }
    ASTPtr combined_expr_list = sort_description.expression_list_ast;

    auto syntax_result = TreeRewriter(context).analyze(combined_expr_list, block.getNamesAndTypesList());
    auto analyzer = ExpressionAnalyzer(combined_expr_list, syntax_result, context).getActions(false);
    analyzer->execute(block);

    ColumnsWithTypeAndName reordered_columns;
    for (const auto & column_name : initial_column_names)
        reordered_columns.push_back(block.getByName(column_name));
    for (size_t i = 0; i < block.columns(); ++i)
        if (!initial_column_names_set.contains(block.getNames()[i]))
            reordered_columns.push_back(block.getColumnsWithTypeAndName()[i]);

    block = Block(reordered_columns);
    SortDescription result_sort_description;
    for (size_t i = 0; i < sort_description.column_names.size(); ++i)
    {
        if (sort_description.reverse_flags.empty() || !sort_description.reverse_flags[i])
            result_sort_description.push_back(SortColumnDescription(sort_description.column_names[i]));
        else
            result_sort_description.push_back(SortColumnDescription(sort_description.column_names[i], -1));
    }
    sortBlock(block, result_sort_description);
}

void forEachAvroEntry(
    const String & filename,
    ObjectStoragePtr object_storage,
    ContextPtr context,
    const String & logger_name,
    std::function<void(const avro::GenericDatum &)> callback)
{
    RelativePathWithMetadata relative_path_with_metadata(filename);
    auto manifest_list_buf = createReadBuffer(relative_path_with_metadata, object_storage, context, getLogger(logger_name));

    auto input_stream = std::make_unique<AvroInputStreamReadBufferAdapter>(*manifest_list_buf);
    auto reader_base = std::make_unique<avro::DataFileReaderBase>(std::move(input_stream), MAX_AVRO_SCHEMA_DEPTH);
    avro::DataFileReader<avro::GenericDatum> reader(std::move(reader_base));

    if (reader.readerSchema().root()->type() != avro::AVRO_RECORD)
        throw Exception(
            ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION,
            "Avro file {} has root schema type {}, but Iceberg manifest-list entries must be records",
            filename,
            static_cast<int>(reader.readerSchema().root()->type()));

    avro::GenericDatum datum(reader.readerSchema());
    while (reader.read(datum))
        callback(datum);
}

PartitionColumnValues getIdentityPartitionColumnValues(
    const ProcessedManifestFileEntry & manifest_file_entry,
    const IcebergSchemaProcessor & schema_processor,
    std::optional<Int32> target_schema_id)
{
    const auto & partition_key_value = manifest_file_entry.parsed_entry->partition_key_value;
    if (partition_key_value.empty())
        return {};

    PartitionColumnValues result;
    for (const auto & partition_field : *manifest_file_entry.common_partition_specification)
    {
        if (Poco::toLower(partition_field.transform_name) != "identity")
            continue;

        if (partition_field.source_ids.empty())
            continue;

        if (partition_field.tuple_index < 0 || static_cast<size_t>(partition_field.tuple_index) >= partition_key_value.size())
            continue;

        const Int32 source_id = partition_field.source_ids[0];
        const auto name_and_type
            = schema_processor.tryGetFieldCharacteristics(manifest_file_entry.resolved_schema_id, source_id);
        if (!name_and_type.has_value())
            continue;

        std::optional<NameAndTypePair> target_name_and_type;
        if (target_schema_id.has_value())
        {
            target_name_and_type = schema_processor.tryGetFieldCharacteristics(*target_schema_id, source_id);
            if (!target_name_and_type.has_value())
                continue;
        }

        const Field & raw_value = partition_key_value[partition_field.tuple_index];
        /// Avro has no `timestamp-nanos` logical type, so `timestamp_ns` / `timestamptz_ns` (and
        /// similarly `Time64`) identity partition values arrive as a raw Int64 of ticks at the
        /// column's scale. `convertFieldToType` would treat that integer as whole seconds and
        /// overflow while rescaling, so wrap the ticks directly instead (mirrors the pruning path).
        auto convert_or_skip = [&](const Field & src, const IDataType & dst_type, Field & out) -> bool
        {
            if (target_schema_id.has_value())
            {
                if (src.isNull())
                {
                    out = Field();
                    return true;
                }
                out = convertFieldToType(src, dst_type);
                return !out.isNull();
            }
            out = convertFieldToTypeOrThrow(src, dst_type);
            return true;
        };

        Field value;
        if (!raw_value.isNull() && raw_value.getType() == Field::Types::Int64)
        {
            auto target_type = removeNullable(name_and_type->type);
            WhichDataType which(target_type);
            if (which.isDateTime64())
                value = DecimalField<DateTime64>(DateTime64(raw_value.safeGet<Int64>()), getDecimalScale(*target_type));
            else if (which.isTime64())
                value = DecimalField<Time64>(Time64(raw_value.safeGet<Int64>()), getDecimalScale(*target_type));
            else if (!convert_or_skip(raw_value, *name_and_type->type, value))
                continue;
        }
        else if (!convert_or_skip(raw_value, *name_and_type->type, value))
        {
            continue;
        }
        if (target_name_and_type.has_value())
        {
            if (!value.isNull() && !name_and_type->type->equals(*target_name_and_type->type))
            {
                Field target_value;
                if (!convert_or_skip(value, *target_name_and_type->type, target_value))
                    continue;
                value = std::move(target_value);
            }
            result.emplace_back(target_name_and_type->name, std::move(value));
        }
        else
        {
            result.emplace_back(name_and_type->name, std::move(value));
        }
    }

    return result;
}

std::unordered_map<Int64, String> collectIcebergTypesByFieldId(Poco::JSON::Array::Ptr schema_fields)
{
    std::unordered_map<Int64, String> result;

    std::function<void(Poco::JSON::Object::Ptr, const String &)> collect_types;
    collect_types = [&](Poco::JSON::Object::Ptr field, const String & prefix)
    {
        String name = prefix.empty() ? field->getValue<String>(Iceberg::f_name) : prefix + "." + field->getValue<String>(Iceberg::f_name);
        Int64 id = field->getValue<Int64>(Iceberg::f_id);
        auto type_var = field->get(Iceberg::f_type);
        if (type_var.isString())
        {
            result[id] = type_var.extract<String>();
        }
        else if (type_var.isStruct())
        {
            auto type_obj = type_var.extract<Poco::JSON::Object::Ptr>();
            String kind = type_obj->getValue<String>(Iceberg::f_type);
            if (kind == "struct")
            {
                for (const auto & nested : *type_obj->getArray(Iceberg::f_fields))
                    collect_types(nested.extract<Poco::JSON::Object::Ptr>(), name);
            }
        }
    };
    for (const auto & field_var : *schema_fields)
        collect_types(field_var.extract<Poco::JSON::Object::Ptr>(), "");

    return result;
}

String getCurrentManifestListPath(const Poco::JSON::Object::Ptr & metadata)
{
    if (!metadata->has(Iceberg::f_current_snapshot_id) || metadata->isNull(Iceberg::f_current_snapshot_id))
        return {};

    Int64 current_snapshot_id = metadata->getValue<Int64>(Iceberg::f_current_snapshot_id);
    if (current_snapshot_id < 0)
        return {};

    for (const auto & snapshot_var : *metadata->getArray(Iceberg::f_snapshots))
    {
        auto snapshot = snapshot_var.extract<Poco::JSON::Object::Ptr>();
        if (snapshot->getValue<Int64>(Iceberg::f_metadata_snapshot_id) == current_snapshot_id)
            return snapshot->getValue<String>(Iceberg::f_manifest_list);
    }
    return {};
}

}

#endif
