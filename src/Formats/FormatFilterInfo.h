#pragma once

#include <exception>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>
#include <mutex>
#include <unordered_set>
#include <Interpreters/Context_fwd.h>
#include <Core/Block.h>
#include <Core/Field.h>
#include <Common/PODArray_fwd.h>

namespace DB
{

class ActionsDAG;
struct Settings;
class KeyCondition;
struct PrewhereInfo;
using PrewhereInfoPtr = std::shared_ptr<PrewhereInfo>;
struct FilterDAGInfo;
using FilterDAGInfoPtr = std::shared_ptr<FilterDAGInfo>;

/// Iceberg name mapping (`schema.name-mapping.default`): maps column names found in a data file
/// without field ids to field ids. A node is a mapped field; its `fields` are the mapped nested
/// fields (struct fields, or `element` of a list, or `key` and `value` of a map).
/// The root node has no field id and its `fields` are the top-level columns.
struct NameMappingNode
{
    /// Absent for a field of the data files that is not in the Iceberg schema (the field id is optional in the spec).
    std::optional<Int64> field_id;
    /// The names of this field, in the order of the mapping.
    std::vector<String> names;
    std::vector<NameMappingNode> fields;
    /// Any name of a nested field -> index in `fields`.
    std::unordered_map<String, size_t> field_by_name;

    const NameMappingNode * findField(const String & name) const
    {
        auto it = field_by_name.find(name);
        return it == field_by_name.end() ? nullptr : &fields[it->second];
    }
};

using NameMappingPtr = std::shared_ptr<const NameMappingNode>;

/// Some formats needs to custom mapping between columns in file and clickhouse columns.
class ColumnMapper
{
public:
    /// clickhouse_column_name -> field_id
    /// For tuples, the map contains both the tuple itself and all its elements, e.g. {t, t.x, t.y}.
    /// Note that parquet schema reader has to apply the mapping to all tuple fields recursively
    /// even if the whole tuple was requested, because the names of the fields may be different.
    void setStorageColumnEncoding(std::unordered_map<String, Int64> && storage_encoding_);

    const std::unordered_map<String, Int64> & getStorageColumnEncoding() const { return storage_encoding; }
    const std::unordered_map<Int64, String> & getFieldIdToClickHouseName() const { return field_id_to_clickhouse_name; }

    /// Paths whose Iceberg logical type is `string` (not `binary`); both read as DataTypeString,
    /// so a writer preserving that distinction (ORC/Avro string vs binary) consults this.
    /// hasIcebergStringInfo() lets a field-id-only mapper fall back to the default, not force binary.
    void setIcebergStringPaths(std::unordered_set<String> && iceberg_string_paths_)
    {
        iceberg_string_paths = std::move(iceberg_string_paths_);
        has_iceberg_string_info = true;
    }
    bool hasIcebergStringInfo() const { return has_iceberg_string_info; }
    bool isIcebergStringPath(const String & path) const { return iceberg_string_paths.contains(path); }

    /// Paths whose Iceberg field is `optional` (required=false). A complex container
    /// (list/map/struct) is never wrapped in Nullable in the ClickHouse type, so its optionality
    /// is not recoverable from the type; a writer emitting Iceberg `required` (ORC iceberg.required)
    /// consults this. hasIcebergRequiredInfo() lets a field-id-only mapper fall back to the default.
    void setIcebergOptionalPaths(std::unordered_set<String> && iceberg_optional_paths_)
    {
        iceberg_optional_paths = std::move(iceberg_optional_paths_);
        has_iceberg_required_info = true;
    }
    bool hasIcebergRequiredInfo() const { return has_iceberg_required_info; }
    bool isIcebergOptionalPath(const String & path) const { return iceberg_optional_paths.contains(path); }

