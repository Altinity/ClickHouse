#include "config.h"

#if USE_AVRO

#include <gtest/gtest.h>

#include <Common/Exception.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/NameMapping.h>

#include <Poco/JSON/Parser.h>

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

TEST(IcebergNameMapping, ParseRejectsNonArray)
{
    EXPECT_THROW(parseNameMapping(R"({"field-id": 1})"), Exception);
}

#endif
