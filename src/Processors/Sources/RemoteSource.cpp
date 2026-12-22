#include <Columns/ColumnBLOB.h>
#include <DataTypes/DataTypeAggregateFunction.h>
#include <Processors/IProcessor.h>
#include <Processors/Sources/RemoteSource.h>
#include <Processors/Transforms/AggregatingTransform.h>
#include <QueryPipeline/RemoteQueryExecutor.h>
#include <QueryPipeline/RemoteQueryExecutorReadContext.h>
#include <QueryPipeline/StreamLocalLimits.h>
#include <Common/Exception.h>
#include <Common/Logger.h>

#include <Processors/Transforms/SortChunksBySequenceNumber.h>

#include <algorithm>

namespace DB
{

namespace ErrorCodes
{
    extern const int LOGICAL_ERROR;
}

RemoteSource::RemoteSource(RemoteQueryExecutorPtr executor, bool add_aggregation_info_, bool async_read_, bool async_query_sending_)
    : ISource(executor->getSharedHeader(), false)
    , add_aggregation_info(add_aggregation_info_)
    , query_executor(std::move(executor))
    , async_read(async_read_)
    , async_query_sending(async_query_sending_)
{
    /// Add AggregatedChunkInfo if we expect DataTypeAggregateFunction as a result.
    const auto & sample = getPort().getHeader();
    bool has_aggregate_function = false;
    for (auto & type : sample.getDataTypes())
    {
        if (typeid_cast<const DataTypeAggregateFunction *>(type.get()))
        {
            add_aggregation_info = true;
            has_aggregate_function = true;
        }
    }

    /// Plain cluster reads also set add_aggregation_info. Only aggregation states carry bucket numbers.
    hold_aggregation_chunks = has_aggregate_function && query_executor->canRetryUnreadTasks();

    /// Progress method will be called on Progress packet.
    query_executor->setProgressCallback([this](const Progress & value)
    {
        if (value.total_rows_to_read)
            addTotalRowsApprox(value.total_rows_to_read);
        if (value.total_bytes_to_read)
            addTotalBytes(value.total_bytes_to_read);
        progress(value.read_rows, value.read_bytes);
    });

    query_executor->setProfileInfoCallback(
        [this](const ProfileInfo & info)
        {
            if (rows_before_limit)
            {
                if (info.hasAppliedLimit())
                    rows_before_limit->add(info.getRowsBeforeLimit());
                else
                    manually_add_rows_before_limit_counter = true; /// Remote subquery doesn't contain a limit
            }

            if (rows_before_aggregation)
            {
                if (info.hasAppliedAggregation())
                    rows_before_aggregation->add(info.getRowsBeforeAggregation());
            }
        });
}

RemoteSource::~RemoteSource() = default;

void RemoteSource::setStorageLimits(const std::shared_ptr<const StorageLimitsList> & storage_limits_)
{
    /// Remove leaf limits for remote source.
    StorageLimitsList list;
    for (const auto & value : *storage_limits_)
        list.emplace_back(StorageLimits{value.local_limits, {}});

    storage_limits = std::make_shared<const StorageLimitsList>(std::move(list));
}

ISource::Status RemoteSource::prepare()
{
    /// Check if query was cancelled before returning Async status. Otherwise it may lead to infinite loop.
    if (isCancelled())
    {
        getPort().finish();
        return Status::Finished;
    }

#if defined(OS_LINUX) || defined(OS_DARWIN)
    if (async_query_sending && !was_query_sent && fd < 0)
    {
        startup_event_fd.write();
        return Status::Async;
    }
#endif

    if (is_async_state)
        return Status::Async;

    /// The executor reports finished at the end of the remote stream, before the last held
    /// aggregation chunk has been pushed. Finishing the port here would drop that chunk.
    if (query_executor->isFinished() && !aggregationFlushPending() && !has_input)
    {
        getPort().finish();
        return Status::Finished;
    }

    Status status = ISource::prepare();
    /// To avoid resetting the connection (because of "unfinished" query) in the
    /// RemoteQueryExecutor it should be finished explicitly.
    if (status == Status::Finished)
    {
        is_async_state = false;
        need_drain = true;
        return Status::Ready;
    }

    return status;
}

int RemoteSource::schedule()
{
#if defined(OS_LINUX) || defined(OS_DARWIN)
    return (fd < 0 ? startup_event_fd.fd : fd);
#else
    return fd;
#endif
}

void RemoteSource::work()
{
    /// Connection drain is a heavy operation that may take a long time.
    /// Therefore we move connection drain from prepare() to work(), and drain multiple connections in parallel.
    /// See issue: https://github.com/ClickHouse/ClickHouse/issues/60844
    if (need_drain)
    {
        query_executor->finish();
        return;
    }

    if (preprocessed_packet)
    {
        preprocessed_packet = false;
        return;
    }

    ISource::work();
}

void RemoteSource::onAsyncJobReady()
{
    chassert(async_read || async_query_sending);

    if (!was_query_sent)
        return;

    chassert(!preprocessed_packet);
    preprocessed_packet = query_executor->processParallelReplicaPacketIfAny();
    if (preprocessed_packet)
        is_async_state = false;
}

bool RemoteSource::aggregationFlushPending() const
{
    return hold_aggregation_chunks
        && (!flushing_aggregation_chunks || next_held_aggregation_chunk < held_aggregation_chunks.size());
}

void RemoteSource::prepareHeldAggregationChunks()
{
    auto chunkBucket = [](const Chunk & chunk)
    {
        if (const auto info = chunk.getChunkInfos().get<AggregatedChunkInfo>())
            return info->bucket_num;
        return Int32(-1);
    };
    auto chunkOverflow = [](const Chunk & chunk)
    {
        if (const auto info = chunk.getChunkInfos().get<AggregatedChunkInfo>())
            return info->is_overflows;
        return false;
    };

    /// The first subquery and the retry subquery each number buckets from the start.
    /// A stable sort keeps same-bucket chunks together and never moves a lower bucket after a higher one.
    std::stable_sort(
        held_aggregation_chunks.begin(),
        held_aggregation_chunks.end(),
        [&](const Chunk & left, const Chunk & right)
        {
            const bool left_overflow = chunkOverflow(left);
            const bool right_overflow = chunkOverflow(right);
            if (left_overflow != right_overflow)
                return !left_overflow;
            return chunkBucket(left) < chunkBucket(right);
        });

    /// Columns can still be `ColumnBLOB` here. `UnmarshallBlocksTransform` runs after this source,
    /// and `ColumnBLOB` cannot append rows. Same-bucket chunks stay separate and adjacent.
    /// `GroupingAggregatedTransform` accepts more than one chunk of the current bucket.
    for (auto & chunk : held_aggregation_chunks)
    {
        auto info = std::make_shared<AggregatedChunkInfo>();
        if (const auto current = chunk.getChunkInfos().get<AggregatedChunkInfo>())
        {
            info->bucket_num = current->bucket_num;
            info->is_overflows = current->is_overflows;
        }
        /// The emitted stream is ordered by bucket, so delayed-bucket marks from either subquery are stale.
        info->out_of_order_buckets.clear();
        chunk.getChunkInfos().extract<AggregatedChunkInfo>();
        chunk.getChunkInfos().add(std::move(info));
    }

    next_held_aggregation_chunk = 0;
}

Chunk RemoteSource::popHeldAggregationChunk()
{
    Chunk chunk = std::move(held_aggregation_chunks[next_held_aggregation_chunk]);
    ++next_held_aggregation_chunk;
    if (next_held_aggregation_chunk == held_aggregation_chunks.size())
    {
        held_aggregation_chunks.clear();
        next_held_aggregation_chunk = 0;
        query_executor->finish();
    }
    return chunk;
}

std::optional<Chunk> RemoteSource::tryGenerate()
{
    /// onCancel() will do the cancel if the query was sent.
    if (isCancelled())
        return {};

    if (flushing_aggregation_chunks)
    {
        if (next_held_aggregation_chunk < held_aggregation_chunks.size())
            return popHeldAggregationChunk();
        return {};
    }

    if (!was_query_sent)
    {
        if (async_query_sending)
        {
            int fd_ = query_executor->sendQueryAsync();
            if (fd_ >= 0)
            {
                fd = fd_;
                is_async_state = true;
                return Chunk();
            }

            is_async_state = false;
        }
        else
        {
            query_executor->sendQuery();
        }

        was_query_sent = true;
    }

    while (true)
    {
        Block block;

        if (async_read)
        {
            auto res = query_executor->readAsync();

            if (res.getType() == RemoteQueryExecutor::ReadResult::Type::Nothing)
                throw Exception(ErrorCodes::LOGICAL_ERROR, "Got an empty packet from the RemoteQueryExecutor. This is a bug");

            if (res.getType() == RemoteQueryExecutor::ReadResult::Type::FileDescriptor)
            {
                fd = res.getFileDescriptor();
                is_async_state = true;
                return Chunk();
            }

            if (res.getType() == RemoteQueryExecutor::ReadResult::Type::ParallelReplicasToken)
            {
                is_async_state = false;
                return Chunk();
            }

            is_async_state = false;

            block = res.getBlock();
        }
        else
            block = query_executor->readBlock();

        if (block.empty())
        {
            if (manually_add_rows_before_limit_counter)
                rows_before_limit->add(rows);

            if (hold_aggregation_chunks)
            {
                prepareHeldAggregationChunks();
                flushing_aggregation_chunks = true;
                if (next_held_aggregation_chunk < held_aggregation_chunks.size())
                    return popHeldAggregationChunk();
            }

            query_executor->finish();
            return {};
        }

        UInt64 num_rows = block.rows();
        rows += num_rows;
        Chunk chunk(block.getColumns(), num_rows);

        if (add_aggregation_info)
        {
            auto info = std::make_shared<AggregatedChunkInfo>();
            info->bucket_num = block.info.bucket_num;
            info->is_overflows = block.info.is_overflows;
            info->out_of_order_buckets = block.info.out_of_order_buckets;
            chunk.getChunkInfos().add(std::move(info));
        }

        if (hold_aggregation_chunks)
        {
            held_aggregation_chunks.push_back(std::move(chunk));
            continue;
        }

        return chunk;
    }
}

void RemoteSource::onCancel() noexcept
{
    try
    {
        query_executor->cancel();
    }
    catch (...)
    {
        tryLogCurrentException(getLogger("RemoteSource"), "Error occurs on cancellation.");
    }
}

void RemoteSource::onUpdatePorts()
{
    if (isCancelled())
        return;
    if (getPort().isFinished())
        query_executor->finish();
}


RemoteTotalsSource::RemoteTotalsSource(RemoteQueryExecutorPtr executor)
    : ISource(executor->getSharedHeader())
    , query_executor(std::move(executor))
{
}

RemoteTotalsSource::~RemoteTotalsSource() = default;

Chunk RemoteTotalsSource::generate()
{
    if (auto block = query_executor->getTotals(); !block.empty())
    {
        UInt64 num_rows = block.rows();
        return Chunk(block.getColumns(), num_rows);
    }

    return {};
}


RemoteExtremesSource::RemoteExtremesSource(RemoteQueryExecutorPtr executor)
    : ISource(executor->getSharedHeader())
    , query_executor(std::move(executor))
{
}

RemoteExtremesSource::~RemoteExtremesSource() = default;

Chunk RemoteExtremesSource::generate()
{
    if (auto block = query_executor->getExtremes(); !block.empty())
    {
        UInt64 num_rows = block.rows();
        return Chunk(block.getColumns(), num_rows);
    }

    return {};
}

void UnmarshallBlocksTransform::transform(Chunk & chunk)
{
    const auto rows = chunk.getNumRows();
    auto columns = chunk.detachColumns();
    for (auto & column : columns)
    {
        if (const auto * col = typeid_cast<const ColumnBLOB *>(column.get()))
            column = col->convertFrom();
    }
    chunk.setColumns(std::move(columns), rows);
}

Pipe createRemoteSourcePipe(
    RemoteQueryExecutorPtr query_executor,
    bool add_aggregation_info,
    bool add_totals,
    bool add_extremes,
    bool async_read,
    bool async_query_sending,
    size_t parallel_marshalling_threads)
{
    chassert(parallel_marshalling_threads);

    Pipe pipe(std::make_shared<RemoteSource>(query_executor, add_aggregation_info, async_read, async_query_sending));
    pipe.addSimpleTransform([&](const SharedHeader & header) { return std::make_shared<AddSequenceNumber>(header); });

    if (add_totals)
        pipe.addTotalsSource(std::make_shared<RemoteTotalsSource>(query_executor));

    if (add_extremes)
        pipe.addExtremesSource(std::make_shared<RemoteExtremesSource>(query_executor));

    pipe.resize(parallel_marshalling_threads);
    pipe.addSimpleTransform([&](const SharedHeader & header) { return std::make_shared<UnmarshallBlocksTransform>(header); });
    pipe.addTransform(std::make_shared<SortChunksBySequenceNumber>(pipe.getHeader(), parallel_marshalling_threads));

    return pipe;
}

}
