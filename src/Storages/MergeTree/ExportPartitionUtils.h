#pragma once

#include <ctime>
#include <filesystem>
#include <optional>
#include <vector>
#include <string>
#include <Core/Field.h>
#include <Core/ColumnsWithTypeAndName.h>
#include <Core/SettingsEnums.h>
#include <Common/Logger.h>
#include <Common/ZooKeeper/ZooKeeper.h>
#include "Storages/IStorage.h"
#include <Storages/StorageInMemoryMetadata.h>
#include <Storages/MergeTree/MergeTreeData.h>
#include <config.h>

#if USE_AVRO
#include <Parsers/IAST.h>
#include <Poco/JSON/Object.h>
#endif

namespace DB
{

class MergeTreeData;
struct ExportReplicatedMergeTreePartitionManifest;

namespace ExportPartitionUtils
{
    bool isNonRetryableExportError(int code);

    bool isNonRetryablePlainExportError(int code);

    size_t computeRetryBackoffSeconds(size_t retry_count, size_t initial_backoff_seconds, size_t max_backoff_seconds);

    bool isExportTaskTimedOut(time_t create_time, size_t timeout_seconds, time_t now);

    struct ExportedPaths
    {
        /// Number of `<export_path>/processed` leaves, that is, parts this export has finished.
        size_t processed_parts_count = 0;

        /// Destination paths recorded by those leaves, flattened. A leaf may carry none, so this
        /// can legitimately be shorter than `processed_parts_count`.
        std::vector<std::string> paths;
    };

    /// Reads the destination paths recorded under `<export_path>/processed`.
    ExportedPaths getExportedPaths(const LoggerPtr & log, const zkutil::ZooKeeperPtr & zk, const std::string & export_path);

    /// Build a query context carrying the export task's persisted settings. Templated on the
    /// descriptor type so it serves both the replicated manifest (backed by ZooKeeper) and the
    /// plain `MergeTreePartitionExportTask` (backed by disk); both expose the same setting fields.
    template <typename ManifestT>
    ContextPtr getContextCopyWithTaskSettings(const ContextPtr & context, const ManifestT & manifest);

    /// The export is executed later by background tasks that have no user session, so they reach the destination
    /// with the service identity of its catalog (see `getContextCopyWithTaskSettings`). Resolve the destination that way
    /// now, while the initiator is waiting, so that a destination the tasks cannot reach is rejected with an explicit
    /// error instead of the export being accepted and then failing in the background.
    void verifyDestinationReachableInBackground(const StorageID & destination_storage_id, const ContextPtr & query_context);

    /// Whether exporting into `dest_storage` makes the background work run under the service identity of its catalog as a
    /// carve-out from the per-user model: the catalog forwards user tokens (so the tasks, which have no user session, cannot
    /// use one) and has a service identity to use instead. For any other destination there is nothing to carve out: a
    /// catalog that does not forward tokens always uses its own credentials for every user, and plain storage has no catalog.
    ///
    /// Do not use it to decide whether to call `verifyDestinationReachableInBackground`: that has to run for every export,
    /// since it is what rejects a catalog that forwards tokens and has no service identity.
    bool usesServiceIdentity(const StoragePtr & dest_storage);

    /// Checks that the user of `query_context` may export into `dest_storage` through the service identity of its catalog,
    /// that is, holds the `USE SERVICE IDENTITY` privilege on it. Does nothing if `usesServiceIdentity` is false. Throws
    /// `ACCESS_DENIED` otherwise. It is only checked when the export is requested: revoking the privilege later does not
    /// stop an export that was already accepted.
    void checkServiceIdentityAccess(const StoragePtr & dest_storage, const ContextPtr & query_context);

    /// A copy of `query_context` whose catalog requests authenticate with the service identity of the catalog, instead of
    /// the token of the user. `initiator` is only used for logging.
    ContextMutablePtr makeServiceIdentityContext(const ContextPtr & query_context, const String & initiator);

#if USE_AVRO
    /// The current metadata of the destination Iceberg table, the one an export is validated against and that the
    /// export manifest stores. Throws unless Iceberg writes are allowed.
    std::string getDestinationIcebergMetadataJson(const StoragePtr & dest_storage, const ContextPtr & context);