    /// Used to resolve columns of files without field ids. May be null.
    void setNameMapping(NameMappingPtr name_mapping_) { name_mapping = std::move(name_mapping_); }
    const NameMappingNode * getNameMapping() const { return name_mapping.get(); }
    const NameMappingPtr & getNameMappingPtr() const { return name_mapping; }

    /// Storage encoding of the schema the file was written with, set when the file is read with another schema.
    /// The name mapping can give two columns of a file without field ids the same field (a column renamed onto the
    /// name of another one): the columns of the file have the names of this schema, so it tells them apart.
    void setWriteSchemaEncoding(std::unordered_map<String, Int64> write_schema_encoding_)
    {
        write_schema_encoding = std::move(write_schema_encoding_);
    }
    const std::unordered_map<String, Int64> & getWriteSchemaEncoding() const
    {
        return write_schema_encoding ? *write_schema_encoding : storage_encoding;
    }

    void setLastAssignedFieldId(Int64 last_assigned_field_id_) { last_assigned_field_id = last_assigned_field_id_; }
    std::optional<Int64> getLastAssignedFieldId() const { return last_assigned_field_id; }

    /// Iceberg `initial-default` of a field: the value of the field absent from a data file, of its type in the data lake schema.
    struct IcebergInitialDefault
    {
        Field value;
        DataTypePtr type;
    };

    /// Iceberg `initial-default` of fields, keyed like the storage encoding.
    void setIcebergInitialDefaults(std::unordered_map<String, IcebergInitialDefault> && iceberg_initial_defaults_)
    {
        iceberg_initial_defaults = std::move(iceberg_initial_defaults_);
    }
    [[nodiscard]] const Field * getIcebergInitialDefault(const String & path) const
    {
        auto it = iceberg_initial_defaults.find(path);
        return it == iceberg_initial_defaults.end() ? nullptr : &it->second.value;
    }
    /// The `initial-default` of the field `field` as a value of `type`, the type that a reader reads the field with. It can have only
    /// some of the elements of a struct, at any depth (a read of some of its subcolumns): they are taken from the default by name.
    /// If `path` is a subcolumn of the field (`l.y` of a list of structs `l`), the subcolumn of the field's default.
    [[nodiscard]] std::optional<Field> getIcebergInitialDefault(const String & field, const String & path, const DataTypePtr & type) const;
    void removeIcebergInitialDefault(const String & path) { iceberg_initial_defaults.erase(path); }
    [[nodiscard]] bool hasIcebergInitialDefaults() const { return !iceberg_initial_defaults.empty(); }
    /// 0 if there are no defaults.
    [[nodiscard]] UInt64 getIcebergInitialDefaultsHash() const;

    /// The path of the struct that has the field `path` of the storage encoding, empty for a top-level field, or nullptr for a list
    /// element or a map key or value. A field name can have dots, so `t.s.j` can be the field `s.j` of `t` or the field `j` of `t.s`.
    void setIcebergStructPaths(std::unordered_map<String, String> && iceberg_struct_paths_)
    {
        iceberg_struct_paths = std::move(iceberg_struct_paths_);
    }
    [[nodiscard]] const String * getIcebergStructPath(const String & path) const
    {
        auto it = iceberg_struct_paths.find(path);
        return it == iceberg_struct_paths.end() ? nullptr : &it->second;
    }
    /// The path of the struct, list or map that has the field `path`, empty for a top-level field.
    [[nodiscard]] String getIcebergParentPath(const String & path) const;
    /// The field of the storage encoding that is the subcolumn path `path` or has it as a subcolumn (the longest such prefix,
    /// reached from the top level through structs only), empty if none.
    [[nodiscard]] String getIcebergFieldPath(const String & path) const;

