#include <gtest/gtest.h>

#include <Core/Block.h>
#include <DataTypes/DataTypeFactory.h>
#include <DataTypes/IDataType.h>
#include <DataTypes/Serializations/ISerialization.h>
#include <Formats/FormatSettings.h>
#include <IO/ReadBufferFromString.h>
#include <IO/WriteBufferFromString.h>
#include <Storages/MergeTree/ExportPartitionUtils.h>
#include <Common/Exception.h>

#include <string>
#include <vector>

using namespace DB;

namespace DB::ErrorCodes
{
    extern const int CORRUPTED_DATA;
}

namespace
{

ColumnWithTypeAndName makeColumn(const String & name, const String & type_name, const String & text)
{
    const auto type = DataTypeFactory::instance().get(type_name);
    auto column = type->createColumn();
    ReadBufferFromString buf(text);
    type->getDefaultSerialization()->deserializeWholeText(*column, buf, FormatSettings{});
    return {std::move(column), type, name};
}

/// The default value of a `Nullable` type is NULL, which is not easy to spell in the text format of every type.
ColumnWithTypeAndName makeDefaultColumn(const String & name, const String & type_name)
{
    const auto type = DataTypeFactory::instance().get(type_name);
    auto column = type->createColumn();
    column->insertDefault();
    return {std::move(column), type, name};
}

String toBinary(const ColumnWithTypeAndName & column)
{
    WriteBufferFromOwnString buf;
    column.type->getDefaultSerialization()->serializeBinary(*column.column, 0, buf, FormatSettings{});
    buf.finalize();
    return buf.str();
}

String toText(const ColumnWithTypeAndName & column)
{
    WriteBufferFromOwnString buf;
    column.type->getDefaultSerialization()->serializeText(*column.column, 0, buf, FormatSettings{});
    buf.finalize();
    return buf.str();
}

/// The restored column must be the same value of the same type, bit for bit.
void expectSameColumn(const ColumnWithTypeAndName & expected, const ColumnWithTypeAndName & actual)
{
    EXPECT_EQ(expected.name, actual.name);
    EXPECT_EQ(expected.type->getName(), actual.type->getName());
    EXPECT_TRUE(expected.type->equals(*actual.type));
    ASSERT_EQ(actual.column->size(), 1u);
    EXPECT_EQ(toBinary(expected), toBinary(actual)) << "type " << expected.type->getName();
    EXPECT_EQ(toText(expected), toText(actual)) << "type " << expected.type->getName();
}

void expectRoundTrip(const Block & block)
{
    const auto serialized = ExportPartitionUtils::serializePartitionSourceBlock(block);
    const auto restored = ExportPartitionUtils::deserializePartitionSourceBlock(serialized);

    ASSERT_EQ(restored.columns(), block.columns()) << serialized;
    for (size_t i = 0; i < block.columns(); ++i)
        expectSameColumn(block.getByPosition(i), restored.getByPosition(i));
}

void expectRoundTrip(const ColumnWithTypeAndName & column)
{
    Block block;
    block.insert(column);
    expectRoundTrip(block);
}

void expectCorrupted(const String & serialized)
{
    try
    {
        ExportPartitionUtils::deserializePartitionSourceBlock(serialized);
    }
    catch (const Exception & e)
    {
        EXPECT_EQ(e.code(), ErrorCodes::CORRUPTED_DATA) << serialized << ": " << e.message();
        return;
    }
    FAIL() << "Expected CORRUPTED_DATA for " << serialized;
}

}

