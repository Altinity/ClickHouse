#include <Core/Settings.h>
#include <DataTypes/DataTypeAggregateFunction.h>
#include <DataTypes/transformTypesRecursively.h>
#include <Formats/ClickHouseTypeAnnotationUtils.h>
#include <IO/ReadBufferFromString.h>
#include <IO/ReadHelpers.h>
#include <Interpreters/Context.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/MetadataGenerator.h>

#include <climits>
#include <optional>
#include <Poco/JSON/Array.h>
#include <Poco/JSON/Object.h>
#include <Poco/JSON/Stringifier.h>
#include <Poco/JSON/Parser.h>

#include <Common/randomSeed.h>

#include <Storages/ObjectStorage/DataLakes/Iceberg/Constant.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/SchemaProcessor.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Utils.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergWrites.h>

#if USE_AVRO

namespace DB::ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int ICEBERG_SPECIFICATION_VIOLATION;
}

namespace DB::Setting
{
extern const SettingsBool allow_experimental_geo_types_in_iceberg;
}


namespace DB
{

namespace
{

/// Read a numeric `total-*` field from the parent snapshot's summary, returning std::nullopt when absent or null.
std::optional<Int64> readParentTotal(Poco::JSON::Object::Ptr parent_snapshot, const char * field_name)
{
    if (!parent_snapshot || !parent_snapshot->has(Iceberg::f_summary))
        return std::nullopt;
    auto parent_summary = parent_snapshot->getObject(Iceberg::f_summary);
    if (!parent_summary || !parent_summary->has(field_name) || parent_summary->isNull(field_name))
        return std::nullopt;
    return parse<Int64>(parent_summary->getValue<String>(field_name));
}

/// Write the standard `total-*` counters into `summary` by adding each per-field delta to the corresponding parent value.
void setSnapshotTotals(
    Poco::JSON::Object::Ptr summary,
    Poco::JSON::Object::Ptr parent_snapshot,
    Int64 added_records,
    Int64 added_files_size,
    Int64 added_data_files,
    Int64 added_delete_files,
    Int64 added_position_deletes,
    Int64 added_equality_deletes)
{
    /// Data totals (records, files size, data files) describe the whole table state.
    auto set_data_total = [&](const char * field_name, Int64 added)
    {
        /// No parent snapshot: this is the base snapshot, so its total is exactly what it adds.
        if (!parent_snapshot)
        {
            summary->set(field_name, std::to_string(added));
            return;
        }
        /// The parent omits this data total, so the new table-wide total cannot be derived: fail the rewrite instead of corrupting the summary.
        auto parent_value = readParentTotal(parent_snapshot, field_name);
        if (!parent_value.has_value())
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "Cannot derive Iceberg snapshot total '{}': the parent snapshot's summary omits it",
                field_name);
        summary->set(field_name, std::to_string(*parent_value + added));
    };
    /// Delete-family totals: a missing parent counter means "none", so treating it as 0 is safe.
    auto set_delete_total = [&](const char * field_name, Int64 added)
    {
        summary->set(field_name, std::to_string(readParentTotal(parent_snapshot, field_name).value_or(0) + added));
    };
    set_data_total(Iceberg::f_total_records, added_records);
    set_data_total(Iceberg::f_total_files_size, added_files_size);
    set_data_total(Iceberg::f_total_data_files, added_data_files);
    set_delete_total(Iceberg::f_total_delete_files, added_delete_files);
    set_delete_total(Iceberg::f_total_position_deletes, added_position_deletes);
    set_delete_total(Iceberg::f_total_equality_deletes, added_equality_deletes);
}

bool checkValidSchemaEvolution(Poco::Dynamic::Var old_type, Poco::Dynamic::Var new_type)
{
    if (old_type.isString() && new_type.isString() && old_type.extract<String>() == new_type.extract<String>())
        return true;

    if (new_type.isString() && new_type.extract<String>() == "long" &&
        old_type.isString() && (old_type.extract<String>() == "long" ||  old_type.extract<String>() == "int"))
    {
        return true;
    }

    if (new_type.isString() && new_type.extract<String>() == "double" &&
        old_type.isString() && (old_type.extract<String>() == "float" ||  old_type.extract<String>() == "double"))
    {
        return true;
    }

    if (old_type.isString() && new_type.isString())
    {
        auto old_str = old_type.extract<String>();
        auto new_str = new_type.extract<String>();
        if (old_str.starts_with("decimal(") && old_str.ends_with(')')
            && new_str.starts_with("decimal(") && new_str.ends_with(')'))
        {
            auto parse = [](const String & s) -> std::pair<size_t, size_t>
            {
                DB::ReadBufferFromString buf(std::string_view(s.begin() + 8, s.end() - 1));
                size_t p = 0, sc = 0;
                readIntText(p, buf);
                skipWhitespaceIfAny(buf);
                assertChar(',', buf);
                skipWhitespaceIfAny(buf);
                readIntText(sc, buf);
                return {p, sc};
            };
            auto [old_precision, old_scale] = parse(old_str);
            auto [new_precision, new_scale] = parse(new_str);
            if (old_precision <= new_precision && old_scale == new_scale)
                return true;
        }
    }

    if (!old_type.isString() && !new_type.isString())
    {
        auto old_complex_type = old_type.extract<Poco::JSON::Object::Ptr>();
        auto new_complex_type = new_type.extract<Poco::JSON::Object::Ptr>();

        if (old_complex_type && new_complex_type && old_complex_type->has("precision") && new_complex_type->has("precision") &&
            (old_complex_type->getValue<Int32>("precision") <= new_complex_type->getValue<Int32>("precision") &&
             old_complex_type->getValue<Int32>("scale") == new_complex_type->getValue<Int32>("scale")))
        {
            return true;
        }
    }

    return false;
}

/// The Iceberg spec marks `snapshots`, `metadata-log` and `snapshot-log` as optional, so table
/// metadata written by another engine may omit any of them - typically for a table that has never
/// been written to. Return the array, creating an empty one when the field is absent, so that
/// appending to it does not depend on whoever created the table.
Poco::JSON::Array::Ptr getOrCreateArray(Poco::JSON::Object::Ptr object, const char * field_name)
{
    auto array = object->getArray(field_name);
    if (array.isNull())
    {
        array = new Poco::JSON::Array;
        object->set(field_name, array);
    }
    return array;
}

/// Allocate the next schema id as max(existing schema ids) + 1 to avoid
/// collisions when current-schema-id is not the highest in the list.
Int32 getNextSchemaId(Poco::JSON::Object::Ptr metadata_object)
{
    Int32 max_id = 0;
    auto schemas = metadata_object->getArray(Iceberg::f_schemas);
    for (UInt32 i = 0; i < schemas->size(); ++i)
        max_id = std::max(max_id, schemas->getObject(i)->getValue<Int32>(Iceberg::f_schema_id));
    return max_id + 1;
}

void collectFieldsById(const Poco::JSON::Array::Ptr & fields, std::unordered_map<Int32, Poco::JSON::Object::Ptr> & result);

/// Collects the struct fields nested in Iceberg type `type` by their ids.
void collectNestedFieldsById(const Poco::Dynamic::Var & type, std::unordered_map<Int32, Poco::JSON::Object::Ptr> & result)
{
    if (type.isString())
        return;
    const auto type_object = type.extract<Poco::JSON::Object::Ptr>();
    const auto kind = type_object->getValue<String>(Iceberg::f_type);
    if (kind == Iceberg::f_list)
        collectNestedFieldsById(type_object->get(Iceberg::f_element), result);
    else if (kind == Iceberg::f_map)
    {
        collectNestedFieldsById(type_object->get(Iceberg::f_key), result);
        collectNestedFieldsById(type_object->get(Iceberg::f_value), result);
    }
    else if (kind == Iceberg::f_struct)
        collectFieldsById(type_object->getArray(Iceberg::f_fields), result);
}

/// Collects `fields` and the struct fields nested in their types by their ids.
void collectFieldsById(const Poco::JSON::Array::Ptr & fields, std::unordered_map<Int32, Poco::JSON::Object::Ptr> & result)
{
    for (UInt32 i = 0; i < fields->size(); ++i)
    {
        const auto field = fields->getObject(i);
        result.emplace(field->getValue<Int32>(Iceberg::f_id), field);
        collectNestedFieldsById(field->get(Iceberg::f_type), result);
    }
}

/// Appends `schema` as the current schema `schema_id`. Its fields keep the ClickHouse type annotations they had
/// in the previous current schema, which need not be the one with the highest id. With `allow_aggregate_function_states`,
/// an annotation that no longer fits the Iceberg type of its field is dropped. Without it, the annotations are not applied,
/// so they are kept as they are without being parsed.
void addCurrentSchema(
    Poco::JSON::Object::Ptr metadata_object, Poco::JSON::Object::Ptr schema, Int32 schema_id, bool allow_aggregate_function_states)
{
    const auto previous_annotations
        = Iceberg::getClickHouseTypeAnnotations(metadata_object, metadata_object->getValue<Int32>(Iceberg::f_current_schema_id));
    std::unordered_map<Int32, Poco::JSON::Object::Ptr> fields_by_id;
    collectFieldsById(schema->getArray(Iceberg::f_fields), fields_by_id);
    schema->set(Iceberg::f_schema_id, schema_id);
    metadata_object->set(Iceberg::f_current_schema_id, schema_id);
    metadata_object->getArray(Iceberg::f_schemas)->add(schema);
    for (const auto & [name, field_id] : Iceberg::IcebergSchemaProcessor::traverseSchema(schema->getArray(Iceberg::f_fields)))
    {
        String annotation;
        if (const auto it = previous_annotations.find(static_cast<Int32>(field_id)); it != previous_annotations.end())
        {
            const auto field = fields_by_id.find(static_cast<Int32>(field_id));
            if (!allow_aggregate_function_states || field == fields_by_id.end()
                || Iceberg::clickHouseTypeAnnotationFitsField(
                    getAnnotatedDataType(it->second.type_name),
                    field->second->get(Iceberg::f_type),
                    field->second->getValue<bool>(Iceberg::f_required)))
                annotation = it->second.type_name;
        }
        Iceberg::setClickHouseTypeAnnotation(metadata_object, static_cast<Int32>(field_id), schema_id, annotation);
    }
}

/// Whether the field at `index` of `fields` satisfies the `FIRST` / `AFTER after_column` clause of an ALTER.
/// `AFTER` the column itself does not move it, so any position satisfies it.
bool isFieldAtRequestedPosition(
    const Poco::JSON::Array::Ptr & fields, UInt32 index, const String & column_name, bool first, const String & after_column)
{
    if (first)
        return index == 0;
    if (!after_column.empty() && after_column != column_name)
        return index > 0 && fields->getObject(index - 1)->getValue<String>(Iceberg::f_name) == after_column;
    return true;
}

/// `last-column-id` written by some writers does not count nested field ids, so the ids of all schemas are taken into account too.
Int32 getLastAssignedFieldId(const Poco::JSON::Object::Ptr & metadata_object)
{
    Int64 result = metadata_object->getValue<Int32>(Iceberg::f_last_column_id);
    auto schemas = metadata_object->getArray(Iceberg::f_schemas);
    for (UInt32 i = 0; i < schemas->size(); ++i)
        result = std::max(result, Iceberg::IcebergSchemaProcessor::getMaxFieldId(schemas->getObject(i)->getArray(Iceberg::f_fields)));
    return static_cast<Int32>(result);
}

}

