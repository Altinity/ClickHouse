#pragma once
#include <Core/Types.h>
#include <Storages/ObjectStorage/DataLakes/DataLakeObjectMetadata.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergDataObjectInfo.h>
#include <Storages/ObjectStorage/IObjectIterator.h>


namespace DB
{
class ReadBuffer;
class WriteBuffer;

/// A response send from initiator in Cluster functions (S3Cluster, etc)
struct ClusterFunctionReadTaskResponse
{
    ClusterFunctionReadTaskResponse() = default;
    explicit ClusterFunctionReadTaskResponse(const std::string & path_);
    explicit ClusterFunctionReadTaskResponse(ObjectInfoPtr object, const ContextPtr & context);

    /// Data path (object path, in case of object storage).
    String path;
    std::optional<size_t> read_source_index;
    std::optional<size_t> archive_entry_index;
    FileBucketInfoPtr file_bucket_info;
    /// Object metadata path, in case of data lake object.
    DataLakeObjectMetadata data_lake_metadata;
    /// Iceberg object metadata
    std::optional<Iceberg::IcebergObjectSerializableInfo> iceberg_info;
    /// The size of a data lake object recorded in the table metadata, unless `iceberg_info` carries it.
    std::optional<size_t> file_size_hint;

    /// Convert received response into ObjectInfo.
    [[nodiscard]] ObjectInfoPtr getObjectInfo() const;

    /// Whether response is empty.
    /// It is used to identify an end of processing.
    [[nodiscard]] bool isEmpty() const { return path.empty(); }

    /// Serialize according to the protocol version.
    /// `antalya_protocol_version` is the version negotiated with the worker in the `Hello`, see `AntalyaProtocol.h`.
    void serialize(WriteBuffer & out, size_t worker_protocol_version, UInt64 antalya_protocol_version) const;
    /// Deserialize. Protocol version will be received from `in`
    /// and the result will be deserialized accordingly.
    /// `antalya_protocol_version` is not in the payload: it is the version negotiated with the initiator in the `Hello`.
    void deserialize(ReadBuffer & in, const ContextPtr & context, UInt64 antalya_protocol_version);
};

using ClusterFunctionReadTaskResponsePtr = std::shared_ptr<ClusterFunctionReadTaskResponse>;
using ClusterFunctionReadTaskCallback = std::function<ClusterFunctionReadTaskResponsePtr()>;

}
