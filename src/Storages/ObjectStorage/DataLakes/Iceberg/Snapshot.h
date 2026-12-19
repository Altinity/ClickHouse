#pragma once
#include "config.h"

#if USE_AVRO

#include <DataTypes/DataTypeDateTime64.h>
#include <Poco/JSON/Array.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergMetadataFilesCache.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/ManifestFile.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/NameMapping.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/SnapshotSummary.h>

namespace DB::Iceberg
{

struct IcebergDataSnapshot
{
    DB::ManifestFileCacheKeys manifest_list_entries;
    Int64 snapshot_id;
    Int64 schema_id_on_snapshot_commit;
    /// Row-count hint from the snapshot summary (`total-records`). Only used to log a
    /// warning when it disagrees with the row count derived from the manifest files; never
    /// used as a data source, because the summary is maintained incrementally by writers
    /// and a corrupted commit in the table history poisons it silently.
    std::optional<size_t> total_rows;
    std::optional<size_t> total_bytes;
    std::optional<size_t> total_position_delete_rows;
    /// Rows in equality-delete files (snapshot summary). Not a count of deleted data rows;
    /// used only to fail closed early when present and > 0.
    std::optional<size_t> total_equality_delete_rows;
    std::optional<String> partition_key;
    std::optional<String> sorting_key;
    Poco::JSON::Array::Ptr partition_specs;
    /// The name mapping of the metadata the snapshot was taken from. May be null.
    MetadataNameMappingPtr name_mapping;
    /// The current schema of that metadata. The field ids of the name mapping are those of this schema (a schema change
    /// keeps the mapping current), so the mapping does not apply to a read of another schema, e.g. time travel.
    Int32 name_mapping_schema_id = 0;

    std::optional<size_t> getTotalRows() const
    {
        if (!total_rows.has_value() || !total_position_delete_rows.has_value())
            return std::nullopt;
        /// Fail closed on inconsistent summary: unsigned subtract would wrap to a huge COUNT.
        if (*total_position_delete_rows > *total_rows)
            return std::nullopt;
        return *total_rows - *total_position_delete_rows;
    }
};

using IcebergDataSnapshotPtr = std::shared_ptr<IcebergDataSnapshot>;

struct IcebergHistoryRecord
{
    Int64 snapshot_id{};
    DB::DateTime64 made_current_at{};
    Int64 parent_id{};
    bool is_current_ancestor{};
    Iceberg::IcebergPathFromMetadata manifest_list_path;
    std::optional<Iceberg::SnapshotSummary> snapshot_summary;
};

using IcebergHistory = std::vector<Iceberg::IcebergHistoryRecord>;
}

#endif
