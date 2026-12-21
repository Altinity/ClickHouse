#pragma once
#include <Columns/IColumn.h>
#include <Core/Field.h>
#include <Core/NamesAndTypes.h>
#include <DataTypes/DataTypeArray.h>
#include <DataTypes/DataTypeEnum.h>
#include <DataTypes/DataTypeLowCardinality.h>
#include <DataTypes/DataTypeNullable.h>
#include <DataTypes/DataTypeString.h>
#include <DataTypes/DataTypesNumber.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasReportFields.h>
#include <Storages/ColumnsDescription.h>
#include <base/defines.h>

#include <span>

namespace DB
{

/// SQL result of a `SYSTEM CAS` command: `disk_name`, then one column per field of the report's table.

inline DataTypePtr casReportDataType(const Cas::ReportKind kind, std::span<const Cas::ReportEnumLabel> labels)
{
    switch (kind)
    {
        case Cas::ReportKind::Count:
            return std::make_shared<DataTypeUInt64>();
        case Cas::ReportKind::NullableCount:
            return std::make_shared<DataTypeNullable>(std::make_shared<DataTypeUInt64>());
        case Cas::ReportKind::Flag:
            return std::make_shared<DataTypeUInt8>();
        case Cas::ReportKind::Text:
            return std::make_shared<DataTypeString>();
        case Cas::ReportKind::Label:
            return std::make_shared<DataTypeLowCardinality>(std::make_shared<DataTypeString>());
        case Cas::ReportKind::TextList:
            return std::make_shared<DataTypeArray>(std::make_shared<DataTypeString>());
        case Cas::ReportKind::Enum:
        {
            DataTypeEnum8::Values values;
            for (const Cas::ReportEnumLabel & label : labels)
                values.emplace_back(String(label.label), label.number);
            return std::make_shared<DataTypeEnum8>(std::move(values));
        }
    }
    UNREACHABLE();
}

template <typename Report>
ColumnsDescription casReportColumns(std::span<const Cas::ReportField<Report>> fields)
{
    NamesAndTypesList columns{{"disk_name", std::make_shared<DataTypeString>()}};
    for (const Cas::ReportField<Report> & field : fields)
        columns.emplace_back(String(field.name), casReportDataType(field.kind, field.labels));
    return ColumnsDescription{columns};
}

template <typename Report>
void appendCasReportRow(MutableColumns & res_columns, const String & disk_name, std::span<const Cas::ReportField<Report>> fields,
                        const Report & report)
{
    size_t i = 0;
    res_columns[i++]->insert(disk_name);
    for (const Cas::ReportField<Report> & field : fields)
    {
        const Cas::ReportCell cell = field.value(report);
        IColumn & column = *res_columns[i++];
        if (std::holds_alternative<std::monostate>(cell))
            column.insert(Field());
        else if (const auto * count = std::get_if<uint64_t>(&cell))
            column.insert(*count);
        else if (const auto * text = std::get_if<String>(&cell))
            column.insert(*text);
        else if (const auto * enum_value = std::get_if<Cas::ReportEnumValue>(&cell))
            column.insert(static_cast<Int8>(enum_value->number));
        else
        {
            Array list;
            for (const String & element : std::get<std::vector<String>>(cell))
                list.push_back(element);
            column.insert(std::move(list));
        }
    }
}

}
