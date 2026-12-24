#pragma once

#include <Interpreters/Context_fwd.h>
#include "config.h"
#include <optional>
#include <string>
#include <tuple>
#include <Storages/ObjectStorage/DataLakes/Iceberg/FileNamesGenerator.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/PersistentTableComponents.h>

#include <Columns/IColumn.h>
#include <Core/SortDescription.h>
#include <Storages/KeyDescription.h>
#include <Poco/JSON/Array.h>
#include <Poco/JSON/Object.h>
#include <Poco/JSON/Parser.h>

#include <Disks/DiskObjectStorage/ObjectStorages/IObjectStorage.h>
#include <DataTypes/IDataType_fwd.h>

namespace DB::Iceberg
{

/// Maps a ClickHouse type to an Iceberg JSON type. `timestamp_ns` / `timestamptz_ns`
/// require `format_version` >= 3; lower versions throw instead of writing v3 types
/// into v1/v2 metadata.
std::pair<Poco::Dynamic::Var, bool> getIcebergType(DataTypePtr type, Int32 & iter, UInt64 format_version);

/// Whether two Iceberg type descriptors denote the same type, ignoring the ids of nested fields.
/// With `annotated_type`, of which `new_type` must be the Iceberg type, a nested field that is optional in `old_type` also
/// matches a required one in `new_type` when it still reads as its type in `annotated_type`: a struct, list or map,
/// or a type that can't be inside `Nullable`.
bool icebergTypesEqualIgnoringIds(Poco::Dynamic::Var old_type, Poco::Dynamic::Var new_type, const DataTypePtr & annotated_type = nullptr);

/// Whether a ClickHouse type annotation of type `annotated_type` is valid for a field of Iceberg type `iceberg_type`:
/// ClickHouse writes that Iceberg type for it, though a field that still reads as the annotated type may be optional.
bool clickHouseTypeAnnotationFitsField(const DataTypePtr & annotated_type, const Poco::Dynamic::Var & iceberg_type, bool required);

}

#if USE_AVRO

#include <IO/CompressedReadBufferWrapper.h>
#include <IO/CompressionMethod.h>
#include <Storages/ColumnsDescription.h>
#include <unordered_map>
#include <Storages/ObjectStorage/DataLakes/Iceberg/ManifestFile.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/SchemaProcessor.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Snapshot.h>

namespace avro
{
class GenericDatum;
}

namespace DB
{
struct StorageID;
}

namespace DataLake
{
class ICatalog;
}

