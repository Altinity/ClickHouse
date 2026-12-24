#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasClock.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasBlobUploadPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasBlobHashingWriteBuffer.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasExceptionLog.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasManifestEvent.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasBlobEnvelopeFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasByteBudget.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasTextFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasUploadGuard.h>
#include <IO/ReadBufferFromString.h>
#include <IO/WriteBufferFromString.h>
#include <IO/WriteHelpers.h>
#include <Common/Exception.h>
#include <Common/LoggingHelpers.h>
#include <Common/logger_useful.h>
#include <Common/ProfileEvents.h>
#include <Common/Stopwatch.h>
#include <Common/thread_local_rng.h>
#include <Common/config_version.h>
#include <base/defines.h>
#include <base/scope_guard.h>
#include <fmt/format.h>
#include <algorithm>
#include <chrono>
#include <exception>

namespace ProfileEvents
{
    extern const Event CASBlobPublishAttemptFailed;
    extern const Event CASBlobPublishGaveUp;
    extern const Event CASBlobReuseTokenRejected;
    extern const Event CASBlobsReused;
    extern const Event CASBlobsReusedBytes;
    extern const Event CASBlobsWritten;
    extern const Event CASBlobsWrittenOverIntent;
    extern const Event CASBlobsWrittenBytes;
    extern const Event CASInlineFilesWrittenBytes;
    extern const Event CASManifestsWritten;
}

namespace DB
{
namespace ErrorCodes
{
    extern const int CANNOT_READ_FROM_SOCKET;
    extern const int CORRUPTED_DATA;
    extern const int LOGICAL_ERROR;
    extern const int NETWORK_ERROR;
    extern const int POCO_EXCEPTION;
    extern const int S3_ERROR;
    extern const int SOCKET_TIMEOUT;
    extern const int TIMEOUT_EXCEEDED;
    extern const int LIMIT_EXCEEDED;
}
}

namespace DB::Cas
{

LogsLevel publicationFailureLogLevel(int attempt)
{
    return attempt == 0 ? LogsLevel::information : LogsLevel::warning;
}

/// Rate-limited, because under an outage every blob of every write fails here; the counter has them all.
/// The first failure is routine and the next attempt usually succeeds, so only a repeat is a warning.
void recordFailedPublicationAttempt(
    const LoggerPtr & log_, const String & key, BlobPublicationTransport transport, int attempt, int max_attempts, const String & error)
{
    ProfileEvents::increment(ProfileEvents::CASBlobPublishAttemptFailed);
    LogSeriesLimiter log(log_, /*allowed_count=*/5, /*interval_s=*/30);
    const char * transport_name = transport == BlobPublicationTransport::Streaming ? "streaming" : "server-side copy";
    if (publicationFailureLogLevel(attempt) == LogsLevel::information)
        LOG_INFO(log, "Publication of CAS blob {} ({}) failed, attempt {} of {}: {}", key, transport_name, attempt + 1, max_attempts, error);
    else
        LOG_WARNING(log, "Publication of CAS blob {} ({}) failed, attempt {} of {}: {}", key, transport_name, attempt + 1, max_attempts, error);
}

namespace
{

/// Backpressure caps, enforced fail-closed in stageManifest before the body write returns.
constexpr uint64_t kMaxManifestEntries = 1048576;

/// Two thread_local_rng draws composed into a UInt128. Used both to mint build ids and to mint, on
/// every upload/re-upload, a FRESH incarnation_tag (W-FRESH-TAG).
UInt128 mintU128()
{
    const UInt64 hi = thread_local_rng();
    const UInt64 lo = thread_local_rng();
    return (static_cast<UInt128>(hi) << 64) | lo;
}

/// The exact read of an intent. A failure says which right it needs: without list rights S3 answers an absent key with
/// 403, so every reuse fails instead of adopting.
bool readBlobIntent(CasOperation & op, const Layout & layout, const BlobRef & ref, const CanonicalIdentity & identity,
                    const Retry & policy)
{
    const String key = layout.blobIntentKey(ref, identity);
    try
    {
        return op.read(key, policy).has_value();
    }
    catch (Exception & e)
    {
        addMessageUnlessQueryStoredCause(e, fmt::format("while reading the deletion intent `{}`; a writer needs GET and LIST on `{}`, "
            "and a store that denies LIST answers 403 for an absent intent", key, layout.blobIntentsPrefix()));
        throw;
    }
}

CasReasonCode publicationReasonCode(BlobPublicationReason reason)
{
    switch (reason)
    {
        case BlobPublicationReason::Absent: return CasReasonCode::None;
        case BlobPublicationReason::IntentPresent: return CasReasonCode::IntentPresent;
        case BlobPublicationReason::TokenRejected: return CasReasonCode::VersionUnrecognized;
    }
    UNREACHABLE();
}

/// The flag an append builder sets for the audit row. Null without a sink, and when it cannot be
/// allocated: the row is skipped then, and the append is unaffected.
std::shared_ptr<bool> makeAuditFlag(const Pool & store) noexcept
{
    try
    {
        if (store.hasEventSink())
            return std::make_shared<bool>(false);
    }
    catch (...)   // NOLINT(bugprone-empty-catch)
    {
    }
    return nullptr;
}

/// The failure that a stopped query's veto of the next publication ends with. A credential refusal becomes retry-later
/// carrying it, so it does not read as damage.
[[noreturn]] void rethrowVetoedPublicationFailure(const String & key, const std::exception_ptr & failure)
{
    try
    {
        std::rethrow_exception(failure);
    }
    catch (const std::exception & e)
    {
        if (isRefreshableCredentialError(e) && !isQueryStoredCause(failure))
            detail::throwVetoedCredentialRetry("publish", key, e);
        throw;
    }
}

bool isDeterministicBlobPublicationFailure(const std::exception & error)
{
    /// A refused write, EXCEPT the class a fresh credential fixes: the engine refreshes once before it
    /// hands the failure back, so this loop's next physical attempt signs with what the refresh
    /// installed, and `max_publication_attempts` is what bounds it if the refresh did not help.
    if (isDefinitelyRefusedWrite(error) && !isRefreshableCredentialError(error))
        return true;

    if (const auto * db_error = dynamic_cast<const Exception *>(&error))
    {
        const int code = db_error->code();
        return code != ErrorCodes::NETWORK_ERROR
            && code != ErrorCodes::S3_ERROR
            && code != ErrorCodes::POCO_EXCEPTION
            && code != ErrorCodes::SOCKET_TIMEOUT
            && code != ErrorCodes::CANNOT_READ_FROM_SOCKET
            && code != ErrorCodes::TIMEOUT_EXCEEDED;
    }

    /// Native Poco transport exceptions are outcome-ambiguous unless the shared classifier above
    /// proves the request was rejected before application. Other standard exceptions, including
    /// allocation and source-callback failures, are deterministic local failures.
    return dynamic_cast<const Poco::Exception *>(&error) == nullptr;
}

}

/// The pool-wide content-hash convention, with the selected `algo`: `Cas::blobHashHexOneShot` uses the same
/// streaming/chunked convention the write path uses for `CityHash128` (`ContentAddressedWriteBuffers`: `getHashHex` ->
/// `BlobId` -> `hexToU128`) and the one-shot `XXH3_128bits` call for `XXH3_128` (defined to agree
/// with its own streaming digest). The core otherwise never re-hashes payloads; any copy-forward
/// re-verification must use this convention. A one-shot `CityHash128` instead of the chunked convention
/// diverges for payloads larger than one hash block and can report valid stored content as `CORRUPTED_DATA`.
///
/// Returns the full `BlobRef` pair at `algo`'s own width (via `codecFor`) — never a bare digest. Exported
/// (declared in `CasPartWriteTxn.h`) so the wiring's inline-candidate hashing
/// (`ContentAddressedTransaction.cpp`) can mint the same way the
/// streaming blob path does, rather than reimplementing the hex round-trip inline.
BlobRef poolContentHash(BlobHashAlgo algo, std::string_view payload)
{
    return BlobRef{algo, codecFor(algo).fromHex(blobHashHexOneShot(algo, payload))};
}

BlobSource BlobSource::fromString(String bytes)
{
    BlobSource source;
    source.size = bytes.size();
    /// Requests copied into the upload queue and readers opened on retry share the payload.
    /// Each reader owns a reference independently of the lifetime of the request.
    class Reader final : public ReadBufferFromString
    {
    public:
        explicit Reader(std::shared_ptr<const String> bytes_)
            : ReadBufferFromString(*bytes_), payload_owner(std::move(bytes_))
        {
        }

    private:
        std::shared_ptr<const String> payload_owner;
    };
    source.open = [owner = std::make_shared<const String>(std::move(bytes))]
    {
        return std::make_unique<Reader>(owner);
    };
    return source;
}

PartWriteTxn::PartWriteTxn(PoolPtr store_, UInt128 build_id_,
             uint64_t build_seq_, uint64_t epoch_, PartWriteInfo info_)
    : store(std::move(store_))
    , txn_generation(store->mountRequests().admit().generation())
    , build_id(build_id_)
    , build_seq(build_seq_)
    , epoch(epoch_)
    , info(std::move(info_))
{
    EventEmitter{*store}.emit([&](CasEvent & e)
    {
        classifyEvent(e, CasLogEventType::BuildStart, CasEventStatus::Ok);
        /// `intended_ref` is `<namespace>/<ref>`; a ref may hold `/`, so the ref is what follows the namespace.
        if (info.intended_namespace)
        {
            e.namespace_ = info.intended_namespace->string();
            const String prefix = e.namespace_ + "/";
            if (info.intended_ref && info.intended_ref->starts_with(prefix))
                e.ref_name = info.intended_ref->substr(prefix.size());
        }
        e.build_id = u128ToHex(build_id);
        e.writer_epoch = epoch;
    });
}

PartWriteTxn::~PartWriteTxn()
{
    /// An attempted precommit whose terminal operation did not settle may still be a durable owner.
    /// Transfer that exact cleanup duty to the mount and KEEP the build active: the next mutation of
    /// this namespace first resolves the every-attempt wedge, then removes the owner if it exists, and
    /// retires the sequence only after that same state observation proves the duty discharged. If the
    /// process ends first, no false clean farewell is written and successor recovery seals the old
    /// epoch before sweeping its stale precommit.
    if (precommit_state == PrecommitState::Uncertain || precommit_state == PrecommitState::Durable)
    {
        store->enqueueWriterCleanupDuty(
            precommit_target_ns, precommit_final_ref, precommit_manifest, build_seq);
        return;
    }

    /// No owner duty remains: promotion/abandon settled it, or no precommit append was attempted.
    store->retireBuildSeq(build_seq);
}

void PartWriteTxn::requireAlive() const
{
    if (!alive)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "PartWriteTxn has been abandoned; no further operations allowed");
    /// `dropNamespace` cancels in-flight builds once its removal transaction is
    /// durable. A cancelled build must not promote/precommit a fresh owner into the just-removed namespace
    /// (nor stage more debris there), so every further op fails closed here -- fast, before any backend
    /// work, with a clear diagnostic (the append lane would reject a promote/precommit anyway).
    if (cancelled.load(std::memory_order_acquire))
        throwCasWriteRetryLater(
            "PartWriteTxn cancelled: its owning namespace was removed (dropNamespace) while this build was "
            "in flight; restart the build only after the namespace is recreated");
    /// Self-remount (fence-out recovery) supersedes the mount incarnation this build was minted
    /// under; its write fence already interrupted the build mid-flight, so every further step fails
    /// closed and the caller restarts the build under the live epoch.
    if (const uint64_t live = store->liveWriterEpoch(); epoch != live)
        throwCasWriteRetryLater(fmt::format(
            "PartWriteTxn (writer_epoch {}) belongs to a superseded mount incarnation (live epoch {}) — "
            "the mount was fenced out and self-remounted; restart the build", epoch, live));
}