MetadataGenerator::MetadataGenerator(Poco::JSON::Object::Ptr metadata_object_)
    : metadata_object(metadata_object_)
    , gen(randomSeed())
    , dis(1, std::numeric_limits<Int64>::max())
{
}

Int64 MetadataGenerator::getMaxSequenceNumber()
{
    /// Use the authoritative top-level field per Iceberg V2 spec, since iterating snapshots is unreliable when history is pruned.
    if (metadata_object->has(Iceberg::f_last_sequence_number))
        return metadata_object->getValue<Int64>(Iceberg::f_last_sequence_number);

    /// `snapshots` is optional: a table with no snapshot history has no sequence number to report.
    auto snapshots = metadata_object->getArray(Iceberg::f_snapshots);
    if (snapshots.isNull())
        return 0;

    Int64 max_seq_number = 0;

    for (size_t i = 0; i < snapshots->size(); ++i)
    {
        const auto snapshot = snapshots->getObject(static_cast<UInt32>(i));
        auto seq_number = snapshot->getValue<Int64>(Iceberg::f_metadata_sequence_number);
        max_seq_number = std::max(max_seq_number, seq_number);
    }
    return max_seq_number;
}

Poco::JSON::Object::Ptr MetadataGenerator::findCurrentSchema() const
{
    auto current_schema_id = metadata_object->getValue<Int32>(Iceberg::f_current_schema_id);
    auto schemas = metadata_object->getArray(Iceberg::f_schemas);
    for (UInt32 i = 0; i < schemas->size(); ++i)
    {
        if (schemas->getObject(i)->getValue<Int32>(Iceberg::f_schema_id) == current_schema_id)
            return schemas->getObject(i);
    }
    return nullptr;
}

