#pragma once

#include <Common/ThreadPool_fwd.h>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <optional>
#include <vector>

namespace DB::Cas
{

class AdaptiveDeleteChunkSize;
class CasOperation;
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
    std::optional<size_t> & refuse_enqueue_at_for_test;
};

/// Join all workers before returning. On entry `max_keys_per_request` contains the limit of the first request.
/// On return it holds the wave limit for use if the final capability probe fails.
void runIntentDeleteWave(
    IntentDeleteResult & result, const std::vector<WriteOnceKey> & keys, CasOperation & op,
    size_t & max_keys_per_request, const IntentDeleteDependencies & dependencies);

}