void PartWriteTxn::requireAdoptable(std::string_view where) const
{
    requireAlive();
    throwIfBackgroundStopped();
    if (!store->mountRequests().resume(txn_generation).admitted())
        throwCasTransientUnavailable(
            fmt::format("PartWriteTxn::{}", where),
            "the mount no longer admits the generation this build began under, so its upload results are not adopted");
}

PutBlobResult PartWriteTxn::putBlob(const BlobRef & ref, BlobSource source)
{
    /// Serial API preserved for existing callers: run the transaction-detached primitive, then fold its
    /// single result into `build` on this (the owning writer) thread. Semantics are byte-for-byte those
    /// of the pre-carve `putBlob`. The fan-out path (spec §1) instead collects many results off-thread and
    /// folds them together via `mergeBlobUploadResults`. `source.size` is the streaming byte authority, so
    /// the request's `declared_size` mirrors it.
    const uint64_t declared_size = source.size;
    const BlobUploadResult r = uploadBlobDetached(BlobUploadRequest{ref, std::move(source), declared_size});
    if (adoption_hook_for_test)
        adoption_hook_for_test(1);
    requireAdoptable("putBlob");
    deps.insert_or_assign(r.ref, r.dep);
    return PutBlobResult{r.ref, r.dep.size};
}

BlobUploadResult PartWriteTxn::uploadBlobDetached(const BlobUploadRequest & req) const
{
    if (req.declared_size != req.source.size)
        throw Exception(
            ErrorCodes::LOGICAL_ERROR,
            "uploadBlobDetached: request for {} declares size {} but its source is sized {}",
            blobIdOf(req.ref),
            req.declared_size,
            req.source.size);
    return ensureBlobPresent(req);
}

void PartWriteTxn::mergeBlobUploadResults(std::span<const BlobUploadResult> results)
{
    /// Prevalidate everything first, touching nothing but locals. Two results for the same ref must
    /// carry an identical dependency record (the fan-out's one-task-per-unique-ref invariant); a conflict --
    /// most commonly a conflicting size -- means that invariant was violated upstream.
    std::map<DepKey, const BlobDepRecord *> seen;
    for (const auto & r : results)
    {
        const auto [it, inserted] = seen.try_emplace(r.ref, &r.dep);
        if (!inserted && !(*it->second == r.dep))
            throw Exception(ErrorCodes::LOGICAL_ERROR,
                "PartWriteTxn::mergeBlobUploadResults: dep records differ for {} (sizes {} vs {}) -- "
                "the fan-out must launch exactly one task per unique ref and merge exactly one result; "
                "records for one ref that differ in any field (size, proof, or kind) are a "
                "wiring error, so the sizes shown may be equal when the mismatch is in another field",
                blobIdOf(r.ref), it->second->size, r.dep.size);
    }

    /// Build-and-swap: apply every result into a COPY of the live `deps`. The live member is touched
    /// ONLY by the final `swap` below, which runs after every result has applied -- so a mid-loop
    /// exception (a `bad_alloc` from map-node allocation, or one injected by `setAdoptionHookForTest`'s
    /// hook) leaves `deps` byte-for-byte as it was before this call. Applying an already-validated
    /// duplicate a second time is idempotent (identical value, same key).
    std::map<DepKey, BlobDepRecord> candidate = deps;
    size_t applied = 0;
    for (const auto & r : results)
    {
        candidate.insert_or_assign(r.ref, r.dep);
        ++applied;
        if (adoption_hook_for_test)
            adoption_hook_for_test(applied);
    }
    requireAdoptable("mergeBlobUploadResults");
    deps.swap(candidate);
}

std::optional<BlobDependencyProof> PartWriteTxn::dependencyProof(const BlobRef & ref) const
{
    auto it = deps.find(ref);
    if (it == deps.end())
        return std::nullopt;
    return it->second.proof;
}

