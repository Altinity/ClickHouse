#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasTypes.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasPartManifestFormat.h>
#include <Common/IThrottler.h>
#include <Common/Logger.h>
#include <Core/LogsLevel.h>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace DB { class WriteBuffer; }

namespace DB::Cas
{

/// Level at which a failed blob publication is logged: only a repeated failure (`attempt` counts from 0) is a warning.
LogsLevel publicationFailureLogLevel(int attempt);

inline constexpr uint64_t kMaxManifestInlineEntryBytes = 1ULL << 20;  /// 1 MiB
inline constexpr uint64_t kMaxManifestInlineBytesTotal = 16ULL << 20; /// 16 MiB

/// Re-readable source for one content-addressed blob upload.
///
/// `open` returns a fresh reader over exactly `size` logical bytes and may be called more than once.
/// `server_side_copy_from` names an already-verified complete staged object that may be copied verbatim
/// only on this logical source's first publication after an absent observation. Every copy and move of
/// the source shares `publication_attempted`, so ambiguity or fan-out wrapping cannot re-enable that
/// staged envelope. Sources built separately over one staging object must share one flag too.
/// Later publications use `open` to stream the same payload under a new envelope.
struct BlobSource
{
    uint64_t size = 0;
    std::function<std::unique_ptr<ReadBuffer>()> open;   /// yields exactly `size` bytes, from the start
    std::optional<String> server_side_copy_from;
    std::shared_ptr<std::atomic<bool>> publication_attempted
        = std::make_shared<std::atomic<bool>>(false);
    /// The bandwidth limit of the writer that produced the bytes; null for none.
    ThrottlerPtr remote_throttler;

    /// Atomically consume the logical source's first-publication privilege -- the verbatim staged copy
    /// is available to exactly one physical publication of this source, whichever one gets here first.
    /// A fenced-out writer may spend it before the engine refuses its publication; the only effect is
    /// that a later publication streams instead of copying.
    bool beginPublication() const
    {
        return !publication_attempted->exchange(true, std::memory_order_acq_rel);
    }

    /// Build a re-readable source backed by an owned string; intended for small payloads and tests.
    static BlobSource fromString(String bytes);
};

/// putBlob's return value: the `BlobRef` it was addressed by (the write mint's algo + digest pair)
/// plus the admitted logical size.
struct PutBlobResult
{
    BlobRef ref;
    uint64_t size = 0;
};

/// The complete proof vocabulary accepted by writer promotion. Backend incarnation tokens remain
/// backend/metadata evidence; writer readiness records only why a blob dependency is safe to publish.
enum class BlobDependencyProof : uint8_t
{
    Materialized,       /// publication or observation proved a physical blob is present
    TrustedManifest,    /// a committed source manifest supplies durable liveness evidence
};

/// One blob dependency this build contributes — exactly the record `putBlob` folds into `deps`.
/// CAS-owned public value type so a transaction-detached upload can return its complete dependency
/// effect instead of folding it as a side effect.
struct BlobDepRecord
{
    BlobDepRecord(ObjectKind kind_, BlobDependencyProof proof_, uint64_t size_)
        : kind(kind_), proof(proof_), size(size_)
    {
    }

    ObjectKind kind;
    BlobDependencyProof proof;
    uint64_t size;