Poco::JSON::Object::Ptr MetadataGenerator::getCurrentSchema() const
{
    auto current_schema = findCurrentSchema();
    if (!current_schema)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "Not found schema with id {}",
            metadata_object->getValue<Int32>(Iceberg::f_current_schema_id));
    return current_schema;
}

/// Whether the annotation of `field` in the current schema is the one recorded for `type`.
static bool clickHouseTypeAnnotationMatches(
    const Poco::JSON::Object::Ptr & metadata_object, const Poco::JSON::Object::Ptr & field, const DataTypePtr & type)
{
    const auto annotations
        = Iceberg::getClickHouseTypeAnnotations(metadata_object, metadata_object->getValue<Int32>(Iceberg::f_current_schema_id));
    const auto it = annotations.find(field->getValue<Int32>(Iceberg::f_id));
    return (it == annotations.end() ? String{} : it->second.type_name) == getAggregateFunctionTypeAnnotation(type);
}

/// Whether a `MODIFY COLUMN` to `type` changes the annotation of `field`. Without allow_aggregate_function_states_in_open_formats
/// the recorded annotations are not applied, so a type that records none leaves the one of the field as it is.
static bool clickHouseTypeAnnotationChanges(
    const Poco::JSON::Object::Ptr & metadata_object,
    const Poco::JSON::Object::Ptr & field,
    const DataTypePtr & type,
    bool allow_aggregate_function_states)
{
    if (!allow_aggregate_function_states && getAggregateFunctionTypeAnnotation(type).empty())
        return false;
    return !clickHouseTypeAnnotationMatches(metadata_object, field, type);
}

/// The state versions of the aggregate functions nested in `type`, in traversal order.
static std::vector<size_t> getAggregateFunctionStateVersions(DataTypePtr type)
{
    std::vector<size_t> versions;
    callOnNestedSimpleTypes(type, [&versions](DataTypePtr & nested_type)
    {
        if (const auto * aggregate_function_type = typeid_cast<const DataTypeAggregateFunction *>(nested_type.get()))
            versions.push_back(aggregate_function_type->getVersion());
    });
    return versions;
}

bool MetadataGenerator::isAddColumnApplied(const String & column_name, DataTypePtr type, bool first, const String & after_column) const
{
    auto current_schema = findCurrentSchema();
    if (!current_schema)
        return false;

    Int32 unused_field_id = metadata_object->getValue<Int32>(Iceberg::f_last_column_id);
    auto format_version = metadata_object->getValue<UInt64>(Iceberg::f_format_version);
    auto expected_type = Iceberg::getIcebergType(type, unused_field_id, format_version);

    auto fields = current_schema->getArray(Iceberg::f_fields);
    for (UInt32 i = 0; i < fields->size(); ++i)
    {
        auto field = fields->getObject(i);
        if (field->getValue<String>(Iceberg::f_name) != column_name)
            continue;
        /// The stored descriptor was produced from a lower `last-column-id` than the one we
        /// just used, so the ids of nested elements differ even for the very same type.
        return field->getValue<bool>(Iceberg::f_required) == expected_type.second
            && Iceberg::icebergTypesEqualIgnoringIds(field->get(Iceberg::f_type), expected_type.first)
            && clickHouseTypeAnnotationMatches(metadata_object, field, type)
            && isFieldAtRequestedPosition(fields, i, column_name, first, after_column);
    }
    return false;
}

bool MetadataGenerator::isDropColumnApplied(const String & column_name) const
{
    auto current_schema = findCurrentSchema();
    if (!current_schema)
        return false;

    auto fields = current_schema->getArray(Iceberg::f_fields);
    for (UInt32 i = 0; i < fields->size(); ++i)
    {
        if (fields->getObject(i)->getValue<String>(Iceberg::f_name) == column_name)
            return false;
    }
    return true;
}

bool MetadataGenerator::isRenameColumnApplied(const String & column_name, const String & new_column_name) const
{
    auto current_schema = findCurrentSchema();
    if (!current_schema)
        return false;

    bool found_new_name = false;
    auto fields = current_schema->getArray(Iceberg::f_fields);
    for (UInt32 i = 0; i < fields->size(); ++i)
    {
        auto name = fields->getObject(i)->getValue<String>(Iceberg::f_name);
        if (name == column_name)
            return false;
        if (name == new_column_name)
            found_new_name = true;
    }
    return found_new_name;
}

bool MetadataGenerator::isModifyColumnApplied(
    const String & column_name, DataTypePtr type, bool first, const String & after_column, bool allow_aggregate_function_states) const
{
    auto current_schema = findCurrentSchema();
    if (!current_schema)
        return false;

    auto fields = current_schema->getArray(Iceberg::f_fields);
    for (UInt32 i = 0; i < fields->size(); ++i)
    {
        auto field = fields->getObject(i);
        if (field->getValue<String>(Iceberg::f_name) != column_name)
            continue;

        /// A position-only `MODIFY COLUMN c FIRST` carries no type.
        if (type)
        {
            Int32 unused_field_id = metadata_object->getValue<Int32>(Iceberg::f_last_column_id);
            auto format_version = metadata_object->getValue<UInt64>(Iceberg::f_format_version);
            auto expected_type = Iceberg::getIcebergType(type, unused_field_id, format_version);
            if (field->getValue<bool>(Iceberg::f_required) != expected_type.second
                || !Iceberg::icebergTypesEqualIgnoringIds(field->get(Iceberg::f_type), expected_type.first)
                || clickHouseTypeAnnotationChanges(metadata_object, field, type, allow_aggregate_function_states))
                return false;
        }

        return isFieldAtRequestedPosition(fields, i, column_name, first, after_column);
    }
    return false;
}

Poco::JSON::Object::Ptr MetadataGenerator::getParentSnapshot(Int64 parent_snapshot_id)
{
    /// `snapshots` is optional: with no snapshot history there is no parent to find.
    auto snapshots = metadata_object->getArray(Iceberg::f_snapshots);
    if (snapshots.isNull())
        return nullptr;

    for (size_t i = 0; i < snapshots->size(); ++i)
    {
        const auto snapshot = snapshots->getObject(static_cast<UInt32>(i));
        auto snapshot_id = snapshot->getValue<Int64>(Iceberg::f_metadata_snapshot_id);
        if (snapshot_id == parent_snapshot_id)
            return snapshot;
    }
    return nullptr;
}

