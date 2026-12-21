#pragma once

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <base/defines.h>

#include <chrono>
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

/// Coordinates conditional blob deletes for one shard. The runner joins its workers before the round applies their answers.
class BlobDeleteWave
{
public:
    struct WaveResult
    {
        std::vector<std::optional<Removal>> outcomes_by_row;
        std::exception_ptr error;

        void rethrowIfFailed() const
        {
            if (error)
                std::rethrow_exception(error);
        }
    };

    BlobDeleteWave(
        Gc & gc, const Gc::RedeleteRoundContext & ctx, const std::vector<BodyDelete> & entries_, size_t concurrency, const Layout & layout_);
    ~BlobDeleteWave();

    size_t workerCount() const { return workers; }
    bool isStopped() const;
    void runWorker(CasOperation & job_op);

    /// Read by the round thread after join, including the runner's exceptional exit.
    std::exception_ptr rankedRequestError() const noexcept { return ranked_error; }
    uint64_t chunksTaken() const { return chunks_sent; }
    size_t failedRequestCount() const;
    const ConditionalDeleteAttemptStats & attemptStats() const { return attempt_stats; }
    WaveResult buildWaveResult(const Gc::IoJobsResult & jobs, uint64_t & schedule_failures, size_t & failed_rows);

    /// Both errors must be present. An equal priority keeps the previously selected error.
    static bool hasHigherErrorPriority(const std::exception_ptr & candidate, const std::exception_ptr & previous);

private:
    struct DeleteAnswerCounters
    {
        size_t & bodies_deleted;
        uint64_t & deleted;
        uint64_t & absent;
        uint64_t & replaced;
    };

    /// Rows of `entries` still to send, in fold order. Rows a failed request put back go out at most `max_keys` at a time.
    struct Batch
    {
        std::vector<size_t> rows;
        size_t next = 0;
        size_t max_keys = 0;
        bool resend = false;
    };
    enum class Row : uint8_t
    {
        Unsent,
        Answered,
        Failed,
    };
    struct FailedChunk;
    struct ChunkRequestResult;

    /// The worker owns exceptional cleanup. Moving a chunk or destroying the moved-from object cannot release a slot.
    struct InFlightDeleteChunk
    {
        explicit InFlightDeleteChunk(BlobChunkSize & controller_) : controller(controller_) {}
        InFlightDeleteChunk(InFlightDeleteChunk &&) noexcept = default;

        void onAnswered(uint64_t elapsed_us, uint64_t request_attempt_timeout_ms)
        {
            controller.onAnswered(plan, std::chrono::microseconds(static_cast<int64_t>(elapsed_us)), request_attempt_timeout_ms);
            controller_slot_released = true;
        }

        void onPartlyAnswered()
        {
            controller.onPartlyAnswered(plan);
            controller_slot_released = true;
        }

        size_t onFailed()
        {
            const size_t max_keys = controller.onFailed(plan);
            controller_slot_released = true;
            return max_keys;
        }

        void onAbandoned()
        {
            controller.onAbandoned(plan);
            controller_slot_released = true;
        }

        BlobChunkSize & controller;
        BlobChunkSize::Chunk plan;
        std::vector<size_t> rows;
        bool controller_slot_released = false;
        bool settled = false;
    };

    std::optional<InFlightDeleteChunk> waitAndTakeChunk();
    ChunkRequestResult send(const InFlightDeleteChunk & chunk, CasOperation & job_op);
    void complete(InFlightDeleteChunk & chunk, const ChunkRequestResult & request_result);
    void recordRowDeleteOutcome(size_t row, Removal delete_outcome) TSA_REQUIRES(blob_chunk_mutex);
    void recordFailedRequest(size_t first_row, const std::vector<size_t> & unanswered, const std::exception_ptr & error)
        TSA_REQUIRES(blob_chunk_mutex);

    const std::vector<BodyDelete> & entries;
    const Layout & layout;
    const uint64_t round_number;
    const uint64_t shard;
    const DeleteAnswerCounters answer_counters;
    const size_t limit;
    const uint64_t attempt_timeout_ms;
    const size_t workers;
    BlobChunkSize & blob_chunk_size TSA_GUARDED_BY(blob_chunk_mutex);
    std::mutex & blob_chunk_mutex;
    const LoggerPtr & logger;
    const std::function<uint64_t()> & mono_us_fn;
    const std::function<void(const BlobChunkSize::Chunk &, bool)> & blob_chunk_hook;
    const std::function<void()> & wave_stopped_hook;
    const std::function<void(Gc::BlobDeleteWaveFaultPoint)> & blob_delete_wave_fault_hook;
    const Gc::BlobDeleteWorkerHook & blob_delete_worker_hook;

    /// Workers update the queue, chunk size controller, counters and answers under blob_chunk_mutex.
    std::deque<Batch> pending_delete_batches TSA_GUARDED_BY(blob_chunk_mutex);
    /// Keys not yet taken, over every batch of the queue.
    size_t queued_keys;
    size_t takes = 0;
    size_t in_flight TSA_GUARDED_BY(blob_chunk_mutex) = 0;
    /// A failure stopped the wave: no worker takes another chunk.
    bool stopped TSA_GUARDED_BY(blob_chunk_mutex) = false;
    std::vector<Row> rows;
    std::vector<std::optional<Removal>> outcomes_by_row;
    std::vector<FailedChunk> failed_chunks;
    uint64_t chunks_sent = 0;
    uint64_t chunks_requeued = 0;
    std::exception_ptr first_requeue_error;
    uint64_t ceiling_lowerings = 0;
    String first_ceiling_lowering;
    ConditionalDeleteAttemptStats attempt_stats;
    /// The first delete marker or `LOGICAL_ERROR` of a request, kept before any bookkeeping that allocates: an
    /// allocation failure after it must not be what the round reports.
    std::exception_ptr ranked_error;
    std::condition_variable queue_changed;
};

}
