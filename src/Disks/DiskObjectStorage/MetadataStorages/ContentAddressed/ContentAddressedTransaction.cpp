#include "config.h"

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedTransaction.h>
#if USE_AWS_S3
#include <Disks/DiskObjectStorage/ObjectStorages/S3/S3ObjectStorage.h>
#endif
#include <Disks/IDisk.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasUploadGuard.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasBlobEnvelopeFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasTypes.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasInlineCandidateWriteBuffer.h>
#include <IO/ReadBuffer.h>
#include <IO/ReadBufferFromFile.h>
#include <IO/ReadBufferFromFileView.h>
#include <IO/ReadBufferFromMemory.h>
#include <IO/WriteBufferFromFile.h>
#include <IO/copyData.h>
#include <Disks/IO/WriteBufferInlineOrBlob.h>
#include <Disks/IDiskTransaction.h>
#include <Common/thread_local_rng.h>
#include <Common/config_version.h>
#include <algorithm>
#include <filesystem>
#include <unordered_set>
#include <Common/CurrentMetrics.h>
#include <Common/CurrentThread.h>
#include <Common/Exception.h>
#include <Common/HashTable/Hash.h>
#include <Common/getRandomASCIIString.h>
#include <Common/logger_useful.h>
#include <Common/ProfileEvents.h>
#include <Common/ThreadPool.h>
#include <Common/setThreadName.h>
#include <Common/threadPoolCallbackRunner.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasBlobUploadPool.h>
#include <base/defines.h>
#include <base/hex.h>
#include <base/scope_guard.h>
#include <ctime>
#include <map>
#include <optional>
#include <span>
#include <vector>

namespace ProfileEvents
{
    extern const Event CASBlobUploadFanoutBatches;
    extern const Event CASBlobUploadFanoutTasks;
    extern const Event CASManifestInlineEntriesSelectedForBlob;
}

namespace CurrentMetrics
{
    extern const Metric IsServerShuttingDown;
}

namespace fs = std::filesystem;

namespace DB
{
namespace ErrorCodes
{
    extern const int ABORTED;
    extern const int CORRUPTED_DATA;
    extern const int FILE_DOESNT_EXIST;
    extern const int LOGICAL_ERROR;
    extern const int LIMIT_EXCEEDED;
    extern const int NOT_IMPLEMENTED;
}
}

