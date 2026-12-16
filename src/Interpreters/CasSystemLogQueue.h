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
/// The queue is shared by every sink and by the log object, so no row changes hands. Once a log takes the queue,
/// the log is its only lasting owner; producers hold it only while they add a row. The queue's logger keeps the
/// server log channel, and a compressed server log is closed only when that channel is destroyed.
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

    /// For the log constructor: the queue the log will own, from then on held here only weakly. It is the early
    /// queue, the queue of a log that is still alive, or a new one. Warns naming each key whose early value
    /// differs; a queue keeps the early values, because queue settings are fixed at construction.
    std::shared_ptr<Queue> queueForLog(const SystemLogQueueSettings & settings);

    /// From the log's `startup`, after its flush thread exists. A `Closed` state stays `Closed`.
    void markConsuming() noexcept;
    /// From the log's `shutdown`, and from its destructor after `startup`. Idempotent.
    void markClosed() noexcept;

    /// Whether a producer should build a row at all: false in `Closed`, and in `Early` without a queue or at the
    /// limit. A queue that was taken and has died still counts as present, so the producer builds the row and
    /// drops it at `queue`. Takes no lock; the first refusal at the limit also reports it.
    bool gate() const noexcept;

    /// Whether one more row may be added. In `Early` it reserves one of the limited slots. It refuses `Closed`, `Early`
    /// at the limit, and a queue that never existed or was released. After the log that took the queue is destroyed
    /// in `Early` it still admits, and the producer drops the row when `queue` is null.
    bool admit() noexcept;

    /// Null when no queue exists yet, after a failed early read or `releaseUntakenQueue`, and once the log that took
    /// the queue is destroyed: a producer must check, and hold the result for its `add`.
    std::shared_ptr<Queue> queue() const;

    /// Drops a queue that no log took and prevents any later early installation. A log's queue stays with the log.
    void releaseUntakenQueue() noexcept;

    /// A static of this type calls `releaseUntakenQueue` at exit, because the holder itself is never destroyed.
    class ReleaseAtExit
    {
    public:
        explicit ReleaseAtExit(CasSystemLogQueue & holder_) noexcept
            : holder(holder_)
        {
        }
        ~ReleaseAtExit()
        {
            holder.releaseUntakenQueue();
        }

        ReleaseAtExit(const ReleaseAtExit &) = delete;
        ReleaseAtExit & operator=(const ReleaseAtExit &) = delete;

    private:
        CasSystemLogQueue & holder;
    };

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
    /// Creates the early queue unless one exists or installs are closed. Holds `mutex` while allocating, so two
    /// full reserves never coexist.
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
    std::shared_ptr<Queue> early_queue TSA_GUARDED_BY(mutex);
    std::weak_ptr<Queue> taken_queue TSA_GUARDED_BY(mutex);
    /// Set once a log took a queue or the untaken one was released; no early queue is installed after that.
    bool installs_closed TSA_GUARDED_BY(mutex) = false;
    SystemLogQueueSettings queue_settings TSA_GUARDED_BY(mutex);
    std::atomic<bool> has_queue{false};

    std::atomic<uint64_t> state_and_reserved{0};
    mutable std::atomic<bool> limit_reported{false};

    std::function<void()> early_path_hook_for_test;
};

}
