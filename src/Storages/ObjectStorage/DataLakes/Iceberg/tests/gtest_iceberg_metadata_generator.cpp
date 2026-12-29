#include "config.h"

#if USE_AVRO

#include <gtest/gtest.h>

#include <Common/Exception.h>
#include <Common/tests/gtest_global_context.h>
#include <DataTypes/DataTypeNullable.h>
#include <DataTypes/DataTypesNumber.h>
#include <DataTypes/DataTypeString.h>
#include <DataTypes/DataTypeTuple.h>
#include <DataTypes/DataTypeVariant.h>
#include <IO/CompressionMethod.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Constant.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/FileNamesGenerator.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/MetadataGenerator.h>
#include <Poco/JSON/Array.h>
#include <Poco/JSON/Object.h>
#include <Poco/JSON/Parser.h>

using namespace DB;
using namespace DB::Iceberg;

namespace DB::ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int ICEBERG_SPECIFICATION_VIOLATION;
}

namespace
{

/// Minimal V2 table metadata with all spec-optional arrays present, modelled on
/// what createEmptyMetadataFile writes for a ClickHouse-created empty table.
Poco::JSON::Object::Ptr makeMinimalV2Metadata()
{
    Poco::JSON::Object::Ptr metadata = new Poco::JSON::Object;
    metadata->set(Iceberg::f_format_version, 2);
    metadata->set(Iceberg::f_current_schema_id, 0);
    metadata->set(Iceberg::f_last_sequence_number, 0);
    metadata->set(Iceberg::f_current_snapshot_id, -1);

    metadata->set(Iceberg::f_refs, Poco::JSON::Object::Ptr(new Poco::JSON::Object));

    metadata->set(Iceberg::f_snapshots, Poco::JSON::Array::Ptr(new Poco::JSON::Array));
    metadata->set(Iceberg::f_snapshot_log, Poco::JSON::Array::Ptr(new Poco::JSON::Array));
    metadata->set(Iceberg::f_metadata_log, Poco::JSON::Array::Ptr(new Poco::JSON::Array));
    return metadata;
}

void appendSnapshot(Poco::JSON::Object::Ptr metadata, Int64 parent_snapshot_id = -1, std::optional<UInt64> metadata_previous_versions_max = std::nullopt)
{
    FileNamesGenerator generator("s3://bucket/table", /*use_uuid_in_metadata=*/ false, CompressionMethod::None, "Parquet");
    generator.setVersion(1);
    auto metadata_info = generator.generateMetadataPathWithInfo();
    MetadataGenerator(metadata, metadata_previous_versions_max).generateNextMetadata(
        generator,
        metadata_info.path,
        parent_snapshot_id,
        /*added_files=*/ 1,
        /*added_records=*/ 1,
        /*added_files_size=*/ 100,
        /*num_partitions=*/ 1,
        /*added_delete_files=*/ 0,
        /*num_deleted_rows=*/ 0);
}

/// Generate one snapshot with explicit delete-file / operation parameters and return its `operation` summary field.
String snapshotOperation(
    Poco::JSON::Object::Ptr metadata,
    Int64 added_delete_files,
    Int64 num_deleted_rows,
    MetadataGenerator::SnapshotOperation operation = MetadataGenerator::SnapshotOperation::Append)
{
    FileNamesGenerator generator("s3://bucket/table", /*use_uuid_in_metadata=*/ false, CompressionMethod::None, "Parquet");
    generator.setVersion(1);
    auto metadata_info = generator.generateMetadataPathWithInfo();
    auto result = MetadataGenerator(metadata, /* metadata_previous_versions_max */ std::nullopt).generateNextMetadata(
        generator,
        metadata_info.path,
        /*parent_snapshot_id=*/ -1,
        /*added_files=*/ 1,
        /*added_records=*/ 1,
        /*added_files_size=*/ 100,
        /*num_partitions=*/ 1,
        added_delete_files,
        num_deleted_rows,
        /*user_defined_snapshot_id=*/ std::nullopt,
        /*user_defined_timestamp=*/ std::nullopt,
        operation);
    return result.snapshot->getObject(Iceberg::f_summary)->getValue<String>(Iceberg::f_operation);
}

void callManifestOnlySnapshot(Poco::JSON::Object::Ptr metadata, Int64 parent_snapshot_id)
{
    FileNamesGenerator generator("s3://bucket/table", /*use_uuid_in_metadata=*/ false, CompressionMethod::None, "Parquet");
    generator.setVersion(1);
    auto metadata_info = generator.generateMetadataPathWithInfo();
    MetadataGenerator(metadata, /* metadata_previous_versions_max */ std::nullopt).generateManifestOnlySnapshot(generator, metadata_info.path, parent_snapshot_id);
}

}

