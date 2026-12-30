#include <Core/ProtocolDefines.h>
#include <Common/ConcurrentBoundedQueue.h>
#include <QueryPipeline/RemoteQueryExecutor.h>
#include <QueryPipeline/RemoteQueryExecutorReadContext.h>
#include <QueryPipeline/UnavailableShardTracker.h>

#include <Columns/ColumnConst.h>
#include <Common/CurrentThread.h>
#include <Common/FailPoint.h>
#include <Common/Logger.h>
#include <Common/OpenTelemetryTraceContext.h>
#include <Common/logger_useful.h>
#include <Core/Protocol.h>
#include <Core/Settings.h>
#include <Processors/QueryPlan/BuildQueryPipelineSettings.h>
#include <Processors/QueryPlan/Optimizations/QueryPlanOptimizationSettings.h>
#include <Processors/Sources/SourceFromSingleChunk.h>
#include <Processors/Transforms/LimitsCheckingTransform.h>
#include <Processors/Transforms/MaterializingTransform.h>
#include <Processors/QueryPlan/QueryPlan.h>
#include <QueryPipeline/QueryPipelineBuilder.h>
#include <Storages/SelectQueryInfo.h>
#include <Interpreters/castColumn.h>
#include <Interpreters/Cluster.h>
#include <Interpreters/Context.h>
#include <Interpreters/InternalTextLogsQueue.h>
#include <Interpreters/ProcessList.h>
#include <IO/ConnectionTimeouts.h>
#include <Client/ConnectionEstablisher.h>
#include <Client/MultiplexedConnections.h>
#include <Client/HedgedConnections.h>
#include <Storages/MergeTree/ParallelReplicasReadingCoordinator.h>
#include <Storages/StorageMemory.h>

#include <Columns/ColumnBLOB.h>

#include <Access/AccessControl.h>
#include <Access/ContextAccess.h>
#include <Common/quoteString.h>
#include <Access/User.h>
#include <Access/Role.h>

namespace ProfileEvents
{
    extern const Event SuspendSendingQueryToShard;
    extern const Event ReadTaskRequestsReceived;
    extern const Event MergeTreeReadTaskRequestsReceived;
    extern const Event ParallelReplicasAvailableCount;
    extern const Event DistributedShardsSkipped;
}

