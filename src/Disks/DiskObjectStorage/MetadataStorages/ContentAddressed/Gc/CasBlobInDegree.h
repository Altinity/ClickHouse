#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasTypes.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasBlobEnvelopeFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFoldSealFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasGcOutcomesFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasLayout.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRecordStreamFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasBlobIntents.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasIntentRules.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasRetiredEntry.h>
#include <base/types.h>
#include <base/extended_types.h>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <string_view>
#include <vector>

namespace DB::Cas
{

/// Closes a refusal over corrupt GC bookkeeping.
inline constexpr std::string_view kCorruptBookkeeping = "GC bookkeeping is corrupt: GC stops reclaiming on this pool; stored data "
    "is not affected. See /antalya/cas/operations/debugging#gc-bookkeeping-corrupt in the CAS documentation";

/// The fold's HEAD hooks (`peek_head`, `pending_head`, `spare_head`): the caller issues the request on its own
/// admitted operation and reports what it saw.
using BlobHeadFn = std::function<BlobHead(const BlobRef &)>;
/// Waits for the answer of one started create, or rethrows what the create threw.
using IntentCreateAnswer = std::function<IntentCreateResult()>;

/// What the job of a fresh transition saw and did.
struct FreshTransitionAnswer
{
    BlobHead head;
    std::optional<IntentDecision> decision;     /// unset when `head.undecodable`
    std::optional<IntentCreateResult> created;  /// set iff `decision->step == IntentStep::Create`
};
/// Waits for the answer of one fresh-transition job, or rethrows what the job threw.
using FreshTransitionTake = std::function<FreshTransitionAnswer()>;

/// The body of a fresh-transition job: `head` observes the blob, `decideFreshTransition` decides, and `create` runs
/// on `Create`. The fold runs it as a job; the merge tests run it inline with fake hooks.
FreshTransitionAnswer runFreshTransition(
    const BlobRef & ref, const IntentRuleInput & input, const BlobHeadFn & head,
    const std::function<IntentCreateResult(const BlobRef &, const CanonicalIdentity &)> & create);

/// Two independent capabilities on one executor, sharing `window`.
struct FoldJobs
{
    /// Sends the decision `HEAD` of a fresh transition, decides with `decideFreshTransition`, and creates the intent
    /// on `Create`.
    std::function<FreshTransitionTake(const BlobRef &, const IntentRuleInput &)> start_fresh;
    /// Creates the intent of a row.
    std::function<IntentCreateAnswer(const BlobRef &, const CanonicalIdentity &)> start_create;
    /// Jobs of both kinds the fold keeps unanswered at most.
    size_t window = 1;
};

/// Run records the fold holds per shard behind the oldest unanswered request, after each drain.
inline constexpr size_t kHeldRunRecords = 16384;

/// The order of rows in a source-edge run: by blob (algorithm first, so algorithms may be mixed in one run), then by
/// `source_id`, so a blob's sentinel row (source id 0) leads it. The fold merge and `AdoptedRunReader` both compare by it.
struct SourceEdgeKey
{
    BlobRef ref{};
    UInt128 source_id{};

