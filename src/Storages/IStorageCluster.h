#pragma once

#include <Storages/IStorage.h>
#include <Interpreters/ActionsDAG.h>
#include <QueryPipeline/RemoteQueryExecutor.h>
#include <Processors/QueryPlan/SourceStepWithFilter.h>

namespace DB
{

class Cluster;
using ClusterPtr = std::shared_ptr<Cluster>;


/**
 *  Base cluster for Storages used in table functions like s3Cluster and hdfsCluster.
 *  Necessary for code simplification around parallel_distributed_insert_select.
 */
class IStorageCluster : public IStorage
{
public:
    IStorageCluster(
        const String & cluster_name_,
        const StorageID & table_id_,
        LoggerPtr log_);

    void read(
        QueryPlan & query_plan,
        const Names & column_names,
        const StorageSnapshotPtr & storage_snapshot,
        SelectQueryInfo & query_info,
        ContextPtr context,
        QueryProcessingStage::Enum processed_stage,
        size_t max_block_size,
        size_t num_streams) override;

    SinkToStoragePtr write(
        const ASTPtr & query,
        const StorageMetadataPtr & metadata_snapshot,
        ContextPtr context,
        bool async_insert) override;

    ClusterPtr getCluster(ContextPtr context) const { return getClusterImpl(context, cluster_name); }

    /// Query is needed for pruning by virtual columns (_file, _path)
    virtual RemoteQueryExecutor::Extension getTaskIteratorExtension(
        const ActionsDAG::Node * predicate,
        const ActionsDAG * filter_actions_dag,
        const ContextPtr & context,
        ClusterPtr cluster,
        StorageMetadataPtr storage_metadata_snapshot) const
        = 0;

    QueryProcessingStage::Enum getQueryProcessingStage(ContextPtr, QueryProcessingStage::Enum, const StorageSnapshotPtr &, SelectQueryInfo &) const override;

    bool isRemote() const final { return true; }
    bool supportsSubcolumns() const override  { return true; }
    bool supportsOptimizationToSubcolumns() const override { return false; }
    bool supportsTrivialCountOptimization(const StorageSnapshotPtr &, ContextPtr) const override { return true; }

    const String & getClusterName() const { return cluster_name; }

<<<<<<< HEAD
    /// The existing table that the replicas read by its name, if this storage reads such a table.
    virtual std::optional<QualifiedTableName> getTableReadOnReplicas() const { return {}; }

    /// Prepare the `SELECT ... FROM f(...)` query (`f` is a table function) for the other nodes of the cluster: add the
    /// structure and format arguments so that the nodes do not infer the schema again, and turn a plain table
    /// function (`url`, `s3`, ...) that `parallel_replicas_for_cluster_engines` converted into this cluster
    /// storage into its `*Cluster` variant with the cluster name argument, so that the nodes take their read
    /// tasks from the initiator instead of reading every file on their own. Called by `read` and by the
    /// distributed `INSERT ... SELECT` in `InterpreterInsertQuery` and `StorageDistributed`, which forward
    /// the query the same way.
    ///
    /// `target_cluster_name` is the cluster whose nodes will run the query, and it becomes the first argument of
    /// the `*Cluster` variant, so it has to be resolvable there. It is this storage's own cluster when the source
    /// drives the fan-out (`read`, and `INSERT INTO <replicated table> SELECT`), and the destination's cluster when
    /// the destination drives it (`INSERT INTO <Distributed table> SELECT` forwards to the shards of the
    /// `Distributed` table's cluster, which have nothing to do with `cluster_for_parallel_replicas`).
    ///
    /// An empty `target_cluster_name` means the caller has no name to give, which is what a destination
    /// written as a table function gives: `INSERT INTO FUNCTION remote('127.0.0.{1,2}', db, tbl) SELECT ...`
    /// instead of `INSERT INTO <Distributed table> SELECT ...`. `TableFunctionRemote` hands the storage a
    /// ready-made cluster and no name, and `remote` builds its cluster from the address expression, so that
    /// cluster has no name anywhere to begin with. A function the user already wrote as `*Cluster` then
    /// keeps the name it carries, which is what it did before the destination's cluster started being
    /// named here.
    ///
    /// `add_structure_and_format` tells whether to add the structure and format arguments. A `SELECT` needs them:
    /// the initiator merges the streams of the nodes, so they must all produce its header. A forwarded
    /// `INSERT ... SELECT` keeps the arguments as written: every node inserts on its own, and with an omitted or
    /// `'auto'` structure it takes the structure from the insertion table
    /// (`use_structure_from_insertion_table_in_table_functions`), which carries the `DEFAULT` expressions for the
    /// fields missing in the files. The structure added for a `SELECT` carries only the `DEFAULT`s a node can evaluate
    /// from it, so adding it would make the nodes fill the other fields with the default values of their types.
    virtual void updateQueryToSendIfNeeded(
        ASTPtr & /*query*/,
        const StorageSnapshotPtr & /*storage_snapshot*/,
        const ContextPtr & /*context*/,
        const String & /*target_cluster_name*/,
        bool /*add_structure_and_format*/) {}
=======
    const String & getOriginalClusterName() const { return cluster_name; }
    virtual String getClusterName(ContextPtr /* context */) const { return getOriginalClusterName(); }
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)

protected:
    /// Without a cluster secret the workers record the rows their input formats skip (`input_format_record_errors_file_path`)
    /// as the cluster's configured user, so the user who asks for it must be allowed to write on this node.
    static void checkWriteAccessIfErrorsAreRecorded(const ContextPtr & context);