/// A plain data append (no deleted rows) must be labelled `append`.
TEST(IcebergMetadataGenerator, AppendOperationForInsert)
{
    auto metadata = makeMinimalV2Metadata();
    EXPECT_EQ(snapshotOperation(metadata, /*added_delete_files=*/ 0, /*num_deleted_rows=*/ 0), Iceberg::f_append);
}

TEST(IcebergMetadataGenerator, RenameAfterReactivatingOlderSchema)
{
    auto metadata = Poco::JSON::Parser().parse(R"json({
        "format-version": 2,
        "last-column-id": 2,
        "current-schema-id": 0,
        "schemas": [
            {"type": "struct", "schema-id": 0, "fields": [
                {"id": 1, "name": "id", "type": "int", "required": true}
            ]},
            {"type": "struct", "schema-id": 1, "fields": [
                {"id": 1, "name": "id", "type": "int", "required": true},
                {"id": 2, "name": "x", "type": "int", "required": false}
            ]}
        ]
    })json").extract<Poco::JSON::Object::Ptr>();

    MetadataGenerator(metadata, std::nullopt).generateRenameColumnMetadata("id", "renamed_id");

    const auto schemas = metadata->getArray(Iceberg::f_schemas);
    ASSERT_EQ(schemas->size(), 3u);
    EXPECT_EQ(schemas->getObject(0)->getValue<Int32>(Iceberg::f_schema_id), 0);
    EXPECT_EQ(schemas->getObject(1)->getValue<Int32>(Iceberg::f_schema_id), 1);
    EXPECT_EQ(metadata->getValue<Int32>(Iceberg::f_current_schema_id), 2);
    const auto new_schema = schemas->getObject(2);
    EXPECT_EQ(new_schema->getValue<Int32>(Iceberg::f_schema_id), 2);
    const auto fields = new_schema->getArray(Iceberg::f_fields);
    ASSERT_EQ(fields->size(), 1u);
    EXPECT_EQ(fields->getObject(0)->getValue<String>(Iceberg::f_name), "renamed_id");
}

/// A merge-on-read DELETE writes position-delete files, so its snapshot must be labelled `overwrite`
/// (Iceberg spec). This is what system.iceberg_history reports and what expire_snapshots relies on.
TEST(IcebergMetadataGenerator, OverwriteOperationForDelete)
{
    auto metadata = makeMinimalV2Metadata();
    EXPECT_EQ(snapshotOperation(metadata, /*added_delete_files=*/ 1, /*num_deleted_rows=*/ 5), Iceberg::f_overwrite);
}

/// An explicit `Replace` (manifest rewrite / compaction) stays `replace` regardless of delete counters.
TEST(IcebergMetadataGenerator, ReplaceOperationIsPreserved)
{
    auto metadata = makeMinimalV2Metadata();
    EXPECT_EQ(
        snapshotOperation(
            metadata, /*added_delete_files=*/ 1, /*num_deleted_rows=*/ 5, MetadataGenerator::SnapshotOperation::Replace),
        Iceberg::f_replace);
}

/// TRUNCATE commits a metadata-only snapshot that adds nothing and removes everything, so it must be
/// labelled `delete` rather than falling through to `append` on its zeroed counters.
TEST(IcebergMetadataGenerator, DeleteOperationForTruncate)
{
    auto metadata = makeMinimalV2Metadata();
    EXPECT_EQ(
        snapshotOperation(
            metadata, /*added_delete_files=*/ 0, /*num_deleted_rows=*/ 0, MetadataGenerator::SnapshotOperation::Delete),
        Iceberg::f_delete);
}

/// snapshots / metadata-log / snapshot-log are optional per the Iceberg spec, so external
/// engines may produce empty-table metadata that omits any of them. generateNextMetadata must
/// seed them rather than abort: a missing snapshots throws Poco::InvalidAccessException (empty
/// Var extracted in getParentSnapshot), a missing log array dereferences a null Array::Ptr
/// (Poco::NullPointerException, "Null pointer").
///
/// The exception is a missing `snapshots` combined with a live current snapshot: the commit
/// preserves previous table contents by locating the parent snapshot's manifest list in
/// `snapshots`, so seeding an empty list there would silently drop all previous data. Such
/// self-contradictory metadata must keep failing, with a spec-violation error.

TEST(IcebergMetadataGenerator, AppendsSnapshotWhenAllOptionalArraysPresent)
{
    auto metadata = makeMinimalV2Metadata();
    EXPECT_NO_THROW(appendSnapshot(metadata));
    EXPECT_EQ(metadata->getArray(Iceberg::f_snapshots)->size(), 1u);
}

TEST(IcebergMetadataGenerator, AppendsSnapshotWhenSnapshotsArrayMissing)
{
    auto metadata = makeMinimalV2Metadata();
    metadata->remove(Iceberg::f_snapshots);
    EXPECT_NO_THROW(appendSnapshot(metadata));
    EXPECT_EQ(metadata->getArray(Iceberg::f_snapshots)->size(), 1u);
}

