#include <gtest/gtest.h>

#include <AggregateFunctions/AggregateFunctionGroupBitmapData.h>
#include <Common/Exception.h>
#include <Core/NamesAndTypes.h>
#include <Core/AntalyaProtocol.h>
#include <Core/ProtocolDefines.h>
#include <DataTypes/DataTypesNumber.h>
#include <IO/ReadBufferFromString.h>
#include <IO/WriteBufferFromString.h>
#include <Interpreters/ActionsDAG.h>
#include <Interpreters/ClusterFunctionReadTask.h>
#include <config.h>

#if USE_PARQUET
#include <Common/tests/gtest_global_register.h>
#include <Processors/Formats/Impl/ParquetV3BlockInputFormat.h>
#endif

using namespace DB;

namespace DB::ErrorCodes
{
extern const int UNKNOWN_PROTOCOL;
extern const int PROTOCOL_VERSION_MISMATCH;
}

/// Cluster-protocol fail-closed behavior for Iceberg deletion vectors / equality / position
/// deletes and file buckets. Master-only APIs (`read_source_index`,
/// `derive_file_name_from_url_path`, `getIdentifier(bool)`) are intentionally not covered here.

TEST(ClusterFunctionReadTaskResponse, RejectsSchemaTransformOnProtocolBeforeDataLakeMetadata)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "/path/file.parquet";
    response.data_lake_metadata.schema_transform
        = std::make_shared<ActionsDAG>(NamesAndTypesList{{"x", std::make_shared<DataTypeUInt64>()}});

    String serialized;
    WriteBufferFromString out(serialized);
    try
    {
        response.serialize(out, DBMS_CLUSTER_INITIAL_PROCESSING_PROTOCOL_VERSION, DBMS_ANTALYA_PROTOCOL_VERSION);
        FAIL() << "Expected exception";
    }
    catch (const Exception & e)
    {
        EXPECT_EQ(e.code(), ErrorCodes::UNKNOWN_PROTOCOL);
        EXPECT_NE(e.message().find("schema_transform"), std::string::npos);
    }
}

namespace
{

std::shared_ptr<ActionsDAG> makeOutputOnlySchemaTransform()
{
    auto dag = std::make_shared<ActionsDAG>();
    auto type = std::make_shared<DataTypeUInt64>();
    auto constant = type->createColumnConstWithDefaultValue(0);
    const auto & added = dag->addColumn(std::move(constant), type, "added");
    dag->getOutputs().push_back(&added);
    return dag;
}

}

TEST(ClusterFunctionReadTaskResponse, RejectsOutputOnlySchemaTransformOnProtocolBeforeDataLakeMetadata)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "/path/file.parquet";
    response.data_lake_metadata.schema_transform = makeOutputOnlySchemaTransform();

    String serialized;
    WriteBufferFromString out(serialized);
    try
    {
        response.serialize(out, DBMS_CLUSTER_INITIAL_PROCESSING_PROTOCOL_VERSION, DBMS_ANTALYA_PROTOCOL_VERSION);
        FAIL() << "Expected exception";
    }
    catch (const Exception & e)
    {
        EXPECT_EQ(e.code(), ErrorCodes::UNKNOWN_PROTOCOL);
        EXPECT_NE(e.message().find("schema_transform"), std::string::npos);
    }
}

TEST(ClusterFunctionReadTaskResponse, RoundTripsOutputOnlySchemaTransformOnSupportedProtocol)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "/path/file.parquet";
    response.data_lake_metadata.schema_transform = makeOutputOnlySchemaTransform();

    String serialized;
    WriteBufferFromString out(serialized);
    response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_DATA_LAKE_METADATA, DBMS_ANTALYA_PROTOCOL_VERSION);
    out.finalize();

    ReadBufferFromString in(serialized);
    ClusterFunctionReadTaskResponse deserialized;
    deserialized.deserialize(in, DBMS_ANTALYA_PROTOCOL_VERSION);

    ASSERT_TRUE(deserialized.data_lake_metadata.schema_transform);
    EXPECT_TRUE(deserialized.data_lake_metadata.schema_transform->getInputs().empty());
    ASSERT_EQ(deserialized.data_lake_metadata.schema_transform->getOutputs().size(), 1u);
    EXPECT_EQ(deserialized.data_lake_metadata.schema_transform->getOutputs().front()->result_name, "added");
}