namespace DB::Cas
{

namespace
{

bool hasSuffix(std::string_view s, std::string_view suffix)
{
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

/// True when the removal is retried after a restart, so server shutdown may stop it: today only the catalog's drop
/// worker removes an `Atomic` table directory without a query. A new such caller must requeue a failed removal.
bool tableRemovalResumesAfterRestart(const std::string & path)
{
    return endsWithTableUuidPair(path) && !CurrentThread::tryGetQueryContext();
}

}

std::unique_ptr<ReadBuffer> openLocalStagedBlobPayload(const std::string & path, uint64_t payload_size)
{
    return std::make_unique<ReadBufferFromFile>(path, blob_publication_detail::blobTransferBufferSize(payload_size));
}

bool partFileMustStayBlob(std::string_view file_name)
{
    auto basename = file_name;
    if (const auto separator = basename.find_last_of('/'); separator != std::string_view::npos)
        basename.remove_prefix(separator + 1);

    if (basename == "data.packed" || basename == "data.packed.tmp")
        return true;
    if (file_name == "primary.idx")
        return true;
    for (std::string_view suffix : {".bin", ".mrk", ".mrk2", ".mrk3", ".cmrk", ".cmrk2", ".cmrk3"})
        if (hasSuffix(file_name, suffix))
            return true;
    return false;
}

}

namespace DB
{

namespace
{

[[noreturn]] void notYet(const char * op)
{
    /// These operations are part of the generic disk-transaction interface but have no
    /// content-addressed equivalent or are not wired for this storage yet. Keep the message
    /// self-explanatory because it is visible to operators.
    throw Exception(ErrorCodes::NOT_IMPLEMENTED,
        "The operation '{}' is not implemented for a content-addressed disk: it belongs to the "
        "generic disk-transaction surface that the content-addressed write path does not use. "
        "Hitting it usually means the disk is wrapped by a layer that bypasses the "
        "content-addressed write path.", op);
}

/// Capacity reserved for new inline candidates across all parts of one transaction.
constexpr size_t INLINE_WRITE_MEMORY_LIMIT = 16ULL << 20;

/// Destroy the underlying reader before releasing its source. A remote seek can start a new GET.
struct StagedPayloadOwner
{
    std::shared_ptr<const void> source;
};

template <typename Reader>
class ReaderWithStagedPayload final : private StagedPayloadOwner, public Reader
{
public:
    template <typename... Args>
    ReaderWithStagedPayload(std::shared_ptr<const void> source_, Args &&... args)
        : StagedPayloadOwner{std::move(source_)}, Reader(std::forward<Args>(args)...) {}
};

bool hasTopLevelFile(const std::vector<Cas::ManifestEntry> & entries)
{
    return std::any_of(entries.begin(), entries.end(),
        [](const Cas::ManifestEntry & e) { return e.path.find('/') == std::string::npos; });
}

}

ContentAddressedTransaction::ContentAddressedTransaction(ContentAddressedMetadataStorage & metadata_storage_)
    : metadata_storage(metadata_storage_)
    , inline_write_budget(std::make_shared<Cas::InlineWriteMemoryBudget>(INLINE_WRITE_MEMORY_LIMIT))
{
}

ContentAddressedTransaction::~ContentAddressedTransaction()
{
    /// On abort this is the cleanup of local and S3 staging. After a commit it finds nothing left,
    /// except when the commit published some parts and then threw.
    releaseStagedFiles();

    /// An uncommitted transaction's uploads become min_active_build_sequence-spared debris: abandon every
    /// still-open PartWriteTxn so its build_seq is retired. This replaces the former pin machinery.
    if (committed)
        return;

    /// No refs are published before `commit`; moving a part from a temporary to a final path is only
    /// a re-key in this overlay. An abandoned transaction therefore has no early-published ref to
    /// compensate for; it only needs to abandon still-open builds below.
    for (auto & [key, st] : parts)
    {
        if (!st.build)
            continue;
        try
        {
            st.build->abandon();
        }
        catch (...)
        {
            /// A destructor must not throw. But a failed abandon can leave a LIVE-epoch precommit
            /// binding that neither GC nor the (prior-epoch-scoped) stale-precommit sweep reclaims
            /// until this mount remounts -- that must be diagnosable, not silently swallowed.
            tryLogCurrentException(getLogger("ContentAddressedTransaction"),
                                   "abandoning a build during transaction destruction "
                                   "(a live precommit binding may persist until remount)");
        }
    }
}

ContentAddressedTransaction::PartStaging &
ContentAddressedTransaction::stagingFor(const ContentAddressedMetadataStorage::Route & r)
{
    const auto key = std::make_pair(r.ns.string(), r.ref);
    auto it = parts.find(key);
    if (it != parts.end())
        return it->second;
    /// Reading through `getView` leaves the retained view behind, so the unlink burst's memoized
    /// ForceFresh proof (`force_fresh_validated_refs`) can start from this read instead of repeating it.
    /// The record is inserted only after the read succeeds, so a throwing `getView` leaves no empty record.
    std::optional<Cas::ManifestRef> base;
    if (const auto view = metadata_storage.partAccess()->getView({r.ns, r.ref}, Cas::Freshness::ForceFresh))
    {
        base = view->manifestId().ref;
        force_fresh_validated_refs.insert(r.refKey().cacheKey());
    }
    PartStaging & st = parts[key];
    st.base_manifest_ref = base;
    return st;
}

Cas::PartWriteTxn & ContentAddressedTransaction::buildFor(
    const ContentAddressedMetadataStorage::Route & r, PartStaging & st)
{
    if (!st.build)
        st.build = metadata_storage.store()->beginPartWrite(
            Cas::PartWriteInfo{.intended_ref = r.ns.string() + "/" + r.ref,
                           .intended_namespace = r.ns, .op = Cas::ProvenanceOp::Insert});
    return *st.build;
}

ContentAddressedTransaction::PartStaging * ContentAddressedTransaction::findStaging(
    const ContentAddressedMetadataStorage::Route & r)
{
    auto it = parts.find({r.ns.string(), r.ref});
    return it == parts.end() ? nullptr : &it->second;
}

namespace
{
void tryRemoveStagingObject(const ObjectStoragePtr & storage, const String & staging_object_key) noexcept
{
    try
    {
        storage->removeObjectIfExists(StoredObject(staging_object_key));
    }
    catch (...)
    {
        tryLogCurrentException(getLogger("ContentAddressedTransaction"), "removing a private staging object");
    }
}
}

ContentAddressedTransaction::StagedPartFilePayload::~StagedPartFilePayload()
{
    if (!registered || in_memory_payload || adopt_storage)
        return;
    if (remote_storage)
        tryRemoveStagingObject(remote_storage, staging_path);
    else
    {
        std::error_code ec;
        fs::remove(staging_path, ec);
    }
}

void ContentAddressedTransaction::releaseStagedFiles() noexcept
{
    for (auto & [key, st] : parts)
        st.staged_payloads_by_path.clear();
}

ContentAddressedTransaction::StagedPartFilePayloadPtr ContentAddressedTransaction::findStagedPayload(const PartStaging & st, const String & path)
{
    const auto it = st.staged_payloads_by_path.find(path);
    return it == st.staged_payloads_by_path.end() ? nullptr : it->second;
}

namespace
{
void replaceManifestEntry(std::vector<Cas::ManifestEntry> & entries, Cas::ManifestEntry && entry, auto && update_source_maps)
{
    auto it = std::ranges::find(entries, entry.path, &Cas::ManifestEntry::path);
    const bool inserted = it == entries.end();
    if (inserted)
    {
        entries.emplace_back();
        it = std::prev(entries.end());
    }

    /// Installing a new source can allocate. Keep the previous entry intact until that succeeds.
    try
    {
        update_source_maps(entry.path);
    }
    catch (...)
    {
        if (inserted)
            entries.pop_back();
        throw;
    }
    *it = std::move(entry);
}
}

void ContentAddressedTransaction::putCopiedInlineEntry(PartStaging & part_staging, Cas::ManifestEntry && entry)
{
    chassert(entry.placement == Cas::EntryPlacement::Inline);

    replaceManifestEntry(part_staging.entries, std::move(entry), [&](const String & path)
    {
        part_staging.staged_payloads_by_path.erase(path);
        part_staging.borrowed_blob_sources_by_path.erase(path);
    });
}

void ContentAddressedTransaction::putEntryWithStagedPayload(
    PartStaging & part_staging, Cas::ManifestEntry && entry, StagedPartFilePayloadPtr staged_payload)
{
    chassert(staged_payload);

    replaceManifestEntry(part_staging.entries, std::move(entry), [&](const String & path)
    {
        part_staging.staged_payloads_by_path.insert_or_assign(path, std::move(staged_payload));
        part_staging.borrowed_blob_sources_by_path.erase(path);
    });
}

void ContentAddressedTransaction::putBorrowedBlobEntry(
    PartStaging & part_staging, Cas::ManifestEntry && entry, std::shared_ptr<Cas::CopySource> borrowed_blob_source)
{
    chassert(borrowed_blob_source);
    chassert(entry.placement == Cas::EntryPlacement::Blob);

    replaceManifestEntry(part_staging.entries, std::move(entry), [&](const String & path)
    {
        part_staging.borrowed_blob_sources_by_path.insert_or_assign(path, std::move(borrowed_blob_source));
        part_staging.staged_payloads_by_path.erase(path);
    });
}

void ContentAddressedTransaction::putEntryForHardLinkOrMove(
    PartStaging & part_staging, Cas::ManifestEntry && entry, std::shared_ptr<Cas::CopySource> borrowed_blob_source, StagedPartFilePayloadPtr staged_payload)
{
    chassert(!(borrowed_blob_source && staged_payload));

    if (staged_payload)
    {
        putEntryWithStagedPayload(part_staging, std::move(entry), std::move(staged_payload));
        return;
    }

    if (borrowed_blob_source)
    {
        putBorrowedBlobEntry(part_staging, std::move(entry), std::move(borrowed_blob_source));
        return;
    }

    if (entry.placement == Cas::EntryPlacement::Inline)
    {
        putCopiedInlineEntry(part_staging, std::move(entry));
        return;
    }

    UNREACHABLE();
}

void ContentAddressedTransaction::eraseEntry(PartStaging & st, const std::string & path)
{
    std::erase_if(st.entries, [&](const Cas::ManifestEntry & e) { return e.path == path; });
    st.borrowed_blob_sources_by_path.erase(path);
    st.staged_payloads_by_path.erase(path);
}

void ContentAddressedTransaction::rekeyEntry(PartStaging & st, Cas::ManifestEntry & entry, std::string new_path)
{
    auto staged_payload = findStagedPayload(st, entry.path);
    auto source = copySourceOf(st, entry.path);
    if (staged_payload)
        st.staged_payloads_by_path.emplace(new_path, std::move(staged_payload));
    if (source)
        st.borrowed_blob_sources_by_path.emplace(new_path, std::move(source));
    st.borrowed_blob_sources_by_path.erase(entry.path);
    st.staged_payloads_by_path.erase(entry.path);
    entry.path = std::move(new_path);
}

void ContentAddressedTransaction::clearEntries(PartStaging & st)
{
    st.entries.clear();
    st.borrowed_blob_sources_by_path.clear();
    st.staged_payloads_by_path.clear();
    st.has_finalized_file_write = false;
}

void ContentAddressedTransaction::markVacatedInBase(
    const ContentAddressedMetadataStorage::Route & r, PartStaging & st, const std::vector<std::string> & files)
{
    if (!st.base_manifest_ref || files.empty())
        return;
    /// The base manifest is immutable, so it answers exactly whatever another writer did to the part since.
    const auto base = metadata_storage.store()->readManifestShared(Cas::ManifestId{r.ns, *st.base_manifest_ref});
    for (const auto & file : files)
        if (Cas::findEntry(base->entries, file))
            st.content_removed.insert(file);
}

std::shared_ptr<Cas::CopySource> ContentAddressedTransaction::copySourceOf(const PartStaging & st, const std::string & path)
{
    const auto it = st.borrowed_blob_sources_by_path.find(path);
    if (it == st.borrowed_blob_sources_by_path.end())
        return nullptr;
    return it->second;
}

void ContentAddressedTransaction::confirmCopySources(const Cas::RootNamespace & ns, const std::string & ref, PartStaging & st,
                                                     const PendingRefs & blob_refs_with_upload_requests)
{
    /// An entry whose bytes this transaction uploads is protected by its own precommit, whatever it was copied from.
    std::vector<std::shared_ptr<Cas::CopySource>> sources;
    const auto listed = [&](const Cas::CopySource & source)
    {
        return std::any_of(sources.begin(), sources.end(), [&](const auto & s)
            { return s->part == source.part && s->manifest_ref == source.manifest_ref; });
    };
    for (const auto & entry : st.entries)
        if (auto source = copySourceOf(st, entry.path); source && !blob_refs_with_upload_requests.contains(entry.ref) && !listed(*source))
            sources.push_back(std::move(source));

    /// A source this transaction changes before it publishes the copy no longer commits the manifest the copy
    /// read, so it is refused too. `commit` publishes in `(ns, ref)` order, so that is any source sorting first.
    /// The caller hears the refusal or the failed read, not a failed abandon; the transaction's destructor abandons
    /// a build that is still open.
    const auto abandon_logging_failure = [&]
    {
        try
        {
            st.build->abandon();
            st.build.reset();
        }
        catch (...)
        {
            tryLogCurrentException(getLogger("ContentAddressedTransaction"),
                fmt::format("while abandoning the build of {}/{} after its copy source was not confirmed", ns.string(), ref));
        }
    };
    const auto access = metadata_storage.partAccess();
    for (const auto & source : sources)
    {
        Cas::ConfirmAnswer answer = Cas::ConfirmAnswer::Unknown;
        try
        {
            answer = access->confirmCopySource(*source);
        }
        catch (...)
        {
            abandon_logging_failure();
            throw;
        }
        if (answer == Cas::ConfirmAnswer::Yes)
            continue;
        abandon_logging_failure();
        Cas::throwCopySourceUnconfirmed(*source, {ns, ref}, answer);
    }
}

void ContentAddressedTransaction::retargetCopySource(const Cas::PartRefKey & from, const Cas::PartRefKey & to, const Cas::RefRename & renamed)
{
    const auto it = copy_sources_by_part.find(from.cacheKey());
    if (it == copy_sources_by_part.end())
        return;
    const std::shared_ptr<Cas::CopySource> borrow = it->second;
    copy_sources_by_part.erase(it);
    if (!(borrow->manifest_ref == renamed.source))
        return;
    /// A move inside one table keeps the manifest and the table runtime, so the borrow reads nothing after the
    /// durable rename.
    const bool moved_in_place = from.ns.string() == to.ns.string() && renamed.destination == renamed.source;
    if (!moved_in_place)
    {
        auto moved = metadata_storage.partAccess()->resolveCopySource(to);
        if (!moved || !(moved->manifest_ref == renamed.destination))
            return;
        borrow->manifest = std::move(moved->manifest);
        borrow->table = std::move(moved->table);
    }
    borrow->part = to;
    borrow->manifest_ref = renamed.destination;
    copy_sources_by_part.try_emplace(to.cacheKey(), borrow);
}

std::optional<ContentAddressedMetadataStorage::Route>
ContentAddressedTransaction::routeOf(const std::string & path) const
{
    auto p = Cas::parsePartFilePath(path);
    if (!p)
        return std::nullopt;
    return metadata_storage.route(*p);
}

void ContentAddressedTransaction::convertInlineEntryToBlob(
    Cas::ManifestEntry & entry, Cas::BlobHashAlgo hash_algo, std::vector<Cas::BlobUploadRequest> & blob_upload_requests)
{
    chassert(entry.placement == Cas::EntryPlacement::Inline);

    /// A borrowed Inline has no staging file. Its bytes came from the committed manifest.
    const auto size = entry.inline_bytes.size();
    entry.ref = Cas::poolContentHash(hash_algo, entry.inline_bytes);

    blob_upload_requests.push_back({entry.ref, Cas::BlobSource::fromString(std::exchange(entry.inline_bytes, {})), size});

    entry.blob_size = size;
    entry.placement = Cas::EntryPlacement::Blob;
}

void ContentAddressedTransaction::convertBlobEntryToInline(
    Cas::ManifestEntry & entry, PartStaging & part_staging, const Cas::PoolPtr & pool)
{
    chassert(entry.placement == Cas::EntryPlacement::Blob);

    const auto & staged_payload = part_staging.staged_payloads_by_path.at(entry.path);

    if (staged_payload->in_memory_payload)
        entry.inline_bytes.assign(staged_payload->in_memory_payload->view());
    else
    {
        auto input = openStagedPayload(staged_payload, entry.blob_size, pool);
        String bytes(entry.blob_size, '\0');

        input->readStrict(bytes.data(), bytes.size());

        if (!input->eof() || Cas::poolContentHash(entry.ref.algo, bytes) != entry.ref)
            throw Exception(ErrorCodes::CORRUPTED_DATA, "Staged inline payload does not match the size or hash of {}", entry.path);
        entry.inline_bytes = std::move(bytes);
    }

    entry.placement = Cas::EntryPlacement::Inline;
    entry.blob_size = 0;
    /// The entry now owns its bytes. Hardlinks and open readers retain their own references to the staging source.
    part_staging.staged_payloads_by_path.erase(entry.path);
}

std::vector<Cas::BlobUploadRequest> ContentAddressedTransaction::applyManifestInlineBudget(
    PartStaging & part_staging, const uint64_t inline_bytes_from_unchanged_base_entries) const
{
    const auto pool = metadata_storage.store();
    uint64_t inline_bytes_with_candidates = inline_bytes_from_unchanged_base_entries;
    std::vector<Cas::ManifestEntry *> inline_placement_candidates;

    for (auto & entry : part_staging.entries)
    {
        const auto staged_payload = findStagedPayload(part_staging, entry.path);
        if (entry.placement == Cas::EntryPlacement::Inline || (staged_payload && staged_payload->allow_inline_by_name && entry.blob_size <= Cas::kMaxManifestInlineEntryBytes))
        {
            inline_placement_candidates.push_back(&entry);
            inline_bytes_with_candidates += entry.size();
        }
    }

    if (inline_bytes_with_candidates > Cas::kMaxManifestInlineBytesTotal)
        std::sort(inline_placement_candidates.begin(), inline_placement_candidates.end(), [](const auto * lhs, const auto * rhs)
        {
            if (lhs->size() != rhs->size())
                return lhs->size() > rhs->size();
            return lhs->path < rhs->path;
        });

    std::vector<Cas::BlobUploadRequest> blob_upload_requests;
    size_t entries_selected_for_blob = 0;

    for (auto * inline_candidate_entry : inline_placement_candidates)
    {
        if (inline_bytes_with_candidates > Cas::kMaxManifestInlineBytesTotal)
        {
            inline_bytes_with_candidates -= inline_candidate_entry->size();
            ++entries_selected_for_blob;
            if (inline_candidate_entry->placement == Cas::EntryPlacement::Inline)
                convertInlineEntryToBlob(*inline_candidate_entry, pool->writeAlgo(), blob_upload_requests);
        }
        else if (inline_candidate_entry->placement == Cas::EntryPlacement::Blob)
            convertBlobEntryToInline(*inline_candidate_entry, part_staging, pool);
    }

    if (entries_selected_for_blob)
        ProfileEvents::increment(ProfileEvents::CASManifestInlineEntriesSelectedForBlob, entries_selected_for_blob);
    return blob_upload_requests;
}

Cas::ManifestId ContentAddressedTransaction::precommitAndUpload(
    const Cas::RootNamespace & ns, const std::string & ref, PartStaging & st, const PendingRefs & blob_refs_with_upload_requests,
    const std::vector<Cas::BlobUploadRequest> & blob_upload_requests)
{
    /// Edge before observe: the precommit names every blob before the pool observes it.
    const Cas::ManifestId id = st.build->stageManifest(st.entries);
    st.build->precommitAdd(ns, ref, id);
    confirmCopySources(ns, ref, st, blob_refs_with_upload_requests);

    if (!blob_upload_requests.empty())
        Cas::fanOutBlobUploads(*st.build, blob_upload_requests, Cas::blobUploadPool());

    return id;
}

std::unique_ptr<ReadBuffer> ContentAddressedTransaction::openStagedPayload(const StagedPartFilePayloadPtr & staged_payload, uint64_t size, const Cas::PoolPtr & pool)
{
    if (staged_payload->in_memory_payload)
        return std::make_unique<ReaderWithStagedPayload<ReadBufferFromMemory>>(staged_payload, staged_payload->in_memory_payload->view());
    if (staged_payload->adopt_storage)
        return staged_payload->adopt_storage->readObject(StoredObject(staged_payload->adopt_key, "", size), ReadSettings{});
    if (!staged_payload->remote_storage)
        return Cas::openLocalStagedBlobPayload(staged_payload->staging_path, size);

    auto op = pool->mountRequests().admit();
    auto staged = op.stream(staged_payload->pool_staging_key, Cas::Retry::standard());
    if (!staged)
        throw Exception(ErrorCodes::FILE_DOESNT_EXIST, "CAS staging object {} disappeared before publication", staged_payload->staging_path);

    const auto header_len = pool->poolMeta().blob_header_len;
    String header(header_len, '\0');
    staged->readStrict(header.data(), header.size());
    const auto decoded = Cas::decodeEnvelopeHeader(header, header_len + size, Cas::ObjectKind::Blob);

    if (decoded.header_len != header_len)
        throw Exception(ErrorCodes::CORRUPTED_DATA, "Unexpected envelope length {} in staging object {}", decoded.header_len, staged_payload->staging_path);
    return staged;
}

Cas::BlobSource ContentAddressedTransaction::stagedUploadSource(const StagedPartFilePayloadPtr & staged_payload, uint64_t size) const
{
    return {
        .size = size,
        .open = [pool = metadata_storage.store(), staged_payload, size] { return openStagedPayload(staged_payload, size, pool); },
        .server_side_copy_from = staged_payload->remote_storage ? std::optional(staged_payload->staging_path) : std::nullopt,
        .adopt_from = staged_payload->adopt_storage ? std::optional(staged_payload->adopt_key) : std::nullopt,
        .publication_attempted = std::shared_ptr<std::atomic<bool>>(staged_payload, &staged_payload->publication_attempted),
        .remote_throttler = staged_payload->remote_throttler,
    };
}

void ContentAddressedTransaction::appendStagedBlobUploads(const PartStaging & st, std::vector<Cas::BlobUploadRequest> & blob_upload_requests) const
{
    for (const auto & entry : st.entries)
    {
        if (entry.placement != Cas::EntryPlacement::Blob)
            continue;
        if (auto staged_payload = findStagedPayload(st, entry.path))
            blob_upload_requests.push_back({entry.ref, stagedUploadSource(staged_payload, entry.blob_size), entry.blob_size});
    }
}

void ContentAddressedTransaction::publishStaging(const Cas::RootNamespace & ns, const std::string & ref, PartStaging & st,
                                                 std::optional<Cas::CommitOutcome> & out_slot)
{
    if (st.published)
        return;   /// this staging was already published earlier in this commit loop — never re-publish

    if (!st.build && st.entries.empty() && st.content_removed.empty())
    {
        /// Nothing staged for this ref this transaction -- a touched-but-empty PartStaging (e.g. the
        /// harmless residue of a removeDirectory that already superseded this staging's marks,
        /// content_removed cleared to empty). Benign no-op; `out_slot` stays `std::nullopt`.
        st.published = true;
        return;
    }

    /// Every write staged into this committed part was moved out or removed again, so its committed manifest is already
    /// the result. The build never precommitted, so abandoning it sends nothing.
    if (st.build && st.entries.empty() && st.content_removed.empty() && st.base_manifest_ref)
    {
        st.build->abandon();
        st.build.reset();
        st.published = true;
        return;
    }

    std::shared_ptr<const Cas::PartFolderView> existing_ref_view;
    if (!st.entries.empty() || !st.content_removed.empty())
        existing_ref_view = metadata_storage.partAccess()->getView({ns, ref}, Cas::Freshness::ForceFresh);

    /// A merge can use two disk transactions under `tmp_merge_<part>`. The first publishes the `text_index_tmp/` segments.
    /// Once the merge has read them and written the final index files, the part transaction can drop the ref to the
    /// segment manifest and publish the complete part manifest under the same name.
    /// A hardlink or move can open a build solely for the destination. Such a transfer must preserve its base.
    const bool should_drop_existing_ref = existing_ref_view && st.has_finalized_file_write
        && (!st.base_manifest_ref || *st.base_manifest_ref == existing_ref_view->manifestId().ref)
        && !hasTopLevelFile(existing_ref_view->manifest()->entries)
        && hasTopLevelFile(st.entries);

    /// A rewrite requires the ref to still point to its base manifest.
    /// A write with no base expects the name to be free unless it can replace the temporary segment ref described above.
    if (st.base_manifest_ref && (!existing_ref_view || existing_ref_view->manifestId().ref != *st.base_manifest_ref))
        Cas::throwCasOwnershipConflict("ContentAddressedTransaction: committed part {}/{} was moved, dropped or repointed while its rewrite was staged; "
            "the operation must be re-resolved", ns.string(), ref);
    if (!st.base_manifest_ref && existing_ref_view && !should_drop_existing_ref)
        Cas::throwCasOwnershipConflict("ContentAddressedTransaction: {}/{} was published by another writer while this transaction was staging it", ns.string(), ref);

    std::vector<Cas::ManifestEntry> merged_manifest_entries;
    uint64_t inline_bytes_from_unchanged_base_entries = 0;

    /// After `BEGIN TRANSACTION`, an `INSERT` can publish part `all_1_1_0` in CAS while the SQL transaction is still open.
    /// At `COMMIT`, `MergeTree` rewrites `txn_version.txt` to record the assigned commit sequence number. That disk transaction
    /// stages only the new `txn_version.txt`. Carry forward the base entries for `data.bin` and the other untouched files,
    /// including their inline bytes in the budget for the new manifest.
    if (existing_ref_view && !should_drop_existing_ref)
    {
        std::unordered_set<std::string_view> staged_entry_paths;
        for (const auto & entry : st.entries)
            staged_entry_paths.insert(entry.path);
        for (const auto & entry : existing_ref_view->manifest()->entries)
        {
            if (st.content_removed.contains(entry.path) || staged_entry_paths.contains(entry.path))
                continue;
            if (entry.placement == Cas::EntryPlacement::Inline)
                inline_bytes_from_unchanged_base_entries += entry.inline_bytes.size();
            merged_manifest_entries.push_back(entry);
        }
        if (inline_bytes_from_unchanged_base_entries > Cas::kMaxManifestInlineBytesTotal)
            throw Exception(ErrorCodes::LIMIT_EXCEEDED,
                "Unchanged manifest entries for {}/{} contain {} inline bytes, exceeding the cap of {}",
                ns.string(), ref, inline_bytes_from_unchanged_base_entries, Cas::kMaxManifestInlineBytesTotal);
    }

    auto blob_upload_requests = applyManifestInlineBudget(st, inline_bytes_from_unchanged_base_entries);
    if (!blob_upload_requests.empty() && !st.build)
        buildFor({.ns = ns, .ref = ref, .file = {}}, st);

    appendStagedBlobUploads(st, blob_upload_requests);

    PendingRefs blob_refs_with_upload_requests;

    for (const auto & blob_upload_request : blob_upload_requests)
        blob_refs_with_upload_requests.insert(blob_upload_request.ref);

    for (const auto & entry : st.entries)
        if (entry.placement == Cas::EntryPlacement::Blob && !blob_refs_with_upload_requests.contains(entry.ref) && !copySourceOf(st, entry.path))
            throw Exception(ErrorCodes::LOGICAL_ERROR,
                "ContentAddressedTransaction: staged blob '{}' of {}/{} has neither a pending upload nor a copy source",
                entry.path, ns.string(), ref);

    if (should_drop_existing_ref)
    {
        if (metadata_storage.partAccess()->dropRefExact({ns, ref}, existing_ref_view->manifestId().ref) == Cas::Removal::Mismatch)
            Cas::throwCasOwnershipConflict("ContentAddressedTransaction: scratch ref {}/{} was repointed while this transaction was staging the part",
                ns.string(), ref);

        st.base_manifest_ref.reset();
        existing_ref_view.reset();
    }
    else if (existing_ref_view)
    {
        /// The scratch precommit protects new blobs until repointRef publishes the merged manifest.
        if (st.build)
            (void)precommitAndUpload(ns, ref, st, blob_refs_with_upload_requests, blob_upload_requests);

        for (auto & entry : st.entries)
            merged_manifest_entries.push_back(std::move(entry));

        /// Test-only fault seam (Task 3 TDD): simulate a promote-time backend failure for `ref`
        /// right before the durable repoint call. A no-op in production (nothing ever arms it).
        if (metadata_storage.shouldFailPromoteForTest({ns, ref}))
            throw Exception(ErrorCodes::ABORTED,
                "ContentAddressedTransaction: test-injected promote failure for {}/{}", ns.string(), ref);

        /// Capture the exact `CommitOutcome` IMMEDIATELY -- into the caller-provided slot, before
        /// the scratch-build `abandon()` below (which can itself throw), and before the test-only
        /// after-promote hook (which can run arbitrary test code) -- so a later throw in either
        /// cannot lose it (publish before any throwable post-commit work).
        const Cas::CommitOutcome oc = metadata_storage.partAccess()->repointRef({ns, ref}, std::move(merged_manifest_entries), Cas::ProvenanceOp::Other, *st.base_manifest_ref);
        out_slot = oc;   /// always created=false here: this block only runs once `existing_ref_view` already resolved
        /// Test-only: models a concurrent writer racing in right after this transaction's own
        /// confirm (e.g. repointing `ref` again). A no-op in production.
        metadata_storage.runAfterPromoteHookForTest({ns, ref});

        if (st.build)
        {
            st.build->abandon();   /// scratch precommit's protecting job is done; the real manifest is live
            st.build.reset();      /// never re-abandon this build from the destructor
        }
        st.published = true;
        return;
    }

    if (!st.build)
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "ContentAddressedTransaction: staged entries or removal marks for {}/{} without a Build", ns.string(), ref);