BlobUploadResult PartWriteTxn::ensureBlobPresent(const BlobUploadRequest & req) const
{
    requireAlive();
    if (precommit_state != PrecommitState::Durable)
        throw Exception(
            ErrorCodes::LOGICAL_ERROR,
            "PartWriteTxn::ensureBlobPresent: durable precommit required before materializing {}",
            blobIdOf(req.ref));
    /// One operation per upload task, never shared: `fanOutBlobUploads` runs these concurrently and the
    /// handle carries per-call state. It RESUMES on the generation the build was admitted under rather
    /// than sampling a fresh one, so an outer retry after ambiguous I/O cannot adopt a re-armed
    /// incarnation, a trip-and-rearm hidden inside the mandatory `HEAD` still invalidates the original
    /// writer, and a re-arm between the precommit and this upload refuses the upload instead of proving
    /// a dependency under an incarnation the precommit never saw. The build's own facts -- cancellation
    /// and a superseded writer epoch -- stay in `requireAlive`, where each states which one refused.
    CasOperation op = store->mountRequests().resume(txn_generation);
    const BlobRef & ref = req.ref;
    const BlobSource & source = req.source;
    const String key = store->layout().blobKey(ref);
    const PoolMeta & pool_meta = store->poolMeta();
    const PoolConfig & pool_config = store->poolConfig();

    /// The verdict points. A decision that produces durable metadata or dependency readiness is refused
    /// once the operation is no longer admitted, even where the mount has already re-armed and is
    /// writable again by the time the request that crossed the boundary returned.
    auto requireAdmitted = [&](std::string_view verdict)
    {
        if (!op.admitted())
            throwCasTransientUnavailable(
                fmt::format("PartWriteTxn::ensureBlobPresent of '{}'", key),
                fmt::format("the mount no longer admits this build {} -- either a lease loss the disk "
                            "auto-recovers from, or a FORGET decommission / lost identity that does NOT "
                            "recover; consult system.cas_disks (`state`, `state_detail`) for the disk before retrying",
                            verdict));
    };

    auto buildHeader = [&]()
    {
        EnvelopeHeader header;
        header.kind = ObjectKind::Blob;
        header.incarnation_tag = mintU128();
        header.build_id = build_id;
        header.provenance = Provenance{Cas::nowMs(), pool_config.server_id, VERSION_INTEGER, info.op};
        header.intended_ref = info.intended_ref;
        return encodeEnvelopeHeader(header, static_cast<uint32_t>(pool_meta.blob_header_len));
    };

    constexpr int max_publication_attempts = 8;
    /// Every exit by exception after a failed attempt gave up on the blob.
    int failed_attempts = 0;
    /// The latest failed publication: what a query stopped before the next one ends with.
    std::exception_ptr last_failure;
    /// The publications sent so far, common to the three events emitted after a `HEAD`.
    auto reportPuts = [&](CasEvent & event, int puts_sent)
    {
        if (puts_sent > 0)
            event.attempts = static_cast<UInt64>(puts_sent);
    };
    /// A `HEAD` answered on its first attempt writes nothing. A retried one leaves a row, and a store give-up
    /// leaves a row before its exception propagates unchanged.
    auto probeBlob = [&]() -> std::optional<Meta>
    {
        Stopwatch watch;
        auto describe = [&](CasEvent & event, uint32_t sent)
        {
            event.attempts = sent;
            event.blob_hash = blobIdOf(ref);
            event.object_key = key;
            event.duration_microseconds = watch.elapsedMicroseconds();
            event.build_id = u128ToHex(build_id);
        };
        try
        {
            std::optional<Meta> found = op.head(key, Retry::standard());
            const uint32_t sent = op.lastReadAttempts();
            if (sent > 1)
            {
                EventEmitter{*store}.emitContained([&](CasEvent & event)
                {
                    classifyEvent(event, CasLogEventType::BlobProbe, CasEventStatus::Ok, CasReasonCode::AttemptRetried);
                    describe(event, sent);
                });
            }
            return found;
        }
        catch (const Exception & error)
        {
            /// A lost fence and a stopped owner also throw `NETWORK_ERROR`; they are local verdicts, not a store failure.
            if (error.code() == ErrorCodes::NETWORK_ERROR && op.lastReadAttempts() >= 1 && op.admitted()
                && !backgroundStopRequested() && !queryStopRequested())
            {
                EventEmitter{*store}.emitContained([&](CasEvent & event)
                {
                    classifyEvent(event, CasLogEventType::BlobProbe, CasEventStatus::Failed, CasReasonCode::RequestDeadlineExceeded);
                    describe(event, op.lastReadAttempts());
                    event.error_code = error.code();
                    event.error = error.message();
                });
            }
            throw;
        }
    };
    const int exceptions_at_entry = std::uncaught_exceptions();
    SCOPE_EXIT({
        if (failed_attempts > 0 && std::uncaught_exceptions() > exceptions_at_entry)
            ProfileEvents::increment(ProfileEvents::CASBlobPublishGaveUp);
    });
    for (int attempt = 0; attempt < max_publication_attempts; ++attempt)
    {
        requireAlive();
        /// Pace the reissues the way the request engine paces its own, and through the engine's own
        /// clock: an ambiguous publication is most often a store under load, and a large body
        /// republished eight times back to back is what makes that worse. After `requireAlive`, so a
        /// cancelled or superseded build fails closed instead of spending a backoff first. A query stopped in the
        /// pause ends the upload with the failed publication's own error.
        if (attempt > 0 && !sleepUnlessQueryStops(Retry::backoff(attempt), [&op](uint64_t ms) { op.sleepFor(ms); }))
            rethrowVetoedPublicationFailure(key, last_failure);
        const std::optional<Meta> present = probeBlob();
        BlobPublicationReason reason = BlobPublicationReason::Absent;

        if (present)
        {
            if (present->size < pool_meta.blob_header_len)
                throw Exception(
                    ErrorCodes::CORRUPTED_DATA,
                    "PartWriteTxn::ensureBlobPresent: blob {} size {} is below envelope length {}",
                    key,
                    present->size,
                    pool_meta.blob_header_len);
            const uint64_t logical_size = present->size - pool_meta.blob_header_len;
            if (logical_size != source.size)
                throw Exception(
                    ErrorCodes::CORRUPTED_DATA,
                    "PartWriteTxn::ensureBlobPresent: blob {} has logical size {}, expected {}",
                    key,
                    logical_size,
                    source.size);

            if (const std::optional<CanonicalIdentity> identity = present->etag.canonical())
            {
                /// Sent after this `HEAD` answered. A 404 does not prove no round condemned this incarnation: a transition
                /// deletes the old intent after condemning. Adopting is safe because the edge was durable before the
                /// `HEAD`, so the next destructive cut counts it.
                if (readBlobIntent(op, store->layout(), ref, *identity, Retry::standard()))
                {
                    reason = BlobPublicationReason::IntentPresent;
                    EventEmitter{*store}.emitContained([&](CasEvent & event)
                    {
                        classifyEvent(event, CasLogEventType::BlobIntentObserve, CasEventStatus::Ok);
                        reportPuts(event, failed_attempts);
                        event.blob_hash = blobIdOf(ref);
                        event.object_version = present->etag.render();
                        event.payload_bytes = source.size;
                        event.stored_bytes = present->size;
                        event.build_id = u128ToHex(build_id);
                    });
                }
                else
                {
                    requireAdmitted("before the body-put-avoided observation is recorded");
                    ProfileEvents::increment(ProfileEvents::CASBlobsReused);
                    ProfileEvents::increment(ProfileEvents::CASBlobsReusedBytes, source.size);
                    EventEmitter{*store}.emitContained([&](CasEvent & event)
                    {
                        classifyEvent(event, CasLogEventType::BlobReuse, CasEventStatus::Ok);
                        reportPuts(event, failed_attempts);
                        event.blob_hash = blobIdOf(ref);
                        event.object_version = present->etag.render();
                        event.payload_bytes = source.size;
                        event.stored_bytes = present->size;
                        event.build_id = u128ToHex(build_id);
                    });
                    requireAdmitted("before the observed dependency proof is returned");
                    return BlobUploadResult{
                        ref,
                        BlobDepRecord{ObjectKind::Blob, BlobDependencyProof::Materialized, source.size},
                        BlobUploadDiagnostics{BlobMaterializationAction::Observed, std::nullopt, std::nullopt}};
                }
            }
            else
            {
                reason = BlobPublicationReason::TokenRejected;
                ProfileEvents::increment(ProfileEvents::CASBlobReuseTokenRejected);
                if (store->firstBlobTokenRejectionOfMount())
                    LOG_ERROR(getLogger("CasPartWriteTxn"),
                        "CAS blob {} has the token {}, which names no incarnation: such a body is never reused, so every "
                        "write of its content uploads it again. Reported once per mount; CASBlobReuseTokenRejected counts all",
                        key, present->etag.render());
            }
        }

        /// A stop before a publication ends the upload: with the previous publication's failure if there is one.
        if (!last_failure)
            throwIfQueryStopped();
        else if (queryStopRequested())
            rethrowVetoedPublicationFailure(key, last_failure);
        const bool first_publication = source.beginPublication();

        BlobPublicationTransport transport;
        BlobPublication publication;
        /// The verbatim copy is not hashed, so it never replaces a body this attempt saw.
        if (first_publication && !present && source.server_side_copy_from)
        {
            transport = BlobPublicationTransport::ServerSideCopy;
            publication = VerbatimStagedBlobPublication{
                *source.server_side_copy_from,
                pool_meta.blob_header_len + source.size};
        }
        else
        {
            transport = BlobPublicationTransport::Streaming;
            if (!source.open)
                throw Exception(
                    ErrorCodes::LOGICAL_ERROR,
                    "PartWriteTxn::ensureBlobPresent: streaming source for {} is not re-readable",
                    key);
            publication = StreamingBlobPublication{source.size, buildHeader(), source.open, req.ref};
        }

        try
        {
            /// A single physical publication, which the engine may never reissue: a re-sent envelope
            /// re-publishes the same `incarnation_tag`, so on a content-derived-ETag dialect the
            /// republished body carries the incarnation GC condemned and the exact-incarnation delete
            /// would remove a live body. Every physical publication therefore mints its own envelope --
            /// each iteration of this loop builds one. The verbatim staged copy is additionally
            /// once-only per staging object: `beginPublication` spends a flag that the caller shares
            /// among every source over that object.
            std::optional<BodyGuardScope> body_guard;
            if (transport == BlobPublicationTransport::Streaming)
                body_guard.emplace(key, makeUploadGuard(source.remote_throttler, UploadStopScope::current()));
            op.publish(BlobPublishRequest{key, std::move(publication)}, Retry::once());
        }
        catch (...)
        {
            /// A stopped owner's failure is no store answer and is not retried: a landed body stays debris, never adopted.
            /// The background verdict first; a query's veto converts a credential refusal as the pause does.
            if (auto stop = backgroundStopRequested())
                std::rethrow_exception(std::move(stop));
            if (queryStopRequested())
                rethrowVetoedPublicationFailure(key, std::current_exception());
            /// A publication this build is no longer admitted to make is not an ambiguity to retry:
            /// every further request of this operation refuses the same way.
            if (const auto * error = current_exception_cast<const std::exception *>();
                error && (isDeterministicBlobPublicationFailure(*error) || !op.admitted()))
                throw;
            ++failed_attempts;
            last_failure = std::current_exception();
            /// `Poco::Exception::what` is only the class name; the message carries the cause.
            const String message = getCurrentExceptionMessage(/*with_stacktrace=*/false);
            recordFailedPublicationAttempt(getLogger("CasBlobPublishAttempt"), key, transport, attempt, max_publication_attempts, message);
            if (attempt + 1 == max_publication_attempts)
                throwCasWriteRetryLater(fmt::format(
                    "PartWriteTxn::ensureBlobPresent: publication of {} remained ambiguous after {} "
                    "attempts: {}",
                    key,
                    max_publication_attempts,
                    message));
            continue;
        }

        /// Counted before the fence check: the body was published even if it cannot become proof.
        ProfileEvents::increment(ProfileEvents::CASBlobsWritten);
        ProfileEvents::increment(ProfileEvents::CASBlobsWrittenBytes, source.size);
        if (reason == BlobPublicationReason::IntentPresent)
            ProfileEvents::increment(ProfileEvents::CASBlobsWrittenOverIntent);
        /// A publication may land just as this mount loses its fence. The bytes are harmless debris,
        /// but they cannot become dependency proof for the fenced transaction.
        requireAdmitted("before the publication is recorded");
        EventEmitter{*store}.emitContained([&](CasEvent & event)
        {
            classifyEvent(event, CasLogEventType::BlobWrite, CasEventStatus::Ok, publicationReasonCode(reason));
            reportPuts(event, failed_attempts + 1);
            event.blob_hash = blobIdOf(ref);
            event.payload_bytes = source.size;
            event.stored_bytes = pool_meta.blob_header_len + source.size;
            event.build_id = u128ToHex(build_id);
            event.transport = transport == BlobPublicationTransport::Streaming ? "streaming" : "server_side_copy";
        });
        requireAdmitted("before the published dependency proof is returned");
        return BlobUploadResult{
            ref,
            BlobDepRecord{ObjectKind::Blob, BlobDependencyProof::Materialized, source.size},
            BlobUploadDiagnostics{BlobMaterializationAction::Published, reason, transport}};
    }

    throw Exception(ErrorCodes::LOGICAL_ERROR, "PartWriteTxn::ensureBlobPresent: unreachable retry exit for {}", key);
}

