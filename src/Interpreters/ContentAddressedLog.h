#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasEvent.h>
#include <Interpreters/SystemLog.h>
#include <Core/NamesAndTypes.h>
#include <Core/NamesAndAliases.h>
#include <Storages/ColumnsDescription.h>
#include <optional>

namespace DB
{

/// One row of `system.cas_log`. `ContentAddressedMetadataStorage::makeCasEventSink` builds it with
/// `fromEvent` and fills the time, query, thread and server fields.
struct ContentAddressedLogElement
{
    time_t event_time = 0;
    Decimal64 event_time_microseconds = 0;
    String query_id;
    UInt64 thread_id = 0;
    String thread_name;
    String disk_name;
    Cas::CasEvent event;

    /// The row of `event`, with `server_root_id` defaulted to `local_server_root_id` and `files` cut to
    /// `max_file_list_entries`.
    static ContentAddressedLogElement fromEvent(Cas::CasEvent event, const String & local_server_root_id, size_t max_file_list_entries);

    static std::string name() { return "ContentAddressedLog"; }
    static ColumnsDescription getColumnsDescription();
    static NamesAndAliases getNamesAndAliases() { return {}; }
    void appendToBlock(MutableColumns & columns) const;
};

class ContentAddressedLog : public SystemLog<ContentAddressedLogElement>
{
public:
    using Queue = SystemLogQueue<ContentAddressedLogElement>;

    ContentAddressedLog(ContextPtr context_, const SystemLogSettings & settings_);

    /// The process-wide queue, created with `settings` if none exists. Defined out of line: a static local in a
    /// header gives every shared object its own copy.
    static std::shared_ptr<Queue> getLogQueue(const SystemLogQueueSettings & settings);
    /// The queue, or null if none was created. Producers add rows only through it.
    static std::shared_ptr<Queue> tryGetLogQueue();
    /// True once the queue exists. Takes no lock and does not throw.
    static bool hasLogQueue() noexcept;
    /// Called at CAS disk mount, before the system logs exist: creates the queue in a server whose config has
    /// the `cas_log` section, so rows emitted before the log starts are kept.
    static void createLogQueueEarly(const Context & context_);
};

}