TEST(IcebergMetadataGenerator, AppendsSnapshotWhenMetadataLogMissing)
{
    auto metadata = makeMinimalV2Metadata();
    metadata->remove(Iceberg::f_metadata_log);
    EXPECT_NO_THROW(appendSnapshot(metadata));
    EXPECT_EQ(metadata->getArray(Iceberg::f_metadata_log)->size(), 1u);
}

TEST(IcebergMetadataGenerator, AppendsSnapshotWhenSnapshotLogMissing)
{
    auto metadata = makeMinimalV2Metadata();
    metadata->remove(Iceberg::f_snapshot_log);
    EXPECT_NO_THROW(appendSnapshot(metadata));
    EXPECT_EQ(metadata->getArray(Iceberg::f_snapshot_log)->size(), 1u);
}

TEST(IcebergMetadataGenerator, AppendsSnapshotWhenAllOptionalArraysMissing)
{
    auto metadata = makeMinimalV2Metadata();
    metadata->remove(Iceberg::f_snapshots);
    metadata->remove(Iceberg::f_metadata_log);
    metadata->remove(Iceberg::f_snapshot_log);
    EXPECT_NO_THROW(appendSnapshot(metadata));
}

TEST(IcebergMetadataGenerator, ThrowsWhenSnapshotsArrayMissingButParentSnapshotExists)
{
    auto metadata = makeMinimalV2Metadata();
    metadata->set(Iceberg::f_current_snapshot_id, 42);
    metadata->remove(Iceberg::f_snapshots);
    try
    {
        appendSnapshot(metadata, /*parent_snapshot_id=*/ 42);
        FAIL() << "Expected ICEBERG_SPECIFICATION_VIOLATION";
    }
    catch (const DB::Exception & e)
    {
        EXPECT_EQ(e.code(), DB::ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION);
    }
    EXPECT_FALSE(metadata->has(Iceberg::f_snapshots));
}

/// `refs` is optional per the Iceberg spec too, so a manifest-only rewrite (OPTIMIZE ... MANIFEST)
/// must seed it. isObject is asserted, not just the absence of a throw: it matches on the same
/// typeid(Object::Ptr) as getObject, so it also rejects seeding a raw Poco::JSON::Object pointer.
TEST(IcebergMetadataGenerator, ManifestOnlySnapshotWhenRefsMissing)
{
    auto metadata = makeMinimalV2Metadata();
    ASSERT_NO_THROW(appendSnapshot(metadata));
    ASSERT_EQ(metadata->getArray(Iceberg::f_snapshots)->size(), 1u);
    auto parent_snapshot_id
        = metadata->getArray(Iceberg::f_snapshots)->getObject(0)->getValue<Int64>(Iceberg::f_metadata_snapshot_id);

    metadata->remove(Iceberg::f_refs);
    EXPECT_NO_THROW(callManifestOnlySnapshot(metadata, parent_snapshot_id));

    EXPECT_TRUE(metadata->isObject(Iceberg::f_refs));
    ASSERT_FALSE(metadata->getObject(Iceberg::f_refs).isNull());
    ASSERT_TRUE(metadata->getObject(Iceberg::f_refs)->has(Iceberg::f_main));
    EXPECT_EQ(
        metadata->getObject(Iceberg::f_refs)->getObject(Iceberg::f_main)->getValue<Int64>(Iceberg::f_metadata_snapshot_id),
        metadata->getValue<Int64>(Iceberg::f_current_snapshot_id));
}

static Poco::JSON::Object::Ptr makeMetadataWithLog(size_t entries)
{
    auto metadata = makeMinimalV2Metadata();
    auto metadata_log = metadata->getArray(Iceberg::f_metadata_log);
    for (size_t i = 0; i < entries; ++i)
    {
        Poco::JSON::Object::Ptr entry = new Poco::JSON::Object;
        entry->set(Iceberg::f_metadata_file, "old" + std::to_string(i));
        entry->set(Iceberg::f_timestamp_ms, static_cast<Int64>(i));
        metadata_log->add(entry);
    }
    return metadata;
}

static std::vector<String> metadataLogFiles(Poco::JSON::Object::Ptr metadata)
{
    std::vector<String> files;
    auto metadata_log = metadata->getArray(Iceberg::f_metadata_log);
    for (size_t i = 0; i < metadata_log->size(); ++i)
        files.push_back(metadata_log->getObject(static_cast<UInt32>(i))->getValue<String>(Iceberg::f_metadata_file));
    return files;
}

TEST(IcebergMetadataGenerator, MetadataLogDropsOldestEntries)
{
    auto metadata = makeMetadataWithLog(5);
    appendSnapshot(metadata, /*parent_snapshot_id=*/ -1, /*metadata_previous_versions_max=*/ 3);
    auto files = metadataLogFiles(metadata);
    ASSERT_EQ(files.size(), 3u);
    EXPECT_EQ(files[0], "old3");
    EXPECT_EQ(files[1], "old4");
    EXPECT_NE(files[2].find("v1"), String::npos);
}