void MetadataGenerator::appendMetadataLog(const Iceberg::IcebergPathFromMetadata & previous_metadata_file_path, Int64 timestamp_ms)
{
    Poco::JSON::Object::Ptr new_metadata_item = new Poco::JSON::Object;
    new_metadata_item->set(Iceberg::f_metadata_file, previous_metadata_file_path.serialize());
    new_metadata_item->set(Iceberg::f_timestamp_ms, timestamp_ms);
    getOrCreateArray(metadata_object, Iceberg::f_metadata_log)->add(new_metadata_item);
}

MetadataGenerator::NextMetadataResult MetadataGenerator::generateNextMetadata(
    FileNamesGenerator & generator,
    const Iceberg::IcebergPathFromMetadata & previous_metadata_file_path,
    Int64 parent_snapshot_id,
    Int64 added_files,
    Int64 added_records,
    Int64 added_files_size,
    Int64 num_partitions,
    Int64 added_delete_files,
    Int64 num_deleted_rows,
    std::optional<Int64> user_defined_snapshot_id,
    std::optional<Int64> user_defined_timestamp,
    SnapshotOperation operation,
    bool is_truncate)
{
    int format_version = metadata_object->getValue<Int32>(Iceberg::f_format_version);

    /// These arrays are optional per the Iceberg spec, so external metadata may omit them.
    /// Seed an empty one (as Array::Ptr so getArray/extract see the right type tag) before use.
    for (const auto * field : {Iceberg::f_metadata_log, Iceberg::f_snapshot_log})
        if (!metadata_object->has(field))
            metadata_object->set(field, Poco::JSON::Array::Ptr(new Poco::JSON::Array));

    /// `snapshots` may only be seeded when the table has no current snapshot: with a live
    /// parent snapshot the commit relies on finding its manifest list in `snapshots`, and an
    /// empty list would silently unlink all previously committed data instead of failing.
    if (!metadata_object->has(Iceberg::f_snapshots))
    {
        if (parent_snapshot_id >= 0)
            throw Exception(
                ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION,
                "Metadata has a current snapshot with id {} but no `snapshots` list",
                parent_snapshot_id);
        metadata_object->set(Iceberg::f_snapshots, Poco::JSON::Array::Ptr(new Poco::JSON::Array));
    }

    Poco::JSON::Object::Ptr new_snapshot = new Poco::JSON::Object;
    if (format_version > 1)
    {
        auto sequence_number = getMaxSequenceNumber() + 1;
        new_snapshot->set(Iceberg::f_metadata_sequence_number, sequence_number);
        metadata_object->set(Iceberg::f_last_sequence_number, sequence_number);
    }
    Int64 snapshot_id = user_defined_snapshot_id.value_or(static_cast<Int64>(dis(gen)));

    auto manifest_list_path = generator.generateManifestListName(snapshot_id, format_version);
    new_snapshot->set(Iceberg::f_metadata_snapshot_id, snapshot_id);
    if (parent_snapshot_id != -1)
        new_snapshot->set(Iceberg::f_parent_snapshot_id, parent_snapshot_id);

    auto now = std::chrono::system_clock::now();
    auto ms = duration_cast<std::chrono::milliseconds>(now.time_since_epoch());
    Int64 timestamp = user_defined_timestamp.value_or(ms.count());
    new_snapshot->set(Iceberg::f_timestamp_ms, timestamp);
    metadata_object->set(Iceberg::f_last_updated_ms, timestamp);

    auto parent_snapshot = getParentSnapshot(parent_snapshot_id);
    Poco::JSON::Object::Ptr summary = new Poco::JSON::Object;
    /// A merge-on-read DELETE writes position-delete files (num_deleted_rows != 0): per the Iceberg
    /// spec that snapshot is an `overwrite`, not an `append`. Compaction passes `Replace` explicitly.
    /// A TRUNCATE drops every data file, which per the spec is an `overwrite` as well.
    const char * operation_name = Iceberg::f_append;
    if (operation == SnapshotOperation::Replace)
        operation_name = Iceberg::f_replace;
    else if (is_truncate || num_deleted_rows != 0)
        operation_name = Iceberg::f_overwrite;
    summary->set(Iceberg::f_operation, operation_name);
    summary->set(Iceberg::f_added_data_files, std::to_string(added_files));
    summary->set(Iceberg::f_added_records, std::to_string(added_records));
    summary->set(Iceberg::f_added_files_size, std::to_string(added_files_size));
    summary->set(Iceberg::f_changed_partition_count, std::to_string(num_partitions));
    if (is_truncate)
    {
        Int32 prev_total_records = parent_snapshot && parent_snapshot->has(Iceberg::f_summary) && parent_snapshot->getObject(Iceberg::f_summary)->has(Iceberg::f_total_records) ? std::stoi(parent_snapshot->getObject(Iceberg::f_summary)->getValue<String>(Iceberg::f_total_records)) : 0;
        Int32 prev_total_data_files = parent_snapshot && parent_snapshot->has(Iceberg::f_summary) && parent_snapshot->getObject(Iceberg::f_summary)->has(Iceberg::f_total_data_files) ? std::stoi(parent_snapshot->getObject(Iceberg::f_summary)->getValue<String>(Iceberg::f_total_data_files)) : 0;

        summary->set(Iceberg::f_deleted_records, std::to_string(prev_total_records));
        summary->set(Iceberg::f_deleted_data_files, std::to_string(prev_total_data_files));
    }
    if (num_deleted_rows != 0)
    {
        summary->set(Iceberg::f_added_delete_files, std::to_string(added_delete_files));
        summary->set(Iceberg::f_added_position_delete_files, std::to_string(added_delete_files));
        summary->set(Iceberg::f_added_position_deletes, std::to_string(num_deleted_rows));
    }

    if (is_truncate)
    {
        summary->set(Iceberg::f_total_records, std::to_string(0));
        summary->set(Iceberg::f_total_files_size, std::to_string(0));
        summary->set(Iceberg::f_total_data_files, std::to_string(0));
        summary->set(Iceberg::f_total_delete_files, std::to_string(0));
        summary->set(Iceberg::f_total_position_deletes, std::to_string(0));
        summary->set(Iceberg::f_total_equality_deletes, std::to_string(0));
    }
    else
        setSnapshotTotals(
            summary,
            parent_snapshot,
            /*added_records=*/added_records,
            /*added_files_size=*/added_files_size,
            /*added_data_files=*/added_files,
            /*added_delete_files=*/added_delete_files,
            /*added_position_deletes=*/num_deleted_rows,
            /*added_equality_deletes=*/0);
    new_snapshot->set(Iceberg::f_summary, summary);

    new_snapshot->set(Iceberg::f_schema_id, metadata_object->getValue<Int32>(Iceberg::f_current_schema_id));
    new_snapshot->set(Iceberg::f_manifest_list, manifest_list_path.serialize());

    if (format_version >= 3)
    {
        Int64 next_row_id = metadata_object->has(Iceberg::f_next_row_id) && !metadata_object->isNull(Iceberg::f_next_row_id)
            ? metadata_object->getValue<Int64>(Iceberg::f_next_row_id)
            : 0;
        new_snapshot->set(Iceberg::f_first_row_id, next_row_id);
        new_snapshot->set(Iceberg::f_added_rows, added_records);
        metadata_object->set(Iceberg::f_next_row_id, next_row_id + added_records);
    }

    getOrCreateArray(metadata_object, Iceberg::f_snapshots)->add(new_snapshot);
    metadata_object->set(Iceberg::f_current_snapshot_id, snapshot_id);

    if (!metadata_object->has(Iceberg::f_refs))
        metadata_object->set(Iceberg::f_refs, Poco::JSON::Object::Ptr(new Poco::JSON::Object));

    if (!metadata_object->getObject(Iceberg::f_refs)->has(Iceberg::f_main))
    {
        Poco::JSON::Object::Ptr branch = new Poco::JSON::Object;
        branch->set(Iceberg::f_metadata_snapshot_id, snapshot_id);
        branch->set(Iceberg::f_type, Iceberg::f_branch);

        metadata_object->getObject(Iceberg::f_refs)->set(Iceberg::f_main, branch);
    }
    else
        metadata_object->getObject(Iceberg::f_refs)->getObject(Iceberg::f_main)->set(Iceberg::f_metadata_snapshot_id, snapshot_id);

    if (!previous_metadata_file_path.empty())
        appendMetadataLog(previous_metadata_file_path, timestamp);
    {
        Poco::JSON::Object::Ptr new_snapshot_item = new Poco::JSON::Object;
        new_snapshot_item->set(Iceberg::f_metadata_snapshot_id, snapshot_id);
        new_snapshot_item->set(Iceberg::f_timestamp_ms, timestamp);
        getOrCreateArray(metadata_object, Iceberg::f_snapshot_log)->add(new_snapshot_item);
    }

    if (added_delete_files > 0)
    {
        if (!metadata_object->has(Iceberg::f_properties))
        {
            Poco::JSON::Object::Ptr properties = new Poco::JSON::Object;
            metadata_object->set(Iceberg::f_properties, properties);
        }
        auto properties = metadata_object->getObject(Iceberg::f_properties);
        properties->set("owner", "root");
        properties->set("write.delete.mode", "merge-on-read");
        properties->set("write.merge.mode", "merge-on-read");
        properties->set("write.update.mode", "merge-on-read");
    }
    return {new_snapshot, manifest_list_path};
}

