#pragma once

#include <DataTypes/DataTypeEnum.h>
#include <base/EnumReflection.h>

namespace DB
{

/// `Enum8` with one value per enumerator of `E`, so a column cannot drift from its C++ enum.
template <typename E>
DataTypePtr enumDataType()
{
    DataTypeEnum8::Values values;
    for (const auto & [value, name] : magic_enum::enum_entries<E>())
        values.emplace_back(String(name), static_cast<Int8>(value));
    return std::make_shared<DataTypeEnum8>(std::move(values));
}

}
