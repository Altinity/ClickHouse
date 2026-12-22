#include <Interpreters/ClusterFunctionReadTask.h>
#include <Interpreters/SetSerialization.h>
#include <Interpreters/Context.h>
#include <AggregateFunctions/AggregateFunctionGroupBitmapData.h>
#include <Core/Settings.h>
#include <Core/ProtocolDefines.h>
#include <Core/AntalyaProtocol.h>
#include <DataTypes/DataTypesBinaryEncoding.h>
#include <Common/Exception.h>
#include <Common/logger_useful.h>
#include <IO/WriteHelpers.h>
#include <IO/ReadHelpers.h>
#include <Interpreters/ActionsDAG.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergDataObjectInfo.h>
#include <Storages/ObjectStorage/StorageObjectStorageSource.h>
#include <Formats/FormatFactory.h>
#include <Processors/Formats/Impl/ParquetV3BlockInputFormat.h>

namespace DB
{
namespace ErrorCodes
{
    extern const int UNKNOWN_PROTOCOL;
    extern const int PROTOCOL_VERSION_MISMATCH;
    extern const int LOGICAL_ERROR;
}
namespace Setting
{
    extern const SettingsBool cluster_function_process_archive_on_multiple_nodes;
}

namespace
{

/// An empty DAG is the on-wire stand-in for a missing `schema_transform`. A transform that only
/// adds columns has outputs and no inputs; that is still schema evolution and must be kept.
bool schemaTransformCarriesColumns(const ActionsDAG & dag)
{
    return !dag.getInputs().empty() || !dag.getOutputs().empty();
}

}

ClusterFunctionReadTaskResponse::ClusterFunctionReadTaskResponse(ObjectInfoPtr object, const ContextPtr & context)
{
    if (!object)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "`object` cannot be null");

    if (object->data_lake_metadata.has_value())
        data_lake_metadata = object->data_lake_metadata.value();

#if USE_AVRO
    if (auto iceberg_object = std::dynamic_pointer_cast<IcebergDataObjectInfo>(object))
    {
        iceberg_info = iceberg_object->info;
        if (iceberg_object->name_mapping.has_value())
            iceberg_name_mapping = *iceberg_object->name_mapping ? (*iceberg_object->name_mapping)->getJSON() : String{};
        iceberg_name_mapping_required = iceberg_object->isReadWithNameMapping();
    }
#endif

    file_meta_info = object->relative_path_with_metadata.file_meta_info;

    if (object->relative_path_with_metadata.getCommand().isValid())
        path = object->relative_path_with_metadata.getCommand().toString();
    else
    {
        const bool send_over_whole_archive = !context->getSettingsRef()[Setting::cluster_function_process_archive_on_multiple_nodes];
        path = send_over_whole_archive ? object->getPathOrPathToArchiveIfArchive() : object->getPath();
    }

    read_source_index = object->relative_path_with_metadata.read_source_index;

    file_bucket_info = object->file_bucket_info;
}

ClusterFunctionReadTaskResponse::ClusterFunctionReadTaskResponse(const std::string & path_)
    : path(path_)
{
}

ObjectInfoPtr ClusterFunctionReadTaskResponse::getObjectInfo() const
{
    if (isEmpty())
        return {};

    ObjectInfoPtr object;

    if (iceberg_info.has_value())
    {
#if USE_AVRO
        auto iceberg_object = std::make_shared<IcebergDataObjectInfo>(RelativePathWithMetadata{path});
        iceberg_object->info = iceberg_info.value();
        if (iceberg_name_mapping.has_value())
            iceberg_object->name_mapping = iceberg_name_mapping->empty()
                ? nullptr
                : std::make_shared<const Iceberg::MetadataNameMapping>(*iceberg_name_mapping);
        object = iceberg_object;
#else
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Iceberg support is disabled");
#endif
    }
    else
    {
        object = std::make_shared<ObjectInfo>(path);
    }
    object->relative_path_with_metadata.read_source_index = read_source_index;
    object->data_lake_metadata = data_lake_metadata;
    object->file_bucket_info = file_bucket_info;
    if (file_meta_info.has_value())
        object->relative_path_with_metadata.file_meta_info = file_meta_info;

    return object;
}