namespace DB
{
namespace Setting
{
    extern const SettingsSeconds max_execution_time;
    extern const SettingsSeconds max_estimated_execution_time;
    extern const SettingsBool skip_unavailable_shards;
    extern const SettingsSkipUnavailableShardsMode skip_unavailable_shards_mode;
    extern const SettingsOverflowMode timeout_overflow_mode;
    extern const SettingsBool use_hedged_requests;
    extern const SettingsBool push_external_roles_in_interserver_queries;
    extern const SettingsMilliseconds parallel_replicas_connect_timeout_ms;
    extern const SettingsUInt64 max_network_bandwidth;
    extern const SettingsUInt64 max_network_bytes;
}

namespace ErrorCodes
{
    extern const int LOGICAL_ERROR;
    extern const int UNKNOWN_PACKET_FROM_SERVER;
    extern const int UNEXPECTED_PACKET_FROM_SERVER;
    extern const int SYSTEM_ERROR;
    extern const int UNKNOWN_TABLE;
    extern const int UNKNOWN_DATABASE;
    extern const int BAD_ARGUMENTS;
    extern const int ATTEMPT_TO_READ_AFTER_EOF;
    extern const int NETWORK_ERROR;
    extern const int SOCKET_TIMEOUT;
    extern const int CANNOT_WRITE_TO_SOCKET;
    extern const int ALL_CONNECTION_TRIES_FAILED;
    extern const int ACCESS_DENIED;
}

namespace FailPoints
{
    extern const char remote_query_executor_cancel_before_send[];
    extern const char remote_query_executor_receive_packet_pause[];
    extern const char remote_query_executor_finish_drain_pause[];
    extern const char remote_query_executor_receive_pause[];
    extern const char remote_query_executor_send_query_pause[];
    extern const char cluster_function_read_task_response_send_pause[];
    extern const char remote_query_executor_pause_after_replica_report[];
    extern const char remote_query_executor_pause_before_replica_finish[];
    extern const char remote_query_executor_pause_after_retry_claim[];
    extern const char remote_query_executor_pause_after_retry_send_failure[];
    extern const char remote_query_executor_lose_connection_before_data[];
    extern const char remote_query_executor_fail_retry_send[];
}

ThrottlerPtr getThrottler(const ContextPtr & context)
{
    const Settings & settings = context->getSettingsRef();

    ThrottlerPtr user_level_throttler;
    if (auto process_list_element = context->getProcessListElement())
        user_level_throttler = process_list_element->getUserNetworkThrottler();

    /// Network bandwidth limit, if needed.
    ThrottlerPtr throttler;
    if (settings[Setting::max_network_bandwidth] || settings[Setting::max_network_bytes])
    {
        throttler = std::make_shared<Throttler>(
            settings[Setting::max_network_bandwidth],
            settings[Setting::max_network_bytes],
            "Limit for bytes to send or receive over network exceeded.",
            user_level_throttler);
    }
    else
        throttler = user_level_throttler;

    return throttler;
}

std::vector<IConnectionPool::Entry> ClusterReplicaEndpoints::getOneConnection(
    const ConnectionPoolWithFailoverPtr & pool,
    const Context & context,
    bool is_local)
{
    const Settings & current_settings = context.getSettingsRef();
    auto timeouts = ConnectionTimeouts::getTCPTimeoutsWithFailover(current_settings);
    return pool->getMany(
        timeouts,
        current_settings,
        PoolMode::GET_ONE,
        {},
        /*skip_unavailable_endpoints=*/true,
        /*priority_func=*/{},
        /*ping_pooled_connection=*/!is_local);
}


RemoteQueryExecutor::RemoteQueryExecutor(
    const String & query_,
    SharedHeader header_,
    ContextPtr context_,
    const Scalars & scalars_,
    const Tables & external_tables_,
    QueryProcessingStage::Enum stage_,
    std::shared_ptr<const QueryPlan> query_plan_,
    std::optional<Extension> extension_,
    GetPriorityForLoadBalancing::Func priority_func_)
    : header(header_)
    , query(query_)
    , query_plan(std::move(query_plan_))
    , context(context_)
    , scalars(scalars_)
    , external_tables(external_tables_)
    , stage(stage_)
    , extension(extension_)
    , skip_unavailable_shards(context->getSettingsRef()[Setting::skip_unavailable_shards])
    , skip_unavailable_shards_mode(context->getSettingsRef()[Setting::skip_unavailable_shards_mode])
    , priority_func(priority_func_)
    , read_packet_type_separately(context->canUseParallelReplicasOnInitiator() && !context->getSettingsRef()[Setting::use_hedged_requests])
{
    if (stage == QueryProcessingStage::QueryPlan && !query_plan)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Query plan is not passed for QueryPlan processing stage");
}

RemoteQueryExecutor::RemoteQueryExecutor(
    ConnectionPoolPtr pool,
    const String & query_,
    SharedHeader header_,
    ContextPtr context_,
    ThrottlerPtr throttler,
    const Scalars & scalars_,
    const Tables & external_tables_,
    QueryProcessingStage::Enum stage_,
    std::optional<Extension> extension_,
    ConnectionPoolWithFailoverPtr connection_pool_with_failover_,
    std::shared_ptr<const QueryPlan> query_plan_)
    : RemoteQueryExecutor(query_, header_, context_, scalars_, external_tables_, stage_, query_plan_, extension_)
{
    create_connections = [this, pool, throttler, extension_, connection_pool_with_failover_](AsyncCallback)
    {
        const Settings & settings = context->getSettingsRef();
        auto timeouts = ConnectionTimeouts::getTCPTimeoutsWithoutFailover(settings)
                            .withUnsecureConnectionTimeout(settings[Setting::parallel_replicas_connect_timeout_ms])
                            .withSecureConnectionTimeout(settings[Setting::parallel_replicas_connect_timeout_ms]);

        ConnectionPoolWithFailover::TryResult result;
        std::string fail_message;
        if (main_table)
        {
            auto table_name = main_table.getQualifiedName();

            ConnectionEstablisher connection_establisher(pool, &timeouts, settings, log, &table_name);
            connection_establisher.run(result, fail_message);
        }
        else
        {
            ConnectionEstablisher connection_establisher(pool, &timeouts, settings, log, nullptr);
            connection_establisher.run(result, fail_message);
        }

        ConnectionPoolEntries connection_entries;
        if (!result.entry.isNull() && result.is_usable)
        {
            chassert(result.entry->isConnected());

            const auto protocol_version = result.entry->getServerRevision(ConnectionTimeouts{});
            const auto parallel_replicas_version = result.entry->getParallelReplicasProtocolVersion();
            const auto query_plan_serialization_version = result.entry->getQueryPlanSerializationVersion();

            if (extension_ && extension_->parallel_reading_coordinator)
            {
                // consider only replicas with support of stream id, otherwise we can get incorrect result
                // replicas with older version considered as unavailable
                if (protocol_version >= DBMS_MIN_REVISION_WITH_PARALLEL_REPLICAS
                    && parallel_replicas_version >= DBMS_PARALLEL_REPLICAS_MIN_VERSION_WITH_STREAM_ID
                    && (!query_plan || query_plan_serialization_version >= DBMS_MIN_QUERY_PLAN_SERIALIZATION_VERSION_WITH_PARALLEL_REPLICAS))
                {
                    ProfileEvents::increment(ProfileEvents::ParallelReplicasAvailableCount);

                    connection_entries.emplace_back(std::move(result.entry));
                }
                else
                {
                    LOG_DEBUG(
                        log,
                        "Disconnecting replica {} (protocol_version={}, parallel_replicas_version={}, "
                        "query_plan_serialization_version={}): "
                        "remote replica doesn't support stream id (requires parallel_replicas_version >= {}) or query plan serialization "
                        "for parallel replicas (requires query_plan_serialization_version >= {})",
                        result.entry->getDescription(),
                        protocol_version,
                        parallel_replicas_version,
                        query_plan_serialization_version,
                        DBMS_PARALLEL_REPLICAS_MIN_VERSION_WITH_STREAM_ID,
                        DBMS_MIN_QUERY_PLAN_SERIALIZATION_VERSION_WITH_PARALLEL_REPLICAS);
                    result.entry->disconnect();
                }
            }
            else
            {
                connection_entries.emplace_back(std::move(result.entry));
            }
        }
        else
        {
            chassert(!fail_message.empty());
            if (result.entry.isNull())
            {
                LOG_DEBUG(log, "Failed to connect to replica {}. {}", pool->getAddress(), fail_message);
                if (connection_pool_with_failover_)
                    connection_pool_with_failover_->incrementErrorCount(pool);
            }
            else
                LOG_DEBUG(log, "Replica is not usable for remote query execution: {}. {}", pool->getAddress(), fail_message);
        }

        auto res = std::make_unique<MultiplexedConnections>(std::move(connection_entries), context, throttler);
        if (extension_ && extension_->replica_info)
            res->setReplicaInfo(*extension_->replica_info);

        return res;
    };
}

RemoteQueryExecutor::RemoteQueryExecutor(
    Connection & connection,
    const String & query_,
    SharedHeader header_,
    ContextPtr context_,
    ThrottlerPtr throttler,
    const Scalars & scalars_,
    const Tables & external_tables_,
    QueryProcessingStage::Enum stage_,
    std::optional<Extension> extension_)
    : RemoteQueryExecutor(query_, header_, context_, scalars_, external_tables_, stage_, nullptr, extension_)
{
    create_connections = [this, &connection, throttler, extension_](AsyncCallback)
    {
        auto res = std::make_unique<MultiplexedConnections>(connection, context, throttler);
        if (extension_ && extension_->replica_info)
            res->setReplicaInfo(*extension_->replica_info);
        return res;
    };
}

RemoteQueryExecutor::RemoteQueryExecutor(
    ConnectionPoolEntries && connections_,
    const String & query_,
    SharedHeader header_,
    ContextPtr context_,
    const ThrottlerPtr & throttler,
    const Scalars & scalars_,
    const Tables & external_tables_,
    QueryProcessingStage::Enum stage_,
    std::shared_ptr<const QueryPlan> query_plan_,
    std::optional<Extension> extension_,
    ConnectionPoolWithFailoverPtr pool)
    : RemoteQueryExecutor(query_, header_, context_, scalars_, external_tables_, stage_, std::move(query_plan_), extension_)
{
    /// Capture `pool` in the lambda to prevent the connection pool from being destroyed
    /// while entries are still in use. The Entry objects hold raw references (via PoolEntryHelper)
    /// back to the pool's internal PooledObject and PoolBase structures, so the pool must
    /// outlive all Entry objects.
    create_connections = [this, connections_, throttler, extension_, pool](AsyncCallback) mutable
    {
        auto res = std::make_unique<MultiplexedConnections>(std::move(connections_), context, throttler);
        if (extension_ && extension_->replica_info)
            res->setReplicaInfo(*extension_->replica_info);
        return res;
    };
}

RemoteQueryExecutor::RemoteQueryExecutor(
    const ConnectionPoolWithFailoverPtr & pool,
    const String & query_,
    SharedHeader header_,
    ContextPtr context_,
    const ThrottlerPtr & throttler,
    const Scalars & scalars_,
    const Tables & external_tables_,
    QueryProcessingStage::Enum stage_,
    std::shared_ptr<const QueryPlan> query_plan_,
    std::optional<Extension> extension_,
    GetPriorityForLoadBalancing::Func priority_func_)
    : RemoteQueryExecutor(query_, header_, context_, scalars_, external_tables_, stage_, std::move(query_plan_), extension_, priority_func_)
{
    create_connections = [this, pool, throttler](AsyncCallback async_callback)->std::unique_ptr<IConnections>
    {
        const Settings & current_settings = context->getSettingsRef();
        auto timeouts = ConnectionTimeouts::getTCPTimeoutsWithFailover(current_settings);

#if defined(OS_LINUX)
        if (current_settings[Setting::use_hedged_requests])
        {
            std::shared_ptr<QualifiedTableName> table_to_check = nullptr;
            if (main_table)
                table_to_check = std::make_shared<QualifiedTableName>(main_table.getQualifiedName());

            auto res = std::make_unique<HedgedConnections>(
                pool, context, timeouts, throttler, pool_mode, table_to_check, std::move(async_callback), priority_func);
            if (extension && extension->replica_info)
                res->setReplicaInfo(*extension->replica_info);
            return res;
        }
#endif

        ConnectionPoolEntries connection_entries;
        std::optional<bool> skip_unavailable_endpoints;
        if (extension && extension->parallel_reading_coordinator)
            skip_unavailable_endpoints = true;

        if (main_table)
        {
            auto try_results = pool->getManyChecked(
                timeouts,
                current_settings,
                pool_mode,
                main_table.getQualifiedName(),
                std::move(async_callback),
                skip_unavailable_endpoints,
                priority_func);
            connection_entries.reserve(try_results.size());
            for (auto & try_result : try_results)
                connection_entries.emplace_back(std::move(try_result.entry));
        }
        else
        {
            connection_entries = pool->getMany(
                timeouts, current_settings, pool_mode, std::move(async_callback), skip_unavailable_endpoints, priority_func);
        }

        auto res = std::make_unique<MultiplexedConnections>(std::move(connection_entries), context, throttler);
        if (extension && extension->replica_info)
            res->setReplicaInfo(*extension->replica_info);
        return res;
    };
}

RemoteQueryExecutor::~RemoteQueryExecutor()
{
    /// We should finish establishing connections to disconnect it later,
    /// so these connections won't be in the out-of-sync state.
    if (read_context && !established)
    {
        /// Set was_cancelled, so the query won't be sent after creating connections.
        {
            LockAndBlocker lock(was_cancelled_mutex);
            was_cancelled = true;
        }

        /// Cancellation may throw (i.e. some timeout), and in case of pipeline
        /// had not been properly created properly (EXCEPTION_BEFORE_START)
        /// cancel will not be sent, so cancellation will be done from dtor and
        /// will throw.
        try
        {
            read_context->cancel();
        }
        catch (...)
        {
            tryLogCurrentException(log);
        }
    }

    /** If interrupted in the middle of the loop of communication with replicas, then interrupt
      * all connections, then read and skip the remaining packets to make sure
      * these connections did not remain hanging in the out-of-sync state.
      */
    if (established || (isQueryPending() && connections))
    {
        /// May also throw (so as cancel() above)
        try
        {
            connections->disconnect();
        }
        catch (...)
        {
            tryLogCurrentException(log);
        }
    }
}

/** If we receive a block with slightly different column types, or with excessive columns,
  *  we will adapt it to expected structure.
  */
static Block adaptBlockStructure(const Block & block, const Block & header)
{
    /// Special case when reader doesn't care about result structure. Deprecated and used only in Benchmark, PerformanceTest.
    if (header.empty())
        return block;

    Block res;
    res.info = block.info;

    for (const auto & elem : header)
    {
        ColumnPtr column;

        if (elem.column && isColumnConst(*elem.column))
        {
            /// We expect constant column in block.
            /// If block is not empty, then get value for constant from it,
            /// because it may be different for remote server for functions like version(), uptime(), ...
            if (block.rows() > 0 && block.has(elem.name))
            {
                /// Const column is passed as materialized. Get first value from it.
                ///
                /// TODO: check that column contains the same value.
                /// TODO: serialize const columns.
                auto col = block.getByName(elem.name);
                if (const auto * blob = typeid_cast<const ColumnBLOB *>(col.column.get()))
                    col.column = blob->convertFrom();
                col.column = col.column->cut(0, 1);

                column = castColumn(col, elem.type);

                if (!isColumnConst(*column))
                    column = ColumnConst::create(column, block.rows());
                else
                    /// It is not possible now. Just in case we support const columns serialization.
                    column = column->cloneResized(block.rows());
            }
            else
                column = elem.column->cloneResized(block.rows());
        }
        else
        {
            const auto & col = block.getByName(elem.name);
            if (auto * blob = typeid_cast<ColumnBLOB *>(col.column->assumeMutable().get()))
            {
                blob->addCast(col.type, elem.type);
                column = col.column;
            }
            else
                column = castColumn(col, elem.type);
        }

        res.insert({column, elem.type, elem.name});
    }
    return res;
}

void RemoteQueryExecutor::sendQuery(ClientInfo::QueryKind query_kind, AsyncCallback async_callback)
{
    /// Query cannot be canceled in the middle of the send query,
    /// since there are multiple packets:
    /// - Query
    /// - Data (multiple times)
    ///
    /// And after the Cancel packet none Data packet can be sent, otherwise the remote side will throw:
    ///
    ///     Unexpected packet Data received from client
    ///
    LockAndBlocker guard(was_cancelled_mutex);
    sendQueryUnlocked(query_kind, async_callback);
}

void RemoteQueryExecutor::sendRetryQuery()
{
    LockAndBlocker guard(was_cancelled_mutex);
    /// Test-only transport failure while the claimed retry replica is being sent the query.
    fiu_do_on(FailPoints::remote_query_executor_fail_retry_send, {
        throw Exception(
            ErrorCodes::NETWORK_ERROR,
            "Fail point remote_query_executor_fail_retry_send is triggered");
    });
    sendQueryUnlocked(ClientInfo::QueryKind::SECONDARY_QUERY, {}, false);
}

void RemoteQueryExecutor::sendQueryUnlocked(
    ClientInfo::QueryKind query_kind, AsyncCallback async_callback, bool cancel_when_shard_unavailable)
{
    /// Emulate a concurrent cancel() landing right before the query is sent.
    fiu_do_on(FailPoints::remote_query_executor_cancel_before_send, { was_cancelled = true; });

    if (sent_query || was_cancelled)
        return;

    connections = create_connections(async_callback);
    AsyncCallbackSetter<IConnections> async_callback_setter(connections.get(), async_callback);

    /// Plan-level execution limits are serialized beginning with version 10. Before that version,
    /// sending a plan would silently lose them. Use the original SQL request for old replicas: it
    /// carries the query settings and lets the remote server build a plan with the same limits.
    /// This keeps `serialize_query_plan` usable while a cluster is being upgraded.
    if (query_plan
        && (query_plan->getMaxThreads() || query_plan->getConcurrencyControl())
        && !connections->supportsQueryPlanSerializationVersion(DBMS_MIN_QUERY_PLAN_SERIALIZATION_VERSION_WITH_EXECUTION_LIMITS))
    {
        LOG_DEBUG(
            log,
            "Sending query as SQL because a replica does not support query-plan serialization version {} required for execution limits",
            DBMS_MIN_QUERY_PLAN_SERIALIZATION_VERSION_WITH_EXECUTION_LIMITS);
        query_plan.reset();
        stage = query_plan_fallback_stage;
    }

    const auto & settings = context->getSettingsRef();
    if (isReplicaUnavailable() || needToSkipUnavailableShard())
    {
        /// To avoid sending the query again in the read(), we need to update the following flags:
        /// A retry reconnect must not set `was_cancelled`: that flag means the query itself
        /// was cancelled, and the retry loop would stop while another replica can still read.
        if (cancel_when_shard_unavailable)
            was_cancelled = true;
        finished = true;
        sent_query = true;

        /// We need to tell the coordinator not to wait for this replica.
        if (extension && extension->parallel_reading_coordinator)
        {
            chassert(extension->replica_info);
            extension->parallel_reading_coordinator->markReplicaAsUnavailable(extension->replica_info->number_of_current_replica);
        }

        return;
    }

    established = true;

    /// Park after the connection is up and before the query is sent, so a test can
    /// kill the peer on the send path rather than the receive path.
    fiu_do_on(FailPoints::remote_query_executor_send_query_pause, {
        FailPointInjection::notifyPauseAndWaitForResume(FailPoints::remote_query_executor_send_query_pause);
    });

    auto timeouts = ConnectionTimeouts::getTCPTimeoutsWithFailover(settings);
    ClientInfo modified_client_info = context->getClientInfo();

    /// Doesn't support now "remote('1.1.1.{1,2}')""
    if (is_remote_function && (shard_count == 1))
    {
        modified_client_info.setInitialQuery();
        modified_client_info.client_name = "ClickHouse server";
        modified_client_info.interface = ClientInfo::Interface::TCP;
    }
    else
        modified_client_info.query_kind = query_kind;

    /// A distributed query must carry a known initiator version: the receiving server uses it for
    /// version-gated compatibility decisions (e.g. whether to enable the analyzer, see `TCPHandler`).
    /// A zero version means the initiating query context was not populated as an initial query
    /// (a real client always reports its version, and a server that (re-)initiates a query fills it
    /// with its own version). Sending zero silently triggers wrong compatibility downgrades on the
    /// remote, so fail loudly instead.
    if (modified_client_info.client_version_major == 0
        && modified_client_info.client_version_minor == 0
        && modified_client_info.client_version_patch == 0)
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "Sending a distributed query with unknown (zero) client version. "
            "The query context was not initialized as an initial query");

