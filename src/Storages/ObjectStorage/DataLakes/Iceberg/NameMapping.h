#pragma once

#include <Core/Types.h>
#include <Formats/FormatFilterInfo.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Constant.h>

#include <Poco/Dynamic/Var.h>
#include <Poco/JSON/Array.h>
#include <Poco/JSON/Object.h>

#include <mutex>
#include <optional>

namespace DB::Iceberg
{

/// Name mapping of a type, mirroring `MappingUtil.create` of iceberg-java: structs map their fields,
/// lists map `element`, maps map `key` and `value`. Returns nullptr for a primitive type.
Poco::JSON::Array::Ptr buildNameMappingOfType(const Poco::Dynamic::Var & type_var);

/// Name mapping of the top-level columns of a schema, as the JSON string stored in the table property.
String buildNameMapping(const Poco::JSON::Array::Ptr & schema_fields);

/// Brings an existing name mapping up to date with a schema, like `MappingUtil.update` of iceberg-java:
/// fields that the mapping does not know are added, and the current name of a field is added to the
/// names it already has. Existing names are kept, since data files written before a rename still use
/// them. Returns the new value of the property, or nullopt if the mapping is already up to date.
std::optional<String> mergeSchemaIntoNameMapping(const String & existing_mapping, const Poco::JSON::Array::Ptr & schema_fields);

/// Keeps the name mapping property of the table metadata current after a schema change.
/// A table without the property is left without it: having one is the choice of the user or of `add_files`.
/// Returns the new value of the property if it was changed; `metadata` is updated too.
std::optional<String> updateNameMappingProperty(const Poco::JSON::Object::Ptr & metadata, const Poco::JSON::Array::Ptr & schema_fields);

/// Parses the value of the name mapping property. Throws on a malformed value.
NameMappingPtr parseNameMapping(const String & name_mapping_json);

/// The name mapping of one version of the table metadata. A query takes it from the metadata it reads, not from
/// the table, so that concurrent queries of other versions do not change it. The value is parsed once, when a column
/// mapper of a Parquet read is made: a malformed value fails the Parquet reads of the table (like in iceberg-java,
/// which applies the mapping to every file it reads), but not the listing of its files or reads of other formats.
class MetadataNameMapping
{
public:
    explicit MetadataNameMapping(String json_) : json(std::move(json_)) {}

    /// Throws on a malformed value.
    NameMappingPtr get() const;

    /// The value of the property, sent to the replicas of a cluster function.
    const String & getJSON() const { return json; }

private:
    const String json;
    mutable std::once_flag parse_once;
    mutable NameMappingPtr parsed;
};

using MetadataNameMappingPtr = std::shared_ptr<const MetadataNameMapping>;

/// The name mapping (`schema.name-mapping.default`) of the table metadata, or nullptr if it has none.
MetadataNameMappingPtr getMetadataNameMapping(const Poco::JSON::Object::Ptr & metadata_object);

}
