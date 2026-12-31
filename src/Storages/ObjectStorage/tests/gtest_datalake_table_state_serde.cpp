#include "config.h"

#include <IO/ReadBufferFromMemory.h>
#include <IO/WriteBufferFromString.h>
#include <gtest/gtest.h>
#include <Storages/ObjectStorage/DataLakes/DataLakeTableStateSnapshot.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergDataObjectInfo.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergTableStateSnapshot.h>
#include <Core/AntalyaProtocol.h>
#include <Core/ProtocolDefines.h>
#include <Interpreters/ClusterFunctionReadTask.h>
#include <Interpreters/Context.h>

namespace DB::ErrorCodes
{
extern const int PROTOCOL_VERSION_MISMATCH;
}

using namespace DB;

namespace
{
std::vector<Iceberg::TableStateSnapshot> example_iceberg_states = {
    Iceberg::TableStateSnapshot{
        .metadata_file_path = "abacaba",
        .metadata_version = std::numeric_limits<Int32>::min(),
        .schema_id = std::numeric_limits<Int32>::max(),
        .snapshot_id = std::optional{std::numeric_limits<Int64>::max()},
    },
    Iceberg::TableStateSnapshot{
        .metadata_file_path = "",
        .metadata_version = 0,
        .schema_id = std::numeric_limits<Int32>::max(),
        .snapshot_id = std::nullopt,
    },
};

Iceberg::IcebergObjectSerializableInfo makeObjectInfo()
{
    Iceberg::IcebergObjectSerializableInfo info;
    info.data_object_file_path_key = DB::Iceberg::IcebergPathFromMetadata::deserialize("s3://bucket/path/to/file.parquet");
    info.underlying_format_read_schema_id = 1;
    info.schema_id_relevant_to_iterator = 1;
    info.sequence_number = 0;
    info.file_format = "PARQUET";
    return info;
}
}

TEST(DatalakeStateSerde, IcebergStateSerde)
{

    for (const auto & iceberg_state : example_iceberg_states)
    {
        String str;
        {
            WriteBufferFromString write_buffer{str};
            iceberg_state.serialize(write_buffer);
        }
        ReadBufferFromMemory read_buffer(str) ;
        Iceberg::TableStateSnapshot serde_state = Iceberg::TableStateSnapshot::deserialize(read_buffer, DATA_LAKE_TABLE_STATE_SNAPSHOT_PROTOCOL_VERSION);
        ASSERT_TRUE(read_buffer.eof());
        ASSERT_EQ(iceberg_state, serde_state);
    }
}


TEST(DatalakeStateSerde, DataLakeStateSerde)
{

    for (const auto & iceberg_state : example_iceberg_states)
    {
        DataLakeTableStateSnapshot initial_state = iceberg_state;
        String str;
        {
            WriteBufferFromString write_buffer{str};
            serializeDataLakeTableStateSnapshot(initial_state, write_buffer);
        }
        ReadBufferFromMemory read_buffer(str);
        DataLakeTableStateSnapshot serde_state = deserializeDataLakeTableStateSnapshot(read_buffer);
        ASSERT_TRUE(read_buffer.eof());
        ASSERT_EQ(initial_state, serde_state);
    }
}


TEST(DatalakeStateSerde, IcebergObjectSerializableInfoRoundTrip)
{
    Iceberg::IcebergObjectSerializableInfo info;
    info.data_object_file_path_key = DB::Iceberg::IcebergPathFromMetadata::deserialize("s3://bucket/path/to/file.parquet");
    info.underlying_format_read_schema_id = 42;
    info.schema_id_relevant_to_iterator = 7;
    info.sequence_number = 123456;
    info.file_format = "PARQUET";
    info.position_deletes_objects = {{"s3://bucket/deletes/pos1.parquet", "PARQUET", "s3://bucket/path/to/file.parquet", 0}};
    info.deletion_vector = Iceberg::DeletionVectorObject{"s3://bucket/deletes/dv.puffin", 123, 456};
    info.equality_deletes_objects = {{"s3://bucket/deletes/eq1.parquet", "PARQUET", std::vector<Int32>{1, 2, 3}, 42}};
    info.record_count = 100500;
    info.file_size_in_bytes = 999888777;

    String str;
    {
        WriteBufferFromString write_buffer{str};
        info.serializeForClusterFunctionProtocol(write_buffer, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION, DBMS_ANTALYA_PROTOCOL_VERSION);
    }
    ReadBufferFromMemory read_buffer(str.data(), str.size());
    Iceberg::IcebergObjectSerializableInfo deserialized;
    deserialized.deserializeForClusterFunctionProtocol(read_buffer, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION, DBMS_ANTALYA_PROTOCOL_VERSION);

    ASSERT_TRUE(read_buffer.eof());
    ASSERT_EQ(deserialized.data_object_file_path_key, info.data_object_file_path_key);
    ASSERT_EQ(deserialized.underlying_format_read_schema_id, info.underlying_format_read_schema_id);
    ASSERT_EQ(deserialized.schema_id_relevant_to_iterator, info.schema_id_relevant_to_iterator);
    ASSERT_EQ(deserialized.sequence_number, info.sequence_number);
    ASSERT_EQ(deserialized.file_format, info.file_format);
    ASSERT_EQ(deserialized.position_deletes_objects.size(), 1);
    ASSERT_TRUE(deserialized.deletion_vector.has_value());
    ASSERT_EQ(deserialized.deletion_vector->file_path, "s3://bucket/deletes/dv.puffin");
    ASSERT_EQ(deserialized.deletion_vector->content_offset, 123);
    ASSERT_EQ(deserialized.deletion_vector->content_size_in_bytes, 456);
    ASSERT_EQ(deserialized.equality_deletes_objects.size(), 1);
    ASSERT_TRUE(deserialized.record_count.has_value());
    ASSERT_EQ(*deserialized.record_count, 100500);
    ASSERT_TRUE(deserialized.file_size_in_bytes.has_value());
    ASSERT_EQ(*deserialized.file_size_in_bytes, 999888777);
}


