#pragma once

#include <Client/ConnectionPool.h>
#include <Client/IConnections.h>
#include <Client/ConnectionPoolWithFailover.h>
#include <Common/UniqueLock.h>
#include <Core/SettingsEnums.h>
#include <Core/UUID.h>
#include <Interpreters/ClientInfo.h>
#include <Storages/IStorage_fwd.h>
#include <Interpreters/StorageID.h>
#include <sys/types.h>
#include <atomic>
#include <optional>
#include <vector>


namespace DB
{

class Context;

struct UnavailableShardTracker;
using UnavailableShardTrackerPtr = std::shared_ptr<UnavailableShardTracker>;

class IThrottler;
using ThrottlerPtr = std::shared_ptr<IThrottler>;

struct Progress;
using ProgressCallback = std::function<void(const Progress & progress)>;

struct ProfileInfo;
using ProfileInfoCallback = std::function<void(const ProfileInfo & info)>;

struct ClusterFunctionReadTaskResponse;
using ClusterFunctionReadTaskResponsePtr = std::shared_ptr<ClusterFunctionReadTaskResponse>;

class RemoteQueryExecutorReadContext;

class ParallelReplicasReadingCoordinator;

namespace ErrorCodes
{
    extern const int NOT_IMPLEMENTED;
};

class TaskIterator
{
public:
    virtual ~TaskIterator() = default;
    virtual bool supportRerunTask() const { return false; }
    virtual void rescheduleTasksFromReplica(size_t /* number_of_current_replica */)
    {
        throw Exception(ErrorCodes::NOT_IMPLEMENTED, "Method rescheduleTasksFromReplica is not implemented");
    }
    /// Replicas that actually received a remote query. Called once, before those queries start.
    virtual void setExpectedReplicas(size_t /* replica_count */) {}
    /// A replica finished its secondary query. Returns true only for the reader that owns the retry.
    virtual bool replicaFinished(size_t /* number_of_current_replica */) { return false; }
    /// A replica was lost before it returned any data. Its files were already rescheduled.
    /// Returns true only for the reader that owns the retry.
    virtual bool replicaLost(size_t /* number_of_current_replica */) { return false; }
    /// True when no replica is still reading and unread files can be sent to a finished replica.
    virtual bool retryRequested() const { return false; }
    /// Replica number whose node should run the next secondary query. Empty when no candidate remains.
    virtual std::optional<size_t> claimRetryReplica() { return std::nullopt; }
    /// The claimed replica connected or read nothing. It is not tried again until some replica takes a file.
    virtual void abandonRetryReplica(size_t /* number_of_current_replica */) {}
    virtual ClusterFunctionReadTaskResponsePtr operator()(size_t number_of_current_replica, UInt64 /*antalya_protocol_version*/) const = 0;
};

/// Connection pools of the replicas that took part in a cluster read, indexed by replica number.
struct ClusterReplicaEndpoints
{
    struct Endpoint
    {
        ConnectionPoolWithFailoverPtr pool;
        bool is_local = false;
    };

    std::vector<Endpoint> endpoints;

    /// Take one pooled connection for a cluster replica, skipping an unavailable endpoint.
    /// A remote replica is pinged before the pooled connection is used. The local replica is not:
    /// pinging it cannot discover a dead peer.
    static std::vector<IConnectionPool::Entry> getOneConnection(
        const ConnectionPoolWithFailoverPtr & pool,
        const Context & context,
        bool is_local);
};

/// This class allows one to launch queries on remote replicas of one shard and get results
class RemoteQueryExecutor
{
public:
    using ReadContext = RemoteQueryExecutorReadContext;

    /// To avoid deadlock in case of OOM and timeout in CancellationChecker
    using LockAndBlocker = LockAndOverCommitTrackerBlocker<std::lock_guard, std::mutex>;

    /// We can provide additional logic for RemoteQueryExecutor
    /// For example for s3Cluster table function we provide an Iterator over tasks to do.
    /// Nodes involved into the query send request for a new task and we answer them using this object.
    /// In case of parallel reading from replicas we provide a Coordinator object
    /// Every replica will tell us about parts and mark ranges it wants to read and coordinator will
    /// decide whether to deny or to accept that request.
    struct Extension
    {
        std::shared_ptr<TaskIterator> task_iterator = nullptr;
        std::shared_ptr<ParallelReplicasReadingCoordinator> parallel_reading_coordinator = nullptr;
        std::optional<IConnections::ReplicaInfo> replica_info = {};
        std::shared_ptr<ClusterReplicaEndpoints> replica_endpoints = nullptr;
    };

