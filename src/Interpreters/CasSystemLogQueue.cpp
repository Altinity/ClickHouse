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

/// The queue keys `createSystemLog` reads, which is not callable from here; `getOrCreate` warns if the two reads differ.
template <typename Element>
SystemLogQueueSettings readQueueSettings(const Poco::Util::AbstractConfiguration & config, const String & section)
{
    using Defaults = SystemLogBase<Element>;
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
    /// Past `max_size` the queue's reserve throws `std::length_error`, which aborts the error report in debug builds.
    if (settings.reserved_size_rows > std::vector<Element>().max_size())
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS, "{}.reserved_size_rows {} is more rows than a queue can hold", section, settings.reserved_size_rows);
    settings.buffer_size_rows_flush_threshold
        = config.getUInt64(section + ".buffer_size_rows_flush_threshold", settings.max_size_rows / 2);
    settings.notify_flush_on_crash = config.getBool(section + ".flush_on_crash", Defaults::shouldNotifyFlushOnCrash());
    settings.turn_off_logger = Defaults::shouldTurnOffLogger();
    return settings;
}

std::vector<std::string_view> differingKeys(const SystemLogQueueSettings & a, const SystemLogQueueSettings & b)
{
    std::vector<std::string_view> keys;
    if (a.database != b.database)
        keys.push_back("database");
    if (a.table != b.table)
        keys.push_back("table");
    if (a.flush_interval_milliseconds != b.flush_interval_milliseconds)
        keys.push_back("flush_interval_milliseconds");
    if (a.max_size_rows != b.max_size_rows)
        keys.push_back("max_size_rows");
    if (a.reserved_size_rows != b.reserved_size_rows)
        keys.push_back("reserved_size_rows");
    if (a.buffer_size_rows_flush_threshold != b.buffer_size_rows_flush_threshold)
        keys.push_back("buffer_size_rows_flush_threshold");
    if (a.notify_flush_on_crash != b.notify_flush_on_crash)
        keys.push_back("flush_on_crash");
    if (a.turn_off_logger != b.turn_off_logger)
        keys.push_back("turn_off_logger");
    return keys;
}

}

template <typename Element>
std::shared_ptr<typename CasSystemLogQueue<Element>::Queue> CasSystemLogQueue<Element>::getOrCreate(const SystemLogQueueSettings & settings)
{
    std::vector<std::string_view> differing;
    std::shared_ptr<Queue> result;
    {
        std::lock_guard lock(mutex);
        if (queue)
        {
            differing = differingKeys(queue_settings, settings);
        }
        else
        {
            auto created = std::make_shared<Queue>(settings);
            queue_settings = settings;
            queue = std::move(created);
            exists_flag.store(true, std::memory_order_release);
        }
        result = queue;
    }
    if (!differing.empty())
        LOG_WARNING(
            queueLogger(),
            "Settings of `{}` differ from those read at the first CAS mount: {}. The queue keeps the first values until restart",
            section,
            fmt::join(differing, ", "));
    return result;
}

template <typename Element>
std::shared_ptr<typename CasSystemLogQueue<Element>::Queue> CasSystemLogQueue<Element>::tryGet() const
{
    std::lock_guard lock(mutex);
    return queue;
}

template <typename Element>
void CasSystemLogQueue<Element>::createEarly(const Context & context)
{
    try
    {
        /// Null after `resetSharedContext`; read first because `getApplicationType` dereferences the shared part.
        const auto config = context.tryGetConfig();
        /// The system logs are created once, so a queue made after that has no log to drain it.
        if (!config || context.hasSystemLogs() || context.getApplicationType() != Context::ApplicationType::SERVER || !config->has(section))
            return;
        getOrCreate(readQueueSettings<Element>(*config, section));
    }
    catch (...)
    {
        tryLogCurrentException(
            queueLogger(), fmt::format("Cannot read section `{}` of the server config; rows emitted before the log starts are not kept", section));
    }
}

template class CasSystemLogQueue<ContentAddressedLogElement>;
template class CasSystemLogQueue<ContentAddressedGarbageCollectionLogElement>;

}