void ClusterFunctionReadTaskResponse::serialize(WriteBuffer & out, size_t worker_protocol_version, UInt64 worker_antalya_protocol_version) const
{
    auto protocol_version
        = std::min(static_cast<UInt64>(worker_protocol_version), static_cast<UInt64>(DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION));

    /// Fail closed: protocol < 2 omits `schema_transform`, so workers would skip data-lake schema
    /// evolution and return wrong columns / values. An output-only DAG (added columns, no inputs)
    /// is still evolution; only a fully empty DAG is the missing-transform sentinel.
    if (protocol_version < DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_DATA_LAKE_METADATA
        && data_lake_metadata.schema_transform
        && schemaTransformCarriesColumns(*data_lake_metadata.schema_transform))
    {
        throw Exception(
            ErrorCodes::UNKNOWN_PROTOCOL,
            "Worker protocol version {} cannot carry `schema_transform`, which is required for "
            "distributed data-lake reads with schema evolution (minimum protocol version: {})",
            protocol_version,
            DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_DATA_LAKE_METADATA);
    }

    /// Fail closed: downgrading would omit deletion / selection vectors and return deleted rows.
    if (protocol_version < DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_EXCLUDED_ROWS
        && hasNonEmptyExcludedRows(data_lake_metadata))
    {
        throw Exception(
            ErrorCodes::UNKNOWN_PROTOCOL,
            "Worker protocol version {} cannot carry `excluded_rows`, which is required for distributed "
            "reads with deletion vectors / selection vectors (minimum protocol version: {})",
            protocol_version,
            DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_EXCLUDED_ROWS);
    }

    /// Fail closed: protocol < 3 omits `iceberg_info`, so workers rebuild a plain `ObjectInfo`
    /// and lose Iceberg schema IDs / file format / delete transforms.
    if (protocol_version < DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_ICEBERG_METADATA
        && iceberg_info.has_value())
    {
        throw Exception(
            ErrorCodes::UNKNOWN_PROTOCOL,
            "Worker protocol version {} cannot carry `iceberg_info` "
            "(minimum protocol version: {})",
            protocol_version,
            DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_ICEBERG_METADATA);
    }

    /// Fail closed: protocol < 4 omits `file_bucket_info`, so each bucket task becomes a full-file
    /// read and bucket-split cluster queries return duplicated rows.
    if (protocol_version < DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_FILE_BUCKETS_INFO
        && file_bucket_info)
    {
        throw Exception(
            ErrorCodes::UNKNOWN_PROTOCOL,
            "Worker protocol version {} cannot carry `file_bucket_info`, which is required for "
            "distributed bucket-split reads (minimum protocol version: {})",
            protocol_version,
            DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_FILE_BUCKETS_INFO);
    }

    writeVarUInt(protocol_version, out);
    writeStringBinary(path, out);

    if (protocol_version >= DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_DATA_LAKE_METADATA)
    {
        SerializedSetsRegistry registry;
        if (data_lake_metadata.schema_transform)
            data_lake_metadata.schema_transform->serialize(out, registry);
        else
            ActionsDAG().serialize(out, registry);

        if (protocol_version >= DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_EXCLUDED_ROWS)
        {
            if (data_lake_metadata.excluded_rows)
                data_lake_metadata.excluded_rows->write(out);
            else
                DataLakeObjectMetadata::ExcludedRows().write(out);
        }
    }

    if (protocol_version >= DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_FILE_BUCKETS_INFO)
    {
        if (file_bucket_info)
        {
            /// Write format name so we can create appropriate file bucket info during deserialization.
            writeStringBinary(file_bucket_info->getFormatName(), out);
            file_bucket_info->serialize(out);
        }
        else
        {
            /// Write empty string as format name if file_bucket_info is not set.
            writeStringBinary("", out);
        }
    }

    if (protocol_version >= DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_ICEBERG_METADATA)
    {
        if (iceberg_info.has_value())
        {
            writeVarUInt(1, out);
            iceberg_info->serializeForClusterFunctionProtocol(out, protocol_version, worker_antalya_protocol_version);
        }
        else
        {
            writeVarUInt(0, out);
        }
    }

    if (protocol_version >= DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_READ_SOURCE_INDEX)
    {
        writeVarUInt(read_source_index.has_value(), out);
        if (read_source_index)
            writeVarUInt(*read_source_index, out);
    }
    else if (read_source_index.has_value())
    {
        /// Fail closed: downgrading the task to a path-only `ObjectInfo` would make the worker treat all
        /// web URL shards as failover for that path, reading only the first available source and silently
        /// missing rows from the other shards. A worker that cannot carry `read_source_index` must not run
        /// such a task.
        throw Exception(
            ErrorCodes::UNKNOWN_PROTOCOL,
            "Worker protocol version {} cannot carry `read_source_index`, which is required for distributed "
            "reads of wildcard URL shards (minimum protocol version: {})",
            protocol_version,
            DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_READ_SOURCE_INDEX);
    }

    if (worker_antalya_protocol_version >= DBMS_ANTALYA_PROTOCOL_VERSION_WITH_READ_TASK_EXTENSIONS)
    {
        if (file_meta_info && *file_meta_info)
        {
            writeVarUInt(1, out);
            (*file_meta_info)->serialize(out);
        }
        else
            writeVarUInt(0, out);

        if (retry_after_us)
        {
            writeVarUInt(1, out);
            writeVarUInt(*retry_after_us, out);
        }
        else
            writeVarUInt(0, out);
    }

    if (worker_antalya_protocol_version >= DBMS_ANTALYA_PROTOCOL_VERSION_WITH_ICEBERG_NAME_MAPPING)
    {
        writeVarUInt(iceberg_name_mapping.has_value(), out);
        if (iceberg_name_mapping)
            writeStringBinary(*iceberg_name_mapping, out);
    }
    else if (iceberg_name_mapping_required)
    {
        /// Fail closed: such a worker reads a Parquet file with the schema it was written with, not with the schema of the
        /// query through the name mapping, so it would resolve the columns of a file without field ids differently. Any other
        /// file it reads like the initiator, so the name mapping is not sent for it.
        throw Exception(
            ErrorCodes::PROTOCOL_VERSION_MISMATCH,
            "Iceberg data file {} is read with a name mapping, which a worker of Antalya protocol version {} cannot get "
            "(minimum version: {}). Upgrade every node of the cluster",
            path,
            worker_antalya_protocol_version,
            DBMS_ANTALYA_PROTOCOL_VERSION_WITH_ICEBERG_NAME_MAPPING);
    }
}

