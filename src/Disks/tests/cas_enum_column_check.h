#pragma once

#include <gtest/gtest.h>

#include <DataTypes/DataTypeEnum.h>
#include <base/EnumReflection.h>

namespace DB::Cas::tests
{

/// Every enumerator of `E` is a value of the `Enum8` column type, under its own name, and the column has no other value.
template <typename E>
void expectEnum8CoversEnumerators(const DataTypePtr & type)
{
    const auto * column = dynamic_cast<const DataTypeEnum8 *>(type.get());
    ASSERT_NE(column, nullptr) << type->getName();
    for (const E value : magic_enum::enum_values<E>())
        EXPECT_EQ(String(column->getNameForValue(static_cast<Int8>(value))), String(magic_enum::enum_name(value)))
            << type->getName();
    EXPECT_EQ(column->getValues().size(), magic_enum::enum_count<E>()) << type->getName();
}

}