    /// Promote is an atomic owner move that validates every blob dependency proof. Only the uploads of a new build may
    /// be stopped: nothing names it yet, and the promote itself must not be cut.
    const Cas::ManifestId manifest_id = [&]
    {
        Cas::UploadStopScope upload_stop(Cas::uploadStopCheck());
        return precommitAndUpload(ns, ref, st, blob_refs_with_upload_requests, blob_upload_requests);
    }();

    /// Test-only fault seam (Task 3 TDD): simulate a promote-time backend failure for `ref` right
    /// before the durable promote call. A no-op in production (nothing ever arms it).
    if (metadata_storage.shouldFailPromoteForTest({ns, ref}))
        throw Exception(ErrorCodes::ABORTED,
            "ContentAddressedTransaction: test-injected promote failure for {}/{}", ns.string(), ref);

    /// The exact, in-lane-derived `created` from `promoteBuild` replaces the racy pre-check this used
    /// to be (`existsRef` before promote, which a concurrent writer could invalidate in the window
    /// before the promote's own append confirms). Captured into `out_slot` IMMEDIATELY -- before the
    /// test-only after-promote hook below (which can run arbitrary test code) or `st.build.reset()`
    /// -- so a later throw there cannot lose it.
    const Cas::CommitOutcome oc = metadata_storage.partAccess()->promoteBuild(*st.build, {ns, ref}, st.build->buildId(), manifest_id);
    out_slot = oc;
    /// Test-only: models a concurrent writer racing in right after this transaction's own confirm. A
    /// no-op in production.
    metadata_storage.runAfterPromoteHookForTest({ns, ref});
    st.build.reset();   /// the build is consumed (promoted); never re-abandon it from the destructor
    st.published = true;
}

void ContentAddressedTransaction::commit(const TransactionCommitOptionsVariant &)
{
    if (failed)
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "retrying a failed content-addressed transaction is not supported");

    /// Operation gate (rev.7 §1). A commit with staged parts to publish is a `Write` (throws the typed
    /// Vanished [D5] refusal on a Vanished disk); a commit with nothing to publish is the DROP/rename path -- its ref mutations
    /// already applied immediately (`removeRecursive`/`dropNamespace`/`moveDirectory`), so it is a `Remove`
    /// that no-op-succeeds on a Vanished disk, which is what lets a vanished-disk table's DROP finish.
    /// Both throw 668 while the backing is uncertain (transient / IdentityLost).
    const CasOpClass commit_class = parts.empty() ? CasOpClass::Remove : CasOpClass::Write;
    if (metadata_storage.checkOpAdmitted(commit_class) == CasOpAdmission::TruthAbsent)
    {
        /// Vanished + nothing to publish: complete as a no-op so the DROP/rename finishes. There are no
        /// staged parts to publish and no local staging to keep; run the same idempotent epilogue a
        /// normal empty commit runs.
        committed = true;
        releaseStagedFiles();
        force_fresh_validated_refs.clear();
        return;
    }

    /// Publish each staged part. [TXN-ONE-PIPELINE] This is the ONLY place a ref becomes durable — the
    /// tmp->final rename is a pure overlay re-key. Commit
    /// atomicity: there is no multi-ref atomic publish, so a publish that throws after
    /// earlier parts already published would leave a PARTIAL commit — some refs durably visible while
    /// the transaction reports failure, diverging the durable pool from the disk layer's all-or-nothing
    /// expectation. Track the refs THIS commit creates and, on any exception, best-effort unpublish
    /// them before rethrowing. A partial commit is NOT a protocol violation (each publish/dropRef is
    /// individually gate-checked and journalled; the leftover uploads are GC-reclaimable debris) — this
    /// restores the wiring-layer transaction contract, not a CAS invariant.
    ///
    /// Fail-closed (CLAUDE.md): only refs that were ABSENT before we published them are rolled back. A
    /// ref that already existed is pre-existing data this commit must never destroy on its error path.
    /// Publishing over a live ref does not occur in the MergeTree write path (unique part names), but
    /// the rollback must not assume it. updateRefPublishedAt mutations (autocommit one-shots on a
    /// COMMITTED part) are individually durable by design and are deliberately NOT rolled back.
    ///
    /// Task 3: the rollback keys on the EXACT manifest each `publishStaging` call committed
    /// (`Cas::CommitOutcome`), not merely on "this part's (ns, ref) name" -- an unconditional `dropRef`
    /// would clobber a DIFFERENT writer's repoint of the same ref name that lands in the window between
    /// this part's publish and a later part's failure (see `CasCommitRollback.RepointByOtherWriterSurvivesRollback`).
    /// `part_outcomes` is snapshotted and preallocated up front (one allocation, index-addressed, no
    /// per-part growth) so `publishStaging` can write `part_outcomes[i]` with a no-throw slot write --
    /// the precondition for the precise per-part rollback below. Parts are published SERIALLY by the loop
    /// that follows; only the blob uploads within each part fan out (`fanOutBlobUploads`). The snapshot
    /// preserves `parts`' own iteration order (the map's (ns, ref) sort order); there is no dependency
    /// between parts that would require a different order. Concurrent cross-part publication is future
    /// scope and is NOT done here.
    struct IndexedPart { Cas::RootNamespace ns; std::string ref; PartStaging * st; };
    std::vector<IndexedPart> ordered;
    ordered.reserve(parts.size());
    for (auto & [key, st] : parts)
        ordered.push_back({Cas::RootNamespace{key.first}, key.second, &st});

    std::vector<std::optional<Cas::CommitOutcome>> part_outcomes;
    part_outcomes.assign(ordered.size(), std::nullopt);

    try
    {
        for (size_t i = 0; i < ordered.size(); ++i)
            publishStaging(ordered[i].ns, ordered[i].ref, *ordered[i].st, part_outcomes[i]);
    }
    catch (...)
    {
        /// Publication may already have moved inline bytes out of staged entries into blob upload requests.
        /// Retrying requires a new transaction with fresh entries.
        failed = true;
        /// Compensating rollback. Best-effort: a ref we cannot unpublish becomes unreferenced debris
        /// (GC-reclaimed); never mask the original failure with a rollback failure. Only a slot whose
        /// outcome `created` is true names a ref THIS commit made durable for the first time; a
        /// repoint of an already-committed ref (created=false) is pre-existing data and is never
        /// dropped. `dropRefIfMatches` additionally guards against a concurrent repoint of the SAME ref
        /// since this call's own publish: it removes the ref only if it still names the exact
        /// `manifest_ref` this commit bound, leaving a newer binding untouched.
        /// Owed to the failed commit: a stopped owner must not leave a ref of that commit live.
        const auto owed = Cas::OwnerScope::owed();
        for (const auto & oc : part_outcomes)
            if (oc && oc->created)
                metadata_storage.partAccess()->dropRefIfMatches({oc->ns, oc->ref}, oc->manifest_ref);
        throw;
    }
    committed = true;
    /// A projection of the new part keeps this transaction for the part's life; the sources were needed only to publish.
    copy_sources_by_part.clear();
    for (auto & [key, st] : parts)
        st.borrowed_blob_sources_by_path.clear();
    /// Uploads are complete. Readers opened during the transaction can still own their staging files.
    releaseStagedFiles();
    /// This transaction's unlinkFile ForceFresh-proof memoization is scoped to this transaction only;
    /// clear it alongside the other per-transaction state resets above.
    force_fresh_validated_refs.clear();
}

TransactionCommitOutcomeVariant ContentAddressedTransaction::tryCommit(const TransactionCommitOptionsVariant & options)
{
    if (!std::holds_alternative<NoCommitOptions>(options))
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "ContentAddressed transaction supports only tryCommit without options");
    commit(options);
    return true;
}

ObjectStorageKey ContentAddressedTransaction::generateObjectKeyForPath(const std::string &)
{
    notYet("generateObjectKeyForPath");
}

StoredObjects ContentAddressedTransaction::getSubmittedForRemovalBlobs()
{
    /// CA never hands shared backing objects to the disk layer for removal — reclamation is the
    /// GC's. Empty unconditionally because shared content-addressed objects are never owned by the
    /// disk-layer removal list.
    return {};
}

const Cas::ManifestEntry * ContentAddressedTransaction::findStagedEntry(
    const ContentAddressedMetadataStorage::Route & r) const
{
    auto it = parts.find({r.ns.string(), r.ref});
    if (it == parts.end())
        return nullptr;
    auto eit = std::find_if(it->second.entries.begin(), it->second.entries.end(),
        [&](const Cas::ManifestEntry & e) { return e.path == r.file; });
    return eit == it->second.entries.end() ? nullptr : &*eit;
}

std::optional<StoredObjects> ContentAddressedTransaction::tryGetInFlightStorageObjects(const std::string & path) const
{
    /// Read-your-writes: a projection spill-and-merge reads back its own staged blocks before
    /// the parent part's single commit. Staged content blobs may still be pending (not yet uploaded).
    auto r = const_cast<ContentAddressedTransaction *>(this)->routeOf(path);
    if (!r || r->file.empty())
        return {};
    auto it = parts.find({r->ns.string(), r->ref});
    if (it == parts.end())
        return {};
    if (const auto * entry = findStagedEntry(*r))
    {
        if (entry->placement == Cas::EntryPlacement::Blob)
        {
            /// A pending blob has not been uploaded yet — its storage object does not exist in
            /// the pool. Return empty so the caller reads the private staging file through tryReadFileInFlight.
            if (auto staged_payload = findStagedPayload(it->second, entry->path))
            {
                if (staged_payload->allow_inline_by_name && entry->blob_size <= Cas::kMaxManifestInlineEntryBytes)
                    return StoredObjects{StoredObject("", path, entry->blob_size)};
                return {};
            }
            const auto location = metadata_storage.store()->locate(*entry);
            return StoredObjects{StoredObject(location.key, path, location.length)};
        }
        /// An Inline entry carries its bytes in `inline_bytes`; `size()` (not `blob_size`, which is 0
        /// for an inline entry carried forward from a decoded source manifest — createHardLink) reports
        /// the real inline byte count, so an in-flight read of a carried-forward inline sidecar (e.g. a
        /// MATERIALIZE-PROJECTION projection marks file) resolves to its real size, matching the
        /// committed getStorageObjects path.
        return StoredObjects{StoredObject("", path, entry->size())};
    }
    return {};
}

std::unique_ptr<ReadBufferFromFileBase> ContentAddressedTransaction::tryReadFileInFlight(
    const std::string & path, const ReadSettings & settings, std::optional<size_t> /*read_hint*/) const
{
    auto r = const_cast<ContentAddressedTransaction *>(this)->routeOf(path);
    if (!r || r->file.empty())
        return nullptr;
    auto it = parts.find({r->ns.string(), r->ref});
    if (it == parts.end())
        return nullptr;
    if (const auto * entry = findStagedEntry(*r))
    {
        if (entry->placement == Cas::EntryPlacement::Inline)
            return std::make_unique<ReadBufferFromOwnMemoryFile>(path, entry->inline_bytes);
        if (entry->placement == Cas::EntryPlacement::Blob)
        {
            if (auto staged_payload = findStagedPayload(it->second, entry->path))
            {
                if (staged_payload->in_memory_payload)
                    return std::make_unique<ReaderWithStagedPayload<ReadBufferFromMemoryFileBase>>(
                        staged_payload, /*owns_memory=*/false, path, staged_payload->in_memory_payload->view());
                if (staged_payload->adopt_storage)
                    return staged_payload->adopt_storage->readObject(StoredObject(staged_payload->adopt_key, path, entry->blob_size), settings);
                if (staged_payload->remote_storage)
                {
                    const auto offset = metadata_storage.store()->poolMeta().blob_header_len;
                    const auto end = offset + entry->blob_size;
                    auto input = staged_payload->remote_storage->readObject(StoredObject(staged_payload->staging_path, path, end), settings);
                    return std::make_unique<ReaderWithStagedPayload<ReadBufferFromFileView>>(staged_payload, std::move(input), path, offset, end);
                }
                return std::make_unique<ReaderWithStagedPayload<ReadBufferFromFile>>(staged_payload, staged_payload->staging_path);
            }
            return metadata_storage.readBlobPayload(metadata_storage.store()->locate(*entry), path, settings);
        }
    }
    return nullptr;
}

std::optional<uint64_t> ContentAddressedTransaction::tryGetInFlightFileSize(const std::string & path) const
{
    auto r = const_cast<ContentAddressedTransaction *>(this)->routeOf(path);
    if (!r || r->file.empty())
        return {};
    auto it = parts.find({r->ns.string(), r->ref});
    if (it == parts.end())
        return {};
    if (const auto * entry = findStagedEntry(*r))
        /// `size()` (not `blob_size` directly, which is 0 for an inline entry carried forward via
        /// createHardLink from a decoded source manifest). Without this, an in-flight size query for a
        /// carried-forward inline sidecar returns 0 — the 02941 MATERIALIZE-PROJECTION "Empty marks
        /// file: 0, must be: 144" corruption on a same-session read.
        return entry->size();
    return {};
}