    bool operator==(const BlobDepRecord &) const = default;
};

enum class BlobMaterializationAction : uint8_t
{
    Observed,
    Published,
};

enum class BlobPublicationReason : uint8_t
{
    Absent,
    IntentPresent,    /// the body's incarnation has a deletion intent
    TokenRejected,    /// the body's token names no incarnation, so it cannot be adopted
};

enum class BlobPublicationTransport : uint8_t
{
    Streaming,
    ServerSideCopy,
};

/// Counts a failed blob publication attempt and logs it to `log` at `publicationFailureLogLevel`. The log is
/// rate-limited per logger name.
void recordFailedPublicationAttempt(
    const LoggerPtr & log, const String & key, BlobPublicationTransport transport, int attempt, int max_attempts,
    const String & error);

/// Independent decision and transport dimensions for one completed materialization.
struct BlobUploadDiagnostics
{
    BlobMaterializationAction action = BlobMaterializationAction::Observed;
    std::optional<BlobPublicationReason> reason;
    std::optional<BlobPublicationTransport> transport;
};

/// Public, CAS-owned input to `uploadBlobDetached`; the transaction's private dep representation is not
/// exposed. `source` mirrors `putBlob`'s re-readable `BlobSource` (local streaming / S3 staging copy).
/// `declared_size` is the value the fan-out layer groups and conflict-checks on; it mirrors
/// `source.size`, which stays the authority for the per-attempt streaming byte check.
struct BlobUploadRequest
{
    BlobRef ref;
    BlobSource source;
    uint64_t declared_size = 0;
};

/// Complete result of one detached upload: the addressed ref, the COMPLETE dep effect the upload
/// contributes (no side channel), and orthogonal materialization diagnostics.
struct BlobUploadResult
{
    BlobRef ref;
    BlobDepRecord dep;
    BlobUploadDiagnostics diagnostics;
};

/// Hash `payload` with `algo` using the same convention as the streaming blob writer and return the complete
/// `BlobRef` identity. The algorithm travels with the digest; callers must not reconstruct a blob identity from
/// a bare digest or from an independently supplied digest width.
BlobRef poolContentHash(BlobHashAlgo algo, std::string_view payload);

/// The outcome clause of a `stageManifest` give-up: whether the body may have landed, and why.
String describeManifestPutGiveUp(const GaveUp & gave_up);

/// Coordinates one part write from manifest staging through blob admission and ref publication. The transaction
/// owns the in-memory dependency set and the identities of manifests staged by this build; `Pool` owns the
/// durable object store and ref-log operations. A transaction is normally used by one writer thread, while
/// `cancelForNamespaceRemoval` may set its cancellation flag from the namespace-removal thread.
///
/// The durable write order is `stageManifest` → `precommitAdd` → `putBlob` → `promote`. The precommit edge
/// must be durable before any existing blob incarnation is adopted, because the edge is what protects that
/// incarnation from GC while this build is in flight. `promote` then moves the same manifest owner binding
/// atomically from precommit to committed. A failed or abandoned transaction never resumes after a process
/// restart; its precommit is removed by the live owner or a fenced successor, and GC reclaims the resulting
/// debris only after the corresponding ref-log decrements are durable.
class PartWriteTxn
{
public:
    /// Start a build and emit its durable in-flight-build attribution. The identity arguments identify the
    /// build for ownership and GC fencing; `info_` is retained as immutable build context.
    PartWriteTxn(PoolPtr store_, UInt128 build_id_,
          uint64_t build_seq_, uint64_t epoch_, PartWriteInfo info_);

    /// Retire this build's sequence so the pool's active-build watermark can advance. This is idempotent when
    /// `promote` or `abandon` already retired the sequence, and also covers destruction during unwinding.
    ~PartWriteTxn();

    /// Every publication attempt selected by the mandatory blob `HEAD` mints a fresh random
    /// `incarnation_tag`, except the one permitted first-plus-absent verbatim staged copy.
    /// Ordering: `putBlob` is always called after `precommitAdd` (the wiring order is
    /// `stageManifest` → `precommitAdd` → `putBlob` → `promote`). Both observation and publication
    /// require the build's durable precommit closure.
    PutBlobResult putBlob(const BlobRef & ref, BlobSource source);

    /// Transaction-DETACHED upload primitive (spec §1). Runs the SAME durable, ordering-sensitive pool
    /// effects `putBlob` runs — mandatory blob `HEAD`, safe observation or unconditional publication,
    /// freshness-meta `Clean` reconciliation, event emission, and ProfileEvents — but folds NOTHING into `build`
    /// (`deps`), returning the complete dep effect plus orthogonal diagnostics as a value instead. It is therefore
    /// safe to run off the owning writer thread while `PartWriteTxn` stays single-writer for `build`.
    /// `putBlob` = this primitive + a single-result `deps` fold on the calling thread.
    BlobUploadResult uploadBlobDetached(const BlobUploadRequest & req) const;

    /// Applies a fan-out's `uploadBlobDetached` results into `deps` on the CALLING thread, after the
    /// fan-out's join -- so this is an owning-writer-thread API exactly like `putBlob`, and MUST NOT be
    /// called from a pool task. Merge failure must not leave a partially merged build (spec §1): every
    /// result is prevalidated FIRST for duplicate-grouping consistency (two results for the same
    /// `BlobRef` must carry an identical dep record; a conflict -- most
    /// commonly a conflicting size -- means the fan-out's one-task-per-unique-ref invariant was
    /// violated) -- BEFORE any result is applied. Application then runs against a COPY of `deps` (a
    /// "build"), so a mid-application exception (including one raised by `setAdoptionHookForTest`'s hook, or
    /// a `bad_alloc` from map-node allocation) never touches the live `deps`; the copy is committed by a
    /// single no-throw `swap` only after every result has applied. The build is therefore either fully
    /// merged or byte-for-byte untouched -- never partially merged.
    void mergeBlobUploadResults(std::span<const BlobUploadResult> results);