    /// Checks the destination Iceberg partition spec in `iceberg_metadata_json` against the source partition key.
    void verifyDestinationIcebergPartitionCompatibility(
        const std::string & iceberg_metadata_json,
        const StorageMetadataPtr & source_metadata,
        const StorageMetadataPtr & destination_metadata,
        const MergeTreeData::DataPartsVector & parts,
        const String & partition_id,
        const ContextPtr & context);

    /// Checks that the default sort order of the destination Iceberg table in `iceberg_metadata_json` is guaranteed by the
    /// source sorting key, so that every exported data file is sorted the way the table declares. An export writes the rows of
    /// a part in the order they are stored, so the destination sort order has to be a prefix of the source sorting key, each
    /// element being the source one or a monotonic function of it in the same direction. A non-strictly monotonic function
    /// (`day(ts)`) can only be the last element. An empty destination sort order is always accepted. Throws BAD_ARGUMENTS
    /// when the sort order cannot be proven, including when it cannot be represented as a ClickHouse key.
    void verifyDestinationIcebergSortOrderCompatibility(
        const std::string & iceberg_metadata_json,
        const StorageMetadataPtr & source_metadata,
        const StorageMetadataPtr & destination_metadata,
        const ContextPtr & context);
#endif

    /// `getDestinationIcebergMetadataJson` for a data lake destination, `std::nullopt` for any other storage.
    std::optional<std::string> getDestinationIcebergMetadataJsonIfDataLake(const StoragePtr & dest_storage, const ContextPtr & context);

    /// Invokes `commitExportPartitionTransaction` on the destination storage. Does not mark the export
    /// task complete; the caller persists the returned commit info.
    IStorage::ExportPartitionCommitInfo commitExportOnDestination(
        const String & transaction_id,
        const String & partition_id,
        const String & iceberg_metadata_json,
        bool write_full_path_in_iceberg_metadata,
        const std::optional<String> & iceberg_partition_timezone,
        const std::vector<std::string> & exported_paths,
        const Block & iceberg_partition_source_block,
        const StoragePtr & destination_storage,
        const ContextPtr & context);

    /// The source partition key column values, one row, from which an Iceberg destination derives the partition tuple of the
    /// committed data files (the first value of the min/max of the columns of the partition key of `parts`). It is computed
    /// when the export is scheduled and stored in the task, so that the commit does not depend on the source parts, which may
    /// have been merged and removed by then (for instance across a restart). Throws if `parts` have no min/max statistics.
    Block getPartitionSourceBlock(MergeTreeData & storage, const MergeTreeData::DataPartsVector & parts, const String & partition_id);

    /// A JSON text of the columns of `block` (a single row) that `deserializePartitionSourceBlock` reads back exactly.
    /// An empty block (source without a partition key) gives an empty array.
    String serializePartitionSourceBlock(const Block & block);
    Block deserializePartitionSourceBlock(const String & serialized);

    /// The partition source block to pass to `commitExportOnDestination` for a task. `serialized_partition_source` is the one
    /// stored in the task, absent for tasks scheduled by a version that did not store it. Only for those it falls back to
    /// `getPartitionSourceBlockForIcebergCommit`. Empty for a non-Iceberg destination or a source without a partition key.
    Block getIcebergPartitionSourceBlockForCommit(
        const std::optional<String> & serialized_partition_source,
        const String & iceberg_metadata_json,
        const String & partition_id,
        const std::vector<String> & exported_part_names,
        MergeTreeData & source_storage,
        const ContextPtr & context);

    /// Reads the partition source block back from the exported parts, which must still be on this replica, as the Active or
    /// Outdated parts of `exported_part_names`. Only for tasks that did not store it, see `getIcebergPartitionSourceBlockForCommit`.
    Block getPartitionSourceBlockForIcebergCommit(
        MergeTreeData & storage, const String & partition_id, const std::vector<String> & exported_part_names);

    void commit(
        const ExportReplicatedMergeTreePartitionManifest & manifest,
        const StoragePtr & destination_storage,
        const zkutil::ZooKeeperPtr & zk,
        const LoggerPtr & log,
        const std::string & entry_path,
        const ContextPtr & context,
        MergeTreeData & source_storage,
        const String & replica_name
    );