bool ContentAddressedTransaction::hasInFlightDirectory(const std::string & path) const
{
    /// The directory overlay is true iff at least one staged file lives under `path` for `path`'s
    /// part - what makes a carried-forward projection dir visible to loadProjections.
    auto r = const_cast<ContentAddressedTransaction *>(this)->routeOf(path);
    /// INNER directories only: the overlay exists for staged projection dirs
    /// The overlay is used by `loadProjections` during finalize. The PART DIR ITSELF answers FALSE - a
    /// dedup-rejected temporary part still holds its uncommitted transaction at destruction, and
    /// an overlay "exists" for the bare part dir sends removeIfNeeded into remove(), whose
    /// bare-disk check then logs the "part to remove doesn't exist" warning.
    if (!r || r->ref.empty() || r->file.empty())
        return false;
    auto it = parts.find({r->ns.string(), r->ref});
    if (it == parts.end())
        return false;
    const std::string prefix = r->file + "/";
    for (const auto & entry : it->second.entries)
        if (entry.path.starts_with(prefix))
            return true;
    return false;
}

std::vector<std::string> ContentAddressedTransaction::listInFlightDirectory(const std::string & path) const
{
    /// Immediate-child names staged directly under `path` (one level) - loadProjections'
    /// withPartFormatFromDisk iterates a staged projection dir to find its mark file.
    auto r = const_cast<ContentAddressedTransaction *>(this)->routeOf(path);
    std::vector<std::string> result;
    if (!r || r->ref.empty())
        return result;
    auto it = parts.find({r->ns.string(), r->ref});
    if (it == parts.end())
        return result;
    const std::string prefix = r->file.empty() ? "" : r->file + "/";
    std::set<std::string> names;
    auto add = [&](const std::string & name)
    {
        if (!name.starts_with(prefix) || name.size() <= prefix.size())
            return;
        const auto rest = name.substr(prefix.size());
        const auto slash = rest.find('/');
        names.insert(slash == std::string::npos ? rest : rest.substr(0, slash));
    };
    for (const auto & entry : it->second.entries)
        add(entry.path);
    return {names.begin(), names.end()};
}

void ContentAddressedTransaction::createMetadataFile(const std::string &, const StoredObjects &)
{
    notYet("createMetadataFile");
}

void ContentAddressedTransaction::registerFinalizedPartFile(
    const ContentAddressedMetadataStorage::Route & route, const Cas::BlobRef & ref, size_t size, const std::shared_ptr<StagedPartFilePayload> & staged_payload)
{
    std::lock_guard lock(file_registration_mutex);
    auto & part_staging = stagingFor(route);
    const bool had_build = bool(part_staging.build);
    buildFor(route, part_staging);

    SCOPE_EXIT({
        if (!had_build && !staged_payload->registered)
            part_staging.build.reset();
    });

    if (std::exchange(fail_next_file_registration, false))
        throw Exception(ErrorCodes::ABORTED, "Injected failure registering staged file {}", route.file);

    staged_payload->allow_inline_by_name = !Cas::partFileMustStayBlob(route.file);

    /// The `Blob` form records the hash and size while `staged_payload` owns the bytes, even when they are in RAM.
    /// During `commit`, `applyManifestInlineBudget` converts eligible entries to `Inline` if they fit the manifest's
    /// inline budget. The remaining entries keep their `Blob` placement.
    Cas::ManifestEntry entry{.path = route.file, .placement = Cas::EntryPlacement::Blob, .ref = ref, .blob_size = size, .inline_bytes = {}};
    putEntryWithStagedPayload(part_staging, std::move(entry), staged_payload);

    staged_payload->registered = true;
    part_staging.has_finalized_file_write = true;
}

std::optional<String> ContentAddressedTransaction::whyCannotAdoptFilesFrom(IDisk & source_disk) const
{
    if (!metadata_storage.adoptsChecksummedS3Parts())
        return "the setting cas_adopt_checksummed_s3_parts is off";

    if (metadata_storage.store()->writeAlgo() != Cas::BlobHashAlgo::CityHash128)
        return "the pool blob hash is not cityhash128";

    const auto description = source_disk.getDataSourceDescription();
    if (description.type != DataSourceType::ObjectStorage || description.object_storage_type != ObjectStorageType::S3
        || description.metadata_type != MetadataStorageType::Local || description.is_encrypted || description.is_cached)
        return "the source is not a plain S3 disk with local metadata";

#if USE_AWS_S3
    const auto source_storage = std::dynamic_pointer_cast<S3ObjectStorage>(source_disk.getObjectStorage());
    const auto pool_storage = std::dynamic_pointer_cast<S3ObjectStorage>(metadata_storage.objectStorage());
    if (!source_storage || !pool_storage)
        return "the source or the pool is not on an S3 object storage";

    if (source_storage->getURI().bucket != pool_storage->getURI().bucket || source_storage->getURI().endpoint != pool_storage->getURI().endpoint)
        return "the source and the pool are in different buckets";

    if (!pool_storage->supportsCopyWithPrefix())
        return "the pool object storage cannot copy with a prefix";

    return std::nullopt;
#else
    return "this build has no S3 support";
#endif
}

bool ContentAddressedTransaction::adoptsFile(const std::string & path) const
{
    const auto parsed = Cas::parsePartFilePath(path);
    return parsed && !parsed->file.empty() && Cas::partFileMustStayBlob(parsed->file);
}

void ContentAddressedTransaction::adoptFile(
    const std::string & path, IDisk & source_disk, const std::string & source_path,
    const std::string & content_hash_hex, uint64_t size)
{
    metadata_storage.checkOpAdmitted(CasOpClass::Write);

    const auto parsed = Cas::parsePartFilePath(path);
    const auto route = parsed ? metadata_storage.route(*parsed) : std::nullopt;
    if (!route || route->file.empty() || !Cas::partFileMustStayBlob(route->file))
        throw Exception(ErrorCodes::LOGICAL_ERROR, "ContentAddressedTransaction::adoptFile: {} is not a blob part file", path);

    const auto pool = metadata_storage.store();
    if (pool->writeAlgo() != Cas::BlobHashAlgo::CityHash128)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "ContentAddressedTransaction::adoptFile: the pool blob hash is not cityhash128");

    const auto objects = source_disk.getStorageObjects(source_path);
    if (objects.size() != 1)
        throw Exception(
            ErrorCodes::LOGICAL_ERROR, "ContentAddressedTransaction::adoptFile: {} has {} storage objects, expected one", source_path, objects.size());
    if (objects.front().bytes_size != size)
        throw Exception(
            ErrorCodes::CORRUPTED_DATA,
            "Cannot adopt {}: its object holds {} bytes but its checksum names {}",
            source_path, objects.front().bytes_size, size);

    const Cas::BlobRef ref{pool->writeAlgo(), Cas::codecFor(pool->writeAlgo()).fromHex(content_hash_hex)};

    auto staged_payload = std::make_shared<StagedPartFilePayload>();
    staged_payload->adopt_storage = metadata_storage.objectStorage();
    staged_payload->adopt_key = objects.front().remote_path;
    registerFinalizedPartFile(*route, ref, size, staged_payload);
}

void ContentAddressedTransaction::stageBlobPartFile(
    const ContentAddressedMetadataStorage::Route & route,
    const Cas::BlobRef & ref, size_t size, const std::string & staging_key, ObjectStoragePtr remote_storage,
    const String & pool_staging_key, ThrottlerPtr remote_throttler)
{
    /// The local writer still owns its scratch path if registration throws. The S3 sink
    /// has already finalized the object, so this callback cleans it up on failure.
    try
    {
        auto staged_payload = std::make_shared<StagedPartFilePayload>();
        staged_payload->staging_path = staging_key;
        staged_payload->remote_storage = remote_storage;
        staged_payload->pool_staging_key = pool_staging_key;
        staged_payload->remote_throttler = std::move(remote_throttler);

        registerFinalizedPartFile(route, ref, size, staged_payload);
    }
    catch (...)
    {
        if (remote_storage)
            tryRemoveStagingObject(remote_storage, staging_key);
        throw;
    }
}

size_t ContentAddressedTransaction::inlineCandidateReservedBytesForTest() const noexcept
{
    return inline_write_budget->reservedBytes();
}

void ContentAddressedTransaction::stageUnprovenBlobEntryForTest(const std::string & path, const Cas::BlobRef & ref, uint64_t size)
{
    const auto route = routeOf(path);
    if (!route || route->file.empty())
        throw Exception(ErrorCodes::LOGICAL_ERROR, "ContentAddressed: {} is not a part file", path);

    auto & st = stagingFor(*route);
    (void)buildFor(*route, st);

    Cas::ManifestEntry entry;
    entry.path = route->file;
    entry.placement = Cas::EntryPlacement::Blob;
    entry.ref = ref;
    entry.blob_size = size;

    st.entries.push_back(std::move(entry));
}

std::shared_ptr<const Cas::CopySource> ContentAddressedTransaction::borrowedSourceForTest(const std::string & part_path) const
{
    const auto route = routeOf(part_path);
    if (!route || route->ref.empty() || !route->file.empty())
        throw Exception(ErrorCodes::LOGICAL_ERROR, "ContentAddressed: {} is not a part directory", part_path);
    const auto it = copy_sources_by_part.find(route->refKey().cacheKey());
    return it == copy_sources_by_part.end() ? nullptr : it->second;
}

std::string ContentAddressedTransaction::buildS3StagingBlobHeader(
    const ContentAddressedMetadataStorage::Route & route) const
{
    /// Mirror `PartWriteTxn::ensureBlobPresent`'s fresh-envelope construction (minus the dropped `logical_size`/`logical_hash`
    /// fields and minus `build_id`, which is not known until commit and is diagnostic-only). A FRESH
    /// `incarnation_tag` per staging object keeps the incarnation zone unique; the header is padded to
    /// the pool's fixed `blob_header_len` so the payload starts at a constant offset.
    const Cas::PoolPtr & store = metadata_storage.store();
    const Cas::PoolMeta & meta = store->poolMeta();
    const Cas::PoolConfig & cfg = store->poolConfig();

    Cas::EnvelopeHeader header;
    header.kind = Cas::ObjectKind::Blob;
    header.incarnation_tag = (static_cast<UInt128>(thread_local_rng()) << 64) | thread_local_rng();
    header.build_id = 0;   /// not known at stream time; diagnostic-only (not read by GC/read paths)
    /// `chver` = the real ClickHouse VERSION_INTEGER (diagnostic-only; consistent with `PartWriteTxn::buildHeader`).
    /// The envelope drops hash_algo/domain_id/writer_version, so forensics ride on `chver` + `build`.
    header.provenance = Cas::Provenance{
        /*created_at_ms*/ 0, cfg.server_id, VERSION_INTEGER, Cas::ProvenanceOp::Other};
    header.intended_ref = route.ns.string() + "/" + route.ref;
    /// The v3 codec pads to the pool's fixed header length and TRUNCATES a too-long intended_ref
    /// internally (it is diagnostic-only), so the old drop-and-retry is gone — one encode call.
    return Cas::encodeEnvelopeHeader(header, static_cast<uint32_t>(meta.blob_header_len));
}

std::unique_ptr<WriteBufferFromFileBase> ContentAddressedTransaction::tryCreateWriteBuffer(
    const std::shared_ptr<IDiskTransaction> & owner,
    const std::string & path, size_t buf_size, WriteMode mode,
    const WriteSettings & settings, bool autocommit)
{
    /// This transaction owns the write because the blob key is known only after hashing the payload.
    /// Append is serviceable (read-modify-rewrite) only for a non-part / table-level verbatim file
    /// (handled inside writeFile). A part file is a content blob or a whole-rewritten inline entry, so
    /// append on a part-file path is unsupported.
    if (mode == WriteMode::Append && Cas::isPartFilePath(path))
        throw Exception(ErrorCodes::NOT_IMPLEMENTED, "Disk does not support WriteMode::Append for content part files");

    /// Autocommit cannot work for a CONTENT BLOB part file (column data/marks, primary.idx): a part's
    /// blobs are always written together as one build, whose manifest + ref publish only when commit()
    /// runs. A small INLINE-eligible part file IS autocommittable (a standalone one-shot write): the write
    /// lands as an ordinary manifest entry and, if the ref is already committed, `publishStaging`'s repoint
    /// branch carries the rest of the part forward and republishes once (the transactional-INSERT
    /// creation-CSN fill-in / removal-TID rewrite / rollback path). Verbatim / table-level files (not part
    /// files) are durable on finalize regardless of `autocommit`.
    if (autocommit && Cas::isPartFilePath(path))
    {
        auto p = Cas::parsePartFilePath(path);
        if (!p || p->file.empty() || Cas::partFileMustStayBlob(p->file))
            throw Exception(ErrorCodes::NOT_IMPLEMENTED,
                "Autocommit writes are not supported for content part files on a content-addressed disk");

        auto create_inner = [this, path, buf_size, mode, settings]() { return writeFile(path, buf_size, mode, settings); };
        auto commit_callback = [owner](FinalizeResult) mutable { owner->commit(); };
        return std::make_unique<WriteBufferInlineOrBlob>(
            path, /*max_inline_bytes=*/0, /*create_blob_if_empty=*/true, std::move(create_inner), std::move(commit_callback), buf_size);
    }

    /// Non-autocommit (or verbatim autocommit): pin the owning disk transaction for the returned buffer's
    /// lifetime. The CA write buffers capture a bare `this` in their deferred finalize / pin-blob callbacks;
    /// MergedBlockOutputStream may finalize them LATER (another thread, or after the part storage /
    /// transaction would otherwise be torn down on async-insert / cancel / exception-unwind). Holding
    /// `owner` (which owns this ContentAddressedTransaction by shared_ptr) keeps that `this` valid until the
    /// buffer — and so this callback — is destroyed after finalize (the lifetime guarantee now
    /// expressed generically via `owner`). No cycle: the transaction does not hold the buffer.
    auto create_inner = [this, path, buf_size, mode, settings]() { return writeFile(path, buf_size, mode, settings); };
    auto keep_alive_callback = [owner](FinalizeResult) mutable {};
    return std::make_unique<WriteBufferInlineOrBlob>(
        path, /*max_inline_bytes=*/0, /*create_blob_if_empty=*/true, std::move(create_inner), std::move(keep_alive_callback), buf_size);
}