    bool operator==(const SourceEdgeKey &) const = default;
    bool operator<(const SourceEdgeKey & other) const
    {
        if (ref != other.ref)
            return ref < other.ref;
        return source_id < other.source_id;
    }
};

/// Deterministic 16-byte id of a source edge (ManifestId, path). Distinctness only — not reconstructable.
UInt128 sourceEdgeId(const ManifestId & id, const String & path);

/// The zero source_id is the reserved sentinel key (used internally for the zero-marker row) —
/// producers of real source edges must fail closed on a hash collision with it.
void assertValidSourceEdgeId(const UInt128 & source_id);

/// A condemned source-edge sentinel row. It keeps the full incarnation, dialect included, because deletion
/// must remain exact-token guarded.
struct CondemnedRow
{
    bool delete_pending = false;
    PersistedEtag token;   // the incarnation the exact-token delete must re-observe
    uint64_t size = 0;
    uint64_t condemn_round = 0;
    bool marker_confirmed = false;   // set only in rows of earlier builds; nothing reads it
    bool standing = false;           // implies `delete_pending`; the body of this incarnation is deleted or known absent, the intent still exists
    /// Spelled out rather than defaulted because `PersistedEtag` carries no equality of its
    /// own. A field added above belongs here too.
    bool operator==(const CondemnedRow & o) const
    {
        return delete_pending == o.delete_pending
            && token.dialect == o.token.dialect && token.value == o.token.value
            && size == o.size && condemn_round == o.condemn_round
            && marker_confirmed == o.marker_confirmed && standing == o.standing;
    }
};

/// The condemned fields of a `RunMarker::Condemned` record.
CondemnedRow condemnedRowOf(const SourceEdgeRecord & rec);

/// Look-ahead for the body `HEAD` of pending rows and the `HEAD` of spared rows, supplied by the GC round. The fold
/// still decides on the value it takes; only the moment of the fetch moves.
struct PendingHeadHints
{
    /// Reserves and hints the `HEAD` of a later row: the body `HEAD` of a pending row, or the spare `HEAD` of a row
    /// whose blob gains a reference this round. Skips a row that needs neither. False: the window is full, or the
    /// row's blob was touched this round and may be decided inline at zero; the scan stops and offers the row again
    /// later.
    std::function<bool(const BlobRef &, const CondemnedRow &)> offer;
    /// Called after the fold takes a pending row's redelete slot and before it scans ahead: the row's own
    /// reservation is released and the row is not hinted again, so its slot is counted once.
    std::function<void(const BlobRef &)> take_pending;
    /// Called before the fold scans ahead of a spared row. Like `take_pending`, it sends the row's own `HEAD` to the
    /// pool if no scan hinted it, so it counts against `gc_io_concurrency`.
    std::function<void(const BlobRef &)> take_spare;
};

/// Rows the merge decodes ahead of its position to find pending rows. Bounds memory, not requests.
inline constexpr size_t kPendingHeadLookaheadRows = 16384;

/// Owns the stream under a `SourceEdgeRunReader` and yields its decoded records. The whole-object chained
/// CityHash128 is accumulated as the run streams; `verifyAgainst` checks it against the fold seal's
/// `RunRef.checksum` AFTER the run is fully drained and BEFORE the caller acts on it (a deletion decision).
class SourceEdgeRunView
{
public:
    /// false once the run's `{"n"}` trailer is consumed (the trailer count is verified there).
    bool next(SourceEdgeRecord & rec);
    /// Verify the accumulated whole-file checksum against the seal's `RunRef.checksum`; CORRUPTED_DATA on
    /// mismatch. Call after draining the run and before acting on its records.
    void verifyAgainst(const UInt128 & expected);
    /// The accumulated whole-file checksum after draining the run — non-throwing, for a read-only auditor
    /// (fsck) that catalogues a mismatch and continues instead of failing closed. Call after draining.
    UInt128 accumulatedChecksum();

private:
    friend SourceEdgeRunView openSourceEdgeRun(std::string_view bytes);
    friend SourceEdgeRunView openSourceEdgeRun(CasOperation & op, const String & key, const Retry & policy);
    friend std::optional<SourceEdgeRunView> tryOpenSourceEdgeRun(CasOperation & op, const String & key, const Retry & policy);
    /// Keep the underlying stream alive for the reader, which borrows it rather than owning it.
    explicit SourceEdgeRunView(std::unique_ptr<ReadBuffer> stream_);