MetadataGenerator::NextMetadataResult MetadataGenerator::appendReplaceSnapshot(
    FileNamesGenerator & generator,
    const Iceberg::IcebergPathFromMetadata & metadata_file_path,
    Int64 parent_snapshot_id,
    Poco::JSON::Object::Ptr summary,
    Int64 records_delta,
    Int64 files_size_delta,
    Int64 data_files_delta)
{
    const Int32 format_version = metadata_object->getValue<Int32>(Iceberg::f_format_version);

    /// These arrays are optional per the Iceberg spec, so external metadata may omit them.
    /// Seed an empty one (as Array::Ptr so getArray/extract see the right type tag) before use,
    /// mirroring `generateNextMetadata`; otherwise appending to a missing log dereferences a null array.
    for (const auto * field : {Iceberg::f_metadata_log, Iceberg::f_snapshot_log})
        if (!metadata_object->has(field))
            metadata_object->set(field, Poco::JSON::Array::Ptr(new Poco::JSON::Array));

    /// A rewrite always runs against a table with a current snapshot, so `snapshots` must already be
    /// present. Guard the same way as `generateNextMetadata` instead of dereferencing a null array
    /// below: with a live parent snapshot a missing `snapshots` list is corrupt metadata.
    if (!metadata_object->has(Iceberg::f_snapshots))
        throw Exception(
            ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION,
            "Metadata has a current snapshot with id {} but no `snapshots` list",
            parent_snapshot_id);

    Poco::JSON::Object::Ptr new_snapshot = new Poco::JSON::Object;
    if (format_version > 1)
    {
        auto sequence_number = getMaxSequenceNumber() + 1;
        new_snapshot->set(Iceberg::f_metadata_sequence_number, sequence_number);
        metadata_object->set(Iceberg::f_last_sequence_number, sequence_number);
    }
    Int64 snapshot_id = static_cast<Int64>(dis(gen));

    auto manifest_list_path = generator.generateManifestListName(snapshot_id, format_version);
    new_snapshot->set(Iceberg::f_metadata_snapshot_id, snapshot_id);
    new_snapshot->set(Iceberg::f_parent_snapshot_id, parent_snapshot_id);

    auto now = std::chrono::system_clock::now();
    auto ms = duration_cast<std::chrono::milliseconds>(now.time_since_epoch());
    Int64 timestamp = ms.count();
    new_snapshot->set(Iceberg::f_timestamp_ms, timestamp);
    metadata_object->set(Iceberg::f_last_updated_ms, timestamp);

    summary->set(Iceberg::f_operation, Iceberg::f_replace);
    setSnapshotTotals(
        summary,
        getParentSnapshot(parent_snapshot_id),
        /*added_records=*/records_delta,
        /*added_files_size=*/files_size_delta,
        /*added_data_files=*/data_files_delta,
        /*added_delete_files=*/0,
        /*added_position_deletes=*/0,
        /*added_equality_deletes=*/0);
    new_snapshot->set(Iceberg::f_summary, summary);

    new_snapshot->set(Iceberg::f_schema_id, metadata_object->getValue<Int32>(Iceberg::f_current_schema_id));
    new_snapshot->set(Iceberg::f_manifest_list, manifest_list_path.serialize());

    metadata_object->getArray(Iceberg::f_snapshots)->add(new_snapshot);
    metadata_object->set(Iceberg::f_current_snapshot_id, snapshot_id);

    if (!metadata_object->has(Iceberg::f_refs))
        metadata_object->set(Iceberg::f_refs, Poco::JSON::Object::Ptr(new Poco::JSON::Object));

    if (!metadata_object->getObject(Iceberg::f_refs)->has(Iceberg::f_main))
    {
        Poco::JSON::Object::Ptr branch = new Poco::JSON::Object;
        branch->set(Iceberg::f_metadata_snapshot_id, snapshot_id);
        branch->set(Iceberg::f_type, Iceberg::f_branch);
        metadata_object->getObject(Iceberg::f_refs)->set(Iceberg::f_main, branch);
    }
    else
    {
        metadata_object->getObject(Iceberg::f_refs)->getObject(Iceberg::f_main)->set(Iceberg::f_metadata_snapshot_id, snapshot_id);
    }

    appendMetadataLog(metadata_file_path, timestamp);
    {
        Poco::JSON::Object::Ptr new_snapshot_item = new Poco::JSON::Object;
        new_snapshot_item->set(Iceberg::f_metadata_snapshot_id, snapshot_id);
        new_snapshot_item->set(Iceberg::f_timestamp_ms, timestamp);
        metadata_object->getArray(Iceberg::f_snapshot_log)->add(new_snapshot_item);
    }

    return {new_snapshot, manifest_list_path};
}

