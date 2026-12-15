#include <Interpreters/ContentAddressedLog.h>
#include <base/EnumReflection.h>
#include <base/getFQDNOrHostName.h>
#include <Columns/ColumnArray.h>
#include <Columns/ColumnNullable.h>
#include <DataTypes/DataTypeArray.h>
#include <DataTypes/DataTypeDate.h>
#include <DataTypes/DataTypeDateTime.h>
#include <DataTypes/DataTypeDateTime64.h>
#include <DataTypes/DataTypeEnum.h>
#include <DataTypes/DataTypeLowCardinality.h>
#include <DataTypes/DataTypeNullable.h>
#include <DataTypes/DataTypeString.h>
#include <DataTypes/DataTypesNumber.h>
#include <Common/DateLUTImpl.h>

#include <cstddef>
#include <new>

namespace ProfileEvents
{
    extern const Event CASLogEarlyLimitReached;
}

namespace DB
{

namespace
{

using Cas::CasReasonCode;

template <typename E>
DataTypePtr enumDataType()
{
    DataTypeEnum8::Values values;
    for (const auto & [value, name] : magic_enum::enum_entries<E>())
        values.emplace_back(String(name), static_cast<Int8>(value));
    return std::make_shared<DataTypeEnum8>(std::move(values));
}

template <typename T>
void insertNullable(IColumn & column, const std::optional<T> & value)
{
    if (value)
        column.insert(static_cast<UInt64>(*value));
    else
        column.insertDefault();
}

String reasonName(CasReasonCode reason)
{
    return reason == CasReasonCode::None ? String() : String(magic_enum::enum_name(reason));
}

}

ContentAddressedLogElement ContentAddressedLogElement::fromEvent(
    Cas::CasEvent event, const String & local_server_root_id, size_t max_file_list_entries)
{
    if (event.server_root_id.empty())
        event.server_root_id = local_server_root_id;
    if (event.files.size() > max_file_list_entries)
    {
        event.is_files_truncated = true;
        event.files.resize(max_file_list_entries);
    }
    ContentAddressedLogElement element;
    element.event = std::move(event);
    return element;
}

ColumnsDescription ContentAddressedLogElement::getColumnsDescription()
{
    auto lc_string = std::make_shared<DataTypeLowCardinality>(std::make_shared<DataTypeString>());
    auto string = std::make_shared<DataTypeString>();
    auto uint64 = std::make_shared<DataTypeUInt64>();
    auto uint8 = std::make_shared<DataTypeUInt8>();
    auto nullable_uint64 = std::make_shared<DataTypeNullable>(uint64);
    auto nullable_uint8 = std::make_shared<DataTypeNullable>(uint8);
    auto file_storage = std::make_shared<DataTypeEnum8>(DataTypeEnum8::Values{
        {"inline", static_cast<Int8>(Cas::CasLogFileStorage::Inline)},
        {"blob", static_cast<Int8>(Cas::CasLogFileStorage::Blob)}});
    return ColumnsDescription
    {
        {"hostname", lc_string, "Host name of the server that made the row."},
        {"event_date", std::make_shared<DataTypeDate>(), "Event date."},
        {"event_time", std::make_shared<DataTypeDateTime>(), "Event time."},
        {"event_time_microseconds", std::make_shared<DataTypeDateTime64>(6), "Event time with microseconds."},
        {"query_id", string, "Query that caused the event; empty on a background thread (GC, lease renewer)."},
        {"thread_id", uint64, "OS thread that made the row."},
        {"thread_name", string, "Name of the thread that made the row."},
        {"event_type", lc_string, "What happened: the object first, the action second."},
        {"status", enumDataType<Cas::CasEventStatus>(), "Ok: done. Skipped: not attempted, for `reason`. Conflict: another actor's state prevented it. Deferred: not done now, retried without intervention. Failed: an error, including established corruption."},
        {"reason", lc_string, "The condition that gave the event its status; empty when there is none beyond the event itself."},
        {"error_code", std::make_shared<DataTypeInt32>(), "Exception code of a `Failed` row, or of a `Conflict` that has one; 0 otherwise, including a `Failed` row with a `reason` and no exception."},
        {"error", string, "Runtime detail of the event, such as an exception message; empty if none."},
        {"disk_name", lc_string, "Content-addressed disk the event belongs to."},
        {"server_root_id", lc_string, "Server root the event is about: a fenced or removed pool member on those rows, otherwise the server that made the row."},
        {"namespace", lc_string, "Namespace of the table the event concerns; empty if none."},
        {"namespace_life_id", string, "Incarnation of the namespace, 32 lowercase hex characters."},
        {"ref_name", string, "Part name (ref) the event concerns; the new name on a `RefMove`. Empty if none."},
        {"manifest_id", string, "Manifest, as `<writer_epoch>:<build_sequence>:<manifest_ordinal>`; unique within `namespace`."},
        {"build_id", string, "Part write the event belongs to, 32 lowercase hex characters."},
        {"ref_log_id", string, "Ref-log record, as `<writer_epoch>-<ref_sequence>` in 16 lowercase hex digits each."},
        {"blob_hash", string, "Blob content hash as `<algorithm>:<hex>`."},
        {"object_key", string, "Store key of the object involved."},
        {"object_version", string, "Version of the stored object involved, as `<dialect>:<value>`."},
        {"writer_epoch", uint64, "Writer epoch the operation claims or works in; 0 if none."},
        {"old_ref_name", string, "Previous part name of a `RefMove`."},
        {"old_manifest_id", string, "Manifest a `RefRepoint` replaced, in the form of `manifest_id`."},
        {"old_object_version", string, "Earlier version of the object, in the form of `object_version`."},
        {"old_writer_epoch", uint64, "Writer epoch that occupied the mount slot, on a mount conflict or reclaim; 0 if none."},
        {"gc_round_number", uint64, "GC round; 0 outside GC."},
        {"gc_round_attempt_id", string, "GC round attempt, as in `system.cas_gc_log`; empty outside a round attempt."},
        {"gc_condemn_round_number", uint64, "GC round that condemned the blob; 0 if none."},
        {"remount_number", uint64, "Ordinal of the remount the event belongs to; 0 outside a remount."},
        {"lease_renewal_number", uint64, "Sequence of the mount lease renewal; 0 if none."},
        {"lease_write_id", string, "Write attempt of the mount lease renewal."},
        {"payload_bytes", nullable_uint64, "Data bytes the object carries. On a manifest row whose `files` is not cut, `payload_bytes = arraySum(files.payload_bytes)`. NULL when not known."},
        {"stored_bytes", nullable_uint64, "Bytes stored: for a blob `payload_bytes` plus the blob header, for a manifest its encoded body. NULL when not known."},
        {"duration_microseconds", nullable_uint64, "Duration of the operation; measured with millisecond precision. NULL when not measured."},
        {"attempts", nullable_uint64, "Attempts the operation took. On a `BlobWrite`, `BlobReuse` and `BlobIntentObserve`: publication requests (`PUT`) sent so far, NULL when none. NULL when not counted."},
        {"head_attempts", nullable_uint64, "Blob events only: `HEAD` requests sent before the upload, over all publication attempts of the blob; `2` also follows an ordinary store error. NULL on other events."},
        {"is_head_first_attempt_timed_out", nullable_uint8, "Blob events only: 1 if the first attempt of a `HEAD` of the blob was cut by the first-attempt timeout and reissued at once, 0 if not. NULL on other events."},
        {"transport", lc_string, "How a `BlobWrite` sent the body: `streaming` or `server_side_copy`."},
        {"files_count", uint64, "Files of the manifest; the full count, also when `files` is cut."},
        {"is_files_truncated", uint8, "1 when `files` was cut to `cas_log_max_manifest_entries`."},
        {"files.name", std::make_shared<DataTypeArray>(string), "Path of each file of the manifest, at most `cas_log_max_manifest_entries`."},
        {"files.storage", std::make_shared<DataTypeArray>(file_storage), "Where the file's bytes live: `inline` in the manifest or in a `blob`."},
        {"files.payload_bytes", std::make_shared<DataTypeArray>(uint64), "Data bytes of the file."},
        {"files.blob_hash", std::make_shared<DataTypeArray>(string), "Blob hash of a `blob` file; empty for an `inline` file."},
    };
}

void ContentAddressedLogElement::appendToBlock(MutableColumns & columns) const
{
    const auto & e = event;
    size_t i = 0;
    columns[i++]->insert(getFQDNOrHostName());
    columns[i++]->insert(DateLUT::instance().toDayNum(event_time).toUnderType());
    columns[i++]->insert(event_time);
    columns[i++]->insert(event_time_microseconds);
    columns[i++]->insert(query_id);
    columns[i++]->insert(thread_id);
    columns[i++]->insert(thread_name);
    columns[i++]->insert(String(magic_enum::enum_name(e.event_type)));
    columns[i++]->insert(static_cast<Int8>(e.status));
    columns[i++]->insert(reasonName(e.reason));
    columns[i++]->insert(e.error_code);
    columns[i++]->insert(e.error);
    columns[i++]->insert(disk_name);
    columns[i++]->insert(e.server_root_id);
    columns[i++]->insert(e.namespace_);
    columns[i++]->insert(e.namespace_life_id);
    columns[i++]->insert(e.ref_name);
    columns[i++]->insert(e.manifest_id);
    columns[i++]->insert(e.build_id);
    columns[i++]->insert(e.ref_log_id);
    columns[i++]->insert(e.blob_hash);
    columns[i++]->insert(e.object_key);
    columns[i++]->insert(e.object_version);
    columns[i++]->insert(e.writer_epoch);
    columns[i++]->insert(e.old_ref_name);
    columns[i++]->insert(e.old_manifest_id);
    columns[i++]->insert(e.old_object_version);
    columns[i++]->insert(e.old_writer_epoch);
    columns[i++]->insert(e.gc_round_number);
    columns[i++]->insert(e.gc_round_attempt_id);
    columns[i++]->insert(e.gc_condemn_round_number);
    columns[i++]->insert(e.remount_number);
    columns[i++]->insert(e.lease_renewal_number);
    columns[i++]->insert(e.lease_write_id);
    insertNullable(*columns[i++], e.payload_bytes);
    insertNullable(*columns[i++], e.stored_bytes);
    insertNullable(*columns[i++], e.duration_microseconds);
    insertNullable(*columns[i++], e.attempts);
    insertNullable(*columns[i++], e.head_attempts);
    insertNullable(*columns[i++], e.is_head_first_attempt_timed_out);
    columns[i++]->insert(e.transport);
    columns[i++]->insert(e.files_count);
    columns[i++]->insert(static_cast<UInt8>(e.is_files_truncated));
    Array names;
    Array storages;
    Array payload_bytes;
    Array blob_hashes;
    names.reserve(e.files.size());
    storages.reserve(e.files.size());
    payload_bytes.reserve(e.files.size());
    blob_hashes.reserve(e.files.size());
    for (const auto & file : e.files)
    {
        names.emplace_back(file.name);
        storages.emplace_back(static_cast<Int8>(file.storage));
        payload_bytes.emplace_back(file.payload_bytes);
        blob_hashes.emplace_back(file.blob_hash);
    }
    columns[i++]->insert(names);
    columns[i++]->insert(storages);
    columns[i++]->insert(payload_bytes);
    columns[i++]->insert(blob_hashes);
}

ContentAddressedLog::ContentAddressedLog(ContextPtr context_, const SystemLogSettings & settings_)
    : SystemLog<ContentAddressedLogElement>(context_, settings_, logQueue().queueForLog(settings_.queue_settings))
{
}

ContentAddressedLog::~ContentAddressedLog()
{
    if (logQueue().state() == CasSystemLogQueue<ContentAddressedLogElement>::State::Consuming)
        logQueue().markClosed();
    /// The flush thread can hold `prepare_mutex`; join it before that member is destroyed.
    stopFlushThread();
}

void ContentAddressedLog::startup()
{
    SystemLog<ContentAddressedLogElement>::startup();
    logQueue().markConsuming();
}

void ContentAddressedLog::shutdown()
{
    logQueue().markClosed();
    SystemLog<ContentAddressedLogElement>::shutdown();
}

void ContentAddressedLog::prepareTable()
{
    std::lock_guard lock(prepare_mutex);
    SystemLog<ContentAddressedLogElement>::prepareTable();
}

CasSystemLogQueue<ContentAddressedLogElement> & ContentAddressedLog::logQueue()
{
    /// Never destroyed: a pool thread can still deliver a row while statics are destroyed at exit.
    alignas(CasSystemLogQueue<ContentAddressedLogElement>) static std::byte storage[sizeof(CasSystemLogQueue<ContentAddressedLogElement>)];
    static auto * const instance = new (storage) CasSystemLogQueue<ContentAddressedLogElement>("cas_log", ProfileEvents::CASLogEarlyLimitReached);
    /// A queue no log took must not outlive statics: its logger would keep the server log channel open forever.
    static const CasSystemLogQueue<ContentAddressedLogElement>::ReleaseAtExit release_at_exit(*instance);
    return *instance;
}

}