    std::unique_ptr<ReadBuffer> stream;             /// owns the backend stream / memory buffer the reader borrows
    std::unique_ptr<SourceEdgeRunReader> reader;    /// over *stream (non-movable => held by pointer, destroyed before stream)
};

/// Open a typed source-edge run. The NDJSON header must identify a `cas_run` of kind `source_edge`;
/// otherwise opening fails closed. The memory overload borrows caller-owned bytes. The backend overload
/// streams the write-once object under `policy`: the reader itself holds one record-sized buffer, but the open stream
/// underneath it buffers on its own terms, unbounded and unmeasured here.
SourceEdgeRunView openSourceEdgeRun(std::string_view bytes);
SourceEdgeRunView openSourceEdgeRun(CasOperation & op, const String & key, const Retry & policy = Retry::standard());
/// `openSourceEdgeRun` that answers empty for an absent object instead of throwing.
std::optional<SourceEdgeRunView> tryOpenSourceEdgeRun(CasOperation & op, const String & key, const Retry & policy);

/// What the rows of inherited source-edge runs of one shard are checked against: the pool's GC shard count, the round
/// of the `gc/state` that adopted the fold seal naming the runs, and that seal's condemned summary of the shard.
struct AdoptedRunContext
{
    uint64_t gc_shards = 0;
    uint64_t parent_round = 0;
    CondemnedSummary summary;
    /// Throw mode only: called with the refusal text before an absent run is raised as `CORRUPTED_DATA`; throws to end
    /// the reading as something else.
    std::function<void(const String & failure)> on_absent_run = {};
};

/// Reads the source-edge runs a GC shard inherits from its parent fold seal. It opens each run typed,
/// checks every raw row before the caller sees it, and verifies the seal checksum of each run once it is drained.
/// A row is refused with `CORRUPTED_DATA` when it is an edge at the sentinel source id 0, a sentinel marker at another
/// source id, a second sentinel row of one blob, a blob of another shard, below the previous row in
/// `(BlobRef, source_id)` order, or a condemned row stamped after the parent round. The message names the run's key,
/// the shard and the row, and ends with `kCorruptBookkeeping`. Once the last run is drained, the condemned rows read
/// must match the seal's summary of the shard in all three fields, or the reader refuses the same way. Every refusal
/// names the run's key. A run that fails to decode, is absent or fails its seal checksum is refused too. In `Throw` mode an
/// absent run reaches `AdoptedRunContext::on_absent_run` first.
class AdoptedRunReader
{
public:
    /// `Throw` raises each refusal as `CORRUPTED_DATA`, for the readers that act on the rows. `Report` ends the reading
    /// at the first refusal and keeps it in `refusal`, for the read-only views that must show what GC would refuse.
    enum class OnRefusal : uint8_t { Throw, Report };

    struct Refusal
    {
        /// The run the refusal names; the last run of the shard for a summary refusal, empty when the shard has none.
        String run_key;
        String message;
    };

    /// The policy each run is opened under, asked once per run so a caller's deadline applies to every open.
    using RunPolicy = std::function<Retry()>;

    /// `runs` are the parent seal's runs of `shard`, in seal order; the reader borrows them. Without `run_policy_`
    /// each run is opened under `Retry::standard`.
    AdoptedRunReader(CasOperation & op_, const std::vector<RunRef> & runs_, uint64_t shard_, AdoptedRunContext context_,
                     OnRefusal on_refusal_ = OnRefusal::Throw, RunPolicy run_policy_ = {});

    /// The next row of the open run; false once that run's trailer is consumed, or before the first `openNextRun`.
    bool nextInRun(SourceEdgeRecord & rec);
    /// Verifies the drained open run against its seal checksum and opens the next one; false when no run is left, after
    /// the summary check.
    bool openNextRun();
    /// The next row of any run; false once every run is drained and verified.
    bool next(SourceEdgeRecord & rec);
    /// The run the last row or refusal came from.
    const RunRef & currentRun() const;
    /// In `Report` mode, the refusal that ended the reading; empty while every check passed.
    const std::optional<Refusal> & refusal() const { return refused; }

private:
    bool nextInRunChecked(SourceEdgeRecord & rec);
    bool openNextRunChecked();
    /// Runs `read`; in `Report` mode a `CORRUPTED_DATA` it throws becomes `refused` and ends the reading.
    template <typename Read>
    bool reportingRefusal(Read && read);
    void checkRow(const SourceEdgeRecord & rec);
    [[noreturn]] void refuseRow(const SourceEdgeRecord & rec, const String & what) const;
    /// `Report`: keeps the refusal and returns false. `Throw`: asks the hook, then raises `CORRUPTED_DATA`.
    bool refuseAbsentRun(const String & key);
    void checkSummary() const;

    CasOperation & op;
    const std::vector<RunRef> & runs;
    const uint64_t shard;
    const AdoptedRunContext context;
    const OnRefusal on_refusal;
    const RunPolicy run_policy;
    std::optional<Refusal> refused;

