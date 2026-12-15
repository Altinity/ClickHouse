#pragma once
#include <Storages/IStorageCluster.h>
#include <Storages/ObjectStorage/StorageObjectStorage.h>
#include <Storages/ObjectStorage/StorageObjectStorageSource.h>
#include <Interpreters/Context_fwd.h>

namespace DB
{

class StorageObjectStorageCluster : public IStorageCluster
{
public:
    StorageObjectStorageCluster(
        const String & cluster_name_,
        StorageObjectStorageConfigurationPtr configuration_,
        ObjectStoragePtr object_storage_,
        const StorageID & table_id_,
        const ColumnsDescription & columns_in_table_or_function_definition,
        const ConstraintsDescription & constraints_,
        const ASTPtr & partition_by,
        const ASTPtr & order_by,
        ContextPtr context_,
        const String & comment_,
        std::optional<FormatSettings> format_settings_,
        LoadingStrictnessLevel mode_,
        std::shared_ptr<DataLake::ICatalog> catalog,
        bool if_not_exists,
        bool is_datalake_query,
        bool is_table_function_ = false,
        bool lazy_init = false);

    std::string getName() const override;

    bool supportsImport(ContextPtr context) const override;

    ImportResult import(
        const std::string & file_name,
        Block & block_with_partition_values,
        const std::function<void(const std::string &)> & new_file_path_callback,
        MergeTreePartExportFileAlreadyExistsPolicy file_already_exists_policy,
        std::size_t max_bytes_per_file,
        std::size_t max_rows_per_file,
        const std::optional<std::string> & iceberg_metadata_json_string,
        const std::optional<FormatSettings> & format_settings_,
        ContextPtr context) override;

    ExportPartitionCommitInfo commitExportPartitionTransaction(
        const String & transaction_id,
        const String & partition_id,
        const Strings & exported_paths,
        const IcebergCommitExportPartitionArguments & iceberg_commit_export_partition_arguments,
        ContextPtr local_context) override;

    StorageMetadataHandle getExportDestinationMetadata(
        const std::optional<std::string> & iceberg_metadata_json,
        ContextPtr context) const override;

    void checkExportDestinationUnchanged(
        const std::optional<std::string> & iceberg_metadata_json,
        ContextPtr context) const override;

    void checkTableCanBeDropped(ContextPtr query_context) const override { configuration->checkCanBeDropped(query_context); }
    void prepareForDrop(ContextPtr query_context) override;

    RemoteQueryExecutor::Extension getTaskIteratorExtension(
        const ActionsDAG::Node * predicate,
        const ActionsDAG * filter,
        const ContextPtr & context,
        ClusterPtr cluster,
        StorageMetadataPtr storage_metadata_snapshot,
        ObjectIterator probed_iterator = {}) const override;

    String getPathSample(ContextPtr context);

    std::optional<UInt64> totalRows(ContextPtr query_context) const override;
    std::optional<UInt64> totalRowsInSnapshot(const StorageSnapshotPtr & storage_snapshot, ContextPtr query_context) const override;
    std::optional<UInt64> totalBytes(ContextPtr query_context) const override;

    void setClusterNameFromFunctionArgument(bool cluster_name_from_function_argument_)
    {
        cluster_name_from_function_argument = cluster_name_from_function_argument_;
    }

    String getClusterName(ContextPtr context) const override;

    QueryProcessingStage::Enum getQueryProcessingStage(ContextPtr, QueryProcessingStage::Enum, const StorageSnapshotPtr &, SelectQueryInfo &) const override;

    /// Direct inserts (e.g. `INSERT ... VALUES`) are written from the initiator even when a cluster is set;
    /// only `INSERT ... SELECT` is distributed, see `distributedWrite`.
    SinkToStoragePtr write(
        const ASTPtr & query,
        const StorageMetadataPtr & metadata_snapshot,
        ContextPtr context,
        bool async_insert) override;

    std::optional<QueryPipeline> distributedWrite(
        const ASTInsertQuery & query,
        ContextPtr context) override;

