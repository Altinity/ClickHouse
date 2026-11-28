#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/IMetadataStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Parts/PartFolderAccess.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasMountRuntime.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasBlobHashingWriteBuffer.h>
#include <Disks/WriteMode.h>
#include <Common/ThreadPool_fwd.h>
#include <atomic>
#include <span>
#include <Core/Defines.h>
#include <IO/WriteBufferFromFile.h>
#include <IO/WriteBufferFromFileBase.h>
#include <IO/WriteSettings.h>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace DB
{

/// Owns the metadata-side overlay for one object-storage transaction. Part files are accumulated by
/// routed namespace/ref, then published as manifest trees and refs by `commit`; verbatim namespace
/// and mountpoint files are written immediately when their buffers finalize. A part uses one
/// `Cas::PartWriteTxn`, created lazily before the first staged dependency, so the durable manifest
/// edge is established before the pool observes or uploads a new blob.
///
/// Content blobs are first represented by local or S3 staging objects and are uploaded only during
/// publication. Inline entries remain in the manifest tree when they fit `INLINE_CAP`. The
/// destructor removes the transaction's local and S3 staging and abandons any open part builds;
/// it never publishes an uncommitted ref.
class ContentAddressedTransaction : public IMetadataTransaction
{
public:
    /// Borrows the metadata storage for the transaction lifetime; staged builds and resources are
    /// owned by this transaction and finalized or abandoned by `commit`/destruction.
    explicit ContentAddressedTransaction(ContentAddressedMetadataStorage & metadata_storage_);

    bool supportsChmod() const override { return false; }

    /// Publishes every staged part. Publication is ordered so each new blob is named by a durable
    /// precommit edge first; if a later part fails, only refs created by this call are compensated.
    void commit(const TransactionCommitOptionsVariant & options) override;

    /// Accepts only `NoCommitOptions`, delegates to `commit`, and returns its successful outcome.
    TransactionCommitOutcomeVariant tryCommit(const TransactionCommitOptionsVariant & options) override;

    /// Unsupported because content-addressed keys are generated from payload hashes, not paths.
    ObjectStorageKey generateObjectKeyForPath(const std::string & path) override;
    /// Returns no removal list: shared CAS objects are reclaimed only by garbage collection.
    StoredObjects getSubmittedForRemovalBlobs() override;

    /// Resolves a staged entry to its committed-style storage description. Pending blobs return no
    /// object because their bytes still reside in staging and must be read through the overlay path.
    std::optional<StoredObjects> tryGetInFlightStorageObjects(const std::string & path) const override;
    /// Opens an inline entry, pending local/S3 staging object, or already uploaded blob for a
    /// read-your-writes operation; returns null when the path is outside this transaction's overlay.
    std::unique_ptr<ReadBufferFromFileBase> tryReadFileInFlight(
        const std::string & path, const ReadSettings & settings, std::optional<size_t> read_hint) const override;
    /// Returns the logical size of a staged entry, including inline bytes and pending blob payloads.
    std::optional<uint64_t> tryGetInFlightFileSize(const std::string & path) const override;
    /// Reports only inner staged directories. The bare part directory intentionally remains absent
    /// so cleanup of a temporary, dedup-rejected part does not treat it as a real directory.
    bool hasInFlightDirectory(const std::string & path) const override;
    /// Lists immediate child names visible in the staged directory overlay.
    std::vector<std::string> listInFlightDirectory(const std::string & path) const override;

    /// This legacy object-list operation has no content-addressed equivalent and throws.
    void createMetadataFile(const std::string & path, const StoredObjects & objects) override;

    /// Creates the buffer used by the disk transaction for this path. The returned wrapper keeps
    /// `owner` alive until deferred finalization, because its callback captures this transaction;
    /// it also applies the content-addressed append and autocommit rules before selecting a blob,
    /// inline, or verbatim-file buffer. Part blobs cannot be published independently of their
    /// manifest, while an inline-eligible standalone part file may commit through the repoint path.
    std::unique_ptr<WriteBufferFromFileBase> tryCreateWriteBuffer(
        const std::shared_ptr<IDiskTransaction> & owner,
        const std::string & path, size_t buf_size, WriteMode mode,
        const WriteSettings & settings, bool autocommit) override;

    /// Creates the inner buffer for a content-addressed path. Part blobs are hashed while being
    /// staged, small metadata files are accumulated in memory and classified at finalize, and
    /// verbatim namespace or mountpoint files are read-modify-written when append is requested.
    std::unique_ptr<WriteBufferFromFileBase> writeFile(
        const std::string & path,
        size_t buf_size,
        WriteMode mode,
        const WriteSettings & settings);

    /// Directory creation is a metadata no-op because object storage has no directory objects.
    void createDirectory(const std::string & path) override;
    /// Recursive directory creation is likewise a no-op; entries create their own prefixes.
    void createDirectoryRecursive(const std::string & path) override;
    /// Drops a part ref, or does nothing for a non-part directory. A whole-part drop supersedes any
    /// per-file removal marks staged earlier in this transaction.
    void removeDirectory(const std::string & path) override;
    /// Removes refs, namespace files, and shadow objects while leaving shared CAS objects to GC.
    void removeRecursive(const std::string & path, const ShouldRemoveObjectsPredicate & should_remove_objects) override;
    /// Copies an entry between parts, preserving pending staging ownership and trusted-manifest evidence.
    void createHardLink(const std::string & path_from, const std::string & path_to) override;
    /// These filesystem metadata operations are unsupported because CAS metadata is immutable and
    /// object storage exposes neither POSIX timestamps nor mode bits.
    void setLastModified(const std::string & path, const Poco::Timestamp & timestamp) override;
    void chmod(const String & path, mode_t mode) override;
    void setReadOnly(const std::string & path) override;
    /// Re-keys or merges staged part entries without publishing early; non-part paths use the
    /// corresponding object-storage copy/remove semantics.
    void moveDirectory(const std::string & path_from, const std::string & path_to) override;
    /// Moves a staged entry and its pending ownership, or copies/removes a verbatim object as needed.
    void moveFile(const std::string & path_from, const std::string & path_to) override;
    /// Replaces the destination while preserving the source's content-addressed ownership rules.
    void replaceFile(const std::string & path_from, const std::string & path_to) override;
    /// Unlinks a staged entry or records a removal mark for an already committed manifest; shared
    /// blobs are never deleted directly.
    void unlinkFile(const std::string & path, bool if_exists, bool should_remove_objects) override;
    /// Truncation is not representable without rewriting the content and is unsupported.
    void truncateFile(const std::string & path, size_t size) override;

    /// Test-only: stages the part file `path` as a blob entry naming `ref` with no pending upload and no copy
    /// source, a shape no operation produces.
    void stageUnprovenBlobEntryForTest(const std::string & path, const Cas::BlobRef & ref, uint64_t size);
    /// Test-only: the copy source shared by this transaction's borrows from the committed part `part_path`, or null.
    std::shared_ptr<const Cas::CopySource> borrowedSourceForTest(const std::string & part_path) const;

    /// Abandons open builds and cleans owned staging without publishing an uncommitted ref.
    ~ContentAddressedTransaction() override;

protected:
    ContentAddressedMetadataStorage & metadata_storage;

private:
    /// State for one routed part. The build is opened lazily at the first staged write so every
    /// manifest dependency is recorded by the same `Cas::PartWriteTxn`; pending blobs remain in
    /// staging until publication.
    struct PartStaging
    {
        /// Created lazily when a staged blob, inline entry, or adopted entry first needs publication.
        Cas::PartWriteTxnPtr build;
        std::vector<Cas::ManifestEntry> entries;   /// staged manifest entries (uploads + adoptions)
        /// The committed source of each entry in `entries` adopted without reading its body, keyed by entry path.
        /// It follows the entry through staged copies and renames; `confirmCopySources` checks it before promote.
        /// Written only by `putEntry`, `eraseEntry`, `rekeyEntry` and `clearEntries`, which keep it in step with `entries`,
        /// until a successful `commit` clears it.
        /// Entries borrowed from one source share one handle (`copy_sources_by_part`).
        std::map<std::string, std::shared_ptr<Cas::CopySource>> copy_sources;
        /// The committed manifest this transaction found under the part's name when it first staged a
        /// write to it; a later commit requires exactly that binding. Empty for a part the transaction
        /// creates (`tmp_*`), where a committed row at commit time is somebody else's part, not ours,
        /// and for a staged re-key destination, which has no base by design.
        std::optional<Cas::ManifestRef> base_manifest_ref;
        /// Paths removed from a committed part's manifest by this transaction. Publication carries
        /// forward all other committed entries. If `removeDirectory` drops the whole ref in the same
        /// transaction, that ref-drop supersedes these marks and clears them.
        std::set<std::string> content_removed;
        bool published = false;                    /// set by publishStaging during commit(); the commit
                                                   /// loop is idempotent (never re-publishes a staging).

        /// `staging_key` is either a private local temp path or an S3 staging object key returned by
        /// `CaContentWriteBuffer` at finalize. The backend selects the read-your-writes source; both
        /// kinds are removed by this transaction on commit and on abort.
        struct PendingBlob
        {
            Cas::BlobRef ref;
            std::string staging_key;
            uint64_t size = 0;
            Cas::StagingBackend backend = Cas::StagingBackend::Local;
            /// The once-only verbatim-copy privilege of the staging object. A hardlink copies this
            /// record into another part, and the copy shares the flag, so the parts together copy
            /// the staged envelope at most once.
            std::shared_ptr<std::atomic<bool>> publication_attempted = std::make_shared<std::atomic<bool>>(false);
            /// The `remote_throttler` of the settings the file was written with; a hardlink or a move keeps it.
            ThrottlerPtr remote_throttler;
        };
        std::vector<PendingBlob> pending_blobs;    /// Staged blobs uploaded after the manifest edge is precommitted.
    };

    /// Keyed by (namespace string, ref name) — the routed identity, so live/detached/shadow
    /// stagings never collide.
    std::map<std::pair<std::string, std::string>, PartStaging> parts;
    /// The handle of each committed part this transaction borrowed entries from, keyed by `PartRefKey::cacheKey`.
    /// A later borrow of the same manifest shares it, so one confirmation covers every borrower.
    std::unordered_map<String, std::shared_ptr<Cas::CopySource>> copy_sources_by_part;
    bool committed = false;
    bool failed = false;

    /// Memoizes, per (this transaction, ref), whether `unlinkFile` has already resolved a committed
    /// ref `ForceFresh`. The MergeTree fast-removal path unlinks every file of a part through ONE
    /// transaction right before `removeDirectory`: the first unlink resolves fresh and bypasses the
    /// retained view; the rest of the burst reads the retained view (`Cas::Freshness::CachedForLoad`).
    /// Cleared in `commit()`'s epilogue.
    std::unordered_set<String> force_fresh_validated_refs;

    /// Stage a content part file as a blob without recording a dependency proof, and add/replace its
    /// manifest entry. Successful post-precommit publication later records `Materialized`. Shared by
    /// the streaming-blob path
    /// (Local or S3-staging, `backend` says which) and the always-Local inline-cap fallback.
    void stageBlobPartFile(const ContentAddressedMetadataStorage::Route & route,
                           const Cas::BlobRef & ref, size_t size, const std::string & staging_key,
                           Cas::StagingBackend backend, ThrottlerPtr remote_throttler);

    /// Builds the fixed-length CABL envelope header for a staging blob, with a fresh `incarnation_tag`,
    /// so the S3 staging object holds `[header][payload]` and the promote
    /// stays a verbatim server-side copy. `build_id` is left 0 (not known at stream time; diagnostic-only).
    std::string buildS3StagingBlobHeader(const ContentAddressedMetadataStorage::Route & route) const;

    /// Replaces the staged entry at `entry.path`; `source` is its committed source when it was adopted from
    /// another part without its bytes, and nullopt when this transaction uploads or inlines the bytes.
    static void putEntry(PartStaging & st, Cas::ManifestEntry entry, std::shared_ptr<Cas::CopySource> source);
    static void eraseEntry(PartStaging & st, const std::string & path);
    /// Renames `entry`, an element of `st.entries`, in place; `new_path` must not be staged.
    static void rekeyEntry(PartStaging & st, Cas::ManifestEntry & entry, std::string new_path);
    static void clearEntries(PartStaging & st);
    /// Records each of `files` removed when the part's committed base may hold it, after a staged entry left that path.
    /// Reads the base manifest once.
    void markVacatedInBase(const ContentAddressedMetadataStorage::Route & r, PartStaging & st, const std::vector<std::string> & files);
    static std::shared_ptr<Cas::CopySource> copySourceOf(const PartStaging & st, const std::string & path);
    /// The refs of `st`'s pending uploads, collected once per publication.
    using PendingRefs = std::unordered_set<Cas::BlobRef, Cas::BlobRefHash>;
    /// Confirms each distinct committed source of `st`'s adopted entries, skipping entries whose ref is in
    /// `pending_refs`. Runs after the precommit of `st.build` is durable and before its promote; on a refusal it
    /// abandons the build and throws `NO_REPLICA_HAS_PART`, and on a failed read it abandons the build and rethrows.
    void confirmCopySources(const Cas::RootNamespace & ns, const std::string & ref, PartStaging & st, const PendingRefs & pending_refs);
    /// After this transaction renamed `from` to `to`, points the borrow of `from` at `to`, when the rename moved the
    /// manifest the borrow read and `to` still commits the manifest the rename produced. Any other borrow keeps its
    /// source, and its confirmation refuses it.
    void retargetCopySource(const Cas::PartRefKey & from, const Cas::PartRefKey & to, const Cas::RefRename & renamed);

    /// Returns (and, when necessary, creates) the staging state for a routed namespace/ref.
    PartStaging & stagingFor(const ContentAddressedMetadataStorage::Route & r);
    /// Finds existing staging state without creating an entry; returns nullptr when untouched.
    PartStaging * findStaging(const ContentAddressedMetadataStorage::Route & r);
    /// A whole-part removal supersedes what this transaction staged for the same ref: files written,
    /// per-file removal marks and an open build. Without the discard the commit would publish a part the
    /// caller just removed, or chase a ref that is already dropped.
    void discardStagingOf(const ContentAddressedMetadataStorage::Route & r);
    /// Finds the staged manifest entry for a routed file without consulting committed storage.
    const Cas::ManifestEntry * findStagedEntry(const ContentAddressedMetadataStorage::Route & r) const;
    /// Returns the pending (staged but not yet uploaded) blob for `ref`, or nullptr when it has
    /// already been uploaded or was never staged.
    const PartStaging::PendingBlob * findPendingBlob(const PartStaging & st, const Cas::BlobRef & ref) const;
    /// Returns the part build, creating it lazily with the routed ref as its intended destination.
    Cas::PartWriteTxn & buildFor(const ContentAddressedMetadataStorage::Route & r, PartStaging & st);
    /// Parses a disk path and maps a part-file path to its namespace/ref/file route.
    std::optional<ContentAddressedMetadataStorage::Route> routeOf(const std::string & path) const;

    /// Removes the transaction's staging after commit or abort: local files and S3 staging objects
    /// alike. S3 deletes are best-effort; a lost delete leaves debris for the mount-start sweep.
    void cleanupPendingTempFiles() noexcept;

    /// Uploads through `st.build` only the pending blobs still referenced by `st.entries`. An entry
    /// removed by `unlinkFile` or `replaceFile` is skipped, but its staging resource is still cleaned
    /// by `cleanupPendingTempFiles`. Used for both new refs and committed-ref repoints.
    void uploadPendingBlobs(PartStaging & st);

    /// Stages `st.entries` as a manifest of `st.build`, precommits it at `ref`, confirms the copy sources and uploads
    /// the pending blobs, in that order. Returns the staged manifest's id.
    Cas::ManifestId precommitAndUpload(const Cas::RootNamespace & ns, const std::string & ref, PartStaging & st,
                                       const PendingRefs & pending_refs);

    /// Adopts a manifest entry into another part while preserving its storage state. For a pending
    /// blob, `copy_pending` controls whether the staging record is copied (hardlink semantics) or
    /// has already been moved by the caller; no dependency exists until its upload succeeds. For
    /// an uploaded or committed blob, the destination records trusted-manifest evidence and does not
    /// perform a pool read before precommit.
    ///
    /// `pb != nullptr` (pending, not yet uploaded):
    ///   - `copy_pending=true`  → push a copy of *pb into dst_st.pending_blobs (hardlink semantics:
    ///     both src and dst upload independently; src's copy is left in place by the caller).
    ///   - `copy_pending=false` → the pb record is already in dst_st (moved or already there).
    ///   In both cases the later successful upload records `Materialized` in the destination build.
    ///
    void adoptStagedBlob(const PartStaging::PendingBlob * pb, const Cas::ManifestEntry & entry,
                         PartStaging & dst_st, Cas::PartWriteTxn & dst_build, bool copy_pending);

    /// Publishes one staged part, either by promoting a newly staged manifest or by repointing an
    /// existing ref after carrying its unchanged entries forward. It is idempotent within the commit
    /// loop and marks the staging as published. Writes the exact `Cas::CommitOutcome` into `out_slot`
    /// the INSTANT `promoteBuild`/`repointRef` confirms -- before any further throwable work (the
    /// scratch-build abandon, or a test hook) -- so `commit` can roll back precisely with
    /// `dropRefIfMatches` even when this call later throws. `out_slot` is left `std::nullopt` when this
    /// staging had nothing to publish or was already published earlier in this commit loop; `commit`
    /// preallocates one slot per part so this write is a no-throw, index-addressed slot write that never
    /// grows a container -- it exists for the serial publish loop's rollback bookkeeping. Parts are
    /// published serially (`commit`'s loop); only the blob uploads WITHIN a part fan out. Concurrent
    /// cross-part publication is future scope and is NOT done here.
    void publishStaging(const Cas::RootNamespace & ns, const std::string & ref, PartStaging & st,
                        std::optional<Cas::CommitOutcome> & out_slot);
};

}