TEST(DatalakeStateSerde, IcebergObjectSerializableInfoWithoutFileStats)
{
    Iceberg::IcebergObjectSerializableInfo info;
    info.data_object_file_path_key = DB::Iceberg::IcebergPathFromMetadata::deserialize("s3://bucket/path/to/file.parquet");
    info.underlying_format_read_schema_id = 1;
    info.schema_id_relevant_to_iterator = 1;
    info.sequence_number = 0;
    info.file_format = "PARQUET";
    info.record_count = 42;
    info.file_size_in_bytes = 1024;

    /// Serialize at protocol version 5 (before file stats were added)
    String str;
    {
        WriteBufferFromString write_buffer{str};
        info.serializeForClusterFunctionProtocol(write_buffer, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_EXCLUDED_ROWS, DBMS_ANTALYA_PROTOCOL_VERSION);
    }

    /// Deserialize at protocol version 5 — the new fields should be absent
    ReadBufferFromMemory read_buffer(str.data(), str.size());
    Iceberg::IcebergObjectSerializableInfo deserialized;
    deserialized.deserializeForClusterFunctionProtocol(read_buffer, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_EXCLUDED_ROWS, DBMS_ANTALYA_PROTOCOL_VERSION);

    ASSERT_TRUE(read_buffer.eof());
    ASSERT_EQ(deserialized.data_object_file_path_key, info.data_object_file_path_key);
    ASSERT_FALSE(deserialized.record_count.has_value());
    ASSERT_FALSE(deserialized.file_size_in_bytes.has_value());
}


TEST(DatalakeStateSerde, IcebergObjectSerializableInfoNulloptFileStats)
{
    /// Test round-trip when the fields are explicitly nullopt
    Iceberg::IcebergObjectSerializableInfo info;
    info.data_object_file_path_key = DB::Iceberg::IcebergPathFromMetadata::deserialize("s3://bucket/path/to/file.parquet");
    info.underlying_format_read_schema_id = 1;
    info.schema_id_relevant_to_iterator = 1;
    info.sequence_number = 0;
    info.file_format = "PARQUET";
    info.record_count = std::nullopt;
    info.file_size_in_bytes = std::nullopt;

    String str;
    {
        WriteBufferFromString write_buffer{str};
        info.serializeForClusterFunctionProtocol(write_buffer, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION, DBMS_ANTALYA_PROTOCOL_VERSION);
    }
    ReadBufferFromMemory read_buffer(str.data(), str.size());
    Iceberg::IcebergObjectSerializableInfo deserialized;
    deserialized.deserializeForClusterFunctionProtocol(read_buffer, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION, DBMS_ANTALYA_PROTOCOL_VERSION);

    ASSERT_TRUE(read_buffer.eof());
    ASSERT_FALSE(deserialized.record_count.has_value());
    ASSERT_FALSE(deserialized.file_size_in_bytes.has_value());
}


TEST(DatalakeStateSerde, ClusterFunctionReadTaskResponseExternalPathRejectedBeforeAbsolutePathProtocol)
{
    ClusterFunctionReadTaskResponse response;
    response.path = "path/to/file.parquet";
    response.iceberg_info = makeObjectInfo();
    response.iceberg_info->requires_external_storage = true;

    for (UInt64 antalya_version : {0, 1})
    {
        for (size_t protocol_version : {
                 DBMS_CLUSTER_INITIAL_PROCESSING_PROTOCOL_VERSION,
                 DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_DATA_LAKE_METADATA,
                 DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION})
        {
            String str;
            WriteBufferFromString write_buffer{str};
            try
            {
                response.serialize(write_buffer, protocol_version, antalya_version);
                FAIL() << "External storage accepted by Antalya version " << antalya_version << ", protocol version " << protocol_version;
            }
            catch (const DB::Exception & e)
            {
                ASSERT_EQ(e.code(), ErrorCodes::PROTOCOL_VERSION_MISMATCH);
            }
        }
    }

    String str;
    WriteBufferFromString write_buffer{str};
    ASSERT_NO_THROW(response.serialize(
        write_buffer, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION, DBMS_ANTALYA_PROTOCOL_VERSION_WITH_ICEBERG_ABSOLUTE_PATH));
}


