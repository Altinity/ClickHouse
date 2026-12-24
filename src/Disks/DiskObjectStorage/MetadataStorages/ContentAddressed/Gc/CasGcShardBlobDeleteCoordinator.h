#pragma once

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcBlobDeleteTypes.h>
#include <Common/Logger.h>
#include <base/defines.h>
#include <base/types.h>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <vector>

namespace DB::Cas
{

struct BodyDelete;
class Layout;

/// The coordinator copies the scalar settings and borrows the referenced objects through destruction.
/// Only one live coordinator may use a given controller and its mutex, even between requests.
struct BlobDeleteDependencies
{
    const Layout & layout;
    size_t limit;
    uint64_t attempt_timeout_ms;
    uint64_t round_number;
    uint64_t shard;
    const LoggerPtr & logger;
    const std::function<uint64_t()> & mono_us_fn;
    AdaptiveDeleteChunkSize & blob_chunk_size;
    std::mutex & blob_chunk_mutex;
    const BlobDeleteTestHooks & test_hooks;
};

/// One instance per shard. References update the round directly, even if a later step throws.
struct BlobDeleteStats
{
    /// Workers record accepted answers under the queue mutex.
    size_t & bodies_deleted;
    uint64_t & deleted;
    uint64_t & absent;
    uint64_t & replaced;

    /// The round thread charges these only when constructing the result.
    uint64_t & scheduling_failures;
    size_t & failed_blob_entries;

    /// Per-shard deltas captured after the runner returns and before result construction can fail.
    uint64_t chunks_assigned = 0;
    size_t failed_requests = 0;
    ConditionalDeleteAttemptStats attempt_stats{};
};

/// Known outcomes must be applied in fold order even when another request failed.
struct BlobDeleteResult
{
    std::vector<std::optional<Removal>> outcomes_by_blob_entry;
    std::exception_ptr error;

    void rethrowIfFailed() const
    {
        if (error)
            std::rethrow_exception(error);
    }
};

/// Coordinates conditional blob deletes for one shard. The runner joins its workers before the round applies their answers.
class ShardBlobDeleteCoordinator
{
public:
    /// Borrow `entries_` in fold order and `stats_` through destruction. Join all workers before consuming results.
    ShardBlobDeleteCoordinator(
        const BlobDeleteDependencies & dependencies, const std::vector<BodyDelete> & entries_, size_t concurrency, BlobDeleteStats & stats_);
    ~ShardBlobDeleteCoordinator();

    size_t workerCount() const { return workers; }
    bool isStopped() const;
    void runWorkerLoop(CasOperation & job_op);

    /// Read by the round thread after join, including the runner's exceptional exit.
    std::exception_ptr rankedRequestError() const noexcept;

    /// Call once after the runner returns normally, before `takeWaveResult` moves the failed requests.
    void snapshotJoinedStats();

    /// Consume the outcomes once after join and statistics collection. Do not retry if this throws.
    /// The caller can still read `rankedRequestError` while handling the exception.
    BlobDeleteResult takeWaveResult(const BlobDeleteJobsResult & jobs) &&;

    /// Both errors must be present. An equal priority keeps the previously selected error.
    static bool hasHigherErrorPriority(const std::exception_ptr & candidate, const std::exception_ptr & previous);

private:
    /// One work item can supply several chunks. Positions refer to the wave's `entries` in fold order.
    /// Only the suffix starting at `next_unassigned_index` is still available for assignment.
    struct PendingDeleteWork
    {
        std::vector<size_t> blob_entry_positions;
        size_t next_unassigned_index = 0;
        size_t max_keys_per_chunk = 0;
        bool is_retry = false;
    };

    struct DeleteQueueState
    {
        std::deque<PendingDeleteWork> pending_work;
        /// Unassigned keys across all work items, including retries.
        size_t queued_keys = 0;
        uint64_t chunks_assigned = 0;
        size_t in_flight = 0;
        /// After a failure stops the wave, no worker takes another chunk.
        bool stopped = false;

        bool shouldWaitForWork() const
        {
            /// An in-flight request can put unanswered keys back into an empty queue.
            return !stopped && pending_work.empty() && in_flight != 0;
        }

        size_t maxKeysPerAssignment(size_t count_workers) const
        {
            /// A pass spans `count_workers` consecutive assignments. Split the remaining keys evenly across
            /// the rest of the pass so a small wave can keep all workers busy.
            const size_t assignments_left_in_pass = count_workers - chunks_assigned % count_workers;
            return (queued_keys + assignments_left_in_pass - 1) / assignments_left_in_pass;
        }
    };

    enum class BlobEntryState : uint8_t
    {
        /// Includes entries in flight or queued for retry.
        Pending,
        Answered,
        Failed,
    };

    struct PartialDeleteResults;
    struct ChunkRequestResult;

