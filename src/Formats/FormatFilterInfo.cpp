#include <Formats/FormatFilterInfo.h>
#include <Common/Exception.h>
#include <Core/Settings.h>
#include <Storages/MergeTree/KeyCondition.h>
#include <Storages/VirtualColumnUtils.h>
#include <Interpreters/ExpressionActions.h>
<<<<<<< HEAD
=======
#include <Interpreters/Cache/QueryConditionCache.h>
#include <Common/FieldVisitorHash.h>
#include <Common/SipHash.h>
#include <Formats/FormatSettings.h>
#include <boost/functional/hash.hpp>
>>>>>>> 396cfed96d7f (Merge pull request #130101 from groeneai/iceberg-initial-default-129992)

#include <DataTypes/DataTypeTuple.h>
#include <DataTypes/DataTypeArray.h>
#include <DataTypes/DataTypeMap.h>
<<<<<<< HEAD
=======
#include <DataTypes/DataTypeNullable.h>
#include <Interpreters/convertFieldToType.h>
#include <Common/typeid_cast.h>
#include <DataTypes/DataTypeLowCardinality.h>
>>>>>>> 396cfed96d7f (Merge pull request #130101 from groeneai/iceberg-initial-default-129992)
#include <Columns/IColumn.h>
#include <Core/TypeId.h>

#include <Interpreters/Context.h>

namespace DB
{

namespace ErrorCodes
{
    extern const int LOGICAL_ERROR;
    extern const int ICEBERG_SPECIFICATION_VIOLATION;
<<<<<<< HEAD
=======
    extern const int TYPE_MISMATCH;
    extern const int INCORRECT_DATA;
>>>>>>> 396cfed96d7f (Merge pull request #130101 from groeneai/iceberg-initial-default-129992)
}

namespace Setting
{
    extern const SettingsBool use_query_condition_cache;
}

void ColumnMapper::setStorageColumnEncoding(std::unordered_map<String, Int64> && storage_encoding_)
{
    chassert(storage_encoding.empty());
    storage_encoding = std::move(storage_encoding_);
    for (const auto & [column_name, field_id] : storage_encoding)
        if (!field_id_to_clickhouse_name.emplace(field_id, column_name).second)
            throw Exception(ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION, "Duplicate field id {}", field_id);
}

<<<<<<< HEAD
std::pair<std::unordered_map<String, String>, std::unordered_map<String, String>> ColumnMapper::makeMapping(
    const std::unordered_map<Int64, String> & format_encoding) const
=======
String ColumnMapper::getIcebergParentPath(const String & path) const
{
    if (const String * struct_path = getIcebergStructPath(path))
        return *struct_path;
    /// A list element, map key or map value is named `element`, `key` or `value`.
    auto pos = path.rfind('.');
    return pos == String::npos ? String{} : path.substr(0, pos);
}

String ColumnMapper::getIcebergFieldPath(const String & path) const
{
    /// A subcolumn path does not name list elements and map keys and values (`l.x` is the field `x` of the elements of `l`).
    auto is_reached_through_structs = [&](String field)
    {
        for (const String * struct_path = getIcebergStructPath(field); struct_path; struct_path = getIcebergStructPath(field))
        {
            if (struct_path->empty())
                return true;
            field = *struct_path;
        }
        return false;
    };
    for (size_t end = path.size(); end != String::npos && end > 0; end = path.rfind('.', end - 1))
    {
        String prefix = path.substr(0, end);
        if (storage_encoding.contains(prefix) && is_reached_through_structs(prefix))
            return prefix;
    }
    return {};
}

UInt64 ColumnMapper::getIcebergInitialDefaultsHash() const
{
    if (iceberg_initial_defaults.empty())
        return 0;
    std::vector<std::pair<std::string_view, const Field *>> sorted;
    sorted.reserve(iceberg_initial_defaults.size());
    for (const auto & [path, initial_default] : iceberg_initial_defaults)
        sorted.emplace_back(path, &initial_default.value);
    std::sort(sorted.begin(), sorted.end());
    SipHash hash;
    hash.update(sorted.size());
    for (const auto & [path, field] : sorted)
    {
        hash.update(path.size());
        hash.update(path);
        applyVisitor(FieldVisitorHash(hash), *field);
    }
    return hash.get64();
}

/// `value` of the type `from` as a value of the type `to`, whose structs can have only some of the elements of the structs of
/// `from`, at any depth. A tuple cannot be converted to a tuple with fewer elements, so the elements are taken by name.
static Field projectIcebergInitialDefault(const Field & value, const DataTypePtr & from, const DataTypePtr & to)
{
    if (value.isNull())
        return convertFieldToTypeOrThrow(value, *to);

    const auto from_nested = removeNullable(from);
    const auto to_nested = removeNullable(to);
    const auto * from_tuple = typeid_cast<const DataTypeTuple *>(from_nested.get());
    const auto * to_tuple = typeid_cast<const DataTypeTuple *>(to_nested.get());
    if (from_tuple && to_tuple && from_tuple->hasExplicitNames() && to_tuple->hasExplicitNames()
        && value.getType() == Field::Types::Tuple)
    {
        const auto & elements = value.safeGet<Tuple>();
        Tuple result;
        result.reserve(to_tuple->getElements().size());
        for (size_t i = 0; i < to_tuple->getElements().size(); ++i)
        {
            const auto & name = to_tuple->getNameByPosition(i + 1);
            auto pos = from_tuple->tryGetPositionByName(name);
            if (!pos || *pos >= elements.size())
                throw Exception(
                    ErrorCodes::TYPE_MISMATCH, "Cannot read the Iceberg initial-default of type {} as {}: it has no element {}",
                    from->getName(), to->getName(), name);
            result.push_back(projectIcebergInitialDefault(elements[*pos], from_tuple->getElement(*pos), to_tuple->getElement(i)));
        }
        return result;
    }

    const auto * from_array = typeid_cast<const DataTypeArray *>(from_nested.get());
    const auto * to_array = typeid_cast<const DataTypeArray *>(to_nested.get());
    if (from_array && to_array && value.getType() == Field::Types::Array)
    {
        const auto & elements = value.safeGet<Array>();
        Array result;
        result.reserve(elements.size());
        for (const auto & element : elements)
            result.push_back(projectIcebergInitialDefault(element, from_array->getNestedType(), to_array->getNestedType()));
        return result;
    }

    const auto * from_map = typeid_cast<const DataTypeMap *>(from_nested.get());
    const auto * to_map = typeid_cast<const DataTypeMap *>(to_nested.get());
    if (from_map && to_map && value.getType() == Field::Types::Map)
    {
        const auto & entries = value.safeGet<Map>();
        Map result;
        result.reserve(entries.size());
        for (const auto & entry : entries)
        {
            const auto & key_value = entry.safeGet<Tuple>();
            result.push_back(Tuple{
                projectIcebergInitialDefault(key_value.at(0), from_map->getKeyType(), to_map->getKeyType()),
                projectIcebergInitialDefault(key_value.at(1), from_map->getValueType(), to_map->getValueType())});
        }
        return result;
    }

    return convertFieldToTypeOrThrow(value, *to);
}

std::optional<Field> ColumnMapper::getIcebergInitialDefault(const String & field, const String & path, const DataTypePtr & type) const
{
    auto it = iceberg_initial_defaults.find(field);
    if (it == iceberg_initial_defaults.end())
        return {};
    const auto & [value, field_type] = it->second;
    if (path == field)
        return projectIcebergInitialDefault(value, field_type, type);
    const String subcolumn_name = path.substr(field.size() + 1);
    auto subcolumn_type = field_type->tryGetSubcolumnType(subcolumn_name);
    if (!subcolumn_type)
        return {};
    auto column = field_type->createColumn();
    column->insert(value);
    auto subcolumn = field_type->getSubcolumn(subcolumn_name, std::move(column));
    return projectIcebergInitialDefault((*subcolumn)[0], subcolumn_type, type);
}

std::pair<ColumnNameMap, ColumnNameMap> ColumnMapper::makeMapping(
    const FieldIdToColumnName & format_encoding) const
>>>>>>> 396cfed96d7f (Merge pull request #130101 from groeneai/iceberg-initial-default-129992)
{
    std::unordered_map<String, String> clickhouse_to_parquet_names;
    std::unordered_map<String, String> parquet_names_to_clickhouse;
    for (const auto & [column_name, field_id] : storage_encoding)
    {
        if (auto it = format_encoding.find(field_id); it != format_encoding.end())
        {
            clickhouse_to_parquet_names[column_name] = it->second;
            parquet_names_to_clickhouse[it->second] = column_name;
        }
        else
        {
            clickhouse_to_parquet_names[column_name] = column_name;
            parquet_names_to_clickhouse[column_name] = column_name;
        }
    }
    return {clickhouse_to_parquet_names, parquet_names_to_clickhouse};
}

FormatFilterInfo::FormatFilterInfo(
    std::shared_ptr<const ActionsDAG> filter_actions_dag_,
    const ContextPtr & context_,
    ColumnMapperPtr column_mapper_,
    FilterDAGInfoPtr row_level_filter_,
    PrewhereInfoPtr prewhere_info_)
    : filter_actions_dag(filter_actions_dag_)
    , context(context_)
    , row_level_filter(std::move(row_level_filter_))
    , prewhere_info(std::move(prewhere_info_))
    , column_mapper(column_mapper_)
{
    bool use_query_condition_cache = context_->getSettingsRef()[Setting::use_query_condition_cache];
    if (use_query_condition_cache && filter_actions_dag)
    {
        const auto & outputs = filter_actions_dag->getOutputs();
        if (outputs.size() == 1 && VirtualColumnUtils::isDeterministic(outputs[0]))
            condition_hash = filter_actions_dag->getHash();
    }
}

FormatFilterInfo::FormatFilterInfo() = default;


bool FormatFilterInfo::hasFilter() const
{
    return filter_actions_dag || row_level_filter || prewhere_info;
}

namespace
{
    /// True if `base` already has a column that covers `name` - either `name` itself, or an
    /// ancestor of it (e.g. `t` covers subcolumn `t.a`). Requesting both the ancestor and the
    /// subcolumn from a format reader is redundant and some readers (e.g. Parquet's
    /// SchemaConverter) reject it as COLUMN_QUERIED_MORE_THAN_ONCE.
    bool isColumnCovered(const Block & base, const String & name)
    {
        if (base.has(name))
            return true;
        for (size_t pos = name.find('.'); pos != String::npos; pos = name.find('.', pos + 1))
            if (base.has(name.substr(0, pos)))
                return true;
        return false;
    }
}

Block FormatFilterInfo::buildKeyConditionInputs(
    Block base,
    const PrewhereInfoPtr & prewhere_info,
    const FilterDAGInfoPtr & row_level_filter)
{
    auto add_required = [&](const ActionsDAG & dag)
    {
        for (const auto & col : dag.getRequiredColumns())
            if (!isColumnCovered(base, col.name))
                base.insert({col.type->createColumn(), col.type, col.name});
    };
    if (row_level_filter)
        add_required(row_level_filter->actions);
    if (prewhere_info)
        add_required(prewhere_info->prewhere_actions);
    return base;
}

void FormatFilterInfo::initKeyConditionOnce(const Block & keys)
{
    std::call_once(
        init_flag,
        [&]
        {
            if (init_exception)
                std::rethrow_exception(copyMutableException(init_exception));

            try
            {
                if (!filter_actions_dag)
                    return;

                auto ctx = context.lock();
                if (!ctx)
                    throw Exception(ErrorCodes::LOGICAL_ERROR, "Context has expired");

                Block all_inputs = buildKeyConditionInputs(keys, prewhere_info, row_level_filter);
                /// `row_level_filter`/`prewhere_info` are usually derived from `filter_actions_dag`
                /// (the WHERE clause) and so normally reference a superset of its columns, but that's
                /// not guaranteed - e.g. in the data lake schema-changed path they may be null while
                /// `filter_actions_dag` alone still drives spatial/row-group pruning. Make sure its
                /// required columns (e.g. the geometry column) end up in `additional_columns` too, or
                /// pruning code that looks the column up in the sample block silently no-ops.
                for (const auto & col : filter_actions_dag->getRequiredColumns())
                    if (!isColumnCovered(all_inputs, col.name))
                        all_inputs.insert({col.type->createColumn(), col.type, col.name});
                for (const auto & col : all_inputs)
                    if (!keys.has(col.name))
                        additional_columns.insert(col);

                ColumnsWithTypeAndName columns = all_inputs.getColumnsWithTypeAndName();
                Names names;
                names.reserve(columns.size());
                for (const auto & col : columns)
                    names.push_back(col.name);

                ActionsDAGWithInversionPushDown inverted_dag(filter_actions_dag->getOutputs().front(), ctx, /* boolean_context */ true);
                key_condition = std::make_shared<const KeyCondition>(
                    inverted_dag, ctx, names,
                    std::make_shared<ExpressionActions>(ActionsDAG(columns)));
            }
            catch (...)
            {
                /// Store the original as an immutable template that is only ever read
                /// (copied), and hand this caller a private copy too. Otherwise this
                /// thread would keep mutating the stored object (via `addMessage` up the
                /// stack) while a concurrent caller copies it here - a data race.
                init_exception = std::current_exception();
                std::rethrow_exception(copyMutableException(init_exception));
            }
        });
}

}