TEST(IcebergMetadataGenerator, MetadataLogDropsOneEntryAtLimit)
{
    auto metadata = makeMetadataWithLog(3);
    appendSnapshot(metadata, /*parent_snapshot_id=*/ -1, /*metadata_previous_versions_max=*/ 3);
    auto files = metadataLogFiles(metadata);
    ASSERT_EQ(files.size(), 3u);
    EXPECT_EQ(files[0], "old1");
    EXPECT_EQ(files[1], "old2");
    EXPECT_NE(files[2].find("v1"), String::npos);
}

TEST(IcebergMetadataGenerator, MetadataLogIsUnboundedWithoutLimit)
{
    auto metadata = makeMetadataWithLog(5);
    appendSnapshot(metadata, /*parent_snapshot_id=*/ -1, /*metadata_previous_versions_max=*/ std::nullopt);
    EXPECT_EQ(metadataLogFiles(metadata).size(), 6u);
}

TEST(IcebergMetadataGenerator, MetadataLogIsUnboundedWithMaxLimit)
{
    auto metadata = makeMetadataWithLog(5);
    appendSnapshot(metadata, /*parent_snapshot_id=*/ -1, /*metadata_previous_versions_max=*/ std::numeric_limits<UInt64>::max());
    EXPECT_EQ(metadataLogFiles(metadata).size(), 6u);
}

TEST(IcebergMetadataGenerator, MetadataLogTablePropertyTakesPrecedence)
{
    auto metadata = makeMetadataWithLog(5);
    Poco::JSON::Object::Ptr properties = new Poco::JSON::Object;
    properties->set(Iceberg::f_metadata_previous_versions_max, "2");
    metadata->set(Iceberg::f_properties, properties);
    appendSnapshot(metadata, /*parent_snapshot_id=*/ -1, /*metadata_previous_versions_max=*/ std::nullopt);
    auto files = metadataLogFiles(metadata);
    ASSERT_EQ(files.size(), 3u);
    EXPECT_EQ(files[0], "old3");
    EXPECT_EQ(files[1], "old4");
}

TEST(IcebergMetadataGenerator, MetadataLogTablePropertyKeepsAtLeastOneEntry)
{
    auto metadata = makeMetadataWithLog(5);
    Poco::JSON::Object::Ptr properties = new Poco::JSON::Object;
    properties->set(Iceberg::f_metadata_previous_versions_max, "0");
    metadata->set(Iceberg::f_properties, properties);
    appendSnapshot(metadata, /*parent_snapshot_id=*/ -1, /*metadata_previous_versions_max=*/ 100);
    auto files = metadataLogFiles(metadata);
    ASSERT_EQ(files.size(), 2u);
    EXPECT_EQ(files[0], "old4");
    EXPECT_NE(files[1].find("v1"), String::npos);
}