namespace DB::Cas
{

/// Part files that must NOT be inlined into the tree: per-column data (`.bin`) and marks (`.mrk*`/
/// `.cmrk*`) — inlining them would force a full-part fetch and destroy column-read selectivity — plus
/// `primary.idx`, which can be large (a size-threshold inlining of small primary.idx is a follow-up).
/// Everything else (the small eager metadata files) is an inline candidate, subject to INLINE_CAP.
bool partFileMustStayBlob(std::string_view file_name);

/// Opens a locally staged blob payload of `payload_size` bytes for upload, with a read buffer no larger
/// than the payload.
std::unique_ptr<ReadBuffer> openLocalStagedBlobPayload(const std::string & path, uint64_t payload_size);

/// Test-only fault-injection seams for the intra-part blob-upload fan-out. Inert in production
/// (`ContentAddressedTransaction::uploadPendingBlobs` passes `nullptr`).
struct BlobUploadFanoutHooksForTest
{
    /// Invoked ONCE per DISPATCHED task, on the calling (dispatch) thread, immediately before the task
    /// is enqueued, with the unique `BlobRef` the task will upload. Lets a test count tasks (proving the
    /// one-task-per-unique-ref grouping) and inject a throw mid-dispatch (to prove the runner's scope
    /// destructor drains every already-scheduled task before the stack unwinds).
    std::function<void(const BlobRef &)> on_dispatch;
    /// Invoked at the TOP of each pool task (on the pool thread) BEFORE `uploadBlobDetached`, with the
    /// task's `BlobRef`. Lets a test rendezvous publication tasks on a latch (shared-source state, pool
    /// saturation) or fail a specific task deterministically, all without a sleep.
    std::function<void(const BlobRef &)> in_task;
    /// Invoked on the DISPATCH thread immediately AFTER a task has been scheduled AND recorded in the
    /// fan-out's own tracking vector, with that task's `BlobRef`. A throw here exercises the invariant
    /// that no scheduled task is ever left untracked: because tracking publication is a no-throw append
    /// into a pre-reserved vector, the task is already tracked when this fires, so the drain-on-every-path
    /// guard joins it before the captured `results` storage is destroyed.
    std::function<void(const BlobRef &)> after_enqueue;
};

/// Fan out a part's pending blob uploads across `pool` and merge the results into `build`
/// all-or-nothing (spec §1 "Parallel blob upload within a part"). It:
///   - groups `requests` by `BlobRef` (staged-hardlink copies push duplicate records for one ref), so
///     it launches EXACTLY ONE `uploadBlobDetached` task per unique ref and merges exactly one dep;
///   - rejects, before any task runs, a request whose `declared_size` disagrees with its `source.size`
///     (a wiring bug) and duplicate records for one ref that declare conflicting sizes (a staging bug),
///     both as `LOGICAL_ERROR`;
///   - runs each task's `uploadBlobDetached` (a `const`, build-neutral primitive) on `pool` while the
///     calling thread only submits and joins -- never occupying a pool slot -- so a size-1 pool
///     degenerates to a correct serial run and can never deadlock;
///   - honours the MERGE-NOTHING failure contract: the join always drains every task (including on a
///     throw raised during the dispatch loop, because a scope-exit drain guard joins every
///     already-scheduled task on the unwinding path); if ANY task threw, NOTHING is merged (`build`
///     stays byte-for-byte at its pre-fan-out state) and the FIRST task error in ascending-`BlobRef`
///     dispatch order is rethrown.
/// The query `ThreadGroup` is propagated to each task the `ThreadPoolCallbackRunnerLocal` way.
void fanOutBlobUploads(
    PartWriteTxn & build,
    std::span<const BlobUploadRequest> requests,
    ThreadPool & pool,
    const BlobUploadFanoutHooksForTest * hooks = nullptr);

/// Writes a CONTENT part file while computing its content hash. The blob key is only known
/// once all bytes are written, so the buffer spills to a unique local temp file while hashing with
/// `hash_algo` (`Cas::makeBlobHashingWriteBuffer` — the pool's selectable blob-hash
/// function the wiring defines; the core never re-hashes payloads). `CityHash128` stays the thin
/// `HashingWriteBuffer` adapter (byte-for-byte unchanged); `XXH3_128` hashes with xxh3 instead. On
/// finalize it hands (hash_hex, size, temp_path)
/// to the owning transaction; the transaction owns the staging resource after finalize and uploads it
/// post-precommit, so finalizeImpl no longer removes it. cancelImpl and the destructor (on error
/// paths) still remove it.
///
/// In S3 staging mode:
/// a SECOND constructor streams directly to an already-opened object-store sink (an S3 staging
/// object) while hashing, instead of spilling to a local temp file — see its own doc comment below.
/// The local-temp-file constructor above is UNCHANGED byte-for-byte; this is an independent mode
/// selected only by which constructor the caller uses.
class CaContentWriteBuffer : public WriteBufferFromFileBase
{
public:
    using OnFinalized = std::function<void(const std::string & hash_hex, size_t size, const std::string & temp_path)>;