    void drop() override;

    void dropInnerTableIfAny(bool sync, ContextPtr context) override;

    void truncate(
        const ASTPtr & query,
        const StorageMetadataPtr & metadata_snapshot,
        ContextPtr local_context,
        TableExclusiveLockHolder &) override;

    void checkTableCanBeRenamed(const StorageID & new_name) const override;

    void rename(const String & new_path_to_table_data, const StorageID & new_table_id) override;

    void renameInMemory(const StorageID & new_table_id) override;

    void alter(const AlterCommands & params, ContextPtr context, AlterLockHolder & alter_lock_holder) override;

    void addInferredEngineArgsToCreateQuery(ASTs & args, const ContextPtr & context) const override;

    std::shared_ptr<IDataLakeMetadata> getExternalMetadata(ContextPtr query_context);

    std::shared_ptr<DataLake::ICatalog> getCatalog() const { return pure_storage ? pure_storage->getCatalog() : nullptr; }

    StorageMetadataHandle getInMemoryMetadataPtr(ContextPtr context, bool bypass_metadata_cache) const override;

    void checkAlterIsPossible(const AlterCommands & commands, ContextPtr context) const override;

    void checkMutationIsPossible(const MutationCommands & commands, const Settings & settings) const override;

    Pipe alterPartition(
        const StorageMetadataPtr & metadata_snapshot,
        const PartitionCommands & commands,
        ContextPtr context) override;

    void checkAlterPartitionIsPossible(
        const PartitionCommands & commands,
        const StorageMetadataPtr & metadata_snapshot,
        const Settings & settings,
        ContextPtr context) const override;

    bool optimize(
        const ASTPtr & query,
        const StorageMetadataPtr & metadata_snapshot,
        const ASTPtr & partition,
        bool final,
        bool deduplicate,
        const Names & deduplicate_by_columns,
        bool cleanup,
        ContextPtr context) override;

    QueryPipeline updateLightweight(const MutationCommands & commands, ContextPtr context) override;

    void mutate(const MutationCommands & commands, ContextPtr context) override;

    Pipe executeCommand(const String & command_name, const ASTPtr & args, ContextPtr context) override;

    CancellationCode killMutation(const String & mutation_id) override;

    void waitForMutation(const String & mutation_id, bool wait_for_another_mutation) override;

    void setMutationCSN(const String & mutation_id, UInt64 csn) override;

    CancellationCode killPartMoveToShard(const UUID & task_uuid) override;

    void startup() override;

    void shutdown(bool is_drop = false) override;

    void flushAndPrepareForShutdown() override;

    ActionLock getActionLock(StorageActionBlockType action_type) override;

    void onActionLockRemove(StorageActionBlockType action_type) override;

    void updateExternalDynamicMetadataIfExists(ContextPtr query_context) override;

    bool supportsDelete() const override;

    bool supportsParallelInsert() const override;

    bool prefersLargeBlocks() const override;

    bool supportsPartitionBy() const override;

    bool supportsSubcolumns() const override;

    bool supportsColumnsWithDynamicStructure() const override;

    bool supportsTrivialCountOptimization(const StorageSnapshotPtr &, ContextPtr) const override;

    /// Things required for PREWHERE.
    bool supportsPrewhere() const override;
    bool canMoveConditionsToPrewhere() const override;
    std::optional<NameSet> supportedPrewhereColumns() const override;
    ColumnSizeByName getColumnSizes() const override;

    bool appliesRowLevelFilterInRead(ContextPtr context) const override;

    bool parallelizeOutputAfterReading(ContextPtr context) const override;

    bool isObjectStorage() const override { return true; }

    bool isDataLake() const override { return configuration->isDataLakeConfiguration(); }

    bool isIcebergStorage() const { return configuration->isIcebergConfiguration(); }