TEST(ClusterFunctionReadTaskResponse, DropsEmptySchemaTransformSentinel)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "/path/file.parquet";

    String serialized;
    WriteBufferFromString out(serialized);
    response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_DATA_LAKE_METADATA, DBMS_ANTALYA_PROTOCOL_VERSION);
    out.finalize();

    ReadBufferFromString in(serialized);
    ClusterFunctionReadTaskResponse deserialized;
    deserialized.deserialize(in, DBMS_ANTALYA_PROTOCOL_VERSION);

    EXPECT_FALSE(deserialized.data_lake_metadata.schema_transform);
}

TEST(ClusterFunctionReadTaskResponse, AllowsEmptySchemaTransformOnProtocolBeforeDataLakeMetadata)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "/path/file.parquet";
    response.data_lake_metadata.schema_transform = std::make_shared<ActionsDAG>();

    String serialized;
    WriteBufferFromString out(serialized);
    response.serialize(out, DBMS_CLUSTER_INITIAL_PROCESSING_PROTOCOL_VERSION, DBMS_ANTALYA_PROTOCOL_VERSION);
    out.finalize();
    EXPECT_FALSE(serialized.empty());
}

TEST(ClusterFunctionReadTaskResponse, RoundTripsSchemaTransformOnSupportedProtocol)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "/path/file.parquet";
    response.data_lake_metadata.schema_transform
        = std::make_shared<ActionsDAG>(NamesAndTypesList{{"x", std::make_shared<DataTypeUInt64>()}});

    String serialized;
    WriteBufferFromString out(serialized);
    response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_DATA_LAKE_METADATA, DBMS_ANTALYA_PROTOCOL_VERSION);
    out.finalize();

    ReadBufferFromString in(serialized);
    ClusterFunctionReadTaskResponse deserialized;
    deserialized.deserialize(in, DBMS_ANTALYA_PROTOCOL_VERSION);

    ASSERT_TRUE(deserialized.data_lake_metadata.schema_transform);
    EXPECT_FALSE(deserialized.data_lake_metadata.schema_transform->getInputs().empty());
}

TEST(ClusterFunctionReadTaskResponse, RejectsNonEmptyExcludedRowsOnOldProtocol)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "/path/file.parquet";
    response.data_lake_metadata.excluded_rows = std::make_shared<DataLakeObjectMetadata::ExcludedRows>();
    response.data_lake_metadata.excluded_rows->add(7);

    String serialized;
    WriteBufferFromString out(serialized);
    try
    {
        response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_FILE_BUCKETS_INFO, DBMS_ANTALYA_PROTOCOL_VERSION);
        FAIL() << "Expected exception";
    }
    catch (const Exception & e)
    {
        EXPECT_EQ(e.code(), ErrorCodes::UNKNOWN_PROTOCOL);
        EXPECT_NE(e.message().find("excluded_rows"), std::string::npos);
    }
}

TEST(ClusterFunctionReadTaskResponse, AllowsEmptyExcludedRowsOnOldProtocol)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "/path/file.parquet";
    response.data_lake_metadata.excluded_rows = std::make_shared<DataLakeObjectMetadata::ExcludedRows>();

    String serialized;
    WriteBufferFromString out(serialized);
    response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_FILE_BUCKETS_INFO, DBMS_ANTALYA_PROTOCOL_VERSION);
    out.finalize();
    EXPECT_FALSE(serialized.empty());
}

TEST(ClusterFunctionReadTaskResponse, RoundTripsExcludedRowsOnSupportedProtocol)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "/path/file.parquet";
    response.data_lake_metadata.excluded_rows = std::make_shared<DataLakeObjectMetadata::ExcludedRows>();
    response.data_lake_metadata.excluded_rows->add(3);
    response.data_lake_metadata.excluded_rows->add(9);

    String serialized;
    WriteBufferFromString out(serialized);
    response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_EXCLUDED_ROWS, DBMS_ANTALYA_PROTOCOL_VERSION);
    out.finalize();

    ReadBufferFromString in(serialized);
    ClusterFunctionReadTaskResponse deserialized;
    deserialized.deserialize(in, DBMS_ANTALYA_PROTOCOL_VERSION);

    ASSERT_TRUE(deserialized.data_lake_metadata.excluded_rows);
    EXPECT_EQ(deserialized.data_lake_metadata.excluded_rows->size(), 2u);
    EXPECT_TRUE(deserialized.data_lake_metadata.excluded_rows->rb_contains(3));
    EXPECT_TRUE(deserialized.data_lake_metadata.excluded_rows->rb_contains(9));
}

