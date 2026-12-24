#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasBlobInDegree.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcShardPlan.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasIntentRules.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasWireVocab.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasBlobDigest.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasCodecUtil.h>
#include <IO/ReadBufferFromMemory.h>
#include <IO/WriteBufferFromString.h>
#include <base/defines.h>
#include <Common/Exception.h>
#include <Common/ProfileEvents.h>
#include <Common/SensitiveDataMasker.h>
#include <Common/logger_useful.h>

namespace ProfileEvents
{
    extern const Event CASGCUnmatchedRemoveDeltas;
    extern const Event CASGCIntentTokenRejected;
    extern const Event CASGCIntentStandingAnomaly;
}
#include <city.h>
#include <fmt/ranges.h>
#include <algorithm>
#include <deque>
#include <memory>
#include <optional>
#include <variant>

namespace DB
{
namespace ErrorCodes
{
    extern const int CORRUPTED_DATA;
    extern const int LOGICAL_ERROR;
}
}

namespace DB::Cas
{

namespace
{

const UInt128 kZeroSourceId{0};

/// The message of the `CORRUPTED_DATA` an absent run raises, masked as `Exception` masks it, built without the exception.
String absentRunMessage(const String & key)
{
    String message = fmt::format("CAS source-edge run: object {} is absent", key);
    if (auto masker = SensitiveDataMasker::getInstance())
        masker->wipeSensitiveData(message);
    return message;
}

/// A digest wider than its algorithm's own width is a programming bug, not corrupted data: chassert, not throw.
SourceEdgeKey sourceEdgeKeyOf(const BlobRef & ref, const UInt128 & source_id)
{
    const size_t digest_len = blobHashLenFor(ref.algo);
    for (size_t i = digest_len; i < ref.digest.bytes.size(); ++i)
        chassert(ref.digest.bytes[i] == 0, fmt::format("source-edge key: non-zero byte at tail position {} (digest_len={})", i, digest_len));
    return SourceEdgeKey{ref, source_id};
}

/// Streams a shard's prior source-edge runs for the fold merge, plus up to `kPendingHeadLookaheadRows` decoded rows
/// while a pending-row scan is buffering. Rows come from `AdoptedRunReader`, which checks them; this cursor only drops
/// zero markers, which are per-generation and never carried, and exposes surviving edges and condemned rows in
/// `(blob, source_id)` order. An empty `segments` is the fresh-pool / empty baseline.
class PriorEdgeCursor
{
public:
    PriorEdgeCursor(CasOperation & op, const std::vector<RunRef> & segments, uint64_t shard, AdoptedRunContext parent)
        : runs(op, segments, shard, parent)
    {
        advance();
    }

    bool valid() const { return has_current; }
    const SourceEdgeKey & key() const { return current.key; }
    /// The value byte of the current row: `RunMarker::Edge` (a surviving edge) or `RunMarker::Condemned` (a retired
    /// sentinel row). Zero markers are never surfaced (dropped on carry).
    RunMarker rowType() const { return current.type; }
    /// The decoded retired sentinel for the current row (only valid when `rowType() == RunMarker::Condemned`).
    const CondemnedRow & condemnedRow() const { return current.condemned; }

    /// Advance to the next surviving edge OR retired sentinel, crossing run boundaries.
    void advance()
    {
        if (!lookahead.empty())
        {
            current = std::move(lookahead.front());
            lookahead.pop_front();
            current_offered = offered_ahead > 0;
            if (offered_ahead > 0)
                --offered_ahead;
            has_current = true;
            return;
        }
        current_offered = false;
        while (true)
        {
            if (auto row = pullRow())
            {
                current = std::move(*row);
                has_current = true;
                return;
            }
            /// The drained run's checksum is verified here, before the fold acts on any row of the next one.
            if (!runs.openNextRun())
            {
                has_current = false;
                return;
            }
        }
    }

    /// Offers the condemned rows from the current row onward, in order, each until `offer` accepts it: rows
    /// of the OPEN run are decoded into a buffer of at most `max_rows`. Stops when `offer` returns false
    /// (that row is offered again next time), the buffer is full, or the open run ends: opening the next run,
    /// and verifying the checksum of the one that ends, stay with `advance`. Rows are checked as `advance`
    /// checks them, so a corrupt row throws here a few rows early.
    void scanAhead(size_t max_rows, const std::function<bool(const BlobRef &, const CondemnedRow &)> & offer)
    {
        if (has_current && !current_offered)
        {
            if (!offerRow(current, offer))
                return;
            current_offered = true;
        }
        while (offered_ahead < lookahead.size())
        {
            if (!offerRow(lookahead[offered_ahead], offer))
                return;
            ++offered_ahead;
        }
        while (lookahead.size() < max_rows)
        {
            auto row = pullRow();
            if (!row)
                return;
            lookahead.push_back(std::move(*row));
            if (!offerRow(lookahead.back(), offer))
                return;
            ++offered_ahead;
        }
    }

private:
    struct Row
    {
        SourceEdgeKey key;
        BlobRef ref;
        RunMarker type = RunMarker::Edge;
        CondemnedRow condemned;
    };

    static bool offerRow(const Row & row, const std::function<bool(const BlobRef &, const CondemnedRow &)> & offer)
    {
        if (row.type != RunMarker::Condemned)
            return true;
        return offer(row.ref, row.condemned);
    }

    /// The next surviving edge or retired sentinel of the open run; nullopt once it is drained.
    std::optional<Row> pullRow()
    {
        SourceEdgeRecord rec;
        while (runs.nextInRun(rec))
        {
            if (rec.marker == RunMarker::Zero)
                continue;
            if (rec.marker == RunMarker::Condemned)
                return Row{.key = sourceEdgeKeyOf(rec.ref, rec.source_id), .ref = rec.ref,
                           .type = RunMarker::Condemned, .condemned = condemnedRowOf(rec)};
            return Row{.key = sourceEdgeKeyOf(rec.ref, rec.source_id), .ref = rec.ref,
                       .type = RunMarker::Edge, .condemned = {}};
        }
        return std::nullopt;
    }

