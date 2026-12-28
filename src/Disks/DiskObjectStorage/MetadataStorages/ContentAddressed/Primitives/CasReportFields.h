#pragma once
#include <base/types.h>
#include <base/EnumReflection.h>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace DB::Cas
{

/// One field table per command report feeds both the SQL result and the offline tool's line, so the
/// two surfaces share names, order and meaning.

/// The SQL type of a field. `NullableCount` is `NULL` where the value was not measured.
enum class ReportKind : uint8_t
{
    Count,          /// UInt64
    NullableCount,  /// Nullable(UInt64)
    Flag,           /// UInt8, cell 0 or 1
    Text,           /// String
    TextList,       /// Array(String)
    Enum,           /// Enum8 over `ReportField::labels`
    Label,          /// LowCardinality(String), cell is a String
};

struct ReportEnumLabel
{
    std::string_view label;
    int8_t number;
};

struct ReportEnumValue
{
    int8_t number;
    std::string_view label;
};

/// `std::monostate` is `NULL`.
using ReportCell = std::variant<std::monostate, uint64_t, String, ReportEnumValue, std::vector<String>>;

template <typename E>
std::span<const ReportEnumLabel> reportEnumLabels()
{
    static const std::vector<ReportEnumLabel> labels = []
    {
        std::vector<ReportEnumLabel> result;
        for (const auto & [value, name] : magic_enum::enum_entries<E>())
            result.push_back({name, static_cast<int8_t>(value)});
        return result;
    }();
    return labels;
}

template <typename E>
ReportCell reportEnumCell(E value)
{
    return ReportEnumValue{static_cast<int8_t>(value), magic_enum::enum_name(value)};
}

/// The cell of a `Label` field: the enumerator's name.
template <typename E>
ReportCell reportLabelCell(E value)
{
    return String(magic_enum::enum_name(value));
}

template <typename Report>
struct ReportField
{
    std::string_view name;
    ReportKind kind;
    ReportCell (*value)(const Report &);
    std::span<const ReportEnumLabel> labels;

    ReportField(std::string_view name_, ReportKind kind_, ReportCell (*value_)(const Report &),
                std::span<const ReportEnumLabel> labels_ = {})
        : name(name_), kind(kind_), value(value_), labels(labels_)
    {
    }
};

template <typename Report, auto Member>
ReportCell reportCount(const Report & report)
{
    return static_cast<uint64_t>(report.*Member);
}

template <typename Report, auto Member>
ReportCell reportFlag(const Report & report)
{
    return static_cast<uint64_t>(report.*Member ? 1 : 0);
}

template <typename Report, auto Member>
ReportCell reportText(const Report & report)
{
    return String(report.*Member);
}

template <typename Report, auto Member>
ReportCell reportTextList(const Report & report)
{
    return std::vector<String>(report.*Member);
}

inline String renderReportCell(const ReportCell & cell)
{
    struct Visitor
    {
        String operator()(std::monostate) const { return "NULL"; }
        String operator()(uint64_t value) const { return std::to_string(value); }
        String operator()(const String & value) const { return value; }
        String operator()(const ReportEnumValue & value) const { return String(value.label); }
        String operator()(const std::vector<String> &) const { return {}; }
    };
    return std::visit(Visitor{}, cell);
}

/// The `name`, `value` pairs of a report in table order, as the offline tools print them. A list cell yields
/// one pair per element and none when empty. A `NULL` cell yields no pair: an absent key is "not measured".
template <typename Report>
std::vector<std::pair<String, String>> reportKeyValues(std::span<const ReportField<Report>> fields, const Report & report)
{
    std::vector<std::pair<String, String>> pairs;
    for (const ReportField<Report> & field : fields)
    {
        const ReportCell cell = field.value(report);
        if (std::holds_alternative<std::monostate>(cell))
            continue;
        if (const auto * list = std::get_if<std::vector<String>>(&cell))
        {
            for (const String & element : *list)
                pairs.emplace_back(String(field.name), element);
            continue;
        }
        pairs.emplace_back(String(field.name), renderReportCell(cell));
    }
    return pairs;
}

/// `name=value` pairs of `reportKeyValues` on one line.
template <typename Report>
String formatReportKeyValues(std::span<const ReportField<Report>> fields, const Report & report)
{
    String line;
    for (const auto & [name, value] : reportKeyValues(fields, report))
    {
        if (!line.empty())
            line += ' ';
        line += name + '=' + value;
    }
    return line;
}

}