    /// Local-staging mode (today's default; BYTE-FOR-BYTE unchanged behavior). Buffer sizing mirrors
    /// the plain object-storage backends: with adaptive sizing on, the working buffer STARTS small
    /// and grows (what min_columns_to_activate_adaptive_write_buffer toggles — a wide part keeps its
    /// per-INSERT footprint small).
    CaContentWriteBuffer(
        std::string temp_dir,
        Cas::BlobHashAlgo hash_algo,
        size_t buf_size,
        bool use_adaptive_buffer_size,
        size_t adaptive_buffer_initial_size,
        OnFinalized on_finalized_);

    /// S3-native staging mode: `object_store_sink` is an ALREADY-OPENED write buffer over the staging
    /// object at `object_key` (e.g. `object_storage->writeObject(StoredObject(object_key), ...)`).
    ///
    /// `envelope_header` is the fixed-length (`blob_header_len`) CABL envelope header the transaction
    /// built for this staging blob. It is written to the sink FIRST —
    /// UNHASHED and NOT counted in the reported size — so the staging object holds `[header][payload]`
    /// and the promote can stay a verbatim server-side copy. Excluding the header from the hash is
    /// CRITICAL: the content key must be the pool's selected hash of `payload` alone (else the random
    /// `incarnation_tag` in the header would make every blob's key unique ⇒ zero dedup), and the reported
    /// blob size must be the
    /// PAYLOAD size (else the manifest `blob_size` would be payload+`blob_header_len`). Only the PAYLOAD
    /// bytes written through THIS buffer flow through `hashing` and `count()`.
    ///
    /// Bytes are hashed while streaming into `object_store_sink`; on finalize `on_finalized` receives
    /// `object_key` as its third argument (in place of a local temp path) and `getFileName()` returns
    /// it too. `cancelImpl` only cancels `object_store_sink` — it never attempts to delete the
    /// (possibly partially-written) staging object; reclaiming an orphaned staging object after a
    /// cancelled write belongs to the mount-lease sweeper, not this buffer.
    ///
    /// `check_fence_before_finalize_` is the rev.7 [C2] fence-generation admission for this durable write
    /// (the ONLY durable backend effect of the Local-mode constructor above is a private scratch file, so
    /// it takes none): it is invoked immediately before the durable `sink->finalize()` call in
    /// `finalizeImpl`, aborting with the typed transient error on a fence trip or re-arm since admission. It
    /// defaults empty so the existing direct-construction unit tests (`gtest_cas_s3_staging.cpp`), which
    /// exercise the buffer mechanics without a real `CasMountRuntime`, are unaffected.
    CaContentWriteBuffer(
        std::unique_ptr<WriteBufferFromFileBase> object_store_sink,
        std::string object_key,
        std::string envelope_header,
        Cas::BlobHashAlgo hash_algo,
        size_t buf_size,
        bool use_adaptive_buffer_size,
        size_t adaptive_buffer_initial_size,
        OnFinalized on_finalized_,
        std::function<void()> check_fence_before_finalize_ = {});