    /// Forward this node's current roles so the remote scopes row policies the same way (gated by the setting).
    /// Reset first against stale/injected values, and skip when initial_user was rewritten (remote(user=>...)).
    /// A node that runs a secondary query passes on the current roles of the initial user it received, so that the next
    /// node takes the row policies of the initial user for these roles too. Without an interserver secret, the query
    /// runs here as the cluster user, or as the initial user but with its default roles, so the current roles of this
    /// node are not the ones of the initial query. The received roles are dropped where the initial user is changed
    /// (`remote` with another user), so they always belong to `initial_user`.
    std::optional<Strings> received_roles_of_initial_user;
    if (modified_client_info.query_kind == ClientInfo::QueryKind::SECONDARY_QUERY
        && context->getClientInfo().query_kind == ClientInfo::QueryKind::SECONDARY_QUERY)
        received_roles_of_initial_user = modified_client_info.current_roles;

    const bool push_roles = context->getSettingsRef()[Setting::push_external_roles_in_interserver_queries];
    modified_client_info.current_roles.reset();
    if (push_roles && received_roles_of_initial_user)
    {
        /// The next node may be connected with an interserver secret, which is used only if the initial user is
        /// the current user (see `Connection::sendQuery`), and then it enables the forwarded roles without checking
        /// their grants. Roles received on a connection without a secret come from the client, so they must be granted
        /// to the user here, as `SET ROLE` requires. Otherwise they are used only to find row policies.
        if (modified_client_info.initial_user == modified_client_info.current_user
            && context->getClientInfo().interface != ClientInfo::Interface::TCP_INTERSERVER)
        {
            /// A context may have no user (`SQL SECURITY NONE`, full access): the query does not run with the roles of
            /// the initial user then, so they are not passed on.
            const auto user = context->getAccess()->tryGetUser();
            if (!user)
            {
                received_roles_of_initial_user.reset();
            }
            else
            {
                /// Fail closed: dropping a role could drop a restrictive row policy on the next node.
                const auto & access_control = context->getAccessControl();
                for (const auto & role_name : *received_roles_of_initial_user)
                {
                    auto role_id = access_control.find<Role>(role_name);
                    if (!role_id || !user->granted_roles.isGranted(*role_id))
                        throw Exception(ErrorCodes::ACCESS_DENIED,
                            "The current role {} of the initial user is not granted to the user {} on this node",
                            backQuote(role_name), backQuote(user->getName()));
                }
            }
        }
        modified_client_info.current_roles = std::move(received_roles_of_initial_user);
    }
    else if (push_roles && modified_client_info.initial_user == modified_client_info.current_user)
    {
        const auto & access_control = context->getAccessControl();
        Strings current_role_names;
        for (const auto & role_id : context->getCurrentRoles())
        {
            /// tryReadName: skip a concurrently-dropped role (its policies already target nobody).
            if (auto name = access_control.tryReadName(role_id))
                current_role_names.push_back(*name);
        }
        modified_client_info.current_roles = std::move(current_role_names);
    }