    size_t next_run = 0;
    std::optional<SourceEdgeRunView> view;
    bool drained = false;
    bool finished = false;
    /// The summary of the condemned rows read so far, in the seal's terms.
    CondemnedSummary counted;
    std::optional<SourceEdgeKey> previous_key;
    /// Rows are sorted, so two sentinel rows of one blob are adjacent among the sentinels.
    std::optional<BlobRef> last_sentinel_blob;
};

/// How many times a read-only view takes the adopted snapshot again after a refusal under a `gc/state` that moved:
/// a round prunes the runs of a generation a few adoptions later, so a run gone under a newer state is no corruption.
inline constexpr size_t kAdoptedSnapshotReadAttempts = 3;

/// Store a deterministic write-once artifact (same inputs => byte-identical bytes): the blob in-degree
/// runs and fold seals. `create`; a `Conflict` means the write was refused, and only what its resolve
/// read OBSERVED decides what that means: byte-equal bytes are our own deterministic replay (adopt,
/// no-op), divergent bytes or a key that reads as absent are impossible under correct operation and
/// fail closed with `CORRUPTED_DATA` rather than let a divergent artifact disagree with the adopted
/// snapshot, and an unobserved key proves nothing and is reported as the ordinary refusal it is --
/// a corruption verdict there would be a deterministic local failure no caller retries. It is
/// NOT for observation-bearing artifacts (outcome logs) — those carry HEAD-observed
/// incarnations that two observers may legitimately differ on and keep first-durable-write-wins semantics.
void putDeterministicArtifact(CasOperation & op, const String & key, const String & bytes);

/// One source-edge update before merging: the edge `(ref, source_id)`, and whether it is an activation
/// (+edge) or a removal (−edge). Idempotent under re-fold at the merge (set membership, not a counter).
struct BlobDelta
{
    BlobRef ref{};
    UInt128 source_id{};   /// `sourceEdgeId(ManifestId, path)` — an edge identity, not a content hash
    bool remove = false;
    /// Round-local index of the ref transaction that emitted this delta, into `Cas::TxnApplyLedger`.
    /// NEVER persisted and never part of any comparator: it exists only so the reducer can prove it
    /// consumed at least one delta from every transaction the round declared covered (probe B2).
    ///
    /// New fields go LAST: tests brace-initialise a `BlobDelta` positionally as `{ref, source_id, remove}`, and a
    /// field inserted ahead of `remove` silently turns every removal delta into an activation.
    uint32_t txn_ordinal = 0;
    /// Raw byte size of the blob, as the manifest entry records it. Feeds the pool's payload-byte sums.
    uint64_t size = 0;
};

/// The fold's per-edge row runs over potentially millions of records per round, so its size is a
/// deliberate property: a growth is a hot-path change and must be argued as one. 72 is accepted for
/// `size`, which must travel with the delta through bucketing, sorting and rebuild flushes; a side map
/// keyed by blob would break the per-flush memory bound.
static constexpr size_t kBlobDeltaSize = 72;
static_assert(sizeof(BlobDelta) == kBlobDeltaSize,
              "BlobDelta is the fold's hot per-edge row; growing it is a hot-path change");

/// One orphan-manifest source edge to retire without pretending it came from a ref transaction.
/// The reducer applies this as an idempotent exact-key removal, but it deliberately consumes no B2
/// transaction ordinal and an already-absent edge is not an unmatched-remove correctness signal.
struct BlobSourceRetirement
{
    BlobRef ref{};
    UInt128 source_id{};
    uint64_t size = 0;   /// raw byte size of the blob, as in `BlobDelta::size`
};

/// A row moved to the incarnation now at its key, and the token it held before.
struct ReplacedEntry
{
    size_t row = 0;            /// in `RetiredMergeResult::still_retired`, which is append-only
    PersistedEtag old_token;   /// what the republication replaced
};

/// One example of an unmatched-remove delta, kept for the caller's single once-per-round WARNING
/// (see `RetiredMergeResult::unmatched_removes` below) — naming the blob and source id is enough to
/// start an investigation without logging every occurrence from the hot inner loop.
struct UnmatchedRemoveExample
{
    BlobRef ref{};
    UInt128 source_id{};
};

/// A pending row whose body `HEAD` in the fold showed the row's own incarnation. The caller sends
/// `DELETE B If-Match <raw token of observed>` after the fold; the run already holds the row as `standing`.
struct BodyDelete
{
    RetiredEntry entry;
    std::optional<Meta> observed;
};

/// How often one diagnostic condition occurred, and its first nonempty example for the round's one ERROR line.
struct CountWithExample
{
    uint64_t count = 0;
    String example;

    /// `make_example` runs only while no nonempty example is kept.
    template <typename MakeExample>
    void note(MakeExample && make_example)
    {
        ++count;
        if (example.empty())
            example = make_example();
    }

