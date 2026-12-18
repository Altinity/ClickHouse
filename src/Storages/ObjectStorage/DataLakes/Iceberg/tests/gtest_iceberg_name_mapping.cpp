#include "config.h"

#if USE_AVRO

#include <gtest/gtest.h>

#include <Common/Exception.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/NameMapping.h>

#include <Poco/JSON/Parser.h>

namespace DB::ErrorCodes
{
extern const int ICEBERG_SPECIFICATION_VIOLATION;
}

using namespace DB;
using namespace DB::Iceberg;

namespace
{

Poco::JSON::Array::Ptr parseFields(const std::string & json)
{
    Poco::JSON::Parser parser;
    return parser.parse(json).extract<Poco::JSON::Array::Ptr>();
}

Poco::JSON::Object::Ptr parseObject(const std::string & json)
{
    Poco::JSON::Parser parser;
    return parser.parse(json).extract<Poco::JSON::Object::Ptr>();
}

const char * schema_ab = R"([
    {"id": 1, "name": "a", "required": false, "type": "int"},
    {"id": 2, "name": "b", "required": false, "type": "string"}
])";

const char * schema_a_renamed_b_c = R"([
    {"id": 1, "name": "a_new", "required": false, "type": "int"},
    {"id": 2, "name": "b", "required": false, "type": "string"},
    {"id": 3, "name": "c", "required": false, "type": "long"}
])";

}

TEST(IcebergNameMapping, BuildFromSchema)
{
    EXPECT_EQ(
        buildNameMapping(parseFields(schema_ab)),
        R"([{"field-id":1,"names":["a"]},{"field-id":2,"names":["b"]}])");
}

TEST(IcebergNameMapping, BuildNested)
{
    auto fields = parseFields(R"([
        {"id": 1, "name": "s", "required": false, "type": {"type": "struct", "fields": [
            {"id": 2, "name": "x", "required": false, "type": "int"}]}},
        {"id": 3, "name": "l", "required": false, "type": {"type": "list", "element-id": 4, "element": "int", "element-required": false}},
        {"id": 5, "name": "m", "required": false, "type": {"type": "map", "key-id": 6, "key": "string", "value-id": 7, "value": "int", "value-required": false}}
    ])");
    EXPECT_EQ(
        buildNameMapping(fields),
        R"([{"field-id":1,"fields":[{"field-id":2,"names":["x"]}],"names":["s"]},)"
        R"({"field-id":3,"fields":[{"field-id":4,"names":["element"]}],"names":["l"]},)"
        R"({"field-id":5,"fields":[{"field-id":6,"names":["key"]},{"field-id":7,"names":["value"]}],"names":["m"]}])");
}

TEST(IcebergNameMapping, MergeKeepsOldNamesAndAddsNewColumns)
{
    const auto mapping = buildNameMapping(parseFields(schema_ab));
    auto updated = mergeSchemaIntoNameMapping(mapping, parseFields(schema_a_renamed_b_c));
    ASSERT_TRUE(updated.has_value());
    EXPECT_EQ(*updated, R"([{"field-id":1,"names":["a","a_new"]},{"field-id":2,"names":["b"]},{"field-id":3,"names":["c"]}])");
}

TEST(IcebergNameMapping, MergeIsIdempotent)
{
    const auto mapping = buildNameMapping(parseFields(schema_ab));
    auto once = mergeSchemaIntoNameMapping(mapping, parseFields(schema_a_renamed_b_c));
    ASSERT_TRUE(once.has_value());
    EXPECT_FALSE(mergeSchemaIntoNameMapping(*once, parseFields(schema_a_renamed_b_c)).has_value());
}

TEST(IcebergNameMapping, MergeNestedField)
{
    auto before = parseFields(R"([
        {"id": 1, "name": "s", "required": false, "type": {"type": "struct", "fields": [
            {"id": 2, "name": "x", "required": false, "type": "int"}]}}
    ])");
    auto after = parseFields(R"([
        {"id": 1, "name": "s", "required": false, "type": {"type": "struct", "fields": [
            {"id": 2, "name": "x2", "required": false, "type": "int"},
            {"id": 3, "name": "y", "required": false, "type": "int"}]}}
    ])");
    auto updated = mergeSchemaIntoNameMapping(buildNameMapping(before), after);
    ASSERT_TRUE(updated.has_value());
    EXPECT_EQ(
        *updated,
        R"([{"field-id":1,"fields":[{"field-id":2,"names":["x","x2"]},{"field-id":3,"names":["y"]}],"names":["s"]}])");
}

TEST(IcebergNameMapping, UpdatePropertyOnlyWhenPresent)
{
    auto without_property = parseObject(R"({"properties": {"owner": "x"}})");
    EXPECT_FALSE(updateNameMappingProperty(without_property, parseFields(schema_ab)).has_value());
    EXPECT_FALSE(without_property->getObject("properties")->has(name_mapping_property));

    auto without_properties = parseObject(R"({})");
    EXPECT_FALSE(updateNameMappingProperty(without_properties, parseFields(schema_ab)).has_value());

    auto metadata = parseObject(R"({"properties": {}})");
    metadata->getObject("properties")->set(name_mapping_property, buildNameMapping(parseFields(schema_ab)));
    auto updated = updateNameMappingProperty(metadata, parseFields(schema_a_renamed_b_c));
    ASSERT_TRUE(updated.has_value());
    EXPECT_EQ(metadata->getObject("properties")->getValue<std::string>(name_mapping_property), *updated);
}

