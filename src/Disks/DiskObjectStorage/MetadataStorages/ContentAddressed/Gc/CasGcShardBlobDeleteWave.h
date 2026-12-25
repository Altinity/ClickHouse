#pragma once

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcDeleteCoordinator.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcDeleteExecutor.h>
#include <Common/Logger.h>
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
struct BlobDeleteDependencies
{
    const Layout & layout;
    uint64_t round_number;
    uint64_t shard;
    const LoggerPtr & logger;
    const std::function<uint64_t()> & mono_us_fn;
    const DeleteTestHooks & test_hooks;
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

class ShardBlobDeleteWave final : public DeleteWave
{
public:
    /// Borrow `entries_` in fold order and `stats_` through destruction.
    ShardBlobDeleteWave(const BlobDeleteDependencies & dependencies, const std::vector<BodyDelete> & entries_, BlobDeleteStats & stats_);

    DeleteRequestResult sendRequest(
        CasOperation & op, const std::vector<size_t> & key_positions, const std::function<size_t()> & shorten_request) override;
    void onKeyOutcome(size_t key_position, Removal outcome) override;
    void onSizeChange(const DeleteSizeChange & size_change) const override;

    /// Read by the round thread after join, including the runner's exceptional exit.
    std::exception_ptr rankedRequestError() const noexcept;

    /// Consume the outcomes once after join and statistics collection. Do not retry if this throws.
    /// The caller can still read `rankedRequestError` while handling the exception.
    BlobDeleteResult takeResult(DeleteCoordinator && coordinator, const DeleteJobsResult & jobs);

    /// Both errors must be present. An equal priority keeps the previously selected error.
    static bool hasHigherErrorPriority(const std::exception_ptr & candidate, const std::exception_ptr & previous);

private:
    void logRequestWarnings(const DeleteWaveResult & wave_result) const;
    void logFailedRequests(const std::vector<DeleteFailure> & failures, uint64_t failed_entries) const;
    void collectWorkerErrors(const DeleteJobsResult & jobs, std::vector<std::exception_ptr> & errors) const;
    void recordSchedulingFailure(
        const DeleteJobsResult & jobs, size_t workers, uint64_t pending_blob_entries, std::vector<std::exception_ptr> & errors);
    void logPendingBlobEntries(const std::vector<DeleteKeyState> & entry_states, uint64_t pending_blob_entries) const;
    static std::exception_ptr selectWaveError(const std::vector<std::exception_ptr> & errors, const std::exception_ptr & ranked_error);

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

}