    AdoptedRunReader runs;
    Row current;
    bool has_current = false;
    bool current_offered = false;
    /// Rows decoded ahead of `current`; the first `offered_ahead` of them were offered.
    std::deque<Row> lookahead;
    size_t offered_ahead = 0;
};

}

AdoptedRunReader::AdoptedRunReader(CasOperation & op_, const std::vector<RunRef> & runs_, uint64_t shard_,
                                   AdoptedRunContext context_, OnRefusal on_refusal_, RunPolicy run_policy_)
    : op(op_), runs(runs_), shard(shard_), context(std::move(context_)), on_refusal(on_refusal_), run_policy(std::move(run_policy_))
{
}

template <typename Read>
bool AdoptedRunReader::reportingRefusal(Read && read)
{
    if (refused)
        return false;
    if (on_refusal == OnRefusal::Throw)
        return read();
    try
    {
        return read();
    }
    catch (const Exception & e)
    {
        /// A query's stored cause is no finding about the run, whatever its code.
        if (e.code() != ErrorCodes::CORRUPTED_DATA || isQueryStoredCause(std::current_exception()))
            throw;
        refused = Refusal{.run_key = next_run > 0 ? currentRun().key : String{}, .message = e.message()};
        view.reset();
        return false;
    }
}

bool AdoptedRunReader::nextInRun(SourceEdgeRecord & rec)
{
    return reportingRefusal([&] { return nextInRunChecked(rec); });
}

bool AdoptedRunReader::openNextRun()
{
    return reportingRefusal([&] { return openNextRunChecked(); });
}

bool AdoptedRunReader::nextInRunChecked(SourceEdgeRecord & rec)
{
    if (!view || drained)
        return false;
    bool got = false;
    try
    {
        got = view->next(rec);
    }
    catch (Exception & e)
    {
        /// The row read refills from the store, so this can be a stopped query's shared exception.
        if (e.code() == ErrorCodes::CORRUPTED_DATA)
            addMessageUnlessQueryStoredCause(e, fmt::format("in CAS source-edge run `{}` of GC shard {}", currentRun().key, shard));
        throw;
    }
    if (!got)
    {
        drained = true;
        return false;
    }
    checkRow(rec);
    return true;
}

bool AdoptedRunReader::openNextRunChecked()
{
    if (view)
    {
        chassert(drained);
        try
        {
            view->verifyAgainst(currentRun().checksum);
        }
        catch (Exception & e)
        {
            if (e.code() == ErrorCodes::CORRUPTED_DATA)
                e.addMessage(fmt::format("in CAS source-edge run `{}` of GC shard {}", currentRun().key, shard));
            throw;
        }
        view.reset();
    }
    if (next_run >= runs.size())
    {
        if (!finished)
        {
            finished = true;
            checkSummary();
        }
        return false;
    }
    drained = false;
    /// Typed open validates the NDJSON header before any row is consumed.
    const String & key = runs[next_run++].key;
    view = tryOpenSourceEdgeRun(op, key, run_policy ? run_policy() : Retry::standard());
    if (!view)
        return refuseAbsentRun(key);
    return true;
}

bool AdoptedRunReader::refuseAbsentRun(const String & key)
{
    /// No exception exists before the absence is classified: constructing a `CORRUPTED_DATA` counts it, dropping it logs it.
    if (on_refusal == OnRefusal::Report)
    {
        refused = Refusal{.run_key = key, .message = absentRunMessage(key)};
        return false;
    }
    if (context.on_absent_run)
        context.on_absent_run(absentRunMessage(key));
    throw Exception(ErrorCodes::CORRUPTED_DATA, "CAS source-edge run: object {} is absent", key);
}

bool AdoptedRunReader::next(SourceEdgeRecord & rec)
{
    while (!nextInRun(rec))
        if (!openNextRun())
            return false;
    return true;
}

const RunRef & AdoptedRunReader::currentRun() const
{
    chassert(next_run > 0);
    return runs[next_run - 1];
}

void AdoptedRunReader::refuseRow(const SourceEdgeRecord & rec, const String & what) const
{
    throw Exception(ErrorCodes::CORRUPTED_DATA,
        "CAS source-edge run `{}` of GC shard {}: the row of blob {} source {} {}. {}",
        currentRun().key, shard, blobIdOf(rec.ref), u128ToHex(rec.source_id), what, kCorruptBookkeeping);
}

void AdoptedRunReader::checkRow(const SourceEdgeRecord & rec)
{
    /// The merge decides a blob from the rows of its own shard alone, and assumes them sorted.
    if (blobShard(rec.ref, context.gc_shards) != shard)
        refuseRow(rec, fmt::format("belongs to GC shard {} of {}, not to shard {} whose run holds it",
            blobShard(rec.ref, context.gc_shards), context.gc_shards, shard));
    const SourceEdgeKey key{rec.ref, rec.source_id};
    if (previous_key && key < *previous_key)
        refuseRow(rec, "sorts before the row above it");
    previous_key = key;
    if (rec.source_id == kZeroSourceId)
    {
        /// A sentinel key carries exactly one row per blob and never an edge.
        if (rec.marker == RunMarker::Edge)
            refuseRow(rec, "is an active edge at the reserved sentinel source_id 0");
        if (last_sentinel_blob == rec.ref)
            refuseRow(rec, "is a duplicate sentinel row for one blob");
        last_sentinel_blob = rec.ref;
    }
    else if (rec.marker != RunMarker::Edge)
    {
        refuseRow(rec, fmt::format("is a sentinel row type 0x{:02x} at a non-sentinel key", static_cast<uint8_t>(rec.marker)));
    }
    /// The parent round stamped every row it condemned; a later stamp would reach the rules on the cut that minted it.
    if (rec.marker == RunMarker::Condemned && rec.condemn_round > context.parent_round)
        refuseRow(rec, fmt::format("is stamped with round {}, after the parent round {}", rec.condemn_round, context.parent_round));
    if (rec.marker == RunMarker::Condemned)
    {
        ++counted.condemned_total;
        if (rec.delete_pending)
            ++counted.pending_total;
        else
            counted.oldest_nonpending_condemn_round = std::min(counted.oldest_nonpending_condemn_round, rec.condemn_round);
    }
}

void AdoptedRunReader::checkSummary() const
{
    /// A round decides from the summary whether to confirm `gc/state` before it deletes, and a carried shard keeps its
    /// summary unread, so a summary that differs from its rows must not be acted on.
    if (counted == context.summary)
        return;
    const auto round = [](uint64_t r) { return r == std::numeric_limits<uint64_t>::max() ? String("none") : std::to_string(r); };
    std::vector<String> keys;
    for (const RunRef & run : runs)
        keys.push_back(run.key);
    throw Exception(ErrorCodes::CORRUPTED_DATA,
        "CAS GC shard {} ({}): its rows hold {} condemned, {} pending, oldest non-pending round {}, but the parent fold "
        "seal's summary states {} condemned, {} pending, oldest non-pending round {}. {}",
        shard, keys.empty() ? String("no source-edge run") : fmt::format("source-edge run `{}`", fmt::join(keys, "`, `")),
        counted.condemned_total, counted.pending_total, round(counted.oldest_nonpending_condemn_round),
        context.summary.condemned_total, context.summary.pending_total, round(context.summary.oldest_nonpending_condemn_round),
        kCorruptBookkeeping);
}

FreshTransitionAnswer runFreshTransition(
    const BlobRef & ref, const IntentRuleInput & input, const BlobHeadFn & head,
    const std::function<IntentCreateResult(const BlobRef &, const CanonicalIdentity &)> & create)
{
    FreshTransitionAnswer answer;
    answer.head = head(ref);
    answer.decision = decideFreshTransition(answer.head, input);
    if (answer.decision && answer.decision->step == IntentStep::Create)
        answer.created = create(ref, *answer.decision->intent_to_create);
    return answer;
}

UInt128 sourceEdgeId(const ManifestId & id, const String & path)
{
    String canon;
    canon += id.root_namespace.string();
    canon += '\0';
    auto beU64 = [&](uint64_t v) { for (int i = 7; i >= 0; --i) canon += static_cast<char>((v >> (8 * i)) & 0xFF); };
    auto beU32 = [&](uint32_t v) { for (int i = 3; i >= 0; --i) canon += static_cast<char>((v >> (8 * i)) & 0xFF); };
    beU64(id.ref.writer_epoch); beU64(id.ref.build_sequence); beU32(id.ref.manifest_ordinal);
    canon += '\0';
    canon += path;
    const auto h = CityHash_v1_0_2::CityHash128(canon.data(), canon.size());
    const UInt128 result = (static_cast<UInt128>(h.high64) << 64) | static_cast<UInt128>(h.low64);
    if (result == UInt128{0})
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "CAS source edge: hash collided with the reserved sentinel id 0");
    return result;
}