    /// Takes a connection pool for a node (not cluster)
    RemoteQueryExecutor(
        ConnectionPoolPtr pool,
        const String & query_,
        SharedHeader header_,
        ContextPtr context_,
        ThrottlerPtr throttler = nullptr,
        const Scalars & scalars_ = Scalars(),
        const Tables & external_tables_ = Tables(),
        QueryProcessingStage::Enum stage_ = QueryProcessingStage::Complete,
        std::optional<Extension> extension_ = std::nullopt,
        ConnectionPoolWithFailoverPtr connection_pool_with_failover_ = nullptr,
        std::shared_ptr<const QueryPlan> query_plan_ = nullptr);

    /// Takes already set connection.
    RemoteQueryExecutor(
        Connection & connection,
        const String & query_,
        SharedHeader header_,
        ContextPtr context_,
        ThrottlerPtr throttler_ = nullptr,
        const Scalars & scalars_ = Scalars(),
        const Tables & external_tables_ = Tables(),
        QueryProcessingStage::Enum stage_ = QueryProcessingStage::Complete,

        std::optional<Extension> extension_ = std::nullopt);

    /// Accepts several connections already taken from pool.
    /// The optional `pool` parameter keeps the connection pool alive while entries are in use,
    /// preventing use-after-free when the pool would otherwise be destroyed before the entries.
    RemoteQueryExecutor(
        ConnectionPoolEntries && connections_,
        const String & query_,
        SharedHeader header_,
        ContextPtr context_,
        const ThrottlerPtr & throttler = nullptr,
        const Scalars & scalars_ = Scalars(),
        const Tables & external_tables_ = Tables(),
        QueryProcessingStage::Enum stage_ = QueryProcessingStage::Complete,
        std::shared_ptr<const QueryPlan> query_plan_ = nullptr,
        std::optional<Extension> extension_ = std::nullopt,
        ConnectionPoolWithFailoverPtr pool = nullptr);

    /// Takes a pool and gets one or several connections from it.
    RemoteQueryExecutor(
        const ConnectionPoolWithFailoverPtr & pool,
        const String & query_,
        SharedHeader header_,
        ContextPtr context_,
        const ThrottlerPtr & throttler = nullptr,
        const Scalars & scalars_ = Scalars(),
        const Tables & external_tables_ = Tables(),
        QueryProcessingStage::Enum stage_ = QueryProcessingStage::Complete,
        std::shared_ptr<const QueryPlan> query_plan_ = nullptr,
        std::optional<Extension> extension_ = std::nullopt,
        GetPriorityForLoadBalancing::Func priority_func = {});

    ~RemoteQueryExecutor();

    /// Create connection and send query, external tables and scalars.
    ///
    /// @param query_kind - kind of query, usually it is SECONDARY_QUERY,
    ///                     since this is the queries between servers
    ///                     (for which this code was written in general).
    ///                     But clickhouse-benchmark uses the same code,
    ///                     and it should pass INITIAL_QUERY.
    void sendQuery(ClientInfo::QueryKind query_kind = ClientInfo::QueryKind::SECONDARY_QUERY, AsyncCallback async_callback = {});
    void sendQueryUnlocked(
        ClientInfo::QueryKind query_kind = ClientInfo::QueryKind::SECONDARY_QUERY,
        AsyncCallback async_callback = {},
        bool cancel_when_shard_unavailable = true) TSA_REQUIRES(was_cancelled_mutex);

    /// Stage used when a remote replica is too old to receive the query plan and the executor sends SQL instead.
    void setQueryPlanFallbackStage(QueryProcessingStage::Enum stage_) { query_plan_fallback_stage = stage_; }

    int sendQueryAsync();

    struct ReadResult
    {
        enum class Type : uint8_t
        {
            Data,
            ParallelReplicasToken,
            FileDescriptor,
            Finished,
            Nothing
        };

        explicit ReadResult(Block block_)
            : type(Type::Data)
            , block(std::move(block_))
        {}

        explicit ReadResult(int fd_)
            : type(Type::FileDescriptor)
            , fd(fd_)
        {}

        explicit ReadResult(Type type_)
            : type(type_)
        {
            chassert(type != Type::Data && type != Type::FileDescriptor);
        }

        Type getType() const { return type; }

        Block getBlock()
        {
            chassert(type == Type::Data);
            return std::move(block);
        }