    /// Test-only fault-injection seam (inert in production), run before results are adopted into `deps`
    /// with the count prepared so far (1-based): in `mergeBlobUploadResults` after each result has applied
    /// to the merge copy, and in `putBlob` once after the upload. A hook that throws mid-merge aborts
    /// `mergeBlobUploadResults` before its final swap, so the live `deps` stays untouched -- the seam
    /// exists to prove that all-or-nothing property at every application point.
    void setAdoptionHookForTest(std::function<void(size_t prepared)> hook) { adoption_hook_for_test = std::move(hook); }

    /// Test-only: runs in `promote` after its liveness checks and before its append. Set before `promote`.
    void setPromoteBeforeAppendHookForTest(std::function<void()> hook) { promote_before_append_hook_for_test = std::move(hook); }

    /// Test-only: the ordinal the next `stageManifest` takes. Only move it forward: a reused ordinal reuses a manifest key.
    void setNextManifestOrdinalForTest(uint32_t ordinal) { next_manifest_ordinal = ordinal; }

    /// Test-only DEEP snapshot of this build's recorded deps, keyed by `BlobRef`. A plain copy of the
    /// private `deps` map -- lets a test assert the whole build is byte-for-byte untouched after a
    /// rejected or aborted merge, rather than probing one ref at a time via `dependencyProof`.
    std::map<BlobRef, BlobDepRecord> depsSnapshotForTest() const { return deps; }

    /// Return this build's readiness proof for `ref`, or `std::nullopt` when publication/adoption has
    /// not established one. Production promotion and tests use this same fail-closed query.
    std::optional<BlobDependencyProof> dependencyProof(const BlobRef & ref) const;

    /// Record `TrustedManifest` directly from a `ManifestEntry` — no HEAD or backend call. Inline
    /// entries record nothing. The caller keeps the source reference live until this build's precommit
    /// is durable.
    void adoptEvidence(const ManifestEntry & entry);

    /// Mint a root-local part `ManifestId`, write its body under
    /// `cas/manifests/<ns>/<writer_epoch>/<build_sequence>/000001.zst` via the pool's shared request
    /// controller. It uses budgeted attempts with resolve-before-reissue and performs no preliminary HEAD,
    /// because `manifest_ordinal` is monotone within this build. It enforces manifest-size caps before the
    /// body write returns and therefore before any owner transition is published. `encodePartManifest`
    /// refuses a bad or duplicate entry path, which no writer builds (`LOGICAL_ERROR`), and a line over the
    /// line cap, which an oversized legal input can produce (`LIMIT_EXCEEDED`). Before the `PUT` it still
    /// decodes the sealed bytes as every reader does: a body no reader accepts throws `CORRUPTED_DATA` and
    /// nothing is written. It records the blob leaves of the body for `promote`; the body itself is not
    /// retained after a successful write, and on retry the caller re-stages from source. Every call uses a
    /// fresh manifest ordinal. The id is recorded for best-effort `abandon` cleanup.
    ManifestId stageManifest(std::vector<ManifestEntry> entries);

    /// Add this transaction's precommit owner intent; there is no `_precommits` namespace. One
    /// `appendRefOps` call appending an OwnerTransition `RefOp` (new_binding = {Precommit,
    /// final_ref_name, id.ref}) to final_ref_name's ref-log entry, so the later promote is an atomic
    /// owner move over that same entry. Needs NO body-exists HEAD: a fresh id comes only from this
    /// transaction's `stageManifest`, which returns it only after the body's create landed (or met these
    /// exact bytes). A body deleted later is noticed by GC only while it folds the precommit edge, and
    /// afterwards by readers and fsck.
    ///
    /// A3 mint-tightening: `id` must either be one THIS transaction minted via `stageManifest`, or
    /// already be `final_ref_name`'s current committed manifest (the idempotent re-drive -- see the
    /// closure in the .cpp). Any other id names a manifest this transaction never staged and does not
    /// currently own -- most commonly one a DIFFERENT, since-abandoned/dropped transaction once staged
    /// -- and granting it fresh ownership here would let a later exact-`ManifestRef` equality check
    /// (the relink confirm) compare true against a token whose blobs may already be reclaimed (an ABA).
    /// Rejected with `LOGICAL_ERROR`: this is a programming-invariant violation, never an operational one.
    void precommitAdd(const RootNamespace & target_ns, const String & final_ref_name, const ManifestId & id);