MetadataGenerator::NextMetadataResult MetadataGenerator::generateManifestOnlySnapshot(
    FileNamesGenerator & generator,
    const Iceberg::IcebergPathFromMetadata & metadata_file_path,
    Int64 parent_snapshot_id)
{
    /// Manifest-only rewrite: all added-* deltas are zero so `total-*` counters are inherited unchanged from the parent.
    Poco::JSON::Object::Ptr summary = new Poco::JSON::Object;
    summary->set(Iceberg::f_added_data_files, "0");
    summary->set(Iceberg::f_added_records, "0");
    summary->set(Iceberg::f_added_files_size, "0");
    summary->set(Iceberg::f_changed_partition_count, "0");

    return appendReplaceSnapshot(
        generator,
        metadata_file_path,
        parent_snapshot_id,
        summary,
        /*records_delta=*/0,
        /*files_size_delta=*/0,
        /*data_files_delta=*/0);
}

MetadataGenerator::NextMetadataResult MetadataGenerator::generateReplaceSnapshot(
    FileNamesGenerator & generator,
    const Iceberg::IcebergPathFromMetadata & metadata_file_path,
    Int64 parent_snapshot_id,
    Int64 added_data_files,
    Int64 added_records,
    Int64 added_files_size,
    Int64 removed_data_files,
    Int64 removed_records,
    Int64 removed_files_size,
    Int64 num_partitions)
{
    /// A v3 `replace` must preserve row lineage of the rewritten rows, which is not implemented.
    const Int32 format_version = metadata_object->getValue<Int32>(Iceberg::f_format_version);
    if (format_version != 2)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "A `replace` snapshot for bin-packing can be generated only for Iceberg format_version 2, got {}",
            format_version);

    Poco::JSON::Object::Ptr summary = new Poco::JSON::Object;
    summary->set(Iceberg::f_added_data_files, std::to_string(added_data_files));
    summary->set(Iceberg::f_added_records, std::to_string(added_records));
    summary->set(Iceberg::f_added_files_size, std::to_string(added_files_size));
    summary->set(Iceberg::f_deleted_data_files, std::to_string(removed_data_files));
    summary->set(Iceberg::f_removed_data_files, std::to_string(removed_data_files));
    summary->set(Iceberg::f_deleted_records, std::to_string(removed_records));
    summary->set(Iceberg::f_removed_files_size, std::to_string(removed_files_size));
    summary->set(Iceberg::f_changed_partition_count, std::to_string(num_partitions));

    /// `total-*` counters: parent totals + added - removed.
    return appendReplaceSnapshot(
        generator,
        metadata_file_path,
        parent_snapshot_id,
        summary,
        /*records_delta=*/added_records - removed_records,
        /*files_size_delta=*/added_files_size - removed_files_size,
        /*data_files_delta=*/added_data_files - removed_data_files);
}