void PartWriteTxn::adoptEvidence(const ManifestEntry & entry)
{
    requireAlive();

    /// W-EVIDENCE: record a TOKENLESS dependency — liveness evidence is the live source manifest, not a
    /// token. Inline entries reference no standalone object, so they record nothing. NO backend call
    /// (no HEAD, no GET, no PUT) — the caller already holds the resolved entry. Part manifests have only
    /// Inline / Blob placements (no Subtree): only blobs are content-addressed.
    if (entry.placement == EntryPlacement::Blob)
    {
        /// Carry `entry.ref` whole (the pair, never re-derived) so mixed-algorithm manifest entries
        /// track under their own algorithm. The committed source supplies trusted-manifest evidence.
        deps.insert_or_assign(
            entry.ref, BlobDepRecord{ObjectKind::Blob, BlobDependencyProof::TrustedManifest, entry.blob_size});
    }
}

RootNamespace PartWriteTxn::manifestNamespace() const
{
    /// The wiring sets the owning namespace EXPLICITLY (PartWriteInfo::intended_namespace). This is the
    /// authoritative source: a ref can itself contain `/` (the `detached/<part>` fold), so we
    /// must NOT recover the namespace by splitting intended_ref on the last `/` — that would yield a
    /// spurious `<ns>/detached` namespace and the precommit namespace-match check would throw.
    if (info.intended_namespace)
        return *info.intended_namespace;

    /// Fallback (Core tests that set only the diagnostic intended_ref, where the ref has no `/`): the
    /// owning namespace is intended_ref minus its last `/`-segment (the ref name). A CA namespace itself
    /// contains `/` (e.g. "srv1/<uuid>@cas@"), so split on the LAST slash only.
    const String intended = info.intended_ref.value_or("");
    const size_t slash = intended.find_last_of('/');
    if (slash == String::npos || slash == 0)
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "stageManifest: intended_ref '{}' has no namespace/ref split", intended);
    return RootNamespace{intended.substr(0, slash)};
}

String describeManifestPutGiveUp(const GaveUp & gave_up)
{
    const bool lease = gave_up.deadline_source == GaveUp::Source::Lease;
    switch (gave_up.why)
    {
        case GaveUp::Why::FenceLost:
            return "was refused: this server no longer holds the mount it was admitted under";
        case GaveUp::Why::Deadline:
            if (gave_up.sent_any)
                return fmt::format(
                    "is UNCERTAIN: {} attempt(s) sent, none conclusive by the {} deadline; the body may have landed",
                    gave_up.attempts_sent, lease ? "lease" : "policy");
            if (lease)
                return "was not sent: the mount lease has too little time left, so writes are paused";
            return "was not sent: the request window ran out before the first attempt";
        case GaveUp::Why::Attempts:
            throw Exception(ErrorCodes::LOGICAL_ERROR, "A single part write is never capped by a decision count");
        case GaveUp::Why::Unresolved:
            if (gave_up.sent_any && std::holds_alternative<NotObserved>(gave_up.last_seen))
                return fmt::format(
                    "is UNCERTAIN: {} attempt(s) sent and the resolving read did not complete ({}); the body may have landed",
                    gave_up.attempts_sent, detail::renderObservation(gave_up.last_seen));
            if (gave_up.sent_any)
                return fmt::format(
                    "is UNCERTAIN: {} attempt(s) sent and not sent again after the resolving read found {}; the body may "
                    "have landed", gave_up.attempts_sent, detail::renderObservation(gave_up.last_seen));
            return fmt::format(
                "was not sent: a read of the current object did not complete ({})",
                detail::renderObservation(gave_up.last_seen));
    }
    UNREACHABLE();
}

ManifestId PartWriteTxn::stageManifest(std::vector<ManifestEntry> entries)
{
    requireAlive();

    /// Fail-closed caps — checked BEFORE the body write so no owner transition can ever name a
    /// manifest that breaches a cap. Inline payload is read on every part-open and every owner
    /// transition, so cap the total, not only per-entry.
    if (entries.size() > kMaxManifestEntries)
        throw Exception(ErrorCodes::LIMIT_EXCEEDED,
            "stageManifest: {} entries exceeds cap {}", entries.size(), kMaxManifestEntries);
    uint64_t inline_total = 0;
    for (const ManifestEntry & e : entries)
    {
        if (e.placement == EntryPlacement::Inline)
        {
            if (e.inline_bytes.size() > kMaxManifestInlineEntryBytes)
                throw Exception(ErrorCodes::LIMIT_EXCEEDED,
                    "stageManifest: inline entry '{}' of {} bytes exceeds cap {}",
                    e.path, e.inline_bytes.size(), kMaxManifestInlineEntryBytes);
            inline_total += e.inline_bytes.size();
        }
    }
    if (inline_total > kMaxManifestInlineBytesTotal)
        throw Exception(ErrorCodes::LIMIT_EXCEEDED,
            "stageManifest: total inline {} bytes exceeds cap {}", inline_total, kMaxManifestInlineBytesTotal);

    /// Mint the identity. `epoch` is the Pool's durable writer_epoch; `build_seq` is monotone inside
    /// that epoch; `manifest_ordinal` is monotone inside this PartWriteTxn. Together with the owning namespace
    /// this gives NoManifestIdReuse by construction, with no random manifest instance id.
    if (next_manifest_ordinal > kMaxManifestOrdinal)
        throw Exception(ErrorCodes::LIMIT_EXCEEDED,
            "stageManifest: manifest ordinal cap {} exceeded for build_seq {}", kMaxManifestOrdinal, build_seq);
    const ManifestRef ref{epoch, build_seq, next_manifest_ordinal++};

    /// Build the body. payload_digest is integrity/debug only — never a key, never dedup, never
    /// in-degree. The body repeats its own ref + namespace for fail-closed RefMatchesBody /
    /// ManifestNamespaceMatches at read and fold time.
    const RootNamespace owning_ns = manifestNamespace();
    PartManifest body;
    body.ref = ref;
    body.root_namespace_id = owning_ns;
    body.entries = std::move(entries);
    body.payload_digest = computePayloadDigest(body);
    /// The cap is the readers' own object cap, measured over the canonical text before sealing, not the
    /// compressed PUT bytes.
    String encoded;
    {
        /// Scoped so the text is freed before the decode below.
        const String encoded_text = encodePartManifest(body);
        const uint64_t object_cap = traitsFor(FormatId::PartManifest).object_cap;
        if (!fitsObjectCap(encoded_text.size(), /*entries_reservation*/ 0, object_cap))
            throw Exception(ErrorCodes::LIMIT_EXCEEDED,
                "stageManifest: encoded manifest {} bytes exceeds cap {}", encoded_text.size(), object_cap);
        encoded = sealObject(FormatId::PartManifest, encoded_text);
    }

    /// Decode with the readers' own decoder, so that nothing a reader would reject is written, and so that
    /// `promote` can take its leaves from here instead of reading the body back.
    auto leaves = std::make_shared<std::vector<BlobRef>>();
    {
        const PartManifest validated = decodePartManifest(openObject(FormatId::PartManifest, encoded));
        for (const ManifestEntry & e : validated.entries)
            if (e.placement == EntryPlacement::Blob)
                leaves->push_back(e.ref);
    }

    const ManifestId id{owning_ns, ref};
    const String key = store->layout().manifestKey(id);

    /// Body PUT on the Pool's staging plane, under the mount fence a `precommitAdd` would fail anyway:
    /// budgeted attempts with resolve-before-reissue, replacing the old bare single-attempt write whose
    /// whole S3-blip tolerance was ONE ~3s adaptive-timeout attempt (a 19s object-store pause killed an
    /// INSERT through it while every plain read/write path survived — v3 soak evidence). Reissuing this
    /// conditional PUT is sound: the body bytes are fixed for the whole call (`encoded` is built once;
    /// `encodePartManifest` is canonical/deterministic), so the engine's resolve read can prove whether
    /// an ambiguous attempt landed. Still NO preliminary HEAD.
    WriteResult staged = store->stagingPutIfAbsent(key, encoded);
    const uint32_t put_attempts = attemptsSent(staged);
    const Etag manifest_incarnation = std::visit(detail::Overload{
        [](Committed & committed) -> Etag { return std::move(committed.etag); },
        [&](Conflict & conflict) -> Etag
        {
            /// Our own bytes under our own `ManifestId` name this same body, whoever wrote them; a
            /// DIFFERENT object under an id this build minted is a ManifestId collision, fail-closed
            /// before any owner transition can name it.
            if (const auto * object = std::get_if<Object>(&conflict.seen); object && object->bytes == encoded)
                return object->etag;
            throw Exception(ErrorCodes::CORRUPTED_DATA,
                "stageManifest: part-manifest key '{}' already holds {} that is not this manifest's body "
                "-- a ManifestId collision", key, detail::renderObservation(conflict.seen));
        },
        [&](Declined &) -> Etag
        {
            throw Exception(ErrorCodes::LOGICAL_ERROR,
                "stageManifest: the part-manifest create at '{}' declined; a create has nothing to decline", key);
        },
        [&](Refused & refused) -> Etag
        {
            throwCasWriteRetryLater(fmt::format(
                "stageManifest: part-manifest PUT at '{}' definitively failed ({}); "
                "nothing was named — the caller re-stages with a fresh ManifestId", key, refused.message));
        },
        /// Unlike the ref-log lane there is nothing to wedge: this id was never named by any owner
        /// transition (`next_manifest_ordinal` is already past it, so no re-stage ever reuses the key),
        /// and a late-landing body is inert unreferenced debris for the orphan-manifest sweep.
        [&](GaveUp & gave_up) -> Etag
        {
            throwCasWriteRetryLater(fmt::format(
                "stageManifest: part-manifest PUT at '{}' {}; the caller re-stages with a fresh ManifestId",
                key, describeManifestPutGiveUp(gave_up)));
        }},
        staged);
    ProfileEvents::increment(ProfileEvents::CASManifestsWritten);
    ProfileEvents::increment(ProfileEvents::CASInlineFilesWrittenBytes, inline_total);

    /// Recorded before the row, so a dropped row cannot hide the body from writer cleanup.
    staged_manifests.push_back(id);
    EventEmitter{*store}.emitContained([&](CasEvent & e)
    {
        classifyEvent(e, CasLogEventType::ManifestWrite, CasEventStatus::Ok);
        if (put_attempts)
            e.attempts = put_attempts;
        e.namespace_ = owning_ns.string();
        e.manifest_id = manifestRefDebugString(id.ref);
        e.object_version = manifest_incarnation.render();
        e.build_id = u128ToHex(build_id);
        e.stored_bytes = encoded.size();
        fillManifestContents(e, body.entries, store->maxEventFileListEntries());
    });

    staged_manifest_leaves.emplace(id, std::move(leaves));
    return id;
}