/// The types a partition key can be made of. The values are the extremes and the awkward ones.
TEST(ExportPartitionSourceBlock, RoundTripPerType)
{
    const std::vector<std::pair<String, String>> cases = {
        {"UInt8", "255"},
        {"UInt16", "65535"},
        {"UInt32", "4294967295"},
        {"UInt64", "18446744073709551615"},
        {"UInt128", "340282366920938463463374607431768211455"},
        {"UInt256", "115792089237316195423570985008687907853269984665640564039457584007913129639935"},
        {"Int8", "-128"},
        {"Int16", "-32768"},
        {"Int32", "-2147483648"},
        {"Int64", "-9223372036854775808"},
        {"Int64", "9223372036854775807"},
        {"Int128", "-170141183460469231731687303715884105728"},
        {"Int256", "-57896044618658097711785492504343953926634992332820282019728792003956564819968"},
        {"Float32", "1.5"},
        {"Float32", "-0"},
        {"Float32", "nan"},
        {"Float64", "-0"},
        {"Float64", "-inf"},
        {"Float64", "1.7976931348623157e308"},
        {"Bool", "true"},
        {"Decimal(9, 2)", "-1234567.89"},
        {"Decimal(18, 4)", "99999999999999.9999"},
        {"Decimal(38, 10)", "-1234567890123456789012345678.0123456789"},
        {"Decimal(76, 20)", "1.00000000000000000001"},
        {"Date", "1970-01-01"},
        {"Date", "2024-03-20"},
        {"Date", "2149-06-06"},
        {"Date32", "1900-01-01"},
        {"Date32", "2299-12-31"},
        {"DateTime", "2024-03-20 23:59:59"},
        {"DateTime('UTC')", "2024-03-20 23:59:59"},
        {"DateTime('Asia/Tokyo')", "2024-03-20 23:59:59"},
        {"DateTime('Asia/Kolkata')", "2024-03-20 00:00:00"},
        {"DateTime('Pacific/Chatham')", "2024-03-20 23:59:59"},
        {"DateTime('Australia/Lord_Howe')", "2024-04-07 01:45:00"},
        {"DateTime('America/Sao_Paulo')", "2024-03-20 12:00:00"},
        /// 01:30 happens twice on that day in New York. Both instants must survive, so a time zone dependent text form is no good.
        {"DateTime('America/New_York')", "2024-11-03 01:30:00"},
        /// 02:30 does not happen at all on that day in New York.
        {"DateTime('America/New_York')", "2024-03-10 02:30:00"},
        {"DateTime('Europe/Berlin')", "2024-10-27 02:30:00"},
        {"DateTime64(0, 'UTC')", "2024-03-20 23:59:59"},
        {"DateTime64(3)", "2024-03-20 23:59:59.123"},
        {"DateTime64(3, 'Europe/Berlin')", "2024-10-27 02:30:00.999"},
        {"DateTime64(6, 'America/New_York')", "2024-11-03 01:30:00.123456"},
        {"DateTime64(9, 'Asia/Kolkata')", "2200-01-01 00:00:00.123456789"},
        {"DateTime64(3, 'UTC')", "1969-12-31 23:59:59.999"},
        {"DateTime64(9, 'UTC')", "1900-01-01 00:00:00.000000001"},
        {"Time", "12:34:56"},
        {"Time64(3)", "12:34:56.789"},
        {"String", ""},
        {"String", "plain"},
        {"String", String("with\0zero and \xff\xfe bytes", 22)},
        {"String", String(100000, 'x')},
        {"FixedString(5)", "ab"},
        {"FixedString(4)", "abcd"},
        {"LowCardinality(String)", "low"},
        {"LowCardinality(Date)", "2024-03-20"},
        {"UUID", "61f0c404-5cb3-11e7-907b-a6006ad3dba0"},
        {"UUID", "00000000-0000-0000-0000-000000000000"},
        {"IPv4", "192.168.0.1"},
        {"IPv6", "2001:db8::1"},
        {"Enum8('a' = -128, 'b' = 127)", "b"},
        {"Enum16('red' = 1, 'green' = 300)", "green"},
        {"Nullable(Int64)", "42"},
        {"Nullable(DateTime64(3, 'Asia/Tokyo'))", "2024-03-20 23:59:59.123"},
        {"Nullable(String)", "text"},
        {"LowCardinality(Nullable(String))", "text"},
        {"Array(Int32)", "[1,2,3]"},
        {"Array(Nullable(Int32))", "[1,NULL,3]"},
        {"Tuple(Int32, String)", "(1,'a')"},
        {"Tuple(a Date, b DateTime('Asia/Tokyo'))", "('2024-03-20','2024-03-20 23:59:59')"},
        {"Map(String, Int32)", "{'a':1}"},
    };

    for (const auto & [type_name, text] : cases)
    {
        SCOPED_TRACE(type_name + " " + text.substr(0, 40));
        expectRoundTrip(makeColumn("c", type_name, text));
    }
}