    /// Atomically promote the precommit to the committed ref with one `appendRefOps` call on the target ref's
    /// ref-log entry.
    ///  1. `Materialized` leaves are already protected by the durable precommit edge, so no writer-side retired-view
    ///     refresh is needed;
    ///  2. no manifest request: the blob leaves are the ones `stageManifest` recorded;
    ///  3. `TrustedManifest` leaves use the durable source-manifest edge with no per-file HEAD
    ///     probe; a genuinely absent trusted blob is an invariant violation caught by fsck, not here;
    ///  4. lost owner liveness ⇒ retry later (`NETWORK_ERROR`); a missing dependency proof, or a manifest this
    ///     transaction did not stage and the ref does not commit ⇒ `LOGICAL_ERROR` (fail closed);
    ///  5. atomically replace precommit(build_id) owner with committed(final_ref_name) owner by appending
    ///     ONE pure-move `RefOp` (old_binding={Precommit,final_ref_name,T}, new_binding={Committed,final_ref_name,T},
    ///     same manifest_ref T) and setting refs[final_ref_name];
    ///  6. promotion never emits blob deltas.
    ///
    /// PROCESS-RESTART INVARIANT: a `PartWriteTxn` is a plain in-memory C++ object owned by the wiring's
    /// `ContentAddressedTransaction` — it is NEVER persisted and NEVER resumed across a process
    /// restart. There is no "replay a precommit" code path anywhere in the core: `promote` is called
    /// synchronously, in-process, strictly AFTER every referenced blob's `putBlob` (which may use
    /// `publishBlob`'s native staged-copy transport) has already returned successfully. If the
    /// process exits between `precommitAdd` and `promote` (e.g. between staging a blob and its
    /// server-side-copy promote completing), the `PartWriteTxn` object is simply lost with it: nothing ever
    /// "wakes up" that precommit and finishes promoting it. The precommit's owner binding is left as a
    /// dead intent in the ref log and is REMOVED (never promoted) by an exact precommit-removal ref-log
    /// transaction -- the current writer's own `PartWriteTxn::abandon` if it is still mounted, otherwise a
    /// fenced successor's stale-precommit sweep. `GC` folds the resulting
    /// `-1` manifest edge but never detects or removes a dead precommit itself. So the
    /// hazard — "promote a precommit whose copy did not complete" — has no code
    /// path to occur through: promotion is not a recoverable/resumable operation, only a synchronous
    /// one that either completes within the writing process or never happens at all.
    /// `policy` (see `PublishPolicy`) says how a committed ref that already names a DIFFERENT manifest is
    /// treated. `create()` keeps the unique-ref guard: the promote is refused. `replaceIfCurrent(m)` retires
    /// the old committed binding in the SAME ref-log record as the ordinary precommit->committed promotion,
    /// plus a `RefRepoint` row of `system.cas_log` -- every effective repoint is loud by construction.
    ///
    /// Returns `created`: whether `final_ref_name` had NO committed row before this call. Derived
    /// INSIDE the `appendRefOps` builder (the same in-closure-output pattern the builder already uses
    /// for `repoint_old`) as `!state.getCommitted().contains(final_ref_name)`, evaluated once at the
    /// top of the closure -- so it is correct on every path the closure can take: a first-time bind
    /// (true), a repoint of an existing binding (false), and the idempotent re-promote no-op (false,
    /// since a committed row for this exact manifest already existed). `build_ops` runs at most once,
    /// on the flush leader, so this single evaluation is authoritative.
    ///
    /// `replaceIfCurrent` carries the committed manifest the repointing caller resolved before staging:
    /// the promote fails closed (`CAS_OWNERSHIP_CONFLICT`) unless the committed row still names exactly that
    /// manifest -- an absent row means the ref was moved or dropped under the writer, a different manifest
    /// means a concurrent repoint won. Either way the stale writer must re-resolve instead of recreating or
    /// overwriting the binding.
    bool promote(const RootNamespace & target_ns, const String & final_ref_name, UInt128 build_id, const ManifestId & id,
                 PublishPolicy policy = {});