void PartWriteTxn::precommitAdd(const RootNamespace & target_ns, const String & final_ref_name, const ManifestId & id)
{
    requireAlive();

    /// ManifestNamespaceMatches at the source: the precommit's manifest must belong to the target
    /// namespace (its key is built from id.root_namespace). A cross-namespace precommit is a bug.
    if (id.root_namespace != target_ns)
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "precommitAdd: manifest namespace '{}' != target namespace '{}'",
            id.root_namespace.string(), target_ns.string());

    /// A3 mint-tightening (ABA barrier for the relink confirm's exact-`ManifestRef` equality): an
    /// unowned `ManifestId` may enter ownership only from the transaction that freshly staged it.
    /// Evaluated HERE (synchronously, off this transaction's own private `staged_manifest_leaves` --
    /// never mutated concurrently, so no snapshot races) rather than read live inside the closure
    /// below, because it does not depend on ledger state at all. The bool is captured BY VALUE into
    /// the closure -- consistent with every other capture there -- rather than capturing `this`,
    /// which would let a closure that outlives this stack (see the capture comment below) dereference
    /// a dead transaction. Enforcement, however, is NOT done here: see the closure for why.
    const bool id_staged_by_this_txn = staged_manifest_leaves.contains(id);

    /// One `owner_transition` create-precommit op.
    /// No body HEAD: a fresh id comes only from this transaction's `stageManifest`, which returns it only
    /// after the body's create landed. A body deleted later is noticed by GC only while it folds the
    /// precommit edge, and afterwards by readers and fsck.
    /// Precommit ownership carries NO separate build token: `id.ref` (writer_epoch,
    /// build_sequence, manifest_ordinal) IS the build identity (the tuple
    /// §Transaction Log Format: "there is no second build token"). `build_ops` is invoked from inside
    /// the per-namespace flush, so it sees the table's CURRENT state including any earlier item of the
    /// same batch; when that state is not `Live` (never born, or `Removed`), it prepends
    /// `namespace_birth` in the SAME transaction (the birth transaction
    /// normally also adds the first precommit").
    ///
    /// THE INTENT IS RECORDED BEFORE THE APPEND, and that ordering is the whole point: an `Unresolved`
    /// append MAY HAVE LANDED (`CasRefLedger.cpp`, the `Unresolved` arm says so explicitly), so a
    /// `precommitAdd` that throws can still have made `id.ref` a live precommit owner. Setting the
    /// fields afterwards left that case with an object which believed it had never precommitted:
    /// `abandon` queued no removal and `cleanupStagedManifestDebrisBestEffort` -- deciding from the same
    /// unset state -- writer-DELETED the body, so a wedge that later resolved as committed installed a
    /// live precommit with no cleanup owner and no body. Same discipline, and same reason, as the ref
    /// lane's preconstructed wedge. The three fields are plain assignments of already-materialized
    /// values, so this cannot throw between the record and the append.
    /// A refusal restores what an earlier invocation of this transaction recorded, including its duty.
    RootNamespace previous_target_ns = precommit_target_ns;
    String previous_final_ref = precommit_final_ref;
    const ManifestRef previous_manifest = precommit_manifest;
    const PrecommitState previous_state = precommit_state;
    precommit_target_ns = target_ns;
    precommit_final_ref = final_ref_name;
    precommit_manifest = id.ref;
    precommit_state = PrecommitState::Uncertain;

    /// Whether the builder's last invocation appended the binding; an already committed manifest appends nothing.
    const std::shared_ptr<bool> appended = makeAuditFlag(*store);
    /// Unlike `appended`, set whether or not a sink is attached: `abandon` depends on it.
    const auto already_committed = std::make_shared<bool>(false);
    RefTxnId txn_id;
    uint32_t append_attempts = 0;
    try
    {
        txn_id = store->appendRefOps(target_ns, MutationScope::ref(final_ref_name),
            /// Capture everything the closure reads BY VALUE (the `store` handle, target namespace, ref name,
            /// and manifest id) rather than `[&]`: defense-in-depth so a closure that ever outlives this
            /// stack frame (e.g. if the append lane stranded its item) never dereferences a dead stack. The
            /// ref-lane leadership guard is the real fix; this makes the closure self-contained regardless.
            [pool = store, target_ns, final_ref_name, id, id_staged_by_this_txn, txn_build_id = build_id, appended, already_committed](
                const RefTableState & state) -> std::vector<RefOp>
            {
                if (appended)
                    *appended = false;
                *already_committed = false;
                /// Idempotent re-add: the target ref is ALREADY committed to this EXACT manifest_ref (a
                /// legitimate re-drive calling precommitAdd+promote again for content that is already
                /// live -- see `promote`'s matching no-op guard). Nothing to append: re-adding a precommit
                /// for an already-owned manifest would violate "no conflicting owner may name the same
                /// manifest", which the state machine enforces for every OTHER case.
                ///
                /// A3 mint-tightening's enforcement lives HERE, gated on this SAME live-state read, rather
                /// than unconditionally before the closure: a legitimate re-drive can be handed an id that
                /// this exact `PartWriteTxn` object never staged (e.g. a fresh build re-precommitting
                /// content a PRIOR, since-destroyed build already promoted -- `CasPromoteRepublish.
                /// PromoteSameManifestIsIdempotent`). That case is not a fresh ownership grant: the manifest
                /// is already `final_ref_name`'s live, currently-protected binding, so re-affirming it
                /// creates no new ABA surface. Checking membership-or-committed-match atomically under the
                /// SAME state read (rather than a separate pre-check against a possibly-stale resolve) is
                /// what keeps this race-free: a snapshot taken before the closure could see "already
                /// committed to id.ref" and let a later closure invocation append a fresh owner_transition
                /// after a concurrent repoint moved the ref away from id.ref in between -- exactly the
                /// re-ownership of a dropped identity this check exists to prevent.
                if (const auto it = state.getCommitted().find(final_ref_name);
                    it != state.getCommitted().end() && it->second.manifest_ref == id.ref)
                {
                    *already_committed = true;
                    return {};
                }
                if (!id_staged_by_this_txn)
                    throw Exception(ErrorCodes::LOGICAL_ERROR,
                        "precommitAdd: manifest '{}' was not staged by this transaction (build {}) and is not the current "
                        "committed manifest of ref '{}' in namespace '{}' -- refusing to re-own a foreign or previously-dropped identity",
                        manifestRefDebugString(id.ref), u128ToHex(txn_build_id), final_ref_name, target_ns.string());

                std::vector<RefOp> ops;
                if (state.getLifecycle() != RefLifecycle::Live)
                {
                    /// Reaching an empty runtime here means catalog resolution admitted a new life. A
                    /// predecessor still `Removing` was refused before recovery, so rebirth needs no
                    /// physical marker or empty-prefix proof.
                    RefOp birth;
                    birth.kind = RefOpKind::NamespaceBirth;
                    ops.push_back(birth);
                }
                RefOp add;
                add.kind = RefOpKind::OwnerTransition;
                add.new_binding = RefOwnerBinding{RefOwnerKind::Precommit, final_ref_name, id.ref};
                ops.push_back(add);
                if (appended)
                    *appended = true;
                return ops;
            },
            RootMutationOrigin::Writer, RootMutationKind::Precommit, /*skip_stale_precommit_sweep=*/false, &append_attempts);
    }
    catch (const RefAdmissionRefusedException &)
    {
        /// Refused before the lane queued the append: this invocation created no binding and owes no duty.
        precommit_target_ns = std::move(previous_target_ns);
        precommit_final_ref = std::move(previous_final_ref);
        precommit_manifest = previous_manifest;
        precommit_state = previous_state;
        throw;
    }

    /// The append returned: the precommit binding is durably this build's, so the duty settles from
    /// `Uncertain` to `Durable` and `ensureBlobPresent`'s materialization gate opens.
    precommit_state = PrecommitState::Durable;
    precommit_binding_not_appended = *already_committed;

    if (!appended || !*appended)
        return;
    EventEmitter{*store}.emitContained([&](CasEvent & e)
    {
        classifyEvent(e, CasLogEventType::PrecommitAdd, CasEventStatus::Ok);
        if (append_attempts)
            e.attempts = append_attempts;
        e.namespace_ = target_ns.string();
        e.ref_name = final_ref_name;
        e.manifest_id = manifestRefDebugString(id.ref);
        e.build_id = u128ToHex(build_id);
        e.ref_log_id = renderRefTxnId(txn_id);
    });
}