TEST(ClusterFunctionReadTaskResponse, RejectsEqualityDeletesOnProtocolBeforeIcebergMetadata)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "/path/file.parquet";
    response.iceberg_info = Iceberg::IcebergObjectSerializableInfo{};
    response.iceberg_info->equality_deletes_objects.push_back(
        Iceberg::EqualityDeleteObject{
            .file_path = "/path/eq.parquet",
            .file_format = "PARQUET",
            .equality_ids = std::vector<Int32>{1},
            .schema_id = 0,
        });

    String serialized;
    WriteBufferFromString out(serialized);
    try
    {
        response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_DATA_LAKE_METADATA, DBMS_ANTALYA_PROTOCOL_VERSION);
        FAIL() << "Expected exception";
    }
    catch (const Exception & e)
    {
        EXPECT_EQ(e.code(), ErrorCodes::UNKNOWN_PROTOCOL);
        EXPECT_NE(e.message().find("iceberg_info"), std::string::npos);
    }
}

TEST(ClusterFunctionReadTaskResponse, RejectsPositionDeletesOnProtocolBeforeIcebergMetadata)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "/path/file.parquet";
    response.iceberg_info = Iceberg::IcebergObjectSerializableInfo{};
    response.iceberg_info->position_deletes_objects.push_back(
        Iceberg::PositionDeleteObject{
            .file_path = "/path/pos.parquet",
            .file_format = "PARQUET",
            .reference_data_file_path = std::nullopt,
            .sequence_number = 1,
        });

    String serialized;
    WriteBufferFromString out(serialized);
    try
    {
        response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_DATA_LAKE_METADATA, DBMS_ANTALYA_PROTOCOL_VERSION);
        FAIL() << "Expected exception";
    }
    catch (const Exception & e)
    {
        EXPECT_EQ(e.code(), ErrorCodes::UNKNOWN_PROTOCOL);
        EXPECT_NE(e.message().find("iceberg_info"), std::string::npos);
    }
}

TEST(ClusterFunctionReadTaskResponse, RejectsIcebergInfoWithoutDeletesOnProtocolBeforeIcebergMetadata)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "/path/file.parquet";
    response.iceberg_info = Iceberg::IcebergObjectSerializableInfo{};
    response.iceberg_info->underlying_format_read_schema_id = 1;
    response.iceberg_info->schema_id_relevant_to_iterator = 2;
    response.iceberg_info->file_format = "PARQUET";

    String serialized;
    WriteBufferFromString out(serialized);
    try
    {
        response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_DATA_LAKE_METADATA, DBMS_ANTALYA_PROTOCOL_VERSION);
        FAIL() << "Expected exception";
    }
    catch (const Exception & e)
    {
        EXPECT_EQ(e.code(), ErrorCodes::UNKNOWN_PROTOCOL);
        EXPECT_NE(e.message().find("iceberg_info"), std::string::npos);
    }
}

TEST(ClusterFunctionReadTaskResponse, RoundTripsIcebergDeletesOnSupportedProtocol)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "/path/file.parquet";
    response.iceberg_info = Iceberg::IcebergObjectSerializableInfo{};
    response.iceberg_info->data_object_file_path_key
        = Iceberg::IcebergPathFromMetadata::deserialize("s3://bucket/path/file.parquet");
    response.iceberg_info->file_format = "PARQUET";
    response.iceberg_info->equality_deletes_objects.push_back(
        Iceberg::EqualityDeleteObject{
            .file_path = "/path/eq.parquet",
            .file_format = "PARQUET",
            .equality_ids = std::vector<Int32>{1, 2},
            .schema_id = 7,
        });
    response.iceberg_info->position_deletes_objects.push_back(
        Iceberg::PositionDeleteObject{
            .file_path = "/path/pos.parquet",
            .file_format = "PARQUET",
            .reference_data_file_path = std::nullopt,
            .sequence_number = 42,
        });

    String serialized;
    WriteBufferFromString out(serialized);
    response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_ICEBERG_METADATA, DBMS_ANTALYA_PROTOCOL_VERSION);
    out.finalize();

    ReadBufferFromString in(serialized);
    ClusterFunctionReadTaskResponse deserialized;
    deserialized.deserialize(in, DBMS_ANTALYA_PROTOCOL_VERSION);

    ASSERT_TRUE(deserialized.iceberg_info.has_value());
    ASSERT_EQ(deserialized.iceberg_info->equality_deletes_objects.size(), 1u);
    EXPECT_EQ(deserialized.iceberg_info->equality_deletes_objects[0].file_path, "/path/eq.parquet");
    ASSERT_EQ(deserialized.iceberg_info->position_deletes_objects.size(), 1u);
    EXPECT_EQ(deserialized.iceberg_info->position_deletes_objects[0].file_path, "/path/pos.parquet");
}