namespace
{

Poco::JSON::Object::Ptr makeMinimalMetadata(Int32 current_schema_id, Int32 last_column_id)
{
    auto metadata = Poco::JSON::Object::Ptr(new Poco::JSON::Object);
    metadata->set(f_format_version, 2);
    metadata->set(f_current_schema_id, current_schema_id);
    metadata->set(f_last_column_id, last_column_id);

    auto schemas = Poco::JSON::Array::Ptr(new Poco::JSON::Array);
    auto schema = Poco::JSON::Object::Ptr(new Poco::JSON::Object);
    schema->set(f_schema_id, current_schema_id);
    schema->set(f_type, "struct");

    auto fields = Poco::JSON::Array::Ptr(new Poco::JSON::Array);
    auto field = Poco::JSON::Object::Ptr(new Poco::JSON::Object);
    field->set(f_id, 1);
    field->set(f_name, "x");
    field->set(f_required, true);
    field->set(f_type, "int");
    fields->add(field);
    schema->set(f_fields, fields);
    schemas->add(schema);
    metadata->set(f_schemas, schemas);

    return metadata;
}

Poco::JSON::Object::Ptr makeMetadataWithGap()
{
    auto metadata = Poco::JSON::Object::Ptr(new Poco::JSON::Object);
    metadata->set(f_format_version, 2);
    metadata->set(f_current_schema_id, 0);
    metadata->set(f_last_column_id, 2);

    auto schemas = Poco::JSON::Array::Ptr(new Poco::JSON::Array);

    auto schema0 = Poco::JSON::Object::Ptr(new Poco::JSON::Object);
    schema0->set(f_schema_id, 0);
    schema0->set(f_type, "struct");
    auto fields0 = Poco::JSON::Array::Ptr(new Poco::JSON::Array);
    auto field_x = Poco::JSON::Object::Ptr(new Poco::JSON::Object);
    field_x->set(f_id, 1);
    field_x->set(f_name, "x");
    field_x->set(f_required, true);
    field_x->set(f_type, "int");
    fields0->add(field_x);
    auto field_y = Poco::JSON::Object::Ptr(new Poco::JSON::Object);
    field_y->set(f_id, 2);
    field_y->set(f_name, "y");
    field_y->set(f_required, false);
    field_y->set(f_type, "string");
    fields0->add(field_y);
    schema0->set(f_fields, fields0);
    schemas->add(schema0);

    // Simulate a historical schema with id=5 (higher than current-schema-id=0)
    auto schema5 = Poco::JSON::Object::Ptr(new Poco::JSON::Object);
    schema5->set(f_schema_id, 5);
    schema5->set(f_type, "struct");
    auto fields5 = Poco::JSON::Array::Ptr(new Poco::JSON::Array);
    fields5->add(field_x);
    schema5->set(f_fields, fields5);
    schemas->add(schema5);

    metadata->set(f_schemas, schemas);
    return metadata;
}

/// Everything a schema-changing ALTER is allowed to touch, so a test can assert that a
/// rejected one touched nothing.
struct SchemaState
{
    Int32 current_schema_id;
    size_t schema_count;
};

SchemaState readSchemaState(const Poco::JSON::Object::Ptr & metadata)
{
    return {metadata->getValue<Int32>(f_current_schema_id), metadata->getArray(f_schemas)->size()};
}

void expectSchemaUnchanged(const Poco::JSON::Object::Ptr & metadata, const SchemaState & before)
{
    const auto after = readSchemaState(metadata);
    EXPECT_EQ(after.current_schema_id, before.current_schema_id);
    EXPECT_EQ(after.schema_count, before.schema_count);
}

void expectDropRejected(const Poco::JSON::Object::Ptr & metadata, const String & column)
{
    const auto before = readSchemaState(metadata);
    MetadataGenerator gen(metadata, std::nullopt);
    try
    {
        gen.generateDropColumnMetadata(column);
        FAIL() << "DROP COLUMN " << column << " is referenced by the active table metadata and must be rejected";
    }
    catch (const DB::Exception & e)
    {
        EXPECT_EQ(e.code(), ErrorCodes::BAD_ARGUMENTS) << e.message();
    }
    expectSchemaUnchanged(metadata, before);
}

}


TEST(IcebergMetadataGenerator, AddColumnAllocatesSchemaIdAboveMax)
{
    auto metadata = makeMetadataWithGap();
    MetadataGenerator gen(metadata, std::nullopt);

    gen.generateAddColumnMetadata("z", makeNullable(make_intrusive<DataTypeInt64>()));

    auto new_schema_id = metadata->getValue<Int32>(f_current_schema_id);
    EXPECT_EQ(new_schema_id, 6);

    auto schemas = metadata->getArray(f_schemas);
    bool found = false;
    for (UInt32 i = 0; i < schemas->size(); ++i)
    {
        if (schemas->getObject(i)->getValue<Int32>(f_schema_id) == 6)
        {
            found = true;
            break;
        }
    }
    EXPECT_TRUE(found);
}


TEST(IcebergMetadataGenerator, DropColumnAllocatesSchemaIdAboveMax)
{
    auto metadata = makeMetadataWithGap();
    MetadataGenerator gen(metadata, std::nullopt);

    gen.generateDropColumnMetadata("y");

    EXPECT_EQ(metadata->getValue<Int32>(f_current_schema_id), 6);
}


TEST(IcebergMetadataGenerator, DropColumnRejectsIfInSortOrder)
{
    auto metadata = makeMinimalMetadata(0, 1);

    auto sort_orders = Poco::JSON::Array::Ptr(new Poco::JSON::Array);
    auto sort_order = Poco::JSON::Object::Ptr(new Poco::JSON::Object);
    sort_order->set(f_order_id, static_cast<Int64>(1));
    auto sort_fields = Poco::JSON::Array::Ptr(new Poco::JSON::Array);
    auto sf = Poco::JSON::Object::Ptr(new Poco::JSON::Object);
    sf->set(f_source_id, 1);
    sf->set("transform", "identity");
    sf->set("direction", "asc");
    sf->set("null-order", "nulls-first");
    sort_fields->add(sf);
    sort_order->set(f_fields, sort_fields);
    sort_orders->add(sort_order);
    metadata->set(f_sort_orders, sort_orders);
    metadata->set(f_default_sort_order_id, static_cast<Int64>(1));

    expectDropRejected(metadata, "x");
}