    void merge(const CountWithExample & other)
    {
        count += other.count;
        if (example.empty())
            example = other.example;
    }
};

/// Outcome of the retired merge: the same
/// streaming pass that folds edges settles every prior retired entry and detects new candidates.
struct RetiredMergeResult
{
    std::vector<RetiredEntry> still_retired;   /// every row the output run holds, in run order
    std::vector<RetiredEntry> confirmed;       /// rows this pass wrote `pending` after a confirmed intent create
    std::vector<RetiredEntry> spared;          /// in-degree above zero: row dropped
    std::vector<BodyDelete> body_deletes;      /// rows written `standing` whose body the caller deletes before the commit
    std::vector<RetiredEntry> found_absent;    /// rows, as they were before this pass, that it moved to `standing` because their body was absent
    std::vector<WriteOnceKey> intent_deletes;  /// intents of incarnations observed gone; the caller deletes them before the commit
    /// Of `spared`, the intents whose `HEAD` showed another incarnation; deleted in the same batch as `intent_deletes`.
    std::vector<WriteOnceKey> spare_intent_deletes;
    std::vector<ReplacedEntry> replaced;  /// rows moved to the incarnation now at their key
    std::vector<RetiredEntry> adopted;    /// rows this pass wrote for nominated intents that had no row
    /// Intent creates that were sent and not confirmed; the row stays a candidate. The example is the create's detail.
    CountWithExample unconfirmed_creates;
    /// Observations and rows whose token names no incarnation; nothing is created or deleted for them. The examples
    /// below are blob keys.
    CountWithExample rejected_tokens;
    /// `standing` rows whose `HEAD` showed their own token again: carried, nothing deleted.
    CountWithExample standing_anomalies;
    /// Bodies shorter than the pool's blob envelope: no row is written for them, a row is carried, nothing is
    /// deleted.
    CountWithExample undecodable_bodies;
    /// Such bodies at spared rows: the row is dropped, its intent kept, nothing deleted.
    CountWithExample undecodable_spares;

    /// Count of `remove == true` deltas that matched no presence for their `(BlobRef, source_id)` key —
    /// neither the prior run nor an earlier delta in the same `scattered` batch had activated it. The
    /// in-degree model is a SET, so an unmatched remove is a per-key no-op BY DESIGN (never a false
    /// deletion), but a persistent nonzero rate means removal deltas are reaching the reducer without
    /// their matching activation, which is a correctness signal worth paging on. See
    /// `ProfileEvents::CASGCUnmatchedRemoveDeltas`.
    uint64_t unmatched_removes = 0;
    /// Blob keys with at least one surviving edge in the output run, and those edges.
    uint64_t blobs_referenced = 0;
    uint64_t blob_references = 0;
    /// Payload-byte deltas of this merge, by unit. A reference is one edge; a distinct blob is one blob with edges.
    uint64_t reference_bytes_added = 0;     /// per blob with more edges than before: edges gained * size
    uint64_t reference_bytes_removed = 0;   /// per blob with fewer edges than before: edges lost * size
    uint64_t distinct_bytes_added = 0;      /// size of each blob that went from no edge to some
    uint64_t distinct_bytes_removed = 0;    /// size of each blob that went from some edges to none
    /// A size was missing, two sizes of one blob differed, or a sum overflowed: the four byte figures are not to be trusted.
    bool doubt = false;
    uint64_t retirements_matched = 0;       /// source retirements that found their edge present
    /// The prior run's totals over the blobs this merge touched or passed: `blobs_referenced` and `blob_references`
    /// minus these give the count deltas of a reduced shard.
    uint64_t prior_blobs_referenced = 0;
    uint64_t prior_blob_references = 0;
    /// The first unmatched remove observed this merge, for the caller's WARNING (one example is enough
    /// to start an investigation; logging every occurrence would flood a hot per-edge inner loop).
    std::optional<UnmatchedRemoveExample> unmatched_remove_example;
};

/// Cumulative per-round cap over EVERY destructive-or-observability-write work family a round touches —
/// blob intent creates and body deletes (this file), the orphan-manifest planner's namespace fan-out and recovery
/// walk (`CasOrphanManifestSweep.cpp`), ref-object/generation-prefix cleanup, the post-CAS hand-off
/// reclaim, the post-CAS manifest-body cleanup, and the `GcOutcomes` audit log (`CasGc.cpp`). One instance
/// is owned by `Gc::runRegularRound` per round and passed by reference/pointer into each family's call
/// in turn, so a cap is cumulative across the WHOLE round, not reset per shard or per namespace -- except
/// `max_outcome_log_bytes`, which is per shard. `0` in any bound is unbounded, the same opt-out
/// convention every other CAS round budget uses, except `max_outcome_log_bytes`: it defaults to 128 MiB
/// and at `0` drops every row. A default-constructed instance therefore reproduces pre-budget behavior
/// everywhere but for that limit. Exhausting a bound never drops
/// WORK: each destructive family's caller carries the excess in its own already-durable pipeline (still
/// `delete_pending`/condemned rows, a retained sweep candidate, a ref object left for next round) and
/// retries next round with a fresh budget, or -- where nothing durable is left to carry (manifest cleanup,
/// the outcome log) -- exhaustion drops only the redundant record of a decision the round already made
/// safely elsewhere (see each field's own comment). Reusable as-is by a future bounded-parallel-walk: give
/// each worker an atomic increment (or a partitioned share of a bound) instead of inventing a new
/// accounting shape.
/// A per-round cap on slots taken in run order. A round that spends it resumes the next round after the last
/// (shard, blob) that took a slot, so a row that takes a slot without progress cannot hold it in every round.
struct RotatingBudget
{
    using RunPosition = std::pair<uint64_t, BlobRef>;