bool PartWriteTxn::promote(const RootNamespace & target_ns, const String & final_ref_name, UInt128 promote_build_id, const ManifestId & id,
    PublishPolicy policy)
{
    requireAlive();
    if (id.root_namespace != target_ns)
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "promote: manifest namespace '{}' != target namespace '{}'",
            id.root_namespace.string(), target_ns.string());
    if (promote_before_append_hook_for_test)
        promote_before_append_hook_for_test();

    /// Blob readiness is checked inside the append closure below, after owner liveness. It consumes
    /// only this build's explicit dependency proofs and performs no backend copy-forward.

    /// The intended-repoint operation is an atomic composition of `WDropRef` and `WPromote`: the
    /// manifest the ref currently commits,
    /// when this promote is retiring it via an intended repoint (`PublishPolicy::replaceIfCurrent`) rather than the
    /// ordinary first-time-commit path. Set inside the closure below; read after it returns to decide
    /// whether the `RefRepoint` audit event fires.
    std::optional<ManifestRef> repoint_old;
    /// `created`: whether `final_ref_name` has NO committed row as of THIS builder's read of `state`
    /// -- set as the very first statement of the closure (before any other branch), so it is correct
    /// on every path: idempotent re-promote no-op (a committed row for `id.ref` already existed ->
    /// false), an intended repoint (a committed row for a DIFFERENT manifest already existed -> false),
    /// or a genuine first-time bind (no committed row -> true). Same in-closure-output pattern as
    /// `repoint_old` immediately below; read by the caller only after `appendRefOps` returns.
    bool created = false;
    /// Outputs of the builder's last invocation: whether it appended anything, and the trusted leaves it
    /// passed. Their rows are written only once the append returns.
    bool appended = false;
    std::vector<std::pair<BlobRef, uint64_t>> trusted_leaves;
    /// Counted by the caller: the builder may run on another query's thread, the ref lane's leader.
    uint64_t trusted_blobs = 0;
    uint64_t trusted_bytes = 0;
    const auto staged_it = staged_manifest_leaves.find(id);
    std::shared_ptr<const std::vector<BlobRef>> staged_leaves
        = staged_it == staged_manifest_leaves.end() ? nullptr : staged_it->second;
    /// Recorded BEFORE the append for the same reason `precommitAdd` records its intent before its own:
    /// the append is the point past which failure stops being proof of the negative. Everything above
    /// this line is validation that rejects without publishing anything, so a throw there leaves
    /// `NotAttempted` -- and a caller may safely conclude the ref was not committed. From here on it
    /// may not.
    commit_state = CommitState::Uncertain;
    destination_occupied = false;
    uint32_t append_attempts = 0;
    const RefTxnId txn_id = store->appendRefOps(target_ns, MutationScope::ref(final_ref_name),
        /// Capture the closure's INPUTS by value (ref name, manifest id, promote build id, repoint flag,
        /// staged leaves) rather than `[&]`, as defense-in-depth against a closure outliving this stack.
        /// Unlike `precommitAdd`, this closure cannot be made fully self-contained: `dependencyProof` reads
        /// this build's `deps` member (so it must keep `this`), and `repoint_old`/`created` are OUTPUTS
        /// read after the call returns (so they stay references). The ref-lane leadership guard is the real
        /// fix; the residual by-reference state is safe because the guard guarantees the closure is never
        /// invoked after this frame unwinds.
        [this, target_ns, final_ref_name, id, promote_build_id, policy, staged_leaves, &repoint_old, &created, &appended, &trusted_leaves, &trusted_blobs, &trusted_bytes]
        (const RefTableState & state) -> std::vector<RefOp>
        {
            appended = false;
            trusted_leaves.clear();
            trusted_blobs = 0;
            trusted_bytes = 0;
            created = !state.getCommitted().contains(final_ref_name);
            destination_occupied = false;

            /// Idempotent re-promote: the target ref is ALREADY committed to this EXACT manifest_ref --
            /// a legitimate re-drive (a crash/retry between a prior promote and its caller's own
            /// follow-up, or a direct repeat call) that must complete as a no-op, not require a live
            /// precommit that a first successful call already consumed. Mirrors precommitAdd's matching
            /// guard; the DIFFERENT-manifest case below remains the BUG-1a fail-closed leak guard.
            if (const auto it = state.getCommitted().find(final_ref_name);
                it != state.getCommitted().end() && it->second.manifest_ref == id.ref)
                return {};

            /// The rule of `precommitAdd`, here because the leaves of a foreign id are unknown: without it a
            /// foreign id whose precommit is live would commit with no leaf checked.
            if (!staged_leaves)
                throw Exception(ErrorCodes::LOGICAL_ERROR,
                    "promote: manifest '{}' was not staged by this transaction (build {}) and is not the current committed "
                    "manifest of ref '{}' in namespace '{}'",
                    manifestRefDebugString(id.ref), u128ToHex(build_id), final_ref_name, target_ns.string());

            if (policy.expected)
            {
                const auto cur = state.getCommitted().find(final_ref_name);
                if (cur == state.getCommitted().end() || !(cur->second.manifest_ref == *policy.expected))
                    throwCasOwnershipConflict("promote: committed ref '{}' no longer names the manifest this repoint read ({}); it was moved, "
                        "dropped or repointed concurrently — re-resolve the part before retrying",
                        final_ref_name, manifestRefDebugString(*policy.expected));
            }

            if (policy.protecting_precommit && !state.getPrecommits().contains({final_ref_name, *policy.protecting_precommit}))
                throwCasWriteRetryLater(fmt::format(
                    "promote: the precommit {} that protects the blobs uploaded for ref '{}' was removed before the "
                    "repoint (e.g. by the stale-precommit sweep after a self-remount) — failing closed; the rewrite must restart",
                    manifestRefDebugString(*policy.protecting_precommit), final_ref_name));

            /// NO writer-side view refresh here:
            /// Gate A): promote-time view freshness is not load-bearing — `Materialized` leaves are
            /// edge-protected (EDGE-BEFORE-OBSERVE), while `TrustedManifest` relies on the live source edge.

            /// The `WPromote` owner guard (`owner[m] = bld`): a promote is a PURE owner MOVE that emits
            /// NO blob delta (Δ=0) — it restores no blob in-degree. It is therefore only sound when the
            /// precommit is STILL the live owner of the ref: if an abandon or GC reclaim already appended
            /// a removal of the precommit binding, the blobs' in-degree was already decremented and a Δ=0
            /// move would re-publish a committed ref over to-be-deleted blobs ⇒ a dangling committed
            /// manifest (INV_NO_DANGLE). `RefTableState::getPrecommits` materializes live ownership directly:
            /// `id.ref` alone identifies the build (there is no second
            /// build token"), so an exact-binding lookup answers the same question directly.
            if (!state.getPrecommits().contains({final_ref_name, id.ref}))
                throwCasWriteRetryLater(fmt::format(
                    "promote: precommit owner binding for ref '{}' (build {}) was removed (abandon or GC "
                    "reclaim) and is no longer the live owner — failing closed; the build must restart "
                    "(WPromote owner==bld)",
                    final_ref_name, u128ToHex(promote_build_id)));

            /// Blob-leaf revalidation. `Materialized` leaves are
            /// edge-protected — EDGE-BEFORE-OBSERVE: the precommit closure was durable BEFORE putBlob
            /// observed them, so a condemnation in the putBlob→promote window cannot delete the body (the next fold
            /// sees the edge, d >= 1, spared), and putBlob's gate already validated them against the installed
            /// view under that edge. They are not re-checked here. `TrustedManifest` records a
            /// committed-source adoption. There is no per-file probe on this path: that leaf is trusted via the
            /// durable manifest edge (the live source pins the blob, in-degree >= 1, not condemnable) and this
            /// build's precommit edge is durable — matching the relink trust model (ordinary
            /// ReplicatedMergeTree interserver trust). A genuinely-absent adopted blob is an invariant
            /// violation caught by fsck, not here.
            for (const BlobRef & leaf : *staged_leaves)
            {
                const auto proof = dependencyProof(leaf);
                if (!proof)
                    throw Exception(ErrorCodes::LOGICAL_ERROR,
                        "promote: blob leaf {} has no dependency proof at commit — a pending upload "
                        "never completed; failing closed",
                        store->layout().blobKey(leaf));

                switch (*proof)
                {
                    case BlobDependencyProof::Materialized:
                        continue;   /// edge-protected; putBlob validated under the durable edge
                    case BlobDependencyProof::TrustedManifest:
                        /// §4 manifest-trust: a `TrustedManifest` leaf is trusted — no HEAD, no
                        /// copy-forward; the durable manifest edge is the liveness evidence. EDGE-BEFORE-TRUST: this
                        /// build's precommit edge was durably appended (`precommitAdd`, the `Precommit`
                        /// `OwnerTransition` above) BEFORE we get here, and the owner-liveness check at the top of this
                        /// closure ("WPromote owner==bld") already re-proved it is the LIVE owner — so the dst manifest
                        /// is a live precommit owner input and GC's fold pins every blob it names at in-degree >= 1
                        /// (the barrier-activated create-precommit +1). GC is the sole deleter and respects
                        /// in-degree, so a trusted-promote leaf cannot have been condemned/deleted. That needs the caller
                        /// of `adoptEvidence` to keep the source reference live until this precommit is durable; a source
                        /// edge removed first could let a round delete the leaf before this edge exists. The backstop for
                        /// the (production-unreachable) genuinely-absent case is fsck's reachable-but-absent scan
                        /// (`CasFsck.cpp`, `++report.dangling`), not this gate.
                        ++trusted_blobs;
                        trusted_bytes += deps.at(leaf).size;
                        if (store->hasEventSink())
                            trusted_leaves.emplace_back(leaf, deps.at(leaf).size);
                        continue;
                }

                throw Exception(ErrorCodes::LOGICAL_ERROR,
                    "promote: blob leaf {} has an unnamed dependency proof at commit; failing closed",
                    store->layout().blobKey(leaf));
            }

            /// Refuse to overwrite a live committed ref that names a DIFFERENT manifest: that would orphan the
            /// old manifest (its owner-removal `-1` is never emitted). `PublishPolicy::create` keeps the
            /// model's `RefFreeFor` guard (`WPromote` requires it); `replaceIfCurrent` opts into an intended
            /// repoint (a standalone write/remove on an already-committed part), modeled as the
            /// `WDropRef`+`WPromote` composition. A re-promote of the SAME manifest_ref is idempotent and allowed
            /// regardless (the state machine's own promote precondition below would reject it as "precommit
            /// absent" anyway once idempotent republish skips this call — see `republishRef`). The refusal is
            /// write-retry-later, not LOGICAL_ERROR: a conflicting durable state the caller handles, never a
            /// must-not-happen invariant.
            if (const auto it = state.getCommitted().find(final_ref_name);
                it != state.getCommitted().end() && !(it->second.manifest_ref == id.ref))
            {
                if (!policy.expected)
                {
                    destination_occupied = true;
                    throwCasWriteRetryLater(fmt::format(
                        "promote: ref '{}' already names a different committed manifest — refusing to overwrite "
                        "(unique-ref invariant; an intended repoint goes through repointRef)", final_ref_name));
                }
                repoint_old = it->second.manifest_ref;
            }

            /// Promotion is a PURE OWNER MOVE: the SAME manifest_ref T moves from
            /// precommit to committed in one atomic transaction, together with the SetPublishedAt op
            /// that stamps `published_at_ms` (the initial stamp arrives via a separate set_published_at
            /// op, in the same transaction or a later one -- here, the same one). It emits NO blob
            /// deltas; the activating `+1` came from GC's barrier-activation of the create-precommit op.
            std::vector<RefOp> ops;
            /// An intended repoint additionally retires the OLD committed
            /// binding in this SAME ref-log record -- a separate OwnerTransition (old=Committed(repoint_old),
            /// new=absent), since one RefOwnerBinding cannot carry both the retired-committed and the
            /// promoted-precommit manifests at once (CasRefLogCodec.h). Together with the transition op
            /// below, this record atomically composes two verified model shapes -- this removal is `WDropRef`'s
            /// and the transition is `WPromote`'s; `applyRefLogTxn`'s whole-record scratch apply makes the
            /// composition a sound refinement (no intra-record intermediate state is observable;
            /// corrected note). NOT `WRepoint` -- that action requires an unowned destination, while this
            /// trigger always promotes a live precommit. Ref still moves directly
            /// from the old manifest to the new one. Mirrors `publishCommittedTransition`'s old-removal
            /// shape (cas_test_helpers.h) minus the add-precommit step, which already landed earlier as
            /// this build's own `precommitAdd`.
            if (repoint_old)
            {
                RefOp old_removal;
                old_removal.kind = RefOpKind::OwnerTransition;
                old_removal.old_binding = RefOwnerBinding{RefOwnerKind::Committed, final_ref_name, *repoint_old};
                ops.push_back(old_removal);
            }
            RefOp transition;
            transition.kind = RefOpKind::OwnerTransition;
            transition.old_binding = RefOwnerBinding{RefOwnerKind::Precommit, final_ref_name, id.ref};
            transition.new_binding = RefOwnerBinding{RefOwnerKind::Committed, final_ref_name, id.ref};
            ops.push_back(transition);

            ops.push_back(makeSetPublishedAtOp(final_ref_name, id.ref, Cas::nowMs()));
            appended = true;
            return ops;
        },
        RootMutationOrigin::Writer, RootMutationKind::Promote, /*skip_stale_precommit_sweep=*/false, &append_attempts);

    commit_state = CommitState::Durable;
    /// The owed terminal operation is discharged. `Settled`, not `NotAttempted`: the manifest body now
    /// belongs to a committed ref, so it stays out of `cleanupStagedManifestDebrisBestEffort`'s reach.
    precommit_state = PrecommitState::Settled;
    store->retireBuildSeq(build_seq);
    if (!appended)
        return created;
    ProfileEvents::increment(ProfileEvents::CASBlobsReused, trusted_blobs);
    ProfileEvents::increment(ProfileEvents::CASBlobsReusedBytes, trusted_bytes);
    try
    {
        for (const auto & [leaf, payload_bytes] : trusted_leaves)
            EventEmitter{*store}.emit([&](CasEvent & e)
            {
                classifyEvent(e, CasLogEventType::BlobReuse, CasEventStatus::Ok, CasReasonCode::BlobReferencedByManifest);
                e.blob_hash = blobIdOf(leaf);
                e.payload_bytes = payload_bytes;
                e.build_id = u128ToHex(promote_build_id);
            });
    }
    catch (...)
    {
        logCurrentExceptionNoThrow("CasPartWriteTxn", "CAS event emission after durable promote");
    }
    try
    {
        EventEmitter{*store}.emit([&](CasEvent & e)
        {
            classifyEvent(e, CasLogEventType::RefPublish, CasEventStatus::Ok);
            if (append_attempts)
                e.attempts = append_attempts;
            e.namespace_ = target_ns.string();
            e.ref_name = final_ref_name;
            e.manifest_id = manifestRefDebugString(id.ref);
            e.build_id = u128ToHex(promote_build_id);
            e.ref_log_id = renderRefTxnId(txn_id);
        });
    }
    catch (...)
    {
        logCurrentExceptionNoThrow("CasPartWriteTxn", "CAS event emission after durable promote");
    }

    /// The low-level audit event for an intended repoint, whichever caller opted into a replacing `PublishPolicy`.
    if (repoint_old)
    {
        try
        {
            EventEmitter{*store}.emit([&](CasEvent & e)
            {
                classifyEvent(e, CasLogEventType::RefRepoint, CasEventStatus::Ok);
                if (append_attempts)
                    e.attempts = append_attempts;
                e.namespace_ = target_ns.string();
                e.ref_name = final_ref_name;
                e.manifest_id = manifestRefDebugString(id.ref);
                e.old_manifest_id = manifestRefDebugString(*repoint_old);
                e.build_id = u128ToHex(promote_build_id);
                e.ref_log_id = renderRefTxnId(txn_id);
            });
        }
        catch (...)
        {
            logCurrentExceptionNoThrow("CasPartWriteTxn", "CAS event emission after durable promote");
        }
    }
    return created;
}

