#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Parts/CasBlobViewReadBuffer.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasBlobDigest.h>
#include <IO/ReadPipeline.h>
#include <Common/Exception.h>
#include <Common/LockMemoryExceptionInThread.h>
#include <Common/ProfileEvents.h>
#include <Common/logger_useful.h>

#include <chrono>
#include <type_traits>

namespace ProfileEvents
{
extern const Event CASBlobReadAbsent;
extern const Event CASBlobReadAbsentRowsSuppressed;
}

namespace DB::Cas
{

static_assert(
    std::is_same_v<IContentAddressedExchange::BlobViewFactory, ReadPipeline::FileViewFactory>,
    "the factory of the plan must be handed to `ReadPipeline::needFileView` without re-wrapping");

namespace
{

constexpr UInt64 ROWS_PER_WINDOW = 16;
constexpr Int64 WINDOW_MS = 60000;

Int64 nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

}

BlobReadReporter::BlobReadReporter(CasEventSink sink_, Layout layout_, String disk_name_)
    : sink(std::move(sink_)), layout(std::move(layout_)), disk_name(std::move(disk_name_)), log(getLogger("CasBlobRead"))
{
}

/// Each window admits `ROWS_PER_WINDOW` rows. A span that straddles a boundary can pass up to
/// `2 * ROWS_PER_WINDOW`: a full old window, then a full new one.
bool BlobReadReporter::admit(Int64 now_ms) noexcept
{
    Int64 start = window_start_ms.load(std::memory_order_relaxed);
    if (now_ms - start >= WINDOW_MS && window_start_ms.compare_exchange_strong(start, now_ms))
        rows_in_window.store(0, std::memory_order_relaxed);
    return rows_in_window.fetch_add(1, std::memory_order_relaxed) < ROWS_PER_WINDOW;
}

void BlobReadReporter::report(const std::exception & e, const PartFolderView & view, const ManifestEntry & entry) noexcept
{
    /// The reader's own exception is in flight: nothing here may replace it, not even a memory limit.
    LockMemoryExceptionInThread lock_memory_tracker(VariableContext::Global);
    try
    {
        if (!isStoreKeyAbsentAnswer(e))
            return;
        ProfileEvents::increment(ProfileEvents::CASBlobReadAbsent);
        if (!admit(nowMs()))
        {
            ProfileEvents::increment(ProfileEvents::CASBlobReadAbsentRowsSuppressed);
            return;
        }

        /// An S3 "no such key" answer is always a `DB::Exception`.
        const auto & exception = dynamic_cast<const Exception &>(e);
        const String message = exception.message();
        const String blob_hash = blobIdOf(entry.ref);
        const String object_key = layout.blobKey(entry.ref);
        LOG_ERROR(log,
            "Disk {}: blob body is absent from the object store, namespace {}, part {}, file {}, blob {}, key {}: {}",
            disk_name, view.refKey().ns.string(), view.refKey().ref, entry.path, blob_hash, object_key, message);

        sink.emitContained([&](CasEvent & event)
        {
            classifyEvent(event, CasLogEventType::BlobRead, CasEventStatus::Failed, CasReasonCode::ObjectAbsent);
            event.namespace_ = view.refKey().ns.string();
            event.ref_name = view.refKey().ref;
            event.manifest_id = manifestRefDebugString(view.manifestId().ref);
            event.blob_hash = blob_hash;
            event.object_key = object_key;
            event.payload_bytes = entry.blob_size;
            event.files_count = 1;
            event.files.push_back(CasLogFile{entry.path, CasLogFileStorage::Blob, entry.blob_size, blob_hash});
            event.error_code = exception.code();
            event.error = message;
        });
    }
    catch (...)
    {
        logDroppedEvent();
    }
}

CasBlobViewReadBuffer::CasBlobViewReadBuffer(
    std::unique_ptr<ReadBufferFromFileBase> impl,
    const String & file_name,
    size_t left_bound,
    size_t right_bound,
    std::shared_ptr<const PartFolderView> view_,
    const ManifestEntry * entry_,
    std::shared_ptr<BlobReadReporter> reporter_)
    : ReadBufferFromFileView(std::move(impl), file_name, left_bound, right_bound)
    , view(std::move(view_))
    , entry(entry_)
    , reporter(std::move(reporter_))
{
}

bool CasBlobViewReadBuffer::nextImpl()
{
    return guarded([&] { return ReadBufferFromFileView::nextImpl(); });
}

off_t CasBlobViewReadBuffer::seek(off_t off, int whence)
{
    return guarded([&] { return ReadBufferFromFileView::seek(off, whence); });
}

void CasBlobViewReadBuffer::setReadUntilPosition(size_t position)
{
    guarded([&] { ReadBufferFromFileView::setReadUntilPosition(position); });
}

void CasBlobViewReadBuffer::setReadUntilEnd()
{
    guarded([&] { ReadBufferFromFileView::setReadUntilEnd(); });
}

IContentAddressedExchange::BlobViewFactory makeBlobViewFactory(
    std::shared_ptr<const PartFolderView> view_, const ManifestEntry * entry_, std::shared_ptr<BlobReadReporter> reporter_)
{
    if (!reporter_)
        return {};
    /// An open buffer keeps the whole decoded manifest alive. In the default configuration the manifest decode cache
    /// shares it, so nothing extra is held; with the cache disabled each open buffer holds its own decode.
    return [view = std::move(view_), entry = entry_, reporter = std::move(reporter_)](
               std::unique_ptr<ReadBufferFromFileBase> impl, const String & file_name, size_t left_bound, size_t right_bound)
               -> std::unique_ptr<ReadBufferFromFileView>
    {
        return std::make_unique<CasBlobViewReadBuffer>(std::move(impl), file_name, left_bound, right_bound, view, entry, reporter);
    };
}

}