    if (extension)
        modified_client_info.collaborate_with_initiator = true;

    // Collect all roles granted on this node and pass those to the remote node
    Strings local_granted_roles;
    if (context->getSettingsRef()[Setting::push_external_roles_in_interserver_queries])
    {
        auto user = context->getAccessControl().read<User>(modified_client_info.initial_user, false);
        boost::container::flat_set<String> granted_roles;
        if (user)
        {
            const auto & access_control = context->getAccessControl();
            for (const auto & e : user->granted_roles.getElements())
            {
                // `tryReadNames` instead of `readNames` because the original user might have a dropped role.
                auto names = access_control.tryReadNames(e.ids);
                granted_roles.insert(names.begin(), names.end());
            }
        }
        local_granted_roles.insert(local_granted_roles.end(), granted_roles.begin(), granted_roles.end());
    }

    if (distributed_fanout > 0)
        connections->setDistributedFanout(distributed_fanout);

    connections->sendQuery(timeouts, query, query_id, stage, modified_client_info, true, local_granted_roles);

    established = false;
    sent_query = true;

    sendScalars();

    if (query_plan)
        connections->sendQueryPlan(*query_plan);

    sendExternalTables();
}

int RemoteQueryExecutor::sendQueryAsync()
{
#if defined(OS_LINUX) || defined(OS_DARWIN)
    LockAndBlocker lock(was_cancelled_mutex);
    if (was_cancelled)
        return -1;

    if (!read_context)
        read_context = std::make_unique<ReadContext>(
            *this,
            /*suspend_when_query_sent*/ true,
            read_packet_type_separately);

    /// If query already sent, do nothing. Note that we cannot use sent_query flag here,
    /// because we can still be in process of sending scalars or external tables.
    if (read_context->isQuerySent())
        return -1;

    read_context->resume();

    if (read_context->isQuerySent())
        return -1;

    ProfileEvents::increment(ProfileEvents::SuspendSendingQueryToShard); /// Mostly for testing purposes.
    return read_context->getFileDescriptor();
#else
    sendQuery();
    return -1;
#endif
}

Block RemoteQueryExecutor::readBlock()
{
    while (true)
    {
        auto res = read();

        if (res.getType() == ReadResult::Type::Data)
            return res.getBlock();
    }
}


RemoteQueryExecutor::ReadResult RemoteQueryExecutor::read()
{
    if (retry_pending && !restartRetrySubquery())
        return ReadResult(Block());

    if (!sent_query)
    {
        sendQuery();

        /// `connections` stays null if sendQuery() was cancelled before sending,
        /// so guard the dereference below (as every other use of it does).
        {
            LockAndBlocker lock(was_cancelled_mutex);
            if (was_cancelled)
                return ReadResult(Block());
        }

        if (context->getSettingsRef()[Setting::skip_unavailable_shards] && (0 == connections->size()))
            return ReadResult(Block());
    }

    while (true)
    {
        if (retry_pending && !restartRetrySubquery())
            return ReadResult(Block());

        {
            LockAndBlocker lock(was_cancelled_mutex);
            if (was_cancelled)
                return ReadResult(Block());
        }

        /// Parks the reader in the window this fix is about: `was_cancelled` has just been checked
        /// and the mutex released, so a parallel `onUpdatePorts` can cancel and drain these
        /// connections before `receivePacket` below runs.
        fiu_do_on(FailPoints::remote_query_executor_receive_packet_pause, {
            in_receive_packet_window = true;
            FailPointInjection::notifyPauseAndWaitForResume(FailPoints::remote_query_executor_receive_packet_pause);
            in_receive_packet_window = false;
        });

        /// Parks every replica reader before the next packet, including the first one.
        /// A kill while this is paused leaves unread bytes on the initiator socket, which
        /// turns the peer close into `NETWORK_ERROR` rather than a clean EOF.
        fiu_do_on(FailPoints::remote_query_executor_receive_pause, {
            FailPointInjection::notifyPauseAndWaitForResume(FailPoints::remote_query_executor_receive_pause);
        });

        Packet packet;
        try
        {
            packet = connections->receivePacket();
        }
        catch (const Exception & e)
        {
            /// Same tolerance as the async read path (`RemoteQueryExecutorReadContext::Task::run`):
            /// a cluster node that died unexpectedly (kill/segfault/power off/etc.) closes the socket
            /// either cleanly (`ATTEMPT_TO_READ_AFTER_EOF`) or via an RST (`NETWORK_ERROR`, e.g.
            /// "Connection reset by peer" when the killed process still had unread bytes queued).
            /// `Connection::receivePacket` has already disconnected this connection either way.
            /// If this executor has not processed any data from this shard yet, synthesize a
            /// `ConnectionLost` packet instead of failing the whole query; `processPacket` below
            /// decides whether that can actually be swallowed (task retry support, parallel replicas
            /// state) and rethrows the original exception otherwise.
            if ((e.code() == ErrorCodes::ATTEMPT_TO_READ_AFTER_EOF || e.code() == ErrorCodes::NETWORK_ERROR)
                && !got_data_from_replica
                && skip_unavailable_shards)
            {
                packet.type = Protocol::Server::ConnectionLost;
                packet.exception = std::make_unique<Exception>(getCurrentExceptionMessageAndPattern(true), getCurrentExceptionCode());
            }
            else
                throw;
        }

        LockAndBlocker lock(was_cancelled_mutex);
        if (was_cancelled)
            return ReadResult(Block());

        auto anything = processPacket(std::move(packet));

        if (retry_pending)
            continue;

        if (anything.getType() == ReadResult::Type::Data || anything.getType() == ReadResult::Type::ParallelReplicasToken)
            return anything;
    }
}