void PartWriteTxn::abandon()
{
    if (cancelled.load(std::memory_order_acquire))
    {
        /// `dropNamespace` cancelled this build once its removal transaction became durable: that same
        /// transaction already removed EVERY precommit binding for the (now Removed) namespace, so
        /// re-appending a precommit removal here is redundant AND impossible (`owner_transition` on a
        /// non-Live namespace is rejected by the state machine -- and `requireAlive` would throw first
        /// anyway). Do ONLY the best-effort staged-debris cleanup + seq retire (both idempotent, both on
        /// this build's OWN thread); leave the precommit body, if any, for GC's
        /// delete-after-sealed-decrements exactly as the normal path does.
        alive = false;
        precommit_state = PrecommitState::Settled;
        store->retireBuildSeq(build_seq);
        cleanupStagedManifestDebrisBestEffort();
        /// Audit emission is best-effort: a throwing sink (e.g. a bad_alloc growing the system-log
        /// queue, or a Context/log-shutdown edge) must never turn the already-durable cleanup above
        /// into a reported failure. Mirrors `promote`'s post-durable emit guard.
        try
        {
            EventEmitter{*store}.emit([&](CasEvent & e)
            {
                classifyEvent(e, CasLogEventType::BuildAbort, CasEventStatus::Ok, CasReasonCode::NamespaceRemoved);
                e.build_id = u128ToHex(build_id);
                if (info.intended_namespace)
                    e.namespace_ = info.intended_namespace->string();
            });
        }
        catch (...)
        {
            logCurrentExceptionNoThrow("CasPartWriteTxn", "CAS event emission after durable abandon");
        }
        return;
    }

    requireAlive();

    /// BUG 2 / TLA+ `WAbandonPrecommit`: if this build made a manifest a LIVE precommit owner input
    /// (`precommitAdd` ran), abandoning it must NOT writer-delete that body. Instead append an exact
    /// precommit-removal ref-log transaction, mirroring EXACTLY the removal
    /// shape `Pool::dropRef` and the fenced-successor stale-precommit sweep use (an old_binding naming
    /// the exact precommit, no new_binding). GC then folds the `-1` blob decrements and deletes the
    /// body only after they are sealed (delete-after-sealed-decrements). Deleting a live precommit body
    /// here would strand GC's fold barrier (live precommit, missing body → clamp forever) or lose the
    /// activating `+1`. This is the correctness-bearing step of abandon, so it runs through
    /// `appendRefOps` (the reliable append lane), not best-effort. It precedes the best-effort debris
    /// deletion below so a partial cleanup can never leave the precommit binding live without its
    /// body's GC release queued.
    ///
    /// `Uncertain` is treated EXACTLY as `Durable` here, and that is the point of the state existing: a
    /// precommit that may be live owes the same removal a precommit that is live owes. The one
    /// difference is the closure's tolerance below.
    if (precommit_state == PrecommitState::Uncertain || precommit_state == PrecommitState::Durable)
    {
        /// A removal whose `old_binding` names an ABSENT precommit is rejected by the state machine
        /// (`RefTableState::applyOwnerTransition`, `RemovePrecommit`: "exact precommit binding to remove
        /// is absent") -- so the removal is NOT unconditionally idempotent, and an `Uncertain` append
        /// that in fact never landed would make every `abandon` of this build fail forever, destructor
        /// retries included. Under `Uncertain` the closure therefore reads the CURRENT table state and
        /// emits NO op when the binding is not there: same read, same flush, no race. Under `Durable`
        /// the binding is known to have been appended. If this object has attempted neither a promote
        /// nor a removal, an absent binding is a genuine anomaly and the strict form is kept. After
        /// either attempt the append may have landed and consumed the binding, so absence is expected.
        /// An idempotent precommit appended no binding, so its absence is expected too.
        const bool tolerate_absent = precommit_state == PrecommitState::Uncertain
            || commit_state == CommitState::Uncertain
            || precommit_removal_attempted
            || precommit_binding_not_appended;
        const bool previous_removal_attempted = precommit_removal_attempted;
        /// Whether the builder's last invocation appended the removal.
        const std::shared_ptr<bool> removed = makeAuditFlag(*store);
        /// Whether the last invocation found the binding absent where absence is an anomaly. Such a removal
        /// is rejected before any request, so it must not make a retry tolerant.
        const auto strict_absent = std::make_shared<bool>(false);
        RefTxnId txn_id;
        uint32_t append_attempts = 0;
        /// By-value capture of the values the closure reads (ref name, manifest and the tolerance
        /// flag) rather than `[&]`: defense-in-depth so the closure is self-contained if it ever
        /// outlives this stack.
        MutationScope scope = MutationScope::ref(precommit_final_ref);
        std::function<std::vector<RefOp>(const RefTableState &)> build_ops =
            [ref_name = precommit_final_ref, manifest = precommit_manifest, tolerate_absent, removed, strict_absent]
            (const RefTableState & state) -> std::vector<RefOp>
            {
                if (removed)
                    *removed = false;
                const bool absent = !state.getPrecommits().contains({ref_name, manifest});
                *strict_absent = absent && !tolerate_absent;
                if (tolerate_absent && absent)
                    return {};
                RefOp op;
                op.kind = RefOpKind::OwnerTransition;
                op.old_binding = RefOwnerBinding{RefOwnerKind::Precommit, ref_name, manifest};
                if (removed)
                    *removed = true;
                return {op};
            };
        /// After every allocation above: a throw from them must not mark a removal that was never submitted.
        precommit_removal_attempted = true;
        try
        {
            txn_id = store->appendRefOps(precommit_target_ns, std::move(scope), std::move(build_ops),
                RootMutationOrigin::Writer, RootMutationKind::Abandon, /*skip_stale_precommit_sweep=*/false, &append_attempts);
        }
        catch (const RefAdmissionRefusedException &)
        {
            precommit_removal_attempted = previous_removal_attempted;
            throw;
        }
        catch (...)
        {
            if (*strict_absent)
                precommit_removal_attempted = previous_removal_attempted;
            throw;
        }
        precommit_state = PrecommitState::Settled;

        try
        {
            if (removed)
            {
                EventEmitter{*store}.emit([&](CasEvent & e)
                {
                    if (*removed)
                    {
                        classifyEvent(e, CasLogEventType::PrecommitRemove, CasEventStatus::Ok);
                        if (append_attempts)
                            e.attempts = append_attempts;
                        e.ref_log_id = renderRefTxnId(txn_id);
                    }
                    else
                        classifyEvent(e, CasLogEventType::PrecommitRemove, CasEventStatus::Skipped, CasReasonCode::ObjectAbsent);
                    e.namespace_ = precommit_target_ns.string();
                    e.ref_name = precommit_final_ref;
                    e.manifest_id = manifestRefDebugString(precommit_manifest);
                    e.writer_epoch = precommit_manifest.writer_epoch;
                    e.build_id = u128ToHex(build_id);
                });
            }
        }
        catch (...)
        {
            logCurrentExceptionNoThrow("CasPartWriteTxn", "CAS event emission after durable abandon");
        }
    }

    /// `alive` flips to false only AFTER the correctness-bearing precommit removal above is durable: if
    /// `appendRefOps` threw, `alive` stays true and `precommit_state` keeps owing the removal, so a
    /// caller that catches the failure can retry `abandon` on this same object. A retry after a
    /// removal that landed with an unknown outcome finds the binding absent and is a no-op.
    alive = false;

    /// No longer in-flight: retire the seq so the per-server active-build floor (`min_active_build_sequence`) can advance
    /// (idempotent). This runs AFTER the precommit removal above (mirrors `PartWriteTxn::promote`, which retires
    /// after its commit) so the build stays active until its precommit binding's removal is durable:
    /// retiring first would advance `min_active_build_sequence` past a build whose precommit binding is still live in the
    /// ref log, letting a freshness-window consumer judge the manifest build-dead while an un-removed
    /// precommit still names it. Ordering removal-before-retire keeps that happens-before clean.
    store->retireBuildSeq(build_seq);

    cleanupStagedManifestDebrisBestEffort();

    /// The build was abandoned; its uploads become GC-reclaimable debris. Best-effort audit emission:
    /// the durable work (precommit removal + seq retire) is already done, so a throwing sink must not
    /// propagate a failure out of a successful abandon.
    try
    {
        EventEmitter{*store}.emit([&](CasEvent & e)
        {
            classifyEvent(e, CasLogEventType::BuildAbort, CasEventStatus::Ok);
            e.build_id = u128ToHex(build_id);
        });
    }
    catch (...)
    {
        logCurrentExceptionNoThrow("CasPartWriteTxn", "CAS event emission after durable abandon");
    }
}