    /// clickhouse_column_name -> format_column_name (just join the maps above by field_id).
    std::pair<std::unordered_map<String, String>, std::unordered_map<String, String>> makeMapping(const std::unordered_map<Int64, String> & format_encoding) const;

private:
    std::unordered_map<String, Int64> storage_encoding;
    std::unordered_map<Int64, String> field_id_to_clickhouse_name;
    std::unordered_set<String> iceberg_string_paths;
    bool has_iceberg_string_info = false;
    std::unordered_set<String> iceberg_optional_paths;
    bool has_iceberg_required_info = false;
    std::optional<Int64> last_assigned_field_id;
    NameMappingPtr name_mapping;
    std::optional<std::unordered_map<String, Int64>> write_schema_encoding;
    std::unordered_map<String, IcebergInitialDefault> iceberg_initial_defaults;
    std::unordered_map<String, String> iceberg_struct_paths;
};

using ColumnMapperPtr = std::shared_ptr<ColumnMapper>;

struct FormatFilterInfo;
using FormatFilterInfoPtr = std::shared_ptr<FormatFilterInfo>;

/// Information telling which columns and rows to read when parsing a format.
/// Can be shared across multiple IInputFormat instances in one query to avoid doing the same
/// preprocessing multiple times. E.g. `SELECT ... FROM file('part{00..99}.parquet')`.
///
/// All nontrivial parts of this struct are lazily initialized by the IInputFormat implementation,
/// because most implementations don't use most of this struct.
struct FormatFilterInfo
{
    FormatFilterInfo(
        std::shared_ptr<const ActionsDAG> filter_actions_dag_,
        const ContextPtr & context_,
        ColumnMapperPtr column_mapper_,
        FilterDAGInfoPtr row_level_filter_,
        PrewhereInfoPtr prewhere_info_);

    FormatFilterInfo();

    std::shared_ptr<const ActionsDAG> filter_actions_dag;
    ContextWeakPtr context; // required only if `filter_actions_dag` is set
    FilterDAGInfoPtr row_level_filter;
    PrewhereInfoPtr prewhere_info; // assigned only if the format supports prewhere

    /// Optionally created from filter_actions_dag, if the format needs it.
    std::shared_ptr<const KeyCondition> key_condition;
    /// Columns that are only needed for PREWHERE. In key_condition's "key" tuple, they come after
    /// all columns of the sample block.
    Block additional_columns;

    ColumnMapperPtr column_mapper;

    /// Only set when `column_mapper` above was swapped for a per-file mapper (data lake schema
    /// evolution, e.g. Iceberg): the CURRENT/query-side mapper, i.e. the one `column_mapper` held
    /// before the swap. Filters built from the query (like `filter_actions_dag`, or a `SpatialFilter`
    /// extracted from it) reference columns by their current/query-side name, not the name they had
    /// in the schema this particular file was written under, so resolving a filter's column name back
    /// to a `field_id` requires this mapper, not the per-file one.
    ColumnMapperPtr current_schema_column_mapper;

    std::optional<size_t> condition_hash;

    /// Lazy materialization: if set, read only the rows with these row numbers and skip everything
    /// else. Sorted, unique, absolute (pre-filtering) row indexes within the file. The format must
    /// return exactly these rows; with `FormatSettings::parquet::preserve_order` they are returned
    /// in this exact order. Only supported by the Parquet format.
    std::shared_ptr<const PaddedPODArray<UInt64>> rows_to_read;
private:
    /// For lazily initializing the fields above.
    std::once_flag init_flag;
    std::exception_ptr init_exception;

public:
    /// True if the format may skip rows of the file.
    bool hasFilter() const;

    /// Creates `key_condition` and `additional_columns` with std::call_once semantics.
    /// If a previous init attempt threw an exception, rethrows it instead of retrying.
    void initKeyConditionOnce(const Block & keys);

    /// Returns `base` extended with columns required by PREWHERE / row-level filter.
    /// Hint: pass `base` with `std::move` to avoid copying
    static Block buildKeyConditionInputs(
        Block base,
        const PrewhereInfoPtr & prewhere_info,
        const FilterDAGInfoPtr & row_level_filter);
};

}