    /// Handles a commit-phase failure for a replicated partition export:
    ///  - records the exception via appendExceptionOps in the same multi
    ///    (also used for a destination that could not be resolved, see tryResolveDestinationForExport)
    ///  - if `exception_code` is non-retryable (see isNonRetryableExportError), sets
    ///    <entry_path>/status to FAILED (version-checked against the PENDING read)
    ///  - otherwise leaves the task PENDING so the commit is retried (by the next
    ///    last-part success or deferred-commit recovery) until the absolute task timeout
    ///
    /// There is no per-task commit-attempt budget: retryable commit failures retry until
    /// success or timeout, matching the per-part retry semantics.
    ///
    /// Returns true if this call transitioned the task to FAILED.
    bool handleCommitFailure(
        const zkutil::ZooKeeperPtr & zk,
        const std::string & entry_path,
        int exception_code,
        const std::string & replica_name,
        const std::string & exception_message,
        const LoggerPtr & log);

    /// Resolves the destination table of a replicated export in a background task. Returns `nullptr` if the table does not
    /// exist, or if resolving it failed: resolving a catalog destination can throw (the catalog is unavailable, the service
    /// identity was rejected, ...), and that must only hold back this export, not the other entries of the pass.
    ///
    /// A failure is recorded in `<entry_path>/last_exception` by `handleCommitFailure`, so the export stays PENDING and is
    /// retried (until the task timeout) unless the error code is non-retryable. `MEMORY_LIMIT_EXCEEDED`,
    /// `QUERY_WAS_CANCELLED` and `ABORTED` are not recorded: they are rethrown, to stop the pass.
    StoragePtr tryResolveDestinationForExport(
        const StorageID & destination_storage_id,
        const ContextPtr & context,
        const zkutil::ZooKeeperPtr & zk,
        const std::string & entry_path,
        const std::string & replica_name,
        const LoggerPtr & log);

    /// Appends a single ZK op to `ops` that writes the per-replica leaf
    ///   <entry_path>/last_exception/<escaped replica_name>
    /// with a JSON-encoded LastExceptionEntry containing the message, part,
    /// replica, time, and an incremented count. If the leaf does not yet exist
    /// the op is a Create; otherwise it is a Set with version -1.
    ///
    /// Cross-replica updates do not race: each replica only writes its own
    /// leaf. Within a single replica the count increment is best-effort and
    /// non-atomic (synchronous tryGet + Set with version -1); concurrent
    /// failing writers may under-count by one, which is accepted.
    void appendExceptionOps(
        Coordination::Requests & ops,
        const zkutil::ZooKeeperPtr & zk,
        const std::filesystem::path & entry_path,
        const std::string & replica_name,
        const std::string & part_name,
        const std::string & exception_message,
        const LoggerPtr & log);

    void assertPartitionKeyASTAreEqual(
        const StorageMetadataPtr & source_metadata,
        const StorageMetadataPtr & destination_metadata);

    void checkExportSchemaColumnsCount(
        size_t source_columns_count,
        size_t destination_columns_count,
        bool ignore_extra_source_columns);

    /// Validates that source columns can be exported into the destination with the configured
    /// positional or name-based CAST matching (`export_merge_tree_part_schema_match_mode`) and
    /// unmatched-column policy (`export_merge_tree_part_ignore_extra_source_columns`). Values are cast the way
    /// `INSERT ... SELECT` casts them. Throws BAD_ARGUMENTS on any violation.
    void verifyExportSchemaCastable(
        const StorageMetadataPtr & source_metadata,
        const StorageMetadataPtr & destination_metadata,
        const StorageID & destination_storage_id,
        const ContextPtr & context);

    void verifyPlainPartitionCompatibility(
        const StorageMetadataPtr & source_metadata,
        const StorageMetadataPtr & destination_metadata,
        const MergeTreeData::DataPartsVector & parts,
        const String & partition_id,
        const ContextPtr & context);

#if USE_AVRO
    /// Verifies the source MergeTree partition key is compatible with the destination Iceberg
    /// partition spec: every destination partition field must be single-valued across the exported
    /// source partition (which the commit path requires - it writes one partition tuple per export).
    /// A field is proven either structurally (the source key already applies the matching transform
    /// on that column) or dynamically, by checking the destination transform is constant over the
    /// partition's actual [min, max] folded across `parts`. `bucket` is non-monotonic and can only be
    /// matched structurally. Throws BAD_ARGUMENTS when a field cannot be proven.
    void verifyIcebergPartitionCompatibility(
        const Poco::JSON::Object::Ptr & metadata_object,
        const StorageMetadataPtr & source_metadata,
        const StorageMetadataPtr & destination_metadata,
        const MergeTreeData::DataPartsVector & parts,
        const String & partition_id,
        const ContextPtr & context);
#endif
}

}