RemoteQueryExecutor::ReadResult RemoteQueryExecutor::readAsync()
{
#if defined(OS_LINUX) || defined(OS_DARWIN)
    if (retry_pending && !restartRetrySubquery())
        return ReadResult(Block());

    if (!read_context)
    {
        LockAndBlocker lock(was_cancelled_mutex);
        if (was_cancelled)
            return ReadResult(Block());

        read_context = std::make_unique<ReadContext>(
            *this,
            /*suspend_when_query_sent*/ false,
            read_packet_type_separately);
    }

    while (true)
    {
        /// `restartRetrySubquery` sends a new query and must not run under `was_cancelled_mutex`.
        if (retry_pending)
        {
            if (!restartRetrySubquery())
                return ReadResult(Block());
            /// The previous read context belonged to the finished connection.
            /// `cancel` may call `read_context->cancel` under the same mutex.
            {
                LockAndBlocker lock(was_cancelled_mutex);
                if (was_cancelled)
                    return ReadResult(Block());
                read_context = std::make_unique<ReadContext>(
                    *this,
                    /*suspend_when_query_sent*/ false,
                    read_packet_type_separately);
            }
            continue;
        }

        LockAndBlocker lock(was_cancelled_mutex);
        if (was_cancelled)
            return ReadResult(Block());

        if (packet_in_progress)
        {
            chassert(read_context->readPacketTypeSeparately());
            chassert(read_context->hasReadTillPacketType());

            /// packet type is handled already, read and parse packet itself
            if (!read_context->hasReadPacket() && !read_context->read())
                return ReadResult(read_context->getFileDescriptor());

            packet_in_progress = false;
            auto read_result = processPacket(read_context->getPacket());
            if (retry_pending)
                continue;
            if (read_result.getType() == ReadResult::Type::Data || read_result.getType() == ReadResult::Type::ParallelReplicasToken)
                return read_result;
        }

        read_context->resume();

        if (isReplicaUnavailable() || needToSkipUnavailableShard())
        {
            /// We need to tell the coordinator not to wait for this replica.
            /// But at this point it may lead to an incomplete result set, because
            /// this replica committed to read some part of there data and then died.
            if (extension && extension->parallel_reading_coordinator)
            {
                chassert(extension->parallel_reading_coordinator);
                extension->parallel_reading_coordinator->markReplicaAsUnavailable(extension->replica_info->number_of_current_replica);
            }

            return ReadResult(Block());
        }

        /// Check if packet is not ready yet.
        if (read_context->isInProgress())
            return ReadResult(read_context->getFileDescriptor());

        /// if reading separately packet header and body enabled, try to read packet itself this time
        if (read_context->readPacketTypeSeparately() && !read_context->hasReadPacket() && !read_context->read())
            return ReadResult(read_context->getFileDescriptor());

        auto read_result = processPacket(read_context->getPacket());
        if (retry_pending)
            continue;
        if (read_result.getType() == ReadResult::Type::Data || read_result.getType() == ReadResult::Type::ParallelReplicasToken)
            return read_result;
    }
#else
    return read();
#endif
}

RemoteQueryExecutor::ReadResult RemoteQueryExecutor::processPacket(Packet packet)
{
    /// Test-only: drop a retry subquery before it returns a data block, so the initiator
    /// reschedules that replica while the query process stays alive.
    fiu_do_on(FailPoints::remote_query_executor_lose_connection_before_data, {
        if (unread_file_retry_active
            && !got_data_from_replica
            && extension
            && extension->task_iterator
            && extension->task_iterator->supportRerunTask()
            && extension->replica_info)
        {
            if (connections)
                connections->disconnect();
            LOG_INFO(
                log,
                "Dropping retry connection before data on replica {}",
                extension->replica_info->number_of_current_replica);
            packet.type = Protocol::Server::ConnectionLost;
            packet.block = {};
            packet.exception = std::make_unique<Exception>(Exception::createRuntime(
                ErrorCodes::NETWORK_ERROR,
                "Fail point remote_query_executor_lose_connection_before_data is triggered"));
        }
    });

    switch (packet.type)
    {
        case Protocol::Server::MergeTreeReadTaskRequest:
            chassert(packet.request.has_value());
            processMergeTreeReadTaskRequest(packet.request.value());
            return ReadResult(ReadResult::Type::ParallelReplicasToken);

        case Protocol::Server::MergeTreeAllRangesAnnouncement:
            chassert(packet.announcement.has_value());
            processMergeTreeInitialReadAnnouncement(packet.announcement.value());
            return ReadResult(ReadResult::Type::ParallelReplicasToken);

        case Protocol::Server::ReadTaskRequest:
            processReadTaskRequest();
            break;
        case Protocol::Server::PartUUIDs:
            LOG_WARNING(
                log,
                "The remote server has sent no longer supported packet (Server::PartUUIDs). allow_experimental_query_deduplication feature "
                "has been deprecated. Consider upgrading the remote server ({})",
                connections->dumpAddresses());
            break;
        case Protocol::Server::Data:
            /// `rows() > 0` is a data block. A header block has zero rows and is not data from
            /// the replica: skip it and keep reading. Returning that header from the first `read`
            /// would expose the schema earlier; that is left for later.
            if (!packet.block.empty() && (packet.block.rows() > 0))
            {
                got_data_from_replica = true;
                if (extension && extension->replica_info)
                    replica_has_processed_data.insert(extension->replica_info->number_of_current_replica);
                return ReadResult(adaptBlockStructure(packet.block, *header));
            }
            break;  /// If the block is empty - we will receive other packets before EndOfStream.

        case Protocol::Server::Exception:
            got_exception_from_replica = true;

            if (shouldIgnoreShardException(packet.exception->code()))
            {
                if (log)
                    LOG_ERROR(log,
                        "Ignoring exception from connection(s) {} due to `skip_unavailable_shards_mode` setting: {}",
                        connections->dumpAddresses(),
                        packet.exception->displayText());

                reportShardSkipped();

                /// A swarm read assigns files to this replica. Ignoring the exception and ending
                /// the stream would leave that replica marked running, so the unread-file check
                /// would never run and the query could succeed with those files unread.
                if (extension && extension->task_iterator && extension->task_iterator->supportRerunTask() && extension->replica_info)
                {
                    if (replica_has_processed_data.contains(extension->replica_info->number_of_current_replica))
                    {
                        /// Rows from this replica may already have reached the client. Rescheduling
                        /// would replay them, and skipping the replica can leave files unread.
                        packet.exception->rethrow();
                    }

                    finished = true;
                    extension->task_iterator->rescheduleTasksFromReplica(extension->replica_info->number_of_current_replica);
                    reportReplicaDone(true);
                    if (retry_pending)
                        return ReadResult(ReadResult::Type::Nothing);
                    return ReadResult(Block{});
                }

                /// The server terminated the query with this exception and will not send `EndOfStream`,
                /// so mark the executor finished to signal end of data.
                finished = true;
                return ReadResult(Block{});
            }

            packet.exception->rethrow();
            break;

        case Protocol::Server::EndOfStream:
            if (!connections->hasActiveConnections())
            {
                finished = true;
                reportReplicaDone(false);
                if (retry_pending)
                    return ReadResult(ReadResult::Type::Nothing);
                /// TODO: Replace with Type::Finished
                return ReadResult(Block{});
            }
            break;

        case Protocol::Server::Progress:
            /** We use the progress from a remote server.
              * We also include in ProcessList,
              * and we use it to check
              * constraints (for example, the minimum speed of query execution)
              * and quotas (for example, the number of lines to read).
              */
            if (progress_callback)
                progress_callback(packet.progress);
            break;

        case Protocol::Server::ProfileInfo:
            /// Use own (client-side) info about read bytes, it is more correct info than server-side one.
            if (profile_info_callback)
                profile_info_callback(packet.profile_info);
            break;

        case Protocol::Server::Totals:
            totals = packet.block;
            if (!totals.empty())
                totals = adaptBlockStructure(totals, *header);
            break;

        case Protocol::Server::Extremes:
            /// Extremes are two rows: the minimums and the maximums. Everything that takes them further
            /// (an output format, or a client of this server with its own output format) relies on it,
            /// so a block with another number of rows must not get past this point.
            if (!packet.block.empty() && packet.block.rows() != 2)
                throw Exception(
                    ErrorCodes::UNEXPECTED_PACKET_FROM_SERVER,
                    "Received extremes with {} rows instead of 2 from one of the following replicas: {}",
                    packet.block.rows(),
                    connections->dumpAddresses());

            extremes = packet.block;
            if (!extremes.empty())
                extremes = adaptBlockStructure(packet.block, *header);
            break;

        case Protocol::Server::Log:
            /// Pass logs from remote server to client
            if (auto log_queue = CurrentThread::getInternalTextLogsQueue())
                log_queue->pushBlock(std::move(packet.block));
            break;

        case Protocol::Server::ProfileEvents:
            /// Pass profile events from remote server to client
            if (auto profile_queue = CurrentThread::getInternalProfileEventsQueue())
                if (!profile_queue->emplace(std::move(packet.block)))
                    throw Exception(ErrorCodes::SYSTEM_ERROR, "Could not push into profile queue");
            break;

        case Protocol::Server::TimezoneUpdate:
            break;

        case Protocol::Server::ConnectionLost:
            if (extension && extension->task_iterator && extension->task_iterator->supportRerunTask() && extension->replica_info)
            {
                if (!replica_has_processed_data.contains(extension->replica_info->number_of_current_replica))
                {
                    finished = true;
                    extension->task_iterator->rescheduleTasksFromReplica(extension->replica_info->number_of_current_replica);
                    reportReplicaDone(true);
                    if (retry_pending)
                        return ReadResult(ReadResult::Type::Nothing);
                    return ReadResult(Block{});
                }
            }
            packet.exception->rethrow();
            break;

        default:
            got_unknown_packet_from_replica = true;
            throw Exception(
                ErrorCodes::UNKNOWN_PACKET_FROM_SERVER,
                "Unknown packet {} from one of the following replicas: {}",
                packet.type,
                connections->dumpAddresses());
    }

    return ReadResult(ReadResult::Type::Nothing);
}