    struct WaveDiagnostics
    {
        void recordRequeue(const std::exception_ptr & request_error);
        void recordCeilingLowering(
            const AdaptiveDeleteChunkSize::ChunkParams & chunk_params,
            const ChunkRequestResult & request_result,
            bool partly_answered,
            size_t unanswered_keys,
            size_t ceiling_keys,
            size_t ceiling_hold_requests);
        void logWarnings(const LoggerPtr & wave_logger, uint64_t gc_round_number, uint64_t shard_id) const;

    private:
        uint64_t chunks_requeued = 0;
        std::exception_ptr first_requeue_error;
        uint64_t ceiling_lowerings = 0;
        String first_ceiling_lowering;
    };

    struct FailedChunk;
    struct InFlightDeleteChunk;

    struct RequestFailures
    {
        std::vector<FailedChunk> failed_chunks;
        /// Preserve a delete marker error or `LOGICAL_ERROR` even if recording the failed chunk later throws.
        std::exception_ptr ranked_error;

        /// Append errors in report order and return the number of entries without an answer in these chunks.
        uint64_t collectFailedChunkErrors(std::vector<std::exception_ptr> & errors);
    };

    std::optional<InFlightDeleteChunk> waitAndTakeChunk();
    InFlightDeleteChunk takeNextChunk() TSA_REQUIRES(blob_chunk_mutex);
    ChunkRequestResult sendChunk(const InFlightDeleteChunk & chunk, CasOperation & job_op);
    void completeChunk(InFlightDeleteChunk & chunk, const ChunkRequestResult & request_result);
    void recordKnownDeleteOutcomes(const InFlightDeleteChunk & chunk, const ChunkRequestResult & request_result)
        TSA_REQUIRES(blob_chunk_mutex);
    void requeueUnansweredEntries(
        InFlightDeleteChunk & chunk, const ChunkRequestResult & request_result, PartialDeleteResults && partial_results)
        TSA_REQUIRES(blob_chunk_mutex);
    /// Returns true only when this request calls for stopping the wave.
    bool handleFinalChunkFailure(
        InFlightDeleteChunk & chunk, const ChunkRequestResult & request_result, const PartialDeleteResults & partial_results)
        TSA_REQUIRES(blob_chunk_mutex);
    void recordBlobEntryDeleteOutcome(size_t blob_entry_position_in_wave, Removal delete_outcome) TSA_REQUIRES(blob_chunk_mutex);
    void recordFailedRequest(
        size_t first_blob_entry_position, const std::vector<size_t> & unanswered_blob_entry_positions, const std::exception_ptr & error)
        TSA_REQUIRES(blob_chunk_mutex);

    void logFailedChunks(const std::vector<FailedChunk> & failed_chunks, uint64_t failed_chunk_entries) const;
    void collectWorkerErrors(const BlobDeleteJobsResult & jobs, std::vector<std::exception_ptr> & errors) const;
    void recordSchedulingFailure(
        const BlobDeleteJobsResult & jobs, uint64_t pending_blob_entries, std::vector<std::exception_ptr> & errors);
    void logPendingBlobEntries(const std::vector<BlobEntryState> & entry_states, uint64_t pending_blob_entries) const;
    static std::exception_ptr selectWaveError(const std::vector<std::exception_ptr> & errors, const std::exception_ptr & ranked_error);

    const std::vector<BodyDelete> & entries;
    const Layout & layout;
    const uint64_t round_number;
    const uint64_t shard;
    const size_t limit;
    const uint64_t attempt_timeout_ms;
    const size_t workers;

    AdaptiveDeleteChunkSize & blob_chunk_size TSA_GUARDED_BY(blob_chunk_mutex);
    std::mutex & blob_chunk_mutex;
    std::condition_variable queue_changed;
    DeleteQueueState delete_queue TSA_GUARDED_BY(blob_chunk_mutex);

    BlobDeleteStats & wave_stats TSA_GUARDED_BY(blob_chunk_mutex);
    /// After join the round thread takes these values under the lock and processes them after unlocking.
    std::vector<BlobEntryState> blob_entry_states TSA_GUARDED_BY(blob_chunk_mutex);
    std::vector<std::optional<Removal>> outcomes_by_blob_entry TSA_GUARDED_BY(blob_chunk_mutex);
    ConditionalDeleteAttemptStats attempt_stats TSA_GUARDED_BY(blob_chunk_mutex);
    RequestFailures request_failures TSA_GUARDED_BY(blob_chunk_mutex);
    WaveDiagnostics diagnostics TSA_GUARDED_BY(blob_chunk_mutex);

    const LoggerPtr & logger;
    const std::function<uint64_t()> & mono_us_fn;
    const BlobDeleteTestHooks & test_hooks;
};

}