#if USE_PARQUET

TEST(ClusterFunctionReadTaskResponse, RejectsFileBucketInfoOnProtocolBeforeFileBuckets)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "/path/file.parquet";
    response.file_bucket_info = std::make_shared<ParquetFileBucketInfo>(std::vector<size_t>{0, 1});

    String serialized;
    WriteBufferFromString out(serialized);
    try
    {
        response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_ICEBERG_METADATA, DBMS_ANTALYA_PROTOCOL_VERSION);
        FAIL() << "Expected exception";
    }
    catch (const Exception & e)
    {
        EXPECT_EQ(e.code(), ErrorCodes::UNKNOWN_PROTOCOL);
        EXPECT_NE(e.message().find("file_bucket_info"), std::string::npos);
    }
}

TEST(ClusterFunctionReadTaskResponse, AllowsMissingFileBucketInfoOnProtocolBeforeFileBuckets)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "/path/file.parquet";

    String serialized;
    WriteBufferFromString out(serialized);
    response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_ICEBERG_METADATA, DBMS_ANTALYA_PROTOCOL_VERSION);
    out.finalize();
    EXPECT_FALSE(serialized.empty());
}

TEST(ClusterFunctionReadTaskResponse, RoundTripsFileBucketInfoOnSupportedProtocol)
{
    tryRegisterFormats();

    ClusterFunctionReadTaskResponse response;
    response.path = "/path/file.parquet";
    response.file_bucket_info = std::make_shared<ParquetFileBucketInfo>(std::vector<size_t>{2, 5});

    String serialized;
    WriteBufferFromString out(serialized);
    response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_FILE_BUCKETS_INFO, DBMS_ANTALYA_PROTOCOL_VERSION);
    out.finalize();

    ReadBufferFromString in(serialized);
    ClusterFunctionReadTaskResponse deserialized;
    deserialized.deserialize(in, DBMS_ANTALYA_PROTOCOL_VERSION);

    ASSERT_TRUE(deserialized.file_bucket_info);
    auto * parquet_buckets = dynamic_cast<ParquetFileBucketInfo *>(deserialized.file_bucket_info.get());
    ASSERT_TRUE(parquet_buckets);
    EXPECT_EQ(parquet_buckets->row_group_ids, (std::vector<size_t>{2, 5}));
}

#endif

namespace
{

ClusterFunctionReadTaskResponse makeResponseWithFileMeta()
{
    ClusterFunctionReadTaskResponse response;
    response.path = "data/file.parquet";
    auto meta = std::make_shared<DataFileMetaInfo>();
    DataFileMetaInfo::ColumnInfo column;
    column.rows_count = 10;
    column.nulls_count = 0;
    column.hyperrectangle = Range(Field(Int64(1)), true, Field(Int64(5)), true);
    meta->columns_info.emplace("id", std::move(column));
    response.file_meta_info = std::move(meta);
    return response;
}

}