    /// Only Iceberg can name a snapshot in its table function, through `iceberg_metadata_file_path`, which a catalog
    /// table gets from the catalog's metadata location.
    bool isSnapshotPinnedByTableFunction(const ASTPtr & table_function) const override;

private:
    void updateQueryToSendIfNeeded(
        ASTPtr & query,
        const StorageSnapshotPtr & storage_snapshot,
        const ContextPtr & context,
        bool make_cluster_function,
        bool add_structure_and_format) override;

    bool isClusterSupported() const override;

    /// Whether this query is served by `pure_storage` instead of being distributed over a cluster.
    bool readsFromPureStorage(ContextPtr context) const;
    /// Only `DataLakeCatalog` tables may reuse the resolved query tree for the header. Re-analyzing their
    /// AST resolves the table through the REST catalog again. Other cluster reads keep re-analyzing the AST,
    /// so their headers do not change.
    bool canReuseResolvedQueryTreeForHeader() const override { return is_datalake_catalog_table; }

    void readFallBackToPure(
        QueryPlan & query_plan,
        const Names & column_names,
        const StorageSnapshotPtr & storage_snapshot,
        SelectQueryInfo & query_info,
        ContextPtr context,
        QueryProcessingStage::Enum processed_stage,
        size_t max_block_size,
        size_t num_streams) override;

    SinkToStoragePtr writeFallBackToPure(
        const ASTPtr & query,
        const StorageMetadataPtr & metadata_snapshot,
        ContextPtr context,
        bool async_insert) override;

    bool usesObjectStorageClusterSettingSyntax() const override { return !cluster_name_from_function_argument; }

    /// Same task iterator the cluster task distributor uses, without opening cluster connections.
    /// With `cluster_table_function_split_granularity` = `bucket`, each step is one bucket.
    ObjectIterator createObjectIteratorForRead(
        const ActionsDAG::Node * predicate,
        const ActionsDAG * filter,
        const ContextPtr & local_context,
        StorageMetadataPtr storage_metadata_snapshot) const;

    /// Split each file into row-group tasks when `cluster_table_function_split_granularity` is `bucket`.
    ObjectIterator wrapIteratorForClusterTasks(ObjectIterator iterator, const ContextPtr & local_context) const;

    /// True when the pruned task list ends with at most `object_storage_cluster_local_read_max_tasks` tasks
    /// inside `object_storage_cluster_local_read_probe_ms`. A task is a file, or a bucket when split granularity is `bucket`.
    /// Anything unfinished stays on the cluster.
    /// The iterator and the objects it already returned are stored on `query_info` under this storage's key.
    bool isSmallEnoughForLocalRead(
        const ContextPtr & context,
        const StorageSnapshotPtr & storage_snapshot,
        SelectQueryInfo & query_info) const;

    /*
    In case the table was created with `object_storage_cluster` setting,
    modify the AST query object so that it uses the table function implementation
    by mapping the engine name to table function name and setting `object_storage_cluster`
    as a query SETTINGS value (not a table-function argument).
    For table like
    CREATE TABLE table ENGINE=S3(...) SETTINGS object_storage_cluster='cluster'
    converts request
    SELECT * FROM table
    to
    SELECT * FROM s3(...) SETTINGS object_storage_cluster='cluster'
    (and optionally to s3Cluster when make_cluster_function is true on the non-deferred path).
    Returns true if a named engine table was converted to a table function, even if no cluster setting was added.
    */
    bool updateQueryForDistributedEngineIfNeeded(ASTPtr & query, ContextPtr context, bool make_cluster_function);

    const String engine_name;
    StorageObjectStorageConfigurationPtr configuration;
    const ObjectStoragePtr object_storage;
    /// True for explicit *Cluster(...); false for SETTINGS / ENGINE / DataLake paths.
    bool cluster_name_from_function_argument = false;
    /// True only for tables resolved through a `DataLakeCatalog` database.
    bool is_datalake_catalog_table = false;

    /// non-clustered storage to fall back on pure realisation if needed
    std::shared_ptr<StorageObjectStorage> pure_storage;

    /// Set only in the constructor when hive partitioning detection is deferred to the first use.
    bool hive_partitioning_sample_path_deferred = false;
};

}