TEST(IcebergMetadataGenerator, DropColumnRejectsIfInPartitionSpec)
{
    auto metadata = makeMinimalMetadata(0, 1);

    auto partition_specs = Poco::JSON::Array::Ptr(new Poco::JSON::Array);
    auto spec = Poco::JSON::Object::Ptr(new Poco::JSON::Object);
    spec->set(f_spec_id, static_cast<Int64>(1));
    auto spec_fields = Poco::JSON::Array::Ptr(new Poco::JSON::Array);
    auto pf = Poco::JSON::Object::Ptr(new Poco::JSON::Object);
    pf->set(f_source_id, 1);
    pf->set("transform", "identity");
    pf->set("name", "x_part");
    spec_fields->add(pf);
    spec->set(f_fields, spec_fields);
    partition_specs->add(spec);
    metadata->set(f_partition_specs, partition_specs);
    metadata->set(f_default_spec_id, static_cast<Int64>(1));

    expectDropRejected(metadata, "x");

    /// A `void` partition field needs no source column, so it does not block the drop.
    pf->set("transform", "void");
    MetadataGenerator gen(metadata, std::nullopt);
    gen.generateDropColumnMetadata("x");
    EXPECT_TRUE(gen.isDropColumnApplied("x"));
}


TEST(IcebergMetadataGenerator, ModifyColumnNoopSameType)
{
    auto metadata = makeMinimalMetadata(0, 1);
    MetadataGenerator gen(metadata, std::nullopt);

    bool changed = gen.generateModifyColumnMetadata("x", make_intrusive<DataTypeInt32>(), getContext().context);
    EXPECT_FALSE(changed);
}


TEST(IcebergMetadataGenerator, AddColumnAppliedDetectsCommittedColumn)
{
    auto metadata = makeMetadataWithGap();
    MetadataGenerator gen(metadata, std::nullopt);

    auto type = makeNullable(make_intrusive<DataTypeInt64>());
    EXPECT_FALSE(gen.isAddColumnApplied("z", type));

    /// Emulate the commit that the catalog applied while reporting a failure.
    gen.generateAddColumnMetadata("z", type);
    EXPECT_TRUE(gen.isAddColumnApplied("z", type));
}


TEST(IcebergMetadataGenerator, AddColumnAppliedDetectsCommittedComplexColumn)
{
    auto metadata = makeMetadataWithGap();
    MetadataGenerator gen(metadata, std::nullopt);

    /// `getIcebergType` numbers the nested fields of a complex type from `last-column-id`, which
    /// the applied commit has already advanced. The detection must look past those ids.
    auto type = makeNullable(make_intrusive<DataTypeTuple>(
        DataTypes{make_intrusive<DataTypeInt32>(), make_intrusive<DataTypeInt64>()},
        Names{"a", "b"}));
    EXPECT_FALSE(gen.isAddColumnApplied("t", type));

    gen.generateAddColumnMetadata("t", type);
    EXPECT_TRUE(gen.isAddColumnApplied("t", type));
}


TEST(IcebergMetadataGenerator, AddColumnAppliedRejectsComplexTypeMismatch)
{
    auto metadata = makeMetadataWithGap();
    MetadataGenerator gen(metadata, std::nullopt);

    auto type = makeNullable(make_intrusive<DataTypeTuple>(
        DataTypes{make_intrusive<DataTypeInt32>(), make_intrusive<DataTypeInt64>()},
        Names{"a", "b"}));
    gen.generateAddColumnMetadata("t", type);

    /// Ignoring the nested ids must not make structurally different types compare equal.
    auto renamed_element = makeNullable(make_intrusive<DataTypeTuple>(
        DataTypes{make_intrusive<DataTypeInt32>(), make_intrusive<DataTypeInt64>()},
        Names{"a", "c"}));
    EXPECT_FALSE(gen.isAddColumnApplied("t", renamed_element));

    auto retyped_element = makeNullable(make_intrusive<DataTypeTuple>(
        DataTypes{make_intrusive<DataTypeInt32>(), make_intrusive<DataTypeString>()},
        Names{"a", "b"}));
    EXPECT_FALSE(gen.isAddColumnApplied("t", retyped_element));
}


TEST(IcebergMetadataGenerator, AddColumnAppliedRejectsTypeMismatch)
{
    auto metadata = makeMetadataWithGap();
    MetadataGenerator gen(metadata, std::nullopt);

    /// `y` exists as an optional Iceberg `string`, so the same name with another type is not the
    /// column this ALTER asked for and must still be applied.
    EXPECT_TRUE(gen.isAddColumnApplied("y", makeNullable(make_intrusive<DataTypeString>())));
    EXPECT_FALSE(gen.isAddColumnApplied("y", makeNullable(make_intrusive<DataTypeInt64>())));
    EXPECT_FALSE(gen.isAddColumnApplied("y", make_intrusive<DataTypeString>()));
}


TEST(IcebergMetadataGenerator, DropColumnAppliedDetectsCommittedDrop)
{
    auto metadata = makeMetadataWithGap();
    MetadataGenerator gen(metadata, std::nullopt);

    EXPECT_FALSE(gen.isDropColumnApplied("y"));

    gen.generateDropColumnMetadata("y");
    EXPECT_TRUE(gen.isDropColumnApplied("y"));
}