void assertValidSourceEdgeId(const UInt128 & source_id)
{
    if (source_id == UInt128{0})
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "CAS source edge: source_id 0 is the reserved sentinel key");
}

CondemnedRow condemnedRowOf(const SourceEdgeRecord & rec)
{
    return CondemnedRow{.delete_pending = rec.delete_pending, .token = rec.token, .size = rec.size,
                        .condemn_round = rec.condemn_round, .marker_confirmed = rec.marker_confirmed,
                        .standing = rec.standing};
}

SourceEdgeRunView::SourceEdgeRunView(std::unique_ptr<ReadBuffer> stream_)
    : stream(std::move(stream_))
    , reader(std::make_unique<SourceEdgeRunReader>(*stream))   /// the reader borrows *stream; both are members
{
}

bool SourceEdgeRunView::next(SourceEdgeRecord & rec)
{
    return reader->next(rec);
}

void SourceEdgeRunView::verifyAgainst(const UInt128 & expected)
{
    reader->verifyAgainst(expected);
}

UInt128 SourceEdgeRunView::accumulatedChecksum()
{
    return reader->accumulatedChecksum();
}

SourceEdgeRunView openSourceEdgeRun(std::string_view bytes)
{
    return SourceEdgeRunView(std::make_unique<ReadBufferFromMemory>(bytes.data(), bytes.size()));
}

std::optional<SourceEdgeRunView> tryOpenSourceEdgeRun(CasOperation & op, const String & key, const Retry & policy)
{
    /// Streaming: a forward-only read of the write-once run — nothing is materialized whole
    /// (cas_run is object_cap = 0).
    auto stream = op.stream(key, policy);
    if (!stream)
        return std::nullopt;
    return SourceEdgeRunView(std::move(stream));
}

SourceEdgeRunView openSourceEdgeRun(CasOperation & op, const String & key, const Retry & policy)
{
    auto view = tryOpenSourceEdgeRun(op, key, policy);
    if (!view)
        throw Exception(ErrorCodes::CORRUPTED_DATA, "CAS source-edge run: object {} is absent", key);
    return std::move(*view);
}

void putDeterministicArtifact(CasOperation & op, const String & key, const String & bytes)
{
    WriteResult result = op.create(key, bytes, Retry::standard());
    if (const auto * conflict = std::get_if<Conflict>(&result))
    {
        /// Only something the resolve read actually OBSERVED can support a corruption verdict.
        if (const auto * occupant = std::get_if<Object>(&conflict->seen))
        {
            if (occupant->bytes == bytes)
                return;   /// our own deterministic replay; adopt (no-op).
            throw Exception(ErrorCodes::CORRUPTED_DATA,
                "CAS gc: deterministic artifact at {} occupied by divergent bytes (impossible under "
                "correct operation; refusing to proceed)", key);
        }
        if (std::holds_alternative<ProvenAbsent>(conflict->seen))
            throw Exception(ErrorCodes::CORRUPTED_DATA,
                "CAS gc: deterministic artifact at {} refused the write but reads as absent (impossible "
                "under correct operation; refusing to proceed)", key);
        /// Nothing was observed, so the key's state is unknown. Reporting that as corruption would be a
        /// deterministic local failure, which nothing above this retries -- it falls through instead.
    }
    const String what = "CAS gc: deterministic artifact at " + key;
    orThrow(std::move(result), what);
}