std::unique_ptr<WriteBufferFromFileBase> ContentAddressedTransaction::writeFile(
    const std::string & path, size_t buf_size, WriteMode mode, const WriteSettings & settings)
{
    /// Write gate (rev.7 §1): the single chokepoint every write buffer (both direct and via
    /// `tryCreateWriteBuffer`) is created through -- refuse on a Vanished (typed [D5]) or transient/
    /// IdentityLost (668) disk before staging any content or opening a verbatim buffer.
    metadata_storage.checkOpAdmitted(CasOpClass::Write);
    /// Non-part files are VERBATIM namespace files, durable on finalize (no commit involvement -
    /// the disk layer's autocommit contract for them rides exactly this). Append is serviced by
    /// read-modify-rewrite: the existing bytes are carried forward (the MVCC mutation-entry CSN
    /// append depends on this). The `carried` prefix below is read ONCE here, at buffer-open time, and
    /// frozen into the write callback; `casPutObject`'s CAS loop (invoked from the callback via
    /// `putNamespaceFile`/`putMountpointObject`) only re-reads the TOKEN on conflict, not this base
    /// content — see the single-appender invariant documented at `CasPlainObjects::casPutObject`. Safe
    /// only because the sole production appender (the mutation-entry CSN write) never has a second
    /// concurrent appender on the same key.
    if (!Cas::isPartFilePath(path))
    {
        if (auto tf = Cas::parseTableFilePath(path))
        {
            /// The LIFE is resolved once, here at buffer-open time, and captured by value below, so a
            /// finalize that runs later writes to the incarnation this open was admitted under -- never
            /// into whatever life the namespace name happens to denote when the callback fires.
            const Cas::NamespaceLifeId life
                = metadata_storage.store()->namespaceLife(metadata_storage.liveNamespace(tf->table_uuid));
            const std::string name = tf->tail;
            std::string prefix_bytes;
            if (mode == WriteMode::Append)
                if (auto existing = metadata_storage.store()->getNamespaceFile(life, name))
                    prefix_bytes = std::move(*existing);
            return std::make_unique<Cas::CaInlineWriteBuffer>(
                [this, life, name, carried = std::move(prefix_bytes)](std::string bytes)
                {
                    metadata_storage.store()->putNamespaceFile(life, name, carried + bytes);
                });
        }
        /// A loose disk file, including the startup write probe, is a plain mountpoint object.
        const std::string key = metadata_storage.serverRootId() + "/" + path;
        std::string prefix_bytes;
        if (mode == WriteMode::Append)
            if (auto existing = metadata_storage.store()->getMountpointObject(key))
                prefix_bytes = std::move(*existing);
        return std::make_unique<Cas::CaInlineWriteBuffer>(
            [this, key, carried = std::move(prefix_bytes)](std::string bytes)
            {
                metadata_storage.store()->putMountpointObject(key, carried + bytes);
            });
    }

    auto p = Cas::parsePartFilePath(path);
    auto r = p ? metadata_storage.route(*p) : std::nullopt;
    if (!r || r->file.empty())
        throw Exception(ErrorCodes::NOT_IMPLEMENTED,
            "ContentAddressedTransaction::writeFile: not a part file path: {}", path);

    const bool must_stay_blob = Cas::partFileMustStayBlob(r->file);
    const auto hash_algo = metadata_storage.store()->writeAlgo();

    if (must_stay_blob && metadata_storage.stagingBackend() == Cas::StagingBackend::S3)
    {
        /// Build the fixed-length CABL envelope header now (before
        /// the payload is streamed) so the staging object holds `[header][payload]` and the promote
        /// stays a verbatim server-side copy. The header carries a FRESH `incarnation_tag`; `build_id`
        /// is left 0 (not known at stream time — diagnostic-only, not read by GC/read paths). The
        /// buffer writes this header first, UNHASHED and excluded from the reported size, so the
        /// content key stays the pool's hash of `payload` and `blob_size` stays the payload size.
        std::string envelope_header = buildS3StagingBlobHeader(*r);
        /// The staged upload becomes durable in `sink->finalize()`, outside this request contract by
        /// design, so its admission is re-checked there through the callback below, against the
        /// generation captured HERE. The epoch in the key and the generation the finalize rechecks are
        /// one capture, so a remount between them cannot stage new-generation bytes under an old epoch.
        const Cas::PoolPtr pool = metadata_storage.store();
        const Cas::MountIncarnation incarnation = pool->captureMountIncarnation();
        const auto leaf = getRandomASCIIString(32) + ".tmp";
        const auto pool_staging_key = pool->layout().stagingKey(metadata_storage.serverRootId(), incarnation.writer_epoch, leaf);
        const auto staging_key = metadata_storage.stagingKey(incarnation.writer_epoch, leaf);
        const auto remote_storage = metadata_storage.objectStorage();

        /// Only the throttler travels: the caller's other settings describe its own buffer, not this upload.
        WriteSettings sink_settings;
        sink_settings.remote_throttler = Cas::makeUploadGuard(settings.remote_throttler, Cas::uploadStopCheck());
        auto object_sink = remote_storage->writeObject(
            StoredObject(staging_key), WriteMode::Rewrite, /*attributes=*/std::nullopt, DBMS_DEFAULT_BUFFER_SIZE, sink_settings);

        return std::make_unique<Cas::CaContentWriteBuffer>(
            std::move(object_sink),
            staging_key,
            std::move(envelope_header),
            hash_algo,
            buf_size,
            settings.use_adaptive_write_buffer,
            settings.adaptive_write_buffer_initial_size,
            [this, route = *r, hash_algo, remote_storage, pool_staging_key, throttler = settings.remote_throttler](
                const std::string & hash_hex, size_t size, const std::string & staging_object_key)
            {
                const Cas::BlobRef ref{hash_algo, Cas::codecFor(hash_algo).fromHex(hash_hex)};
                stageBlobPartFile(route, ref, size, staging_object_key, remote_storage, pool_staging_key, throttler);
            },
            [pool, generation = incarnation.fence_generation] { pool->checkFenceOrThrow(generation); });
    }

    /// Spill inline candidates locally on either backend, whether the per-file or transaction limit was reached.
    auto create_local_blob_writer = [this, route = *r, hash_algo, buf_size, throttler = settings.remote_throttler,
                                     adaptive = settings.use_adaptive_write_buffer, initial_size = settings.adaptive_write_buffer_initial_size]
    {
        return std::make_unique<Cas::CaContentWriteBuffer>(
            metadata_storage.scratchPath(),
            hash_algo,
            buf_size,
            adaptive,
            initial_size,
            [this, route, hash_algo, throttler](const std::string & hash_hex, size_t size, const std::string & temp_path)
            {
                const Cas::BlobRef ref{hash_algo, Cas::codecFor(hash_algo).fromHex(hash_hex)};
                stageBlobPartFile(route, ref, size, temp_path, nullptr, {}, throttler);
            });
    };

    if (must_stay_blob)
        return create_local_blob_writer();

    return std::make_unique<Cas::InlineCandidateWriteBuffer>(
        path, buf_size, Cas::kMaxManifestInlineEntryBytes, inline_write_budget, std::move(create_local_blob_writer),
        [this, route = std::move(*r), hash_algo, throttler = settings.remote_throttler](Cas::InlineCandidatePayloadPtr payload)
        {
            const auto bytes = payload->view();
            const auto ref = Cas::poolContentHash(hash_algo, bytes);

            auto staged_payload = std::make_shared<StagedPartFilePayload>();
            staged_payload->in_memory_payload = std::move(payload);
            staged_payload->remote_throttler = throttler;

            registerFinalizedPartFile(route, ref, bytes.size(), staged_payload);
        });
}

void ContentAddressedTransaction::createDirectory(const std::string &)
{
    /// Object storage has no real directories (mirrors the plain-rewritable transaction) -- but this is a
    /// Write: the gate makes it throw typed on a Vanished disk / 668 while uncertain, so a mutation is
    /// never silently accepted against an erased or unreachable backing (rev.7 §1 previously-no-op site).
    metadata_storage.checkOpAdmitted(CasOpClass::Write);
}

void ContentAddressedTransaction::createDirectoryRecursive(const std::string &)
{
    metadata_storage.checkOpAdmitted(CasOpClass::Write);
}

void ContentAddressedTransaction::discardStagingOf(const ContentAddressedMetadataStorage::Route & r)
{
    auto * st = findStaging(r);
    if (!st)
        return;
    st->content_removed.clear();
    clearEntries(*st);
    st->base_manifest_ref.reset();
    if (st->build)
    {
        st->build->abandon();
        st->build.reset();
    }
}

void ContentAddressedTransaction::removeDirectory(const std::string & path)
{
    /// CONTRACT: `removeDirectory`/`moveDirectory` mutate durable refs at CALL TIME, not at commit —
    /// this is the everything-immediate model, not a missed "defer to commit" opportunity. A part is
    /// committed after `finalize` and renamed afterwards; anything that goes wrong after one of these
    /// calls is undone by a COMPENSATING operation over already-committed state, the same way upstream MergeTree's own
    /// `rollbackPartsToTemporaryState` and outdated-part cleanup run over committed disk state rather
    /// than an in-memory intent log. Recording these as staged intents and applying them at commit would
    /// duplicate that compensation machinery for no correctness gain.
    ///
    /// Remove gate (rev.7 §1): a Vanished disk answers no-op success (nothing to remove -- truth), so the
    /// enclosing DROP completes; a transient / IdentityLost disk throws 668 (the DROP re-queues).
    if (metadata_storage.checkOpAdmitted(CasOpClass::Remove) == CasOpAdmission::TruthAbsent)
        return;

    /// The MergeTree fast-removal path unlinks a part's files one by one (no-ops here) and then
    /// calls removeDirectory(<part>) - the SINGLE authoritative point at which the part's ref must
    /// be unlinked. Part dirs route to dropRef; anything else is a no-op (object
    /// storage has no real directories; tables/detached/shadow are removed via removeRecursive).
    if (auto r = routeOf(path); r && !r->ref.empty() && r->file.empty())
    {
        metadata_storage.partAccess()->dropRefIfPresent(r->refKey());
        discardStagingOf(*r);
        return;
    }
}

void ContentAddressedTransaction::removeRecursive(const std::string & path, const ShouldRemoveObjectsPredicate & /*should_remove_objects*/)
{
    /// Removal = pointer-unlink + deferred GC: only refs and verbatim files go; the shared
    /// blobs/trees are reclaimed by Cas::Gc once unreachable. The predicate gates backing-object
    /// deletion, which CA always defers, so it is intentionally ignored here.

    /// Remove gate (rev.7 §1): a Vanished disk answers no-op success (nothing to remove), so a
    /// vanished-disk table's DROP -- which reaches here via `removeSharedRecursive` -- completes; a
    /// transient / IdentityLost disk throws 668 (the DROP re-queues, drains after recovery/FORGET).
    if (metadata_storage.checkOpAdmitted(CasOpClass::Remove) == CasOpAdmission::TruthAbsent)
        return;

    /// FREEZE shadow shapes first (a shadow table dir also satisfies parseTableUuid).
    if (Cas::isShadowPath(path))
    {
        if (auto p = Cas::parsePartFilePath(path); p && !p->backup_name.empty() && p->file.empty())
        {
            const auto ns = metadata_storage.shadowNamespace(p->shadow_table_dir);
            metadata_storage.partAccess()->dropRefIfPresent({ns, p->part_name});
            return;
        }
        if (Cas::endsWithTableUuidPair(path))
        {
            metadata_storage.partAccess()->dropNamespace(metadata_storage.shadowNamespace(path));
            return;
        }
        /// Backup root / intermediate dir (SYSTEM UNFREEZE WITH NAME): drop every shadow
        /// namespace under it. Canonicalize because callers hand trailing-slash dirs.
        std::string prefix = path;
        while (!prefix.empty() && prefix.back() == '/')
            prefix.pop_back();
        /// RECORD AND CONTINUE, and the reason is the shape of the alternative. Refusing the DROP would
        /// make the obstacle permanent, blocked by the one operation that could have cleared it. The GC
        /// round does not clear it either. For a ref-family key that is a test's claim rather than this
        /// comment's: `CasRefGc.UnIncarnatedRefKeyAbortsRefFoldingWithoutWedgingTheRound` runs a round
        /// over such a key and holds that the round deletes nothing and the key survives it. For a
        /// `_files`-family key the round never gets the chance: `Cas::Gc`'s fold only LISTs
        /// `casRefsPrefix()`, never `rootsPrefix()`, so such a key sits outside anything a round scans.
        /// Continuing drops every namespace the enumeration DID name; the offending key stays as
        /// reported debris. It cannot hide a namespace that has any well-formed key of its own, because
        /// attribution is per key.
        const Cas::NamespaceListing listing
            = metadata_storage.store()->listNamespaces(metadata_storage.shadowScope(prefix));
        for (const Cas::UnattributableNamespaceKey & bad : listing.skipped)
            LOG_ERROR(getLogger("ContentAddressedTransaction"),
                "removeRecursive('{}'): key '{}' names no namespace life and was left in place ({}). "
                "Every namespace this enumeration did name is still dropped; run `cas-fsck` to enumerate "
                "such keys.", path, bad.key, bad.reason);
        for (const auto & ns : listing.namespaces)
            metadata_storage.partAccess()->dropNamespace(Cas::RootNamespace{ns});
        return;
    }

    /// Table dir: the table's namespace (live + folded-in detached refs) and every verbatim
    /// file go in one dropNamespace.
    if (auto uuid = Cas::parseTableUuid(path))
    {
        std::optional<Cas::OwnerScope> shutdown_owner;
        if (Cas::tableRemovalResumesAfterRestart(path))
            shutdown_owner.emplace(Cas::OwnerScope::background([]
            {
                if (CurrentMetrics::get(CurrentMetrics::IsServerShuttingDown))
                    throw Exception(ErrorCodes::ABORTED, "CAS table namespace removal stopped by server shutdown");
            }));
        metadata_storage.partAccess()->dropNamespace(metadata_storage.liveNamespace(*uuid));
        return;
    }

    if (auto p = Cas::parsePartFilePath(path))
    {
        auto r = metadata_storage.route(*p);
        /// The detached CONTAINER dir (DROP DETACHED / table-detach): drop all detached refs.
        if (r && r->ref.empty() && p->part_name == Cas::kDetachedDirName)
        {
            for (const auto & ref : metadata_storage.detachedRefNames(r->ns))
                metadata_storage.partAccess()->dropRefIfPresent({r->ns, ref});
            return;
        }
        /// The moving CONTAINER dir (MOVE-to-CA fix, mirrors detached): the mover's crash-cleanup
        /// (MergeTreeData.cpp, MOVING_DIR_NAME) calls this at table load to reclaim every staging
        /// ref an interrupted move left behind.
        if (r && r->ref.empty() && p->part_name == Cas::kMovingDirName)
        {
            for (const auto & ref : metadata_storage.movingRefNames(r->ns))
                metadata_storage.partAccess()->dropRefIfPresent({r->ns, ref});
            return;
        }
        /// A single part dir (live or detached): drop its ref.
        if (r && !r->ref.empty() && r->file.empty())
        {
            metadata_storage.partAccess()->dropRefIfPresent(r->refKey());
            discardStagingOf(*r);
            return;
        }
        /// A projection subdir: virtual (nested in the parent tree) - removal is a no-op; the
        /// blobs go when the part's ref does.
        if (r && !r->ref.empty())
            return;
    }

    /// Table-level SUBDIRECTORY (deduplication_logs/, partition_exports/): remove every verbatim file under it.
    if (auto tf = Cas::parseTableFilePath(path))
    {
        /// The READABLE resolution, which is the non-creating one (`namespaceFilesLifeIfReadable` answers
        /// an uncataloged namespace from a catalog-only lookup and writes nothing): a removal must never
        /// birth the namespace it is removing from. No life means there is nothing here to remove.
        const auto life = metadata_storage.readableNamespaceFilesLife(
            metadata_storage.liveNamespace(tf->table_uuid));
        if (!life)
            return;
        const std::string prefix = tf->tail + "/";
        for (const auto & name : metadata_storage.store()->listNamespaceFiles(*life))
            if (name.starts_with(prefix))
                metadata_storage.store()->removeNamespaceFile(*life, name);
        return;
    }
}