    uint64_t cap = 0;   /// 0 is unbounded
    uint64_t used = 0;
    std::optional<RunPosition> resume_after;
    std::optional<RunPosition> last_taken;

    bool available() const { return cap == 0 || used < cap; }
    bool admits(uint64_t shard, const BlobRef & ref) const
    {
        return available() && (!resume_after || *resume_after < RunPosition{shard, ref});
    }
    void take(uint64_t shard, const BlobRef & ref)
    {
        ++used;
        last_taken = RunPosition{shard, ref};
    }
    /// Where the next round resumes: after the last slot when the budget ran out, else from the start.
    std::optional<RunPosition> nextResumeAfter() const
    {
        return available() ? std::nullopt : last_taken;
    }
};

struct GcRoundWorkBudget
{
    /// A slot is taken when a job admitted to create starts, so a key whose create never confirms cannot take the
    /// budget ahead of the keys behind it in every round.
    RotatingBudget intent_creates;
    /// A slot is taken by a `pending` row's body `HEAD`, even when the row is carried after it, so such a row cannot
    /// take the slot ahead of the rows behind it in every round.
    RotatingBudget redeletes;

    /// Orphan-manifest planner (`planManifestCursorPage` / `activeManifestKeys`): how many DISTINCT
    /// namespaces the sweep may build a fresh protection view for in total this round (cumulative
    /// across pages, not per page), and how many ref-log GET/decode
    /// operations the owner recovery and the committed-tail walk may spend in total across every
    /// namespace this round. Both caps exist because building a namespace's protection view (a catalog-authoritative
    /// table recovery plus a committed-tail walk) is the expensive, potentially-unbounded step the
    /// nomination/list budgets never covered.
    uint64_t max_sweep_namespaces = 0;
    uint64_t max_sweep_recovery_ops = 0;
    uint64_t sweep_namespaces_used = 0;
    uint64_t sweep_recovery_ops_used = 0;

    bool sweepNamespaceAvailable() const { return max_sweep_namespaces == 0 || sweep_namespaces_used < max_sweep_namespaces; }
    bool sweepRecoveryOpAvailable() const { return max_sweep_recovery_ops == 0 || sweep_recovery_ops_used < max_sweep_recovery_ops; }

    /// Cleanup families (`Gc::cleanupRefObjects`, `deletePrefixWholesale`'s caller in
    /// `Gc::pruneSupersededGenerations`). `deletePrefixWholesale` already takes a `bounded_remaining`
    /// count; `prefixWholesaleRemaining` turns the shared round budget into that same count (its ONE
    /// unbounded sentinel, `0 == max_prefix_wholesale_objects`, maps to the function's own "no cap"
    /// value, `UINT64_MAX`) so every caller can pass "the round's remainder" instead of `UINT64_MAX`
    /// outright.
    uint64_t max_ref_cleanup_objects = 0;
    uint64_t ref_cleanup_objects_used = 0;
    uint64_t max_prefix_wholesale_objects = 0;
    uint64_t prefix_wholesale_objects_used = 0;