TEST(IcebergMetadataGenerator, RenameColumnAppliedDetectsCommittedRename)
{
    auto metadata = makeMetadataWithGap();
    MetadataGenerator gen(metadata, std::nullopt);

    EXPECT_FALSE(gen.isRenameColumnApplied("y", "w"));

    gen.generateRenameColumnMetadata("y", "w");
    EXPECT_TRUE(gen.isRenameColumnApplied("y", "w"));
    /// A rename to a different target name is not what this ALTER asked for.
    EXPECT_FALSE(gen.isRenameColumnApplied("y", "v"));
}

/// The tests below describe the stored schema directly instead of producing it with the
/// generator, so that they check what the Iceberg metadata says rather than whether two
/// functions in this class agree with each other.
namespace
{

Poco::JSON::Object::Ptr makeStructType(const String & field_name, const String & field_type, Int32 field_id)
{
    auto type = Poco::JSON::Object::Ptr(new Poco::JSON::Object);
    type->set(f_type, "struct");

    auto fields = Poco::JSON::Array::Ptr(new Poco::JSON::Array);
    auto field = Poco::JSON::Object::Ptr(new Poco::JSON::Object);
    field->set(f_id, field_id);
    field->set(f_name, field_name);
    field->set(f_required, true);
    field->set(f_type, field_type);
    fields->add(field);
    type->set(f_fields, fields);

    return type;
}

/// Metadata whose current schema holds exactly one field with the given Iceberg type.
Poco::JSON::Object::Ptr makeMetadataWithField(
    const String & name, const Poco::Dynamic::Var & iceberg_type, bool required, Int32 last_column_id = 1)
{
    auto metadata = Poco::JSON::Object::Ptr(new Poco::JSON::Object);
    metadata->set(f_format_version, 2);
    metadata->set(f_current_schema_id, 0);
    metadata->set(f_last_column_id, last_column_id);

    auto field = Poco::JSON::Object::Ptr(new Poco::JSON::Object);
    field->set(f_id, 1);
    field->set(f_name, name);
    field->set(f_required, required);
    field->set(f_type, iceberg_type);

    auto fields = Poco::JSON::Array::Ptr(new Poco::JSON::Array);
    fields->add(field);

    auto schema = Poco::JSON::Object::Ptr(new Poco::JSON::Object);
    schema->set(f_schema_id, 0);
    schema->set(f_type, "struct");
    schema->set(f_fields, fields);

    auto schemas = Poco::JSON::Array::Ptr(new Poco::JSON::Array);
    schemas->add(schema);
    metadata->set(f_schemas, schemas);

    return metadata;
}

/// The Iceberg type recorded for `name` in the schema `current-schema-id` points at.
Poco::Dynamic::Var findCurrentFieldType(const Poco::JSON::Object::Ptr & metadata, const String & name)
{
    auto current_schema_id = metadata->getValue<Int32>(f_current_schema_id);
    auto schemas = metadata->getArray(f_schemas);
    for (UInt32 i = 0; i < schemas->size(); ++i)
    {
        auto schema = schemas->getObject(i);
        if (schema->getValue<Int32>(f_schema_id) != current_schema_id)
            continue;
        auto fields = schema->getArray(f_fields);
        for (UInt32 j = 0; j < fields->size(); ++j)
        {
            auto field = fields->getObject(j);
            if (field->getValue<String>(f_name) == name)
                return field->get(f_type);
        }
    }
    return {};
}

void expectModifyRejected(
    const Poco::JSON::Object::Ptr & metadata, const String & column, const DataTypePtr & requested_type)
{
    const auto before = readSchemaState(metadata);
    MetadataGenerator gen(metadata, std::nullopt);
    try
    {
        gen.generateModifyColumnMetadata(column, requested_type, getContext().context);
        FAIL() << "MODIFY COLUMN " << column << " " << requested_type->getName()
               << " cannot be recorded in Iceberg and must be rejected";
    }
    catch (const DB::Exception & e)
    {
        EXPECT_EQ(e.code(), ErrorCodes::BAD_ARGUMENTS) << e.message();
    }
    /// The point of rejecting is that the caller must not go on to persist a ClickHouse
    /// schema the Iceberg metadata does not reflect.
    expectSchemaUnchanged(metadata, before);
}

}

TEST(IcebergMetadataGenerator, ModifyColumnAppliedRecognisesTypeAlreadyInSchema)
{
    /// The schema already says `long`, so a MODIFY to Int64 has taken effect.
    auto metadata = makeMetadataWithField("x", "long", /* required */ true);
    EXPECT_TRUE(MetadataGenerator(metadata, std::nullopt).isModifyColumnApplied("x", make_intrusive<DataTypeInt64>()));
}