void ContentAddressedTransaction::createHardLink(const std::string & path_from, const std::string & path_to)
{
    /// Write gate (rev.7 §1).
    metadata_storage.checkOpAdmitted(CasOpClass::Write);
    auto src = routeOf(path_from);
    auto dst = routeOf(path_to);
    if (!src || src->file.empty() || !dst || dst->file.empty())
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "ContentAddressed: createHardLink requires two part-file paths: {} -> {}", path_from, path_to);

    auto & dst_st = stagingFor(*dst);

    /// Content file. Prefer an entry staged earlier in THIS transaction (the destination PartWriteTxn
    /// re-observes the blob via cold reuse — its own dependency); else carry forward from the
    /// COMMITTED source part (`TrustedManifest` evidence pinned by the witnessed live
    /// source tree, W-EVIDENCE).
    Cas::ManifestEntry entry;
    if (auto * src_st = findStaging(*src))
    {
        auto it = std::find_if(src_st->entries.begin(), src_st->entries.end(),
            [&](const Cas::ManifestEntry & e) { return e.path == src->file; });
        if (it != src_st->entries.end())
        {
            entry = *it;
            auto staged_payload = findStagedPayload(*src_st, src->file);
            auto source = copySourceOf(*src_st, src->file);
            auto & build = buildFor(*dst, dst_st);
            if (!staged_payload)
                build.adoptEvidence(entry);
            entry.path = dst->file;

            putEntryForHardLinkOrMove(dst_st, std::move(entry), std::move(source), std::move(staged_payload));
            return;
        }
    }

    /// Carry forward from the COMMITTED source part: resolve it fresh, find the named entry, record a
    /// TOKENLESS W-EVIDENCE dep for its blob (no HEAD before precommit; promote re-proves it). The decode is
    /// served from the manifest cache when warm, so a burst of hardlinks from one source part costs no
    /// manifest request after the first.
    auto resolved = metadata_storage.partAccess()->resolveCopySource(src->refKey());
    if (!resolved)
        throw Exception(ErrorCodes::FILE_DOESNT_EXIST,
            "ContentAddressed: createHardLink source part missing: {}", path_from);
    auto & borrowed = copy_sources_by_part[src->refKey().cacheKey()];
    if (!borrowed || !(borrowed->manifest_ref == resolved->manifest_ref))
        borrowed = std::make_shared<Cas::CopySource>(std::move(*resolved));

    const auto * src_entry = Cas::findEntry(borrowed->manifest->entries, src->file);
    if (!src_entry)
        throw Exception(ErrorCodes::FILE_DOESNT_EXIST,
            "ContentAddressed: createHardLink source file missing in manifest: {}", path_from);

    buildFor(*dst, dst_st).adoptEvidence(*src_entry);
    entry = *src_entry;
    entry.path = dst->file;
    auto source = entry.placement == Cas::EntryPlacement::Blob ? borrowed : nullptr;

    putEntryForHardLinkOrMove(dst_st, std::move(entry), std::move(source), {});
}

void ContentAddressedTransaction::setLastModified(const std::string &, const Poco::Timestamp &)
{
    /// Timestamps are derived for content addressing (the publish stamp), so accept and ignore them -- but
    /// gate as a Write (previously-no-op site, rev.7 §1): never silently accept it on a Vanished/uncertain
    /// disk.
    metadata_storage.checkOpAdmitted(CasOpClass::Write);
}

void ContentAddressedTransaction::chmod(const String &, mode_t)
{
    notYet("chmod");
}

void ContentAddressedTransaction::setReadOnly(const std::string &)
{
    /// Read-only flags have no content-addressed representation — accept and ignore them -- but gate as a
    /// Write (previously-no-op site, rev.7 §1).
    metadata_storage.checkOpAdmitted(CasOpClass::Write);
}

void ContentAddressedTransaction::moveDirectory(const std::string & path_from, const std::string & path_to)
{
    /// Write gate (rev.7 §1): mutates durable refs immediately -- throw before touching them on a
    /// Vanished/uncertain disk.
    metadata_storage.checkOpAdmitted(CasOpClass::Write);
    /// Same call-time-durability-plus-compensation contract as `removeDirectory` above: this mutates
    /// durable refs immediately rather than staging an intent for commit; see the contract note there.
    auto src_p = Cas::parsePartFilePath(path_from);
    auto dst_p = Cas::parsePartFilePath(path_to);
    auto src = src_p ? metadata_storage.route(*src_p) : std::nullopt;
    auto dst = dst_p ? metadata_storage.route(*dst_p) : std::nullopt;

    /// RENAME TABLE / cross-engine move: both endpoints are TABLE dirs. Republish every ref (live
    /// and folded-in `detached/`-prefixed refs) plus every verbatim file under the new table
    /// identity, then drop the old namespace (the blobs/trees are content-addressed and untouched).
    ///
    /// There is no native cross-namespace atomicity (object storage has no directory rename, unlike a
    /// non-CAS disk where RENAME TABLE is a single atomic directory rename). This is a best-effort
    /// multi-op move, but it is RE-DRIVABLE/IDEMPOTENT: `republishRef` no-ops when the source ref is
    /// already gone (resolveRef miss after a prior drive moved it), `putNamespaceFile` is
    /// last-writer-wins (re-putting identical bytes is a no-op), and `dropNamespace` of an
    /// already-empty/absent namespace is a no-op. So a mid-loop throw leaves the table SPLIT across the
    /// two namespaces, but re-driving the SAME rename completes it. There is no in-call compensation;
    /// true atomicity would need a durable move-journal (deliberately out of scope — it would touch the
    /// tested GC/journal layer). On partial failure we log loudly so the split state is diagnosable.
    if (auto src_table = Cas::parseTableUuid(path_from))
    {
        if (auto dst_table = Cas::parseTableUuid(path_to))
        {
            const auto from_ns = metadata_storage.liveNamespace(*src_table);
            const auto to_ns = metadata_storage.liveNamespace(*dst_table);
            try
            {
                for (const auto & [ref, _] : metadata_storage.store()->listRefs(from_ns))
                    if (const auto renamed = metadata_storage.partAccess()->republishRef({from_ns, ref}, {to_ns, ref}))
                        retargetCopySource({from_ns, ref}, {to_ns, ref}, *renamed);
                /// Asymmetric by necessity: the SOURCE is read, so it resolves readably and contributes
                /// nothing when it has no life; the DESTINATION is written, so it resolves the minting way
                /// and is born here if the rename is what first creates it. Resolved only once the source
                /// actually has files to move, so a rename of a table with none does not mint a life for a
                /// destination nothing is written to.
                const auto from_life = metadata_storage.readableNamespaceFilesLife(from_ns);
                const std::vector<String> file_names
                    = from_life ? metadata_storage.store()->listNamespaceFiles(*from_life) : std::vector<String>{};
                if (!file_names.empty())
                {
                    const Cas::NamespaceLifeId to_life = metadata_storage.store()->namespaceLife(to_ns);
                    for (const auto & name : file_names)
                        if (auto bytes = metadata_storage.store()->getNamespaceFile(*from_life, name))
                            metadata_storage.store()->putNamespaceFile(to_life, name, *bytes);
                }
                metadata_storage.partAccess()->dropNamespace(from_ns);
            }
            catch (...)
            {
                LOG_ERROR(getLogger("ContentAddressedTransaction"),
                    "RENAME TABLE move was only partially applied: the table is SPLIT across namespaces "
                    "'{}' and '{}'. The move is idempotent — retrying the same RENAME re-drives it to "
                    "completion (already-moved refs/files are no-ops). Underlying error: {}",
                    from_ns.string(), to_ns.string(), getCurrentExceptionMessage(/*with_stacktrace=*/false));
                throw;
            }
            return;
        }
    }

    if (!src || !dst)
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "ContentAddressed: moveDirectory cannot classify {} -> {}", path_from, path_to);

    /// Projection MATERIALIZE/merge renames the staged <proj>_<n>.tmp_proj subdir to <proj>.proj
    /// inside the SAME staged part: re-key the staged entry-name prefixes so the published tree
    /// carries the final keys.
    if (!src->file.empty() && !dst->file.empty()
        && src->ns.string() == dst->ns.string() && src->ref == dst->ref
        && src->file.ends_with(".tmp_proj") && dst->file.ends_with(".proj"))
    {
        if (auto * st = findStaging(*src))
        {
            const std::string old_prefix = src->file + "/";
            const std::string new_prefix = dst->file + "/";
            /// Re-keying entry by entry onto a staged `.proj` would merge the two directories, not replace one.
            if (std::any_of(st->entries.begin(), st->entries.end(),
                    [&](const Cas::ManifestEntry & e) { return e.path.starts_with(new_prefix); }))
                throw Exception(ErrorCodes::LOGICAL_ERROR,
                    "ContentAddressed: moveDirectory {} -> {}: the destination projection directory is already staged",
                    path_from, path_to);
            std::vector<std::string> vacated;
            for (const auto & entry : st->entries)
                if (entry.path.starts_with(old_prefix))
                    vacated.push_back(entry.path);
            markVacatedInBase(*src, *st, vacated);
            for (auto & entry : st->entries)
                if (entry.path.starts_with(old_prefix))
                    rekeyEntry(*st, entry, new_prefix + entry.path.substr(old_prefix.size()));
            return;
        }
    }

    /// Every remaining shape is a PART-DIR move: (ns, ref) -> (ns', ref') with empty files. This
    /// uniformly covers tmp->final (staged), committed renames (delete_tmp_, merge results),
    /// DETACH (live -> detached ns), detached renames (attaching_/deleting_), and ATTACH
    /// (detached -> live ns) - in the new layout they are all the same two moves: re-key any
    /// staging, then move any committed ref.
    if (!src->ref.empty() && src->file.empty() && !dst->ref.empty() && dst->file.empty())
    {
        const std::pair<std::string, std::string> src_key{src->ns.string(), src->ref};
        const std::pair<std::string, std::string> dst_key{dst->ns.string(), dst->ref};
        if (src_key == dst_key)
            return;

        /// Re-key a STAGED source into the destination. A move carries the
        /// SOURCE's content to the destination — the POSIX `rename` semantic the rest of MergeTree
        /// assumes, and exactly what `moveFile` does (`dst[file] = src_bytes`). On the happy path the
        /// destination staging is freshly-created/empty so there is no collision at all; this only
        /// matters if some future op-order stages the same mutable file under BOTH keys.
        bool had_staged_source = false;
        /// The committed manifest the source staging was based on (a rename of a committed part with
        /// staged edits, e.g. a rollback's `delete_tmp_`); the re-key below drops it from the overlay.
        std::optional<Cas::ManifestRef> staged_source_base;
        bool replacing_source_segments = false;
        if (auto src_it = parts.find(src_key); src_it != parts.end())
        {
            had_staged_source = true;
            PartStaging & dst_st = parts[dst_key];
            PartStaging & src_st = src_it->second;
            staged_source_base = src_st.base_manifest_ref;
            replacing_source_segments = src_st.has_finalized_file_write && hasTopLevelFile(src_st.entries);
            /// A written file still has provisional Blob placement. A borrowed Inline can
            /// represent the same bytes, so compare its payload to the staged file's full hash.
            /// Check every collision before moving ownership out of the source.
            for (const auto & entry : src_st.entries)
            {
                const auto existing = std::find_if(dst_st.entries.begin(), dst_st.entries.end(),
                    [&](const Cas::ManifestEntry & other) { return other.path == entry.path; });
                if (existing == dst_st.entries.end() || *existing == entry)
                    continue;
                if (existing->placement != entry.placement && existing->size() == entry.size())
                {
                    const bool source_is_blob = entry.placement == Cas::EntryPlacement::Blob;
                    const auto & blob = source_is_blob ? entry : *existing;
                    const auto & inlined = source_is_blob ? *existing : entry;
                    const auto staged_payload = findStagedPayload(source_is_blob ? src_st : dst_st, blob.path);
                    if (staged_payload && staged_payload->allow_inline_by_name && blob.blob_size <= Cas::kMaxManifestInlineEntryBytes
                        && Cas::poolContentHash(blob.ref.algo, inlined.inline_bytes) == blob.ref)
                        continue;
                }
                throw Exception(ErrorCodes::LOGICAL_ERROR,
                    "ContentAddressed: moveDirectory file collision on '{}' ({} -> {}): "
                    "source and destination staged different entries for the same file",
                    entry.path, src->ref, dst->ref);
            }
            for (auto & entry : src_st.entries)
            {
                auto source = copySourceOf(src_st, entry.path);
                auto staged_payload = findStagedPayload(src_st, entry.path);
                putEntryForHardLinkOrMove(dst_st, std::move(entry), std::move(source), std::move(staged_payload));
            }
            /// Carry any staged removal marks forward too — a re-key of the
            /// staging key must not silently drop them.
            for (const auto & file : src_st.content_removed)
                dst_st.content_removed.insert(file);
            dst_st.has_finalized_file_write |= src_st.has_finalized_file_write;
            if (!dst_st.build)
            {
                dst_st.build = std::move(src_st.build);
            }
            else if (src_st.build)
            {
                /// Two Builds for one destination part: keep the destination's; the source build's
                /// deps ride the staged entries (re-observed by the destination build at adopt
                /// time is unnecessary - entries staged via putBlob/adopt carry deps in the SOURCE
                /// build... merge conservatively by abandoning nothing and re-observing):
                for (const auto & entry : dst_st.entries)
                    if (entry.placement == Cas::EntryPlacement::Blob && !findStagedPayload(dst_st, entry.path))
                        dst_st.build->adoptEvidence(entry);
                src_st.build->abandon();
            }
            parts.erase(src_it);

            /// A freshly-written part finalized tmp->final is re-keyed in the
            /// overlay above (entries, removal marks, staging sources and build moved src->dst). The durable publish
            /// happens only in this transaction's commit (the existing publishStaging loop), not in
            /// this method. `MergeTree` commits a part right after `finalize` and renames it afterwards,
            /// so this re-key serves a rename staged before any commit. No early-published ref to
            /// compensate on abort within this method (see ~ContentAddressedTransaction).
        }

        if (had_staged_source)
        {
            /// A nested text-index sub-storage (MergeTask/MutateTask createTemporaryTextIndexStorage)
            /// may have DURABLY published a committed scratch ref at THIS part's own path holding only
            /// `<part>/text_index_tmp/` files. That ref is not ours and is not staged; drop it now so the
            /// overlay we publish in commit() is the authoritative manifest. The same goes for the base of
            /// our own staged edits (its content now rides the destination staging). Anything else committed
            /// under the staged name is another writer's part: refuse, as `publishStaging` does for the same state.
            const auto committed_at_src = metadata_storage.partAccess()->getView(src->refKey(), Cas::Freshness::ForceFresh);
            if (staged_source_base && !committed_at_src)
                Cas::throwCasOwnershipConflict("ContentAddressedTransaction: {} was dropped while its staged edits were being renamed; "
                    "the operation must be re-resolved", path_from);
            if (committed_at_src)
            {
                const Cas::ManifestRef committed_ref = committed_at_src->manifestId().ref;
                const auto & base_entries = committed_at_src->manifest()->entries;
                const bool ours = staged_source_base && *staged_source_base == committed_ref;
                if (!ours && (!replacing_source_segments || hasTopLevelFile(base_entries)))
                    Cas::throwCasOwnershipConflict("ContentAddressedTransaction: {} was published as a part by another writer while a staged part is renamed from it",
                        path_from);
                /// Our staged edits ride on their base: rename the committed ref now (durable at this call, like
                /// every committed-part rename) and give the destination staging that manifest as its base, so
                /// `publishStaging` merges the delta into it under the new name the way it does for an edit in
                /// place; files neither removed nor rewritten survive. The rename is conditional on the manifest
                /// the ownership check read.
                if (ours && (!replacing_source_segments || hasTopLevelFile(base_entries)))
                {
                    const auto renamed = metadata_storage.partAccess()->renameCommittedRef(src->refKey(), dst->refKey(), committed_ref);
                    if (!renamed)
                        Cas::throwCasOwnershipConflict("ContentAddressedTransaction: {} was dropped while a staged part was renamed from it", path_from);
                    parts[dst_key].base_manifest_ref = renamed->destination;
                    retargetCopySource(src->refKey(), dst->refKey(), *renamed);
                    return;
                }
                if (metadata_storage.partAccess()->dropRefExact(src->refKey(), committed_ref) == Cas::Removal::Mismatch)
                    Cas::throwCasOwnershipConflict("ContentAddressedTransaction: {} was repointed while a staged part was renamed from it", path_from);
            }
            return;
        }

        /// Rename any COMMITTED source ref (a merge/mutation result rename, DETACH, ATTACH, a
        /// delete_tmp_ rename, an early-committed child ref being renamed away). Absent = a pure
        /// staged/tmp move, or a rename of a part whose publish never happened (a rollback's delete_tmp_
        /// rename of an unpublished part) - nothing durable to touch. The facade picks the mechanism.
        if (const auto renamed = metadata_storage.partAccess()->renameCommittedRef(src->refKey(), dst->refKey()))
            retargetCopySource(src->refKey(), dst->refKey(), *renamed);
        return;
    }

    throw Exception(ErrorCodes::LOGICAL_ERROR,
        "ContentAddressed: moveDirectory from {} to {} has an unsupported shape", path_from, path_to);
}