    bool refCleanupAvailable() const { return max_ref_cleanup_objects == 0 || ref_cleanup_objects_used < max_ref_cleanup_objects; }
    uint64_t prefixWholesaleRemaining() const
    {
        if (max_prefix_wholesale_objects == 0)
            return std::numeric_limits<uint64_t>::max();
        return prefix_wholesale_objects_used < max_prefix_wholesale_objects
            ? max_prefix_wholesale_objects - prefix_wholesale_objects_used : 0;
    }

    /// The post-CAS hand-off reclaim (`Gc::runRegularRound`) draws from its OWN reserve, never from
    /// `max_prefix_wholesale_objects` above. The prune is safe to under-serve in any one round -- its
    /// cursor never regresses, so a partially-drained generation is simply finished next round -- but the
    /// hand-off is a ONE-SHOT event with no reclaimer behind it besides `fsck`: a generation it cannot
    /// fully reclaim this round is never revisited (the parent-seal difference that triggers it does not
    /// recur once the ref has moved). Sharing one pool would let a prune-heavy round starve the hand-off
    /// to zero every time; a separate reserve makes that impossible regardless of how much the prune
    /// consumes.
    uint64_t max_handoff_prefix_wholesale_objects = 0;
    uint64_t handoff_prefix_wholesale_objects_used = 0;

    uint64_t handoffPrefixWholesaleRemaining() const
    {
        if (max_handoff_prefix_wholesale_objects == 0)
            return std::numeric_limits<uint64_t>::max();
        return handoff_prefix_wholesale_objects_used < max_handoff_prefix_wholesale_objects
            ? max_handoff_prefix_wholesale_objects - handoff_prefix_wholesale_objects_used : 0;
    }

    /// `GcOutcomes` per-shard body (`Gc::runRegularRound`'s `redelete`/`spared` loops): a pure
    /// observability record of a settlement decision that has ALREADY happened -- the merge unconditionally
    /// decides `spared` for any entry whose in-degree recovered (INV_NO_LOSS: a fresh dedup-adopt must
    /// never be treated as still condemned, past any budget), so this cap governs only whether the decision
    /// gets an audit-log row, never the decision itself. Nothing is retained or retried on exhaustion --
    /// there is nothing left to retry, the entry already left the retired pipeline correctly.
    uint64_t max_outcome_entries = 0;
    uint64_t outcome_entries_used = 0;

    bool outcomeEntryAvailable() const { return max_outcome_entries == 0 || outcome_entries_used < max_outcome_entries; }

    /// Byte limit of the encoded outcome log of ONE shard, independent of the entry budget (the tighter
    /// of the two wins). It keeps the log under the format's decompressed object cap, which only the
    /// decoder enforces. Rows past it are dropped like rows past the entry budget.
    static constexpr uint64_t kDefaultMaxOutcomeLogBytes = 128ULL * 1024 * 1024;
    uint64_t max_outcome_log_bytes = kDefaultMaxOutcomeLogBytes;

    struct OutcomeLogLedger
    {
        uint64_t bytes = kOutcomeLogFramingBound;
        uint64_t dropped = 0;
    };
    std::map<uint64_t, OutcomeLogLedger> outcome_log_ledgers;

