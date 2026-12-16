#pragma once

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedExchange.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasLayout.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasPartManifestFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Parts/PartFolderAccess.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasEvent.h>
#include <IO/ReadBufferFromFileView.h>
#include <Common/Logger.h>

#include <limits>
#include <memory>
#include <mutex>

namespace DB::Cas
{

/// What a blob read reports about the file it reads. Copied out of the part folder view so an open buffer does not
/// keep the decoded manifest alive.
struct BlobReadSite
{
    String namespace_;
    String ref_name;
    ManifestRef manifest;
    String file_path;
    BlobRef blob;
    UInt64 blob_size = 0;

    static BlobReadSite of(const PartFolderView & view, const ManifestEntry & entry);
};

/// Turns the object store's "no such key" answer to a read of a blob body into a `BlobRead` row of
/// `system.cas_log` and two counters. Shared by every read buffer of a mounted pool, so the row budget is the
/// pool's; a remount builds a new reporter and a new budget. Its only lock guards the row budget.
class BlobReadReporter
{
public:
    BlobReadReporter(CasEventSink sink_, Layout layout_, String disk_name_);

    /// Counts `e` and, within the row budget, logs it and writes the row, when it is a store "no such key"
    /// answer; any other exception is ignored. Call inside the catch handler of `e`: the classifier reads
    /// the exception being handled. Never throws.
    void report(const std::exception & e, const BlobReadSite & site) noexcept;

    /// True when one more row fits the budget of the window that contains `now_ms` (steady clock, milliseconds).
    /// The windows are fixed: a span that straddles two of them can pass up to twice the budget.
    bool admit(Int64 now_ms) noexcept;

private:
    const CasEventSink sink;
    const Layout layout;
    const String disk_name;
    const LoggerPtr log;

    /// Taken only after a failed read. Holds the window rollover and the admission as one step.
    std::mutex window_mutex;
    /// Start of the current budget window; the first call opens one whatever the clock reads.
    Int64 window_start_ms = std::numeric_limits<Int64>::min() / 2;
    UInt64 rows_in_window = 0;
};

/// The file-view buffer of a blob body read: a plain `ReadBufferFromFileView` that hands the exception of
/// every call reaching the chain below it to the reporter and rethrows it unchanged.
class CasBlobViewReadBuffer final : public ReadBufferFromFileView
{
public:
    CasBlobViewReadBuffer(
        std::unique_ptr<ReadBufferFromFileBase> impl,
        const String & file_name,
        size_t left_bound,
        size_t right_bound,
        BlobReadSite site_,
        std::shared_ptr<BlobReadReporter> reporter_);

    bool nextImpl() override;
    off_t seek(off_t off, int whence) override;
    void setReadUntilPosition(size_t position) override;
    void setReadUntilEnd() override;

private:
    template <typename F>
    decltype(auto) guarded(F && f)
    {
        try
        {
            return f();
        }
        catch (const std::exception & e)
        {
            reporter->report(e, site);
            throw;
        }
    }

    const BlobReadSite site;
    const std::shared_ptr<BlobReadReporter> reporter;
};

/// The factory `getBlobViewPlan` puts in the plan. Copies what the reads report out of `view` and `entry`, and keeps
/// neither; returns an empty factory when `reporter` is null.
IContentAddressedExchange::BlobViewFactory makeBlobViewFactory(
    const std::shared_ptr<const PartFolderView> & view, const ManifestEntry * entry, std::shared_ptr<BlobReadReporter> reporter);

}