    virtual void updateBeforeRead(const ContextPtr &) {}
<<<<<<< HEAD
=======
    virtual void updateQueryToSendIfNeeded(
        ASTPtr & /*query*/,
        const StorageSnapshotPtr & /*storage_snapshot*/,
        const ContextPtr & /*context*/,
        bool /*make_cluster_function*/) {}
    void updateQueryWithJoinToSendIfNeeded(ASTPtr & query_to_send, SelectQueryInfo query_info, const ContextPtr & context);
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)

    virtual void updateConfigurationIfNeeded(ContextPtr /* context */) {}

    struct RemoteCallVariables
    {
        StoragePtr storage;
        ContextPtr context;
    };

    RemoteCallVariables convertToRemote(
        ClusterPtr cluster,
        ContextPtr context,
        const std::string & cluster_name_from_settings,
        ASTPtr query_to_send);

    virtual void readFallBackToPure(
        QueryPlan & /* query_plan */,
        const Names & /* column_names */,
        const StorageSnapshotPtr & /* storage_snapshot */,
        SelectQueryInfo & /* query_info */,
        ContextPtr /* context */,
        QueryProcessingStage::Enum /* processed_stage */,
        size_t /* max_block_size */,
        size_t /* num_streams */)
    {
        throw Exception(ErrorCodes::NOT_IMPLEMENTED, "Method readFallBackToPure is not supported by storage {}", getName());
    }
    
    virtual SinkToStoragePtr writeFallBackToPure(
        const ASTPtr & /*query*/,
        const StorageMetadataPtr & /*metadata_snapshot*/,
        ContextPtr /*context*/,
        bool /*async_insert*/)
    {
        throw Exception(ErrorCodes::NOT_IMPLEMENTED, "Method writeFallBackToPure is not supported by storage {}", getName());
    }

    NamesAndTypesList getHivePartitionColumnsWithoutVirtuals(const StorageMetadataPtr & metadata_snapshot) const;

    NamesAndTypesList hive_partition_columns_to_read_from_file_path;

private:
    static ClusterPtr getClusterImpl(ContextPtr context, const String & cluster_name_, size_t max_hosts = 0);

    virtual bool isClusterSupported() const { return true; }

    LoggerPtr log;
    String cluster_name;

    struct QueryTreeInfo
    {
        bool has_join = false;
        bool has_cross_join = false;
        bool has_local_columns_in_where = false;
    };

    static QueryTreeInfo getQueryTreeInfo(QueryTreeNodePtr query_tree, ContextPtr context);
};


class ReadFromCluster : public SourceStepWithFilter
{
public:
    [[nodiscard]] std::string getName() const override { return "ReadFromCluster"; }
    void initializePipeline(QueryPipelineBuilder & pipeline, const BuildQueryPipelineSettings &) override;
    void applyFilters(ActionDAGNodes added_filter_nodes) override;
    void describeActions(FormatSettings & format_settings) const override;

    ReadFromCluster(
        const Names & column_names_,
        const SelectQueryInfo & query_info_,
        const StorageSnapshotPtr & storage_snapshot_,
        const ContextPtr & context_,
        SharedHeader sample_block,
        std::shared_ptr<IStorageCluster> storage_,
        ASTPtr query_to_send_,
        QueryProcessingStage::Enum processed_stage_,
        ClusterPtr cluster_,
        LoggerPtr log_,
        std::optional<Tables> external_tables_)
        : SourceStepWithFilter(
            std::move(sample_block),
            column_names_,
            query_info_,
            storage_snapshot_,
            context_)
        , storage(std::move(storage_))
        , query_to_send(std::move(query_to_send_))
        , processed_stage(processed_stage_)
        , cluster(std::move(cluster_))
        , log(log_)
        , external_tables(external_tables_)
    {
    }

private:
    std::shared_ptr<IStorageCluster> storage;
    ASTPtr query_to_send;
    String pushed_down_filter;
    QueryProcessingStage::Enum processed_stage;
    ClusterPtr cluster;
    LoggerPtr log;

    std::optional<RemoteQueryExecutor::Extension> extension;
    std::shared_ptr<const ActionsDAG> listing_filter_dag;
    std::optional<Tables> external_tables;

    void createExtension();
    ContextPtr updateSettings(const Settings & settings);
};

}
