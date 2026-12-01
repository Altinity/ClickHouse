#pragma once

#include <pcg_random.hpp>
#include "config.h"

#include <DataTypes/IDataType.h>
#include <Interpreters/Context_fwd.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/FileNamesGenerator.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergPath.h>
#include <Poco/JSON/Object.h>


namespace DB
{

#if USE_AVRO

class MetadataGenerator
{
public:
    explicit MetadataGenerator(Poco::JSON::Object::Ptr metadata_object_);

    struct NextMetadataResult
    {
        Poco::JSON::Object::Ptr snapshot = nullptr;
        /// Metadata path for the manifest list file; resolve for I/O, serialize for writing into Iceberg metadata.
        Iceberg::IcebergPathFromMetadata manifest_list_path;
    };

    enum class SnapshotOperation
    {
        Append,
        Replace,
    };

    NextMetadataResult generateNextMetadata(
        FileNamesGenerator & generator,
        const Iceberg::IcebergPathFromMetadata & previous_metadata_file_path,
        Int64 parent_snapshot_id,
        Int64 added_files,
        Int64 added_records,
        Int64 added_files_size,
        Int64 num_partitions,
        Int64 added_delete_files,
        Int64 num_deleted_rows,
        std::optional<Int64> user_defined_snapshot_id = std::nullopt,
        std::optional<Int64> user_defined_timestamp = std::nullopt,
        SnapshotOperation operation = SnapshotOperation::Append,
        bool is_truncate = false);

    /// `allow_aggregate_function_states` is the table's `allow_aggregate_function_states_in_open_formats`.
    void generateAddColumnMetadata(
        const String & column_name,
        DataTypePtr type,
        bool first = false,
        const String & after_column = {},
        bool allow_aggregate_function_states = false);
    /// Create a manifest-only rewrite snapshot (`replace` operation) carrying `total-*` counters forward so `OPTIMIZE ... MANIFEST` is idempotent.
    NextMetadataResult generateManifestOnlySnapshot(
        FileNamesGenerator & generator,
        const Iceberg::IcebergPathFromMetadata & metadata_file_path,
        Int64 parent_snapshot_id);

    /// Create a `replace` snapshot for bin-packing compaction: atomically removes small files and adds merged files.
    NextMetadataResult generateReplaceSnapshot(
        FileNamesGenerator & generator,
        const Iceberg::IcebergPathFromMetadata & metadata_file_path,
        Int64 parent_snapshot_id,
        Int64 added_data_files,
        Int64 added_records,
        Int64 added_files_size,
        Int64 removed_data_files,
        Int64 removed_records,
        Int64 removed_files_size,
        Int64 num_partitions);

    /// Records the metadata file that the generated one replaces.
    void appendMetadataLog(const Iceberg::IcebergPathFromMetadata & previous_metadata_file_path, Int64 timestamp_ms);

    void generateDropColumnMetadata(const String & column_name, bool allow_aggregate_function_states = false);
    /// Returns false when neither the type nor the position changed (true no-op).
    /// Throws when the requested type differs from the current one but maps to the same Iceberg type.
    /// `context` supplies the settings used to map the stored Iceberg type back to a ClickHouse
    /// type (the timestamptz timezone and whether geo types are allowed). `allow_aggregate_function_states`
    /// is the table's `allow_aggregate_function_states_in_open_formats`.
    bool generateModifyColumnMetadata(
        const String & column_name,
        DataTypePtr type,
        ContextPtr context,
        bool first = false,
        const String & after_column = {},
        bool allow_aggregate_function_states = false);
    void generateRenameColumnMetadata(
        const String & column_name, const String & new_column_name, bool allow_aggregate_function_states = false);

    /// A commit attempt can land in the catalog even when the client observes a failure
    /// (the Iceberg "commit state unknown" case, e.g. a proxy returning 5xx after the catalog
    /// applied the update). These predicates let a retry detect that the requested change is
    /// already present instead of applying it a second time and failing.
    /// `first` and `after_column` are checked against the field order, as for `isModifyColumnApplied`.
    bool isAddColumnApplied(const String & column_name, DataTypePtr type, bool first = false, const String & after_column = {}) const;
    bool isDropColumnApplied(const String & column_name) const;
    bool isRenameColumnApplied(const String & column_name, const String & new_column_name) const;
    /// `type` may be null for a position-only `MODIFY COLUMN`; `first` and `after_column` are checked against the field order.
    /// `allow_aggregate_function_states` is the table's `allow_aggregate_function_states_in_open_formats`.
    bool isModifyColumnApplied(
        const String & column_name,
        DataTypePtr type,
        bool first = false,
        const String & after_column = {},
        bool allow_aggregate_function_states = false) const;

private:
    Poco::JSON::Object::Ptr metadata_object;

    pcg64_fast gen;
    std::uniform_int_distribution<Int64> dis;

    Int64 getMaxSequenceNumber();
    Poco::JSON::Object::Ptr getParentSnapshot(Int64 parent_snapshot_id);

    /// Appends a `replace` snapshot with the given `summary`, makes it current and records it in the logs.
    /// `summary` gets `total-*` counters equal to the parent totals shifted by the deltas.
    NextMetadataResult appendReplaceSnapshot(
        FileNamesGenerator & generator,
        const Iceberg::IcebergPathFromMetadata & metadata_file_path,
        Int64 parent_snapshot_id,
        Poco::JSON::Object::Ptr summary,
        Int64 records_delta,
        Int64 files_size_delta,
        Int64 data_files_delta);

    /// Returns the schema referenced by `current-schema-id`, or nullptr when it is absent.
    Poco::JSON::Object::Ptr findCurrentSchema() const;
    /// Returns the schema referenced by `current-schema-id`, throwing when it is absent.
    Poco::JSON::Object::Ptr getCurrentSchema() const;
};

#endif

}