    ~CaContentWriteBuffer() override;

    void sync() override;
    std::string getFileName() const override;

private:
    /// Feeds bytes to the hashing/staging sink while preserving the base write-buffer contract.
    void nextImpl() override;
    /// Finalizes the sink, computes the content hash, and transfers the staging resource through
    /// `on_finalized`; after that callback succeeds, the transaction owns cleanup.
    void finalizeImpl() override;
    /// Cancels the sink and removes local staging. S3 staging is left for lease-scoped reclamation.
    void cancelImpl() noexcept override;
    /// Removes the local staging path when ownership has not been transferred to the transaction.
    void removeTempFile() noexcept;

    OnFinalized on_finalized;
    /// Local mode: the local temp file path (removed by removeTempFile). S3 mode: the staging
    /// object's key (never fs::remove'd — see is_s3_staging below).
    std::string temp_path;
    /// Selects the S3-staging semantics in cancelImpl/the destructor (skip local-file cleanup,
    /// since `temp_path` is a remote key, not a path on this filesystem). false (the default,
    /// local-temp-file constructor) is the pre-existing, byte-for-byte-unchanged behavior.
    bool is_s3_staging = false;
    /// The spill sink: a local WriteBufferFromFile (Local mode) or the caller-supplied object-store
    /// sink (S3 mode). Either way it is a SECOND per-stream buffer wrapped by `hashing` below.
    std::unique_ptr<WriteBufferFromFileBase> sink;
    /// Built via `Cas::makeBlobHashingWriteBuffer(hash_algo, *sink)`:
    /// `CityHash128` is a thin adapter over the pre-existing `HashingWriteBuffer` convention (byte-for-byte
    /// unchanged); `XXH3_128` hashes with the pool's selected algo instead.
    std::unique_ptr<Cas::IBlobHashingWriteBuffer> hashing;
    bool temp_ownership_transferred = false;   /// Set after successful `on_finalized`; the destructor skips local cleanup.

    /// rev.7 [C2]: fence-generation re-check invoked immediately before `sink->finalize()` in `finalizeImpl`
    /// (populated only by the S3-staging constructor; a no-op empty `std::function` for Local mode).
    std::function<void()> check_fence_before_finalize;
};

/// Write buffer for bytes that live INSIDE pool metadata (a small inline part file staged into the
/// manifest tree, or a verbatim namespace file PUT on finalize). Accumulates in memory (the bytes are
/// tiny) and hands them to the callback at finalize; the callback decides where they go and whether
/// they are durable immediately (verbatim) or at commit (staged into the part's manifest entries).
class CaInlineWriteBuffer : public WriteBufferFromFileBase
{
public:
    using OnInlined = std::function<void(std::string bytes)>;

    explicit CaInlineWriteBuffer(OnInlined on_inlined_);
    ~CaInlineWriteBuffer() override;

    void sync() override;
    std::string getFileName() const override;

private:
    /// Appends bytes to the in-memory payload under the base write-buffer contract.
    void nextImpl() override;
    /// Hands the complete inline payload to the callback; the callback decides whether it is staged
    /// in a manifest or written immediately as a verbatim file.
    void finalizeImpl() override;

    OnInlined on_inlined;
    std::string accumulated;
};

}