TEST(ClusterFunctionReadTaskResponse, OmitsFileMetaInfoForUpstreamPeer)
{
    auto with_meta = makeResponseWithFileMeta();
    ClusterFunctionReadTaskResponse without_meta;
    without_meta.path = with_meta.path;

    String with_meta_bytes;
    String without_meta_bytes;
    String version_two_bytes;
    {
        WriteBufferFromString out(with_meta_bytes);
        with_meta.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION, /*antalya_protocol_version*/ 0);
        out.finalize();
    }
    {
        WriteBufferFromString out(without_meta_bytes);
        without_meta.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION, /*antalya_protocol_version*/ 0);
        out.finalize();
    }
    {
        WriteBufferFromString out(version_two_bytes);
        with_meta.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION, DBMS_ANTALYA_PROTOCOL_VERSION_WITH_ICEBERG_ABSOLUTE_PATH);
        out.finalize();
    }
    EXPECT_EQ(with_meta_bytes, without_meta_bytes);
    EXPECT_EQ(with_meta_bytes, version_two_bytes);

    ReadBufferFromString in(with_meta_bytes);
    ClusterFunctionReadTaskResponse deserialized;
    deserialized.deserialize(in, /*antalya_protocol_version*/ 0);
    EXPECT_FALSE(deserialized.file_meta_info.has_value());
    EXPECT_EQ(deserialized.path, "data/file.parquet");
    EXPECT_TRUE(in.eof());
}

TEST(ClusterFunctionReadTaskResponse, RoundTripsFileMetaInfoOnAntalyaProtocol)
{
    auto response = makeResponseWithFileMeta();

    String serialized;
    WriteBufferFromString out(serialized);
    response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION, DBMS_ANTALYA_PROTOCOL_VERSION_WITH_READ_TASK_EXTENSIONS);
    out.finalize();

    ReadBufferFromString in(serialized);
    ClusterFunctionReadTaskResponse deserialized;
    deserialized.deserialize(in, DBMS_ANTALYA_PROTOCOL_VERSION_WITH_READ_TASK_EXTENSIONS);

    ASSERT_TRUE(deserialized.file_meta_info && *deserialized.file_meta_info);
    const auto & column = (*deserialized.file_meta_info)->columns_info.at("id");
    ASSERT_TRUE(column.rows_count.has_value());
    ASSERT_TRUE(column.nulls_count.has_value());
    EXPECT_EQ(*column.rows_count, 10);
    EXPECT_EQ(*column.nulls_count, 0);
    ASSERT_TRUE(column.hyperrectangle.has_value());
    EXPECT_EQ(column.hyperrectangle->left.safeGet<Int64>(), 1);
    EXPECT_EQ(column.hyperrectangle->right.safeGet<Int64>(), 5);
    EXPECT_TRUE(in.eof());
}

TEST(ClusterFunctionReadTaskResponse, AntalyaProtocolWithoutFileMetaInfoConsumesPresenceFlag)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "data/file.parquet";

    String serialized;
    WriteBufferFromString out(serialized);
    response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION, DBMS_ANTALYA_PROTOCOL_VERSION_WITH_READ_TASK_EXTENSIONS);
    out.finalize();

    ReadBufferFromString in(serialized);
    ClusterFunctionReadTaskResponse deserialized;
    deserialized.deserialize(in, DBMS_ANTALYA_PROTOCOL_VERSION_WITH_READ_TASK_EXTENSIONS);
    EXPECT_FALSE(deserialized.file_meta_info.has_value());
    EXPECT_TRUE(in.eof());
}

TEST(ClusterFunctionReadTaskResponse, OmitsRetryAfterUsForUpstreamPeer)
{
    ClusterFunctionReadTaskResponse with_retry;
    with_retry.path = "data/file.parquet";
    with_retry.retry_after_us = 1000;

    ClusterFunctionReadTaskResponse without_retry;
    without_retry.path = with_retry.path;

    String with_retry_bytes;
    String without_retry_bytes;
    {
        WriteBufferFromString out(with_retry_bytes);
        with_retry.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION, /*antalya_protocol_version*/ 0);
        out.finalize();
    }
    {
        WriteBufferFromString out(without_retry_bytes);
        without_retry.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION, /*antalya_protocol_version*/ 0);
        out.finalize();
    }
    EXPECT_EQ(with_retry_bytes, without_retry_bytes);

    ReadBufferFromString in(with_retry_bytes);
    ClusterFunctionReadTaskResponse deserialized;
    deserialized.deserialize(in, /*antalya_protocol_version*/ 0);
    EXPECT_FALSE(deserialized.retry_after_us.has_value());
    EXPECT_EQ(deserialized.path, "data/file.parquet");
    EXPECT_TRUE(in.eof());
}

