#pragma once

#include <gtest/gtest.h>

#include <DataTypes/DataTypeEnum.h>
#include <base/EnumReflection.h>

#include <cctype>

namespace DB::Cas::tests
{

/// Every enumerator of `E` is a value of the `Enum8` column type, under its own name (lower case if `lower_case`),
/// and the column has no other value.
template <typename E>
void expectEnum8CoversEnumerators(const DataTypePtr & type, bool lower_case = false)
{
    const auto * column = dynamic_cast<const DataTypeEnum8 *>(type.get());
    ASSERT_NE(column, nullptr) << type->getName();
    for (const E value : magic_enum::enum_values<E>())
    {
        String expected(magic_enum::enum_name(value));
        if (lower_case)
            for (char & c : expected)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        EXPECT_EQ(String(column->getNameForValue(static_cast<Int8>(value))), expected) << type->getName();
    }
    EXPECT_EQ(column->getValues().size(), magic_enum::enum_count<E>()) << type->getName();
}

}