        int getFileDescriptor() const
        {
            chassert(type == Type::FileDescriptor);
            return fd;
        }

        const Type type;
        Block block;
        const int fd{-1};
    };

    /// Read next block of data. Returns empty block if query is finished.
    Block readBlock();

    ReadResult read();

    /// Async variant of read. Returns ready block or file descriptor which may be used for polling.
    ReadResult readAsync();

    /// Receive all remain packets and finish query.
    /// It should be cancelled after read returned empty block.
    void finish();

    /// Cancel query execution. Sends Cancel packet and ignore others.
    /// This method may be called from separate thread.
    void cancel();

    /// Get totals and extremes if any.
    Block getTotals() { return std::move(totals); }
    Block getExtremes() { return std::move(extremes); }

    /// Set callback for progress. It will be called on Progress packet.
    void setProgressCallback(ProgressCallback callback);

    /// Set callback for profile info. It will be called on ProfileInfo packet.
    void setProfileInfoCallback(ProfileInfoCallback callback);

    /// Set the query_id. For now, used by performance test to later find the query
    /// in the server query_log. Must be called before sending the query to the server.
    void setQueryId(const std::string& query_id_) { chassert(!sent_query); query_id = query_id_; }

    /// Specify how we allocate connections on a shard.
    void setPoolMode(PoolMode pool_mode_) { pool_mode = pool_mode_; }

    void setMainTable(StorageID main_table_) { main_table = std::move(main_table_); }

    void setLogger(LoggerPtr logger) { log = logger; }

    void setUnavailableShardTracker(UnavailableShardTrackerPtr tracker) { unavailable_shard_tracker = std::move(tracker); }

    void setDistributedFanout(size_t total_connections) { distributed_fanout = total_connections; }

    void setRemoteFunction(bool is_remote_function_ = true) { is_remote_function = is_remote_function_; }

    void setShardCount(UInt32 shard_count_) { shard_count = shard_count_; }

    const Block & getHeader() const { return *header; }
    const SharedHeader & getSharedHeader() const { return header; }

    IConnections & getConnections() { return *connections; }

    bool skipUnavailableShards() const;

    bool needToSkipUnavailableShard();

    /// Reports a skipped shard to `unavailable_shard_tracker` (if any), enforcing the
    /// `max_skip_unavailable_shards_num` / `max_skip_unavailable_shards_ratio` limits.
    /// Throws `TOO_MANY_UNAVAILABLE_SHARDS` once the limits are exceeded.
    void reportShardSkipped();

    bool isReplicaUnavailable() const { return extension && extension->parallel_reading_coordinator && connections->size() == 0; }

    /// return true if parallel replica packet was processed
    bool processParallelReplicaPacketIfAny();

    bool isFinished() const { return finished; }

    bool isCancelled() const { LockAndBlocker lock(was_cancelled_mutex); return was_cancelled; }

    /// Swarm cluster reads can append a second subquery to this executor after the first one ends.
    bool canRetryUnreadTasks() const { return extension && extension->task_iterator && extension->task_iterator->supportRerunTask(); }

private:
    RemoteQueryExecutor(
        const String & query_,
        SharedHeader header_,
        ContextPtr context_,
        const Scalars & scalars_,
        const Tables & external_tables_,
        QueryProcessingStage::Enum stage_,
        std::shared_ptr<const QueryPlan> query_plan_,
        std::optional<Extension> extension_,
        GetPriorityForLoadBalancing::Func priority_func = {});

    SharedHeader header;
    Block totals;
    Block extremes;

    std::function<std::unique_ptr<IConnections>(AsyncCallback)> create_connections;
    std::unique_ptr<IConnections> connections;
    std::unique_ptr<ReadContext> read_context;

    const String query;
    std::shared_ptr<const QueryPlan> query_plan;
    String query_id;
    ContextPtr context;

    ProgressCallback progress_callback;
    ProfileInfoCallback profile_info_callback;

    /// Scalars needed to be sent to remote servers
    Scalars scalars;
    /// Temporary tables needed to be sent to remote servers
    Tables external_tables;
    QueryProcessingStage::Enum stage;
    QueryProcessingStage::Enum query_plan_fallback_stage = QueryProcessingStage::Complete;

    std::optional<Extension> extension;
    /// Initiator identifier for distributed task processing
    std::shared_ptr<TaskIterator> task_iterator;

