#pragma once

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcAdaptiveDeleteChunkSize.h>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <optional>
#include <vector>

namespace DB::Cas
{

struct BlobDeleteJobsResult
{
    struct SchedulingFailure
    {
        size_t worker_index;
        std::exception_ptr exception;
    };

    /// Only jobs submitted to the pool count towards `scheduled`.
    size_t scheduled = 0;
    bool ran_inline = false;
    /// Pool errors in submission order, followed by the inline worker's error, if any.
    std::vector<std::exception_ptr> job_errors = {};
    std::optional<SchedulingFailure> job_schedule_error = std::nullopt;
};

enum class BlobDeleteWorkerPoint : uint8_t
{
    BeforeUnansweredReserve,
    BeforeRetryInsert,
    WaitForWork,
    ExitWorker,
};

struct BlobDeleteQueueSnapshot
{
    size_t in_flight;
    size_t queued_keys;
};

enum class BlobDeleteWaveFaultPoint : uint8_t
{
    CollectJobResults,
    FinishWave,
    AfterResultStateTransfer,
};

/// Install or clear the whole bundle between rounds, after all workers have joined.
struct BlobDeleteTestHooks
{
    /// Called under the queue mutex on assignment (`ended` false) and completion (`ended` true).
    /// Must not throw or wait for another worker.
    std::function<void(const AdaptiveDeleteChunkSize::ChunkParams &, bool ended)> blob_chunk_hook = {};
    /// Called by the worker that stopped the wave after unlocking and notifying waiters.
    std::function<void()> wave_stopped_hook = {};
    /// The round thread may throw here after join, outside the queue lock.
    std::function<void(BlobDeleteWaveFaultPoint)> wave_fault_hook = {};
    /// `BeforeUnansweredReserve` runs outside the lock and `BeforeRetryInsert` under it. Both may throw and pass no snapshot.
    /// `WaitForWork` and `ExitWorker` observe the queue under the lock. They must not throw, block or re-enter the controller.
    /// No worker hook may wait for another worker.
    std::function<void(BlobDeleteWorkerPoint, std::optional<BlobDeleteQueueSnapshot>)> worker_hook = {};
};

}