    /// Retire the build sequence so the GC watermark floor can advance; staged manifest debris is best-effort
    /// cleaned, with the orphan sweep as the durable backstop.
    void abandon();

    /// Called by `Pool::dropNamespace` for every in-flight build once its namespace-removal transaction is
    /// durable. If
    /// this build's owning namespace equals `removed_ns`, mark it cancelled so every further operation
    /// fails closed at `requireAlive` (ABORTED); a build in any other namespace is left untouched.
    /// Cross-thread safe: reads only the immutable `info` (the owning namespace) and stores ONE atomic --
    /// it touches no other member, so the build's own thread may keep running concurrently. Staged debris
    /// is cleaned best-effort when the build's own thread later runs `abandon` (or via the GC backstop).
    void cancelForNamespaceRemoval(const RootNamespace & removed_ns);

    UInt128 buildId() const { return build_id; }
    /// The strictly increasing per-process sequence used by the active-build watermark.
    uint64_t buildSeq() const { return build_seq; }

    /// Lifecycle of THIS build's create-precommit `owner_transition`.
    ///
    /// It is a state and not a bool because `appendRefOps` has three outcomes and only two of them are
    /// knowledge: an `Unresolved` `PUT` MAY HAVE LANDED (`CasRefLedger.cpp`, the `Unresolved` arm), so a
    /// `precommitAdd` that threw can still have made this build's manifest a LIVE precommit owner. The
    /// intent is therefore recorded BEFORE the ambiguous append -- the same "preconstruct before the
    /// PUT" discipline the ref lane's wedge uses -- and settled either way when it returns.
    ///
    ///   `NotAttempted` -- `precommitAdd` never reached its append; nothing can be owned, and this
    ///                     build's staged manifest bodies are ordinary writer debris.
    ///   `Uncertain`    -- the append was ATTEMPTED and its outcome is unknown. The build OWES the
    ///                     precommit removal exactly as if it were durable, and its manifest body is
    ///                     NOT writer-deletable: it may be a live precommit input whose deletion would
    ///                     strand GC's fold barrier.
    ///   `Durable`      -- the append returned, so the precommit binding is this build's.
    ///   `Settled`      -- the owed terminal operation (`promote` or `abandon`) has discharged the duty.
    ///                     The body stays non-deletable: after a promote it belongs to a committed ref,
    ///                     and after an abandon it is GC's to reclaim after the sealed decrement.
    enum class PrecommitState : uint8_t { NotAttempted, Uncertain, Durable, Settled };
    PrecommitState precommitState() const { return precommit_state; }

    /// Lifecycle of THIS build's promote (precommit -> committed) append, recorded for the same reason
    /// and in the same way as `precommitState`: a promote whose append threw may still have COMMITTED
    /// the ref. The distinction is load-bearing one layer up -- the interserver relink maps a promote
    /// that definitely did not commit to "fetch the bytes from the same source instead", and doing that
    /// after a commit that actually landed would publish the same part twice.
    ///
    ///   `NotAttempted` -- promote failed (or was never called) strictly BEFORE its append: `requireAlive`
    ///                     or the namespace check refused it. Proof of the negative.
    ///   `Uncertain`    -- the append was attempted and its outcome is unknown. Conservative: the ref
    ///                     lane collapses `DefiniteFailure` and a pre-attempt refusal into the same
    ///                     retry-later class as a genuinely ambiguous `PUT`, so both are reported here
    ///                     as uncertain. That costs a retry, never correctness.
    ///   `Durable`      -- the append returned; the ref is committed.
    enum class CommitState : uint8_t { NotAttempted, Uncertain, Durable };
    CommitState commitState() const { return commit_state; }
    /// Whether the last `promote` was refused because its ref already commits another manifest. The refusal keeps
    /// the retry-later code every caller sees; this tells an occupied destination from a failed append.
    bool promoteFoundDestinationOccupied() const { return destination_occupied; }

private:
    /// Keyed on the full `BlobRef` pair (algorithm + digest), because a bare digest is not a blob identity.
    /// This remains an ordered `std::map` (not `unordered_map`): `BlobRef` already provides `operator<=>`, so
    /// no hasher is needed here. `BlobRefHash` is for unordered-set consumers elsewhere. The
    /// dependencies are blob-only, so `ObjectKind` is not part of the key.
    using DepKey = BlobRef;

    /// Own the complete bounded `HEAD`/metadata/publication/reconciliation state machine. Build-neutral:
    /// returns the materialized dependency and diagnostics without folding into `deps`.
    BlobUploadResult ensureBlobPresent(const BlobUploadRequest & req) const;