    /// Streams for reading from temporary tables and following sending of data
    /// to remote servers for GLOBAL-subqueries
    std::vector<ExternalTablesData> external_tables_data; // STYLE_CHECK_ALLOW_STD_CONTAINERS
    std::mutex external_tables_mutex;

    /// Connections to replicas are established, but no queries are sent yet
    bool established = false;

    /// Query is sent (used before getting first block)
    bool sent_query { false };

    /** All data from all replicas are received, before EndOfStream packet.
      * To prevent desynchronization, if not all data is read before object
      * destruction, it's required to send cancel query request to replicas and
      * read all packets before EndOfStream
      */
    bool finished = false;
    bool replica_finish_reported = false;
    /// Set when this executor must open a new secondary query for unread files.
    bool retry_pending = false;
    /// True after a retry subquery has been sent and before that subquery finishes or is lost.
    bool unread_file_retry_active = false;

    /** Test-only. True only while this executor's reading thread is parked at the
      * `remote_query_executor_receive_packet_pause` failpoint, so that the drain pause in
      * `finish` cannot be satisfied by a sibling shard. False unless the failpoints are enabled.
      */
    std::atomic_bool in_receive_packet_window = false;

    /** Cancel query request was sent to all replicas because data is not needed anymore
      * This behaviour may occur when:
      * - data size is already satisfactory (when using LIMIT, for example)
      * - an exception was thrown from client side
      */
    mutable std::mutex was_cancelled_mutex;
    bool was_cancelled TSA_GUARDED_BY(was_cancelled_mutex) = false;

    /** An exception from replica was received. No need in receiving more packets or
      * requesting to cancel query execution
      */
    bool got_exception_from_replica = false;

    /** Whether the shard has already returned any data block with rows.
      * Used by `skip_unavailable_shards_mode = unavailable_or_exception_before_processing`
      * to decide whether an exception arrived before the shard started returning results.
      */
    bool got_data_from_replica = false;

    /// Cached `skip_unavailable_shards` settings, read once at construction time.
    const bool skip_unavailable_shards;
    const SkipUnavailableShardsMode skip_unavailable_shards_mode;

    /** Returns true if an exception packet received from the shard should be silently
      * ignored according to `skip_unavailable_shards` and `skip_unavailable_shards_mode`.
      */
    bool shouldIgnoreShardException(int exception_code) const;

    /** Unknown packet was received from replica. No need in receiving more packets or
      * requesting to cancel query execution
      */
    bool got_unknown_packet_from_replica = false;

#if defined(OS_LINUX) || defined(OS_DARWIN)
    bool packet_in_progress = false;
#endif

    bool is_remote_function = false;
    UInt32 shard_count = 0;

    PoolMode pool_mode = PoolMode::GET_MANY;
    StorageID main_table = StorageID::createEmpty();

    LoggerPtr log = getLogger("RemoteQueryExecutor");

    UnavailableShardTrackerPtr unavailable_shard_tracker;
    bool shard_skip_reported = false;

    /// Total number of remote connections across all shards, used to scale interactive_delay.
    size_t distributed_fanout = 0;

    GetPriorityForLoadBalancing::Func priority_func;

    const bool read_packet_type_separately = false;

    std::unordered_set<size_t> replica_has_processed_data;

    /// Send all scalars to remote servers
    void sendScalars();

    /// Send all temporary tables to remote servers
    void sendExternalTables();

    void processReadTaskRequest();

    void processMergeTreeReadTaskRequest(ParallelReadRequest request);
    void processMergeTreeInitialReadAnnouncement(InitialAllRangesAnnouncement announcement);

    /// If wasn't sent yet, send request to cancel all connections to replicas
    void cancelUnlocked() TSA_REQUIRES(was_cancelled_mutex);
    void tryCancel(const char * reason) TSA_REQUIRES(was_cancelled_mutex);

    /// Returns true if query was sent
    bool isQueryPending() const;

    /// Returns true if exception was thrown
    bool hasThrownException() const;

    /// Process packet for read and return data block if possible.
    ReadResult processPacket(Packet packet);

    /// Tell the shared task iterator that this replica will not read any more files.
    void reportReplicaDone(bool lost);
    /// Open a new secondary query on a replica that already finished, so it can read the unread files.
    /// Returns false when the query was cancelled.
    bool restartRetrySubquery();
    /// Send the retry subquery. An unavailable retry replica is not treated as query cancellation.
    void sendRetryQuery();
};

ThrottlerPtr getThrottler(const ContextPtr & context);
}
