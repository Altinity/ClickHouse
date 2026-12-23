#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasBlobInDegree.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CatalogLifecycleReconciler.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcReadAhead.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcRoundLogRecord.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcPhaseNames.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcStatistics.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFoldSealFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasGcStateFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasGcOutcomesFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasPartManifestFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasEvent.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasReportFields.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasTypes.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasOrphanManifestSweep.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasRefCatalog.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasRefProtocol.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Common/Logger.h>
#include <base/defines.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <exception>
#include <functional>
#include <initializer_list>
#include <iosfwd>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace DB::Cas
{

/// WHOSE UNIVERSE THE DESTRUCTIVE GATE IS ALLOWED TO TRUST.
///
/// A round may destroy only while holding a FRONTIER PROOF for EVERY namespace that can hold a live
/// edge — because reachability is a property of the whole pool, not of one namespace. The proof per
/// namespace is cheap and exact: each round fixes every namespace life's stop before it walks, and the walk
/// ends at that stop or at a terminal record. What those proofs cannot supply is the SET they must cover, and only the catalog supplies it:
/// a listing may omit a durable namespace, and a sealed fold cursor names only namespaces some round
/// already folded, so neither source bounds the set on its own.
///
/// The scenario that makes this a correctness question rather than a tidiness one: a hidden acked `+1`
/// lands in a namespace absent from BOTH the hint and `gc/state`, while a visible `-1` elsewhere drives
/// the shared blob's OBSERVABLE in-degree to zero. Every namespace the round knows about is walked to a
/// proven frontier, every probe comes back clean, and the round would delete a blob a durable committed
/// edge still owns. No amount of per-namespace proof detects it: the namespace is not in the set being
/// proved.
enum class UniversePolicy : uint8_t
{
    /// The caller supplies no universe, so `frontier_incomplete` is unconditionally true and every
    /// destructive site in the round declines. Passed explicitly by a test whose SUBJECT is the
    /// suppression; nothing in production selects it.
    StageA_Suppressed = 0,
    /// The round's universe is the catalog's own `Live`/`Removing` set, so the per-namespace frontier
    /// proofs decide the gate on their own.
    Authoritative = 1,

    /// The gate opens only on a COMPLETE, CATALOG-PROVEN frontier: every namespace in the universe
    /// reached a proven frontier, no anomaly was recorded, and no hold rides forward. A universe of size
    /// zero is unproven by DEFAULT (`frontier_namespaces == 0` alone -- an empty-BY-COUNTER universe --
    /// is never a proof; a fresh pool, a damaged catalog, and a legitimately empty pool all produce it
    /// identically). It is proven only when the round's OWN hot-scan catalog cut positively demonstrates
    /// it: present, token-bearing, decoded, and holding zero rows of every lifecycle state including
    /// `Creating` (`FoldResult::catalog_cut_proved_empty`). Without that positive proof an emptied pool
    /// would stop reclaiming permanently, because its universe can never again exceed zero. Any of these
    /// failing suppresses every destructive site POOL-WIDE — narrowing the suppression to the offending
    /// namespace would be unsound, because blob in-degree is a pool-wide property and no ownership
    /// partition of the blob space exists.
    kDefault = Authoritative,
};

/// Deletes `chunk` as one bulk `removeManyWriteOnce` request, falling back to one admitted request per
/// key when the object storage answers with `NOT_IMPLEMENTED` -- the signal
/// `S3ObjectStorage::removeObjectsIfExistImpl` gives (without sending anything else itself) once
/// `DeleteObjects` is known unsupported (a configured GCS backend, or one that just failed a batch
/// attempt this same call). The fallback is not merely "the same deletes issued more slowly": each
/// `op.removeManyWriteOnce({key}, policy)` is its OWN admission (fence, budget, deadline checked
/// afresh), which one bulk call covering up to `kBulkDeleteMaxKeys` physical deletes under a SINGLE
/// admission cannot be -- exactly the gap a storage-side per-key loop would have left open. Every other
/// failure propagates unchanged: retry/reissue for it is the engine's own policy, applied to each
/// admitted attempt -- bulk or single -- the same way it always was.
///
/// Returns the number of `op.removeManyWriteOnce` calls THIS HELPER issued: 1 for the bulk path, or
/// 1 + `chunk.size()` for the fallback -- the failed bulk attempt counted alongside the one call per key
/// that followed it, since that attempt is a call this helper made whether or not it reached the network
/// (there is no signal available here to tell "sent and rejected" apart from "refused locally, unsent";
/// `S3ObjectStorage::removeObjectsIfExistImpl` reports both as the same NOT_IMPLEMENTED). This is call
/// COUNT, not a distinct network-request count -- the same granularity `CountingBackend::bulkRemoveCalls`
/// uses for "request".
/// Declared here (not file-local) so a unit test can drive it directly against a scripted backend,
/// rather than only through a full GC round.
uint64_t removeChunkWriteOnceOrOneByOne(CasOperation & op, const std::vector<WriteOnceKey> & chunk, const Retry & policy);

/// Pure skip-unchanged decision. Returns true iff the current round may be
/// DEFERRED (re-adopt the sealed generation, no fold/delete). A round MUST fold when: enough shards
/// changed (>= fold_threshold), OR a destructive decision is due (row_decision_due), OR the defer bound
/// is reached (rounds_since_last_fold >= fold_max_defer_rounds). The row_decision_due term is the
/// load-bearing safety guard: no destructive decision ever runs on a not-fully-folded snapshot.
bool shouldDeferRound(size_t changed_shards, bool row_decision_due, uint64_t rounds_since_last_fold,
                      uint64_t fold_threshold, uint64_t fold_max_defer_rounds);

/// One anomaly the fold surfaced (a clamped cursor — a missing committed/removal body, or the fold
/// barrier on a live precommit whose manifest body is missing). Counted in the round's `anomalies` column; recording one never throws:
/// the round records the problem and continues, while the affected shard remains conservatively clamped.
struct RoundAnomaly
{
    RootNamespace ns;
    uint64_t shard = 0;
    ManifestId id;
    String reason;
};

/// Outcome of `Gc::runRebuildRound`: either a live-conservative baseline was published,
/// with its minted numbering and coverage counters, or the rebuild was refused. Refusal is fail-closed: `refusal`
/// says why and no partial baseline is committed.
struct RebuildReport
{
    bool performed = false;
    bool is_forced = false;
    /// Refused because another server holds the GC lease: the round ends as `NotLeader`, like a regular round.
    bool is_lease_held_elsewhere = false;
    /// Refused before the round took the GC lease: `gc/state` is readable and the request has no `FORCE`.
    bool is_refused_before_lease = false;
    String refusal;
    /// The error of a `gc/state` that did not decode; empty when it decoded or was absent.
    String state_decode_error;
    uint64_t round = 0;
    uint64_t generation = 0;
    uint64_t namespaces = 0;
    /// The pool's GC shard count, set once the rebuild knows it.
    uint64_t gc_shards = 0;
    uint64_t committed_refs = 0;
    uint64_t live_precommits = 0;
    uint64_t edges = 0;
    /// This rebuild concluded FROM ENUMERATION ALONE that the pool had never sealed a baseline, and so
    /// carried NO durable hold forward. It is the single route by which a hold can still be dropped
    /// silently, so the rebuild's `ReplayOwners` phase reports it as `is_baseline_absent`: on a pool that has ever
    /// completed a GC round, a 1 here means the enumeration lied.
    bool virgin_by_enumeration = false;
    /// WHICH generation's fold seal this rebuild carried holds from; 0 when it carried none.
    uint64_t adopted_seal_generation = 0;
};

/// The `(generation, attempt)` a `gc/state` adopts: its fold seal and the statistics object beside it.
struct AdoptedFold
{
    uint64_t generation = 0;
    uint64_t attempt = 0;

    bool operator==(const AdoptedFold &) const = default;
};

/// The adopted fold as a round that did not fold saw it, with the revision of this server's statistics slot then.
struct AdoptedFoldSighting
{
    AdoptedFold fold;
    uint64_t statistics_revision = 0;
};

/// The pool statistics head this server shows, from a fold it led or from the adopted object it read as a
/// follower. Thread-safe: every method copies under a short lock and does no I/O.
class PoolStatisticsSlot
{
public:
    std::optional<FoldStatsHead> head() const;
    /// Whether the head shown describes `fold`.
    bool holds(AdoptedFold fold) const;
    /// Advances with every change of the slot, so a follower can tell that its read was overtaken.
    uint64_t revision() const;
    /// The leader's head after its commit adopted it; replaces any head.
    void publish(FoldStatsHead head);
    /// The leader committed a fold with no statistics.
    void clear();
    /// A follower's result for a fold it saw at `seen_revision`: `head`, or nothing shown when it is empty. Applied only
    /// when the slot did not change since; returns whether it was.
    bool settleFollowed(std::optional<FoldStatsHead> head, uint64_t seen_revision);

private:
    mutable std::mutex mutex;
    std::optional<FoldStatsHead> current TSA_GUARDED_BY(mutex);
    uint64_t current_revision TSA_GUARDED_BY(mutex) = 0;
};

/// Counters and diagnostics returned by one `runRegularRound`. These values describe work attempted or
/// observed by the round; durable `gc/state` and the fold artifacts remain the protocol state.
struct RoundReport
{
    bool acquired_lease = false;  /// false => another leader is alive; nothing else was done
    /// True iff this round deferred (re-adopted the sealed
    /// in-degree generation instead of folding). A deferred round performs no fold, no pre-CAS
    /// deletes, and no gc/state CAS -- every other RoundReport field below is meaningless/zero on it,
    /// EXCEPT `round` (below).
    bool deferred = false;
    /// The round this attempt tried, set when it defers or commits; 0 until then, so 0 without the lease.
    uint64_t round = 0;
    /// The generation of the `gc/state` this attempt committed; unset until it commits one.
    std::optional<uint64_t> committed_generation;
    uint64_t candidates = 0;      /// retired entries WRITTEN this round (absent candidates are skipped)
    /// Answers to this attempt's blob deletes, counted as each answer arrives. `deleted`: answered removed or already
    /// absent, as `CASBlobsDeleted` counts; `absent` is the part of `deleted` answered already absent.
    uint64_t deleted = 0;
    uint64_t absent = 0;
    uint64_t replaced = 0;        /// 412-saves — a health metric
    uint64_t spared = 0;          /// rows this attempt dropped because their blob is referenced again
    /// Owner-removed manifest bodies whose delete request completed, distinct from blob deletes.
    uint64_t manifests_deleted = 0;
    /// Retired-cursor pipeline observability: the pipeline's per-round transitions.
    size_t condemned = 0;         /// entries newly condemned into the retired list this round
    size_t intent_confirmed = 0;  /// rows committed `pending` this round: intent creates confirmed in this round
    size_t bodies_deleted = 0;    /// body deletes answered this round
    /// Counts each pending row with a failed `HEAD` or body-delete job, plus one per refused job enqueue.
    size_t body_delete_failed = 0;
    size_t fence_outs = 0;        /// expired mounts fenced-out by the round's heartbeat floor
    std::vector<RoundAnomaly> anomalies;   /// fold clamps surfaced this round (never wedge the round)

    /// What the fold found; left at 0 by a round that did not reach the step that computes it.
    bool deletion_suppressed = false;
    uint64_t namespaces_held = 0;
    uint64_t namespaces_in_frontier = 0;
    uint64_t namespaces_proven = 0;
    /// `pending` and `standing` rows of the seal the fold proposed; durable only once the round commits.
    uint64_t blobs_pending_delete = 0;

    /// The fold the `gc/state` adopted, as a round that did not fold saw it: deferred, or not leading.
    std::optional<AdoptedFoldSighting> adopted_fold_seen;

    /// Set by the scheduler: the attempt's id in `system.cas_gc_log` and its duration.
    String round_attempt_id;
    uint64_t duration_microseconds = 0;

    /// Record a fold/recheck anomaly (a clamped cursor). Surfacing, never throwing.
    void recordAnomaly(const RootNamespace & ns_, uint64_t shard_, const ManifestId & id_, const char * reason_)
    {
        anomalies.push_back(RoundAnomaly{.ns = ns_, .shard = shard_, .id = id_, .reason = reason_});
    }

    /// Return whether this report already contains an anomaly for the specified namespace and shard.
    bool hasAnomaly(const RootNamespace & ns_, uint64_t shard_) const
    {
        for (const RoundAnomaly & a : anomalies)
            if (a.ns.string() == ns_.string() && a.shard == shard_)
                return true;
        return false;
    }
};

/// The `system.cas_gc_log` status of a round that returned.
GcRoundLogRecord::Status roundVerdict(const RoundReport & report);

/// The `system.cas_gc_log` status of a rebuild round that returned: `NotLeader` when another leader held the lease,
/// `Ok` when the baseline was installed, `Failed` when the rebuild refused.
GcRoundLogRecord::Status rebuildRoundVerdict(const RebuildReport & rebuild);

/// Columns of `SYSTEM CAS GC RUN` (after `disk_name`). The gauges of a round
/// are `NULL` unless the round led and folded.
std::span<const ReportField<RoundReport>> roundReportFields();

/// One phase of one GC round. Pure data with no Interpreters dependency -- the same discipline
/// `GcRoundLogRecord` follows, so the round engine can be instrumented without linking the system-log
/// machinery. `CasGcScheduler` converts it into one `PhaseFinish` row of
/// `system.cas_gc_log`.
///
/// DELIBERATELY NO VERB COLUMNS. `profile_events` is this phase's delta of the round attempt's thread
/// group counters, so `ProfileEvents['S3ListObjects']` on a `Phase` row answers "which phase burns the LIST
/// budget" with no schema invention; `metrics` carries only the semantic counts a phase computes for
/// itself and no counter can supply.
///
/// This lives in `CasGc.h` rather than next to `GcRoundLogRecord` in `CasGcScheduler.h` because
/// `Cas::Gc` holds the sink as a member, and `CasGcScheduler.h` already includes this header -- putting
/// it there would make the include cycle.
struct GcPhaseRecord
{
    GcPhase kind = GcPhase::AcquireLease;
    GcRoundKind round_kind = GcRoundKind::Folding;
    /// `gcPhaseName(kind)`; `GcPhaseTimer` is the only writer of a record, so the two cannot disagree.
    String phase;
    UInt64 duration_us = 0;
    /// An exception ended the phase; `metrics` holds the keys set before it.
    bool failed = false;
    std::map<String, UInt64> metrics;
    std::map<String, UInt64> profile_events;   /// this phase's ProfileEvents delta
};

/// Where a phase record goes. Installed for the duration of one round by `CasGcScheduler`; empty
/// elsewhere (a unit test driving `Gc` directly emits nothing).
using GcPhaseSink = std::function<void(const GcPhaseRecord &)>;

class GcPhaseTimer;

/// Receives what the round in flight does now, for `system.cas_gc`. Called by the round's thread only. Borrowed:
/// `CasGcScheduler` installs it around one `runRegularRound`, like the phase sink.
class GcLivePublisher
{
public:
    virtual ~GcLivePublisher() = default;
    virtual void phaseStarted(GcPhase phase, GcRoundKind round_kind) = 0;
    virtual void phaseEnded() noexcept = 0;
    /// The round number the round works toward, once the lease is held.
    virtual void roundNumberKnown(UInt64 round) noexcept = 0;
    /// The progress of the phase in flight; replaces what the phase published before.
    virtual void phaseProgress(std::optional<UInt64> done, std::optional<UInt64> total,
                               std::initializer_list<std::pair<std::string_view, UInt64>> keys) noexcept = 0;
    /// The GC lease owner this round read, and when this server last saw that owner advance its lease or its
    /// heartbeat; empty after the owner changed.
    virtual void leaderObserved(UInt128 owner, std::optional<std::chrono::system_clock::time_point> last_progress) noexcept = 0;
};

/// Where `GcPhaseTimer` reports. Either part may be empty.
struct GcPhaseHooks
{
    GcPhaseSink sink;
    GcLivePublisher * live = nullptr;
    /// The kind of the round whose phases run now; set by the round entry points.
    GcRoundKind round_kind = GcRoundKind::Folding;
};

/// The round attempt a GC row of `system.cas_log` belongs to. Built once per `runRegularRound` and passed by
/// const reference to every emitter of the round.
struct GcEventRound
{
    /// The scheduler's id of the attempt, the `gc_round_attempt_id` of its `system.cas_gc_log` rows. Empty when no scheduler
    /// runs the round.
    String round_attempt_id;
    /// The round the attempt works toward.
    UInt64 round_number = 0;

    void stamp(CasEvent & event) const
    {
        event.gc_round_attempt_id = round_attempt_id;
        event.gc_round_number = round_number;
    }
};

/// What one `Gc::cleanupRefObjects` pass did and why it ended. All zero when the pass did not run.
struct RefCleanupPassStats
{
    uint64_t objects_planned = 0;
    uint64_t objects_deleted = 0;
    /// Namespaces refused because their own catalog row or life changed; the pass went on.
    uint64_t namespaces_skipped = 0;
    bool stopped_lease_moved = false;
    bool stopped_authority_unverified = false;
};

/// The round's one hint enumeration of `cas/ns/stream/`, taken before the defer decision and consumed by
/// everything downstream: the DEFER signal (`changed_shards`), and — on a folding round — the strict
/// grouping the fold works from (`keys`, regrouped by `groupRefKeys`).
///
/// It is a HINT, never a census. The fold's intake walks the ref chain by exact key in successor order
/// (`refChainSuccessor`), so an id this enumeration omits is still folded, and the round listing the
/// prefix a second time would buy the intake nothing.
struct RefScanSummary
{
    size_t changed_shards = 0;                          /// tables with a log above their sealed cursor
    std::vector<String> keys;                           /// every listed key, verbatim, for the fold's strict grouping
    std::set<NamespaceLifePhysicalId> listed_lives;     /// every parsed stream kind, classified by the later catalog cut
    std::map<NamespaceLifePhysicalId, std::set<RefTxnId>> logs_by_life;
    std::map<NamespaceLifePhysicalId, RefTxnId> max_log_by_life;
    /// The validated adopted parent's rows read for this scan. They enrich the one walk plan built
    /// after the catalog cut; the fold consumes that plan instead of reading them into a second one.
    std::map<UInt128, RefLifeFoldState> parent_ref_lives;
    /// Listed ids absent from the `RoundInput` catalog cut are inert dead-life debris.
    size_t dead_life_debris = 0;
};

class RefPlan;
class RoundInput;
struct NamespaceJanitorResult;
RefPlan buildRefWalkPlan(RoundInput && round_input);

namespace tests
{
RefPlan buildRefWalkPlanForTest(RefScanSummary ref_scan, CasRefCatalog::Snapshot catalog_cut);
class GcRoundPlanSignatureAccess;
/// Runs `probe` where planning decodes a ref-log body it read, so a test can throw from inside the decode.
/// Empty clears it.
void setPlannedRecordDecodeProbeForTest(std::function<void()> probe);
/// Runs `probe` where the fold's ordered walk decodes a ref-log body, before the decode. Empty clears it.
void setWalkRecordDecodeProbeForTest(std::function<void()> probe);
}

/// The one owned observation boundary between the reconciled hot LIST and every ref-plan consumer.
/// `Gc` constructs it from the completed hot LIST and its later catalog cut, then the sole builder
/// moves those observations into a `RefPlan`. The scan is never separately pairable with a plan
/// downstream.
class RoundInput
{
public:
    RoundInput(const RoundInput &) = delete;
    RoundInput(RoundInput &&) = default;
    RoundInput & operator=(const RoundInput &) = delete;
    RoundInput & operator=(RoundInput &&) = delete;

private:
    friend class Gc;
    friend RefPlan buildRefWalkPlan(RoundInput && round_input);
    friend RefPlan tests::buildRefWalkPlanForTest(RefScanSummary ref_scan, CasRefCatalog::Snapshot catalog_cut);

    RoundInput(RefScanSummary ref_scan_, CasRefCatalog::Snapshot catalog_cut_)
        : ref_scan(std::move(ref_scan_)), catalog_cut(std::move(catalog_cut_))
    {
    }

    RefScanSummary ref_scan;
    CasRefCatalog::Snapshot catalog_cut;
};

struct RefWalkPlanRow
{
    NamespaceLifeId life;
    RefLifeFoldState fold_state;
    std::optional<uint64_t> removal_started_round;
    bool has_parent_fold_state = false;
    std::optional<RefTxnId> tail_observation;
};

/// Diagnostic-only classification of a catalog `Removing` life against the adopted round. Returns
/// no value before the threshold, when terminal cleanup evidence exists, or for a non-removing row.
/// It performs no I/O and changes no round decision.
std::optional<String> stuckRemovalWarning(
    const RefWalkPlanRow & row, uint64_t current_round, uint64_t threshold_rounds,
    const Layout & layout);

/// A frozen catalog-built row set. Enrichment is exposed only through exact lookup; there is no
/// `operator[]`, insertion method, or mutable row map through which a hint, parent, hold, or checkpoint
/// can mint a logical life.
class RefPlan
{
public:
    RefPlan(const RefPlan &) = delete;
    RefPlan(RefPlan &&) = default;
    RefPlan & operator=(const RefPlan &) = delete;
    RefPlan & operator=(RefPlan &&) = delete;

    bool contains(const UInt128 & life_id) const { return rows.contains(life_id); }
    const RefWalkPlanRow & row(const UInt128 & life_id) const { return rows.at(life_id); }
    std::set<UInt128> lifeIds() const;
    std::vector<NamespaceLifeId> lives() const;
    const RefScanSummary & refScan() const { return ref_scan; }
    const CasRefCatalog::Snapshot & catalogCut() const { return catalog_cut; }
    std::map<UInt128, RefLifeFoldState> parentFoldStates() const;
    std::map<UInt128, RefLifeFoldState> successorFoldStates() const;
    size_t size() const { return rows.size(); }
    size_t changedRows() const;
    uint64_t droppedParentRows() const { return dropped_parent_rows; }
    uint64_t droppedListedLives() const { return dropped_listed_lives; }
    uint64_t droppedTails() const { return dropped_tails; }

private:
    friend RefPlan buildRefWalkPlan(RoundInput && round_input);

    RefPlan(RefScanSummary ref_scan_, CasRefCatalog::Snapshot catalog_cut_)
        : ref_scan(std::move(ref_scan_)), catalog_cut(std::move(catalog_cut_))
    {
    }
    RefScanSummary ref_scan;
    CasRefCatalog::Snapshot catalog_cut;
    std::map<UInt128, RefWalkPlanRow> rows;
    uint64_t dropped_parent_rows = 0;
    uint64_t dropped_listed_lives = 0;
    uint64_t dropped_tails = 0;
};

/// Builds the one authoritative ref-life key set used by ordinary GC and healthy `REBUILD`.
/// Adapters run only after the catalog loop has frozen that set and attach observations by `at`-style
/// lookup; unknown, absent, or `Creating` ids are counted and dropped.
/// APPLY-LEDGER PROBE — end-to-end transaction accounting for ONE round. Round-local, never persisted.
///
/// The naive "intended vs applied" counter pair is VACUOUS: in the intake both counts increment in the
/// same basic block, so they cannot differ. This ledger separates them across the whole pipeline
/// instead — a transaction is `committed` when the intake merges its staged buffers, `produced` when
/// it emitted at least one `BlobDelta`, and `applied` only when a shard reducer actually CONSUMED one
/// of its deltas. A delta lost between the intake and a reducer (routing across gc shards, a skipped
/// bucket, a future filter) leaves a committed+produced transaction unapplied.
///
/// Marking happens at reducer CONSUMPTION, not at run flush: the in-degree model is a SET, so an
/// unmatched `-1` and a duplicate `+1` legitimately vanish inside the reducer and a flush-side mark
/// would fire on healthy rounds. Loss INSIDE the reducer's own set collapse is a different class,
/// covered by `CASGCUnmatchedRemoveDeltas` and by the mirror safety test in
/// `gtest_cas_holey_list_detector.cpp`; the apply-ledger probe does not claim it.
///
/// SINGLE-THREADED: the shard reducers run sequentially on the fold thread (`Gc::fold`), so `applied`
/// needs no synchronisation. A future parallel reducer must revisit this.
struct TxnApplyLedger
{
    std::vector<RefTxnId> txns;        /// ordinal -> the log id
    std::vector<String> namespaces;    /// ordinal -> namespace, for the failure message
    std::vector<uint8_t> produced;     /// this transaction emitted >= 1 BlobDelta
    std::vector<uint8_t> committed;    /// this transaction folded fully and merged into the round buffers
    /// >= 1 of this transaction's deltas was consumed by a reducer. Public and written through a raw
    /// pointer by `foldDeltasIntoGeneration`: that write sits in a loop over potentially millions of
    /// rows, where a `std::function` hop is not free.
    std::vector<uint8_t> applied;

    /// Open a transaction and return its round-local ordinal.
    uint32_t open(const RootNamespace & ns, const RefTxnId & id)
    {
        const uint32_t ordinal = static_cast<uint32_t>(txns.size());
        txns.push_back(id);
        namespaces.push_back(ns.string());
        produced.push_back(0);
        committed.push_back(0);
        applied.push_back(0);
        return ordinal;
    }
    void markProduced(uint32_t ordinal) { produced[ordinal] = 1; }
    void markCommitted(uint32_t ordinal) { committed[ordinal] = 1; }
    void markApplied(uint32_t ordinal) { applied[ordinal] = 1; }

    /// Ordinals that were committed AND produced deltas but whose deltas never reached a reducer.
    /// Empty on a healthy round.
    std::vector<uint32_t> unapplied() const
    {
        std::vector<uint32_t> out;
        for (uint32_t i = 0; i < txns.size(); ++i)
            if (committed[i] && produced[i] && !applied[i])
                out.push_back(i);
        return out;
    }
};

/// Default of `gc_blob_delete_max_keys_in_flight`: what AWS S3 takes on a fresh prefix without refusing whole requests.
inline constexpr size_t kBlobKeysInFlightDefault = 3072;
/// Answered regular requests a ceiling holds after a bad answer. Each bad answer makes the next hold four times longer,
/// within these bounds.
inline constexpr size_t kBlobChunkCeilingHoldMin = 256;
inline constexpr size_t kBlobChunkCeilingHoldMax = 4096;
/// Fewest workers of a wave that runs trial rounds: fewer leave too few regular requests beside the trial ones.
inline constexpr size_t kBlobTrialMinWorkers = 8;
/// Trial requests in flight per tried size.
inline constexpr size_t kBlobTrialWorkersPerSize = 2;
/// Answered regular requests after a round that moved nothing before the next round, and after a move before a verdict
/// may move the size back.
inline constexpr size_t kBlobTrialPause = 256;
/// Provisional, fitted to the time per key of AWS S3 and RustFS: answers per tried size that end a round, the factor
/// to the larger tried size, and the share of the regular time per key a tried size must not exceed to win.
inline constexpr size_t kBlobTrialSamples = 4;
inline constexpr size_t kBlobTrialStep = 4;
inline constexpr uint64_t kBlobTrialWinNumerator = 4;
inline constexpr uint64_t kBlobTrialWinDenominator = 5;
/// Answers of regular requests of the whole current size, taken during a round, that the round waits for besides the
/// trial answers: tried sizes that answer fast would otherwise end the round before any regular request answered.
inline constexpr size_t kBlobTrialRegularSamples = 8;

/// Keys per conditional blob-delete request. All workers send the current size, which starts at the configured value.
/// On a large wave with enough workers a trial round sends a few requests of two other sizes beside the regular ones,
/// `kBlobTrialStep` times the size and one key, and moves the size to a tried size whose time per key is clearly lower.
/// A bad answer (slower than half the attempt timeout, a retryable per-key error, or a retryable failure of the whole
/// request, a one-key request that ran out of retries included) sets a ceiling at the last size that worked below the
/// request and holds it for a number of answered regular requests. Every change of the size or the ceiling ends the
/// running round, and only a request taken after the last change says anything: a late answer of an older one is
/// ignored. Not thread-safe.
class BlobChunkSize
{
public:
    enum class Kind : uint8_t
    {
        Regular,
        TrialLarger,
        TrialSingle,
        /// The configured size again after a hold, sent by one worker while the others keep the lowered size.
        Recovery,
    };

    struct Chunk
    {
        size_t keys = 0;
        Kind kind = Kind::Regular;
        /// A regular request of the whole current size: only its answer is a sample of the current size.
        bool full = false;
        /// The number of changes of the size or the ceiling before the chunk was taken.
        uint64_t changes_at_take = 0;
        /// The trial round running when the chunk was taken.
        uint64_t round_at_take = 0;

        bool trial() const { return kind == Kind::TrialLarger || kind == Kind::TrialSingle; }
    };

    BlobChunkSize() = default;
    explicit BlobChunkSize(size_t initial_keys_, size_t max_keys_in_flight_ = kBlobKeysInFlightDefault)
        : initial_keys(initial_keys_), keys(initial_keys_), max_keys_in_flight(max_keys_in_flight_)
    {
    }

    /// Keys of a regular request: the current size within `limit`, the ceiling and the bound of the last wave.
    size_t next(size_t limit) const { return std::min(current(), std::max<size_t>(limit, 1)); }
    /// The largest size used or tried while the hold lasts, 0 when there is none.
    size_t ceiling() const { return ceiling_keys; }
    /// Answered regular requests still needed before the hold ends and the ceiling, if any, goes away.
    size_t ceilingHold() const { return hold_left; }
    /// The length of the hold the next bad answer starts.
    size_t nextHold() const { return hold_length; }
    /// Bad answers that set or lowered the ceiling.
    uint64_t lowerings() const { return ceiling_lowerings; }
    bool trialRunning() const { return larger.keys || single.keys; }

    /// Bounds the size by `limit` and by `max_keys_in_flight / workers`. A wave runs trial rounds only when it starts
    /// with `kBlobTrialMinWorkers` workers and enough of its `rows` for one; a wave that does not, sends one recovery
    /// request after a hold.
    void startWave(size_t limit, size_t workers, size_t rows);
    /// Cancels a trial round that is still running.
    void endWave() { endRound(); }

    /// Takes the next request when `available` keys can go into one request, a worker's even share of the wave is
    /// `share` keys and `keys_left` keys wait in the queue. Starts a trial round when one is due. Every chunk taken must
    /// end in exactly one of the calls below.
    Chunk take(size_t available, size_t share, size_t keys_left);

    /// The store answered every key after `elapsed`. Over half of `attempt_timeout_ms` is a bad answer.
    void onAnswered(const Chunk & chunk, std::chrono::microseconds elapsed, uint64_t attempt_timeout_ms);
    /// The whole request failed in the store or the transport: a bad answer. Returns the most keys a request may carry
    /// when the chunk's keys are sent again.
    size_t onFailed(const Chunk & chunk);
    /// The store answered some keys and returned a retryable error for the others: a bad answer.
    void onPartlyAnswered(const Chunk & chunk);
    /// The chunk ended without telling anything about the size: a final failure that a retry would repeat, or its
    /// worker failed. After a recovery request the next one waits for the end of a hold.
    void onAbandoned(const Chunk & chunk);

private:
    /// Elapsed time and keys of the answers a trial round measured for one size. A sample counts at most `kMaxSampleUs`
    /// (about 12 days): with at most `kBlobTrialSamples` answers per tried size and fewer than 2^64 regular answers,
    /// every product of the verdict stays below 2^128.
    struct Sums
    {
        static constexpr uint64_t kMaxSampleUs = 1ULL << 40;

        unsigned __int128 elapsed_us = 0;
        unsigned __int128 keys = 0;

        void add(uint64_t elapsed, uint64_t chunk_keys);
    };
    /// One tried size of a round; `keys` is 0 when the round skips it or no round runs.
    struct Arm
    {
        size_t keys = 0;
        Sums sums;
        size_t taken = 0;
        size_t answered = 0;
    };

    size_t initial_keys = 1;
    size_t keys = 1;
    /// A heuristic for one GC; other traffic shares the store.
    size_t max_keys_in_flight = kBlobKeysInFlightDefault;
    size_t wave_limit = std::numeric_limits<size_t>::max();
    size_t wave_bound = std::numeric_limits<size_t>::max();
    size_t wave_workers = 1;
    /// Whether the running wave runs trial rounds.
    bool wave_trials = false;
    uint64_t changes = 0;

    size_t ceiling_keys = 0;
    size_t hold_left = 0;
    size_t hold_length = kBlobChunkCeilingHoldMin;
    uint64_t ceiling_lowerings = 0;
    /// The ceiling the last hold removed, until `kBlobChunkCeilingHoldMin` clean regular requests above it reset
    /// `hold_length`.
    size_t old_ceiling = 0;
    size_t clean_above_old_ceiling = 0;
    /// The size the last verdict moved from, 0 when the last change of the size was not a verdict.
    size_t moved_from = 0;
    /// Regular answers still needed before a verdict may move the size the other way than the last one.
    size_t reversal_guard_left = 0;
    /// The last hold ended below the configured size and no recovery request was taken since.
    bool recovery_due = false;
    /// Trial and recovery requests in flight by kind, whatever round took them: only the end of a request frees its slot.
    std::array<size_t, 4> in_flight{};

    uint64_t rounds = 0;
    size_t pause_left = 0;
    Arm larger;
    Arm single;
    Sums regular;
    size_t regular_answered = 0;

    size_t current() const;
    bool fresh(const Chunk & chunk) const { return chunk.changes_at_take == changes; }
    bool inRunningRound(const Chunk & chunk) const { return trialRunning() && chunk.round_at_take == rounds; }
    Arm & armOf(const Chunk & chunk) { return chunk.kind == Kind::TrialLarger ? larger : single; }
    size_t & inFlight(Kind kind) { return in_flight[static_cast<size_t>(kind)]; }
    size_t largerTrialKeys() const;
    /// Keys a wave must still hold to admit a trial round around the current size.
    size_t trialAdmissionKeys() const;
    void startRoundIfDue(size_t keys_left);
    void endRound();
    /// Frees the slot of a trial or recovery request; every end of a request calls it once.
    void release(const Chunk & chunk);
    void countRegularAnswer(const Chunk & chunk, uint64_t elapsed_us);
    void countTrialAnswer(const Chunk & chunk, uint64_t elapsed_us);
    bool roundComplete() const;
    void decideRound();
    /// The only writer of `keys` and `ceiling_keys`. Ends the running round and makes every request in flight stale.
    /// `verdict_from` is the size a verdict moves from, 0 for any other change; a change of the ceiling alone keeps the
    /// last verdict.
    void change(size_t new_keys, size_t new_ceiling, size_t verdict_from = 0);
    void onBadAnswer(const Chunk & chunk);
    void endHold();

    /// A wave without trial rounds has no other way back to the configured size after a hold. One request of that size
    /// goes out per hold while the others keep the lowered size, so a store that refuses it costs one request per hold.
    size_t recoveryKeys(size_t fits) const;
    void onRecoveryAnswered(const Chunk & chunk);
};

/// Leader-paced regular GC: one pass per round — heartbeat
/// ack floor -> fold (two-cursor merge) -> pre-CAS deletes of previously-published pending
/// entries -> single `gc/state` CAS -> post-CAS cleanup/trim, over the root-local part-manifest model. The lease is work deduplication only —
/// every step is idempotent and split-brain-safe (monotone `gc/state`, append-by-unique-path retire and
/// outcome logs, exact-token deletes). These properties mean that a stale leader can duplicate work but
/// cannot roll back state or delete a newer object incarnation; the safety argument does not depend on
/// the lease being perfectly exclusive.
///
/// LEASE / STEAL WINDOW. The lease lives inside
/// `gc/state` as {owner, seq} and moves only by CAS on the whole `gc/state` object. The
/// `acquireOrRenewLease` method implements the observation, renewal, and steal protocol.
///
/// NOT thread-safe: one pacing thread drives a Gc instance. gc_id uniqueness across instances
/// (a random u128) is a CALLER obligation — duplicate ids make two leaders indistinguishable.
class Gc
{
    friend class tests::GcRoundPlanSignatureAccess;

public:
    /// `now_ms_fn` returns wall-clock milliseconds since the Unix epoch. GC uses it to timestamp
    /// orphan manifest sweep completion, decide when another traversal may start, and timestamp
    /// heartbeat diagnostics. `mono_ms_fn` defaults to `Pool::bootMsNow` and measures elapsed time
    /// on this server for the heartbeat fence-out threshold and per-round work deadlines.
    ///
    /// `log_` is the logger every round-engine log line is emitted through; pass a disk/srid-scoped
    /// logger (e.g. `CasGcScheduler`'s own `log`, built from a `fmt::format("{}::...", storage_path)`
    /// name) so a multi-disk process's GC logs are attributable. Defaults to the process-global
    /// `getLogger("CasGc")` for callers with no natural scope of their own (tests, one-shot commands).
    Gc(PoolPtr store_, UInt128 gc_id_, std::function<uint64_t()> now_ms_fn_ = {},
       std::function<uint64_t()> mono_ms_fn_ = {}, LoggerPtr log_ = nullptr);

    /// The time slice of one round's ref intake, on `mono_ms_fn`. It cuts only pass 2; planning and pass 1 run to
    /// their end, and their time counts against it.
    static constexpr uint64_t kRefIntakeBudgetMs = 30 * 60 * 1000;

    /// The ref-log bodies one round keeps from planning for its walk, summed over all lives. A body that
    /// does not fit is read again by the walk.
    static constexpr size_t kRefPlanRetainedBytes = 64ULL << 20;

    /// One full round. Returns acquired_lease=false (nothing else done) if another leader is alive.
    /// `on_lease_acquired`, if set, is invoked ONCE, synchronously, immediately after the lease is
    /// acquired/renewed and BEFORE the (potentially long) fold begins - the scheduler uses this to
    /// mark itself leader and fire the first advisory heartbeat pulse right away: a new
    /// leader's first round must not run unprotected for the whole fold before the pacing thread's
    /// post-round bookkeeping would otherwise have set it). Never called when the lease is not held;
    /// exceptions from the callback propagate like any other round failure (the caller is expected to
    /// keep it advisory/non-throwing, matching pulseHeartbeat's own contract).
    ///
    /// `allow_steal` (default true — the paced background loop's semantics, unchanged): gates the
    /// observation-window protocol's steal branch (see acquireOrRenewLease). The window's safety
    /// argument requires the two observations that flag an incumbent "frozen" to be spaced by real
    /// wall time (>= the heartbeat cadence H) so a live incumbent gets a chance to pulse in between —
    /// a guarantee only the loop's own interval-paced ticks provide. A caller with no such guarantee
    /// (e.g. a manual `SYSTEM ... GC` command, where two calls can land microseconds apart) must pass
    /// `false`: it may still acquire a FREE lease or renew ITS OWN, but never executes the steal CAS —
    /// dead-incumbent recovery stays the loop's job.
    ///
    /// `policy` is the destructive gate's universe seam — see `UniversePolicy`. Production passes
    /// nothing; a test whose subject is the suppressed gate passes `StageA_Suppressed` here, which is
    /// the only way to reach that posture.
    /// `progress` (optional) is the caller's window into a round that THROWS: the round accumulates its
    /// report directly in `*progress` (reset at entry) as each phase completes, so on an exception the
    /// caller still sees everything the round durably did before it died -- `round` is stamped only
    /// after the round's single `gc/state` CAS commits, so `progress->round != 0` on a failed round
    /// proves the round committed and died in the post-CAS tail. On the success path `*progress` equals
    /// the returned report.
    /// `round_attempt_id` goes into `GcEventRound::round_attempt_id` of every `system.cas_log` row the round writes.
    RoundReport runRegularRound(std::function<void()> on_lease_acquired = {}, bool allow_steal = true,
                                UniversePolicy policy = UniversePolicy::kDefault,
                                RoundReport * progress = nullptr, const String & round_attempt_id = {});

    /// Advisory heartbeat: bump <prefix>/gc/hb to {gc_id, hb_seq+1}. Best-effort (a lost CAS is
    /// harmless — the next pulse retries). Touches NO Gc instance state. Static by design.
    static void pulseHeartbeat(Pool & store, UInt128 gc_id);


    /// The state of the row that makes a blob eligible, as `cas-gc-dryrun` prints it in `blob_state`.
    enum class PreviewBlobState : int8_t
    {
        Unreachable = 1,
        Standing = 2,
        Pending = 3,
        Candidate = 4,
    };

    /// The `reason_code` of a shard line of `cas-gc-dryrun`.
    enum class PreviewReason : int8_t
    {
        None = 0,
        GCRunCorrupted = 1,
    };

    /// One deletion that the next regular round would preview, with the state that makes it eligible. This is
    /// diagnostic data only and does not carry the durable token or authorization for a delete by itself.
    struct PreviewEntry
    {
        ObjectKind kind = ObjectKind::Blob;
        BlobRef ref{};
        String key;             /// the body's key; for `Standing`, whose body is gone, the key of its deletion intent
        /// Stored size of the incarnation GC observed, envelope included for body rows: for `Pending` and
        /// `Candidate`, the body as it was when the row was written (a recorded size can be carried into a new row
        /// after the body changes); for `Unreachable`, the body now; for `Standing`, the canonical deletion intent
        /// record, whether or not its key exists. The body at `key` may have changed or gone since.
        uint64_t size = 0;
        PreviewBlobState state = PreviewBlobState::Unreachable;
        PersistedEtag token;   /// stored condemn-time incarnation (empty for `Unreachable`)
        uint64_t condemn_round = 0;
    };

    /// What the preview learned about the adopted snapshot, so an empty preview can be told from an unread or damaged one.
    enum class SnapshotVerdict : uint8_t
    {
        NoBaseline,    /// gc/state absent, or generation 0 with no seal
        Adopted,       /// the seal gc/state names was read (any generation)
        SealMissing,   /// the seal read absent between two matching gc/state tokens
        Unread,        /// gc/state moved at every attempt, vanished, or went back a generation; `unread` says which
    };

    /// The first lines of the `cas-gc-dryrun` output.
    struct PreviewHeader
    {
        uint64_t blobs_previewed = 0;
        bool is_snapshot_adopted = false;
    };

    /// One line per GC shard of `gc/state`. A shard a round would refuse has no count and carries the refusal in `detail`.
    struct PreviewShardLine
    {
        uint64_t gc_shard = 0;
        std::optional<uint64_t> blobs_previewed;
        String detail;
    };

    /// The fields of the three kinds of `cas-gc-dryrun` line, in print order. A row is the tab-separated values of
    /// `previewRowFields`; the other two print `name=value`.
    static std::span<const ReportField<PreviewHeader>> previewHeaderFields();
    static std::span<const ReportField<PreviewShardLine>> previewShardFields();
    static std::span<const ReportField<PreviewEntry>> previewRowFields();

    struct DeletePreview
    {
        SnapshotVerdict snapshot = SnapshotVerdict::NoBaseline;
        /// Set only with `SealMissing`.
        String missing_seal;
        std::vector<PreviewEntry> deletes;
        /// One message per GC shard whose runs a round would refuse as corrupt, in shard order; that shard has no row in `deletes`.
        std::vector<String> refused_shards;
        /// Every shard of `gc/state` with its row count in `deletes`, or `nullopt` for a shard a round would refuse.
        std::map<uint64_t, std::optional<uint64_t>> shard_deletes;
        /// Why the snapshot was not read: `gc/state` moved at every read, or vanished while a read was confirmed. `deletes` and `refused_shards` are empty.
        String unread;

        /// The `cas-gc-dryrun` output: the header lines, one line per entry of `shard_deletes` (the message of the
        /// matching `refused_shards` entry as `detail` for `nullopt`), then the rows.
        void writeTo(std::ostream & out) const;
    };

    /// WRITE-FREE preview of the next round's deletes, derived from the DURABLE sealed in-degree
    /// generation + gc/state. Diagnostic / cross-check ONLY — its output must never feed a real delete.
    /// It reads the durable generation WITHOUT folding new owner events, so at NON-QUIESCENCE it can
    /// OVER-REPORT a blob a since-landed publish re-referenced (the real round folds first and spares
    /// it). The {preview} ⊆ {genuinely-unreachable} guarantee holds ONLY at quiescence. No CAS/delete.
    DeletePreview previewDeletes();

    /// The baseline rebuild. Recomputes the in-degree snapshot from raw owner state (committed refs and live
    /// precommits), mints round/generation above every surviving ack/number, publishes EMPTY retired lists, and
    /// CASes gc/state. Live-conservative; fail-closed refusals. A readable `gc/state` is replaced only with `force`.
    /// With an adopted seal, a life without a hold is counted at its cursor and keeps it, so the next fold applies the
    /// records after it; a life new since that seal has a zero cursor and no owners there. A held life, one whose
    /// records after the cursor cannot be read or name a removed manifest the next fold would hold or throw on, and
    /// every life without an adopted seal are counted at the end of the chain; what was removed before that end and
    /// after the life's last fold is never reclaimed. A committed owner at the end with a missing manifest refuses.
    /// Throws a retry-later error when a round committed after the rebuild read the adopted seal.
    ///
    /// A refusal over a readable state without `force`, or over a lease held elsewhere, writes nothing under `gc/gen/`.
    /// A refusal over a missing manifest can leave the runs flushed before it, and a refused commit leaves the runs, the
    /// seal and the statistics object. No `gc/state` adopts them, and the retention prune deletes them with their generation.
    ///
    /// It runs as a round of the scheduler that holds the GC lease: the lease is this instance's and is
    /// never stolen, and `on_lease_acquired` runs once it is renewed, as in `runRegularRound`. The round shares the
    /// phases of a regular round and the pool statistics object, and sends no delete. A true stop signal ends it with
    /// nothing committed. `progress` receives the lease verdict, the mounts fenced and, once committed, the round.
    RebuildReport runRebuildRound(bool force, std::function<void()> on_lease_acquired, RoundReport * progress,
                                  const String & round_attempt_id);

    /// Install (or clear) the per-phase sink for the round that is about to run. `CasGcScheduler`
    /// installs it around one `runRegularRound` and clears it afterwards, so the sink never outlives the
    /// scheduler locals it captures. Not thread-safe, like the rest of `Gc`: one pacing thread drives one
    /// instance, and the scheduler holds `gc_round_mutex` across both the install and the round.
    void setPhaseSink(GcPhaseSink sink) { phase_hooks.sink = std::move(sink); }

    /// Install (or clear) the live publisher of the round that is about to run, like `setPhaseSink`.
    void setLivePublisher(GcLivePublisher * publisher) { phase_hooks.live = publisher; }

    /// Install (or clear) the stop signal of the rounds that follow, like `setPhaseSink`. The drain, the pre-listing
    /// poll and the pages of the mount-slot and ref listings throw `ABORTED` and set `roundStopObserved`. During
    /// intake, a stop ends reads and suppresses deletion. Reduce and commit still run. Checkpoint reads and cold cursor resolution of a regular round do not poll; a rebuild
    /// polls before each checkpoint read and ends the retries of its reads at the stop. The callback may run
    /// under a CAS mutex and on the read-ahead workers of a rebuild, so it must be thread-safe and lock-free or take
    /// only a leaf lock.
    void setStopSignal(std::function<bool()> signal) { stop_signal = std::move(signal); }

    /// Whether the stop signal ended the current or last round: a regular round that found it true before or during its hot listing,
    /// or a rebuild that observed it at a check, in a worker, or as the cause of a transient failure.
    bool roundStopObserved() const { return round_stop_observed.load(); }

    /// The pool statistics head this server shows. The only member of `Gc` other threads may use.
    PoolStatisticsSlot & poolStatistics() { return pool_statistics; }
    const PoolStatisticsSlot & poolStatistics() const { return pool_statistics; }

    /// Keys per GC write-once delete request: `gc_bulk_delete_chunk_keys` capped by the storage's batch
    /// limit, clamped to [1, `kBulkDeleteMaxKeys`] because an empty request would never advance.
    size_t bulkDeleteChunkKeys() const;
    /// Keys of the next regular conditional blob-delete request: the current size of this `Gc`, capped by
    /// `gc_bulk_delete_chunk_keys`, the storage limit and the bound of the last wave, at least 1.
    size_t conditionalDeleteKeysPerChunk() const;
    /// The largest conditional blob-delete request used or tried while a hold lasts, 0 when there is none.
    size_t conditionalDeleteKeysCeiling() const;
    /// `gc_bulk_delete_chunk_keys` capped by the storage's conditional batch limit, in [1, `kBulkDeleteMaxKeys`].
    size_t conditionalDeleteKeyLimit() const;
    /// TEST SEAM: forgets what the earlier requests taught and starts again at `keys` keys per request, as a `Gc` with
    /// `gc_blob_delete_initial_chunk_keys = keys` does.
    void setConditionalDeleteKeysPerChunkForTest(size_t keys)
    {
        std::lock_guard lock(blob_chunk_mutex);
        blob_chunk_size = BlobChunkSize(keys, store->poolConfig().gc_blob_delete_max_keys_in_flight);
    }
    /// TEST SEAM: the monotonic microsecond clock that times blob delete requests and their wave. Called by every worker.
    void setBlobDeleteClockForTest(std::function<uint64_t()> mono_us_fn_) { mono_us_fn = std::move(mono_us_fn_); }
    /// TEST SEAM: called under the wave's lock, on the worker's thread, when the worker takes a chunk (`ended` false) and
    /// when the chunk ends (`ended` true). Must not throw.
    void setBlobChunkHookForTest(std::function<void(const BlobChunkSize::Chunk &, bool ended)> hook)
    {
        std::lock_guard lock(blob_chunk_mutex);
        blob_chunk_hook = std::move(hook);
    }

    /// Deletes intent keys in requests of `bulkDeleteChunkKeys` keys, one by one on a store without batch
    /// delete. An absent key is success; a refused or unanswered request throws naming a key of its chunk.
    /// `delivered`, when set, holds the leading keys of whole chunks already deleted, also when this throws.
    void sendIntentDeletes(CasOperation & op, const std::vector<WriteOnceKey> & keys, size_t * delivered = nullptr);

    void setRebuildEdgeBudgetForTest(uint64_t n) { rebuild_edge_budget_override = n; }

    /// TEST SEAM: the object cap a fold seal is written against; 0 keeps the format's cap.
    void setFoldSealObjectCapForTest(uint64_t cap) { fold_seal_object_cap_for_test = cap; }

    /// TEST SEAM: disable the round's journal trim so a folded event stays in the journal
    /// across rounds — exactly the lazy-trim / partial-trim-after-crash condition under which the
    /// next round's fold MUST recover the exact sealed cursor (else it re-folds the event and double-counts
    /// blob in-degree). Production never calls this; trim is always enabled.
    void setTrimEnabledForTest(bool enabled) { trim_enabled = enabled; }

    /// Fires once, synchronously, right after `listRefPrefix`'s hot-scan catalog `GET`
    /// (`CasRefCatalog::read`) returns -- the exact instant the round's catalog cut is taken, before
    /// the round does anything else with it. Lets a test land a real namespace birth (through the
    /// production writer path) in the window between that cut and the round's later destructive work,
    /// driving the interleaving deterministically instead of relying on real thread scheduling. Empty
    /// (no-op) in production, mirroring `CasRefCatalog::setCreateNamespaceStep1PreReadHookForTest`.
    void setPostHotScanCatalogReadHookForTest(std::function<void()> hook)
    {
        post_hot_scan_catalog_read_hook_for_test = std::move(hook);
    }

    /// The places inside `runRegularRound` where the round-point test hook runs.
    enum class RoundPointForTest : uint8_t
    {
        /// After the catalog read that fixes the round's universe, before any namespace is walked.
        AfterCatalogRead,
        /// After the last intake setup read, before the first manifest read. Once per folding round.
        AfterDiscovery,
        /// After one namespace's walk in pass 1 or pass 2, before the next walk.
        AfterNamespaceWalk,
        /// After the last intake read and the `gc/state` validation, before the intent sweep and the reduce.
        AfterIntake,
        /// After the fold seal is written, before the statistics object.
        AfterFoldSeal,
        /// After the round's deletes, before its `gc/state` commit.
        AfterRequestsBeforeCommit,
    };

    struct RoundPointSiteForTest
    {
        RoundPointForTest point;
        /// `AfterNamespaceWalk` only: the pass (1 or 2) of the walk, the namespace just walked, and the namespace
        /// walked next, in the same pass or, after the last walk of pass 1, first in pass 2 (empty when none).
        uint8_t pass = 0;
        String walked;
        String next;
    };

    /// Runs `hook` synchronously on the round thread at every `RoundPointForTest` of every later round, with no
    /// lock of this object held, so it may write through the pool or run another leader's round. Empty in
    /// production.
    void setRoundPointHookForTest(std::function<void(const RoundPointSiteForTest &)> hook)
    {
        round_point_hook_for_test = std::move(hook);
    }

    /// Pool statistics steps a test can make fail, to show that no statistics failure ends a round.
    enum class StatisticsStepForTest : uint8_t
    {
        /// The checksum of the bytes of a fold seal.
        SealChecksum,
        /// One GC shard's input to the statistics of a fold.
        ShardInput,
        /// The counts of the `WritePoolStatistics` row.
        PhaseMetrics,
        /// The log line of a statistics failure.
        FailureReport,
        /// One step of the pool payload sums: a log's manifest figures, a shard's blob figures, or the composition.
        SealSums,
    };

    /// Runs `hook` on the round thread at every `StatisticsStepForTest` of every later round, inside the step, so an
    /// exception it throws is a failure of that step. Empty in production.
    void setStatisticsStepHookForTest(std::function<void(StatisticsStepForTest)> hook)
    {
        statistics_step_hook_for_test = std::move(hook);
    }

    /// Runs `hook` on the round thread where a round records the counts of its `ReconcileNamespaceCatalog` row, so an
    /// exception it throws is a failure of that record. Empty in production.
    void setReconcileMetricsHookForTest(std::function<void()> hook) { reconcile_metrics_hook_for_test = std::move(hook); }

    /// Where the next round's intent creates and redeletes resume.
    std::pair<std::optional<RotatingBudget::RunPosition>, std::optional<RotatingBudget::RunPosition>> resumePositionsForTest() const
    {
        return {creates_resume_after_, redeletes_resume_after_};
    }

    /// How many lives the fold remembers the successor of its cursor for.
    size_t refFoldMemoSizeForTest() const { return ref_fold_memo.size(); }

    /// Replaces the clock of the fold's intake family accounting, so a test can assert exact durations.
    void setIntakeClockForTest(UInt64 (*clock)() noexcept) { intake_clock_ns = clock; }

    /// Replaces `kRefPlanRetainedBytes`, so a test can make the walk read again what planning read.
    void setRefPlanRetainedBytesForTest(size_t bytes) { ref_plan_retained_bytes = bytes; }

    /// Abandoned-precommit cleanup belongs to the writer: it appends exact `owner_transition` removals in
    /// ref logs. GC never invents a ref transition, because doing so could make the fold disagree with the
    /// writer's durable ownership history.

    /// DELETE-SITE INVARIANT: the round's `DeleteScheduledBlobs` phase in `runRegularRound` holds the ONLY content (blob
    /// reachability) delete in the whole core, restricted to rows the adopted state published `pending`.
    /// The recheck's manifest-body exact-token delete (after its decrements are sealed), the retired-set
    /// drop, the resume path (GC metadata), dropNamespace (verbatim files), and the capability probe
    /// (throwaway keys) remove non-content objects they own. Adding a second content-delete site is a
    /// protocol defect.

private:
    /// Lease acquire/renew/steal per the documented observation protocol. On success `state` holds the
    /// committed gc/state (with our lease) and `state_etag` the etag that write created.
    /// `allow_steal=false` suppresses only the steal (see runRegularRound's doc comment) — acquiring a
    /// free lease and renewing our own are unaffected.
    bool acquireOrRenewLease(GcState & state, std::optional<Etag> & state_etag, bool allow_steal);

    /// What `runRebuildRound` passes to the rebuild.
    struct RebuildAsRound
    {
        std::function<void()> on_lease_acquired;
        RoundReport * progress = nullptr;
        String round_attempt_id;
    };

    /// The rebuild, with the stop it saw latched and the `gc/state` decode error added to an exception that does not
    /// already carry it.
    RebuildReport rebuildBaselineGuarded(bool force, const RebuildAsRound & as_round);

    /// The rebuild. `state_decode_error` receives the error of an undecodable `gc/state`.
    RebuildReport rebuildBaselineBody(bool force, std::optional<String> & state_decode_error,
                                      const RebuildAsRound & as_round);

    /// Phase `CheckMountLeases`: fences the mounts whose lease this instance watched expire, with one
    /// `MountFence` row each. Adds the fenced mounts to `report` and the mount counts to `head`.
    /// `throw_if_stopped` runs before each page of the slot listing after the first; it throws to end the round.
    void checkMountLeases(CasOperation & op, const GcEventRound & event_round, RoundReport & report, FoldStatsHead & head,
                          const std::function<void()> & throw_if_stopped);

    /// Called when the round finds an object it reads missing or corrupt: a newer leader's retention removes what a
    /// deposed leader reads. Throws `ABORTED`, as a lost commit does, when a `HEAD` of `gc/state` shows another
    /// version than `state_etag` or no object. Returns when the state is unchanged, unknown or unreadable, and the
    /// caller then reports `failure` itself.
    void throwIfStateMoved(CasOperation & op, const std::optional<Etag> & state_etag, const String & failure);

    /// Catalog-only helping barrier run immediately after lease acquisition. It validates the adopted
    /// parent and delegates deterministic settlement of completed `Removing` rows and stalled `Creating`
    /// rows to `CatalogLifecycleReconciler`. A round without an adopted parent runs none of it.
    /// It performs no physical LIST or delete.
    /// `completed_erases` (`Removing` rows) and `cancelled_creating` are kept current while the drain
    /// runs, so they are valid after an exception. `leased_etag` tells a deposed leader from a missing
    /// parent seal.
    CatalogLifecycleReconcileResult drainCompletedRemoving(
        const GcState & leased_state, const std::optional<Etag> & leased_etag, uint64_t & completed_erases,
        uint64_t & cancelled_creating);
    /// Same drain for callers that do not need the counts.
    CatalogLifecycleReconcileResult drainCompletedRemoving(const GcState & leased_state, const std::optional<Etag> & leased_etag);

    /// Run the independently paced physical namespace maintenance: pages from the persisted cursor while
    /// each one deleted dead-life objects, under a soft time budget. The caller supplies
    /// the one round-wide destructive verdict when it exists; DEFER passes suppression because it has
    /// no folded frontier verdict, which takes one page. This helper owns only janitor I/O and phase
    /// metrics, never lifecycle transitions or the hot stream walk plan.
    void runNamespaceJanitor(
        const GcState & leased_state, bool suppress_destructive, uint64_t cleanup_evidence_rows);

    /// The janitor's `RemoveWriteOnce`: one job per `bulkDeleteChunkKeys` keys on the GC I/O pool, waited for
    /// before it returns. A failed job leaks the keys it did not delete, and so does a job the pool refused.
    void removeWriteOnceOnIoPool(CasOperation & op, const std::vector<WriteOnceKey> & keys, NamespaceJanitorResult & out);

    /// The intent create of one blob on an admitted worker operation. Logs a failure and counts an unconfirmed
    /// create in `CASGCIntentCreatesUnconfirmed` on the calling thread.
    IntentCreateResult createIntentOnWorker(CasOperation & worker, const Layout & layout, const BlobRef & ref,
                                            const CanonicalIdentity & identity) const;

    /// Warns about every life whose removal is stuck. The published count is `countStuckRemovals`.
    void reportStuckRemovals(const RefPlan & plan, uint64_t current_round);

    /// What one fold produced. The blob deltas are sealed
    /// into a write-once generation; `fold_seal` is the durable index of WHAT WAS FOLDED (a CasFoldSeal),
    /// `root_shards` the discovered universe, `mf_cleanup` the part-manifest cleanup work keyed by
    /// ManifestId (owner-removed bodies whose exact-incarnation delete is deferred until their
    /// decrements are sealed), and `retired_merge` the per-gc-shard ack-floor retired-cursor outcome.
    struct FoldResult
    {
        CasFoldSeal fold_seal;
        std::vector<std::pair<RootNamespace, uint64_t>> root_shards;
        std::map<ManifestId, Etag> mf_cleanup;
        /// Bounded orphan candidates exact-read before reduce. Their source retirements ride this
        /// fold's runs; their manifest tokens become deletable only after the round CAS adopts them.
        ManifestSweepResult orphan_sweep;
        /// The continuation of the `blob-intents/` page this fold listed, empty at the end of the prefix; unset when
        /// the round listed none or left a nomination of the page unconsumed.
        std::optional<String> intent_sweep_next_cursor;
        /// Ack-floor one-pass round: the retired-cursor outcome per gc-shard (settled entries, new
        /// condemnations, floor-passed pendings, and the prior pendings to delete pre-CAS).
        std::vector<RetiredMergeResult> retired_merge;
        /// What the reduce did to each GC shard, in shard order, for the pool statistics.
        FoldStatsShardInputs shard_statistics;
        /// `foldSealChecksum` of the seal the fold wrote; unset when it could not be computed.
        std::optional<UInt128> seal_checksum;
        /// The seal's sums as written, with the causes of unknown groups, and the parent's, for the log after the commit.
        ComposedSums sealed_sums;
        PoolPayloadSums parent_sums;
        /// The round's one global ref LIST, grouped per table. Reused post-CAS for
        /// ref-object cleanup (covered logs / superseded snapshots) so a second LIST is never issued.
        std::map<String, RefTableListing> ref_tables;

        /// The round's complete immutable post-LIST catalog cut. Every later consumer in
        /// the SAME round (`cleanupRefObjects`) must look a namespace up here rather than issuing an
        /// independent catalog re-read, which can see a DIFFERENT answer if the namespace was dropped
        /// and recreated between the fold's walk and the later call -- the exact "delete plan computed
        /// under one life, applied under another" shape.
        /// Keeping the full cut also preserves the distinction between an absent namespace and a
        /// cataloged but non-walkable `Creating` row; reducing it to a `Live`/`Removing` map loses that
        /// lifecycle fact. A namespace absent from this cut has no legitimate destructive key space.
        std::optional<CasRefCatalog::Snapshot> catalog_cut;

        /// The round's per-namespace decoded `_ckpt`, read ONCE by the intake walk (its second,
        /// hint-independent witness) and reused post-CAS by `cleanupRefObjects` for its delete ranges --
        /// the same DRY reason `ref_tables` is carried here rather than re-listed. A namespace whose
        /// `_ckpt` is present but UNDECODABLE has no entry, and the walk either HELD it or -- when it
        /// offered no position to walk from -- RECORDED AN ANOMALY for it. Either way an absent entry
        /// grants no cleanup authority; the shut destructive gate additionally prevents every other
        /// namespace from deleting against the incomplete round.
        std::map<String, RefCkpt> checkpoints;
        /// THE DESTRUCTIVE GATE for this round, computed ONCE in `fold()` and threaded everywhere so no
        /// two destructive sites can disagree about it:
        ///
        ///     suppress_destructive = any anomaly this round
        ///                         OR carriedHolds() is non-empty
        ///                         OR the frontier is incomplete
        ///                         OR a stop request seen by the final intake poll
        ///                         OR parent_unconfirmed
        ///
        /// The second term is STRUCTURAL, not decorative. Every hold the fold seals also records an
        /// anomaly today, so the first term happens to cover the second — but that is a coincidence of
        /// the current code, not the invariant. The invariant is the HOLD SET: a hold means some
        /// namespace's frontier is unproven, and no proof taken elsewhere can license destruction while
        /// one stands. Reading the seal directly is what keeps a future change to anomaly recording from
        /// silently opening the gate.
        ///
        /// STAGE B'S NARROWING OF THIS GATE TO PER-NAMESPACE MUST CARRY TWO THINGS, NOT ONE. The first
        /// is the hold-set term just described. The second is the namespace whose `_ckpt` is
        /// undecodable AND which offers the walk no position to hold at: it mints no hold on purpose (a
        /// fabricated `offending_position` would become a durable false witness), so its fail-close
        /// rests on `recordAnomaly` plus `frontier_incomplete` and on nothing else -- the only
        /// per-namespace failure in this file whose gate rests entirely on that pair. A per-namespace
        /// gate that carried only the hold set would license destruction against a namespace whose own
        /// checkpoint could not be read.
        bool suppress_destructive = false;

        /// A `HEAD` of `gc/state` after the intake did not show the version this round leased. A newer
        /// leader may have removed records above this round's cursors, so an absent record proves no end.
        bool parent_unconfirmed = false;

        /// Whether EVERY namespace in this round's universe reached a proven frontier — see
        /// `UniversePolicy` for what the universe is and why the catalog is the only source that can
        /// bound it. False under `StageA_Suppressed` no matter what the per-namespace probes found.
        bool frontier_complete = false;

        /// Whether the round's OWN hot-scan catalog cut (`catalog_cut`, the same `GET` the walk plan
        /// already paid for -- never a second one) is itself the positive proof that the universe is
        /// empty: a present, token-bearing, successfully decoded catalog with zero rows of ANY
        /// lifecycle state, `Creating` included. `frontier_namespaces == 0` alone is NOT this proof --
        /// it is also what a catalog holding only `Creating` rows produces, and a `Creating` row is a
        /// birth in progress, not an empty universe. This is the second, POSITIVE way the frontier's
        /// non-vacuity term can be satisfied, alongside `frontier_namespaces > 0`.
        bool catalog_cut_proved_empty = false;

        /// The universe's size and how much of it this round proved, for the `ReadRefChanges` row: a
        /// round that suppressed everything owes the reader the two numbers that explain why.
        uint64_t frontier_namespaces = 0;
        uint64_t frontier_proven = 0;
        /// Namespaces the round KNEW about (a cursor in the adopted seal) but did not probe at all,
        /// because the round's frontier-probe budget ran out first. Each one is an unproven frontier.
        uint64_t frontier_unprobed_budget = 0;

        /// The reason ONE namespace ended its walk unproven. `Proven` is the absence of a reason; every
        /// other value names the exit that produced it. `Unattributed` is what an exit that forgets to
        /// name itself is reported as, so it surfaces as a number instead of disappearing into some
        /// other bucket. A value is added here only together with the exit that sets it — an enumerator
        /// no exit can reach makes the deficit claim a cause the code cannot produce.
        enum class FrontierUnproven : uint8_t
        {
            Proven,
            CheckpointUnusable,
            Held,
            /// The ref intake's time slice ended, or the round was asked to stop, before the walk reached an end.
            IntakeSliceCut,
            /// The walk reached a key past what the round's planning observed, so no stop bounds it.
            DiscoveryIncomplete,
            Unattributed,
        };

        /// WHY the round's unproven namespaces are unproven, one bucket each, so the buckets sum to
        /// `frontier_namespaces - frontier_proven`. Without it an operator reading "N of M proven" sees
        /// that the round suppressed but not which of several unrelated causes did it, and the causes
        /// want opposite responses: a hold is something to chase, an exhausted probe budget is something
        /// to raise. `unattributed` is expected to be zero on every round; a nonzero value means the
        /// reason enumeration has stopped being exhaustive over the walk's exits.
        struct FrontierDeficit
        {
            uint64_t checkpoint_unusable = 0;
            uint64_t held = 0;
            uint64_t intake_slice_cut = 0;
            uint64_t discovery_incomplete = 0;
            uint64_t probe_budget = 0;
            uint64_t fold_aborted = 0;
            uint64_t unattributed = 0;

            void count(FrontierUnproven reason);
            uint64_t total() const;
            /// The nonzero buckets, as `name=count` pairs, for the suppression warning.
            String describe() const;
        };

        FrontierDeficit frontier_deficit;

        /// Every hold this round SEALED, as `(life id, hold)` — both the ones it detected and the
        /// ones it carried from the parent seal because their offending position is still unresolved.
        /// It reads the seal that is about to become durable, so it is the round's final answer rather
        /// than an intermediate one.
        ///
        /// This is the input to the destructive-round suppression rule (`suppress_destructive` =
        /// current anomalies OR every carried hold): a hold means some namespace's frontier is
        /// unproven, and no frontier proof taken this round can license destruction while one stands.
        /// Every hold the fold seals also records an anomaly today, so the two agree; the accessor
        /// exists because that coincidence is not the invariant — the hold set is.
        std::vector<std::pair<UInt128, RefHold>> carriedHolds() const
        {
            std::vector<std::pair<UInt128, RefHold>> out;
            for (const auto & [life_id, state] : fold_seal.ref_lives)
                if (state.coverage.hold)
                    out.emplace_back(life_id, *state.coverage.hold);
            return out;
        }
    };

    /// Per changed root shard, stream the one ordered
    /// RootOwnerEvent journal in transition_version order and dispatch each event by comparing
    /// old_binding.manifest_ref to new_binding.manifest_ref:
    ///   - EQUAL (an owner move, e.g. a promote Precommit->Committed at the SAME ref) => NO blob delta,
    ///     NO part-manifest cleanup (the activating PrecommitAdd was folded earlier — see the barrier);
    ///   - TRUE REMOVAL (old present, the ref not owned afterwards) => read the OLD body, emit -1 per
    ///     blob entry + queue the body for cleanup (an old precommit never activated emitted no edges);
    ///   - ACTIVATION (new present) => read the NEW body, emit +1 per blob entry, SUBJECT TO THE FOLD
    ///     BARRIER: do not advance the durable fold cursor past a `RootOwnerEvent` that
    ///     leaves a LIVE precommit binding whose manifest body is not present+valid; re-read each round.
    /// 404 RULE: a body that is PRESENT-but-invalid (ref/namespace mismatch) is genuine corruption =>
    /// CORRUPTED_DATA (hard). A MISSING body (404) is handled by where it appears: a precommit
    /// activation new missing body => no edges + barrier holds the cursor; a committed/promote new
    /// missing body or a true-removal old body missing at removal-fold => fail-closed FOR THAT DECISION
    /// (clamp the shard's last_folded_ref_id below it, record the anomaly, stop folding THIS shard) —
    /// never guess a delta and never wedge the round on a missing body.
    /// Round-paced decisions: `current_round` (= state.round + 1, the SAME basis condemn_round is
    /// stamped at) is the threshold the fold's merge decides rows against — a row is decided
    /// once `condemn_round < current_round`, i.e. it survived at least one full round after
    /// being condemned. The fold no longer CASes gc/state — it sets (snap_generation, snap_attempt)
    /// in-memory; the SINGLE round CAS commits them.
    /// `walk_plan` owns the round's one enumeration of `cas/ns/stream/` (see `RefScanSummary`) and
    /// its catalog cut; the fold regroups those keys strictly rather than listing the prefix again.
    FoldResult fold(GcState & state, std::optional<Etag> & state_etag,
                    RoundReport & report, uint64_t current_round,
                    const RefPlan & walk_plan, UniversePolicy policy,
                    /// One instance for the WHOLE round, owned by `runRegularRound` and threaded through
                    /// every destructive-work family the round touches — see `GcRoundWorkBudget`.
                    GcRoundWorkBudget & work_budget, bool run_orphan_manifest_sweep,
                    const GcEventRound & event_round);

    struct IndexedException
    {
        size_t index;
        std::exception_ptr exception;
    };

    struct IoJobsResult
    {
        /// Jobs enqueued on the pool.
        size_t scheduled = 0;
        bool ran_inline = false;
        /// What a job threw, the pool's first, the calling thread's last.
        std::vector<std::exception_ptr> job_errors;
        std::optional<IndexedException> job_schedule_error;
    };

    /// The settlement decisions of one shard in a round, counted where each is made: a decision whose
    /// audit row the outcome-log limits dropped still counts.
    struct OutcomeTally
    {
        uint64_t deleted = 0;
        uint64_t absent = 0;
        uint64_t replaced = 0;
        uint64_t spared = 0;

        void add(OutcomeKind kind);
        uint64_t total() const { return deleted + absent + replaced + spared; }
    };

    struct RedeleteRoundContext
    {
        const GcEventRound & event_round;
        uint64_t shard;
        GcRoundWorkBudget & round_work_budget;
        RoundReport & report;
        std::map<uint64_t, OutcomeLog> & outcomes;
        std::map<uint64_t, OutcomeTally> & outcome_tallies;
        uint64_t & delete_jobs_scheduled;
        uint64_t & delete_chunk_jobs_failed;
        uint64_t & delete_chunk_job_schedule_failures;
        uint64_t & delete_chunks;
        ConditionalDeleteAttemptStats & delete_attempt_stats;
        size_t & delete_blob_keys_per_chunk;
        uint64_t & delete_blob_wave_microseconds;
    };

    /// Runs `job` `workers` times at once: `workers - 1` times on `pool`, enqueued first, then on the calling thread.
    /// Each run gets its own operation under `op`'s generation and `liveness`. Returns after every enqueued job finished.
    /// A refused enqueue ends the enqueueing; when nothing was enqueued, the calling thread does not run `job` either.
    IoJobsResult runRedeleteIoJobs(ThreadPool & pool, size_t workers, const CasOperation & op, const Liveness & liveness,
                                   const std::function<void(CasOperation &)> & job);

    void applyRedeleteOutcome(RedeleteRoundContext & ctx, const BodyDelete & body_delete, Removal removal);

    /// Deletes the bodies of `entries` with up to `concurrency` workers sharing one queue, then applies the answered
    /// rows in `entries` order. Keys a multi-key request left unanswered after a store or transport failure go back to
    /// the queue. Any other failure is final for its rows; only a delete marker, `LOGICAL_ERROR`, a stop and a lost
    /// admission stop new requests. The rows not deleted count as failed and the first failure is rethrown, a delete
    /// marker before any other.
    void redeleteBlobs(
        RedeleteRoundContext & ctx,
        const std::vector<BodyDelete> & entries,
        ThreadPool & pool,
        size_t concurrency,
        const Layout & layout,
        CasOperation & op);

    /// The round's `_ckpt.checkpoint_snapshot_id` witness per namespace — the SECOND, hint-independent
    /// witness the walk decides its absents against. ONE call site, in the fold, right where the hint is
    /// grouped.
    ///
    /// The listing cannot be the sole witness source: it is a snapshot, so a record that became durable
    /// after the enumeration is invisible to that round's probes, and an absent expected-next then reads
    /// as a frontier when it is really a gap. The snapshot id is a lower bound on the chain's end, not its
    /// tail: an absent key below it is a gap. It is read by the fold anyway for cleanup ranges, and by
    /// EXACT KEY, never gated on `RefTableListing::has_ckpt`.
    ///
    /// It takes BOTH of the round's namespace sources because it owes a witness to both: `ref_tables`
    /// is the hint, and `parent_cursors` is where a carried hold names a namespace the hint may have
    /// stopped mentioning — precisely the namespace whose witness matters most. An absent `_ckpt`, and a
    /// present one with no `checkpoint_snapshot_id`, both contribute no entry.
    struct CheckpointWitnesses
    {
        /// namespace -> `_ckpt.checkpoint_snapshot_id`, for the namespaces that published one.
        std::map<String, RefTxnId> witnesses;

        /// The complete decoded checkpoint and its token for each catalog-admitted Live/Removing life.
        /// `REBUILD` passes this exact sample together with the same immutable catalog row to read-only
        /// recovery; it must not re-read either authority object after its plan has been frozen.
        std::map<String, CkptSample> recovery_checkpoints;

        /// namespace -> the decode failure's message, for the namespaces whose `_ckpt` is PRESENT and
        /// UNREADABLE. Separate from an absent entry because the two mean opposite things: an absent
        /// entry says "this namespace published no checkpoint", which the walk may treat as no witness,
        /// while an entry here says "this namespace HAS a checkpoint and we cannot read it", which it
        /// may not — an unread witness is not an absent one. Both consumers of `witnesses` read it per
        /// namespace, so the damage is confined to the namespace that owns the object: the walk holds it
        /// (`HoldReason::CheckpointUndecodable`) and folds every other namespace normally.
        std::map<String, String> undecodable;
    };
    /// `throw_if_stopped` runs before each checkpoint is taken; it throws to end the reads.
    CheckpointWitnesses readCheckpointWitnesses(GcReadAhead & reads,
                                                const std::map<String, RefTableListing> & ref_tables,
                                                const CasRefCatalog::Snapshot & catalog_cut,
                                                const std::function<void()> & throw_if_stopped = {});

    /// What ONE generation's prefix says about itself: whether the generation exists at all, and the
    /// greatest attempt under it whose key is one `foldSealKey` would have produced.
    struct GenerationSealProbe
    {
        bool generation_exists = false;
        std::optional<uint64_t> seal_attempt;
    };
    GenerationSealProbe probeGenerationForSeal(uint64_t generation, const std::function<void()> & throw_if_stopped);

    /// The newest fold-seal OBJECT in the pool by `(generation, attempt)`, or absent when the pool has
    /// never sealed a baseline. Used whenever `gc/state` names no adopted baseline: holds live in the
    /// SEAL, not in the pointer to it, so losing the POINTER must not silently produce a hold-free
    /// baseline while an unreadable SEAL refuses.
    ///
    /// The pool-wide enumeration is a HINT, never the answer: one that omitted the true newest seal
    /// would hand back an older one and lose every hold detected since — the same hole one layer up.
    /// Two NARROW single-generation probes above the listing's maximum ask whether it lied, and a seal
    /// found there THROWS a refusal rather than being adopted; a store that misreports its own
    /// enumeration during disaster recovery does not get a second guess.
    ///
    /// That is DETECTION, not proof, and the implementation says so at the site: the generation half of
    /// the question is arithmetic (generations are dense in minting), while the attempt half is an
    /// enumeration within ONE directory, because a seal key's attempt component is a lease sequence
    /// number with no arithmetic successor to point-read.
    ///
    /// THROWS `CORRUPTED_DATA` on that refusal, and on a pool whose enumeration yielded no seal but
    /// which is not provably new, unless `unsealed_generations_are_debris`. Returning `nullopt` is the VIRGIN
    /// verdict — logged at WARNING with its evidence enumerated, because it rests on enumeration alone and no
    /// point read can prove it.
    ///
    /// `unsealed_generations_are_debris`: `gc/state` is absent or does not decode. Generation objects without
    /// any seal are then runs of rounds that stopped before their seal: the retention prune never deletes
    /// the adopted generation, so a pool that adopted a seal still lists one.
    ///
    /// `throw_if_stopped` runs before each request; it throws to end the search.
    std::optional<std::pair<uint64_t, uint64_t>> newestFoldSealRef(bool unsealed_generations_are_debris,
                                                                   const std::function<void()> & throw_if_stopped);

    /// Read ONE part manifest named by `id`, validate it, and append sign*(+1) blob deltas for each
    /// blob entry to `deltas`. On sign<0 queue (id -> incarnation) into mf_cleanup. Returns the figures of the body
    /// read+validated: `nullopt` => ABSENT body (404; the caller decides per the 404 rule). A body that is
    /// PRESENT but fails refMatchesBody / manifestNamespaceMatches throws CORRUPTED_DATA.
    /// `txn_ordinal` stamps every delta this call pushes with the round-local ordinal of the ref
    /// transaction that emitted it (apply-ledger probe — see `TxnApplyLedger`).
    /// `staged_events`, when set and the store has an event sink, gets the manifest's `ManifestActivate` or
    /// `ManifestRelease` event with what the body alone tells; the caller completes and emits it once the
    /// transaction merges.
    std::optional<ManifestFigures> foldManifestEdges(GcReadAhead & reads, const ManifestId & id, int sign, std::vector<BlobDelta> & deltas,
                           std::map<ManifestId, Etag> & mf_cleanup, uint32_t txn_ordinal,
                           std::vector<CasEvent> * staged_events = nullptr);
    /// `foldManifestEdges` over a body already read.
    ManifestFigures foldManifestBody(const ManifestId & id, const Object & got, int sign, std::vector<BlobDelta> & deltas,
                                     std::map<ManifestId, Etag> & mf_cleanup, uint32_t txn_ordinal,
                                     std::vector<CasEvent> * staged_events = nullptr);
    /// The decode step of `foldManifestBody`: sends no store request, and throws only for the bytes of `got`.
    PartManifest decodeFoldedManifest(const ManifestId & id, const Object & got) const;
    /// The rest of `foldManifestBody`. Its algorithm admission check may read the pool meta.
    ManifestFigures foldDecodedManifest(const ManifestId & id, const Object & got, const PartManifest & body, int sign,
                                        std::vector<BlobDelta> & deltas, std::map<ManifestId, Etag> & mf_cleanup,
                                        uint32_t txn_ordinal, std::vector<CasEvent> * staged_events = nullptr);




    /// Ref-object cleanup: delete each table's ref logs covered by BOTH the durable fold cursor and a
    /// checkpoint-named validated recovery triple, and listed snapshots strictly older than that base,
    /// in batches of <=1000 exact keys. A folded terminal's cleanup evidence carries its tail-covering
    /// snapshot id directly on the same ref-life row. Runs post-CAS and only on a clamp-free round.
    ///
    /// Each chunk is licensed by its namespace's own catalog row and life and by the GC lease. A changed
    /// own row or life skips that namespace and the pass continues; a moved GC lease, a failed read or an
    /// ambiguous catalog stops the pass. `stats` reports the outcome and is reset on every call, including
    /// early returns.
    ///
    /// A listed `_snap` never licenses cleanup on its own: only `folded.checkpoints` whose exact
    /// same-id `_log` and `_snap` validate through `readCheckpointSnapshotBase` do. Logs and snapshots
    /// are then deletable only strictly BELOW that checkpoint (and logs also at or below the durable
    /// cursor). A namespace with no checkpoint base, or an invalid triple, is leak-only this pass.
    void cleanupRefObjects(
        const FoldResult & folded, const GcLease & adopted_lease, bool suppress_destructive,
        GcRoundWorkBudget & work_budget, RefCleanupPassStats & stats, GcPhaseTimer & progress);

    /// Emit the sweep's per-pass retention rollup, throttled (see `last_retain_rollup`). Separate from
    /// the pass itself so the phase row and the log line read the SAME counters rather than two
    /// independently-derived views of the page.
    void reportSweepRetention(const ManifestSweepResult & result);

    /// The round's universe -- every namespace life the destructive gate may one day owe a frontier proof
    /// for -- is catalog-authoritative: ONE `cas/ref_catalog` `GET`, not a `LIST(cas/ns/stream/)`. `Creating` entries are excluded: no publication
    /// can exist yet, so there is nothing here for a discovery path to walk; `Live` and
    /// `Removing` entries are both returned, each minted via `NamespaceLifeId::fromCatalogEntry` directly
    /// from the row that is its own authority for both fields -- never from a listed key, which could
    /// name a DEAD incarnation of the same namespace name. Fresh pool (no catalog entries yet) => empty
    /// result.
    ///
    /// Used by the fold (as the R11-guarded frontier universe) and by the rebuild's
    /// disaster-recovery scan. The pool-wide ref LIST (`enumerateRefPrefix`/`groupRefKeys`) remains the
    /// INTRA-namespace hint -- what a namespace this call already named has listed -- never the
    /// discovery source for WHICH namespaces exist.
    std::vector<NamespaceLifeId> discoverUniverse();

    /// The two cheap pre-fold GC round-defer signals — both computed from
    /// state already reachable before the fold's snapshot merge (O(retired)/O(shards), no snapshot
    /// read), so `runRegularRound` can decide DEFER-vs-FOLD before paying the fold's cost.
    ///
    /// True iff a row of the adopted state needs a decision this round, read ZERO-I/O from the adopted
    /// fold seal's per-shard `condemned_summary` (retired-in-snapshot): `∃ shard: pending_total > 0 ||
    /// oldest_nonpending_condemn_round < current_round`. `snap_generation == 0` (fresh pool) => false.
    /// This is the load-bearing safety signal: it forces a fold before any
    /// destructive decision. FAIL-CLOSED: a missing / undecodable seal, or a summary not TOTAL over
    /// gc_shards, is corrupt GC bookkeeping — returns TRUE (forces a fold so the round's own fail-closed
    /// path surfaces it); a round must never silently defer on corrupt bookkeeping.
    bool rowDecisionDue(const GcState & state, uint64_t current_round);

    /// One full enumeration of `cas/ns/stream/`: the raw keys plus a lenient per-life index of the
    /// Log-kind ids among them. A malformed key lands in `keys` and is not indexed; `groupRefKeys` in
    /// the fold does the strict validation and the round-abort. This never throws on a malformed key,
    /// including the one shape `parseRefObjectKey` refuses by name -- see
    /// `parseRefObjectKeyForEnumeration`.
    /// `progress`, when set, shows the pages listed so far. `throw_if_stopped` runs before each page after the first;
    /// it throws to end the enumeration.
    RefScanSummary enumerateRefPrefix(GcPhaseTimer * progress = nullptr, const std::function<void()> & throw_if_stopped = {});

    /// The round's ONE hint enumeration (`enumerateRefPrefix`), followed by its one fresh catalog cut
    /// and the validated adopted-parent rows. Its `RoundInput` can only be moved into the authoritative
    /// plan builder; the resulting `RefPlan` owns all three and is the only value that reaches consumers.
    /// `throw_if_stopped` is passed to `enumerateRefPrefix`.
    RoundInput listRefPrefix(const GcState & state, const std::optional<Etag> & state_etag, GcPhaseTimer * progress = nullptr,
                             const std::function<void()> & throw_if_stopped = {});

    /// (`reclaimDroppedShards` was removed with the snapshot+log ref model: there is no mutable
    /// per-namespace shard object to tombstone and reclaim; the perpetual janitor owns dead-life bytes.)

    /// Attempt-scoped generation retention. The sole reclaimer — bounded per round and fail-open on a benign
    /// 404 (never throw during a prune — it would only wedge GC):
    ///   WHOLESALE generation-retention: every generation at or below the retention floor
    ///   (`adopted_generation - gc_snapshot_generations_to_keep`) is reclaimed by LISTing its whole
    ///   `gc/gen/<g>/` prefix and deleting every object — ALL attempts, including the attempt-scoped
    ///   retired/ and outcomes/ sets AND any deposed-leader debris under a non-adopted attempt. Walks
    ///   forward from `next.snap_pruned_through`, advancing it over generations fully reclaimed (persisted
    ///   by the round-commit CAS).
    /// There is deliberately NO per-round current-generation attempt-sweep (it cost a per-round LIST for a
    /// rare concurrent-leader collision, the GC-DISCOVERY-LIST-QUADRATIC concern). Deposed-leader
    /// current-generation debris is bounded space that waits at most `keep` completion-advances for the
    /// wholesale prune to reclaim it. keep==0 prunes nothing (reachable only through `PoolConfig`, not the disk setting); keep==1 acts as 2. `attempt` is the
    /// adopted attempt (`next.snap_attempt`); it is currently unused (retention keys on generation alone).
    ///
    /// `suppress_destructive` is the round's gate: a suppressed round prunes NOTHING and leaves
    /// `snap_pruned_through` where it was. The cursor must not advance either -- it is a monotone
    /// high-water mark that the wholesale prune never revisits, so advancing it over a generation this
    /// round declined to delete would strand that generation's whole prefix permanently.
    void pruneSupersededGenerations(uint64_t adopted_generation, uint64_t attempt, GcState & next,
                                    const std::set<uint64_t> & referenced_generations,
                                    bool suppress_destructive, GcRoundWorkBudget & work_budget, GcPhaseTimer & progress);

    /// Read the fold seal for (generation, attempt) (nullopt when absent). Used by resume + parent-cursor reads.
    /// `checksum`, when given, receives `statisticsSealChecksum` of the bytes read.
    std::optional<CasFoldSeal> readFoldSeal(uint64_t generation, uint64_t attempt, std::optional<UInt128> * checksum = nullptr);

    struct StatisticsCandidate
    {
        FoldStats stats;
        /// The object is at its key: written now, or found with the same bytes.
        bool is_written = false;
    };

    /// Phase `WritePoolStatistics`: the statistics of the fold just sealed, continued from the snapshot this leader holds
    /// when it is bound to the adopted seal, and written once next to the seal. Reads nothing. Nothing when they are unknown: when `head`,
    /// `seal_checksum` or an input of `shard_statistics` is missing because its collection failed. Throws only as
    /// `tryStatisticsStep` does. `seal_checksum` is `statisticsSealChecksum` of the seal just written.
    std::optional<StatisticsCandidate> writePoolStatistics(const FoldStatsShardInputs & shard_statistics,
        const std::optional<UInt128> & seal_checksum, AdoptedFold parent, const std::optional<UInt128> & parent_seal_checksum,
        AdoptedFold sealed, const PoolPayloadSums & sealed_sums, std::optional<FoldStatsHead> head);

    /// The object cap fold seals are written against.
    uint64_t foldSealObjectCapForWrite() const;

    /// Encodes `seal` under the object cap. Sums that do not fit are dropped from `seal`, and `composed` then says
    /// `SealOverCap` for each group that was known. Rounds and rebuilds share it.
    String encodeSealFittingSums(CasFoldSeal & seal, ComposedSums & composed);

    /// Compares the figures of the adopted seal with the rebuilt ones only when both seals have the same ref log
    /// positions: a difference then is real, one warning per figure. Otherwise one line says nothing was compared.
    void reportRebuildSumsDrift(const CasFoldSeal & adopted, const CasFoldSeal & rebuilt) noexcept;

    /// Called after the commit of the seal of `generation`. Warns once per group that is unknown although this `Gc`
    /// last logged it known or the `parent` seal had it known; logs when a group becomes known.
    void reportSumsTransitions(const ComposedSums & composed, const PoolPayloadSums & parent, uint64_t generation) noexcept;

    /// Runs one statistics step. A failure returns false after `reportStatisticsFailure`. It propagates only while the
    /// round's owner asked to stop or the pool's teardown began: a statistics failure alone never ends a round.
    template <typename Step>
    bool tryStatisticsStep(std::string_view what, Step && step);

    /// `foldSealChecksum` of `stored_bytes`; unset when computing it failed. Throws only as `tryStatisticsStep` does.
    std::optional<UInt128> statisticsSealChecksum(std::string_view stored_bytes);

    /// Appends one shard's input; a failed append drops all of them. Throws only as `tryStatisticsStep` does.
    void addShardStatistics(FoldStatsShardInputs & into, const FoldStatsShardInput & input);

    /// One rate-limited log line saying that `what` failed and its `consequence`. A failure to log is dropped.
    void reportStatisticsFailure(std::string_view what, std::string_view consequence) const noexcept;

    /// The counts of the `ReconcileNamespaceCatalog` row. Called from a scope guard, also while an exception unwinds, so a
    /// failure is logged and the row lacks the counts.
    void recordReconcileMetrics(GcPhaseTimer & t, uint64_t completed_erases, uint64_t cancelled_creating) const noexcept;

    /// After the commit adopted the fold: the candidate becomes the held snapshot, and its head is shown when written.
    void adoptStatistics(std::optional<StatisticsCandidate> candidate) noexcept;

    /// Update the remembered observation (steal protocol step 3/4).
    void rememberObservation(const GcLease & lease);

    /// Re-read `gc/state` and record whether this leader still holds the lease it was admitted under.
    /// Fail-closed: an absent, unreadable or undecodable state reads as deposed, as does a read that
    /// `policy` ends first.
    void refreshAuthority(uint64_t admitted_generation, const Retry & policy = Retry::standard());

    PoolPtr store;
    /// Where `GcPhaseTimer` reports each GC phase. Empty unless a `CasGcScheduler` installed them for the current
    /// round, in which case every phase of that round emits a row and shows in its live state.
    GcPhaseHooks phase_hooks;
    /// See `setStopSignal`. Empty: the intake is never stopped.
    std::function<bool()> stop_signal;
    /// Atomic: a read-ahead worker of a rebuild runs the round's stop check too.
    std::atomic<bool> round_stop_observed = false;
    UInt128 gc_id{};   /// this leader's identity (random u128, never 0)
    /// Every round-engine log line goes through this logger (see the constructor's `log_` doc
    /// comment) so multi-disk processes can attribute GC logs to the disk/srid that produced them.
    LoggerPtr logger;
    uint64_t rebuild_edge_budget_override = 0;   /// tests force tiny batches
    uint64_t fold_seal_object_cap_for_test = 0;
    /// What `reportSumsTransitions` last logged for each group.
    bool blob_sums_logged_known = true;
    bool manifest_sums_logged_known = true;
    std::function<uint64_t()> now_ms_fn;   /// wall-clock ms; injected (tests), defaults to system_clock
    /// The heartbeat gate's own observation clock —
    /// monotonic on this process, injected (tests), defaults to `Pool::bootMs()`. Never compared
    /// against another node's clock; see `computeHeartbeatFloor`.
    std::function<uint64_t()> mono_ms_fn;
    /// Times blob delete requests, which a store can answer in well under a millisecond.
    std::function<uint64_t()> mono_us_fn;
    std::function<void(const BlobChunkSize::Chunk &, bool ended)> blob_chunk_hook;

    /// The successor of a fold cursor, remembered from this process's own fold that ended at an absent
    /// key. In-process only: nothing is persisted and `cas_fold_seal` does not change.
    struct RefFoldMemo
    {
        RefTxnId cursor;
        RefTxnId successor_key;
        std::optional<RefEpochTransition> open_transition;
    };
    /// Keyed by the physical life id. Consulted only while the durable cursor equals `cursor`.
    std::unordered_map<UInt128, RefFoldMemo> ref_fold_memo;

    bool trim_enabled = true;    /// TEST SEAM ONLY: production always trims; see setTrimEnabledForTest
    /// TEST SEAM ONLY: see setPostHotScanCatalogReadHookForTest. Empty in production.
    std::function<void()> post_hot_scan_catalog_read_hook_for_test;
    /// TEST SEAM ONLY: see setRoundPointHookForTest. Empty in production.
    std::function<void(const RoundPointSiteForTest &)> round_point_hook_for_test;
    /// TEST SEAM ONLY: see setStatisticsStepHookForTest. Empty in production.
    std::function<void(StatisticsStepForTest)> statistics_step_hook_for_test;
    void runStatisticsStepHookForTest(StatisticsStepForTest step) const
    {
        if (statistics_step_hook_for_test)
            statistics_step_hook_for_test(step);
    }
    /// TEST SEAM ONLY: see setReconcileMetricsHookForTest.
    std::function<void()> reconcile_metrics_hook_for_test;
    /// TEST SEAM ONLY: see setIntakeClockForTest.
    UInt64 (*intake_clock_ns)() noexcept = &steadyNowNs;
    /// TEST SEAM ONLY: see setRefPlanRetainedBytesForTest.
    size_t ref_plan_retained_bytes = kRefPlanRetainedBytes;
    /// Calls a copy, so a hook that replaces itself does not destroy the function it is running in.
    void runRoundPointHookForTest(const RoundPointSiteForTest & site) const
    {
        const auto hook = round_point_hook_for_test;
        hook(site);
    }
    void runRoundPointHookForTest(RoundPointForTest point) const
    {
        runRoundPointHookForTest({.point = point, .pass = 0, .walked = {}, .next = {}});
    }
    /// Leader-local, in-memory count of consecutive deferred
    /// rounds since the last FOLD. NOT persisted (a fresh/stolen leader starts at 0 -- conservative:
    /// it may fold one round sooner than a long-lived leader would, never later). Reset to 0 whenever
    /// a round folds; incremented on every DEFER. Bounds batching via `gc_fold_max_defer_rounds`.
    uint64_t rounds_since_last_fold_ = 0;
    /// Where the next round's intent creates and redeletes resume; kept in memory, so a new leader starts from the
    /// first key.
    std::optional<RotatingBudget::RunPosition> creates_resume_after_;
    std::optional<RotatingBudget::RunPosition> redeletes_resume_after_;

    /// THIS LEADER'S OWN AUTHORITY VERDICT, and the reason it is a cached bool rather than a probe.
    ///
    /// It is what the `Liveness` predicates of the round's destructive operations sample -- the pre-fold
    /// catalog drain and the namespace janitor page, both of which erase objects a deposed leader must
    /// not touch. The engine samples a `Liveness` before EVERY request and before every sleep, so a
    /// predicate that read `gc/state` itself would put one `GET` on the hot path of every listed key.
    /// The read that sets this flag is therefore made by the round, at the granularity the old
    /// hand-written fence check had (once per drain, once per janitor page), never from inside the
    /// predicate. The staleness that buys is bounded by that granularity and stated where each caller
    /// refreshes it.
    bool authority_held = false;

    /// the contender's observation window (steal protocol)
    bool has_observation = false;
    UInt128 last_seen_owner{};
    uint64_t last_seen_seq = 0;
    /// Heartbeat pair observed alongside the lease (gates the steal): a steal requires the lease
    /// tuple AND this (owner, hb_seq) pair to be frozen across a full window. `hb_seq` is compared
    /// only when the remembered hb owner matches; an owner change counts as movement (alive).
    UInt128 last_seen_hb_owner{};
    uint64_t last_seen_hb_seq = 0;

    /// The complete statistics of the last fold this server committed as leader. Round thread only.
    std::optional<FoldStats> held_statistics;
    PoolStatisticsSlot pool_statistics;
    /// The fold `gc/state` adopted, as the last lease read that decoded it saw.
    std::optional<AdoptedFold> lease_read_adopted_fold;

    /// The lease owner as `system.cas_gc` shows it. Kept apart from the steal observations above: every lease read
    /// updates it, a manual round's included, and nothing reads it to decide.
    struct LeaderSighting
    {
        GcLease lease;
        std::optional<GcHeartbeat> heartbeat;
    };
    std::optional<LeaderSighting> leader_sighting;
    std::optional<std::chrono::system_clock::time_point> leader_progress_time;
    /// Records a read of the lease, with the heartbeat read beside it if any, and shows it through the live publisher.
    void noteLeaderSighting(const GcLease & lease, const std::optional<GcHeartbeat> & heartbeat) noexcept;

    /// The heartbeat gate's cross-round, per-srid
    /// write-token observation (`computeHeartbeatFloor`'s `obs` argument). In-memory only — a new
    /// leader (after a steal, or a process restart) starts empty, which only delays fencing an
    /// already-dead mount by one extra round (safe: never fences early).
    MountObservationMap mount_obs;
    /// Srids `computeHeartbeatFloor` already warned about for a lease length different from ours.
    /// In-memory: a new leader names each mismatched holder once more.
    std::set<String> lease_mismatch_warned;

    /// Throttle for the orphan sweep's retention rollup. The premise retains on any pass whose epochs are
    /// not closed-and-folded, so an unconditional `LOG_INFO` would repeat the same sentence for as long as
    /// that lasts and train operators to filter out the channel carrying the answer they need. It is reported when the
    /// verdict CHANGES (a different top reason class, or a different count), and otherwise re-stated
    /// every `kRetainRollupRepeatPasses` passes so a newly-arrived operator is never left with silence
    /// they would have to read as "nothing to report". Leader-owned and in-memory: a fresh leader
    /// re-states once, which is the harmless direction.
    static constexpr uint64_t kRetainRollupRepeatPasses = 64;
    std::optional<std::pair<SweepRetainClass, uint64_t>> last_retain_rollup;
    uint64_t retain_rollup_passes_since_report = 0;

    /// The GC I/O pool: the fold's and rebuild's read-ahead, the fold's jobs, the orphan-manifest sweep planning reads,
    /// the `DeleteScheduledBlobs` fan-out and the namespace janitor's batch deletes, sized by `gc_io_concurrency`. A
    /// `unique_ptr` because the size comes from `store->poolConfig()`, which may only be read after the
    /// constructor body has validated `store`.
    std::unique_ptr<ThreadPool> io_pool;
    std::optional<size_t> io_pool_refuse_at_for_test;

    /// Guards `blob_chunk_size` and the queue of the running `redeleteBlobs` call; never held across a request.
    mutable std::mutex blob_chunk_mutex;
    BlobChunkSize blob_chunk_size;

    /// Cursor-count probe's two numbers for the round: the ref-log POSITIONS the sealed coverage declares covered
    /// (counted arithmetically over each namespace's cut -- not by listed ids, which under arithmetic
    /// intake say nothing about what was applied), and the ref logs that actually folded. They are EQUAL
    /// on every committed round (the fold throws otherwise) -- carrying them is what turns "they are
    /// always equal" from an assumption into an observable property once the per-phase GC row emitter
    /// reports them on the `ReadRefChanges` row.
    /// Both stay 0 on a ref-folding abort, where the identity does not apply.
    uint64_t logs_accounted_this_round = 0;
    uint64_t logs_applied_this_round = 0;

    /// Apply-ledger probe's verdict for the round: ref transactions the round folded and merged but whose blob
    /// deltas never reached a shard reducer. 0 on every COMMITTED round -- a nonzero value is
    /// accompanied by the fold's fail-closed throw, so the value only ever exists as the forensic
    /// record of a round that then failed.
    uint64_t transactions_unapplied_this_round = 0;

public:
    /// TEST SEAM: expose catalog-based universe discovery so unit tests can assert it against a catalog
    /// they construct, without driving a full round.
    std::vector<NamespaceLifeId> discoverUniverseForTest()
    {
        return discoverUniverse();
    }

    /// TEST SEAM: expose the two cheap pre-fold GC round-defer signals so unit tests can
    /// assert them directly without driving a full round.
    bool rowDecisionDueForTest(const GcState & state, uint64_t current_round)
    {
        return rowDecisionDue(state, current_round);
    }

    /// Test-only access to the round's ref-prefix enumeration (its `changed_shards` is the defer signal).
    RefScanSummary listRefPrefixForTest(const GcState & state)
    {
        const RefPlan plan = buildRefWalkPlan(listRefPrefix(state, std::nullopt));
        RefScanSummary scan = plan.refScan();
        scan.changed_shards = plan.changedRows();
        return scan;
    }

};

/// Shows the head of the adopted statistics object on a server that does not lead. Not thread-safe: one caller.
class PoolStatisticsFollower
{
public:
    /// Nothing when the fold of `adopted` was settled before or `slot` shows it. Otherwise one `GET` of the object, and
    /// when the object names the fold, one `GET` of its seal to check the checksum: one attempt each, after a check of
    /// the owner's stop, so a slow store or a stop delays the caller by at most one attempt. A head is shown only after
    /// both match; an absent, undecodable or unbound object shows none and is not read again for that fold. Nothing is
    /// applied when `slot` changed since `adopted` was seen. A failed read keeps the older head and is tried again at
    /// the next call. Logs failures and never throws.
    void refresh(Pool & store, PoolStatisticsSlot & slot, AdoptedFoldSighting adopted) noexcept;

private:
    std::optional<AdoptedFold> settled;
};

}
