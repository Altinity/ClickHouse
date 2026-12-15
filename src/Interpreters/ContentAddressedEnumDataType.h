#pragma once

#include <DataTypes/DataTypeEnum.h>
#include <base/EnumReflection.h>

#include <cctype>

namespace DB
{

/// `Enum8` with one value per enumerator of `E`, so a column cannot drift from its C++ enum.
/// `lower_case` is for a column whose labels are lower case words, which an enumerator cannot be (`inline`).
template <typename E, bool lower_case = false>
DataTypePtr enumDataType()
{
    DataTypeEnum8::Values values;
    for (const auto & [value, name] : magic_enum::enum_entries<E>())
    {
        String label(name);
        if constexpr (lower_case)
            for (char & c : label)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        values.emplace_back(std::move(label), static_cast<Int8>(value));
    }
    return std::make_shared<DataTypeEnum8>(std::move(values));
}

}
