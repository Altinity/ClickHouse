#pragma once

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcAdaptiveDeleteChunkSize.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>

namespace DB::Cas
{

enum class DeleteWorkerPoint : uint8_t
{
    BeforeUnansweredReserve,
    BeforeRetryInsert,
    WaitForWork,
    ExitWorker,
};

struct DeleteQueueSnapshot
{
    size_t in_flight;
    size_t queued_keys;
};

enum class DeleteWaveFaultPoint : uint8_t
{
    CollectJobResults,
    FinishWave,
    AfterResultStateTransfer,
};

/// Install or clear the whole bundle between rounds, after all workers have joined.
struct DeleteTestHooks
{
    /// Called under the queue mutex on assignment (`ended` false) and completion (`ended` true).
    /// Must not throw or wait for another worker.
    std::function<void(const AdaptiveDeleteChunkSize::ChunkParams &, bool ended)> chunk_hook = {};
    /// Called by the worker that stopped the wave after unlocking and notifying waiters.
    std::function<void()> wave_stopped_hook = {};
    /// The round thread may throw here after join, outside the queue lock.
    std::function<void(DeleteWaveFaultPoint)> wave_fault_hook = {};
    /// `BeforeUnansweredReserve` runs outside the lock and `BeforeRetryInsert` under it. Both may throw and pass no snapshot.
    /// `WaitForWork` and `ExitWorker` observe the queue under the lock. They must not throw, block or re-enter the controller.
    /// No worker hook may wait for another worker.
    std::function<void(DeleteWorkerPoint, std::optional<DeleteQueueSnapshot>)> worker_hook = {};
};

}
