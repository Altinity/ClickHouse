#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasEvent.h>
#include <Interpreters/CasSystemLogQueue.h>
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
    ContentAddressedLog(ContextPtr context_, const SystemLogSettings & settings_);
    /// Marks the queue `Closed` if the log started: `SystemLogs` can unwind after its startup loop without `shutdown`.
    ~ContentAddressedLog() override;

    /// The queue admits rows without the early limit once the flush thread exists.
    void startup() override;
    void shutdown() override;
    /// Early rows can wake the flush thread while `SystemLogs` prepares the same table, so the two are serialized.
    void prepareTable() override;

    /// Defined out of line: a static local in a header gives every shared object its own copy.
    static CasSystemLogQueue<ContentAddressedLogElement> & logQueue();

private:
    std::mutex prepare_mutex;
};

}
