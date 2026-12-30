#pragma once

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcDeleteCoordinator.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcDeleteExecutor.h>
#include <Common/Logger.h>
#include <Common/ThreadPool_fwd.h>
#include <base/defines.h>
#include <base/types.h>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <vector>

namespace DB::Cas
{

struct BodyDelete;
class Layout;

/// The wave copies the scalar settings and borrows the referenced objects through destruction.
struct BlobDeleteWaveDependencies
{
    const Layout & layout;
    uint64_t round_number;
    uint64_t shard;
    const LoggerPtr & logger;
    const std::function<uint64_t()> & mono_us_fn;
    const DeleteTestHooks & test_hooks;
};

struct BlobDeleteDependencies
{
    BlobDeleteWaveDependencies wave;
    ThreadPool & pool;
    size_t concurrency;
    GuardedDeleteChunkSize controller;
    std::function<size_t()> get_max_keys_per_request;
    uint64_t attempt_timeout_ms;
    std::optional<size_t> & refuse_enqueue_at_for_test;
};

/// References update the round directly, even if a later step throws. Counters add up over the shards of the round.
struct BlobDeleteStats
{
    /// Workers record accepted answers under the queue mutex.
    size_t & bodies_deleted;
    uint64_t & deleted;
    uint64_t & absent;
    uint64_t & replaced;

    /// The round thread charges these after join.
    uint64_t & wave_microseconds;
    size_t & keys_per_chunk;
    uint64_t & chunks;
    uint64_t & jobs_scheduled;
    uint64_t & chunk_jobs_failed;
    ConditionalDeleteAttemptStats & attempts;
    uint64_t & scheduling_failures;
    size_t & failed_blob_entries;
};

/// Known outcomes must be applied in fold order even when another request failed.
struct BlobDeleteResult
{
    std::vector<std::optional<Removal>> outcomes_by_blob_entry;
    std::exception_ptr error;

    /// False when there is no error. An equal priority keeps the error of the wave.
    bool errorTakesPrecedenceOver(const std::exception_ptr & later_error) const;

    void rethrowIfFailed() const
    {
        if (error)
            std::rethrow_exception(error);
    }
};

class ShardBlobDeleteWave final : public DeleteWave
{
public:
    /// Borrow `entries_` in fold order and `stats_` through destruction.
    ShardBlobDeleteWave(
        const BlobDeleteWaveDependencies & dependencies, const std::vector<BodyDelete> & entries_, BlobDeleteStats & stats_);

    DeleteRequestResult sendRequest(
        CasOperation & op, const std::vector<size_t> & key_positions, const std::function<size_t()> & shorten_request) override;
    void onKeyOutcome(size_t key_position, Removal outcome) override;
    void onSizeChange(const DeleteSizeChange & size_change) const override;

    /// Read by the round thread after join, including the runner's exceptional exit.
    std::exception_ptr rankedRequestError() const noexcept;

    /// Consume the outcomes once after join. Do not retry if this throws.
    /// The caller can still read `rankedRequestError` while handling the exception.
    BlobDeleteResult buildResult(DeleteWaveResult && wave_result, const DeleteJobsResult & jobs);

private:
    void addWaveStats(const DeleteWaveResult & wave_result, const DeleteJobsResult & jobs);
    void logRequestWarnings(const DeleteWaveResult & wave_result) const;
    void logFailedRequests(const std::vector<DeleteFailure> & failures, uint64_t failed_entries) const;
    void collectWorkerErrors(const DeleteJobsResult & jobs, std::vector<std::exception_ptr> & errors) const;
    void recordSchedulingFailure(const DeleteJobsResult & jobs, uint64_t pending_blob_entries, std::vector<std::exception_ptr> & errors);
    void logPendingBlobEntries(const std::vector<DeleteKeyState> & entry_states, uint64_t pending_blob_entries) const;

    const std::vector<BodyDelete> & entries;
    BlobDeleteStats & stats;
    const Layout & layout;
    const uint64_t round_number;
    const uint64_t shard;
    const LoggerPtr & logger;
    const std::function<uint64_t()> & mono_us_fn;
    const DeleteTestHooks & test_hooks;

    mutable std::mutex ranked_error_mutex;
    /// Preserve a delete marker error or `LOGICAL_ERROR` even if recording the failed chunk later throws.
    std::exception_ptr ranked_error TSA_GUARDED_BY(ranked_error_mutex);
};

/// Up to `concurrency` workers share one queue of conditional blob deletes, each with its own operation under
/// `op`'s generation. After a transient failure of a multi-key request, only unanswered entries go back to the
/// queue. A delete marker, `LOGICAL_ERROR`, a stop request or lost admission stops new attempts.
/// When building the result, count only blob entries without a delete outcome as failed. `Mismatch` is an
/// outcome even though the replacement survives. Returns after every enqueued job finished.
[[nodiscard]] BlobDeleteResult runBlobDeleteJobs(
    const std::vector<BodyDelete> & entries, const CasOperation & op, const BlobDeleteDependencies & dependencies,
    BlobDeleteStats & stats);

}