void MetadataGenerator::generateDropColumnMetadata(const String & column_name, bool allow_aggregate_function_states)
{
    const auto next_schema_id = getNextSchemaId(metadata_object);

    auto current_schema = Iceberg::deepCopy(getCurrentSchema());

    auto fields = current_schema->getArray(Iceberg::f_fields);
    UInt32 index_to_drop = static_cast<UInt32>(fields->size());
    Int32 dropped_field_id = -1;
    for (UInt32 i = 0; i < fields->size(); ++i)
    {
        if (fields->getObject(i)->getValue<String>(Iceberg::f_name) == column_name)
        {
            index_to_drop = i;
            dropped_field_id = fields->getObject(i)->getValue<Int32>(Iceberg::f_id);
            break;
        }
    }
    if (index_to_drop == fields->size())
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Not found column {}", column_name);

    /// Reject the drop if the column is referenced by the active sort order.
    if (metadata_object->has(Iceberg::f_sort_orders) && metadata_object->has(Iceberg::f_default_sort_order_id))
    {
        auto default_sort_order_id = metadata_object->getValue<Int64>(Iceberg::f_default_sort_order_id);
        if (default_sort_order_id != 0)
        {
            auto sort_orders = metadata_object->getArray(Iceberg::f_sort_orders);
            for (UInt32 i = 0; i < sort_orders->size(); ++i)
            {
                auto sort_order = sort_orders->getObject(i);
                if (sort_order->getValue<Int64>(Iceberg::f_order_id) != default_sort_order_id)
                    continue;
                if (!sort_order->has(Iceberg::f_fields))
                    break;
                auto sort_fields = sort_order->getArray(Iceberg::f_fields);
                for (UInt32 j = 0; j < sort_fields->size(); ++j)
                {
                    auto sf = sort_fields->getObject(j);
                    if (sf->has(Iceberg::f_source_id) && sf->getValue<Int32>(Iceberg::f_source_id) == dropped_field_id)
                        throw Exception(
                            ErrorCodes::BAD_ARGUMENTS,
                            "Cannot drop column '{}' (field id {}): it is referenced by the active sort order",
                            column_name, dropped_field_id);
                    /// Also check multi-arg V3 sort fields
                    if (sf->has(Iceberg::f_source_ids))
                    {
                        auto ids = sf->getArray(Iceberg::f_source_ids);
                        for (UInt32 k = 0; k < ids->size(); ++k)
                        {
                            if (ids->getElement<Int32>(k) == dropped_field_id)
                                throw Exception(
                                    ErrorCodes::BAD_ARGUMENTS,
                                    "Cannot drop column '{}' (field id {}): it is referenced by the active sort order (multi-arg transform)",
                                    column_name, dropped_field_id);
                        }
                    }
                }
                break;
            }
        }
    }

    /// Reject the drop if the column is referenced by the active partition spec.
    if (metadata_object->has(Iceberg::f_partition_specs) && metadata_object->has(Iceberg::f_default_spec_id))
    {
        auto default_spec_id = metadata_object->getValue<Int64>(Iceberg::f_default_spec_id);
        auto partition_specs = metadata_object->getArray(Iceberg::f_partition_specs);
        for (UInt32 i = 0; i < partition_specs->size(); ++i)
        {
            auto spec = partition_specs->getObject(i);
            if (spec->getValue<Int64>(Iceberg::f_spec_id) != default_spec_id)
                continue;
            if (!spec->has(Iceberg::f_fields))
                break;
            auto spec_fields = spec->getArray(Iceberg::f_fields);
            for (UInt32 j = 0; j < spec_fields->size(); ++j)
            {
                auto pf = spec_fields->getObject(j);
                if (pf->has(Iceberg::f_source_id) && pf->getValue<Int32>(Iceberg::f_source_id) == dropped_field_id)
                    throw Exception(
                        ErrorCodes::BAD_ARGUMENTS,
                        "Cannot drop column '{}' (field id {}): it is referenced by the active partition spec",
                        column_name, dropped_field_id);
                /// Also check multi-arg V3 partition fields
                if (pf->has(Iceberg::f_source_ids))
                {
                    auto ids = pf->getArray(Iceberg::f_source_ids);
                    for (UInt32 k = 0; k < ids->size(); ++k)
                    {
                        if (ids->getElement<Int32>(k) == dropped_field_id)
                            throw Exception(
                                ErrorCodes::BAD_ARGUMENTS,
                                "Cannot drop column '{}' (field id {}): it is referenced by the active partition spec (multi-arg transform)",
                                column_name, dropped_field_id);
                    }
                }
            }
            break;
        }
    }

    current_schema->getArray(Iceberg::f_fields)->remove(index_to_drop);
    addCurrentSchema(metadata_object, current_schema, next_schema_id, allow_aggregate_function_states);
}

void MetadataGenerator::generateAddColumnMetadata(
    const String & column_name, DataTypePtr type, bool first, const String & after_column, bool allow_aggregate_function_states)
{
    if (!type->isNullable())
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Iceberg spec doesn't allow to add non-nullable columns");
    Iceberg::checkUnknownTypeAllowed(column_name, type, metadata_object->getValue<Int64>(Iceberg::f_format_version));
    const auto next_schema_id = getNextSchemaId(metadata_object);

    auto current_schema = Iceberg::deepCopy(getCurrentSchema());

    auto existing_fields = current_schema->getArray(Iceberg::f_fields);
    for (UInt32 i = 0; i < existing_fields->size(); ++i)
    {
        if (existing_fields->getObject(i)->getValue<String>(Iceberg::f_name) == column_name)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Column {} already exists", column_name);
    }

    /// The new top-level field takes the next id; nested tuple/array/map
    /// children (when `type` is complex) take the ids after it via the shared
    /// `iter`. After getIcebergType `iter` is the max assigned id, which is what
    /// last-column-id must record so every added child gets a globally unique id.
    Int32 new_field_id = getLastAssignedFieldId(metadata_object) + 1;
    Int32 iter = new_field_id;
    auto format_version = metadata_object->getValue<UInt64>(Iceberg::f_format_version);
    auto new_type = Iceberg::getIcebergType(type, iter, format_version);
    metadata_object->set(Iceberg::f_last_column_id, iter);
    Poco::JSON::Object::Ptr new_field = new Poco::JSON::Object;
    new_field->set(Iceberg::f_id, new_field_id);
    new_field->set(Iceberg::f_name, column_name);
    new_field->set(Iceberg::f_required, new_type.second);
    new_field->set(Iceberg::f_type, new_type.first);

    if (first || !after_column.empty())
    {
        Poco::JSON::Array::Ptr new_fields = new Poco::JSON::Array;
        if (first)
        {
            new_fields->add(new_field);
            for (UInt32 i = 0; i < existing_fields->size(); ++i)
                new_fields->add(existing_fields->get(i));
        }
        else
        {
            bool inserted = false;
            for (UInt32 i = 0; i < existing_fields->size(); ++i)
            {
                new_fields->add(existing_fields->get(i));
                if (existing_fields->getObject(i)->getValue<String>(Iceberg::f_name) == after_column)
                {
                    new_fields->add(new_field);
                    inserted = true;
                }
            }
            if (!inserted)
                throw Exception(ErrorCodes::BAD_ARGUMENTS, "Column {} not found for AFTER positioning", after_column);
        }
        current_schema->set(Iceberg::f_fields, new_fields);
    }
    else
    {
        existing_fields->add(new_field);
    }

    addCurrentSchema(metadata_object, current_schema, next_schema_id, allow_aggregate_function_states);
    Iceberg::setClickHouseTypeAnnotation(metadata_object, new_field_id, next_schema_id, getAggregateFunctionTypeAnnotation(type));
}

