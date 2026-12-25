#pragma once

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcDeleteCoordinator.h>
#include <Common/Logger.h>
#include <Common/Stopwatch.h>
#include <Common/ThreadPool_fwd.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <optional>
#include <vector>

namespace DB::Cas
{

class WriteOnceKey;

inline constexpr size_t kMaxIntentDeleteWorkers = 4;

struct IntentDeleteStats
{
    uint64_t requests = 0;
    uint64_t attempts = 0;
    size_t keys_confirmed = 0;
    size_t keys_per_chunk = 0;
    size_t keys_ceiling = 0;
    uint64_t size_reductions = 0;
    uint64_t microseconds = 0;

    bool operator==(const IntentDeleteStats &) const = default;
};

struct IntentDeleteResult
{
    /// Indexed by original input position, including duplicate keys.
    std::vector<uint8_t> confirmed_by_position;
    std::optional<size_t> failed_position;
    IntentDeleteStats stats;
    std::exception_ptr error;

    void rethrowIfFailed() const
    {
        if (error)
            std::rethrow_exception(error);
    }
};

struct IntentDeleteDependencies
{
    ThreadPool & pool;
    size_t concurrency;
    AdaptiveDeleteChunkSize & controller;
    std::function<size_t()> get_max_keys_per_request;
    const std::function<uint64_t()> & mono_us_fn;
    uint64_t attempt_timeout_ms;
    const LoggerPtr & logger;
    std::optional<size_t> & refuse_enqueue_at_for_test;
};

class IntentDeleteWave final : public DeleteWave
{
public:
    IntentDeleteWave(
        const std::vector<WriteOnceKey> & keys_, const std::function<uint64_t()> & mono_us_fn_, const LoggerPtr & logger_);

    DeleteRequestResult sendRequest(
        CasOperation & op, const std::vector<size_t> & key_positions, const std::function<size_t()> & shorten_request) override;
    IntentDeleteResult buildResult(const DeleteWaveResult & wave_result);

private:
    void logFailuresAfterFirst(const std::vector<DeleteFailure> & failures) const;

    const std::vector<WriteOnceKey> & keys;
    const std::function<uint64_t()> & mono_us_fn;
    const LoggerPtr & logger;
    const Stopwatch elapsed;
    std::vector<uint8_t> confirmed_by_position;
    std::atomic<uint64_t> attempts{0};
};

/// Join all workers before returning. Throws only before the first request is sent.
[[nodiscard]] IntentDeleteResult runIntentDeleteJobs(
    const std::vector<WriteOnceKey> & keys, const CasOperation & op, const IntentDeleteDependencies & dependencies);

}