TEST(IcebergNameMapping, ParseFindsFieldsByEveryName)
{
    auto mapping = parseNameMapping(
        R"([{"field-id":1,"names":["a","a_new"]},{"field-id":2,"fields":[{"field-id":3,"names":["x"]}],"names":["s"]}])");
    ASSERT_NE(mapping->findField("a"), nullptr);
    EXPECT_EQ(mapping->findField("a")->field_id, 1);
    ASSERT_NE(mapping->findField("a_new"), nullptr);
    EXPECT_EQ(mapping->findField("a_new")->field_id, 1);
    EXPECT_EQ(mapping->findField("missing"), nullptr);

    const auto * s = mapping->findField("s");
    ASSERT_NE(s, nullptr);
    ASSERT_NE(s->findField("x"), nullptr);
    EXPECT_EQ(s->findField("x")->field_id, 3);
}

TEST(IcebergNameMapping, MergeMovesNameOfDroppedAndReaddedColumn)
{
    /// `b` (id 2) is dropped and added again (id 3): only the new field keeps the name.
    const auto mapping = buildNameMapping(parseFields(schema_ab));
    auto updated = mergeSchemaIntoNameMapping(mapping, parseFields(R"([
        {"id": 1, "name": "a", "required": false, "type": "int"},
        {"id": 3, "name": "b", "required": false, "type": "long"}
    ])"));
    ASSERT_TRUE(updated.has_value());
    EXPECT_EQ(*updated, R"([{"field-id":1,"names":["a"]},{"field-id":2,"names":[]},{"field-id":3,"names":["b"]}])");
}

TEST(IcebergNameMapping, MergeMovesNameOfSwappedColumns)
{
    /// RENAME a TO tmp, then RENAME b TO a.
    auto step1 = mergeSchemaIntoNameMapping(buildNameMapping(parseFields(schema_ab)), parseFields(R"([
        {"id": 1, "name": "tmp", "required": false, "type": "int"},
        {"id": 2, "name": "b", "required": false, "type": "string"}
    ])"));
    ASSERT_TRUE(step1.has_value());
    auto step2 = mergeSchemaIntoNameMapping(*step1, parseFields(R"([
        {"id": 1, "name": "tmp", "required": false, "type": "int"},
        {"id": 2, "name": "a", "required": false, "type": "string"}
    ])"));
    ASSERT_TRUE(step2.has_value());
    EXPECT_EQ(*step2, R"([{"field-id":1,"names":["tmp"]},{"field-id":2,"names":["b","a"]}])");
}

TEST(IcebergNameMapping, MergeMovesNestedName)
{
    auto before = parseFields(R"([
        {"id": 1, "name": "s", "required": false, "type": {"type": "struct", "fields": [
            {"id": 2, "name": "x", "required": false, "type": "int"}]}}
    ])");
    auto after = parseFields(R"([
        {"id": 1, "name": "s", "required": false, "type": {"type": "struct", "fields": [
            {"id": 3, "name": "x", "required": false, "type": "int"}]}}
    ])");
    auto updated = mergeSchemaIntoNameMapping(buildNameMapping(before), after);
    ASSERT_TRUE(updated.has_value());
    EXPECT_EQ(
        *updated,
        R"([{"field-id":1,"fields":[{"field-id":2,"names":[]},{"field-id":3,"names":["x"]}],"names":["s"]}])");
}

TEST(IcebergNameMapping, MergeKeepsEntriesWithoutFieldId)
{
    /// An entry without a field id maps a column of the files that is not in the schema. Adding a column
    /// of that name takes the name from it.
    auto updated = mergeSchemaIntoNameMapping(
        R"([{"names":["x","y"]},{"field-id":1,"names":["a"]}])",
        parseFields(R"([
            {"id": 1, "name": "a", "required": false, "type": "int"},
            {"id": 2, "name": "x", "required": false, "type": "int"}
        ])"));
    ASSERT_TRUE(updated.has_value());
    EXPECT_EQ(*updated, R"([{"names":["y"]},{"field-id":1,"names":["a"]},{"field-id":2,"names":["x"]}])");
}

TEST(IcebergNameMapping, ParseEntryWithoutFieldId)
{
    auto mapping = parseNameMapping(R"([{"names":["ignored"]},{"field-id":1,"names":["a"]}])");
    const auto * ignored = mapping->findField("ignored");
    ASSERT_NE(ignored, nullptr);
    EXPECT_FALSE(ignored->field_id.has_value());
    ASSERT_NE(mapping->findField("a"), nullptr);
    EXPECT_EQ(mapping->findField("a")->field_id, 1);
}

TEST(IcebergNameMapping, ParseRejectsNonArray)
{
    EXPECT_THROW(parseNameMapping(R"({"field-id": 1})"), Exception);
}

TEST(IcebergNameMapping, ParseRejectsMalformedValuesWithOneErrorNamingTheProperty)
{
    for (const String value :
         {R"({"x":1})",
          "[1]",
          "not json",
          R"([{"field-id":1,"names":[1]}])",
          R"([{"field-id":"1","names":["a"]}])",
          R"([{"field-id":1}])",
          R"([{"field-id":1,"names":"a"}])",
          R"([{"field-id":1,"names":["a"],"fields":{"x":1}}])",
          R"([{"field-id":1,"names":["a"],"fields":[{"field-id":2,"names":[2]}]}])"})
    {
        try
        {
            parseNameMapping(value);
            FAIL() << "A malformed name mapping was accepted: " << value;
        }
        catch (const Exception & e)
        {
            EXPECT_EQ(e.code(), ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION) << value << ": " << e.message();
            EXPECT_NE(e.message().find("schema.name-mapping.default"), String::npos) << value << ": " << e.message();
        }
    }
}

TEST(IcebergNameMapping, MergeRejectsMalformedExistingMapping)
{
    EXPECT_THROW(
        mergeSchemaIntoNameMapping(R"([1])", parseFields(R"([{"id": 1, "name": "a", "required": false, "type": "int"}])")), Exception);
}

#endif