    /// True if the audit row of `entry` for `shard` may be recorded; charges the entry and byte budgets.
    bool admitOutcomeRow(uint64_t shard, const OutcomeEntry & entry)
    {
        if (!outcomeEntryAvailable())
            return false;
        OutcomeLogLedger & ledger = outcome_log_ledgers.try_emplace(shard).first->second;
        const uint64_t row_bound = outcomeRowEncodedBound(entry);
        if (ledger.bytes + row_bound > max_outcome_log_bytes)
        {
            ++ledger.dropped;
            return false;
        }
        ledger.bytes += row_bound;
        ++outcome_entries_used;
        return true;
    }
};

/// The round inputs and outputs of one shard's fold. Default options fold edges only: no row is decided and no
/// request but the run's own write is sent, as the rebuild needs.
struct ShardFoldOptions
{
    uint64_t current_round = 0;
    uint64_t condemn_round = 0;
    FoldJobs jobs = {};
    /// The decision `HEAD` sources: a touched key with a row, a pending row's body delete, a spared row.
    BlobHeadFn peek_head = {};
    BlobHeadFn pending_head = {};
    BlobHeadFn spare_head = {};
    RetiredMergeResult * out_retired = nullptr;
    bool suppress_destructive = false;
    /// When set, one byte per consumed delta at `[delta.txn_ordinal]`; the caller sizes it to cover every ordinal
    /// in the deltas. A vector, not a callback: it is written once per delta.
    std::vector<uint8_t> * out_applied_by_txn_ordinal = nullptr;
    std::vector<BlobSourceRetirement> source_retirements = {};
    /// Shared by every shard's fold of one round, with its create and redelete resume positions; null is unbounded.
    GcRoundWorkBudget * work_budget = nullptr;
    const PendingHeadHints * pending_hints = nullptr;
    std::vector<Layout::ParsedBlobIntentKey> intent_nominations = {};
    /// Runs every `kMergeRowsPerStopCheck` merge steps; it throws to end the fold before its run is written.
    std::function<void()> throw_if_stopped = {};
};

inline constexpr size_t kMergeRowsPerStopCheck = 256;

/// Merge the parent generation's source-edge run segments of `shard` with `scattered` deltas into one
/// write-once run under `blobTargetRunKey(new_generation, attempt, shard, 0)`, and return its `RunRef`.
/// Streaming: both inputs are merged in `(blob, source_id)` order, and an edge present twice is one
/// edge, so a re-fold is idempotent. `prior_runs` are the parent seal's exact references for `shard`; empty is
/// an empty baseline. They are read through `AdoptedRunReader` with `parent`; a pass that condemns stamps its rows
/// later than `parent.parent_round`. A blob whose edge set becomes empty is written as a zero-marker row.
/// The prior run's `RunMarker::Condemned` rows ride the source-edge run at the zero-sentinel key
/// (`source_id = 0`), so the prior run is also the retired input.
/// Each blob is decided when the merge closes it, after the round's cut and before the output run is written,
/// by `decideIntentStep`, with the decision `HEAD` that `decisionHeadNeed` names.
/// A row minted in this pass is written as decided and gets no second decision. A hook that is unset makes the
/// rows that need it carry unchanged, and a spared row is dropped instead.
/// A fresh transition (no row, at zero, touched) is decided by a `jobs.start_fresh` job, which sends its `HEAD` and,
/// on `Create`, its intent create; without `start_fresh` it decides nothing. A row's create is a `jobs.start_create`
/// job. A create needs `start_create` and a free create slot of `work_budget`; the slot is charged when the job
/// starts, also when a fresh transition's `HEAD` then shows nothing to condemn. Up to `jobs.window` jobs are
/// unanswered while the merge goes on; answers are taken in start order, and the run is written in merge order once
/// each record's own answer is in. A job that throws fails the fold. With `suppress_destructive` no body or intent
/// delete is decided.
/// `pending_hints`, when set, lets the merge hint the `HEAD`s of later pending and spared rows of the open segment.
/// `intent_nominations` are listed intents of this shard. They visit their key without touching it, and are adopted
/// after the key's own rules: a key with no row in the prior run, none from this pass, at zero, gets a row from
/// `peek_head` for the first nomination of the key, after the key's fresh-transition answer if it has one:
/// `candidate(t)` when the body shows the intent's token `t`,
/// `standing(t)` when it is absent or shows another identity. A nomination without a tag, or any nomination in a
/// suppressed round, is a `LOGICAL_ERROR`. Adoption sends no create and no delete; without `peek_head` nothing is adopted.
/// The merge order is `SourceEdgeKey`'s.
RunRef foldDeltasIntoGeneration(CasOperation & op, const Layout & layout, const std::vector<RunRef> & prior_runs,
                                AdoptedRunContext parent, uint64_t new_generation, uint64_t attempt, uint64_t shard,
                                std::vector<BlobDelta> scattered, ShardFoldOptions options = {});

/// The rows of one GC shard's adopted runs that a deletion preview shows.
struct AdoptedShardPreview
{
    /// Blobs written at in-degree 0.
    std::vector<BlobRef> zero;
    std::vector<SourceEdgeRecord> condemned;
    /// What a round would refuse in these runs; when set, both lists are empty.
    std::optional<AdoptedRunReader::Refusal> refusal;
};

/// Reads the adopted runs of `shard` once, through `AdoptedRunReader` in `Report` mode, and keeps the rows only when
/// every run and the shard's summary passed its checks.
AdoptedShardPreview previewAdoptedShard(CasOperation & op, const std::vector<RunRef> & runs, uint64_t shard,
                                        AdoptedRunContext context);

}