void PartWriteTxn::cleanupStagedManifestDebrisBestEffort()
{
    /// Best-effort writer cleanup of THIS build's pre-precommit/staged `_manifests` debris. The common case
    /// is writer cleanup; a missed object is benign — the namespace-scoped orphan sweep reclaims it. Exact-incarnation
    /// delete only; never throws. SKIP the manifest that became a live precommit owner: its body is a live precommit input
    /// whose deletion is GC's job after the sealed decrement (never writer-delete it).
    ///
    /// "Became a live precommit owner" is decided from the ATTEMPT, not from a confirmed append: any
    /// state other than `NotAttempted` -- including `Uncertain`, where the precommit may or may not
    /// exist -- protects the body. Deleting it under uncertainty is the unrecoverable direction (a
    /// precommit that turns out to be live and whose body is gone clamps GC's fold barrier forever),
    /// while keeping it is not: an unreferenced body is ordinary orphan-sweep debris.
    const bool precommit_attempted = precommit_state != PrecommitState::NotAttempted;
    CasOperation op = store->mountRequests().admit();
    for (const ManifestId & id : staged_manifests)
    {
        if (precommit_attempted && id.ref == precommit_manifest && id.root_namespace == precommit_target_ns)
            continue;   /// the (possibly) live precommit body — left for GC (delete-after-sealed-decrements)
        try
        {
            const String key = store->layout().manifestKey(id);
            if (const auto observed = op.head(key, Retry::standard()))
                op.remove(key, observed->etag, Retry::standard());
        }
        catch (...) // NOLINT(bugprone-empty-catch)
        {
            /// Best-effort cleanup: the GC backstop sweep is the durable guarantee.
        }
    }
}

void PartWriteTxn::cancelForNamespaceRemoval(const RootNamespace & removed_ns)
{
    /// Only cancel a build that actually targets the removed namespace. `manifestNamespace` reads only
    /// the immutable `info` set at construction, so this is safe to call from `dropNamespace`'s thread
    /// while the build's own thread runs. A build whose owning namespace cannot be determined (a
    /// malformed diagnostic-only PartWriteInfo) is left alone — the append lane still fails closed on any op
    /// it later attempts against the now-Removed namespace.
    std::optional<RootNamespace> mine;
    try
    {
        mine = manifestNamespace();
    }
    catch (...)
    {
        return;
    }
    if (mine != removed_ns)
        return;
    cancelled.store(true, std::memory_order_release);
}

}