namespace DB::Iceberg
{

Iceberg::MetadataFileWithInfo getMetadataFileAndVersion(const std::string & path);

void writeMessageToFile(
    const String & data,
    const String & filename,
    DB::ObjectStoragePtr object_storage,
    DB::ContextPtr context,
    const std::string & write_if_none_match,
    const std::string & write_if_match = "",
    DB::CompressionMethod compression_method = DB::CompressionMethod::None);

enum class MetadataCommitResult : uint8_t
{
    Committed,
    /// The metadata file already existed, so nothing was written.
    Conflict,
    /// Writing the metadata file failed, and it is unknown whether the file was created.
    Unknown,
};

/// Tries to write metadata file and version hint file. Uses If-None-Match header to avoid overwriting existing files.
/// Will try to write hint multiple times, but will not report failure to write hint.
/// Throws if checking whether the metadata file exists fails, since nothing has been written then.
MetadataCommitResult tryWriteMetadataFileAndVersionHint(
    const IcebergPathResolver & resolver,
    const DB::GeneratedMetadataFileWithInfo & metadata_file_info,
    const std::string & metadata_file_content,
    const IcebergPathFromMetadata & version_hint_path,
    DB::ObjectStoragePtr object_storage,
    DB::ContextPtr context,
    bool try_write_version_hint,
    bool * version_hint_names_metadata_file = nullptr);

/// Same as `tryWriteMetadataFileAndVersionHint`, returns false unless the result is `Committed`.
bool writeMetadataFileAndVersionHint(
    const IcebergPathResolver & resolver,
    const DB::GeneratedMetadataFileWithInfo & metadata_file_info,
    const std::string & metadata_file_content,
    const IcebergPathFromMetadata & version_hint_path,
    DB::ObjectStoragePtr object_storage,
    DB::ContextPtr context,
    bool try_write_version_hint,
    bool * version_hint_names_metadata_file = nullptr);

struct TransformAndArgument
{
    String transform_name;
    std::optional<size_t> argument;
    /// When Iceberg table is partitioned by time, splitting by partitions can be made using different timezone
    /// (UTC in most cases). This timezone can be set with setting `iceberg_partition_timezone`, value is in this member.
    /// When Iceberg partition condition converted to ClickHouse function in `parseTransformAndArgument` method
    /// `time_zone` added as second argument to functions like `toRelativeDayNum`, `toYearNumSinceEpoch`, etc.
    std::optional<String> time_zone;
};

std::optional<TransformAndArgument> parseTransformAndArgument(const String & transform_name_src, const String & time_zone);

CompressionMethod getCompressionMethodFromMetadataFile(const String & path);

Poco::JSON::Object::Ptr getMetadataJSONObject(
    const String & metadata_file_path,
    ObjectStoragePtr object_storage,
    IcebergMetadataFilesCachePtr metadata_cache,
    const ContextPtr & local_context,
    LoggerPtr log,
    CompressionMethod compression_method,
    const std::optional<String> & table_uuid);

String readMetadataJSONString(
    const String & metadata_file_path,
    ObjectStoragePtr object_storage,
    bool use_metadata_cache,
    const ContextPtr & local_context,
    LoggerPtr log,
    CompressionMethod compression_method);

Poco::JSON::Object::Ptr parseMetadataJSONString(const String & metadata_json_str);

Poco::JSON::Object::Ptr deepCopy(const Poco::JSON::Object::Ptr & object);


/// Throws if `type` contains `Nothing` at any depth (the Iceberg `unknown` type) and
/// `format_version` is below 3, the first format version that defines `unknown`.
void checkUnknownTypeAllowed(const String & column_name, const DataTypePtr & type, Int64 format_version);

/// Table property `clickhouse.type.<field-id>.<schema-id>` records a type Iceberg cannot express for the field,
/// effective from that schema id until the next property of the field. An empty value records no type.
String getClickHouseTypePropertyKey(Int32 field_id, Int32 schema_id);

/// The annotations in effect for schema `schema_id`: per field, the property with the greatest schema id not above it.
ClickHouseTypeAnnotations getClickHouseTypeAnnotations(const Poco::JSON::Object::Ptr & metadata_object, Int32 schema_id);

/// Records `annotation` (empty for none) for `field_id` from schema `schema_id` on. The property is removed
/// when the field inherits the same annotation from a lower schema id.
void setClickHouseTypeAnnotation(Poco::JSON::Object::Ptr metadata_object, Int32 field_id, Int32 schema_id, const String & annotation);

/// Registers every schema of the table metadata with the ClickHouse type annotations in effect for it.
void addIcebergTableSchemasFromMetadata(
    const Poco::JSON::Object::Ptr & metadata_object, IcebergSchemaProcessor & schema_processor, ContextPtr context);

Poco::Dynamic::Var getAvroType(DataTypePtr type, Int32 field_id);
Poco::Dynamic::Var getAvroLogicalType(DataTypePtr type);

/// Converts a ClickHouse PARTITION BY AST into the corresponding Iceberg partition-spec JSON object.
/// column_name_to_source_id maps each column name to the Iceberg field-id from the table schema.
/// The returned Int32 is the last partition-field-id allocated (useful for tracking the id counter).
/// Throws if the AST contains expressions that cannot be represented as Iceberg transforms.
std::pair<Poco::JSON::Object::Ptr, Int32> getPartitionSpec(
    ASTPtr partition_by,
    const std::unordered_map<String, Int32> & column_name_to_source_id);

/// Spec: https://iceberg.apache.org/spec/?h=metadata.json#table-metadata-fields
std::pair<Poco::JSON::Object::Ptr, String> createEmptyMetadataFile(
    String path_location,
    const ColumnsDescription & columns,
    ASTPtr partition_by,
    ASTPtr order_by,
    ContextPtr context,
    UInt64 format_version = 2,
    bool is_catalog_table = false);

/// The table's `allow_aggregate_function_states_in_open_formats`. A table function or a `DataLakeCatalog` table has none
/// and takes the query's (`context`).
bool getTableAllowAggregateFunctionStates(const DataLakeStorageSettings & data_lake_settings, const ContextPtr & context);

MetadataFileWithInfo getLatestOrExplicitMetadataFileAndVersion(
    const ObjectStoragePtr & object_storage,
    const String & table_path,
    const DataLakeStorageSettings & data_lake_settings,
    IcebergMetadataFilesCachePtr metadata_cache,
    const ContextPtr & local_context,
    Poco::Logger * log,
    const std::optional<String> & table_uuid,
    CompressionMethod known_compression_method,
    bool force_fetch_latest_metadata = true,
    bool ignore_explicit_metadata_file_path = false);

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
    bool ignore_explicit_metadata_file_path = true);

/// The highest version among the metadata files in the `metadata` directory of the table,
/// regardless of the version hint, the metadata cache, and which file is current.
/// Returns `std::nullopt` if the directory has no metadata files.
std::optional<Int32> getMaxMetadataFileVersionInDirectory(const ObjectStoragePtr & object_storage, const String & table_path);

