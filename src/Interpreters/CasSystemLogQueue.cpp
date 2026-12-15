#include <Interpreters/CasSystemLogQueue.h>
#include <Interpreters/ContentAddressedGarbageCollectionLog.h>
#include <Interpreters/ContentAddressedLog.h>
#include <Interpreters/Context.h>
#include <Interpreters/DatabaseCatalog.h>
#include <Common/Exception.h>
#include <Common/logger_useful.h>

#include <Poco/Util/AbstractConfiguration.h>

#include <fmt/ranges.h>

#include <string_view>
#include <vector>

namespace DB
{

namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
}

namespace
{

LoggerPtr queueLogger()
{
    return getLogger("CasSystemLogQueue");
}

}

template <typename Element>
CasSystemLogQueue<Element>::CasSystemLogQueue(const char * prefix_, ProfileEvents::Event limit_reached_event_) noexcept
    : prefix(prefix_)
    , limit_reached_event(limit_reached_event_)
{
}

/// A copy of the queue keys that `createSystemLog` reads; that function is not callable from here.
/// `queueForLog` warns if the two reads disagree.
template <typename Element>
SystemLogQueueSettings CasSystemLogQueue<Element>::readEarlySettings(const Poco::Util::AbstractConfiguration & config) const
{
    using Defaults = SystemLogBase<Element>;
    const String section(prefix);
    SystemLogQueueSettings settings;
    settings.database = DatabaseCatalog::SYSTEM_DATABASE;
    settings.table = config.getString(section + ".table", section);
    settings.flush_interval_milliseconds
        = config.getUInt64(section + ".flush_interval_milliseconds", Defaults::getDefaultFlushIntervalMilliseconds());
    settings.max_size_rows = config.getUInt64(section + ".max_size_rows", Defaults::getDefaultMaxSize());
    if (settings.max_size_rows < 1)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "{}.max_size_rows {} should be 1 at least", section, settings.max_size_rows);
    settings.reserved_size_rows = config.getUInt64(section + ".reserved_size_rows", Defaults::getDefaultReservedSize());
    if (settings.max_size_rows < settings.reserved_size_rows)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "{0}.max_size_rows {1} should be greater or equal to {0}.reserved_size_rows {2}",
            section,
            settings.max_size_rows,
            settings.reserved_size_rows);
    /// The queue reserves this many rows up front; past `max_size` the reserve throws `std::length_error`.
    if (settings.reserved_size_rows > std::vector<Element>().max_size())
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS, "{}.reserved_size_rows {} is more rows than a queue can hold", section, settings.reserved_size_rows);
    settings.buffer_size_rows_flush_threshold
        = config.getUInt64(section + ".buffer_size_rows_flush_threshold", settings.max_size_rows / 2);
    settings.notify_flush_on_crash = config.getBool(section + ".flush_on_crash", Defaults::shouldNotifyFlushOnCrash());
    settings.turn_off_logger = Defaults::shouldTurnOffLogger();
    return settings;
}

template <typename Element>
void CasSystemLogQueue<Element>::installQueue(const SystemLogQueueSettings & settings)
{
    std::lock_guard lock(mutex);
    if (early_queue || installs_closed)
        return;
    /// Both copies are made before either member changes, so a throw leaves no half-installed queue.
    auto staged_settings = settings;
    auto staged_queue = std::make_shared<Queue>(settings);
    early_queue = std::move(staged_queue);
    queue_settings = std::move(staged_settings);
    has_queue.store(true, std::memory_order_release);
}

template <typename Element>
void CasSystemLogQueue<Element>::logFailedRead() const noexcept
{
    try
    {
        /// Not `getCurrentExceptionMessage`: it aborts on a `std::logic_error` in debug and sanitizer builds.
        String message;
        try
        {
            throw;
        }
        catch (const Exception & e)
        {
            message = e.message();
        }
        catch (const std::exception & e)
        {
            message = e.what();
        }
        catch (...)
        {
            message = "unknown exception";
        }
        LOG_ERROR(
            queueLogger(),
            "Cannot read section `{}` of the server config: {}. Its rows emitted before the log starts are not kept",
            prefix,
            message);
    }
    catch (...) // NOLINT(bugprone-empty-catch): a failed diagnostic must not fail the mount or reopen the decision.
    {
    }
}

template <typename Element>
void CasSystemLogQueue<Element>::initEarlyOnce(const Context & context) noexcept
{
    try
    {
        std::call_once(init_flag, [&]
        {
            try
            {
                /// Once the system logs are published, a new queue would have no consumer.
                if (context.hasSystemLogs())
                    return;
                /// Null after the shared context was reset; the owning pointer keeps the config alive while it is read.
                const auto config = context.tryGetConfig();
                if (!config || !config->has(prefix))
                    return;
                installQueue(readEarlySettings(*config));
            }
            catch (...)
            {
                logFailedRead();
            }
        });
    }
    catch (...) // NOLINT(bugprone-empty-catch): the early capture is optional and must not fail a disk mount.
    {
    }
}