void RemoteQueryExecutor::reportReplicaDone(bool lost)
{
    /// `readAsync` calls `processPacket` while holding `was_cancelled_mutex`, so this
    /// must not call `isCancelled`. A cancelled query drains without reporting, and an
    /// unfinished set of replicas does not run the unread-file check.
    if (replica_finish_reported)
        return;
    if (!extension || !extension->task_iterator || !extension->replica_info)
        return;

    /// Test-only pause before a successful finish is reported, so a loss on another
    /// replica can be processed first.
    if (!lost)
    {
        fiu_do_on(FailPoints::remote_query_executor_pause_before_replica_finish, {
            FailPointInjection::notifyPauseAndWaitForResume(FailPoints::remote_query_executor_pause_before_replica_finish);
        });
    }

    replica_finish_reported = true;
    unread_file_retry_active = false;
    /// Ownership is decided under the distributor lock. A later shared-flag check would let a
    /// second reader observe the same retry and fail the query when that retry is already claimed.
    const bool should_retry = extension->task_iterator->replicaDone(
        extension->replica_info->number_of_current_replica, lost);

    /// Test-only pause after the finish report, so two readers can both reach this point.
    fiu_do_on(FailPoints::remote_query_executor_pause_after_replica_report, {
        FailPointInjection::notifyPauseAndWaitForResume(FailPoints::remote_query_executor_pause_after_replica_report);
    });

    if (should_retry)
    {
        finished = false;
        retry_pending = true;
    }
}

bool RemoteQueryExecutor::restartRetrySubquery()
{
    if (!extension || !extension->task_iterator || !extension->replica_info || !extension->replica_endpoints)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Cannot retry unread cluster files without replica endpoints");

    while (true)
    {
        {
            LockAndBlocker lock(was_cancelled_mutex);
            if (was_cancelled)
                return false;
        }

        auto retry_replica = extension->task_iterator->claimRetryReplica();
        if (!retry_replica)
            throw Exception(
                ErrorCodes::LOGICAL_ERROR,
                "Unread cluster files remain, but no replica was claimed for the retry");

        /// Test-only pause after the retry replica is claimed and before the reconnect.
        fiu_do_on(FailPoints::remote_query_executor_pause_after_retry_claim, {
            FailPointInjection::notifyPauseAndWaitForResume(FailPoints::remote_query_executor_pause_after_retry_claim);
        });

        auto abandon_claimed_replica = [&]()
        {
            /// Throws if unread files remain and no replica can take them.
            return extension->task_iterator->abandonRetryReplica(*retry_replica);
        };

        if (*retry_replica >= extension->replica_endpoints->endpoints.size()
            || !extension->replica_endpoints->endpoints[*retry_replica].pool)
        {
            if (!abandon_claimed_replica())
                return false;
            continue;
        }

        const auto & endpoint = extension->replica_endpoints->endpoints[*retry_replica];

        /// `cancel` uses `read_context`, `connections`, `sent_query`, and `finished` under
        /// `was_cancelled_mutex`. `reportReplicaDone` has already cleared `finished`, so a
        /// concurrent cancel can reach those objects. Replace them under the same mutex, and
        /// destroy the previous ones only after the mutex is released: their destructors can
        /// wait for the async reader, and that reader may need this mutex.
        std::unique_ptr<ReadContext> old_read_context;
        std::unique_ptr<IConnections> old_connections;
        {
            LockAndBlocker lock(was_cancelled_mutex);
            if (was_cancelled)
                return false;

            extension->replica_info->number_of_current_replica = *retry_replica;
            old_read_context = std::move(read_context);
            old_connections = std::move(connections);
#if defined(OS_LINUX) || defined(OS_DARWIN)
            packet_in_progress = false;
#endif
            sent_query = false;
            finished = false;
            established = false;
            replica_finish_reported = false;
            got_data_from_replica = false;
            got_exception_from_replica = false;
            replica_has_processed_data.clear();
            retry_pending = false;
            unread_file_retry_active = false;

            create_connections = [this, pool = endpoint.pool, is_local = endpoint.is_local](AsyncCallback)
            {
                auto connection_entries = ClusterReplicaEndpoints::getOneConnection(pool, *context, is_local);
                auto res = std::make_unique<MultiplexedConnections>(std::move(connection_entries), context, nullptr);
                if (extension && extension->replica_info)
                    res->setReplicaInfo(*extension->replica_info);
                return res;
            };
        }

        old_read_context.reset();
        old_connections.reset();

        bool retry_send_failed = false;
        try
        {
            sendRetryQuery();
        }
        catch (const Exception & e)
        {
            /// A dead retry replica must not fail the query while another finished replica
            /// can still read the unread files. Errors that are not a transport failure stay fatal.
            if (e.code() != ErrorCodes::NETWORK_ERROR
                && e.code() != ErrorCodes::ATTEMPT_TO_READ_AFTER_EOF
                && e.code() != ErrorCodes::SOCKET_TIMEOUT
                && e.code() != ErrorCodes::CANNOT_WRITE_TO_SOCKET
                && e.code() != ErrorCodes::ALL_CONNECTION_TRIES_FAILED)
                throw;

            LOG_INFO(log, "Failed to send the retry query to replica {}: {}", *retry_replica, e.message());
            retry_send_failed = true;
        }

        if (retry_send_failed)
        {
            {
                LockAndBlocker lock(was_cancelled_mutex);
                if (connections)
                {
                    try
                    {
                        connections->disconnect();
                    }
                    catch (...)
                    {
                        tryLogCurrentException(log);
                    }
                }
                established = false;
                sent_query = false;
                /// Keep the executor unfinished while another retry can still start.
                /// `cancelUnlocked` ignores cancellation once `finished` is set, and
                /// `ISource::cancel` runs `onCancel` only once.
                if (was_cancelled)
                    return false;
            }

            /// Test-only pause after a retry send failed and before the next candidate.
            fiu_do_on(FailPoints::remote_query_executor_pause_after_retry_send_failure, {
                FailPointInjection::notifyPauseAndWaitForResume(FailPoints::remote_query_executor_pause_after_retry_send_failure);
            });

            {
                LockAndBlocker lock(was_cancelled_mutex);
                if (was_cancelled)
                    return false;
            }

            /// The remote may have started and taken a file before the send failed.
            /// Return those files before this replica is abandoned.
            extension->task_iterator->rescheduleTasksFromReplica(*retry_replica);
            if (!abandon_claimed_replica())
                return false;
            continue;
        }

        bool retry_sent = false;
        {
            LockAndBlocker lock(was_cancelled_mutex);
            if (was_cancelled)
                return false;
            retry_sent = connections && connections->size() > 0 && sent_query && !finished;
            if (retry_sent)
                unread_file_retry_active = true;
        }

        if (retry_sent)
        {
            LOG_INFO(log, "Started a new secondary query on replica {} to read unread cluster files", *retry_replica);
            return true;
        }

        if (!abandon_claimed_replica())
            return false;
    }
}

