#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcRoundLogRecord.h>
#include <Interpreters/SystemLog.h>
#include <Core/NamesAndTypes.h>
#include <Core/NamesAndAliases.h>
#include <Storages/ColumnsDescription.h>

#include <map>

namespace DB
{

/// One row of `system.cas_gc_log`. `ContentAddressedMetadataStorage::makeGcRoundLogger` fills the time and
/// thread fields around the scheduler's record.
struct ContentAddressedGarbageCollectionLogElement
{
    time_t event_time = 0;
    Decimal64 event_time_microseconds = 0;
    UInt64 thread_id = 0;
    String thread_name;
    Cas::GcRoundLogRecord record;

    /// The types of `status` and `trigger`, both `LowCardinality(String)`, shared with `system.cas_gc`.
    static DataTypePtr statusDataType();
    static DataTypePtr triggerDataType();
    /// The stored values of `status` and `trigger`.
    static String statusName(Cas::GcRoundLogRecord::Status status);
    static String triggerName(Cas::GcRoundLogRecord::Trigger trigger);

    static std::string name() { return "ContentAddressedGarbageCollectionLog"; }
    static ColumnsDescription getColumnsDescription();
    static NamesAndAliases getNamesAndAliases() { return {}; }
    void appendToBlock(MutableColumns & columns) const;
};

class ContentAddressedGarbageCollectionLog : public SystemLog<ContentAddressedGarbageCollectionLogElement>
{
public:
    using Queue = SystemLogQueue<ContentAddressedGarbageCollectionLogElement>;

    ContentAddressedGarbageCollectionLog(ContextPtr context_, const SystemLogSettings & settings_);

    /// The process-wide queue, created with `settings` if none exists. Defined out of line: a static local in a
    /// header gives every shared object its own copy.
    static std::shared_ptr<Queue> getLogQueue(const SystemLogQueueSettings & settings);
    /// The queue, or null if none was created. Producers add rows only through it.
    static std::shared_ptr<Queue> tryGetLogQueue();
    /// True once the queue exists. Takes no lock and does not throw.
    static bool hasLogQueue() noexcept;
    /// Called when a CAS disk builds its GC round logger, which can be before the system logs exist: creates the
    /// queue in a server whose config has the `cas_gc_log` section, so rows emitted before the log starts are kept.
    static void createLogQueueEarly(const Context & context_);
};

}
