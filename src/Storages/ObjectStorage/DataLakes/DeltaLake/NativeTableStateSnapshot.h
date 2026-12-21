#pragma once

#include "config.h"

#if USE_PARQUET

#include <Core/Field.h>
#include <Core/NamesAndTypes.h>
#include <Core/Types.h>
#include <DataTypes/DataTypeFactory.h>
#include <IO/ReadBuffer.h>
#include <IO/ReadHelpers.h>
#include <IO/WriteBuffer.h>
#include <IO/WriteHelpers.h>

#include <algorithm>
#include <unordered_map>
#include <vector>

namespace DB
{

struct DeltaLakePartitionColumn
{
    NameAndTypePair name_and_type;
    Field value;

    bool operator ==(const DeltaLakePartitionColumn & other) const = default;
};

/// Data file -> partition columns
using DeltaLakePartitionColumns = std::unordered_map<std::string, std::vector<DeltaLakePartitionColumn>>;

/// Pinned state of a native (`DeltaLakeMetadata`) table: the data files, partition values and schema
/// obtained by replaying `_delta_log` on the initiator. Serialized into the distributed plan so that
/// workers read exactly the same files instead of replaying the log again.
struct DeltaLakeNativeTableStateSnapshot
{
    Strings data_files;
    NamesAndTypesList schema;
    DeltaLakePartitionColumns partition_columns;

    bool operator ==(const DeltaLakeNativeTableStateSnapshot & other) const = default;

    void serialize(WriteBuffer & out) const
    {
        writeVarUInt(data_files.size(), out);
        for (const auto & data_file : data_files)
            writeStringBinary(data_file, out);

        schema.writeTextWithNamesInStorage(out);

        writeVarUInt(partition_columns.size(), out);
        for (const auto & [data_file, columns] : partition_columns)
        {
            writeStringBinary(data_file, out);
            writeVarUInt(columns.size(), out);
            for (const auto & column : columns)
            {
                writeStringBinary(column.name_and_type.name, out);
                writeStringBinary(column.name_and_type.type->getName(), out);
                writeFieldBinary(column.value, out);
            }
        }
    }

    static DeltaLakeNativeTableStateSnapshot deserialize(ReadBuffer & in)
    {
        DeltaLakeNativeTableStateSnapshot result;

        size_t data_files_count = 0;
        readVarUInt(data_files_count, in);
        result.data_files.reserve(std::min<size_t>(data_files_count, 1024));
        for (size_t i = 0; i < data_files_count; ++i)
        {
            String data_file;
            readStringBinary(data_file, in);
            result.data_files.push_back(std::move(data_file));
        }

        result.schema.readTextWithNamesInStorage(in);

        size_t partition_files_count = 0;
        readVarUInt(partition_files_count, in);
        result.partition_columns.reserve(std::min<size_t>(partition_files_count, 1024));
        for (size_t i = 0; i < partition_files_count; ++i)
        {
            String data_file;
            readStringBinary(data_file, in);

            size_t columns_count = 0;
            readVarUInt(columns_count, in);
            std::vector<DeltaLakePartitionColumn> columns;
            columns.reserve(std::min<size_t>(columns_count, 1024));
            for (size_t j = 0; j < columns_count; ++j)
            {
                String name;
                readStringBinary(name, in);
                String type_name;
                readStringBinary(type_name, in);
                DeltaLakePartitionColumn column;
                column.name_and_type = NameAndTypePair{name, DataTypeFactory::instance().get(type_name)};
                column.value = readFieldBinary(in);
                columns.push_back(std::move(column));
            }
            result.partition_columns.emplace(std::move(data_file), std::move(columns));
        }

        return result;
    }
};

}

#endif
