#pragma once

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasEvent.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasReportFields.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasTypes.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasBlobEnvelopeFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Tools/CasToolDeadline.h>
#include <Common/ThreadPool_fwd.h>

#include <array>
#include <chrono>
#include <functional>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace DB::Cas
{

/// What a progress call reports about a phase: its start, a tick inside it, or its normal end.
enum class FsckProgressStep : uint8_t
{
    Start,
    Tick,
    End,
};

/// Optional progress sink for `runFsck`, so a long scan over a large or slow pool visibly progresses. A phase is one
/// part of the scan that issues store requests in proportion to the pool. `done` counts `unit` items the phase has
/// handled (0 on `Start`); `seconds` is the phase's wall time so far (0 on `Start`). Ticks follow item counts, not time.
/// Called only on the thread that called `runFsck`. The sink only observes: an exception it throws is logged once per
/// phase and dropped, the phase then calls it only for its end line, and it never changes the report. Default {} = no progress.
using FsckProgress = std::function<void(FsckProgressStep step, std::string_view phase, std::string_view unit, uint64_t done, double seconds)>;

/// The stderr line for one progress call, without a trailing newline.
String formatFsckProgress(FsckProgressStep step, std::string_view phase, std::string_view unit, uint64_t done, double seconds);

/// A progress sink that passes `formatFsckProgress` lines to `write`, at most one per `min_interval_seconds` of
/// `now_seconds` time. The first call always passes; calls inside the interval are dropped.
FsckProgress makeRateLimitedFsckProgress(
    double min_interval_seconds, std::function<double()> now_seconds, std::function<void(const String &)> write);

/// Classification assigned to each object examined by `runFsck`.
///
/// The reachability classes are derived only from authoritative refs and the physical object listing.
/// The GC-related classes are an additional explanation for present-but-unreferenced blobs; GC state
/// is used for labeling only and can never make a referenced object appear safe. Integrity classes are
/// hard findings: the report remains unclean when any of them is present.
enum class FsckClass : uint8_t
{
    Reachable,     /// reachable from a live ref AND present in the object store
    Dangling,      /// reachable from a live ref but the object is MISSING
    Unreachable,   /// pre-precommit manifest debris (labeled reclaimable / in-flight)
    /// The GC pipeline deletes present-but-unreferenced blobs in explicit stages, so these classes
    /// distinguish expected in-flight work from an object outside the GC view. They are labels only,
    /// never inputs to reachability.
    PendingGc,     /// has a `candidate` or `pending` row for the body present now — deletion is scheduled; EXPECTED. A
                   /// `pending` row is counted here only after its deletion intent was read and found.
    AwaitingGc,    /// edges still in the GC snapshot (drop/reclaim not folded yet) or GC never ran — EXPECTED
    Unaccounted,   /// absent from the whole GC view — transient for a fast create+drop between rounds;
                   /// PERSISTENT occurrences should be impossible.
    StaleEdge,     /// every source edge the GC snapshot still holds on this blob names a manifest that no
                   /// longer exists anywhere in the pool, so the matching `-1` can never fold: the blob's
                   /// in-degree can never reach zero and the incremental GC can never reclaim it. Only a
                   /// full rebuild of the in-degree state drops the edge. It does not delete the blob: that
                   /// needs a deletion intent, or a new reference that is dropped later. ERROR — never an
                   /// `AwaitingGc` "expected" backlog.
    CorruptedRun,  /// a GC source-edge run, or the fold seal naming it, that a GC round refuses as corrupt
                   /// bookkeeping; the note says why. ERROR
    /// The two verdicts of the ref-stream walk. They are about a NAMESPACE, not an object; the row's `key`
    /// identifies the exact log where the walk stopped or the checkpoint-named snapshot base whose
    /// required triple could not be validated.
    ChainBroken,   /// the chain ends below a listed log, or its snapshot base, a record or a link on it is
                   /// corrupt while `_ckpt` is unchanged. ERROR
    Unchecked,     /// the walk could not prove this namespace's stream EITHER WAY (an unprovable epoch
                   /// crossing, an undecodable body, or unstable authority/transport). Not a finding, but
                   /// the scan did not cover the namespace, so it is not clean. Also an unreferenced blob of a
                   /// GC shard whose snapshot rows were not
                   /// read: the refusal or the unread snapshot is the finding, and the blob is not examined.
                   /// Also an object that would be unreferenced while a namespace is unchecked or chain-broken:
                   /// that namespace may reference it.
    LifelessKey,   /// a namespace-tree key the `Layout` parsers refuse (a malformed/non-canonical shape,
                   /// including the un-incarnated layout), a key under `blobs/` that is no blob key of this
                   /// pool, OR a catalog incarnation that is
                   /// ambiguous or otherwise unreadable. Neither a current writer nor the catalog's own
                   /// reverse life index can produce this key's meaning, so it belongs to no namespace
                   /// and no per-namespace verdict can carry it. ERROR
    JanitorPending,/// a COMPLETE, canonical namespace-life key (parses via the exact writer grammar,
                   /// nonzero 32-hex life id) whose life is simply absent from a catalog cut taken AFTER
                   /// the physical listing. This is the protocol-produced interval between a fenced GC
                   /// exact-deleting a `Removing` catalog row and the perpetual `NamespaceJanitor`
                   /// reaching this key on a later bounded page -- inert debris, not damage. Reported
                   /// as a soft finding: NOT in `kFsckHardFindings`, does not fail the report.
    /// The five verdicts on a deletion intent (`blob-intents/`). The key names the blob incarnation the
    /// intent warns about; the verdict compares it with the body now at the blob's key. An intent outlives
    /// its body until GC removes it, so a missing body is the normal state of a deleted blob. The first
    /// three need the per-intent reads of a verifying scan (`verify_intents`); a plain scan classifies an
    /// intent from its key alone.
    IntentCurrent,   /// the body present now is the incarnation the intent names
    IntentReplaced,  /// the body present now is another incarnation; GC removes this intent later
    IntentBodyGone,  /// no body at the blob's key; GC removes the intent in a later round
    IntentMalformed, /// the key is not an intent key, or (verifying scan) the bytes are not the intent record. ERROR
    IntentUnread,    /// a read or a `HEAD` failed, the body's token has no canonical identity, or a `pending` row stayed
                     /// inconclusive: the scan could not verify what it was asked to. ERROR
    /// A `pending` row is the one state in which GC deletes a body without re-reading the intent, so the
    /// intent of every `pending` row is read.
    PendingWithoutIntent,  /// a `pending` row, its intent absent, the body present with the row's token: GC would
                           /// delete a body no writer is warned about. ERROR
    PendingIntentAbsent,   /// a `pending` row, its intent absent, the body absent or another token: the row is about
                           /// to become `standing` or to move; nothing is at risk
    PendingTokenRejected,  /// a `pending` row whose token has no canonical identity: no intent key exists for it
    StandingPresent,       /// a `standing` row, the body present with the row's token: GC records it and deletes
                           /// nothing; the scan does not read its intent
    /// A `.meta` object left from the marker protocol. Nothing reads it; `cas-migrate-pool` removes it
    /// and `--fix legacy-markers` can.
    LegacyMarker,
};

/// One `Creating` catalog row, left by an interrupted or in-progress cold admission of its namespace, and
/// what its creator's mount slot says about it. GC cancels the row only when the slot is `Terminal`.
struct FsckCreatingRow
{
    String ns;
    String creator_root;
    uint64_t writer_epoch = 0;
    /// No value when the slot read failed; `slot_read_error` then says why.
    std::optional<CreatorSlotStatus> slot;
    String slot_read_error;
};

/// One object or integrity finding emitted in detailed mode, or emitted for every missing reachable
/// object even in summary mode. `key` identifies the physical or logical object; `size` is its listed
/// size and is zero for a missing object. `reachable_from` contains `"namespace/ref"` owners for
/// reachable and dangling objects, or a diagnostic note for other classifications.
struct FsckObject
{
    String key;
    ObjectKind kind = ObjectKind::Blob;
    uint64_t size = 0;                   /// on-disk object size (0 when dangling)
    FsckClass cls = FsckClass::Reachable;
    std::vector<String> reachable_from;  /// "ns/ref" labels (populated for reachable/dangling when detail)
};

/// Aggregate result of a read-only `runFsck` scan.
///
/// The phases a scan reached. A count a phase measures is `NULL` until the phase finishes, so a scan stopped by its
/// deadline or scoped to namespaces reports what it did not measure as unknown, not as 0 or a lower bound. The counts of
/// `--fix legacy-markers` are deletes done, shown from the start of the fix.
/// Every flag starts unset: a report nobody filled in claims no measurement.
struct FsckCoverage
{
    bool namespaces_listed = false;         /// the namespace tree was listed in full: a scan of the whole pool only
    bool refs_walked = false;               /// the ref walk finished
    bool reachable_checked = false;         /// the presence check of the referenced blobs finished
    bool blobs_listed = false;              /// `blobs/` was listed in full: a scan of the whole pool only
    bool gc_snapshot_read = false;          /// the read of the GC snapshot runs started
    bool gc_snapshot_rows_read = false;     /// every snapshot row was read (no shard unread), or no snapshot exists: the classes below it can be told
    bool unreferenced_classified = false;   /// the classification of the unreferenced blobs finished
    bool intents_listed = false;            /// the intents were all counted
    bool manifests_listed = false;          /// the manifest bodies of every namespace in scope were listed
    bool legacy_markers_fixed = false;      /// `--fix legacy-markers` started
    bool creator_slots_read = false;        /// the creator slot of every `Creating` row in scope was read, or its failure counted
};

/// Reachability and byte counters describe the scan's authoritative-ref view. The detailed `objects` list is populated
/// according to the scan's `detail` mode. In partial mode `clean` is false, and a finding counted before the deadline
/// is a lower bound. `coverage` says which counters were measured in full.
struct FsckReport
{
    uint64_t reachable = 0;
    /// Reachable blobs with no body, after the recheck by `HEAD`. Hard finding.
    uint64_t blobs_missing = 0;
    /// Committed refs whose manifest body is absent, or present with a ref or namespace that is not its owner's. Hard finding.
    uint64_t manifests_missing = 0;
    /// Present blobs no ref names: the total of the blob pipeline classes below.
    uint64_t blobs_unreferenced = 0;
    /// Manifest bodies no committed ref owns: pre-precommit debris, reclaimable or in flight.
    uint64_t manifests_unreferenced = 0;
    uint64_t pending_gc = 0;     /// blobs in the retired set — deletion scheduled (expected)
    uint64_t awaiting_gc = 0;    /// blobs whose drop is not folded yet / GC never ran (expected)
    uint64_t unaccounted = 0;    /// blobs outside the GC view (transient or anomaly)
    /// Blobs whose every remaining source edge names a manifest that no longer exists — permanently
    /// stuck at a nonzero in-degree, unreclaimable by the incremental GC. A hard ERROR (see
    /// `FsckClass::StaleEdge`). Populated only in `detail` mode: naming the live sources costs one GET
    /// per manifest body, which the summary path does not pay.
    uint64_t stale_edge = 0;
    /// The scan ran the stale-edge cross-check to its end: `detail` mode over the whole pool, a GC snapshot read in full,
    /// every manifest body decoded, and every candidate confirmed or refuted by the second snapshot read. Without it
    /// `stale_edge` and `stale_edge_superseded` are zero because nothing was measured, not because nothing is stale.
    bool stale_edge_measured = false;
    /// Stale-edge candidates that a later read of the GC snapshot no longer shows: a GC round committed after the
    /// scan's first read and folded all their edges. Counted apart and not a finding, so the report stays clean.
    uint64_t stale_edge_superseded = 0;

    /// Deletion intents under `blob-intents/` (see the `Intent*` classes of `FsckClass`). `intent_malformed`
    /// and `intent_unread` are hard findings; the others are informational. A scan with a namespace scope
    /// lists no intents.
    uint64_t intents_listed = 0;      /// intents whose key parses (a plain scan counts them and reads none)
    uint64_t intent_current = 0;     /// the next three only in a verifying scan
    uint64_t intent_replaced = 0;
    uint64_t intent_body_gone = 0;
    uint64_t intent_malformed = 0;
    /// Reads or `HEAD`s of a deletion intent or its body that failed, and a GC snapshot not read: its fold seal is
    /// absent under an unchanged `gc/state`, `gc/state` moved at every read, or `gc/state` is below generation 4. A hard
    /// finding: the scan could not verify what it was asked to, and a refused prefix would otherwise read as a clean pool.
    uint64_t intent_unread = 0;
    String intent_unread_reason;     /// the first failure: error code and message, shortened
    bool intents_verified = false;   /// the scan ran the per-intent verification

    /// `pending` rows whose present body is the row's incarnation (see the `Pending*` classes of `FsckClass`).
    /// `pending_without_intent` is a hard finding.
    uint64_t pending_without_intent = 0;
    /// Every `pending` suspect was settled by the second read of `gc/state`. Without it `pending_without_intent` is a
    /// lower bound.
    bool pending_without_intent_measured = false;
    uint64_t pending_intent_absent = 0;
    uint64_t pending_token_rejected = 0;
    /// `standing` rows over a body that is present with the row's token. Counted apart from `pending_gc`:
    /// advisory, the report stays clean.
    uint64_t standing_present = 0;

    /// `.meta` objects of the marker protocol found under `blobs/`: debris, informational. The pairing
    /// of bodies with markers no longer exists. `legacy_markers_deleted` counts the ones a fix run removed.
    uint64_t legacy_marker = 0;
    uint64_t legacy_markers_deleted = 0;
    uint64_t legacy_markers_changed = 0;   /// replaced between the fix's `HEAD` and its delete, and left

    /// Fold seals and GC source-edge runs a GC round refuses as corrupt, under a `gc/state` that did not move while
    /// they were read. Cataloged with the key and the reason in `objects`. A refused shard is read no further; the
    /// audit goes on with the next shard.
    uint64_t corrupted_runs = 0;

    /// The arithmetic ref-stream walk (spec §7). fsck reads each namespace's stream by EXACT KEY from
    /// `_ckpt.checkpoint`'s successor upward — never from a listing, which may omit durable records —
    /// and reports one verdict per namespace.
    ///
    /// `chain_broken` counts namespaces with a proven hole (see `FsckClass::ChainBroken`) and is a HARD
    /// ERROR: part of `clean`, and the command exits nonzero on it. `unchecked` counts namespaces the
    /// walk could not prove either way. It is no finding but a gap in coverage, so it makes the scan
    /// `incomplete` and the report unclean.
    ///
    /// `ref_records_walked` is how many ref-log records the walk actually read and proved, summed over
    /// namespaces. It is what makes "the tail above the checkpoint was walked" observable rather than
    /// inferred from the absence of a complaint.
    uint64_t chain_broken = 0;
    uint64_t unchecked = 0;
    uint64_t ref_records_walked = 0;

    /// Keys the namespace enumeration could not attribute to any namespace, keys under `blobs/` that are no blob key,
    /// OR a catalog incarnation that is ambiguous or unreadable (see `FsckClass::LifelessKey` and `Cas::NamespaceListing`). Does
    /// NOT include a complete, canonical namespace-life key whose life is simply absent from the catalog
    /// -- that is `namespace_janitor_pending`, counted separately and not a hard finding. Counted
    /// DISTINCT by key: the scan enumerates namespaces several times and every sweep sees the same
    /// offending key, so a per-sweep count would multiply one defect. A hard finding: no current writer
    /// can produce this key's meaning, and an audit is where an operator finds out about it.
    uint64_t lifeless_keys = 0;

    /// Canonical namespace-life keys whose life is absent from a catalog cut taken AFTER the physical
    /// listing (see `FsckClass::JanitorPending`). SOFT: never in `kFsckHardFindings`, never fails the
    /// report. Persistent non-convergence across authorized janitor cycles is an operational leak
    /// question (`CASGCNamespaceCleanupLeaks`, the `DeleteRemovedNamespaceObjects` GC-log phase), not an integrity
    /// finding this counter can answer on its own -- one snapshot cannot prove an unbounded leak.
    uint64_t namespace_janitor_pending = 0;
    uint64_t namespace_janitor_pending_bytes = 0;
    uint64_t namespace_janitor_pending_lives = 0;   /// distinct life ids counted above

    /// Every `Creating` row in the scan's scope, listed in summary mode too, as there are few. Soft.
    std::vector<FsckCreatingRow> creating_rows;
    /// The `creating_rows` whose slot is `Terminal`: the next GC round cancels them.
    uint64_t stalled_creating = 0;
    /// The other `creating_rows`: GC does not cancel them while their slot says what it says.
    uint64_t creating_unproven = 0;
    /// The whole catalog, whatever the namespace scope, holds rows and every one is `Creating`. GC then has
    /// no namespace to walk and deletes nothing.
    bool catalog_has_no_walkable_row = false;

    /// Stored bytes of the blob bodies the scan found: by listing, or by `HEAD` when the listing lagged. A scan scoped
    /// to a namespace lists no blob.
    uint64_t blobs_listed_stored_bytes = 0;
    /// Stored bytes of every deletion intent listed. A scan scoped to a namespace lists none.
    uint64_t intents_stored_bytes = 0;
    /// Stored bytes of the reachable blobs that exist, each blob once however many refs name it; the size the
    /// existence check already reads.
    uint64_t reachable_stored_bytes = 0;
    uint64_t referenced_logical_bytes = 0;
    uint64_t total_blob_refs = 0;
    uint64_t distinct_blobs = 0;

    /// Set when the scan hit its deadline in partial mode: counts cover only what was walked
    /// before the deadline — a lower bound, not the pool truth, so `clean` is false.
    bool partial = false;
    String partial_reason;

    FsckCoverage coverage;

    std::vector<FsckObject> objects;

    /// The missing blobs and manifests together.
    uint64_t dangling() const { return blobs_missing + manifests_missing; }

    /// The scan did not cover the pool: it stopped at its deadline, or left a namespace unchecked.
    bool incomplete() const { return partial || unchecked > 0; }

    /// Return whether the scan found no missing reachable object or hard integrity violation. Expected
    /// GC backlog classes do not make a report unclean, and neither do the informational intent classes
    /// or `legacy_marker`. An `incomplete` report is never clean: it covers only the visited subset. `stale_edge`
    /// is a hard finding, but it is only ever nonzero in `detail` mode — a clean summary report says nothing about
    /// stale edges.
    /// Defined out-of-line below, over `kFsckHardFindings`, so that "a term of `clean`" and "a row of
    /// that list" are the same thing rather than two lists that can drift.
    bool clean() const;
};

/// The `first_failure_reason` of a report: the first hard finding in the order `cas-fsck` fails on them, then a
/// partial scan. Several findings can apply at once; this names the first one only.
enum class FsckReason : int8_t
{
    None,
    BlobMissing,
    ManifestMissingOrMismatched,
    ChainBroken,
    GCRunCorrupted,
    KeyUnparsable,
    IntentMalformed,
    CheckFailed,
    PendingWithoutIntent,
    StaleReferences,
    ScanPartial,
};

/// ONE hard finding: the name every surface renders it under, the counter it reads and the `first_failure_reason` it sets.
struct FsckHardFinding
{
    std::string_view name;
    uint64_t FsckReport::* value;
    FsckReason reason;
};

/// THE HARD FINDINGS, and the single authority on what they are. `FsckReport::clean` and `fsckReason` are computed
/// from this list and from `partial`, so adding a finding means adding a row here. The rows are in the order
/// `cas-fsck` throws on them, which is the order that picks the `first_failure_reason`; `stale_edge` is last because the
/// tool reports it as a note and never throws on it.
///
/// The name is the one the text summary line and the SQL result column both use, which is what lets a
/// test check a rendering surface by iterating this list instead of restating its contents.
/// The SIZE IS DEDUCED, deliberately. A fixed `std::array<FsckHardFinding, N>` rejects an added row with
/// an "excess elements in ..." diagnostic -- which stops the build, but its text carries none of the
/// guidance the assert below does, so the author learns only that they miscounted. (Which noun that
/// diagnostic uses depends on the brace form, so it is not quoted here.) Deduced, an added row compiles
/// and the assert is what speaks.
inline constexpr std::array kFsckHardFindings{
    FsckHardFinding{"blobs_missing", &FsckReport::blobs_missing, FsckReason::BlobMissing},
    FsckHardFinding{"manifests_missing_or_mismatched", &FsckReport::manifests_missing, FsckReason::ManifestMissingOrMismatched},
    FsckHardFinding{"namespaces_chain_broken", &FsckReport::chain_broken, FsckReason::ChainBroken},
    FsckHardFinding{"gc_runs_corrupted", &FsckReport::corrupted_runs, FsckReason::GCRunCorrupted},
    FsckHardFinding{"keys_unparsable", &FsckReport::lifeless_keys, FsckReason::KeyUnparsable},
    FsckHardFinding{"intents_malformed", &FsckReport::intent_malformed, FsckReason::IntentMalformed},
    FsckHardFinding{"checks_failed", &FsckReport::intent_unread, FsckReason::CheckFailed},
    FsckHardFinding{"blobs_pending_without_intent", &FsckReport::pending_without_intent, FsckReason::PendingWithoutIntent},
    FsckHardFinding{"blobs_with_stale_references", &FsckReport::stale_edge, FsckReason::StaleReferences},
};

/// TRIPWIRE. A hard finding has to reach three CODE surfaces: the text summary line (`formatFsckSummary`),
/// `CommandFsck::executeImpl`'s nonzero-exit set, and the SQL result row (`fsckReportFields`).
///
/// ONE ROW OF THIS LIST IS DELIBERATELY NOT IN THE EXIT SET, so the "three surfaces" rule has a named
/// exception rather than a silent violation: `stale_edge` is nonzero only under `--detail`, and
/// `CommandFsck::executeImpl` prints it as a `note:` and never throws. What licenses that is the pair --
/// a documented reason AND a compensating gate elsewhere (`stale_edge_verdict` in
/// `utils/ca-soak/soak/fsck.py`, asserted by the soak checkpoint in `soak/run.py`, which fails closed
/// when the key is absent). A new finding may take the same exception only WITH both halves; without
/// them it belongs in the exit set.
///
/// WHAT THIS ASSERT CHECKS, precisely: that the number of hard findings still equals the number written
/// here. Nothing more. It does NOT check that any surface renders them -- it cannot see the renderers,
/// which is the whole reason it lives with the struct: this header is included by the summary formatter,
/// by `programs/disks/CommandFsck.cpp`, and by `src/Interpreters/InterpreterSystemQuery.cpp`, so changing
/// the list breaks the build in every TU that owes an update, including the two no unit test can reach.
///
/// The summary line is checked for real, by a test that iterates the list
/// (`CasFsckSummary.EveryHardFindingAppearsOnTheSummaryLine`). The exit set and the SQL row are NOT --
/// for those, this assert plus the list below it is the whole of the mechanism, so bumping the number
/// without visiting them defeats it. Bump it only after all three are done.
///
/// AND IT REACHES NO PROSE. The rule is also restated in `docs/superpowers/cas/AGENTS.md`
/// and in the soak harness's comments and messages; those restatements have gone stale before -- more
/// than once, about the exit set -- and nothing here can break a build over them. (No count is given,
/// for the same reason the paragraph above gives none: nobody keeping a tally of restatements can
/// promise its own count will not go stale next.) They are a fourth surface, unfenced by construction.
static_assert(kFsckHardFindings.size() == 9,
    "A hard finding was added to or removed from `kFsckHardFindings`, which is `FsckReport::clean`. "
    "Before updating this count, render it in ALL THREE code surfaces: `formatFsckSummary`'s line, "
    "`CommandFsck::executeImpl`'s nonzero-exit set, and `fsckReportFields`. Two of the three have no test that can fail for you -- the "
    "comment above this assert says which. A finding may be left out of the exit set only the way "
    "`stale_edge` is: with a documented reason AND a compensating soak assert.");

inline bool FsckReport::clean() const
{
    if (incomplete())
        return false;
    for (const FsckHardFinding & finding : kFsckHardFindings)
        if (this->*finding.value != 0)
            return false;
    return true;
}

/// `Failed` exactly when `report.clean()` is false.
inline CasEventStatus fsckStatus(const FsckReport & report)
{
    return report.clean() ? CasEventStatus::Ok : CasEventStatus::Failed;
}

/// The first hard finding of `kFsckHardFindings` that is nonzero, else `ScanPartial` for an `incomplete` scan, else
/// `None`.
inline FsckReason fsckReason(const FsckReport & report)
{
    for (const FsckHardFinding & finding : kFsckHardFindings)
        if (report.*finding.value != 0)
            return finding.reason;
    return report.incomplete() ? FsckReason::ScanPartial : FsckReason::None;
}

/// Independently recompute reachability from authoritative refs (never from GC state or snapshots) and
/// diff it against a raw object listing. The operation is read-only unless `fix` is set; `detail`
/// populates per-object rows. A plain scan classifies deletion intents from the listing alone; it reads
/// the intent of each `pending` row. `verify_intents` adds, per intent, a `GET` of its bytes and a
/// `HEAD` of its body (two requests per intent) for the `Intent*` verdicts. `fix_legacy_markers` deletes each legacy
/// marker found with `removeLegacyMarkers`, through the scan's own read-only open (no mount, no lease), and needs a
/// scan without `namespace_prefix`, `fix_concurrency` markers at a time. It is the scan's only repair: nothing deletes an
/// intent or a body.
/// `deadline` bounds the WHOLE scan, each request's retries included, and throws `TIMEOUT_EXCEEDED` when it passes —
/// unless `partial_on_deadline` is set, in which case the report is returned instead, flagged via `FsckReport::partial`,
/// with the counts of the unfinished phases left unmeasured. `namespace_prefix`, if non-empty, scopes the scan to namespaces with this
/// prefix and skips the pool-wide unreachable classification (dangling-only mode). `read_creator_slots` reads the
/// mount slot of each `Creating` row's creator, once per creator and epoch, to fill `creating_rows`,
/// `stalled_creating` and `creating_unproven`; without it they stay empty and no slot is read.
FsckReport runFsck(Pool & store, bool detail, FsckProgress on_progress = {},
                   const ToolDeadline & deadline = {},
                   bool partial_on_deadline = false, const String & namespace_prefix = {},
                   bool fix_legacy_markers = false, bool verify_intents = false, size_t fix_concurrency = 1,
                   bool read_creator_slots = false);

/// Render the single machine-parseable summary line (no trailing newline). This is the ONLY view of a
/// report most consumers ever get -- the soak harness parses it, CI greps it, an operator reads it -- so
/// it lives here, next to the report and under test, rather than inline in the command where nothing
/// could reach it. Every term of `FsckReport::clean` MUST appear: a hard finding the line omits is a
/// finding no run will ever report, which is how `corrupted_runs` stayed invisible from the day it was
/// first counted. That requirement is CHECKED for this surface, not merely stated:
/// `CasFsckSummary.EveryHardFindingAppearsOnTheSummaryLine` iterates `kFsckHardFindings` and looks for
/// each name in the line, so a term added to the list and not rendered here fails that test. Zeros are
/// printed, never omitted: "absent" and "zero" are different facts, and consumers (e.g. the harness's
/// `stale_edge_verdict`) fail closed on absence by design.
String formatFsckSummary(const FsckReport & report);

/// The note on blobs inside the normal GC deletion pipeline, or empty when there are none or the scan did not measure
/// them. No trailing newline.
String formatFsckPipelineNote(const FsckReport & report);

/// Whether the scan measured the GC backlog classes: every namespace walked and the GC snapshot rows read. Their cells
/// are `NULL` otherwise, and a blob of an unwalked namespace would read as unreferenced.
bool fsckBacklogClassesMeasured(const FsckReport & report);

/// Whether the scan also settled every `pending` row: the classes a `pending` row can fall into (`pending_gc`,
/// `pending_intent_absent`, `pending_token_rejected`) are `NULL` otherwise.
bool fsckPendingClassesMeasured(const FsckReport & report);

/// The note on one `Creating` row: its creator, the slot status and what GC does about it. No trailing newline.
String formatFsckCreatingRow(const FsckCreatingRow & row);

/// Every field of the report, in the order of the `cas-fsck` summary line: the line is these fields as `name=value`.
std::span<const ReportField<FsckReport>> fsckReportFields();

/// The columns of `SYSTEM CAS FSCK` after `disk_name`: the fields of `fsckReportFields` that every scan measures,
/// in the same order, and `blobs_with_stale_references`, which is `NULL` where the scan did not run the cross-check. What only a
/// verifying, `detail`, slot-reading or fixing scan counts stays on the summary line alone.
std::span<const ReportField<FsckReport>> fsckSqlFields();

struct LegacyMarkerRemoval
{
    uint64_t deleted = 0;   /// a delete answered "gone" after an earlier attempt of it failed included
    uint64_t changed = 0;   /// replaced between its `HEAD` and the delete, and left
    uint64_t absent = 0;    /// no marker at `HEAD`, or removed by another remover before the delete
};

/// The one removal of legacy markers, for `cas-migrate-pool` and `cas-fsck --fix legacy-markers`. Of `keys` it deletes
/// only those `Layout::parseLegacyMarkerKey` accepts, each by a `HEAD` and a delete conditional on the token that `HEAD`
/// saw, as many at a time as `io_pool` has threads; a marker replaced in between is left and counted. No server of generation 4
/// reads a marker, so servers may run meanwhile. A refused or unanswered delete, or a `deadline` that expired before a
/// `HEAD` or a delete, throws with the count deleted so far; a rerun continues. `on_progress` gets the running totals
/// after each batch and before a throw.
LegacyMarkerRemoval removeLegacyMarkers(Pool & pool, const std::vector<String> & keys, ThreadPool & io_pool,
                                        const ToolDeadline & deadline = {},
                                        const std::function<void(const LegacyMarkerRemoval &)> & on_progress = {});

}