void ClusterFunctionReadTaskResponse::deserialize(ReadBuffer & in, UInt64 antalya_protocol_version)
{
    deserialize(in, antalya_protocol_version, Context::getGlobalContextInstance());
}

void ClusterFunctionReadTaskResponse::deserialize(ReadBuffer & in, UInt64 antalya_protocol_version, const ContextPtr & context)
{
    size_t protocol_version = 0;
    readVarUInt(protocol_version, in);
    if (protocol_version < DBMS_CLUSTER_INITIAL_PROCESSING_PROTOCOL_VERSION || protocol_version > DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION)
    {
        throw Exception(
            ErrorCodes::UNKNOWN_PROTOCOL,
            "Supported protocol versions are in range [{}, {}], got: {}",
            DBMS_CLUSTER_INITIAL_PROCESSING_PROTOCOL_VERSION,
            DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION,
            protocol_version);
    }

    readStringBinary(path, in);
    if (protocol_version >= DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_DATA_LAKE_METADATA)
    {
        DeserializedSetsRegistry registry;
        auto transform = std::make_shared<ActionsDAG>(
            ActionsDAG::deserialize(in, registry, context, getBinaryTypeDecodingComplexityLimit(context)));

        if (!path.empty() && schemaTransformCarriesColumns(*transform))
        {
            data_lake_metadata.schema_transform = std::move(transform);
        }
        if (protocol_version >= DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_EXCLUDED_ROWS)
        {
            data_lake_metadata.excluded_rows = std::make_shared<DataLakeObjectMetadata::ExcludedRows>();
            data_lake_metadata.excluded_rows->read(in);
        }
    }

    if (protocol_version >= DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_FILE_BUCKETS_INFO)
    {
        String format;
        readStringBinary(format, in);
        if (!format.empty())
        {
            file_bucket_info = FormatFactory::instance().getFileBucketInfo(format);
            file_bucket_info->deserialize(in);
        }
    }
    if (protocol_version >= DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_ICEBERG_METADATA)
    {
        auto has_iceberg_metadata = false;
        readVarUInt(has_iceberg_metadata, in);
        if (has_iceberg_metadata)
        {
            iceberg_info = Iceberg::IcebergObjectSerializableInfo{};
            iceberg_info->deserializeForClusterFunctionProtocol(in, protocol_version);
        }
    }
    if (protocol_version >= DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_READ_SOURCE_INDEX)
    {
        bool has_read_source_index = false;
        readVarUInt(has_read_source_index, in);
        if (has_read_source_index)
        {
            UInt64 value = 0;
            readVarUInt(value, in);
            read_source_index = value;
        }
    }

    if (antalya_protocol_version >= DBMS_ANTALYA_PROTOCOL_VERSION_WITH_READ_TASK_EXTENSIONS)
    {
        UInt64 has_file_meta_info = 0;
        readVarUInt(has_file_meta_info, in);
        if (has_file_meta_info)
            file_meta_info = std::make_shared<DataFileMetaInfo>(DataFileMetaInfo::deserialize(in));

        UInt64 has_retry_after_us = 0;
        readVarUInt(has_retry_after_us, in);
        if (has_retry_after_us)
        {
            UInt64 value = 0;
            readVarUInt(value, in);
            retry_after_us = value;
        }
    }

    if (antalya_protocol_version >= DBMS_ANTALYA_PROTOCOL_VERSION_WITH_ICEBERG_NAME_MAPPING)
    {
        UInt64 has_iceberg_name_mapping = 0;
        readVarUInt(has_iceberg_name_mapping, in);
        if (has_iceberg_name_mapping)
        {
            iceberg_name_mapping.emplace();
            readStringBinary(*iceberg_name_mapping, in);
        }
    }
    else if (iceberg_info.has_value())
    {
        /// An initiator of an older version does not read Parquet files by a name mapping.
        iceberg_name_mapping.emplace();
    }
}

}
