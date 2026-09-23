#include <Storages/IStorageCluster.h>

#include <pcg_random.hpp>
#include <Common/randomSeed.h>

#include <Functions/FunctionsLogical.h>
#include <Functions/IFunctionAdaptors.h>

#include <Common/Exception.h>
#include <Client/ConnectionPoolWithFailover.h>
#include <Core/ProtocolDefines.h>
#include <Core/Settings.h>
#include <Core/QueryProcessingStage.h>
#include <IO/ConnectionTimeouts.h>
#include <IO/Operators.h>
#include <Interpreters/Cluster.h>
#include <Interpreters/ClusterProxy/executeQuery.h>
#include <Interpreters/Context.h>
#include <Interpreters/getHeaderForProcessingStage.h>
#include <Planner/Utils.h>
#include <Interpreters/SelectQueryOptions.h>
#include <Interpreters/AddDefaultDatabaseVisitor.h>
#include <Interpreters/TranslateQualifiedNamesVisitor.h>
#include <Interpreters/InterpreterSelectQueryAnalyzer.h>
#include <Interpreters/formatWithPossiblyHidingSecrets.h>
#include <Planner/Utils.h>
#include <Processors/QueryPlan/QueryPlanFormat.h>
#include <Processors/Sources/RemoteSource.h>
#include <Processors/Executors/PullingPipelineExecutor.h>
#include <QueryPipeline/narrowPipe.h>
#include <QueryPipeline/Pipe.h>
#include <QueryPipeline/RemoteQueryExecutor.h>
#include <QueryPipeline/QueryPipelineBuilder.h>
#include <Storages/IStorage.h>
#include <Storages/removeGroupingFunctionSpecializations.h>
#include <Storages/SelectQueryInfo.h>
<<<<<<< HEAD
#include <Storages/StorageFile.h>
#include <Columns/ColumnConst.h>
#include <Columns/ColumnSet.h>
#include <Interpreters/PreparedSets.h>
#include <Interpreters/Set.h>
#include <Parsers/ASTIdentifier.h>
#include <Parsers/ASTSelectQuery.h>
#include <Processors/QueryPlan/QueryPlan.h>
#include <Interpreters/SetSerialization.h>
#include <IO/WriteBufferFromString.h>
#include <Common/Base64.h>
=======
#include <Storages/VirtualColumnUtils.h>
#include <Storages/buildQueryTreeForShard.h>
#include <Storages/StorageDistributed.h>
#include <TableFunctions/TableFunctionFactory.h>
#include <TableFunctions/TableFunctionRemote.h>
#include <Poco/URI.h>
#include <Storages/extractTableFunctionFromSelectQuery.h>
#include <Planner/Utils.h>
#include <Analyzer/QueryTreeBuilder.h>
#include <Analyzer/QueryNode.h>
#include <Analyzer/ColumnNode.h>
#include <Analyzer/ConstantNode.h>
#include <Analyzer/JoinNode.h>
#include <Analyzer/InDepthQueryTreeVisitor.h>
#include <Analyzer/Utils.h>
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)

#include <Common/ProfileEvents.h>
#include <Common/UnorderedMapWithMemoryTracking.h>

#include <algorithm>
#include <memory>
#include <string>


namespace ProfileEvents
{
    extern const Event Shards;
}