template <typename Element>
std::shared_ptr<typename CasSystemLogQueue<Element>::Queue> CasSystemLogQueue<Element>::queueForLog(const SystemLogQueueSettings & settings)
{
    std::vector<std::string_view> differing;
    std::shared_ptr<Queue> result;
    {
        std::lock_guard lock(mutex);
        result = early_queue ? early_queue : taken_queue.lock();
        if (!result)
        {
            /// The settings are copied before either member changes, so a throw leaves the holder as it was.
            auto staged_settings = has_queue.load(std::memory_order_relaxed) ? queue_settings : settings;
            result = std::make_shared<Queue>(staged_settings);
            queue_settings = std::move(staged_settings);
            has_queue.store(true, std::memory_order_release);
        }
        taken_queue = result;
        early_queue.reset();
        installs_closed = true;

        if (queue_settings.database != settings.database)
            differing.push_back("database");
        if (queue_settings.table != settings.table)
            differing.push_back("table");
        if (queue_settings.flush_interval_milliseconds != settings.flush_interval_milliseconds)
            differing.push_back("flush_interval_milliseconds");
        if (queue_settings.max_size_rows != settings.max_size_rows)
            differing.push_back("max_size_rows");
        if (queue_settings.reserved_size_rows != settings.reserved_size_rows)
            differing.push_back("reserved_size_rows");
        if (queue_settings.buffer_size_rows_flush_threshold != settings.buffer_size_rows_flush_threshold)
            differing.push_back("buffer_size_rows_flush_threshold");
        if (queue_settings.notify_flush_on_crash != settings.notify_flush_on_crash)
            differing.push_back("flush_on_crash");
        if (queue_settings.turn_off_logger != settings.turn_off_logger)
            differing.push_back("turn_off_logger");
    }
    if (!differing.empty())
        LOG_WARNING(
            queueLogger(),
            "Settings of `{}` differ from those read at the first CAS mount: {}. The queue keeps the first values until restart",
            prefix,
            fmt::join(differing, ", "));
    return result;
}

template <typename Element>
void CasSystemLogQueue<Element>::markConsuming() noexcept
{
    uint64_t word = state_and_reserved.load(std::memory_order_acquire);
    while (stateOf(word) == State::Early
           && !state_and_reserved.compare_exchange_weak(
               word, wordOf(State::Consuming, reservedOf(word)), std::memory_order_acq_rel, std::memory_order_acquire))
    {
    }
}

template <typename Element>
void CasSystemLogQueue<Element>::markClosed() noexcept
{
    uint64_t word = state_and_reserved.load(std::memory_order_acquire);
    while (!state_and_reserved.compare_exchange_weak(
        word, wordOf(State::Closed, reservedOf(word)), std::memory_order_acq_rel, std::memory_order_acquire))
    {
    }
}

template <typename Element>
void CasSystemLogQueue<Element>::runEarlyPathHook() const noexcept
{
    if (early_path_hook_for_test)
        early_path_hook_for_test();
}

template <typename Element>
void CasSystemLogQueue<Element>::reportLimitReached() const noexcept
{
    if (!limit_reported.exchange(true, std::memory_order_acq_rel))
        ProfileEvents::increment(limit_reached_event);
}

template <typename Element>
void CasSystemLogQueue<Element>::warnLimitReached() const noexcept
{
    try
    {
        LOG_WARNING(
            queueLogger(),
            "Rows of `{}` emitted before the log started reached the limit of {}; later rows are dropped until the log starts",
            prefix,
            max_rows_before_consuming);
    }
    catch (...) // NOLINT(bugprone-empty-catch): the row is admitted whether or not the warning is written.
    {
    }
}

template <typename Element>
bool CasSystemLogQueue<Element>::gate() const noexcept
{
    const uint64_t word = state_and_reserved.load(std::memory_order_acquire);
    if (stateOf(word) != State::Early)
        return stateOf(word) == State::Consuming;
    if (!has_queue.load(std::memory_order_acquire))
        return false;
    if (reservedOf(word) < max_rows_before_consuming)
        return true;
    /// Producers stop building rows here, so `admit` never sees them.
    reportLimitReached();
    return false;
}

template <typename Element>
bool CasSystemLogQueue<Element>::admit() noexcept
{
    if (!has_queue.load(std::memory_order_acquire))
        return false;

    uint64_t word = state_and_reserved.load(std::memory_order_acquire);
    while (true)
    {
        if (stateOf(word) != State::Early)
            return stateOf(word) == State::Consuming;

        runEarlyPathHook();

        if (reservedOf(word) >= max_rows_before_consuming)
        {
            /// Count only a refusal the state still confirms.
            const uint64_t now = state_and_reserved.load(std::memory_order_acquire);
            if (now != word)
            {
                word = now;
                continue;
            }
            reportLimitReached();
            return false;
        }

        /// The compare covers the state too, so a start or close since the read fails it and is re-read.
        if (state_and_reserved.compare_exchange_weak(word, word + 1, std::memory_order_acq_rel, std::memory_order_acquire))
        {
            if (reservedOf(word) + 1 == max_rows_before_consuming)
                warnLimitReached();
            return true;
        }
    }
}

template <typename Element>
std::shared_ptr<typename CasSystemLogQueue<Element>::Queue> CasSystemLogQueue<Element>::queue() const
{
    std::lock_guard lock(mutex);
    if (early_queue)
        return early_queue;
    return taken_queue.lock();
}

template <typename Element>
void CasSystemLogQueue<Element>::releaseUntakenQueue() noexcept
{
    /// Destroyed after `mutex` is unlocked; a producer still in `add` frees it instead.
    std::shared_ptr<Queue> released;
    std::lock_guard lock(mutex);
    installs_closed = true;
    released = std::move(early_queue);
    /// `gate` and `admit` refuse in `Early` without a queue, so producers stop building rows.
    if (released)
        has_queue.store(false, std::memory_order_release);
}

template class CasSystemLogQueue<ContentAddressedLogElement>;
template class CasSystemLogQueue<ContentAddressedGarbageCollectionLogElement>;

}
