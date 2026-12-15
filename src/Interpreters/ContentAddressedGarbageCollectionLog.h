#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcRoundLogRecord.h>
#include <Interpreters/CasSystemLogQueue.h>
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

    /// The types of `status` (`Enum8`) and `trigger` (`LowCardinality(String)`), shared with `system.cas_gc`.
    static DataTypePtr statusDataType();
    static DataTypePtr triggerDataType();
    /// The stored value of `trigger`.
    static String triggerName(Cas::GcRoundLogRecord::Trigger trigger);

    static std::string name() { return "ContentAddressedGarbageCollectionLog"; }
    static ColumnsDescription getColumnsDescription();
    static NamesAndAliases getNamesAndAliases() { return {}; }
    void appendToBlock(MutableColumns & columns) const;
};

class ContentAddressedGarbageCollectionLog : public SystemLog<ContentAddressedGarbageCollectionLogElement>
{
public:
    ContentAddressedGarbageCollectionLog(ContextPtr context_, const SystemLogSettings & settings_);
    /// Marks the queue `Closed` if the log started: `SystemLogs` can unwind after its startup loop without `shutdown`.
    ~ContentAddressedGarbageCollectionLog() override;

    /// The queue admits rows without the early limit once the flush thread exists.
    void startup() override;
    void shutdown() override;
    /// Early rows can wake the flush thread while `SystemLogs` prepares the same table, so the two are serialized.
    void prepareTable() override;

    /// Defined out of line: a static local in a header gives every shared object its own copy.
    static CasSystemLogQueue<ContentAddressedGarbageCollectionLogElement> & logQueue();

private:
    std::mutex prepare_mutex;
};

}