void RemoteQueryExecutor::processReadTaskRequest()
{
    /// A ReadTaskRequest arrives only from a worker running a cluster table function or object storage
    /// source with distributed reads. Serving it needs a task iterator, which only the legitimate
    /// dispatch paths install; its absence means the source was reached through an outer distribution.
    if (!extension)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "A cluster table function (s3Cluster, urlCluster, fileCluster, ...) cannot be nested inside "
            "another distributed query");

    if (!extension->task_iterator)
    {
        if (extension->parallel_reading_coordinator)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "A cluster table function or object storage cluster source cannot use distributed "
                "processing inside a query that runs with parallel replicas");

        throw Exception(
            ErrorCodes::LOGICAL_ERROR,
            "Received a cluster function read task request, but the query executor has neither a task "
            "iterator nor a parallel replicas coordinator");
    }

    if (!extension->replica_info)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Replica info is not initialized");

    ProfileEvents::increment(ProfileEvents::ReadTaskRequestsReceived);

    auto response = (*extension->task_iterator)(
        extension->replica_info->number_of_current_replica,
        connections->getServerAntalyaProtocolVersion());
    /// Park after the task is chosen and before the response is written. The worker is
    /// waiting on this connection, so a kill here fails on send rather than receive.
    fiu_do_on(FailPoints::cluster_function_read_task_response_send_pause, {
        FailPointInjection::notifyPauseAndWaitForResume(FailPoints::cluster_function_read_task_response_send_pause);
    });
    connections->sendClusterFunctionReadTaskResponse(*response);
}

void RemoteQueryExecutor::processMergeTreeReadTaskRequest(ParallelReadRequest request)
{
    if (!extension || !extension->parallel_reading_coordinator)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Coordinator for parallel reading from replicas is not initialized");

    ProfileEvents::increment(ProfileEvents::MergeTreeReadTaskRequestsReceived);
    auto response = extension->parallel_reading_coordinator->handleRequest(std::move(request));
    connections->sendMergeTreeReadTaskResponse(response);
}

void RemoteQueryExecutor::processMergeTreeInitialReadAnnouncement(InitialAllRangesAnnouncement announcement)
{
    if (!extension || !extension->parallel_reading_coordinator)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Coordinator for parallel reading from replicas is not initialized");

    /// Followers only block on the response when they actually need it (in-order modes pin
    /// per-split parts via the response). In `Default` mode the caller discards the response,
    /// so the round-trip would be pure overhead — skip it on both sides.
    const bool send_response = announcement.mode != CoordinationMode::Default;

    auto response = extension->parallel_reading_coordinator->handleInitialAllRangesAnnouncement(std::move(announcement));
    if (send_response)
        connections->sendMergeTreeAllRangesAnnouncementResponse(response);
}

void RemoteQueryExecutor::finish()
{
    LockAndBlocker guard(was_cancelled_mutex);

    /** If one of:
      * - nothing started to do;
      * - received all packets before EndOfStream;
      * - received exception from one replica;
      * - received an unknown packet from one replica;
      * then you do not need to read anything.
      */
    if (!isQueryPending() || hasThrownException() || was_cancelled)
    {
        /// If the query was never sent there is nothing to drain, but we must still mark the
        /// executor as finished. Otherwise a RemoteSource whose output is closed before it sends
        /// its query (e.g. an empty-build ANY INNER JOIN that short-circuits the probe side) keeps
        /// re-entering its drain path via prepare()/work() and spins forever, because isFinished()
        /// never becomes true.
        if (!sent_query)
        {
            /// Also mark the executor cancelled, not just finished. `RemoteSource::work()` may
            /// already be queued for execution (its `prepare()` ran before the output port was
            /// closed), and both `sendQuery` and `sendQueryAsync` gate only on `was_cancelled` -
            /// never on `finished`. Without this the query is still sent after we declared the
            /// executor finished, and nothing releases it afterwards: `finish()` returns early
            /// from here on, and the destructor's `isQueryPending()` is false because `finished`
            /// is set, so the connection is returned to the pool without a `Cancel` packet and
            /// without a disconnect. A parallel-replicas follower is then left blocked in
            /// `receivePartitionMergeTreeReadTaskResponse` for the whole `receive_timeout`,
            /// holding the table's shared lock and stalling a subsequent `DROP TABLE` (#109265).
            was_cancelled = true;
            finished = true;
        }
        else if (was_cancelled && !finished && connections)
        {
            /// The query was already cancelled (e.g. concurrently from the pipeline) but its
            /// connections may still hold undelivered packets - the server keeps sending the data,
            /// `ProfileInfo` and `EndOfStream` that were produced before it observed the cancel.
            /// We do not drain them here after cancellation, because the read side may already be
            /// torn down and reading from it could throw or crash (see #95466). But such connections
            /// must not be returned to the connection pool in this out-of-sync state - otherwise the
            /// next user of the connection would read a stale packet during establishment, failing
            /// with "Unexpected packet from server (expected TablesStatusResponse, got ProfileInfo)"
            /// (see #93018). So disconnect them, forcing a clean reconnect on reuse. This mirrors the
            /// cleanup done in the destructor, but performs it eagerly so it cannot be skipped if
            /// `finished` later becomes true through another path.
            connections->disconnect();
            finished = true;
        }
        return;
    }

    /// To make sure finish is only called once
    SCOPE_EXIT({ finished = true; });

    /** If you have not read all the data yet, but they are no longer needed.
      * This may be due to the fact that the data is sufficient (for example, when using LIMIT).
      */

    /// Send the request to abort the execution of the request, if not already sent.
    tryCancel("Cancelling query because enough data has been read");

    /// If connections weren't created yet, query wasn't sent or was already finished, nothing to do.
    if (!connections || !sent_query || finished)
        return;

    /// Get the remaining packets so that there is no out of sync in the connections to the replicas.
    /// We do this manually instead of calling drain() because we want to process Log, ProfileEvents and Progress
    /// packets that had been sent before the connection is fully finished in order to have final statistics of what
    /// was executed in the remote queries
    while (connections->hasActiveConnections() && !finished)
    {
        Packet packet = connections->receivePacket();

        switch (packet.type)
        {
            case Protocol::Server::EndOfStream:
                finished = true;
                break;

            case Protocol::Server::Exception:
                got_exception_from_replica = true;

                if (shouldIgnoreShardException(packet.exception->code()))
                {
                    if (log)
                        LOG_ERROR(log,
                            "Ignoring exception from connection(s) {} due to `skip_unavailable_shards_mode` setting: {}",
                            connections->dumpAddresses(),
                            packet.exception->displayText());

                    reportShardSkipped();

                    /// Stop draining: the server terminated the query with this exception.
                    finished = true;
                    break;
                }

                packet.exception->rethrow();
                break;

            case Protocol::Server::Log:
                /// Pass logs from remote server to client
                if (auto log_queue = CurrentThread::getInternalTextLogsQueue())
                    log_queue->pushBlock(std::move(packet.block));
                break;

            case Protocol::Server::ProfileEvents:
                /// Pass profile events from remote server to client
                if (auto profile_queue = CurrentThread::getInternalProfileEventsQueue())
                    if (!profile_queue->emplace(std::move(packet.block)))
                        throw Exception(ErrorCodes::SYSTEM_ERROR, "Could not push into profile queue");
                break;

            case Protocol::Server::ProfileInfo:
                /// Use own (client-side) info about read bytes, it is more correct info than server-side one.
                if (profile_info_callback)
                    profile_info_callback(packet.profile_info);
                break;

            case Protocol::Server::Progress:
                if (progress_callback)
                    progress_callback(packet.progress);
                break;

            default:
                break;
        }
    }

    /// Reached only with this executor's own reader parked above, i.e. with its connections
    /// cancelled and fully drained - the state that reader will observe when it wakes.
    if (in_receive_packet_window)
        FailPointInjection::pauseFailPoint(FailPoints::remote_query_executor_finish_drain_pause);
}

void RemoteQueryExecutor::cancel()
{
    LockAndBlocker guard(was_cancelled_mutex);
    cancelUnlocked();
}