TEST(ClusterFunctionReadTaskResponse, RoundTripsRetryAfterUsOnAntalyaProtocol)
{
    ClusterFunctionReadTaskResponse response;
    response.retry_after_us = 2500;
    EXPECT_FALSE(response.isEmpty());

    String serialized;
    WriteBufferFromString out(serialized);
    response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION, DBMS_ANTALYA_PROTOCOL_VERSION_WITH_READ_TASK_EXTENSIONS);
    out.finalize();

    ReadBufferFromString in(serialized);
    ClusterFunctionReadTaskResponse deserialized;
    deserialized.deserialize(in, DBMS_ANTALYA_PROTOCOL_VERSION_WITH_READ_TASK_EXTENSIONS);
    ASSERT_TRUE(deserialized.retry_after_us.has_value());
    EXPECT_EQ(*deserialized.retry_after_us, 2500);
    EXPECT_TRUE(deserialized.path.empty());
    EXPECT_FALSE(deserialized.isEmpty());
    EXPECT_TRUE(in.eof());
}

TEST(ClusterFunctionReadTaskResponse, AntalyaProtocolWithoutRetryConsumesPresenceFlag)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "data/file.parquet";

    String serialized;
    WriteBufferFromString out(serialized);
    response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION, DBMS_ANTALYA_PROTOCOL_VERSION_WITH_READ_TASK_EXTENSIONS);
    out.finalize();

    ReadBufferFromString in(serialized);
    ClusterFunctionReadTaskResponse deserialized;
    deserialized.deserialize(in, DBMS_ANTALYA_PROTOCOL_VERSION_WITH_READ_TASK_EXTENSIONS);
    EXPECT_FALSE(deserialized.retry_after_us.has_value());
    EXPECT_EQ(deserialized.path, "data/file.parquet");
    EXPECT_TRUE(in.eof());
}

TEST(ClusterFunctionReadTaskResponse, RoundTripsIcebergNameMappingOnAntalyaProtocol)
{
    for (const String & mapping : {String{}, String{R"([{"field-id":1,"names":["a"]}])"}})
    {
        ClusterFunctionReadTaskResponse response;
        response.path = "data/file.parquet";
        response.iceberg_name_mapping = mapping;

        String serialized;
        WriteBufferFromString out(serialized);
        response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION, DBMS_ANTALYA_PROTOCOL_VERSION_WITH_ICEBERG_NAME_MAPPING);
        out.finalize();

        ReadBufferFromString in(serialized);
        ClusterFunctionReadTaskResponse deserialized;
        deserialized.deserialize(in, DBMS_ANTALYA_PROTOCOL_VERSION_WITH_ICEBERG_NAME_MAPPING);
        ASSERT_TRUE(deserialized.iceberg_name_mapping.has_value());
        EXPECT_EQ(*deserialized.iceberg_name_mapping, mapping);
        EXPECT_TRUE(in.eof());
    }
}

TEST(ClusterFunctionReadTaskResponse, RejectsIcebergNameMappingBeforeAntalyaProtocolWithIt)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "data/file.parquet";
    response.iceberg_name_mapping = R"([{"field-id":1,"names":["a"]}])";
    response.iceberg_name_mapping_required = true;

    String serialized;
    WriteBufferFromString out(serialized);
    try
    {
        response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION, DBMS_ANTALYA_PROTOCOL_VERSION_WITH_READ_TASK_EXTENSIONS);
        FAIL() << "Expected PROTOCOL_VERSION_MISMATCH";
    }
    catch (const Exception & e)
    {
        EXPECT_EQ(e.code(), ErrorCodes::PROTOCOL_VERSION_MISMATCH);
    }
}

TEST(ClusterFunctionReadTaskResponse, OmitsIcebergNameMappingNotRequiredBeforeAntalyaProtocolWithIt)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "data/file.parquet";
    response.iceberg_name_mapping = R"([{"field-id":1,"names":["a"]}])";

    String serialized;
    WriteBufferFromString out(serialized);
    response.serialize(out, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION, DBMS_ANTALYA_PROTOCOL_VERSION_WITH_READ_TASK_EXTENSIONS);
    out.finalize();

    ReadBufferFromString in(serialized);
    ClusterFunctionReadTaskResponse deserialized;
    deserialized.deserialize(in, DBMS_ANTALYA_PROTOCOL_VERSION_WITH_READ_TASK_EXTENSIONS);
    EXPECT_EQ(deserialized.path, response.path);
    EXPECT_TRUE(in.eof());
}