    /// The build's owning root namespace, derived from PartWriteInfo::intended_ref ("ns/ref" — the ref is the
    /// last `/`-segment; the namespace is everything before it). Sets a manifest body's root_namespace_id.
    RootNamespace manifestNamespace() const;

    /// Reject operations after `abandon`, namespace cancellation, or writer-epoch fencing. These checks happen
    /// before backend work so a stale transaction cannot publish a new owner or stage more debris.
    void requireAlive() const;
    /// Before an upload result enters `deps`: the build is alive, its owner has not stopped, and the mount
    /// still admits the generation the build began under.
    void requireAdoptable(std::string_view where) const;
    /// Best-effort exact-token delete of THIS build's staged `_manifests` debris; the precommit body (if
    /// any) is SKIPPED -- left for GC's delete-after-sealed-decrements. Never throws (the namespace-scoped orphan
    /// sweep is the durable backstop). Shared by the normal and the namespace-removal-cancelled `abandon`
    /// paths; only ever called on the build's OWN thread.
    void cleanupStagedManifestDebrisBestEffort();

    PoolPtr store;
    /// The mount incarnation this BUILD was admitted under, sampled once when it began. Every upload
    /// task resumes on it rather than admitting afresh, so a fence re-armed mid-transaction makes the
    /// upload give up instead of minting a dependency proof under an incarnation the precommit never
    /// saw -- a re-arm that keeps the writer epoch is invisible to `requireAlive`.
    uint64_t txn_generation{};
    UInt128 build_id{};
    uint64_t build_seq{};                                 /// per-process monotone sequence
    uint64_t epoch{};                                     /// owning Pool's process_epoch
    uint32_t next_manifest_ordinal = 1;                   /// per-build monotone manifest ordinal
    PartWriteInfo info;
    bool alive = true;
    /// Set by `cancelForNamespaceRemoval` from `Pool::dropNamespace`'s thread
    /// once this build's owning namespace is durably removed. Atomic because it is WRITTEN cross-thread
    /// and READ by `requireAlive` on the build's own thread. Once cancelled, every further op fails closed.
    std::atomic<bool> cancelled{false};
    PrecommitState precommit_state = PrecommitState::NotAttempted;
    CommitState commit_state = CommitState::NotAttempted;
    /// Set before `abandon` appends the precommit removal; a retry may find the binding already consumed.
    /// Restored when the removal fails as a strict absence or the admission refuses it.
    bool precommit_removal_attempted = false;
    /// `precommitAdd` found the manifest already committed at the ref and appended no binding, so there is none to remove.
    bool precommit_binding_not_appended = false;
    bool destination_occupied = false;

    /// The precommit's target, recorded by `precommitAdd` BEFORE its append and never cleared
    /// afterwards. Two consumers with different lifetimes read them: `abandon` needs them while the
    /// duty is owed (`Uncertain`/`Durable`), and `cleanupStagedManifestDebrisBestEffort` needs them for
    /// as long as this object lives, because a body that was ever the target of a precommit attempt
    /// must never be writer-deleted -- which is why the terminal operations move `precommit_state` to
    /// `Settled` rather than resetting these back to their unset values.
    RootNamespace precommit_target_ns;
    String precommit_final_ref;
    ManifestRef precommit_manifest;

    std::vector<ManifestId> staged_manifests;             /// for best-effort abandon cleanup

    /// The `BlobRef` of every `Blob` entry of each manifest this transaction staged, in the body's canonical order.
    /// Its keys are the ABA barrier of `precommitAdd` and `promote`: an unowned id may enter ownership only from
    /// the transaction that freshly staged it. Kept separate from `staged_manifests`, whose role (best-effort
    /// abandon cleanup) is unrelated and could change independently. Shared and immutable, so the `promote`
    /// closure holds the leaves itself rather than a pointer into this map.
    std::map<ManifestId, std::shared_ptr<const std::vector<BlobRef>>> staged_manifest_leaves;

    std::map<DepKey, BlobDepRecord> deps;                 /// dependencies recorded by this build (blobs only)

    /// Backing state for `setAdoptionHookForTest`; empty (no-op) in production.
    std::function<void(size_t)> adoption_hook_for_test;
    /// Backing state for `setPromoteBeforeAppendHookForTest`; empty in production.
    std::function<void()> promote_before_append_hook_for_test;
};

}
