#pragma once

#include "config.h"
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergTableStateSnapshot.h>

#if USE_PARQUET
#include <Storages/ObjectStorage/DataLakes/DeltaLake/NativeTableStateSnapshot.h>
#endif

#if USE_PARQUET && USE_DELTA_KERNEL_RS
#include <Storages/ObjectStorage/DataLakes/DeltaLake/DeltaLakeTableStateSnapshot.h>
#endif

#if USE_AVRO
#include <Storages/ObjectStorage/DataLakes/Paimon/PaimonTableStateSnapshot.h>
#endif

namespace DB
{

enum DataLakeTableStateSnapshotType
{
    ICEBERG_TABLE_STATE_SNAPSHOT = 1,
    DELTA_LAKE_TABLE_STATE_SNAPSHOT = 2,
    PAIMON_TABLE_STATE_SNAPSHOT = 3,
    DELTA_LAKE_NATIVE_TABLE_STATE_SNAPSHOT = 4,
};

// This state should be preserved as simple as possible to allow serialization/deserialization.
using DataLakeTableStateSnapshot = std::variant<
    Iceberg::TableStateSnapshot
#if USE_PARQUET
    , DeltaLakeNativeTableStateSnapshot
#endif
#if USE_PARQUET && USE_DELTA_KERNEL_RS
    , DeltaLake::TableStateSnapshot
#endif
#if USE_AVRO
    , Paimon::TableStateSnapshot
#endif
>;

void serializeDataLakeTableStateSnapshot(DataLakeTableStateSnapshot state, WriteBuffer & out);
DataLakeTableStateSnapshot deserializeDataLakeTableStateSnapshot(ReadBuffer & in);
}