void RemoteQueryExecutor::cancelUnlocked()
{
    {
        LockAndBlocker lock(external_tables_mutex);

        /// Stop sending external data.
        for (auto & vec : external_tables_data)
            for (auto & elem : vec)
                elem->is_cancelled = true;
    }

    if (finished || hasThrownException())
        return;

    tryCancel("Cancelling query");
}

void RemoteQueryExecutor::sendScalars()
{
    connections->sendScalarsData(scalars);
}

void RemoteQueryExecutor::sendExternalTables()
{
    size_t count = connections->size();

    {
        std::lock_guard lock(external_tables_mutex);

        external_tables_data.clear();
        external_tables_data.reserve(count);

        StreamLocalLimits limits;
        const auto & settings = context->getSettingsRef();
        limits.mode = LimitsMode::LIMITS_TOTAL;
        limits.speed_limits.max_execution_time = settings[Setting::max_execution_time];
        limits.timeout_overflow_mode = settings[Setting::timeout_overflow_mode];
        limits.speed_limits.max_estimated_execution_time = settings[Setting::max_estimated_execution_time];

        for (size_t i = 0; i < count; ++i)
        {
            ExternalTablesData res;
            for (const auto & table : external_tables)
            {
                StoragePtr cur = table.second;
                /// Send only temporary tables with StorageMemory
                auto storage_memory = std::dynamic_pointer_cast<StorageMemory>(cur);
                if (!storage_memory)
                    continue;

                /// Skip sending Materialized CTEs when they are not built.
                /// It is required to be able CTE materialization plan with parallel replicas (avoiding
                /// circular dependency between CTE materialization and parallel replicas external tables.
                auto materialized_cte = storage_memory->getMaterializedCTE();
                if (materialized_cte != nullptr && !materialized_cte->isBuilt())
                {
                    LOG_DEBUG(log, "Skipping sending CTE '{}' because it has not been materialized yet", materialized_cte->cte_name);
                    continue;
                }

                auto data = std::make_unique<ExternalTableData>();
                data->table_name = table.first;
                data->creating_pipe_callback = [cur, limits, my_context = this->context]()
                {
                    SelectQueryInfo query_info;
                    auto metadata_snapshot = cur->getInMemoryMetadataPtr(my_context, false);
                    auto storage_snapshot = cur->getStorageSnapshot(metadata_snapshot, my_context);
                    QueryProcessingStage::Enum read_from_table_stage = cur->getQueryProcessingStage(
                        my_context, QueryProcessingStage::Complete, storage_snapshot, query_info);

                    QueryPlan plan;
                    cur->read(
                        plan,
                        metadata_snapshot->getColumns().getNamesOfPhysical(),
                        storage_snapshot, query_info, my_context,
                        read_from_table_stage, DEFAULT_BLOCK_SIZE, 1);

                    auto builder = plan.buildQueryPipeline(QueryPlanOptimizationSettings(my_context), BuildQueryPipelineSettings(my_context));

                    /// The receiver accepts only the default serialization, while a table that is not filled
                    /// through the insert chain (a materialized CTE) keeps `Sparse` columns.
                    builder->addSimpleTransform([](const SharedHeader & table_header) { return std::make_shared<MaterializingTransform>(table_header); });

                    builder->resize(1);
                    builder->addTransform(std::make_shared<LimitsCheckingTransform>(builder->getSharedHeader(), limits));

                    return builder;
                };

                data->pipe = data->creating_pipe_callback();
                res.emplace_back(std::move(data));
            }
            external_tables_data.push_back(std::move(res));
        }
    }

    connections->sendExternalTablesData(external_tables_data);
}

void RemoteQueryExecutor::tryCancel(const char * reason)
{
    if (was_cancelled)
        return;

    was_cancelled = true;

    if (read_context)
        read_context->cancel();

    /// Query could be cancelled during connection creation, query sending or data receiving.
    /// We should send cancel request if connections were already created, query were sent
    /// and remote query is not finished.
    if (connections && sent_query && !finished)
    {
        connections->sendCancel();
        LOG_TRACE(log, "({}) {}", connections->dumpAddresses(), reason);
    }
}

bool RemoteQueryExecutor::isQueryPending() const
{
    return (sent_query || read_context) && !finished;
}

bool RemoteQueryExecutor::hasThrownException() const
{
    return got_exception_from_replica || got_unknown_packet_from_replica;
}

bool RemoteQueryExecutor::shouldIgnoreShardException(int exception_code) const
{
    if (!skip_unavailable_shards)
        return false;

    /// Never silence `LOGICAL_ERROR` as a shard skip, in any mode: it denotes a programming error
    /// rather than an expected shard failure, so hiding it would mask real bugs (same as for INSERTs).
    if (exception_code == ErrorCodes::LOGICAL_ERROR)
        return false;

    switch (skip_unavailable_shards_mode)
    {
        case SkipUnavailableShardsMode::UNAVAILABLE:
            /// Connection-related failures are skipped while establishing the connection, not here,
            /// so at this point (a server `Exception` packet) this mode ignores nothing.
            return false;
        case SkipUnavailableShardsMode::UNAVAILABLE_OR_TABLE_MISSING:
            return exception_code == ErrorCodes::UNKNOWN_TABLE || exception_code == ErrorCodes::UNKNOWN_DATABASE;
        case SkipUnavailableShardsMode::UNAVAILABLE_OR_EXCEPTION_BEFORE_PROCESSING:
            /// Ignore only an exception that arrived before the shard returned any data; once some data
            /// was returned, an exception means partial results and must not be silently accepted.
            return !got_data_from_replica;
    }
}

void RemoteQueryExecutor::setProgressCallback(ProgressCallback callback)
{
    LockAndBlocker guard(was_cancelled_mutex);
    progress_callback = std::move(callback);

    if (extension && extension->parallel_reading_coordinator)
        extension->parallel_reading_coordinator->setProgressCallback(progress_callback);
}

void RemoteQueryExecutor::setProfileInfoCallback(ProfileInfoCallback callback)
{
    LockAndBlocker guard(was_cancelled_mutex);
    profile_info_callback = std::move(callback);
}

bool RemoteQueryExecutor::skipUnavailableShards() const
{
    return context->getSettingsRef()[Setting::skip_unavailable_shards];
}

bool RemoteQueryExecutor::needToSkipUnavailableShard()
{
    if (context->getSettingsRef()[Setting::skip_unavailable_shards] && (0 == connections->size()))
    {
        reportShardSkipped();
        return true;
    }
    return false;
}

void RemoteQueryExecutor::reportShardSkipped()
{
    if (shard_skip_reported)
        return;
    shard_skip_reported = true;

    ProfileEvents::increment(ProfileEvents::DistributedShardsSkipped);

    /// Throws `TOO_MANY_UNAVAILABLE_SHARDS` if the configured `max_skip_unavailable_shards_num` /
    /// `max_skip_unavailable_shards_ratio` limits are exceeded, so the safety bounds apply to every
    /// silently skipped shard regardless of why it was skipped (no connections or an ignored exception).
    if (unavailable_shard_tracker)
        unavailable_shard_tracker->onShardSkipped();
}

bool RemoteQueryExecutor::processParallelReplicaPacketIfAny()
{
#if defined(OS_LINUX) || defined(OS_DARWIN)

    if (!read_context->readPacketTypeSeparately())
        return false;

    OpenTelemetry::SpanHolder span_holder{"RemoteQueryExecutor::processParallelReplicaPacketIfAny"};

    LockAndBlocker lock(was_cancelled_mutex);
    if (was_cancelled)
        return false;

    // try to read packet type if hasn't read it yet
    if (!read_context->hasReadTillPacketType() && !read_context->read())
        return false;

    packet_in_progress = true;

    const auto packet_type = read_context->getPacketType();
    if (packet_type == Protocol::Server::MergeTreeReadTaskRequest || packet_type == Protocol::Server::MergeTreeAllRangesAnnouncement)
    {
        // try to read packet if hasn't read it yet
        if (!read_context->hasReadPacket() && !read_context->read())
            return false;

        packet_in_progress = false;
        processPacket(read_context->getPacket());
        return true;
    }

#endif

    return false;
}
}