RunRef foldDeltasIntoGeneration(CasOperation & op, const Layout & layout, const std::vector<RunRef> & prior_runs,
                                AdoptedRunContext parent, uint64_t new_generation, uint64_t attempt, uint64_t shard,
                                std::vector<BlobDelta> scattered, ShardFoldOptions options)
{
    if (options.suppress_destructive && !options.intent_nominations.empty())
        throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS fold: orphan intent nominations passed to a suppressed round");

    RetiredMergeResult sink;
    RetiredMergeResult & rmr = options.out_retired ? *options.out_retired : sink;

    // Deterministic input ordering produces a byte-reproducible run for safe retry and adoption.
    // MUST be stable: for the same (ref, source_id) the journal ordering is
    // activation-before-removal; "last wins" then correctly resolves to removal (edge absent).
    // An unstable sort can put removal before activation => last=activation => false positive.
    std::stable_sort(scattered.begin(), scattered.end(),
        [](const BlobDelta & a, const BlobDelta & b)
        {
            return SourceEdgeKey{a.ref, a.source_id} < SourceEdgeKey{b.ref, b.source_id};
        });
    std::sort(options.source_retirements.begin(), options.source_retirements.end(),
        [](const BlobSourceRetirement & a, const BlobSourceRetirement & b)
        {
            return SourceEdgeKey{a.ref, a.source_id} < SourceEdgeKey{b.ref, b.source_id};
        });
    /// Stable, so the first listed intent of a key is the one adopted.
    std::stable_sort(options.intent_nominations.begin(), options.intent_nominations.end(),
        [](const Layout::ParsedBlobIntentKey & a, const Layout::ParsedBlobIntentKey & b) { return a.ref < b.ref; });

    PriorEdgeCursor cursor(op, prior_runs, shard, parent);

    DB::WriteBufferFromOwnString out;
    SourceEdgeRunWriter writer(out);   // sorted NDJSON; byte-deterministic for write-once adoption

    // Streaming two-cursor merge over the prior run (surviving edges AND retired RunMarker::Condemned
    // sentinel rows at the zero source id) and this round's edge deltas (by (blob_hash, source_id)). All
    // rows for one blob are adjacent in both inputs; the sentinel key (source_id 0) sorts first. We resolve
    // final presence per edge locally (idempotent: prior present + activate => present; any remove =>
    // absent), settle each blob's carried retired row against its post-merge in-degree at close-out, and
    // re-emit the surviving retired rows / zero-transition markers. O(block) IO + O(1) per current blob.
    size_t di = 0;
    size_t ri = 0;
    BlobRef cur_blob{};
    bool have_blob = false;
    uint64_t cur_edges = 0;              // surviving edges of cur_blob so far
    uint64_t prior_edges = 0;            // edges of cur_blob on the prior run
    std::optional<uint64_t> cur_size;    // the blob size every delta and retirement of cur_blob agreed on
    bool cur_touched = false;            // cur_blob had prior edges or deltas this generation
    std::optional<CondemnedRow> cur_condemned;   // the retired sentinel carried on the prior run for cur_blob
    std::optional<Layout::ParsedBlobIntentKey> cur_nomination;   // the first listed intent of cur_blob, never a touch
    size_t ni = 0;

    auto toRetiredEntry = [](const BlobRef & ref, const CondemnedRow & r) -> RetiredEntry
    {
        RetiredEntry e;
        e.kind = ObjectKind::Blob;
        e.ref = ref;
        e.token = r.token;
        e.size = r.size;
        e.condemn_round = r.condemn_round;
        e.delete_pending = r.delete_pending;
        e.standing = r.standing;
        return e;
    };
    /// The run is written in merge order, but a record whose job is unanswered is not known yet: it and every record
    /// after it are held until that answer is taken. A row enters `rmr.still_retired` when its record is written, so
    /// `still_retired` and `replaced` follow run order.
    struct WithRow
    {
        RetiredEntry row;
        std::optional<PersistedEtag> replaced_token;   /// the token of the row this one replaces
        std::optional<uint64_t> create;                /// the job whose create answer sets `delete_pending`
    };
    struct WithoutRow
    {
        SourceEdgeRecord record;                       /// an edge or a zero marker
    };
    /// A fresh transition whose job is unanswered; the answer makes it a row or a zero marker.
    struct Unresolved
    {
        uint64_t job;
        std::optional<Layout::ParsedBlobIntentKey> nomination;
    };
    struct HeldRecord
    {
        std::variant<WithRow, WithoutRow, Unresolved> state;
    };
    struct OutstandingJob
    {
        std::variant<IntentCreateAnswer, FreshTransitionTake> answer;
        uint64_t record = 0;                           /// the emission sequence number of the job's record
        BlobRef blob{};
    };
    std::deque<OutstandingJob> outstanding;
    std::deque<HeldRecord> held;
    uint64_t jobs_sent = 0;                            /// numbers every entry of `outstanding`
    uint64_t jobs_answered = 0;
    uint64_t records_emitted = 0;                      /// numbers every entry of `held`
    uint64_t first_held_seq = 0;                       /// the emission sequence number of `held.front()`
    const size_t job_window = std::max<size_t>(1, options.jobs.window);

    auto writable = [&](const HeldRecord & r)
    {
        if (std::holds_alternative<Unresolved>(r.state))
            return false;
        const auto * with_row = std::get_if<WithRow>(&r.state);
        return !with_row || !with_row->create || *with_row->create < jobs_answered;
    };
    auto writeRecord = [&](HeldRecord && r)
    {
        ++first_held_seq;
        if (const auto * without_row = std::get_if<WithoutRow>(&r.state))
        {
            writer.append(without_row->record);
            return;
        }
        WithRow & with_row = std::get<WithRow>(r.state);
        rmr.still_retired.push_back(std::move(with_row.row));
        if (with_row.replaced_token)
            rmr.replaced.push_back(ReplacedEntry{.row = rmr.still_retired.size() - 1, .old_token = std::move(*with_row.replaced_token)});
        const RetiredEntry & e = rmr.still_retired.back();
        writer.append(SourceEdgeRecord{.ref = e.ref, .source_id = kZeroSourceId, .marker = RunMarker::Condemned,
                                       .delete_pending = e.delete_pending, .token = e.token,
                                       .size = e.size, .condemn_round = e.condemn_round,
                                       .marker_confirmed = false, .standing = e.standing});
    };
    auto writeHeld = [&]
    {
        while (!held.empty() && writable(held.front()))
        {
            writeRecord(std::move(held.front()));
            held.pop_front();
        }
    };
    const auto zeroMarker = [](const BlobRef & blob)
    {
        return SourceEdgeRecord{.ref = blob, .source_id = kZeroSourceId, .marker = RunMarker::Zero};
    };

    /// The row a decision writes for the incarnation its `HEAD` observed, stamped with this round.
    auto observedRow = [&](const BlobRef & blob, const IntentDecision & decision, const Meta & observed)
    {
        RetiredEntry row;
        row.kind = ObjectKind::Blob;
        row.ref = blob;
        row.token = *decision.new_token;
        row.size = observed.size;
        row.condemn_round = options.condemn_round;
        return row;
    };

    auto noteTokenRejected = [&](const BlobRef & blob)
    {
        rmr.rejected_tokens.note([&] { return layout.blobKey(blob); });
        ProfileEvents::increment(ProfileEvents::CASGCIntentTokenRejected);
    };

    auto noteUndecodable = [&](const BlobRef & blob)
    {
        rmr.undecodable_bodies.note([&] { return layout.blobKey(blob); });
    };

    /// A body GC cannot decode is never condemned, adopted or deleted: the row, if any, is carried unchanged.
    auto carryUndecodable = [&](const BlobRef & blob, const std::optional<RetiredEntry> & row)
    {
        noteUndecodable(blob);
        return row;
    };

    /// The row of a create is `pending` on a confirmed create, else `candidate`.
    auto noteCreate = [&](RetiredEntry & row, const IntentCreateResult & created)
    {
        row.delete_pending = created.confirmed();
        if (created.confirmed())
            rmr.confirmed.push_back(row);
        else
            rmr.unconfirmed_creates.note([&] { return created.detail; });
    };

    /// A spare drops the row and never carries it, so no row sits beside live edges of its blob.
    auto spareRow = [&](const BlobRef & blob, const RetiredEntry & row, const std::optional<CanonicalIdentity> & intent_to_delete)
    {
        if (row.delete_pending)
        {
            LOG_DEBUG(getLogger("CasGcFold"),
                "CAS gc fold ({}): {} blob {} (condemned at round {}, observed at round {}) is referenced "
                "again; the row is dropped and {}", layout.poolPrefix(),
                row.standing ? "standing" : "pending", blobIdOf(row.ref), row.condemn_round, options.current_round,
                intent_to_delete ? "the body has another incarnation, so its intent is deleted" : "its intent stays");
            if (intent_to_delete)
                rmr.spare_intent_deletes.push_back(layout.writeOnceBlobIntentKey(blob, *intent_to_delete));
        }
        rmr.spared.push_back(row);
    };

    /// The row a blob keeps after its decision, written when its record is. `create` names the intent whose
    /// create decides the row; until its answer the row is a `candidate`.
    struct DecidedRow
    {
        RetiredEntry row;
        std::optional<PersistedEtag> replaced_token;
        std::optional<CanonicalIdentity> create;
    };
    const auto kept = [](const std::optional<RetiredEntry> & row) -> std::optional<DecidedRow>
    {
        if (!row)
            return std::nullopt;
        return DecidedRow{.row = *row, .replaced_token = std::nullopt, .create = std::nullopt};
    };

    /// The one `IntentRuleInput` of the blob being closed, from this pass's facts, without the decision `HEAD`.
    auto ruleInput = [&](const BlobRef & blob, const std::optional<RetiredEntry> & row)
    {
        IntentRuleInput input;
        input.row = row;
        input.at_zero = cur_edges == 0;
        input.key_touched = cur_touched;
        input.fresh_transition = !row && input.at_zero && cur_touched;
        input.suppressed = options.suppress_destructive;
        input.create_budget_admits
            = options.jobs.start_create && (!options.work_budget || options.work_budget->intent_creates.admits(shard, blob));
        input.redelete_budget_admits = !options.work_budget || options.work_budget->redeletes.admits(shard, blob);
        return input;
    };

    /// Settles the blob being closed and acts on the decision. The decision is authoritative; nothing here
    /// re-derives an identity or a rule.
    ///
    /// Sparing is decided against the in-degree this merge just computed: an edge folded after the condemnation
    /// drops the row whatever its state, so no row outlives a cut that shows a reference.
    auto settleBlob = [&](const BlobRef & blob, const RetiredEntry & row) -> std::optional<DecidedRow>
    {
        IntentRuleInput input = ruleInput(blob, row);

        /// A row carried after its `HEAD` keeps its slot, so the budget bounds the round's `HEAD`s of pending rows;
        /// the rotation in `RotatingBudget` keeps such a row from holding the slot in every round.
        bool redelete_slot_taken = false;
        const auto takeRedeleteSlot = [&]
        {
            if (options.work_budget)
                options.work_budget->redeletes.take(shard, blob);
            redelete_slot_taken = true;
        };
        switch (decisionHeadNeed(input))
        {
            case DecisionHeadNeed::None:
                break;
            case DecisionHeadNeed::Spare:
            {
                if (!options.spare_head)
                {
                    spareRow(blob, row, std::nullopt);
                    return std::nullopt;
                }
                /// Before the take, so the `HEAD`s of the spared rows behind this one are in flight while it waits.
                if (options.pending_hints)
                {
                    options.pending_hints->take_spare(blob);
                    cursor.scanAhead(kPendingHeadLookaheadRows, options.pending_hints->offer);
                }
                const BlobHead observed = options.spare_head(blob);
                if (observed.undecodable)
                {
                    rmr.undecodable_spares.note([&] { return layout.blobKey(blob); });
                    spareRow(blob, row, std::nullopt);
                    return std::nullopt;
                }
                input.head = classifyDecisionHead(row.token, observed.meta);
                break;
            }
            case DecisionHeadNeed::TouchedKey:
            {
                if (!options.peek_head)
                    return kept(row);
                const BlobHead observed = options.peek_head(blob);
                if (observed.undecodable)
                    return kept(carryUndecodable(blob, row));
                input.head = classifyDecisionHead(row.token, observed.meta);
                break;
            }
            case DecisionHeadNeed::PendingBody:
            {
                if (!options.pending_head)
                    return kept(row);
                takeRedeleteSlot();
                /// After the slot is taken, so a look-ahead hint never takes it.
                if (options.pending_hints)
                {
                    options.pending_hints->take_pending(blob);
                    cursor.scanAhead(kPendingHeadLookaheadRows, options.pending_hints->offer);
                }
                const BlobHead observed = options.pending_head(blob);
                if (observed.undecodable)
                    return kept(carryUndecodable(blob, row));
                input.head = classifyDecisionHead(row.token, observed.meta);
                break;
            }
        }

        if ((input.head && input.head->seen() == HeadSeen::TokenRejected) || !row.token.canonical())
            noteTokenRejected(blob);

        const IntentDecision decision = decideIntentStep(input);
        const bool spends_redelete_slot = decision.step == IntentStep::DeleteBody || decision.step == IntentStep::Standing;
        if (spends_redelete_slot && !redelete_slot_taken)
            takeRedeleteSlot();

        switch (decision.step)
        {
            case IntentStep::None:
                return std::nullopt;
            case IntentStep::Create:
            case IntentStep::Candidate:
            {
                DecidedRow decided{.row = decision.new_token ? observedRow(blob, decision, *input.head->observed()) : row,
                                   .replaced_token = std::nullopt, .create = std::nullopt};
                if (decision.new_token)
                    decided.replaced_token = row.token;
                if (decision.step == IntentStep::Create)
                {
                    decided.row.delete_pending = false;
                    decided.row.standing = false;
                    decided.create = *decision.intent_to_create;
                }
                if (decision.intent_to_delete)
                    rmr.intent_deletes.push_back(layout.writeOnceBlobIntentKey(blob, *decision.intent_to_delete));
                return decided;
            }
            case IntentStep::Carry:
                return kept(row);
            case IntentStep::Anomaly:
                rmr.standing_anomalies.note([&] { return layout.blobKey(blob); });
                ProfileEvents::increment(ProfileEvents::CASGCIntentStandingAnomaly);
                return kept(row);
            case IntentStep::Drop:
                if (!input.at_zero)
                    spareRow(blob, row, decision.intent_to_delete);
                return std::nullopt;
            case IntentStep::DeleteBody:
            case IntentStep::Standing:
            {
                RetiredEntry standing = row;
                standing.standing = true;
                if (decision.step == IntentStep::DeleteBody)
                    rmr.body_deletes.push_back(BodyDelete{.entry = row, .observed = input.head->observed()});
                else
                    rmr.found_absent.push_back(row);
                return kept(standing);
            }
            case IntentStep::DeleteIntent:
                rmr.intent_deletes.push_back(layout.writeOnceBlobIntentKey(blob, *decision.intent_to_delete));
                return std::nullopt;
        }
        UNREACHABLE();
    };

    /// Adopts an intent that has no row. It sends only the `HEAD`, which follows the listing and the cut.
    auto adoptOrphan = [&](const BlobRef & blob, const Layout::ParsedBlobIntentKey & nomination) -> std::optional<RetiredEntry>
    {
        const std::optional<PersistedEtag> token = PersistedEtag::fromIdentity(nomination.identity);
        if (!token)
            throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS fold: orphan intent nomination of {} carries no tag", layout.blobKey(blob));
        if (!options.peek_head)
            return std::nullopt;
        const BlobHead observed = options.peek_head(blob);
        if (observed.undecodable)
            return carryUndecodable(blob, std::nullopt);
        const DecisionHead head = classifyDecisionHead(*token, observed.meta);
        RetiredEntry row;
        row.kind = ObjectKind::Blob;
        row.ref = blob;
        row.condemn_round = options.condemn_round;
        switch (head.seen())
        {
            case HeadSeen::TokenRejected:
                noteTokenRejected(blob);
                return std::nullopt;
            case HeadSeen::Same:
                /// Not pending: no create of this round confirmed the intent.
                row.token = PersistedEtag::capture(head.observed()->etag);
                row.size = head.observed()->size;
                break;
            case HeadSeen::Absent:
            case HeadSeen::Other:
                row.token = *token;
                row.delete_pending = true;
                row.standing = true;
                break;
        }
        rmr.adopted.push_back(row);
        return row;
    };

    /// A fresh transition's answer decides its record: its own row, else an adopted nomination, else a zero marker.
    auto resolveFresh = [&](const BlobRef & blob, const FreshTransitionAnswer & answer, const Unresolved & unresolved)
        -> std::variant<WithRow, WithoutRow, Unresolved>
    {
        if (answer.head.undecodable)
            noteUndecodable(blob);
        else if (answer.head.meta && !answer.head.meta->etag.canonical())
            noteTokenRejected(blob);
        std::optional<RetiredEntry> row;
        if (answer.decision && (answer.decision->step == IntentStep::Create || answer.decision->step == IntentStep::Candidate))
        {
            row = observedRow(blob, *answer.decision, *answer.head.meta);
            chassert(answer.created.has_value() == (answer.decision->step == IntentStep::Create));
            if (answer.created)
                noteCreate(*row, *answer.created);
        }
        if (!row && unresolved.nomination)
            row = adoptOrphan(blob, *unresolved.nomination);
        if (row)
            return WithRow{.row = std::move(*row), .replaced_token = std::nullopt, .create = std::nullopt};
        return WithoutRow{.record = zeroMarker(blob)};
    };
    auto takeOldestAnswer = [&]
    {
        OutstandingJob job = std::move(outstanding.front());
        outstanding.pop_front();
        /// Every record before the oldest unanswered one is written, so the answer's record leads `held`.
        if (held.empty() || job.record != first_held_seq)
            throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS GC fold: the answer of job record {} does not lead the held records", job.record);
        HeldRecord & record = held.front();
        if (auto * create = std::get_if<IntentCreateAnswer>(&job.answer))
        {
            const IntentCreateResult created = (*create)();
            WithRow & with_row = std::get<WithRow>(record.state);
            if (with_row.create != jobs_answered)
                throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS GC fold: create answer {} taken for job {}", jobs_answered,
                                with_row.create ? std::to_string(*with_row.create) : "none");
            noteCreate(with_row.row, created);
        }
        else
        {
            const FreshTransitionAnswer answer = std::get<FreshTransitionTake>(job.answer)();
            const Unresolved & unresolved = std::get<Unresolved>(record.state);
            if (unresolved.job != jobs_answered)
                throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS GC fold: fresh-transition answer {} taken for job {}", jobs_answered,
                                unresolved.job);
            record.state = resolveFresh(job.blob, answer, unresolved);
        }
        ++jobs_answered;
        writeHeld();
    };
    auto emit = [&](HeldRecord r) -> uint64_t
    {
        const uint64_t seq = records_emitted++;
        if (held.empty() && writable(r))
        {
            writeRecord(std::move(r));
            return seq;
        }
        held.push_back(std::move(r));
        writeHeld();
        while (held.size() > kHeldRunRecords && !outstanding.empty())
            takeOldestAnswer();
        return seq;
    };
    /// Called after the job's record is emitted, so the record an answer resolves always exists.
    auto startJob = [&](std::variant<IntentCreateAnswer, FreshTransitionTake> answer, uint64_t record)
    {
        outstanding.push_back(OutstandingJob{.answer = std::move(answer), .record = record, .blob = cur_blob});
        ++jobs_sent;
        while (outstanding.size() >= job_window)
            takeOldestAnswer();
    };

    auto closeBlob = [&]()
    {
        if (!have_blob)
            return;
        if (cur_edges > 0)
        {
            ++rmr.blobs_referenced;
            rmr.blob_references += cur_edges;
        }
        if (prior_edges > 0)
        {
            ++rmr.prior_blobs_referenced;
            rmr.prior_blob_references += prior_edges;
        }
        if (cur_edges != prior_edges)
        {
            const bool is_added = cur_edges > prior_edges;
            const uint64_t edge_change = is_added ? cur_edges - prior_edges : prior_edges - cur_edges;
            uint64_t & reference_bytes = is_added ? rmr.reference_bytes_added : rmr.reference_bytes_removed;
            uint64_t & distinct_bytes = is_added ? rmr.distinct_bytes_added : rmr.distinct_bytes_removed;
            /// Every edge change consumes a delta or a retirement, and each offers a size; a missing one never reads as 0.
            if (!cur_size)
                rmr.doubt = true;
            else
            {
                uint64_t reference_delta = 0;
                if (__builtin_mul_overflow(edge_change, *cur_size, &reference_delta)
                    || __builtin_add_overflow(reference_bytes, reference_delta, &reference_bytes))
                    rmr.doubt = true;
                if ((is_added ? prior_edges == 0 : cur_edges == 0)
                    && __builtin_add_overflow(distinct_bytes, *cur_size, &distinct_bytes))
                    rmr.doubt = true;
            }
        }

        const bool fresh_transition = !cur_condemned && cur_edges == 0 && cur_touched;
        if (fresh_transition && options.jobs.start_fresh)
        {
            const IntentRuleInput input = ruleInput(cur_blob, std::nullopt);
            /// A slot is spent per admitted `HEAD`, also when the `HEAD` finds no body to condemn.
            if (input.create_budget_admits && options.work_budget)
                options.work_budget->intent_creates.take(shard, cur_blob);
            /// No row, no condemned row and no edge, so the record may carry the nomination for `resolveFresh` to adopt.
            const uint64_t record = emit(HeldRecord{.state = Unresolved{.job = jobs_sent, .nomination = cur_nomination}});
            startJob(options.jobs.start_fresh(cur_blob, input), record);
            return;
        }

        std::optional<DecidedRow> decided;
        if (cur_condemned)
            decided = settleBlob(cur_blob, toRetiredEntry(cur_blob, *cur_condemned));
        /// The key's own rules first: a row from the prior run or from this pass wins over the nomination.
        if (cur_nomination && !cur_condemned && cur_edges == 0 && !decided)
            decided = kept(adoptOrphan(cur_blob, *cur_nomination));

        /// At most one sentinel per blob: `Condemned` with a row, else `Zero` at a touched zero. A blob with a
        /// sentinel has no surviving edge, so appending it now keeps the run sorted.
        if (decided)
        {
            const std::optional<CanonicalIdentity> identity = decided->create;
            const std::optional<uint64_t> create = identity ? std::optional<uint64_t>(jobs_sent) : std::nullopt;
            const uint64_t record = emit(HeldRecord{.state = WithRow{.row = std::move(decided->row),
                                                                     .replaced_token = std::move(decided->replaced_token),
                                                                     .create = create}});
            if (identity)
            {
                if (options.work_budget)
                    options.work_budget->intent_creates.take(shard, cur_blob);
                startJob(options.jobs.start_create(cur_blob, *identity), record);
            }
        }
        else if (fresh_transition)
            emit(HeldRecord{.state = WithoutRow{.record = zeroMarker(cur_blob)}});
    };
    auto openBlobIfNeeded = [&](const BlobRef & b)
    {
        if (!have_blob || b != cur_blob)
        {
            closeBlob();
            cur_blob = b; have_blob = true; cur_edges = 0; prior_edges = 0; cur_size.reset(); cur_touched = false; cur_condemned.reset(); cur_nomination.reset();
        }
    };

    size_t steps_since_stop_check = 0;
    while (cursor.valid() || di < scattered.size() || ri < options.source_retirements.size() || ni < options.intent_nominations.size())
    {
        if (options.throw_if_stopped && ++steps_since_stop_check == kMergeRowsPerStopCheck)
        {
            steps_since_stop_check = 0;
            options.throw_if_stopped();
        }
        // Pick the smallest row key across the prior-run cursor and this round's deltas; a tie goes to the earlier input.
        std::optional<SourceEdgeKey> key;
        bool from_prior = false;
        if (cursor.valid()) { key = cursor.key(); from_prior = true; }
        if (di < scattered.size())
        {
            const SourceEdgeKey dk = sourceEdgeKeyOf(scattered[di].ref, scattered[di].source_id);
            if (!key || dk < *key) { key = dk; from_prior = false; }
        }
        if (ri < options.source_retirements.size())
        {
            const SourceEdgeKey rk = sourceEdgeKeyOf(options.source_retirements[ri].ref, options.source_retirements[ri].source_id);
            if (!key || rk < *key) { key = rk; from_prior = false; }
        }
        /// A nomination sits at its blob's sentinel key, so it opens the blob before any edge of it. On a tie with a
        /// prior condemned row the row goes first; the nomination is then taken at the same blob.
        bool from_nomination = false;
        if (ni < options.intent_nominations.size())
        {
            const SourceEdgeKey nk = sourceEdgeKeyOf(options.intent_nominations[ni].ref, kZeroSourceId);
            if (!key || nk < *key) { key = nk; from_prior = false; from_nomination = true; }
        }
        if (from_nomination)
        {
            openBlobIfNeeded(options.intent_nominations[ni].ref);
            if (!cur_nomination)
                cur_nomination = options.intent_nominations[ni];
            ++ni;
            continue;
        }

        const BlobRef blob_ref = key->ref;
        const UInt128 source_id = key->source_id;
        openBlobIfNeeded(blob_ref);

        /// A retired sentinel row from the prior run: stash it for close-out settlement. It is not an edge
        /// and NEVER a touch — a carried RunMarker::Condemned row must not force a zero-marker or a peek_head HEAD
        /// and never a touch. Deltas never key the zero source id, so no delta merges at this key.
        if (from_prior && cursor.rowType() == RunMarker::Condemned)
        {
            cur_condemned = cursor.condemnedRow();
            cursor.advance();
            continue;
        }

        bool present = false;
        if (from_prior && cursor.key() == *key) { present = true; ++prior_edges; cursor.advance(); cur_touched = true; }
        /// Every delta and retirement of one blob must agree on its size; a disagreement voids the byte figures.
        auto offerSize = [&](uint64_t size)
        {
            if (!cur_size)
                cur_size = size;
            else if (*cur_size != size)
                rmr.doubt = true;
        };
        while (di < scattered.size()
               && scattered[di].ref == blob_ref && scattered[di].source_id == source_id)
        {
            /// An unmatched remove: `present` was false immediately before this remove delta is
            /// applied, meaning neither the prior run nor an earlier delta in this same scattered run
            /// for this key had activated it. The set semantics make this a harmless per-key no-op
            /// (never a false deletion), but a persistent nonzero rate is a correctness signal — count
            /// it and hand ONE example back to the caller, who logs once per round (never from this
            /// hot inner loop; it runs over potentially millions of rows).
            if (scattered[di].remove && !present)
            {
                ++rmr.unmatched_removes;
                ProfileEvents::increment(ProfileEvents::CASGCUnmatchedRemoveDeltas);
                if (!rmr.unmatched_remove_example)
                    rmr.unmatched_remove_example = UnmatchedRemoveExample{blob_ref, source_id};
            }
            /// APPLY-LEDGER PROBE: this delta reached a reducer and is being CONSUMED. Marked here rather than
            /// at run flush because the in-degree model is a SET — an unmatched `-1` and a duplicate
            /// `+1` legitimately vanish inside the merge, so a flush-side mark would fire on healthy
            /// rounds. See `Cas::TxnApplyLedger`.
            if (options.out_applied_by_txn_ordinal)
                (*options.out_applied_by_txn_ordinal)[scattered[di].txn_ordinal] = 1;
            offerSize(scattered[di].size);
            present = scattered[di].remove ? false : true;   // apply in order; last wins
            cur_touched = true;
            ++di;
        }

        /// Orphan nomination retires this exact manifest-source identity after ordinary ref deltas at
        /// the same key. It is accounting-neutral: absence is an idempotent no-op, not an unmatched
        /// ref removal, and there is no transaction ordinal to mark in the apply ledger.
        while (ri < options.source_retirements.size()
               && options.source_retirements[ri].ref == blob_ref && options.source_retirements[ri].source_id == source_id)
        {
            offerSize(options.source_retirements[ri].size);
            if (present)
                ++rmr.retirements_matched;
            present = false;
            cur_touched = true;
            ++ri;
        }

        if (present)
        {
            emit(HeldRecord{.state = WithoutRow{.record = SourceEdgeRecord{.ref = blob_ref, .source_id = source_id, .marker = RunMarker::Edge}}});
            ++cur_edges;
        }
    }
    closeBlob();
    while (!outstanding.empty())
        takeOldestAnswer();
    if (!held.empty())
        throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS GC fold: {} records still held after every job answered", held.size());

    writer.finish();
    out.finalize();
    const String & run_bytes = out.str();
    /// Whole-object streaming checksum: the same chained CityHash128 the reader
    /// accumulates on the read path, replacing the retired one-shot cityHash128. Carried by the fold
    /// seal's RunRef.checksum and verified before any consumer acts on the run.
    const UInt128 run_checksum = sourceEdgeRunChecksum(run_bytes);
    const String run_key = layout.blobTargetRunKey(new_generation, attempt, shard, 0);
    putDeterministicArtifact(op, run_key, run_bytes);
    return RunRef{.key = run_key, .checksum = run_checksum, .shard = shard, .key_generation = new_generation};
}

AdoptedShardPreview previewAdoptedShard(CasOperation & op, const std::vector<RunRef> & runs, uint64_t shard,
                                        AdoptedRunContext context)
{
    AdoptedShardPreview preview;
    AdoptedRunReader reader(op, runs, shard, std::move(context), AdoptedRunReader::OnRefusal::Report);
    SourceEdgeRecord rec;
    while (reader.next(rec))
    {
        if (rec.marker == RunMarker::Zero)
            preview.zero.push_back(rec.ref);
        else if (rec.marker == RunMarker::Condemned)
            preview.condemned.push_back(rec);
    }
    if (reader.refusal())
        return AdoptedShardPreview{.zero = {}, .condemned = {}, .refusal = reader.refusal()};
    return preview;
}

}