void ContentAddressedTransaction::moveFile(const std::string & path_from, const std::string & path_to)
{
    /// Write gate (rev.7 §1). (`replaceFile` delegates here, so its own gate below is defense in depth.)
    metadata_storage.checkOpAdmitted(CasOpClass::Write);
    /// Verbatim table-level files and loose mountpoint files: physically move the object (the
    /// mutation entry tmp_mutation_N.txt -> mutation_N.txt rename; already durable from its finalize).
    if (!Cas::isPartFilePath(path_from) && !Cas::isPartFilePath(path_to))
    {
        auto move_table_verbatim = [&](const Cas::TableFilePath & src_tf,
                                       const Cas::TableFilePath & dst_tf)
        {
            const Cas::RootNamespace src_ns = metadata_storage.liveNamespace(src_tf.table_uuid);
            const Cas::RootNamespace dst_ns = metadata_storage.liveNamespace(dst_tf.table_uuid);
            if (src_ns.string() == dst_ns.string() && src_tf.tail == dst_tf.tail)
                return;
            /// A verbatim rename is emulated as get(src) -> put(dst) -> remove(src) because object
            /// storage has no atomic rename. SINGLE-WRITER CONTRACT: only the owning server renames its
            /// own table-level verbatim files (mutation entries), so there is no concurrent writer to
            /// race the blind put(dst) against — the put's last-writer-wins is safe under that contract.
            /// Idempotent re-drive: if the source is already gone but the destination is present, a
            /// previous drive completed this move — treat as done (matches a re-driven FS rename, which
            /// is an ENOENT-tolerant no-op) instead of throwing FILE_DOESNT_EXIST. An unrelated
            /// pre-existing destination can never reach this branch: destination names derive
            /// deterministically from source names, and the SINGLE-WRITER contract means only this
            /// move's own prior drive can have produced it.
            /// The source resolves readably (a move reads it) and the destination the minting way (a move
            /// writes it). A source namespace with no readable life has no file to move, which is the same
            /// outcome as an absent object and takes the identical already-moved / genuinely-missing split
            /// below -- so absence of a life is not a separate error path.
            const auto src_life = metadata_storage.readableNamespaceFilesLife(src_ns);
            const auto src_bytes = src_life
                ? metadata_storage.store()->getNamespaceFile(*src_life, src_tf.tail)
                : std::nullopt;
            if (!src_bytes)
            {
                const auto dst_probe = metadata_storage.readableNamespaceFilesLife(dst_ns);
                if (dst_probe && metadata_storage.store()->getNamespaceFile(*dst_probe, dst_tf.tail))
                    return;
                throw Exception(ErrorCodes::FILE_DOESNT_EXIST, "ContentAddressed: moveFile source missing: {}", path_from);
            }
            metadata_storage.store()->putNamespaceFile(
                metadata_storage.store()->namespaceLife(dst_ns), dst_tf.tail, *src_bytes);
            metadata_storage.store()->removeNamespaceFile(*src_life, src_tf.tail);
        };
        auto src_tf = Cas::parseTableFilePath(path_from);
        auto dst_tf = Cas::parseTableFilePath(path_to);
        if (src_tf && dst_tf)
        {
            move_table_verbatim(*src_tf, *dst_tf);
            return;
        }
        /// Loose mountpoint files (rare): read + put + remove plain objects. The same single-writer
        /// contract + idempotent re-drive as the table-verbatim branch above.
        const std::string src_key = metadata_storage.serverRootId() + "/" + path_from;
        const std::string dst_key = metadata_storage.serverRootId() + "/" + path_to;
        if (src_key == dst_key)
            return;
        auto bytes = metadata_storage.store()->getMountpointObject(src_key);
        if (!bytes)
        {
            if (metadata_storage.store()->getMountpointObject(dst_key))
                return;
            throw Exception(ErrorCodes::FILE_DOESNT_EXIST, "ContentAddressed: moveFile source missing: {}", path_from);
        }
        metadata_storage.store()->putMountpointObject(dst_key, *bytes);
        metadata_storage.store()->removeMountpointObject(src_key);
        return;
    }

    auto src = routeOf(path_from);
    auto dst = routeOf(path_to);
    /// A part-DIRECTORY rename reaching moveFile (PartsTemporaryRename::rollBackAll undoes an
    /// attach via moveFile): delegate to moveDirectory, which owns directory shapes.
    if (src && dst && !src->ref.empty() && src->file.empty() && !dst->ref.empty() && dst->file.empty())
    {
        /// Owed to the reserved name: only the undo reaches here, and SQL rejects a part left under it.
        const auto owed = Cas::OwnerScope::owed();
        moveDirectory(path_from, path_to);
        return;
    }
    if (!src || src->file.empty() || !dst || dst->file.empty())
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "ContentAddressed: moveFile requires two part-file paths: {} -> {}", path_from, path_to);

    auto & src_st = stagingFor(*src);
    /// The destination part may already be committed (an atomic `.tmp -> final` rename of a mutable
    /// file inside it), so it needs its base manifest like any other write to a committed part. A
    /// directory re-key in `moveDirectory` fills `parts[dst_key]` directly: its destination is always a new name.
    auto & dst_st = stagingFor(*dst);

    /// Staged content entry re-keys in place (cross-part included; dependencies follow the entries).
    /// canonical policy: SOURCE-wins — a move/rename carries the source's content to the destination,
    /// overwriting any prior dest bytes (the POSIX `rename` semantic, and what the atomic-write
    /// `.tmp -> final` rename requires). moveDirectory's staged merge is aligned to this same policy.
    auto it = std::find_if(src_st.entries.begin(), src_st.entries.end(),
        [&](const Cas::ManifestEntry & e) { return e.path == src->file; });
    if (it != src_st.entries.end())
    {
        if (&src_st == &dst_st && src->file == dst->file)
            return;
        auto entry = *it;
        auto source = copySourceOf(src_st, src->file);
        auto staged_payload = findStagedPayload(src_st, src->file);
        if (&src_st != &dst_st)
        {
            auto & build = buildFor(*dst, dst_st);
            if (!staged_payload)
                build.adoptEvidence(entry);
        }
        entry.path = dst->file;
        markVacatedInBase(*src, src_st, {src->file});

        putEntryForHardLinkOrMove(dst_st, std::move(entry), std::move(source), std::move(staged_payload));
        eraseEntry(src_st, src->file);
        return;
    }
    /// Source not staged in this transaction: this would cover a standalone one-shot rename of a
    /// committed `txn_version.txt` file. Atomic-write storages (including CA) bypass that rename:
    /// `VersionMetadataOnDisk::storeInfoToDataPartStorage` writes `txn_version.txt` directly, with no
    /// `.tmp` + `replaceFile` dance. This branch therefore has no live caller and is retained only as
    /// a fail-loud guard for an unsupported mutation shape.
    throw Exception(ErrorCodes::LOGICAL_ERROR, "ContentAddressed: moveFile source not staged: {}", path_from);
}

void ContentAddressedTransaction::replaceFile(const std::string & path_from, const std::string & path_to)
{
    /// Write gate (rev.7 §1): refuse before dropping staged destination state on a Vanished/uncertain disk.
    metadata_storage.checkOpAdmitted(CasOpClass::Write);
    moveFile(path_from, path_to);
}

void ContentAddressedTransaction::unlinkFile(const std::string & path, bool if_exists, bool /*should_remove_objects*/)
{
    /// Part file. Two sub-cases:
    ///   1. A file STAGED in this transaction (content entry or legacy mutable bytes): drop the
    ///      staged state so it never reaches the published tree; a committed file it rewrote also gets the mark of 2.
    ///   2. A COMMITTED CONTENT file (not staged here): stage a REMOVAL MARK
    ///      (`content_removed`). The mark is resolved at publish (`publishStaging`): a repoint
    ///      republishes the manifest minus the removed paths, UNLESS this same transaction also
    ///      drops the whole part directory (`removeDirectory`), in which case the mark is
    ///      superseded — see `removeDirectory` below.
    ///
    /// This is a load-bearing invariant; do not "fix" it with a blanket fail-closed assert:
    /// On a content-addressed disk a committed part is ONE atomic ref (its manifest tree); the removal
    /// UNIT is the whole-part ref-drop done by `removeDirectory(<part>)`, NOT per-file unlinks. The
    /// MergeTree fast-removal path (IMergeTreeDataPart::remove) unlinks EVERY part file one-by-one and
    /// THEN calls `removeDirectory` — so a batched per-file unlink storm immediately followed by a
    /// ref-drop in the SAME transaction must cost exactly one ref-drop and zero repoints, not one
    /// repoint per unlinked file. `removeDirectory` clears any marks staged here for the same ref
    /// before the transaction publishes, which is what makes the storm-then-drop shape free. A lone
    /// surgical unlink NOT followed by a ref-drop in the same transaction (ATTACH's
    /// `removeVersionMetadata`, a future backfill/repair delete) resolves to one repoint-remove —
    /// this closes the file's former fail-open (a committed content file could never actually be
    /// deleted on its own; this behavior now closes that earlier fail-open.
    ///
    /// Remove gate (rev.7 §1): a Vanished disk answers no-op success; a transient / IdentityLost disk
    /// throws 668.
    if (metadata_storage.checkOpAdmitted(CasOpClass::Remove) == CasOpAdmission::TruthAbsent)
        return;
    if (auto r = routeOf(path); r && !r->file.empty())
    {
        auto & st = stagingFor(*r);
        const bool staged_here = std::any_of(st.entries.begin(), st.entries.end(),
                           [&](const Cas::ManifestEntry & e) { return e.path == r->file; });
        if (staged_here)
            markVacatedInBase(*r, st, {r->file});
        eraseEntry(st, r->file);
        if (!staged_here)
        {
            /// One fresh resolve per (transaction, ref), not per file: the MergeTree fast-removal path
            /// unlinks every file of the part through THIS transaction right before removeDirectory.
            /// The first unlink resolves ForceFresh; the rest of the burst reads the retained view.
            const String memo_key = r->refKey().cacheKey();
            const bool already_proven = force_fresh_validated_refs.contains(memo_key);
            const auto view = metadata_storage.partAccess()->getView(
                r->refKey(), already_proven ? Cas::Freshness::CachedForLoad : Cas::Freshness::ForceFresh);
            if (view && !already_proven)
                force_fresh_validated_refs.insert(memo_key);
            if (!view || !view->hasFile(r->file))
            {
                if (if_exists)
                    return;
                throw Exception(
                    ErrorCodes::FILE_DOESNT_EXIST,
                    "ContentAddressed: unlinkFile target does not exist: {}",
                    path);
            }
            st.content_removed.insert(r->file);
        }
        return;
    }

    /// Verbatim table-level / loose mountpoint file: reclaim the object NOW (GC never scans them;
    /// a pruned mutation entry would otherwise leak until DROP.
    if (auto tf = Cas::parseTableFilePath(path))
    {
        /// Readable resolution, i.e. the non-creating one: an unlink must not birth a namespace -- and
        /// `unlinkFile(..., if_exists = true)` is called from cleanup paths whose whole contract is to be
        /// a no-op. No life means no such file, exactly the absent case the branch below already handles.
        const auto life = metadata_storage.readableNamespaceFilesLife(
            metadata_storage.liveNamespace(tf->table_uuid));
        if (!life || !metadata_storage.store()->getNamespaceFile(*life, tf->tail))
        {
            if (if_exists)
                return;
            throw Exception(
                ErrorCodes::FILE_DOESNT_EXIST,
                "ContentAddressed: unlinkFile target does not exist: {}",
                path);
        }
        metadata_storage.store()->removeNamespaceFile(*life, tf->tail);
        return;
    }
    /// Loose mountpoint file: exact-token delete of the plain object.
    const String key = metadata_storage.serverRootId() + "/" + path;
    if (!metadata_storage.store()->getMountpointObject(key))
    {
        if (if_exists)
            return;
        throw Exception(
            ErrorCodes::FILE_DOESNT_EXIST,
            "ContentAddressed: unlinkFile target does not exist: {}",
            path);
    }
    metadata_storage.store()->removeMountpointObject(key);
}

void ContentAddressedTransaction::truncateFile(const std::string &, size_t)
{
    throw Exception(ErrorCodes::NOT_IMPLEMENTED,
        "truncateFile is not supported on a content-addressed disk (blobs are immutable; "
        "whole-file rewrites replace the staged entry instead)");
}

}