TEST(IcebergMetadataGenerator, ModifyColumnAppliedRejectsTypeNotYetInSchema)
{
    auto metadata = makeMetadataWithField("x", "int", /* required */ true);
    EXPECT_FALSE(MetadataGenerator(metadata, std::nullopt).isModifyColumnApplied("x", make_intrusive<DataTypeInt64>()));
}

TEST(IcebergMetadataGenerator, ModifyColumnAppliedDistinguishesNullability)
{
    auto nullable_int = makeNullable(make_intrusive<DataTypeInt32>());

    auto required_field = makeMetadataWithField("x", "int", /* required */ true);
    EXPECT_FALSE(MetadataGenerator(required_field, std::nullopt).isModifyColumnApplied("x", nullable_int));

    auto optional_field = makeMetadataWithField("x", "int", /* required */ false);
    EXPECT_TRUE(MetadataGenerator(optional_field, std::nullopt).isModifyColumnApplied("x", nullable_int));
}

TEST(IcebergMetadataGenerator, ModifyColumnAppliedRecognisesTypesIcebergCannotDistinguish)
{
    /// The case this predicate exists for: a catalog applied Int32 -> UInt32 but reported
    /// the commit as failed. Iceberg records Int64 and UInt32 alike as `long`, so a retry
    /// must recognise the change as already present instead of reporting a failure.
    auto metadata = makeMetadataWithField("x", "long", /* required */ true);
    EXPECT_TRUE(MetadataGenerator(metadata, std::nullopt).isModifyColumnApplied("x", make_intrusive<DataTypeUInt32>()));
}

TEST(IcebergMetadataGenerator, ModifyColumnAppliedFalseForColumnNotInSchema)
{
    auto metadata = makeMetadataWithField("x", "int", /* required */ true);
    EXPECT_FALSE(MetadataGenerator(metadata, std::nullopt).isModifyColumnApplied("absent", make_intrusive<DataTypeInt32>()));
}

TEST(IcebergMetadataGenerator, ModifyColumnRejectsIndistinguishablePrimitiveType)
{
    /// Int32 and UInt16 are both Iceberg `int`, so the requested change is unrecordable.
    auto metadata = makeMetadataWithField("x", "int", /* required */ true);
    expectModifyRejected(metadata, "x", make_intrusive<DataTypeUInt16>());
}

TEST(IcebergMetadataGenerator, ModifyColumnVariantNeedsNoSchemaChange)
{
    /// Every set of variants is the same Iceberg `variant`, which holds values of any type.
    auto metadata = makeMetadataWithField("v", "variant", /* required */ false);
    metadata->set(f_format_version, 3);
    const auto before = readSchemaState(metadata);

    auto type = make_intrusive<DataTypeVariant>(DataTypes{make_intrusive<DataTypeInt64>(), make_intrusive<DataTypeString>()});
    EXPECT_FALSE(MetadataGenerator(metadata, std::nullopt).generateModifyColumnMetadata("v", type, getContext().context));
    expectSchemaUnchanged(metadata, before);
}

TEST(IcebergMetadataGenerator, ModifyColumnRejectsIndistinguishableComplexType)
{
    /// Same for a nested type: Tuple(a Int32) and Tuple(a UInt16) are one Iceberg struct.
    auto metadata = makeMetadataWithField("t", makeStructType("a", "int", 2), /* required */ true, /* last_column_id */ 2);
    auto requested = make_intrusive<DataTypeTuple>(DataTypes{make_intrusive<DataTypeUInt16>()}, Names{"a"});
    expectModifyRejected(metadata, "t", requested);
}

TEST(IcebergMetadataGenerator, ModifyColumnToTypeAlreadyInSchemaAddsNoSchema)
{
    auto metadata = makeMetadataWithField("x", "int", /* required */ true);
    const auto before = readSchemaState(metadata);

    EXPECT_FALSE(MetadataGenerator(metadata, std::nullopt).generateModifyColumnMetadata(
        "x", make_intrusive<DataTypeInt32>(), getContext().context));
    expectSchemaUnchanged(metadata, before);
}

TEST(IcebergMetadataGenerator, ModifyColumnWideningRecordsTheNewTypeInANewSchema)
{
    auto metadata = makeMetadataWithField("x", "int", /* required */ true);
    const auto before = readSchemaState(metadata);

    EXPECT_TRUE(MetadataGenerator(metadata, std::nullopt).generateModifyColumnMetadata(
        "x", make_intrusive<DataTypeInt64>(), getContext().context));

    const auto after = readSchemaState(metadata);
    EXPECT_EQ(after.schema_count, before.schema_count + 1);
    EXPECT_NE(after.current_schema_id, before.current_schema_id);

    auto stored_type = findCurrentFieldType(metadata, "x");
    ASSERT_TRUE(stored_type.isString());
    EXPECT_EQ(stored_type.extract<String>(), "long");
}

#endif