/// The current metadata a writer builds its commit on.
struct LatestMetadata
{
    /// The new metadata file gets version `version + 1`.
    Int32 version;
    Poco::JSON::Object::Ptr object;
    /// The catalog's metadata location the commit is based on; empty without a catalog.
    String catalog_metadata_location;
    /// The same location exactly as the catalog reports it, which is what `updateMetadataIfCurrent` compares.
    String raw_catalog_metadata_location;
    /// The storage path of the metadata file `object` was read from.
    String path;
};

/// The storage-relative metadata location the catalog currently names for the table.
String getCatalogMetadataLocation(const DataLake::ICatalog & catalog, const StorageID & storage_id, ContextPtr context);

/// With a catalog, reads the metadata the catalog names, and picks a version above every metadata file in the
/// directory, so the new file never reuses the name of a file left by a commit that failed to update the catalog.
/// Without a catalog, reads the latest metadata in storage.
LatestMetadata readLatestMetadata(
    const PersistentTableComponents & persistent_table_components,
    ObjectStoragePtr object_storage,
    const DataLakeStorageSettings & data_lake_settings,
    ContextPtr context,
    const std::shared_ptr<DataLake::ICatalog> & catalog,
    const StorageID & storage_id,
    LoggerPtr log);

std::pair<Poco::JSON::Object::Ptr, Int32> parseTableSchemaV1Method(const Poco::JSON::Object::Ptr & metadata_object);
std::pair<Poco::JSON::Object::Ptr, Int32> parseTableSchemaV2Method(const Poco::JSON::Object::Ptr & metadata_object);
std::string normalizeUuid(const std::string & uuid);

DataTypePtr getFunctionResultType(const String & iceberg_transform_name, DataTypePtr source_type);

enum class FileCategory : uint8_t
{
    DATA_FILE,
    POSITION_DELETE_FILE,
    EQUALITY_DELETE_FILE,
    MANIFEST_FILE,
    MANIFEST_LIST,
    METADATA_JSON,
    STATISTICS_FILE,
};

FileCategory inspectFileCategory(const String & relative_path);

KeyDescription getSortingKeyDescriptionFromMetadata(
    Poco::JSON::Object::Ptr metadata_object, const NamesAndTypesList & ch_schema, ContextPtr local_context);

/// Same as `getSortingKeyDescriptionFromMetadata`, but for a caller that validates against the sort order.
/// A sort order that cannot be represented as a ClickHouse key (a multi-argument transform, a transform with no ClickHouse
/// equivalent, an unknown source column, ...) throws `BAD_ARGUMENTS` instead of being dropped or truncated, so the
/// returned key always has exactly one element per field of the default sort order.
/// `nulls_first` receives, for every element, whether the `null-order` of the Iceberg field is `nulls-first`.
KeyDescription getStrictSortingKeyDescriptionFromMetadata(
    Poco::JSON::Object::Ptr metadata_object,
    const NamesAndTypesList & ch_schema,
    ContextPtr local_context,
    std::vector<bool> & nulls_first);
/// Returns Iceberg/Spark-style display string for sort order, e.g. "id desc, hour(ts) asc".
std::optional<String> getSortingKeyDisplayStringFromMetadata(
    Poco::JSON::Object::Ptr metadata_object, const NamesAndTypesList & ch_schema);
std::optional<String> getPartitionKeyStringFromMetadata(
    Poco::JSON::Object::Ptr metadata_object, const NamesAndTypesList & ch_schema, ContextPtr local_context);

std::tuple<ASTPtr, ASTPtr, String> getPartitionAndSortingKeyASTsFromMetadata(const Poco::JSON::Object::Ptr & metadata_object);
void sortBlockByKeyDescription(Block & block, const KeyDescription & sort_description, ContextPtr context);

void forEachAvroEntry(
    const String & filename,
    ObjectStoragePtr object_storage,
    ContextPtr context,
    const String & logger_name,
    std::function<void(const avro::GenericDatum &)> callback);

using PartitionColumnValues = std::vector<std::pair<String, DB::Field>>;

PartitionColumnValues getIdentityPartitionColumnValues(
    const ProcessedManifestFileEntry & manifest_file_entry,
    const IcebergSchemaProcessor & schema_processor,
    std::optional<Int32> target_schema_id = std::nullopt);

/// Walk a schema's fields array and return field-id -> raw Iceberg type string
/// (e.g. "date", "timestamptz") for every leaf field, including nested struct members.
std::unordered_map<Int64, String> collectIcebergTypesByFieldId(Poco::JSON::Array::Ptr schema_fields);

/// Returns the manifest-list path of the current snapshot, or empty string if no current snapshot.
String getCurrentManifestListPath(const Poco::JSON::Object::Ptr & metadata);
}

#endif