TEST(ExportPartitionSourceBlock, RoundTripNull)
{
    for (const String type_name : {
             "Nullable(Int64)",
             "Nullable(Date)",
             "Nullable(DateTime('America/New_York'))",
             "Nullable(DateTime64(9, 'Asia/Tokyo'))",
             "Nullable(String)",
             "Nullable(UUID)",
             "Nullable(Decimal(18, 4))",
             "LowCardinality(Nullable(String))"})
    {
        SCOPED_TRACE(type_name);
        const auto column = makeDefaultColumn("c", type_name);
        expectRoundTrip(column);

        /// It has to stay a NULL, not become a default value of the nested type.
        const auto restored = ExportPartitionUtils::deserializePartitionSourceBlock(
            ExportPartitionUtils::serializePartitionSourceBlock(Block{column}));
        EXPECT_TRUE((*restored.getByPosition(0).column)[0].isNull());
    }
}

/// The names of the columns are the ones of the partition key, with subcolumn names among them, and are kept in their order.
TEST(ExportPartitionSourceBlock, RoundTripMultipleColumns)
{
    Block block;
    block.insert(makeColumn("event_date", "Date", "2024-03-20"));
    block.insert(makeColumn("event_time", "DateTime64(3, 'America/New_York')", "2024-11-03 01:30:00.123"));
    block.insert(makeColumn("region", "LowCardinality(String)", "eu-west"));
    block.insert(makeColumn("t.a", "Int32", "-7"));
    block.insert(makeDefaultColumn("maybe", "Nullable(UUID)"));
    block.insert(makeColumn("with \"quotes\" and \\ and unicode \xd0\x96", "UInt8", "1"));
    expectRoundTrip(block);
}

TEST(ExportPartitionSourceBlock, RoundTripEmptyBlock)
{
    /// A source without a partition key.
    const auto serialized = ExportPartitionUtils::serializePartitionSourceBlock(Block{});
    EXPECT_EQ(serialized, "[]");
    EXPECT_EQ(ExportPartitionUtils::deserializePartitionSourceBlock(serialized).columns(), 0u);
}

TEST(ExportPartitionSourceBlock, ReadsValueWithoutDisplay)
{
    /// `display` is only there to make the manifest readable, the value alone decides. UInt64 1 is `01 01`.
    const auto block = ExportPartitionUtils::deserializePartitionSourceBlock(R"([{"name":"a","type":"UInt64","value":"AQE="}])");
    ASSERT_EQ(block.columns(), 1u);
    EXPECT_EQ((*block.getByPosition(0).column)[0].safeGet<UInt64>(), 1u);
}

/// A corrupt value must be reported as such, not dereference a null pointer or throw something unrelated.
TEST(ExportPartitionSourceBlock, MalformedIsCorrupted)
{
    expectCorrupted("{}");
    expectCorrupted(R"({"name":"a","type":"UInt64","value":"AQE="})");
    expectCorrupted("[1]");
    expectCorrupted(R"(["x"])");
    expectCorrupted("[null]");
    expectCorrupted("[[]]");
    expectCorrupted(R"([{"type":"UInt64","value":"AQE="}])");
    expectCorrupted(R"([{"name":"a","value":"AQE="}])");
    expectCorrupted(R"([{"name":"a","type":"UInt64"}])");
    /// A trailing byte after the value.
    expectCorrupted(R"([{"name":"a","type":"UInt64","value":"AQEA"}])");
}