bool MetadataGenerator::generateModifyColumnMetadata(
    const String & column_name,
    DataTypePtr type,
    ContextPtr context,
    bool first,
    const String & after_column,
    bool allow_aggregate_function_states)
{
    if (type)
        Iceberg::checkUnknownTypeAllowed(column_name, type, metadata_object->getValue<Int64>(Iceberg::f_format_version));
    auto current_schema = getCurrentSchema();

    auto last_column_id = metadata_object->getValue<Int32>(Iceberg::f_last_column_id);
    auto format_version = metadata_object->getValue<UInt64>(Iceberg::f_format_version);
    auto schema_fields = current_schema->getArray(Iceberg::f_fields);

    /// `AFTER` the column itself keeps its position, as in `ColumnsDescription::modifyColumnOrder`.
    bool needs_reposition = first || (!after_column.empty() && after_column != column_name);
    bool type_changed = false;
    /// The Iceberg type stays, only the ClickHouse type annotation changes.
    bool annotation_changed = false;

    if (type)
    {
        auto new_type = Iceberg::getIcebergType(type, last_column_id, format_version);

        for (UInt32 i = 0; i < schema_fields->size(); ++i)
        {
            auto current_field = schema_fields->getObject(i);
            if (current_field->getValue<String>(Iceberg::f_name) != column_name)
                continue;

            if (current_field->getValue<bool>(Iceberg::f_required) == new_type.second
                && Iceberg::icebergTypesEqualIgnoringIds(current_field->get(Iceberg::f_type), new_type.first))
            {
                const auto annotations = Iceberg::getClickHouseTypeAnnotations(
                    metadata_object, metadata_object->getValue<Int32>(Iceberg::f_current_schema_id));
                Iceberg::IcebergSchemaProcessor schema_processor(
                    context,
                    context->getSettingsRef()[Setting::allow_experimental_geo_types_in_iceberg],
                    allow_aggregate_function_states);
                const auto current_ch_type = schema_processor.getClickHouseFieldType(current_field, annotations, context);

                if (!current_ch_type->equals(*type))
                    throw Exception(
                        ErrorCodes::BAD_ARGUMENTS,
                        "Cannot MODIFY COLUMN '{}' from {} to {}: both map to the same Iceberg type '{}' "
                        "so the change cannot be recorded in the Iceberg schema",
                        column_name,
                        current_ch_type->getName(),
                        type->getName(),
                        current_field->get(Iceberg::f_type).toString());

                /// `IDataType::equals` ignores the state version, but all data files of the schema are read with
                /// the version of its annotation.
                if (getAggregateFunctionStateVersions(current_ch_type) != getAggregateFunctionStateVersions(type))
                    throw Exception(
                        ErrorCodes::BAD_ARGUMENTS,
                        "Cannot MODIFY COLUMN '{}' from {} to {}: the aggregate function state version differs, "
                        "so the existing data files would be read with a different state layout",
                        column_name,
                        current_ch_type->getName(),
                        type->getName());

                /// `IDataType::equals` ignores the custom name of `SimpleAggregateFunction`.
                if (clickHouseTypeAnnotationChanges(metadata_object, current_field, type, allow_aggregate_function_states))
                    annotation_changed = true;
                else if (!needs_reposition)
                    return false;
            }
            else
            {
                if (!checkValidSchemaEvolution(current_field->get(Iceberg::f_type), new_type.first))
                    throw Exception(ErrorCodes::BAD_ARGUMENTS, "Iceberg spec doesn't allow schema evolution to type {}", type->getPrettyName());

                if (!current_field->getValue<bool>(Iceberg::f_required) && !type->isNullable())
                    throw Exception(ErrorCodes::BAD_ARGUMENTS, "Iceberg spec doesn't allow change type from nullable to non-nullable {}", type->getPrettyName());

                type_changed = true;
            }
            break;
        }
    }

    UInt32 target_index = static_cast<UInt32>(schema_fields->size());
    for (UInt32 i = 0; i < schema_fields->size(); ++i)
    {
        if (schema_fields->getObject(i)->getValue<String>(Iceberg::f_name) == column_name)
        {
            target_index = i;
            break;
        }
    }
    if (target_index == schema_fields->size())
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Column {} not found in schema", column_name);

    const auto target_field_id = schema_fields->getObject(target_index)->getValue<Int32>(Iceberg::f_id);

    if (!type_changed && !needs_reposition)
    {
        if (!annotation_changed)
            return false;
        /// The schema stays the same, so the annotation is recorded for its id, which a REST catalog keeps as well.
        Iceberg::setClickHouseTypeAnnotation(
            metadata_object,
            target_field_id,
            metadata_object->getValue<Int32>(Iceberg::f_current_schema_id),
            getAggregateFunctionTypeAnnotation(type));
        return true;
    }

    const auto next_schema_id = getNextSchemaId(metadata_object);
    current_schema = Iceberg::deepCopy(current_schema);
    schema_fields = current_schema->getArray(Iceberg::f_fields);
    auto target_field = schema_fields->getObject(target_index);

    if (type_changed)
    {
        auto new_type = Iceberg::getIcebergType(type, last_column_id, format_version);
        target_field->set(Iceberg::f_type, new_type.first);
        target_field->set(Iceberg::f_required, new_type.second);
    }

    if (needs_reposition)
    {
        Poco::JSON::Array::Ptr new_fields = new Poco::JSON::Array;
        if (first)
        {
            new_fields->add(schema_fields->get(target_index));
            for (UInt32 i = 0; i < schema_fields->size(); ++i)
            {
                if (i != target_index)
                    new_fields->add(schema_fields->get(i));
            }
        }
        else
        {
            bool inserted = false;
            for (UInt32 i = 0; i < schema_fields->size(); ++i)
            {
                if (i == target_index)
                    continue;
                new_fields->add(schema_fields->get(i));
                if (schema_fields->getObject(i)->getValue<String>(Iceberg::f_name) == after_column)
                {
                    new_fields->add(schema_fields->get(target_index));
                    inserted = true;
                }
            }
            if (!inserted)
                throw Exception(ErrorCodes::BAD_ARGUMENTS, "Column {} not found for AFTER positioning", after_column);
        }
        current_schema->set(Iceberg::f_fields, new_fields);
    }

    addCurrentSchema(metadata_object, current_schema, next_schema_id, allow_aggregate_function_states);
    if (type_changed || annotation_changed)
        Iceberg::setClickHouseTypeAnnotation(metadata_object, target_field_id, next_schema_id, getAggregateFunctionTypeAnnotation(type));
    return true;
}

void MetadataGenerator::generateRenameColumnMetadata(
    const String & column_name, const String & new_column_name, bool allow_aggregate_function_states)
{
    auto current_schema = Iceberg::deepCopy(getCurrentSchema());

    auto schema_fields = current_schema->getArray(Iceberg::f_fields);

    for (UInt32 i = 0; i < schema_fields->size(); ++i)
    {
        if (schema_fields->getObject(i)->getValue<String>(Iceberg::f_name) == new_column_name)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Column {} already exists", new_column_name);
    }

    bool found = false;
    for (UInt32 i = 0; i < schema_fields->size(); ++i)
    {
        auto current_field = schema_fields->getObject(i);
        if (current_field->getValue<String>(Iceberg::f_name) == column_name)
        {
            current_field->set(Iceberg::f_name, new_column_name);
            found = true;
            break;
        }
    }

    if (!found)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Not found column {}", column_name);

    addCurrentSchema(metadata_object, current_schema, getNextSchemaId(metadata_object), allow_aggregate_function_states);
}

}

#endif
