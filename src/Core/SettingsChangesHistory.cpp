#include <Core/SettingsChangesHistory.h>

#include <Common/Exception.h>

#include <optional>

namespace DB
{

namespace ErrorCodes
{
    extern const int LOGICAL_ERROR;
}

void addSettingChangesHistory(
    VersionToSettingsChangesMap & history,
    std::string_view setting_name,
    std::initializer_list<SettingsChangesHistory::SettingChangeRecord> records)
{
    std::optional<ClickHouseVersion> newer_version;
    for (const auto & record : records)
    {
        ClickHouseVersion version(record.version);
        if (newer_version && version >= *newer_version)
            throw Exception(
                ErrorCodes::LOGICAL_ERROR,
                "The history of setting '{}' must list each version once, newest first, but '{}' follows '{}'",
                setting_name, version.toString(), newer_version->toString());
        newer_version = version;

        history[version].push_back(
            {String(setting_name), record.previous_value, record.new_value, String(record.reason), record.compatibility_mode});
    }
}

/// The records of Antalya-specific settings, taken from the latest Antalya 26.8 release. They are commented out
/// until the setting is forward-ported: uncomment the call for a setting together with the PR that declares it.
/// The records of one setting must be newest first, one per version.
void addAntalyaSettingsChangesHistory([[maybe_unused]] VersionToSettingsChangesMap & history)
{
    // clang-format off
    /// 26.8
    addSettingChangesHistory(history, "object_storage_cluster_join_mode", {{"26.8", "allow", "allow", "New setting"}});
    addSettingChangesHistory(history, "export_merge_tree_part_schema_mismatch_mode", {{"26.8", "strict", "strict", "New setting to allow EXPORT PART/EXPORT PARTITION when the source table has more columns than the destination"}});
    addSettingChangesHistory(history, "export_merge_tree_partition_retry_initial_backoff_seconds", {{"26.8", 5, 5, "New setting for exponential back-off between failed part export retries in an export partition task"}});
    addSettingChangesHistory(history, "export_merge_tree_partition_retry_max_backoff_seconds", {{"26.8", 300, 300, "New setting capping the exponential back-off between failed part export retries in an export partition task"}});

    /// 26.8.57.20001.altinityantalya
    // addSettingChangesHistory(history, "input_format_parquet_use_constant_column_optimization", {{"26.8.57.20001.altinityantalya", false, true, "New setting: when a Parquet column chunk provably holds a single value in every row (per its statistics), materialize that value directly instead of reading and decoding the column's data pages."}});

    /// 26.8.54.20001.altinityantalya
    // addSettingChangesHistory(history, "input_format_parquet_bloom_filter_coalesce_max_bytes", {{"26.8.54.20001.altinityantalya", 0, 64 * 1024 * 1024, "Read contiguous Parquet bloom filters, or a small file that has many of them, in one request."}});
    // addSettingChangesHistory(history, "input_format_parquet_prefetch_bandwidth_hide_seconds", {{"26.8.54.20001.altinityantalya", 0., 0., "New setting: read back-pressure for the Parquet v3 reader; stop prefetching compressed data pages ahead of decoding once in-flight compressed bytes exceed this many seconds of measured throughput. 0 (default) disables it."}});

    /// 26.8.39.20001.altinityantalya
    // addSettingChangesHistory(history, "allow_aggregate_function_states_in_open_formats", {{"26.8.39.20001.altinityantalya", false, false, "New setting allowing aggregate function states in Parquet files and Iceberg tables. With it disabled, the ClickHouse types recorded in them are not applied, a state column reads as `String`, and writing a state throws `SUPPORT_IS_DISABLED`."}});
    // addSettingChangesHistory(history, "export_merge_tree_part_check_destination_schema_staleness_ms", {{"26.8.39.20001.altinityantalya", 0, 5000, "New setting: how stale the latest Iceberg destination metadata version may be when each part export task checks that the destination schema and partition spec did not change since the export was scheduled."}});
    addSettingChangesHistory(history, "export_merge_tree_part_allow_lossy_cast", {{"26.8.39.20001.altinityantalya", false, false, "The setting is obsolete. `EXPORT PART` and `EXPORT PARTITION` cast values the way `INSERT ... SELECT` does."}});

    /// 26.8.35.20001.altinityantalya
    // addSettingChangesHistory(history, "input_format_parquet_read_alignment_bytes", {{"26.8.35.20001.altinityantalya", 0, 0, "New experimental setting: do not merge neighbouring Parquet read ranges across a multiple of this size (for example the writer's multipart part size). 0 disables."}});
    // addSettingChangesHistory(history, "input_format_parquet_read_alignment_min_bytes", {{"26.8.35.20001.altinityantalya", 1048576, 1048576, "New experimental setting: anti-fragmentation guard for Parquet read alignment - do not cut a merge at a boundary when the part before the boundary of the run of neighbouring ranges that the cut would leave is smaller than this. Default 1 MiB."}});
    // addSettingChangesHistory(history, "delta_lake_clustering_predicate_fallback", {{"26.8.35.20001.altinityantalya", false, true, "New setting to enable clustering-aware predicate fallback for Delta Lake tables with Liquid Clustering."}});
    // addSettingChangesHistory(history, "allow_object_storage_cluster_distributed_join", {{"26.8.35.20001.altinityantalya", false, false, "New setting to dispatch a whole `JOIN` query to the cluster of its driving `DataLake` table. A query that cannot be dispatched uses `object_storage_cluster_join_mode`."}});
    // addSettingChangesHistory(history, "input_format_parquet_detect_variant_by_structure", {{"26.8.35.20001.altinityantalya", false, true, "New setting to read Spark variant columns, which have no `VARIANT` logical type, as `Dynamic` instead of `Tuple`"}});
    // addSettingChangesHistory(history, "use_iceberg_manifest_list_partition_pruning", {{"26.8.35.20001.altinityantalya", false, true, "New setting to skip Iceberg manifest files whose manifest-list partition summaries cannot match the query filter, without reading them."}});
    // addSettingChangesHistory(history, "allow_experimental_iceberg_add_files", {{"26.8.35.20001.altinityantalya", false, false, "New setting to gate the experimental Iceberg command `ALTER TABLE ... EXECUTE add_files`."}});
    // addSettingChangesHistory(history, "input_format_parquet_footer_read_size", {{"26.8.35.20001.altinityantalya", 65536, 0, "New setting for the Parquet footer initial read size; 0 reads 64 KiB of a local file and sizes the read adaptively for other sources. Before this setting the reader always read a fixed 64 KiB tail. `compatibility` with 26.8 restores that fixed read."}});

    /// 26.6.8.20003.altinityantalya
    // addSettingChangesHistory(history, "iceberg_target_data_file_size_bytes", {{"26.6.8.20003.altinityantalya", 536870912, 536870912, "Target file size for Iceberg bin-packing compaction (default 512 MiB)."}});
    // addSettingChangesHistory(history, "iceberg_min_data_file_size_bytes", {{"26.6.8.20003.altinityantalya", 402653184, 402653184, "Files below this size are candidates for Iceberg bin-packing compaction (default 384 MiB)."}});

    /// 26.6.2.20001.altinityantalya
    // addSettingChangesHistory(history, "data_lake_delete_data_on_drop", {{"26.6.2.20001.altinityantalya", false, false, "New setting that unifies dropping of data lake data; the released `iceberg_delete_data_on_drop` is kept as an alias for it."}});
    // addSettingChangesHistory(history, "object_storage_propagate_credentials_to_other_storages", {{"26.6.2.20001.altinityantalya", false, false, "New setting, allowing to reuse the base storage's `S3` credentials for a secondary object storage, even if the target endpoint differs from the base one. Disabled by default. Ignored while `s3_allow_server_credentials_in_user_queries` is disabled."}});
    // addSettingChangesHistory(history, "datalake_ignore_unsupported_table_properties", {{"26.6.2.20001.altinityantalya", false, false, "New setting: allow `CREATE TABLE` and `SHOW CREATE TABLE` in a `DataLakeCatalog` to omit unsupported table properties."}});
    // addSettingChangesHistory(history, "object_storage_cluster_fallback_to_local_if_empty", {{"26.6.2.20001.altinityantalya", false, false, "New setting"}});
    // addSettingChangesHistory(history, "use_puffin_files_cache", {{"26.6.2.20001.altinityantalya", false, true, "Enables cache of parsed Puffin file content such as deletion vectors."}});

    /// 26.1.3.20001.altinityantalya
    addSettingChangesHistory(history, "iceberg_partition_timezone", {{"26.1.3.20001.altinityantalya", "", "", "New setting."}});
    addSettingChangesHistory(history, "export_merge_tree_part_filename_pattern", {{"26.1.3.20001.altinityantalya", "", "{part_name}_{checksum}", "New setting"}});
    addSettingChangesHistory(history, "object_storage_remote_initiator_cluster", {{"26.1.3.20001.altinityantalya", "", "", "New setting."}});
    addSettingChangesHistory(history, "export_merge_tree_partition_task_timeout_seconds", {{"26.8", "3600", "86400", "Increase default value to make it more realistic"}, {"26.1.3.20001.altinityantalya", 0, 3600, "New setting to control the timeout for export partition tasks."}});
    addSettingChangesHistory(history, "export_merge_tree_partition_manifest_ttl", {{"26.1.3.20001.altinityantalya", 180, 86400, "Reasonable default for real usage"}, {"25.8.16.20001.altinityantalya", 180, 180, "New setting."}});

    /// 25.8.16.20001.altinityantalya
    // addSettingChangesHistory(history, "allow_database_iceberg", {{"25.8.16.20001.altinityantalya", false, true, "Turned ON by default for Antalya."}});
    // addSettingChangesHistory(history, "allow_database_unity_catalog", {{"25.8.16.20001.altinityantalya", false, true, "Turned ON by default for Antalya."}});
    // addSettingChangesHistory(history, "allow_database_glue_catalog", {{"25.8.16.20001.altinityantalya", false, true, "Turned ON by default for Antalya."}});
    addSettingChangesHistory(history, "iceberg_timezone_for_timestamptz", {{"25.8.16.20001.altinityantalya", "UTC", "UTC", "New setting."}});
    addSettingChangesHistory(history, "object_storage_remote_initiator", {{"25.8.16.20001.altinityantalya", false, false, "New setting."}});
    addSettingChangesHistory(history, "allow_experimental_iceberg_read_optimization", {{"25.8.16.20001.altinityantalya", true, true, "New setting."}});
    addSettingChangesHistory(history, "lock_object_storage_task_distribution_ms", {{"25.8.16.20001.altinityantalya", 500, 500, "New setting."}});
    addSettingChangesHistory(history, "allow_retries_in_cluster_requests", {{"25.8.16.20001.altinityantalya", false, false, "New setting"}});
    addSettingChangesHistory(history, "allow_experimental_export_merge_tree_part", {{"25.8.16.20001.altinityantalya", false, true, "Turned ON by default for Antalya."}});
    addSettingChangesHistory(history, "export_merge_tree_part_overwrite_file_if_exists", {{"25.8.16.20001.altinityantalya", false, false, "New setting."}});
    addSettingChangesHistory(history, "export_merge_tree_partition_force_export", {{"25.8.16.20001.altinityantalya", false, false, "New setting."}});
    addSettingChangesHistory(history, "export_merge_tree_partition_max_retries", {{"25.8.16.20001.altinityantalya", 3, 3, "New setting."}});
    addSettingChangesHistory(history, "export_merge_tree_part_file_already_exists_policy", {{"25.8.16.20001.altinityantalya", "skip", "skip", "New setting."}});
    // addSettingChangesHistory(history, "hybrid_table_auto_cast_columns", {{"25.8.16.20001.altinityantalya", true, true, "New setting to automatically cast Hybrid table columns when segments disagree on types. Default enabled."}});
    // addSettingChangesHistory(history, "allow_experimental_hybrid_table", {{"25.8.16.20001.altinityantalya", false, false, "Added new setting to allow the Hybrid table engine."}});
    // addSettingChangesHistory(history, "enable_alias_marker", {{"25.8.16.20001.altinityantalya", true, true, "New setting."}});
    addSettingChangesHistory(history, "export_merge_tree_part_max_bytes_per_file", {{"25.8.16.20001.altinityantalya", 0, 0, "New setting."}});
    addSettingChangesHistory(history, "export_merge_tree_part_max_rows_per_file", {{"25.8.16.20001.altinityantalya", 0, 0, "New setting."}});
    addSettingChangesHistory(history, "export_merge_tree_part_throw_on_pending_mutations", {{"25.8.16.20001.altinityantalya", true, true, "New setting."}});
    addSettingChangesHistory(history, "export_merge_tree_part_throw_on_pending_patch_parts", {{"25.8.16.20001.altinityantalya", true, true, "New setting."}});
    addSettingChangesHistory(history, "export_merge_tree_partition_all_on_error", {{"25.8.16.20001.altinityantalya", "throw_first", "throw_first", "New setting."}});
    addSettingChangesHistory(history, "object_storage_cluster", {{"25.8.16.20001.altinityantalya", "", "", "Antalya: New setting"}});
    addSettingChangesHistory(history, "object_storage_max_nodes", {{"25.8.16.20001.altinityantalya", 0, 0, "Antalya: New setting"}});
    addSettingChangesHistory(history, "use_object_storage_list_objects_cache", {{"25.8.16.20001.altinityantalya", false, false, "New setting."}});
    // clang-format on
}

}