namespace DB
{
namespace Setting
{
    extern const SettingsBool allow_archive_path_syntax;
    extern const SettingsBool async_query_sending_for_remote;
    extern const SettingsBool async_socket_for_remote;
    extern const SettingsBool skip_unavailable_shards;
<<<<<<< HEAD
    extern const SettingsString cluster_table_function_pushed_down_filter;
    extern const SettingsBool parallel_replicas_local_plan;
    extern const SettingsString cluster_for_parallel_replicas;
    extern const SettingsNonZeroUInt64 max_parallel_replicas;
    extern const SettingsString input_format_record_errors_file_path;
=======
    extern const SettingsNonZeroUInt64 max_parallel_replicas;
    extern const SettingsUInt64 object_storage_max_nodes;
    extern const SettingsBool object_storage_remote_initiator;
    extern const SettingsString object_storage_remote_initiator_cluster;
    extern const SettingsObjectStorageClusterJoinMode object_storage_cluster_join_mode;
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
}

namespace ErrorCodes
{
    extern const int LOGICAL_ERROR;
    extern const int NOT_IMPLEMENTED;
    extern const int BAD_ARGUMENTS;
    extern const int ALL_CONNECTION_TRIES_FAILED;
}

IStorageCluster::IStorageCluster(
    const String & cluster_name_,
    const StorageID & table_id_,
    LoggerPtr log_)
    : IStorage(table_id_)
    , log(log_)
    , cluster_name(cluster_name_)
{
}

<<<<<<< HEAD
namespace
{

bool isSerializableFilterNode(const ActionsDAG::Node & node, const UnorderedMapWithMemoryTracking<String, ColumnWithTypeAndName> & replica_columns)
{
    /// A lambda's body is built, and JIT-compiled in place, while the initiator plans the query, so a replica cannot always rebuild it.
    if (WhichDataType(node.result_type).isFunction())
        return false;
    if (!node.isDeterministic() || node.is_runtime_filter_id)
        return false;
    if (node.type == ActionsDAG::ActionType::INPUT)
        return replica_columns.contains(node.result_name);
    if (node.type == ActionsDAG::ActionType::COLUMN)
    {
        const auto * column_set = node.column ? checkAndGetColumn<ColumnSet>(&node.column->getDataColumn()) : nullptr;
        if (!column_set)
            return true;
        const auto & future_set = column_set->getData();
        if (typeid_cast<const FutureSetFromTuple *>(future_set.get()))
            return true;
        if (typeid_cast<const FutureSetFromSubquery *>(future_set.get()))
        {
            auto set = future_set->get();
            return set && set->hasExplicitSetElements() && !set->isTruncated();
        }
        return false;
    }
    for (const auto * child : node.children)
        if (!isSerializableFilterNode(*child, replica_columns))
            return false;
    return node.type == ActionsDAG::ActionType::FUNCTION || node.type == ActionsDAG::ActionType::ALIAS;
}

String serializeFilterForReplicas(const ActionsDAG::Node & predicate, const UnorderedMapWithMemoryTracking<String, ColumnWithTypeAndName> & replica_columns)
{
    ActionsDAG::NodeRawConstPtrs serializable;
    for (const auto * atom : ActionsDAG::extractConjunctionAtoms(&predicate))
        if (isSerializableFilterNode(*atom, replica_columns))
            serializable.push_back(atom);

    auto filter = ActionsDAG::buildFilterActionsDAG(serializable, replica_columns);
    if (!filter)
        return {};

    WriteBufferFromOwnString out;
    SerializedSetsRegistry registry;
    filter->serialize(out, ActionsDAGSerializationVersion(0), registry);
    QueryPlan::serializeReadySets(registry, out);
    return base64Encode(out.str());
=======
void ReadFromCluster::describeActions(FormatSettings & format_settings) const
{
    SourceStepWithFilter::describeActions(format_settings);
    if (query_to_send)
        format_settings.out << format_settings.detail_prefix << "Query: "
                            << format({.ctx = getContext(), .query = *query_to_send}) << '\n';
}

namespace
{

/// Independent filter DAGs (wrap `WHERE`, then a later pushed FilterStep) cannot
/// be `merge`d: that wires the second DAG through the first's boolean output.
/// `mergeNodes` keeps both predicates, then `and` is the listing condition.
ActionsDAG andListingFilterDAGs(ActionsDAG first, ActionsDAG second)
{
    if (first.getOutputs().empty())
        return second;
    if (second.getOutputs().empty())
        return first;

    const auto * first_filter = first.getOutputs().front();
    ActionsDAG::NodeRawConstPtrs second_outputs;
    first.mergeNodes(std::move(second), &second_outputs);
    if (second_outputs.empty())
        return first;

    const auto * second_filter = second_outputs.front();
    if (first_filter == second_filter)
        return first;

    FunctionOverloadResolverPtr func_and
        = std::make_unique<FunctionToOverloadResolverAdaptor>(std::make_shared<FunctionAnd>());
    const auto & and_node = first.addFunction(func_and, {first_filter, second_filter}, {});
    first.getOutputs() = {&and_node};
    first.removeUnusedActions();
    return first;
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
}

}

void ReadFromCluster::applyFilters(ActionDAGNodes added_filter_nodes)
{
    SourceStepWithFilter::applyFilters(std::move(added_filter_nodes));
    /// Empty later `applyFilters` (optimizer walk stops at JOIN) wipes
    /// `filter_actions_dag` and must not drop wrap `WHERE`.
    if (!filter_actions_dag)
        return;

    if (!listing_filter_dag)
    {
        listing_filter_dag = filter_actions_dag;
    }
    else if (listing_filter_dag->getHash() != filter_actions_dag->getHash())
    {
        listing_filter_dag = std::make_shared<const ActionsDAG>(
            andListingFilterDAGs(listing_filter_dag->clone(), filter_actions_dag->clone()));
    }

<<<<<<< HEAD
    pushed_down_filter.clear();
    const auto * select = query_to_send->as<ASTSelectQuery>();
    /// Only then is the header the select list: otherwise it holds the aggregation keys and states,
    /// the arguments of the window functions, or the columns read.
    const bool header_is_select_list = processed_stage == QueryProcessingStage::WithMergeableState
        && !query_info.need_aggregate && !query_info.has_window;
    if (storage->isObjectStorage() && header_is_select_list && filter_actions_dag && !filter_actions_dag->getOutputs().empty()
        && select && select->select())
    {
        const auto & header_columns = getOutputHeader()->getColumnsWithTypeAndName();
        const auto & select_expressions = select->select()->children;
        UnorderedMapWithMemoryTracking<String, ColumnWithTypeAndName> replica_columns;
        for (size_t i = 0; i < select_expressions.size() && select_expressions.size() == header_columns.size(); ++i)
        {
            if (const auto * identifier = select_expressions[i]->as<ASTIdentifier>())
            {
                ColumnWithTypeAndName replica_column(nullptr, header_columns[i].type, identifier->shortName());
                replica_columns.emplace(header_columns[i].name, replica_column);
                replica_columns.emplace(identifier->shortName(), replica_column);
            }
        }

        if (!replica_columns.empty())
            pushed_down_filter = serializeFilterForReplicas(*filter_actions_dag->getOutputs().at(0), replica_columns);
    }

    createExtension(predicate);
=======
    VirtualColumnUtils::buildSetsForDAGExcludingGlobalIn(*listing_filter_dag, getContext());
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
}

void ReadFromCluster::createExtension()
{
    if (extension)
        return;

    const ActionsDAG * filter = listing_filter_dag
        ? listing_filter_dag.get()
        : (filter_actions_dag ? filter_actions_dag.get() : query_info.filter_actions_dag.get());
    const ActionsDAG::Node * predicate = filter ? filter->getOutputs().at(0) : nullptr;
    extension = storage->getTaskIteratorExtension(
        predicate,
        filter,
        context,
        cluster,
        getStorageSnapshot()->metadata);
}

namespace
{

/*
Helping class to find in query tree first node of required type
*/
class SearcherVisitor : public InDepthQueryTreeVisitorWithContext<SearcherVisitor>
{
public:
    using Base = InDepthQueryTreeVisitorWithContext<SearcherVisitor>;
    using Base::Base;

    explicit SearcherVisitor(std::unordered_set<QueryTreeNodeType> types_, size_t entry_, ContextPtr context)
        : Base(context)
        , types(types_)
        , entry(entry_) {}

    bool needChildVisit(QueryTreeNodePtr & /*parent*/, QueryTreeNodePtr & /*child*/)
    {
        return getSubqueryDepth() <= 2 && !passed_node && !current_entry;
    }

    void enterImpl(QueryTreeNodePtr & node)
    {
        if (passed_node)
            return;

        auto node_type = node->getNodeType();

        if (types.contains(node_type))
        {
            ++current_entry;
            if (current_entry == entry)
                passed_node = node;
        }
    }

    QueryTreeNodePtr getNode() const { return passed_node; }

private:
    std::unordered_set<QueryTreeNodeType> types;
    size_t entry;
    size_t current_entry = 0;
    QueryTreeNodePtr passed_node;
};

/*
Helping class to find all used columns with specific source
*/
class CollectUsedColumnsForSourceVisitor : public InDepthQueryTreeVisitorWithContext<CollectUsedColumnsForSourceVisitor>
{
public:
    using Base = InDepthQueryTreeVisitorWithContext<CollectUsedColumnsForSourceVisitor>;
    using Base::Base;

    explicit CollectUsedColumnsForSourceVisitor(
        QueryTreeNodePtr source_,
        ContextPtr context,
        bool collect_columns_from_other_sources_ = false)
        : Base(context)
        , source(source_)
        , collect_columns_from_other_sources(collect_columns_from_other_sources_)
        {}

    void enterImpl(QueryTreeNodePtr & node)
    {
        auto node_type = node->getNodeType();

        if (node_type != QueryTreeNodeType::COLUMN)
            return;

        auto & column_node = node->as<ColumnNode &>();
        auto column_source = column_node.getColumnSourceOrNull();
        if (!column_source)
            return;

        if ((column_source == source) != collect_columns_from_other_sources)
        {
            const auto & name = column_node.getColumnName();
            if (!names.count(name))
            {
                columns.emplace_back(column_node.getColumn());
                names.insert(name);
            }
        }
    }

    const NamesAndTypes & getColumns() const { return columns; }

private:
    std::unordered_set<std::string> names;
    QueryTreeNodePtr source;
    NamesAndTypes columns;
    bool collect_columns_from_other_sources;
};

};

/*
Try to make subquery to send on nodes
Converts

  SELECT s3.c1, s3.c2, t.c3
  FROM
    s3Cluster(...) AS s3
  JOIN
    localtable as t
  ON s3.key == t.key

to (object_storage_cluster_join_mode='local')

  SELECT s3.c1, s3.c2, s3.key
  FROM
    s3Cluster(...) AS s3

or (object_storage_cluster_join_mode='global')

  SELECT s3.c1, s3.c2, t.c3
  FROM
    s3Cluster(...) as s3
  JOIN
    values('key UInt32, data String', (1, 'one'), (2, 'two'), ...) as t
  ON s3.key == t.key
*/
void IStorageCluster::updateQueryWithJoinToSendIfNeeded(
    ASTPtr & query_to_send,
    SelectQueryInfo query_info,
    const ContextPtr & context)
{
    auto object_storage_cluster_join_mode = context->getSettingsRef()[Setting::object_storage_cluster_join_mode];
    switch (object_storage_cluster_join_mode)
    {
    case ObjectStorageClusterJoinMode::LOCAL:
    {
        if (!context->getSettingsRef()[Setting::allow_experimental_analyzer])
            throw Exception(ErrorCodes::NOT_IMPLEMENTED,
                "object_storage_cluster_join_mode!='allow' is not supported without allow_experimental_analyzer=true");

        auto info = getQueryTreeInfo(query_info.query_tree, context);

        if (info.has_join || info.has_cross_join || info.has_local_columns_in_where)
        {
            auto modified_query_tree = query_info.query_tree->clone();

            SearcherVisitor left_table_expression_searcher({QueryTreeNodeType::TABLE, QueryTreeNodeType::TABLE_FUNCTION}, 1, context);
            left_table_expression_searcher.visit(modified_query_tree);
            auto table_function_node = left_table_expression_searcher.getNode();
            if (!table_function_node)
                throw Exception(ErrorCodes::LOGICAL_ERROR, "Can't find left table function node");

            QueryTreeNodePtr query_tree_distributed;

            auto & query_node = modified_query_tree->as<QueryNode &>();

            if (info.has_join)
            {
                const auto & join_node = query_node.getJoinTreeNode();
                query_tree_distributed = join_node->as<JoinNode>()->getLeftTableExpressionNode()->clone();
            }
            else if (info.has_cross_join)
            {
                SearcherVisitor join_searcher({QueryTreeNodeType::CROSS_JOIN}, 1, context);
                join_searcher.visit(modified_query_tree);
                auto cross_join_node = join_searcher.getNode();
                if (!cross_join_node)
                    throw Exception(ErrorCodes::LOGICAL_ERROR, "Can't find CROSS JOIN node");
                // CrossJoinNode contains vector of nodes. 0 is left expression, always exists.
                query_tree_distributed = cross_join_node->as<CrossJoinNode>()->getTableExpressions()[0]->clone();
            }

            // Find add used columns from table function to make proper projection list
            // Need to do before changing WHERE condition
            CollectUsedColumnsForSourceVisitor collector(table_function_node, context);
            collector.visit(modified_query_tree);
            const auto & columns = collector.getColumns();

            if (columns.empty())
            {
                auto column_nodes_to_select = std::make_shared<ListNode>();
                column_nodes_to_select->getNodes().reserve(1);
                column_nodes_to_select->getNodes().emplace_back(std::make_shared<ConstantNode>(1));
                query_node.getProjectionNode() = column_nodes_to_select;
            }
            else
            {
                query_node.resolveProjectionColumns(columns);
                auto column_nodes_to_select = std::make_shared<ListNode>();
                column_nodes_to_select->getNodes().reserve(columns.size());
                for (auto & column : columns)
                    column_nodes_to_select->getNodes().emplace_back(
                        std::make_shared<ColumnNode>(column, std::static_pointer_cast<ITableExpressionNode>(table_function_node)));
                query_node.getProjectionNode() = column_nodes_to_select;
            }

            if (info.has_local_columns_in_where)
            {
                if (query_node.getPrewhere())
                    removeExpressionsThatDoNotDependOnTableIdentifiers(query_node.getPrewhere(), table_function_node, context);
                if (query_node.getWhere())
                    removeExpressionsThatDoNotDependOnTableIdentifiers(query_node.getWhere(), table_function_node, context);
            }

            if (query_node.getPrewhere())
                removeExpressionsThatAreUnsafeToDuplicate(query_node.getPrewhere(), context);
            if (query_node.getWhere())
                removeExpressionsThatAreUnsafeToDuplicate(query_node.getWhere(), context);

            query_node.getOrderByNode() = std::make_shared<ListNode>();
            query_node.getGroupByNode() = std::make_shared<ListNode>();

            if (query_tree_distributed)
            {
                // Left only table function to send on cluster nodes
                modified_query_tree = modified_query_tree->cloneAndReplace(
                    query_node.getJoinTreeNodeTyped(), std::static_pointer_cast<ITableExpressionNode>(query_tree_distributed));
            }

            query_to_send = queryNodeToDistributedSelectQuery(modified_query_tree);
        }

        return;
    }
    case ObjectStorageClusterJoinMode::GLOBAL:
    {
        auto info = getQueryTreeInfo(query_info.query_tree, context);

        if (info.has_join || info.has_cross_join || info.has_local_columns_in_where)
        {
            auto modified_query_tree = query_info.query_tree->clone();

            rewriteJoinToGlobalJoin(modified_query_tree, context, /*force_prefer_global_join*/ true);

            if (info.has_local_columns_in_where)
                rewriteInToGlobalIn(modified_query_tree, context, /*rewrite_for_distributed*/ true);

            modified_query_tree = buildQueryTreeForShard(
                query_info.planner_context,
                modified_query_tree,
                /*allow_global_join_for_right_table*/ false,
                /*find_cross_join*/ true);
            query_to_send = queryNodeToDistributedSelectQuery(modified_query_tree);
        }

        return;
    }
    case ObjectStorageClusterJoinMode::ALLOW: // Do nothing special
        return;
    }
}

/// The code executes on initiator
void IStorageCluster::read(
    QueryPlan & query_plan,
    const Names & column_names,
    const StorageSnapshotPtr & storage_snapshot,
    SelectQueryInfo & query_info,
    ContextPtr context,
    QueryProcessingStage::Enum processed_stage,
    size_t max_block_size,
    size_t num_streams)
{
    updateBeforeRead(context);

    if (!isClusterSupported())
    {
        readFallBackToPure(query_plan, column_names, storage_snapshot, query_info, context, processed_stage, max_block_size, num_streams);
        return;
    }

    auto cluster_name_from_settings = getClusterName(context);
    const auto & settings = context->getSettingsRef();
    ASTPtr query_to_send = query_info.query;

    if (cluster_name_from_settings.empty())
    {
        if (settings[Setting::object_storage_remote_initiator])
        {
            auto remote_initiator_cluster_name = settings[Setting::object_storage_remote_initiator_cluster].value;
            if (remote_initiator_cluster_name.empty())
                throw Exception(ErrorCodes::BAD_ARGUMENTS,
                    "Setting 'object_storage_remote_initiator' can be used only with 'object_storage_remote_initiator_cluster', 'object_storage_cluster', or cluster name in arguments");

            /// rewrite query to execute `remote('remote_host', s3(...))`
            /// remote_host can execute query itself or make on-cluster query depends on own `object_storage_cluster` setting
            updateConfigurationIfNeeded(context);
            updateQueryWithJoinToSendIfNeeded(query_to_send, query_info, context);
            updateQueryToSendIfNeeded(query_to_send, storage_snapshot, context, /*make_cluster_function*/ false);

            auto remote_initiator_cluster = getClusterImpl(context, remote_initiator_cluster_name);
            auto storage_and_context = convertToRemote(remote_initiator_cluster, context, remote_initiator_cluster_name, query_to_send);
            auto src_distributed = std::dynamic_pointer_cast<StorageDistributed>(storage_and_context.storage);
            auto modified_query_info = query_info;
            modified_query_info.cluster = src_distributed->getCluster();
            auto new_storage_snapshot = storage_and_context.storage->getStorageSnapshot(storage_snapshot->metadata, storage_and_context.context);
            storage_and_context.storage->read(query_plan, column_names, new_storage_snapshot, modified_query_info, storage_and_context.context, processed_stage, max_block_size, num_streams);
            return;
        }

        readFallBackToPure(query_plan, column_names, storage_snapshot, query_info, context, processed_stage, max_block_size, num_streams);
        return;
    }

    updateConfigurationIfNeeded(context);

    storage_snapshot->check(column_names);

    /// Calculate the header. This is significant, because some columns could be thrown away in some cases like query with count(*)

    SharedHeader sample_block;
<<<<<<< HEAD
    /// The replicas re-analyze this query, so it must not name CTEs or `grouping` specializations of the initiator's query tree.
    auto query_tree_to_send = query_info.query_tree->clone();
    removeGroupingFunctionSpecializations(query_tree_to_send);
    ASTPtr query_to_send = queryNodeToDistributedSelectQuery(query_tree_to_send);

    /// The query is printed from the resolved query tree: read its table names as written.
    sample_block = InterpreterSelectQueryAnalyzer::getSampleBlock(
        query_to_send,
        context,
        SelectQueryOptions(processed_stage).positionalArgumentsAlreadyResolved().allowCompoundTableIdentifierQualification(false));

    /// The nodes that will run the query are the nodes of this storage's own cluster.
    updateQueryToSendIfNeeded(query_to_send, storage_snapshot, context, getClusterName(), /*add_structure_and_format=*/true);
=======

    updateQueryWithJoinToSendIfNeeded(query_to_send, query_info, context);

    if (settings[Setting::allow_experimental_analyzer])
    {
        sample_block = InterpreterSelectQueryAnalyzer::getSampleBlock(query_to_send, context, SelectQueryOptions(processed_stage));
    }
    else
    {
        auto interpreter = InterpreterSelectQuery(query_to_send, context, SelectQueryOptions(processed_stage).analyze());
        sample_block = interpreter.getSampleBlock();
        query_to_send = interpreter.getQueryInfo().query->clone();
    }

    updateQueryToSendIfNeeded(query_to_send, storage_snapshot, context, /*make_cluster_function*/ true);

    /// In case the current node is not supposed to initiate the clustered query
    /// Sends this query to a remote initiator using the `remote` table function
    if (settings[Setting::object_storage_remote_initiator])
    {
        /// Re-writes queries in the form of:
        /// Input: SELECT * FROM iceberg(...) SETTINGS object_storage_cluster='swarm', object_storage_remote_initiator=1
        /// Output: SELECT * FROM remote('remote_host', icebergCluster('swarm', ...)
        /// Where `remote_host` is a random host from the cluster which will execute the query
        /// This means the initiator node belongs to the same cluster that will execute the query
        /// In case remote_initiator_cluster_name is set, the initiator might be set to a different cluster
        auto remote_initiator_cluster_name = settings[Setting::object_storage_remote_initiator_cluster].value;
        if (remote_initiator_cluster_name.empty())
            remote_initiator_cluster_name = cluster_name_from_settings;
        auto remote_initiator_cluster = getClusterImpl(context, remote_initiator_cluster_name);
        auto storage_and_context = convertToRemote(remote_initiator_cluster, context, remote_initiator_cluster_name, query_to_send);
        auto src_distributed = std::dynamic_pointer_cast<StorageDistributed>(storage_and_context.storage);
        auto modified_query_info = query_info;
        modified_query_info.cluster = src_distributed->getCluster();
        auto new_storage_snapshot = storage_and_context.storage->getStorageSnapshot(storage_snapshot->metadata, storage_and_context.context);
        storage_and_context.storage->read(query_plan, column_names, new_storage_snapshot, modified_query_info, storage_and_context.context, processed_stage, max_block_size, num_streams);
        return;
    }

    auto cluster = getClusterImpl(context, cluster_name_from_settings, isObjectStorage() ? settings[Setting::object_storage_max_nodes] : 0);
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)

    RestoreQualifiedNamesVisitor::Data data;
    data.distributed_table = DatabaseAndTableWithAlias(*getTableExpression(query_to_send->as<ASTSelectQuery &>(), 0));
    data.remote_table.database = context->getCurrentDatabase();
    data.remote_table.table = getName();
    RestoreQualifiedNamesVisitor(data).visit(query_to_send);
    AddDefaultDatabaseVisitor visitor(context, context->getCurrentDatabase(),
                                      /* only_replace_current_database_function_= */false,
                                      /* only_replace_in_join_= */true);
    visitor.visit(query_to_send);

    /// Strip initiator-only settings from the forwarded query text as well: the inter-server settings
    /// packet is stripped in `ReadFromCluster::updateSettings`, but `query_to_send` is also serialized via
    /// `formatWithSecretsOneLine()` with its `SETTINGS` clause intact, which would otherwise leak those
    /// names to shards (and trip `UNKNOWN_SETTING` on an older shard in a rolling upgrade).
    ClusterProxy::stripInitiatorOnlySettingsFromQuery(query_to_send);

    auto this_ptr = std::static_pointer_cast<IStorageCluster>(shared_from_this());

    std::optional<Tables> external_tables = std::nullopt;
    if (query_info.planner_context && query_info.planner_context->getMutableQueryContext())
        external_tables = query_info.planner_context->getMutableQueryContext()->getExternalTables();

    auto reading = std::make_unique<ReadFromCluster>(
        column_names,
        query_info,
        storage_snapshot,
        context,
        sample_block,
        std::move(this_ptr),
        std::move(query_to_send),
        processed_stage,
        cluster,
        log,
        external_tables);

    query_plan.addStep(std::move(reading));
}

IStorageCluster::RemoteCallVariables IStorageCluster::convertToRemote(
    ClusterPtr cluster,
    ContextPtr context,
    const std::string & cluster_name_from_settings,
    ASTPtr query_to_send)
{
    /// TODO: Allow to use secret for remote queries
    if (!cluster->getSecret().empty())
        throw Exception(ErrorCodes::NOT_IMPLEMENTED, "Can't convert query to remote when cluster uses secret");

    auto host_addresses = cluster->getShardsAddresses();
    if (host_addresses.empty())
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Empty cluster {}", cluster_name_from_settings);

    pcg64 rng(randomSeed());
    size_t shard_num = rng() % host_addresses.size();
    auto shard_addresses = host_addresses[shard_num];
    /// After getClusterImpl each shard must have exactly 1 replica
    if (shard_addresses.size() != 1)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Size of shard {} in cluster {} is not equal 1", shard_num, cluster_name_from_settings);
    std::string host_name;
    Poco::URI::decode(shard_addresses[0].toString(), host_name);

    LOG_INFO(log, "Choose remote initiator '{}'", host_name);

    bool secure = shard_addresses[0].secure == Protocol::Secure::Enable;
    std::string remote_function_name = secure ? "remoteSecure" : "remote";

    /// Clean object_storage_remote_initiator setting to avoid infinite remote call
    auto new_context = Context::createCopy(context);
    std::vector<std::string> settings_to_remove = {"object_storage_remote_initiator", "object_storage_remote_initiator_cluster"};
    new_context->resetSettingsToDefaultValue(settings_to_remove);

    auto * select_query = query_to_send->as<ASTSelectQuery>();
    if (!select_query)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Expected SELECT query");

    auto query_settings = select_query->settings();
    if (query_settings)
    {
        auto & settings_ast = query_settings->as<ASTSetQuery &>();
        bool settings_changed = false;
        for (const auto & setting_to_remove : settings_to_remove)
            settings_changed |= settings_ast.changes.removeSetting(setting_to_remove);
        if (settings_changed && settings_ast.changes.empty())
            select_query->setExpression(ASTSelectQuery::Expression::SETTINGS, {});
    }

    ASTTableExpression * table_expression = extractTableExpressionASTPtrFromSelectQuery(query_to_send);
    if (!table_expression)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Can't find table expression");
    if (!table_expression->table_function)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Can't find table function in table expression");

    boost::intrusive_ptr<ASTFunction> remote_query;

    if (shard_addresses[0].user_specified)
    { // with user/password for clsuter access remote query is executed from this user, add it in query parameters
        remote_query = makeASTFunction(remote_function_name,
            make_intrusive<ASTLiteral>(host_name),
            table_expression->table_function,
            make_intrusive<ASTLiteral>(shard_addresses[0].user),
            make_intrusive<ASTLiteral>(shard_addresses[0].password));
    }
    else
    { // without specified user/password remote query is executed from default user
        remote_query = makeASTFunction(remote_function_name, make_intrusive<ASTLiteral>(host_name), table_expression->table_function);
    }

    table_expression->table_function = remote_query;

    auto remote_function = TableFunctionFactory::instance().get(remote_query, new_context);

    std::shared_ptr<TableFunctionRemote> remote_table_function = std::dynamic_pointer_cast<TableFunctionRemote>(remote_function);
    if (remote_table_function)
    {
        auto metadata_snapshot = getInMemoryMetadataPtr(context, false);
        remote_table_function->setActualTableStructure(metadata_snapshot->columns);
    }

    auto storage = remote_function->execute(query_to_send, new_context, remote_function_name);

    return RemoteCallVariables{storage, new_context};
}

SinkToStoragePtr IStorageCluster::write(
    const ASTPtr & query,
    const StorageMetadataPtr & metadata_snapshot,
    ContextPtr context,
    bool async_insert)
{
    auto cluster_name_from_settings = getClusterName(context);

    if (cluster_name_from_settings.empty())
        return writeFallBackToPure(query, metadata_snapshot, context, async_insert);

    throw Exception(ErrorCodes::NOT_IMPLEMENTED, "Method write is not supported by storage {}", getName());
}

void ReadFromCluster::initializePipeline(QueryPipelineBuilder & pipeline, const BuildQueryPipelineSettings &)
{
    const Scalars & scalars = context->hasQueryContext() ? context->getQueryContext()->getScalars() : Scalars{};
    const bool add_agg_info = processed_stage == QueryProcessingStage::WithMergeableState;

    Pipes pipes;
    auto new_context = updateSettings(context->getSettingsRef());
    const auto & current_settings = new_context->getSettingsRef();
    auto timeouts = ConnectionTimeouts::getTCPTimeoutsWithFailover(current_settings);

    size_t replica_index = 0;
    auto max_replicas_to_use = static_cast<UInt64>(cluster->getShardsInfo().size());
    if (current_settings[Setting::max_parallel_replicas] > 1)
        max_replicas_to_use = std::min(max_replicas_to_use, current_settings[Setting::max_parallel_replicas].value);

    createExtension();

    ProfileEvents::increment(ProfileEvents::Shards, max_replicas_to_use);

    const auto table_read_on_replicas = storage->getTableReadOnReplicas();

    for (const auto & shard_info : cluster->getShardsInfo())
    {
        if (pipes.size() >= max_replicas_to_use)
            break;

        /// We're taking all replicas as shards,
        /// so each shard will have only one address to connect to.
        IConnectionPool::Entry connection;
        if (table_read_on_replicas)
        {
            /// A replica without the table is not used, and neither is an older one, which would read all of its files.
            auto try_results = shard_info.pool->getManyChecked(
                timeouts,
                current_settings,
                PoolMode::GET_ONE,
                *table_read_on_replicas,
                /*async_callback=*/ {},
                /*skip_unavailable_endpoints=*/ true);

            if (try_results.empty()
                || try_results.front().entry->getWorkerClusterFunctionProtocolVersion() < DBMS_CLUSTER_PROCESSING_PROTOCOL_VERSION_WITH_TABLE_READS)
                continue;

            connection = std::move(try_results.front().entry);
        }
        else
        {
            auto try_results = shard_info.pool->getMany(
                timeouts,
                current_settings,
                PoolMode::GET_ONE,
                {},
                /*skip_unavailable_endpoints=*/true);

            if (try_results.empty())
                continue;

            connection = std::move(try_results.front());
        }

        IConnections::ReplicaInfo replica_info{.number_of_current_replica = replica_index++};

        auto remote_query_executor = std::make_shared<RemoteQueryExecutor>(
            std::vector<IConnectionPool::Entry>{std::move(connection)},
            query_to_send->formatWithSecretsOneLine(),
            getOutputHeader(),
            new_context,
            /*throttler=*/nullptr,
            scalars,
            external_tables.has_value() ? *external_tables : Tables(),
            processed_stage,
            nullptr,
            RemoteQueryExecutor::Extension{.task_iterator = extension->task_iterator, .replica_info = std::move(replica_info)},
            shard_info.pool);

        remote_query_executor->setLogger(log);
        /// The cluster of a *Cluster function uses every replica as a shard, so `shard_num`
        /// identifies the fan-out entry rather than a shard of the original cluster definition.
        remote_query_executor->setShardScope({storage->getClusterName(), shard_info.shard_num});
        Pipe pipe{std::make_shared<RemoteSource>(
            remote_query_executor,
            add_agg_info,
            current_settings[Setting::async_socket_for_remote],
            current_settings[Setting::async_query_sending_for_remote])};
        pipe.addSimpleTransform([&](const SharedHeader & header) { return std::make_shared<UnmarshallBlocksTransform>(header); });
        pipes.emplace_back(std::move(pipe));
    }

    if (pipes.empty() && table_read_on_replicas)
        throw Exception(
            ErrorCodes::ALL_CONNECTION_TRIES_FAILED,
            "Cannot read table {} with parallel replicas: no replica of cluster {} is available, has the table and supports reading it",
            table_read_on_replicas->getFullName(),
            storage->getClusterName());

    if (pipes.empty())
        throw Exception(ErrorCodes::ALL_CONNECTION_TRIES_FAILED, "Cannot connect to any replica for query execution");

    auto pipe = Pipe::unitePipes(std::move(pipes));
    for (const auto & processor : pipe.getProcessors())
        processors.emplace_back(processor);

    pipeline.init(std::move(pipe));
}

IStorageCluster::QueryTreeInfo IStorageCluster::getQueryTreeInfo(QueryTreeNodePtr query_tree, ContextPtr context)
{
    QueryTreeInfo info;

    auto & query_node = query_tree->as<QueryNode &>();
    if (const auto & join_node = query_node.getJoinTreeNode())
    {
        if (join_node->getNodeType() == QueryTreeNodeType::JOIN)
            info.has_join = true;
        else if (join_node->getNodeType() == QueryTreeNodeType::CROSS_JOIN)
            info.has_cross_join = true;
    }

    SearcherVisitor left_table_expression_searcher({QueryTreeNodeType::TABLE, QueryTreeNodeType::TABLE_FUNCTION}, 1, context);
    left_table_expression_searcher.visit(query_tree);
    auto table_function_node = left_table_expression_searcher.getNode();
    if (!table_function_node)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Can't find table or table function node");

    if (query_node.hasWhere() || query_node.hasPrewhere())
    {
        CollectUsedColumnsForSourceVisitor collector_where(table_function_node, context, true);
        if (query_node.hasPrewhere())
            collector_where.visit(query_node.getPrewhere());
        if (query_node.hasWhere())
            collector_where.visit(query_node.getWhere());

        // SELECT x FROM datalake.table WHERE x IN local.table.
        // Need to modify 'WHERE' on remote node if it contains columns from other sources
        // because remote node might not have those sources.
        if (!collector_where.getColumns().empty())
            info.has_local_columns_in_where = true;
    }

    return info;
}

QueryProcessingStage::Enum IStorageCluster::getQueryProcessingStage(
    ContextPtr context, QueryProcessingStage::Enum to_stage, const StorageSnapshotPtr &, SelectQueryInfo & query_info) const
{
    auto object_storage_cluster_join_mode = context->getSettingsRef()[Setting::object_storage_cluster_join_mode];

    if (object_storage_cluster_join_mode != ObjectStorageClusterJoinMode::ALLOW)
    {
        if (!context->getSettingsRef()[Setting::allow_experimental_analyzer])
            throw Exception(ErrorCodes::NOT_IMPLEMENTED,
                "object_storage_cluster_join_mode!='allow' is not supported without allow_experimental_analyzer=true");

        if (object_storage_cluster_join_mode == ObjectStorageClusterJoinMode::LOCAL)
        {
            auto info = getQueryTreeInfo(query_info.query_tree, context);
            if (info.has_join || info.has_cross_join || info.has_local_columns_in_where)
                return QueryProcessingStage::Enum::FetchColumns;
        }
    }

    /// Only a follower reached by another node's cluster function (SECONDARY_QUERY) just fetches
    /// raw data. Everything else is the initiator of the distributed read, including internal
    /// contexts that never set the kind (NO_QUERY), e.g. a Replicated database DDL worker.
    if (context->getClientInfo().query_kind != ClientInfo::QueryKind::SECONDARY_QUERY)
        if (to_stage >= QueryProcessingStage::Enum::WithMergeableState)
            return QueryProcessingStage::Enum::WithMergeableState;

    /// Follower just reads the data.
    return QueryProcessingStage::Enum::FetchColumns;
}

NamesAndTypesList IStorageCluster::getHivePartitionColumnsWithoutVirtuals(const StorageMetadataPtr & metadata_snapshot) const
{
    // Virtual columns can contain hive columns, so we remove these hive coulmns to avoid duplicates.
    // In non-cluster case these columns are filtered in DB::prepareReadingFromFormat function.
    auto virtual_columns = metadata_snapshot->virtuals.getSampleBlock(VirtualsKind::All, VirtualsMaterializationPlace::Reader).getNamesAndTypesList();
    NamesAndTypesList hive_partition_filtered;
    for (const auto & hive_name_and_type : hive_partition_columns_to_read_from_file_path)
    {
        if (!virtual_columns.contains(hive_name_and_type.name))
            hive_partition_filtered.emplace_back(hive_name_and_type);
    }
    return hive_partition_filtered;
}

ContextPtr ReadFromCluster::updateSettings(const Settings & settings)
{
    Settings new_settings{settings};

    /// Cluster table functions should always skip unavailable shards.
    new_settings[Setting::skip_unavailable_shards] = true;
    /// The replicas parse the path argument again, so they must read the archive syntax as the initiator did.
    new_settings[Setting::allow_archive_path_syntax] = settings[Setting::allow_archive_path_syntax].value;

    /// Strip the initiator-only settings (the query-shaping settings, the result-serialisation
    /// settings, and `database`): they are materialized on the initiator and must not be forwarded
    /// to the remote servers, where they would re-shape the per-shard subquery a second time or
    /// break it (e.g. `format = 'Null'`). This mirrors the `Distributed` fan-out.
    ClusterProxy::stripInitiatorOnlySettings(new_settings);
    /// Must stay after the strip, which resets this setting.
    new_settings[Setting::cluster_table_function_pushed_down_filter] = pushed_down_filter;

    auto new_context = Context::createCopy(context);
    new_context->setSettings(new_settings);
    /// The workers are leaves of a distributed read, like the shards of the `Distributed` fan-out.
    new_context->increaseDistributedDepth();
    return new_context;
}

ClusterPtr IStorageCluster::getClusterImpl(ContextPtr context, const String & cluster_name_, size_t max_hosts)
{
    return context->getCluster(cluster_name_)->getClusterWithReplicasAsShards(context->getSettingsRef(), /* max_replicas_from_shard */ 0, max_hosts);
}

void IStorageCluster::checkWriteAccessIfErrorsAreRecorded(const ContextPtr & context)
{
    if (!context->getSettingsRef()[Setting::input_format_record_errors_file_path].value.empty())
        StorageFile::checkAccessForWritingFiles(context);
}

}
