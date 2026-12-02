#include <Processors/Formats/Impl/Parquet/ReadCommon.h>

#include <Common/futex.h>
#include <Formats/FormatParserSharedResources.h>

#include <algorithm>
#include <chrono>

namespace DB::Parquet
{

namespace
{

/// `wait_for` takes a `UInt64`, and a setting can hold any value (for example, the maximum as a way to say
/// "never"). Converting it to the signed milliseconds of `std::chrono` makes it negative, and adding it to
/// the current time of the nanosecond clock overflows. Either way the deadline would land in the past, and
/// the wait would end at once instead of never. A year is already "never" for a read.
constexpr UInt64 MAX_WAIT_MS = 365ull * 24 * 3600 * 1000;

}

SharedResourcesExt::Limits SharedResourcesExt::getLimitsPerReader(const FormatParserSharedResources & parser_shared_resources, double memory_fraction, double thread_fraction)
{
    const SharedResourcesExt & ext = *static_cast<const SharedResourcesExt *>(parser_shared_resources.opaque.get());
    size_t n = parser_shared_resources.num_streams.load(std::memory_order_relaxed);
    /// Split each budget across the files read in parallel.
    memory_fraction /= static_cast<double>(std::max(n, size_t(1)));
    thread_fraction /= static_cast<double>(std::max(n, size_t(1)));
    return Limits {
        .memory_low_watermark = size_t(ext.total_memory_low_watermark * memory_fraction),
        .memory_high_watermark = size_t(ext.total_memory_high_watermark * memory_fraction),
        .parsing_threads = size_t(std::max(std::lround(parser_shared_resources.parsing_runner.getMaxThreads() * thread_fraction + .5), 1l))};
}

HedgeSlot::HedgeSlot(std::shared_ptr<std::atomic<size_t>> counter_)
    : counter(std::move(counter_)), previous(counter->fetch_add(1, std::memory_order_acq_rel))
{
}

HedgeSlot::~HedgeSlot()
{
    counter->fetch_sub(1, std::memory_order_acq_rel);
}

std::shared_ptr<HedgeSlot> HedgeSlot::tryAcquire(std::shared_ptr<std::atomic<size_t>> counter, size_t max_inflight)
{
    /// Count first and check after, so that two concurrent callers can't both take the last slot. A caller that
    /// is over the cap gives its count back through the destructor, the same way as a finished hedge does.
    std::shared_ptr<HedgeSlot> slot(new HedgeSlot(std::move(counter)));
    if (max_inflight > 0 && slot->previous >= max_inflight)
        return nullptr;
    return slot;
}

#ifdef OS_LINUX

bool CompletionNotification::check() const
{
    return val.load(std::memory_order_acquire) == NOTIFIED;
}

void CompletionNotification::wait()
{
    UInt32 n = val.load(std::memory_order_acquire);
    if (n == NOTIFIED)
        return; // fast path
    if (n == EMPTY)
    {
        if (!val.compare_exchange_strong(n, WAITING))
        {
            if (n == NOTIFIED)
                return;
            chassert(n == WAITING);
        }
    }
    while (true)
    {
        futexWait(&val, WAITING);
        n = val.load();
        if (n == NOTIFIED)
            return;
        chassert(n == WAITING);
    }
}

void CompletionNotification::notify()
{
    UInt32 n = val.exchange(NOTIFIED);
    /// If there were no wait() calls before the notify() call, avoid the syscall.
    if (n == WAITING)
        futexWake(&val, INT32_MAX);
}

bool CompletionNotification::wait_for(UInt64 timeout_ms)
{
    UInt32 n = val.load(std::memory_order_acquire);
    if (n == NOTIFIED)
        return true;
    if (n == EMPTY)
    {
        if (!val.compare_exchange_strong(n, WAITING))
        {
            if (n == NOTIFIED)
                return true;
            chassert(n == WAITING);
        }
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::min(timeout_ms, MAX_WAIT_MS));
    while (true)
    {
        n = val.load();
        if (n == NOTIFIED)
            return true;
        chassert(n == WAITING);
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
            return false;
        const UInt64 remaining_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now).count();
        futexTimedWait(&val, WAITING, remaining_ns); // may wake spuriously / on partial timeout; loop re-checks
    }
}

#else

bool CompletionNotification::check() const
{
    return notified.load();
}

void CompletionNotification::wait()
{
    if (!check())
        future.wait();
}

void CompletionNotification::notify()
{
    if (!notified.exchange(true))
        promise.set_value();
}

bool CompletionNotification::wait_for(UInt64 timeout_ms)
{
    if (check())
        return true;
    return future.wait_for(std::chrono::milliseconds(std::min(timeout_ms, MAX_WAIT_MS))) == std::future_status::ready;
}

#endif

}
