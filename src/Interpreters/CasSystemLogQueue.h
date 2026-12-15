#pragma once

#include <Common/ProfileEvents.h>
#include <Common/SystemLogBase.h>
#include <Interpreters/Context_fwd.h>
#include <base/defines.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>

namespace Poco::Util
{
class AbstractConfiguration;
}

namespace DB
{

/// The process-wide queue of one CAS system log and its admission state.
/// The queue is shared by every sink and by the log object, so no row changes hands.
///
/// A disk mounts before `Context::initializeSystemLogs`, so its rows wait in this queue until the log's flush
/// thread drains it. A process may never create the log (`clickhouse-disks`), so until the log consumes, at most
/// `max_rows_before_consuming` rows are admitted. The first refusal at that limit raises `limit_reached_event` to 1.
template <typename Element>
class CasSystemLogQueue
{
public:
    using Queue = SystemLogQueue<Element>;

    /// `Early`: no log is draining the queue, the limit applies. `Consuming`: the log's flush thread runs.
    /// `Closed`: the log was shut down or destroyed after it started; nothing more is admitted.
    enum class State : uint8_t
    {
        Early,
        Consuming,
        Closed,
    };

    static constexpr size_t max_rows_before_consuming = 256;

    /// Allocates nothing, so the first use from a disk mount cannot fail. `prefix_` must be a literal.
    CasSystemLogQueue(const char * prefix_, ProfileEvents::Event limit_reached_event_) noexcept;

    /// First call only: creates the queue when config section `prefix` exists and the system logs are not yet
    /// published. A failed read logs one error and leaves no queue; the decision is not retried.
    void initEarlyOnce(const Context & context) noexcept;

    /// For the log constructor: the existing queue, or a new one with `settings`. Warns naming each key whose
    /// early value differs; the queue keeps its early values, because queue settings are fixed at construction.
    std::shared_ptr<Queue> queueForLog(const SystemLogQueueSettings & settings);

    /// From the log's `startup`, after its flush thread exists. A `Closed` state stays `Closed`.
    void markConsuming() noexcept;
    /// From the log's `shutdown`, and from its destructor after `startup`. Idempotent.
    void markClosed() noexcept;

    /// Whether a producer should build a row at all: false in `Closed`, and in `Early` without a queue or at the
    /// limit. Takes no lock; the first refusal at the limit also reports it.
    bool gate() const noexcept;

    /// Whether one more row may be added. In `Early` it reserves one of the limited slots. It refuses a missing
    /// queue, `Closed`, and `Early` at the limit.
    bool admit() noexcept;

    std::shared_ptr<Queue> queue() const;

    State state() const noexcept
    {
        return stateOf(state_and_reserved.load(std::memory_order_acquire));
    }

    /// Runs on the `Early` path of `admit`, after the state was read and before it is acted on.
    void setEarlyPathHookForTest(std::function<void()> hook)
    {
        early_path_hook_for_test = std::move(hook);
    }

private:
    /// The state and the early reservations share one word, so a reservation cannot land after a transition.
    static constexpr int state_shift = 56;
    static constexpr uint64_t reserved_mask = (uint64_t{1} << state_shift) - 1;
    static_assert(max_rows_before_consuming < reserved_mask, "a reservation must not carry into the state");

    static State stateOf(uint64_t word) noexcept
    {
        return static_cast<State>(word >> state_shift);
    }

    static uint64_t reservedOf(uint64_t word) noexcept
    {
        return word & reserved_mask;
    }

    static uint64_t wordOf(State state, uint64_t reserved) noexcept
    {
        return (static_cast<uint64_t>(state) << state_shift) | reserved;
    }

    SystemLogQueueSettings readEarlySettings(const Poco::Util::AbstractConfiguration & config) const;
    /// Creates the queue unless one exists. Holds `mutex` while allocating, so two full reserves never coexist.
    void installQueue(const SystemLogQueueSettings & settings);
    void runEarlyPathHook() const noexcept;
    /// Increments `limit_reached_event` on the first refusal at the limit only.
    void reportLimitReached() const noexcept;
    void logFailedRead() const noexcept;
    void warnLimitReached() const noexcept;

    const char * const prefix;
    const ProfileEvents::Event limit_reached_event;

    std::once_flag init_flag;

    mutable std::mutex mutex;
    std::shared_ptr<Queue> queue_holder TSA_GUARDED_BY(mutex);
    SystemLogQueueSettings queue_settings TSA_GUARDED_BY(mutex);
    std::atomic<bool> has_queue{false};

    std::atomic<uint64_t> state_and_reserved{0};
    mutable std::atomic<bool> limit_reported{false};

    std::function<void()> early_path_hook_for_test;
};

}