namespace DB::Cas
{

namespace
{
/// Ceiling for a CAS write-buffer allocation. An extreme `max_compress_block_size` (or any other
/// out-of-range buffer-size setting -- fuzzed or misconfigured) flows into `writeFile`'s `buf_size` /
/// `adaptive_write_buffer_initial_size` and, unclamped, reaches `Memory::alloc` where the allocator's
/// `checkSize` (>= 0x8000000000000000) fires a `LOGICAL_ERROR` and aborts the server in
/// debug/sanitizer builds. The ordinary MergeTree writers clamp compress-block sizes to 256 MiB
/// (`MergeTreeWriterSettings::MAX_COMPRESS_BLOCK_SIZE`) for exactly this reason; the CAS write path
/// received the value unclamped. Mirror that ceiling here, at the allocation site, so no caller can
/// pass an absurd size to the allocator. 256 MiB is duplicated (not #included) to keep the Disks layer
/// free of a Storages/MergeTree dependency; the regression guard is
/// `04070_no_crash_extreme_compress_block_size` run on a content-addressed storage policy.
constexpr size_t kMaxCasWriteBufferBytes = 256ULL * 1024 * 1024;

size_t clampCasWriteBufferSize(size_t size)
{
    return std::min(size, kMaxCasWriteBufferBytes);
}
}

void fanOutBlobUploads(
    PartWriteTxn & build,
    std::span<const BlobUploadRequest> requests,
    ThreadPool & pool,
    const BlobUploadFanoutHooksForTest * hooks)
{
    /// Group by unique ref. Staged-hardlink copies push a DUPLICATE pending-blob record for one BlobRef,
    /// and the fan-out must launch exactly ONE task per unique ref (spec §1 "One task per unique ref").
    /// An ordered map gives a DETERMINISTIC dispatch order (ascending `BlobRef`), which fixes the "first
    /// error" of the merge-nothing contract to a stable task so a failure is reproducible.
    std::map<BlobRef, BlobUploadRequest> grouped;
    for (const auto & req : requests)
    {
        /// Fail-close: the fan-out groups and conflict-checks on `declared_size`, while `source.size` is
        /// the per-attempt streaming byte authority. A wiring bug that let them diverge would group on
        /// one value while streaming another — reject it rather than upload a wrong-length body.
        if (req.declared_size != req.source.size)
            throw Exception(ErrorCodes::LOGICAL_ERROR,
                "fanOutBlobUploads: request for {} declares size {} but its source is sized {} -- the "
                "grouping key and the streaming byte authority must agree",
                blobIdOf(req.ref), req.declared_size, req.source.size);
        const auto [it, inserted] = grouped.try_emplace(req.ref, req);
        if (!inserted && it->second.declared_size != req.declared_size)
            throw Exception(ErrorCodes::LOGICAL_ERROR,
                "fanOutBlobUploads: conflicting declared sizes for {} ({} vs {}) -- staged-hardlink "
                "copies of one ref must agree on size (one task, one dep per unique ref)",
                blobIdOf(req.ref), it->second.declared_size, req.declared_size);
    }

    if (grouped.empty())
        return;

    ProfileEvents::increment(ProfileEvents::CASBlobUploadFanoutBatches);

    /// One result slot per unique ref, pre-sized so element addresses are STABLE: each task writes ONLY
    /// its own slot (no data race on the vector) and the vector never reallocates. Declared BEFORE the
    /// runner and the drain guard so it OUTLIVES them — the drain guard joins every scheduled task before
    /// `result_slots` is destroyed on EVERY path, including a throw raised during the dispatch loop below (the
    /// B90 lesson, `threadPoolCallbackRunner.h:68`). Tasks capture only owning/value state: a stable slot
    /// pointer, the request by value (its source is captured by value too), and the txn pointer whose
    /// pointee outlives the runner.
    std::vector<std::optional<BlobUploadResult>> result_slots(grouped.size());

    {
        /// `pool` is disjoint from the S3 writer pool an upload may itself use, and the calling thread
        /// only submits and joins — it never occupies a pool slot — so a size-1 pool degenerates to a
        /// correct serial run and can never deadlock. `ThreadName::UNKNOWN`: stage-1 must not add a
        /// CAS-specific `ThreadName` to the shared enum (`setThreadName.h` is outside the allowed file
        /// set), and UNKNOWN is the no-op name; it also stays clear of the pool-thread self-join
        /// assertions in `CasPool`. The query `ThreadGroup` is still propagated per task by the runner.
        using RunnerTask = ThreadPoolCallbackRunnerLocal<void>::Task;
        ThreadPoolCallbackRunnerLocal<void> runner(pool, ThreadName::UNKNOWN);
        const PartWriteTxn * txn = &build;   /// `uploadBlobDetached` is const + build-neutral: safe off-thread
        /// We track scheduled tasks in OUR OWN vector (via `enqueueAndGiveOwnership`) rather than the
        /// runner's `enqueueAndKeepTrack`: that helper schedules a task and only THEN appends its handle
        /// to an UNRESERVED tracking vector, so a `bad_alloc` at the append would leave a
        /// scheduled-but-untracked task the runner's destructor cannot join — it would run later against
        /// the already-destroyed `result_slots`/txn (a use-after-free; codex stage-1 review, Critical).
        /// PRE-RESERVING `handles` to the exact task count makes the append after each schedule a
        /// no-throw operation, so a task is NEVER scheduled without being tracked in the SAME expression.
        std::vector<std::shared_ptr<RunnerTask>> handles;
        handles.reserve(grouped.size());
        /// Drain on EVERY path: the runner's destructor only joins tasks IT owns (we use
        /// `enqueueAndGiveOwnership`, so its own set stays empty), so WE must join every scheduled task
        /// before `results` and the upload sources are destroyed — including when the dispatch loop
        /// throws (an `on_dispatch`/`after_enqueue` seam, or a scheduling failure mid-loop). Declared
        /// AFTER `handles`/`runner` so it runs FIRST on scope exit, joining while both are still alive;
        /// `waitForAllToFinish` only waits (never throws), so it is safe on the unwinding path (the B90
        /// lesson, `threadPoolCallbackRunner.h:68`).
        SCOPE_EXIT_SAFE({ ThreadPoolCallbackRunnerLocal<void>::waitForAllToFinish(handles); });
        /// Read on the publishing thread, so every worker is stopped, or not, as its publisher would be.
        const std::function<void()> upload_stop = UploadStopScope::current();
        size_t idx = 0;
        for (const auto & [ref, req] : grouped)
        {
            /// The drain guard still joins the tasks already dispatched.
            throwIfBackgroundStopped();
            std::optional<BlobUploadResult> * slot = &result_slots[idx++];
            BlobUploadRequest task_req = req;
            const BlobUploadFanoutHooksForTest * task_hooks = hooks;
            if (hooks && hooks->on_dispatch)
                hooks->on_dispatch(ref);   /// may throw ⇒ the drain guard joins already-scheduled tasks
            /// Schedule and track in ONE no-throw step: `enqueueAndGiveOwnership` returns the handle (the
            /// task is now runnable) and the pre-reserved `emplace_back` records it without allocating, so
            /// there is no window in which a scheduled task is untracked.
            handles.emplace_back(runner.enqueueAndGiveOwnership([slot, txn, req_by_value = std::move(task_req), task_hooks,
                                                                 group = CurrentThread::getGroup(), upload_stop]
            {
                UploadStopScope adopted_stop(upload_stop);
                throwUnlessInThreadGroup(group, "CAS blob upload worker");
                if (task_hooks && task_hooks->in_task)
                    task_hooks->in_task(req_by_value.ref);
                *slot = txn->uploadBlobDetached(req_by_value);
            }));
            if (task_hooks && task_hooks->after_enqueue)
                task_hooks->after_enqueue(ref);   /// task already tracked ⇒ the drain guard joins it too
            ProfileEvents::increment(ProfileEvents::CASBlobUploadFanoutTasks);
        }
        /// Drain ALL tasks, then rethrow the FIRST (ascending-ref dispatch order) that failed. A rethrow
        /// bypasses the merge below, so NOTHING is merged: `build` stays at its pre-fan-out pending-dep
        /// state (merge-nothing). On success this clears `handles`, so the drain guard above then waits an
        /// empty set; on any throw it leaves them and the guard joins the survivors (already all done).
        ThreadPoolCallbackRunnerLocal<void>::waitForAllToFinishAndRethrowFirstError(handles);
    }

    /// Every task succeeded (else we rethrew above). Materialize the joined slots only now, on the
    /// owning writer thread. A missing slot is an internal fan-out error and fails closed before any
    /// dependency reaches the build.
    std::vector<BlobUploadResult> results;
    results.reserve(result_slots.size());
    for (auto & slot : result_slots)
    {
        if (!slot)
            throw Exception(ErrorCodes::LOGICAL_ERROR,
                "fanOutBlobUploads: a successful join left an empty result slot");
        results.emplace_back(std::move(*slot));
    }

    /// Fold all successful results into `build` all-or-nothing (`mergeBlobUploadResults` prevalidates,
    /// then build-and-swaps).
    build.mergeBlobUploadResults(results);
}


CaContentWriteBuffer::CaContentWriteBuffer(
    std::string temp_dir,
    Cas::BlobHashAlgo hash_algo,
    size_t buf_size,
    bool use_adaptive_buffer_size_,
    size_t adaptive_buffer_initial_size,
    OnFinalized on_finalized_)
    : WriteBufferFromFileBase(clampCasWriteBufferSize(use_adaptive_buffer_size_ ? adaptive_buffer_initial_size : buf_size), nullptr, 0)
    , on_finalized(std::move(on_finalized_))
{
    fs::create_directories(temp_dir);
    temp_path = temp_dir + "/" + getRandomASCIIString(32) + ".tmp";

    /// The spill buffer is a SECOND per-stream buffer; thread the adaptive flag into it too so a
    /// wide part keeps its footprint small. Its IO is a local temp file, not the remote stream.
    sink = std::make_unique<WriteBufferFromFile>(
        temp_path,
        clampCasWriteBufferSize(buf_size),
        /*flags=*/-1,
        /*throttler=*/nullptr,
        /*mode=*/0666,
        /*existing_memory=*/nullptr,
        /*alignment=*/0,
        use_adaptive_buffer_size_,
        clampCasWriteBufferSize(adaptive_buffer_initial_size));
    hashing = Cas::makeBlobHashingWriteBuffer(hash_algo, *sink);
}

CaContentWriteBuffer::CaContentWriteBuffer(
    std::unique_ptr<WriteBufferFromFileBase> object_store_sink,
    std::string object_key,
    std::string envelope_header,
    Cas::BlobHashAlgo hash_algo,
    size_t buf_size,
    bool use_adaptive_buffer_size_,
    size_t adaptive_buffer_initial_size,
    OnFinalized on_finalized_,
    std::function<void()> check_fence_before_finalize_)
    : WriteBufferFromFileBase(clampCasWriteBufferSize(use_adaptive_buffer_size_ ?adaptive_buffer_initial_size : buf_size), nullptr, 0)
    , on_finalized(std::move(on_finalized_))
    , temp_path(std::move(object_key))
    , is_s3_staging(true)
    , sink(std::move(object_store_sink))
    , check_fence_before_finalize(std::move(check_fence_before_finalize_))
{
    /// The sink is ALREADY opened against the staging object by the caller (writeFile) — this
    /// constructor wraps it in the hashing chain, exactly like the local-temp-file mode.
    ///
    /// Write the CABL envelope header to the sink first, directly —
    /// bypassing `hashing` (so it is excluded from the content hash) and this outer buffer's `count()`
    /// (so the reported size is the payload only). The staging object therefore holds `[header][payload]`
    /// and the promote stays a verbatim server-side copy. Only the payload the caller subsequently writes
    /// through THIS buffer flows through `hashing`. The header write precedes any payload write, so the
    /// on-object byte order is header-then-payload.
    if (!envelope_header.empty())
        sink->write(envelope_header.data(), envelope_header.size());

    /// The adaptive-sizing params only affect THIS outer buffer (mirroring the Local ctor above); the
    /// sink's own buffering was decided by the caller when it opened the object-store write.
    hashing = Cas::makeBlobHashingWriteBuffer(hash_algo, *sink);
}

CaContentWriteBuffer::~CaContentWriteBuffer()
{
    /// Best-effort cleanup if finalize was never reached (exception unwind / cancel).
    cancel();
    /// If on_finalized ran successfully the transaction (Local mode) or a later promote
    /// path (S3 mode) owns the staged bytes and cleans them up. Do not remove them here. S3-mode
    /// staging objects are never removed by this class at all (see cancelImpl / removeTempFile).
    if (!temp_ownership_transferred && !is_s3_staging)
        removeTempFile();
}

void CaContentWriteBuffer::nextImpl()
{
    if (!offset())
        return;
    hashing->write(working_buffer.begin(), offset());
}

void CaContentWriteBuffer::finalizeImpl()
{
    next();
    const size_t size = count();

    /// getHashHex flushes the chain and returns the streaming digest (the pool's selected algo) of
    /// everything written, as 32 lowercase hex chars.
    const std::string hash_hex = hashing->getHashHex();

    hashing->finalize();

    /// rev.7 [C2]: re-check the fence-generation admission IMMEDIATELY before the durable backend call
    /// (S3 mode's `sink->finalize()` completes the staging object -- Local mode never sets this
    /// callback). A fence trip or re-arm since construction aborts here with the typed transient error,
    /// before the upload becomes durable.
    if (check_fence_before_finalize)
        check_fence_before_finalize();

    sink->finalize();

    /// On successful finalize, ownership of temp_path (Local: the local temp path; S3: the
    /// staging object key) transfers to the caller (the transaction uploads/promotes it and cleans
    /// up). cancel() still removes/cancels it.
    if (on_finalized)
    {
        on_finalized(hash_hex, size, temp_path);
        temp_ownership_transferred = true;
    }
}

void CaContentWriteBuffer::cancelImpl() noexcept
{
    if (hashing)
        hashing->cancel();
    if (sink)
        sink->cancel();
    /// S3 mode: `temp_path` is a remote object key, not a path on this filesystem — do NOT attempt
    /// to delete the (possibly partially-written) staging object here. Cancelling `sink` above is
    /// enough to make sure no partial finalize happens; reclaiming an orphaned staging object is the
    /// mount-lease sweeper's job.
    if (!is_s3_staging)
        removeTempFile();
}

void CaContentWriteBuffer::removeTempFile() noexcept
{
    std::error_code ec;
    fs::remove(temp_path, ec);
}

void CaContentWriteBuffer::sync()
{
    next();
    hashing->next();
    sink->sync();
}

std::string CaContentWriteBuffer::getFileName() const
{
    return temp_path;
}

CaInlineWriteBuffer::CaInlineWriteBuffer(OnInlined on_inlined_)
    : WriteBufferFromFileBase(DBMS_DEFAULT_BUFFER_SIZE, nullptr, 0)
    , on_inlined(std::move(on_inlined_))
{
}

CaInlineWriteBuffer::~CaInlineWriteBuffer()
{
    cancel();
}

void CaInlineWriteBuffer::nextImpl()
{
    if (!offset())
        return;
    accumulated.append(working_buffer.begin(), offset());
}

void CaInlineWriteBuffer::finalizeImpl()
{
    next();
    if (on_inlined)
        on_inlined(std::move(accumulated));
}

void CaInlineWriteBuffer::sync()
{
    next();
}

std::string CaInlineWriteBuffer::getFileName() const
{
    return "ca_inline";
}

}