TEST(DatalakeStateSerde, ClusterFunctionReadTaskResponseDeleteFilePathsByAntalyaVersion)
{
    const String pos_path = "/table/deletes/pos1.parquet";
    const String dv_path = "s3://bucket/deletes/dv.puffin";
    /// As in a table copied to another prefix: the key is not the path without its scheme and bucket.
    const String eq_path = "s3://old-bucket/prefix/table/deletes/eq1.parquet";

    ClusterFunctionReadTaskResponse response;
    response.path = "path/to/file.parquet";
    response.iceberg_info = makeObjectInfo();
    response.iceberg_info->position_deletes_objects = {{pos_path, "PARQUET", "s3://bucket/path/to/file.parquet", 0}};
    response.iceberg_info->deletion_vector = Iceberg::DeletionVectorObject{dv_path, 123, 456};
    response.iceberg_info->equality_deletes_objects = {{eq_path, "PARQUET", std::vector<Int32>{1}, 1}};
    response.iceberg_info->delete_file_keys_in_base_storage = {
        {pos_path, "table/deletes/pos1.parquet"},
        {dv_path, "deletes/dv.puffin"},
        {eq_path, "table/deletes/eq1.parquet"}};
    const auto & sent_keys = response.iceberg_info->delete_file_keys_in_base_storage;

    for (UInt64 antalya_version : {0, 1, 2})
    {
        SCOPED_TRACE(antalya_version);
        String str;
        {
            WriteBufferFromString write_buffer{str};
            response.serialize(write_buffer, DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION, antalya_version);
        }
        ReadBufferFromMemory read_buffer(str.data(), str.size());
        ClusterFunctionReadTaskResponse deserialized;
        deserialized.deserialize(read_buffer, Context::getGlobalContextInstance(), antalya_version);

        ASSERT_TRUE(read_buffer.eof());
        ASSERT_TRUE(deserialized.iceberg_info.has_value());
        const auto & info = *deserialized.iceberg_info;
        ASSERT_EQ(info.position_deletes_objects.size(), 1);
        ASSERT_TRUE(info.deletion_vector.has_value());
        ASSERT_EQ(info.equality_deletes_objects.size(), 1);
        /// The worker matches the reference against the raw data file path, so it must stay unchanged.
        ASSERT_EQ(info.position_deletes_objects[0].reference_data_file_path, info.data_object_file_path_key.serialize());

        const bool absolute = antalya_version >= DBMS_ANTALYA_PROTOCOL_VERSION_WITH_ICEBERG_ABSOLUTE_PATH;
        EXPECT_EQ(info.position_deletes_objects[0].file_path, absolute ? pos_path : sent_keys.at(pos_path));
        EXPECT_EQ(info.deletion_vector->file_path, absolute ? dv_path : sent_keys.at(dv_path));
        EXPECT_EQ(info.equality_deletes_objects[0].file_path, absolute ? eq_path : sent_keys.at(eq_path));

        /// The worker must open received keys in the base storage as they are, but resolve received metadata paths.
        ASSERT_EQ(info.delete_file_keys_in_base_storage.size(), absolute ? 0uz : 3uz);
        for (const auto & [path, key] : info.delete_file_keys_in_base_storage)
            EXPECT_EQ(path, key);
    }
}


#if USE_AVRO
TEST(DatalakeStateSerde, PaimonStateSerde)
{
    for (const auto & index_manifest : {std::optional<String>{}, std::optional<String>{"index-manifest-1"}})
    {
        DataLakeTableStateSnapshot initial_state
            = Paimon::TableStateSnapshot(3, 1, "base", "delta", "COMPACT", 42, 10, 2, std::nullopt, 7, index_manifest);
        String str;
        {
            WriteBufferFromString write_buffer{str};
            serializeDataLakeTableStateSnapshot(initial_state, write_buffer);
        }
        ReadBufferFromMemory read_buffer(str);
        DataLakeTableStateSnapshot serde_state = deserializeDataLakeTableStateSnapshot(read_buffer);
        ASSERT_TRUE(read_buffer.eof());
        ASSERT_EQ(initial_state, serde_state);
        ASSERT_EQ(std::get<Paimon::TableStateSnapshot>(serde_state).index_manifest, index_manifest);
    }
}
#endif
