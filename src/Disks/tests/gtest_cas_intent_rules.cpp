#include <gtest/gtest.h>
#include "config.h"
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasEtag.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasBlobIntentFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasLayout.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasIntentRules.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/tests/cas_killable_query.h>
#include <Disks/tests/cas_test_helpers.h>
#include <Common/CurrentMetrics.h>
#include <Common/Exception.h>
#include <Common/FailPoint.h>
#include <Common/ThreadPool.h>
#include <Poco/Exception.h>
#include <base/defines.h>
#include <base/scope_guard.h>

#if USE_AWS_S3
#include <IO/S3Common.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>
#include <variant>

using namespace DB::Cas;
using DB::Cas::tests::BatchCapabilityBackend;
using DB::Cas::tests::DialectOverrideBackend;
using DB::Cas::tests::HeadValueOverrideBackend;
using DB::Cas::tests::FakeClock;
using DB::Cas::tests::JournalVerb;
using DB::Cas::tests::OperationForTest;

namespace DB::ErrorCodes
{
    extern const int CANNOT_SCHEDULE_TASK;
    extern const int CORRUPTED_DATA;
    extern const int LOGICAL_ERROR;
    extern const int MEMORY_LIMIT_EXCEEDED;
    extern const int NOT_IMPLEMENTED;
    extern const int READONLY;
}

namespace DB::FailPoints
{
    extern const char thread_group_switcher_post_attach_failure[];
}

namespace CurrentMetrics
{
    extern const Metric LocalThread;
    extern const Metric LocalThreadActive;
    extern const Metric LocalThreadScheduled;
}

namespace
{

const char * name(IntentStep step)
{
    switch (step)
    {
        case IntentStep::None: return "None";
        case IntentStep::Create: return "Create";
        case IntentStep::Candidate: return "Candidate";
        case IntentStep::Carry: return "Carry";
        case IntentStep::Drop: return "Drop";
        case IntentStep::DeleteBody: return "DeleteBody";
        case IntentStep::Standing: return "Standing";
        case IntentStep::DeleteIntent: return "DeleteIntent";
        case IntentStep::Anomaly: return "Anomaly";
    }
    return "?";
}

/// The weak form of a `HEAD` value: well-formed, but no incarnation.
String weakValue(const String &, const String & value)
{
    return "W/\"" + value + "\"";
}

Meta liveHead(Backend & backend, const String & key, const String & bytes)
{
    OperationForTest op(backend);
    if (!(*op).head(key, Retry::once()))
        EXPECT_TRUE(std::holds_alternative<Committed>((*op).create(key, bytes, Retry::once())));
    auto meta = (*op).head(key, Retry::once());
    chassert(meta.has_value());
    return *meta;
}

String unquoted(const String & value)
{
    return value.size() >= 2 && value.front() == '"' && value.back() == '"' ? value.substr(1, value.size() - 2) : value;
}

BlobRef blobRef(uint64_t n)
{
    return BlobRef{BlobHashAlgo::CityHash128, BlobDigest::fromU128(DB::UInt128(n))};
}

/// Three live answers of one store: the row's incarnation, another one, and a weak token.
struct Observations
{
    Meta own;
    Meta other;
    Meta weak;
    PersistedEtag canonical_row_token;
    PersistedEtag uncanonical_row_token;

    static Observations make()
    {
        DialectOverrideBackend store(Dialect::ETag);
        HeadValueOverrideBackend weak_store(Dialect::ETag, weakValue);
        Meta own = liveHead(store, "p/blobs/a", "x");
        Meta other = liveHead(store, "p/blobs/b", "y");
        Meta weak = liveHead(weak_store, "p/blobs/w", "z");
        const PersistedEtag canonical_row_token = PersistedEtag::capture(own.etag);
        const PersistedEtag uncanonical_row_token = PersistedEtag::capture(weak.etag);
        return Observations{std::move(own), std::move(other), std::move(weak), canonical_row_token, uncanonical_row_token};
    }
};

enum class RowState : uint8_t { None, Candidate, Pending, Standing, NotABlob, StandingNotPending };
enum class HeadKind : uint8_t { NotSent, Same, Absent, Other, Uncanonical };

constexpr std::array kRowStates{RowState::None, RowState::Candidate, RowState::Pending, RowState::Standing,
                                RowState::NotABlob, RowState::StandingNotPending};
constexpr std::array kHeadKinds{HeadKind::NotSent, HeadKind::Same, HeadKind::Absent, HeadKind::Other, HeadKind::Uncanonical};

const char * name(RowState state)
{
    switch (state)
    {
        case RowState::None: return "none";
        case RowState::Candidate: return "candidate";
        case RowState::Pending: return "pending";
        case RowState::Standing: return "standing";
        case RowState::NotABlob: return "not a blob row";
        case RowState::StandingNotPending: return "standing without delete_pending";
    }
    return "?";
}

const char * name(HeadKind kind)
{
    switch (kind)
    {
        case HeadKind::NotSent: return "not sent";
        case HeadKind::Same: return "Same";
        case HeadKind::Absent: return "Absent";
        case HeadKind::Other: return "Other";
        case HeadKind::Uncanonical: return "Uncanonical";
    }
    return "?";
}

/// One point of the product of every input dimension.
struct Cell
{
    RowState row = RowState::None;
    bool canonical_token = true;
    bool zero = true;
    bool fresh = false;
    bool touched = false;
    HeadKind head = HeadKind::NotSent;
    bool suppressed = false;
    bool create_budget = true;
    bool redelete_budget = true;
};

String describe(const Cell & c)
{
    return fmt::format(
        "row {}{}, {}, {}, {}, HEAD {}, {}, create budget {}, redelete budget {}",
        name(c.row), c.row == RowState::None ? "" : (c.canonical_token ? " (canonical token)" : " (uncanonical token)"),
        c.zero ? "at zero" : "above zero", c.fresh ? "fresh transition" : "no fresh transition",
        c.touched ? "touched" : "untouched", name(c.head), c.suppressed ? "suppressed" : "unsuppressed",
        c.create_budget ? "admits" : "spent",
        c.redelete_budget ? "admits" : "spent");
}

/// The input of `cell`, or nothing when no `classifyDecisionHead` answer has its `HEAD` kind: `Same`
/// without a canonical row token.
std::optional<IntentRuleInput> inputOf(const Cell & c, const Observations & o)
{
    IntentRuleInput input;
    input.at_zero = c.zero;
    input.fresh_transition = c.fresh;
    input.key_touched = c.touched;
    input.suppressed = c.suppressed;
    input.create_budget_admits = c.create_budget;
    input.redelete_budget_admits = c.redelete_budget;
    if (c.row != RowState::None)
    {
        RetiredEntry row;
        row.kind = c.row == RowState::NotABlob ? static_cast<ObjectKind>(2) : ObjectKind::Blob;
        row.ref = blobRef(1);
        row.token = c.canonical_token ? o.canonical_row_token : o.uncanonical_row_token;
        row.condemn_round = 3;
        row.delete_pending = c.row == RowState::Pending || c.row == RowState::Standing;
        row.standing = c.row == RowState::Standing || c.row == RowState::StandingNotPending;
        input.row = row;
    }
    if (c.head == HeadKind::NotSent)
        return input;

    std::optional<Meta> observed;
    switch (c.head)
    {
        case HeadKind::NotSent: break;
        case HeadKind::Same: observed = o.own; break;
        case HeadKind::Absent: break;
        case HeadKind::Other: observed = o.other; break;
        case HeadKind::Uncanonical: observed = o.weak; break;
    }
    DecisionHead head = input.row ? classifyDecisionHead(input.row->token, observed) : classifyDecisionHead(observed);
    const HeadSeen wanted = c.head == HeadKind::Same ? HeadSeen::Same
        : c.head == HeadKind::Absent                 ? HeadSeen::Absent
        : c.head == HeadKind::Other                  ? HeadSeen::Other
                                                     : HeadSeen::TokenRejected;
    if (head.seen() != wanted)
        return std::nullopt;
    input.head = std::move(head);
    return input;
}

/// The oracle, written from the GC rules and their handling of request failures and uncanonical tokens,
/// not from the code. First: which inputs a round can produce at all. A HEAD the rules do not require can still
/// arrive, for example a read-ahead answer shared by two rows of one key.
DecisionHeadNeed requiredHead(const Cell & c)
{
    if (c.zero && c.touched)   /// the supersede HEAD of a touched key, or the condemn HEAD of a fresh transition
        return DecisionHeadNeed::TouchedKey;
    if (c.row == RowState::None)
        return DecisionHeadNeed::None;
    if (!c.zero)               /// the spare HEAD of a row with a confirmed intent it may delete
        return (c.row == RowState::Pending || c.row == RowState::Standing) && c.canonical_token && !c.suppressed
            ? DecisionHeadNeed::Spare
            : DecisionHeadNeed::None;
    return c.row == RowState::Pending && !c.suppressed && c.redelete_budget ? DecisionHeadNeed::PendingBody
                                                                            : DecisionHeadNeed::None;
}

/// A row and a transition flag a round can produce, whether or not the cell carries the HEAD they need.
bool wellFormed(const Cell & c)
{
    if (c.row == RowState::NotABlob || c.row == RowState::StandingNotPending)
        return false;
    /// A fresh transition is a touched key reaching zero with no row.
    return c.fresh == (c.row == RowState::None && c.zero && c.touched);
}

bool reachable(const Cell & c)
{
    return wellFormed(c) && (c.head != HeadKind::NotSent || requiredHead(c) == DecisionHeadNeed::None);
}

enum class IntentOf : uint8_t { Nothing, RowToken, Observed };

struct Expected
{
    IntentStep step;
    IntentOf create = IntentOf::Nothing;
    IntentOf remove = IntentOf::Nothing;
    bool new_token = false;
};

/// The step a reachable cell must take.
Expected expected(const Cell & c)
{
    using enum IntentStep;
    /// Destruction needs an unsuppressed round.
    const bool destruction_allowed = !c.suppressed;

    if (c.row == RowState::None)
    {
        if (!c.fresh)
            return {None};
        /// Condemn a body whose token canonicalises; absent, or no identity: no row. Runs in any round.
        if (c.head != HeadKind::Other)
            return {None};
        if (c.create_budget)
            return {Create, IntentOf::Observed, IntentOf::Nothing, true};
        return {Candidate, IntentOf::Nothing, IntentOf::Nothing, true};
    }

    /// Spare: any row goes. Its intent goes too only when the round may destroy, the row's intent was confirmed
    /// for a canonical token, and the HEAD shows another incarnation; an absent body proves nothing.
    if (!c.zero)
    {
        const bool confirmed = c.row == RowState::Pending || c.row == RowState::Standing;
        if (confirmed && c.canonical_token && destruction_allowed && c.head == HeadKind::Other)
            return {Drop, IntentOf::Nothing, IntentOf::RowToken};
        return {Drop};
    }

    /// Transition, before any other rule; its intent delete waits for an unsuppressed round.
    if (c.head == HeadKind::Other)
    {
        const IntentOf remove = !c.suppressed && c.canonical_token ? IntentOf::RowToken : IntentOf::Nothing;
        if (c.create_budget)
            return {Create, IntentOf::Observed, remove, true};
        return {Candidate, IntentOf::Nothing, remove, true};
    }

    switch (c.row)
    {
        case RowState::Candidate:
            /// No intent is created for a body that is gone; one an earlier create left is an orphan for the sweep.
            if (c.head == HeadKind::Absent)
                return {Drop};
            /// Retry the create. A token with no identity has no intent key to create.
            if (destruction_allowed && c.create_budget && c.canonical_token)
                return {Create, IntentOf::RowToken};
            return {Carry};
        case RowState::Pending:
            if (!destruction_allowed || !c.redelete_budget)
                return {Carry};
            /// A record of the blob in the round's window may be a reference another namespace's cut missed.
            if (c.head == HeadKind::Same)
                return {c.touched ? Carry : DeleteBody};
            if (c.head == HeadKind::Absent)
                return {Standing};
            return {Carry};   /// a token with no identity never shows that the body is gone
        case RowState::Standing:
            /// A HEAD that shows the row's own token, after its body delete answered.
            if (c.head == HeadKind::Same)
                return {Anomaly};
            /// The intent removal takes no HEAD: an uncanonical supersede HEAD is no transition.
            if (!destruction_allowed)
                return {Carry};
            if (c.canonical_token)
                return {DeleteIntent, IntentOf::Nothing, IntentOf::RowToken};
            return {Drop};
        default:
            chassert(false);
            return {None};
    }
}

std::optional<CanonicalIdentity> identityOf(IntentOf of, const Cell & c, const Observations & o)
{
    switch (of)
    {
        case IntentOf::Nothing: return std::nullopt;
        case IntentOf::RowToken: return (c.canonical_token ? o.canonical_row_token : o.uncanonical_row_token).canonical();
        case IntentOf::Observed:
        {
            const Meta & meta = c.head == HeadKind::Same ? o.own : o.other;
            return meta.etag.canonical();
        }
    }
    return std::nullopt;
}

String render(const std::optional<CanonicalIdentity> & identity)
{
    return identity ? String(dialectWord(identity->dialect)) + ":" + identity->tag_hex : "nothing";
}

/// Calls `visit(cell, input)` for every cell of the product whose `HEAD` kind can be built; returns
/// the count of the others.
template <typename Visit>
size_t forEachCell(const Observations & o, Visit && visit)
{
    size_t unbuildable = 0;
    for (const RowState row : kRowStates)
        for (const bool canonical_token : {true, false})
        {
            if (row == RowState::None && !canonical_token)
                continue;   /// no row, no token
            for (const bool zero : {true, false})
                for (const bool fresh : {true, false})
                    for (const bool touched : {true, false})
                        for (const HeadKind head : kHeadKinds)
                            for (const bool suppressed : {true, false})
                                for (const bool create_budget : {true, false})
                                    for (const bool redelete_budget : {true, false})
                                    {
                                        const Cell cell{
                                            .row = row,
                                            .canonical_token = canonical_token,
                                            .zero = zero,
                                            .fresh = fresh,
                                            .touched = touched,
                                            .head = head,
                                            .suppressed = suppressed,
                                            .create_budget = create_budget,
                                            .redelete_budget = redelete_budget};
                                        const auto input = inputOf(cell, o);
                                        if (!input)
                                            ++unbuildable;
                                        else
                                            visit(cell, *input);
                                    }
        }
    return unbuildable;
}

/// Row states x own token, in-degree, fresh transition, touched, HEAD, suppressed, create budget,
/// redelete budget.
constexpr size_t kProductCells = (1 + (kRowStates.size() - 1) * 2) * 2 * 2 * 2 * kHeadKinds.size() * 2 * 2 * 2;

/// Pinned, not computed from `forEachCell`, `reachable` or `requiredHead`: a rule change that moves one of them
/// has to say why.
struct CellCounts
{
    size_t reachable = 916;
    size_t required_heads = 270;
    size_t extra_heads = 498;
    size_t unbuildable = 384;   /// `Same` for every row state without a canonical row token
    /// A candidate (any budget) and a pending row whose redelete budget is spent, untouched at an unsuppressed zero.
    size_t deletes_shown_by_an_extra_head = 6;
};

/// A replacement records the observed token beside the row it replaces; a first create or a retry does not.
bool replacesTheRow(const Cell & c, const IntentDecision & d)
{
    return c.row != RowState::None && (d.step == IntentStep::Create || d.step == IntentStep::Candidate) && d.new_token;
}

IntentDecision decide(const Cell & c, const Observations & o)
{
    return decideIntentStep(inputOf(c, o).value());
}

}

/// Every cell of the product a round can produce takes the oracle's step, intents and token.
/// Global properties over the same cells: the body delete, the intent delete and the transition's
/// precedence, each stated by itself.
TEST(CASIntentRules, EveryReachableCellFollowsTheSpec)
{
    const Observations o = Observations::make();
    ASSERT_TRUE(o.canonical_row_token.canonical().has_value());
    ASSERT_FALSE(o.uncanonical_row_token.canonical().has_value());
    ASSERT_NE(o.own.etag.canonical(), o.other.etag.canonical()) << "positive control: two incarnations";

    size_t reachable_cells = 0;
    size_t unreachable_cells = 0;
    size_t body_deletes = 0;
    size_t intent_deletes = 0;
    size_t spare_deletes = 0;
    size_t transitions = 0;
    size_t extra_heads = 0;
    size_t deletes_shown_by_an_extra_head = 0;
    size_t heads_required = 0;
    const size_t unbuildable = forEachCell(o, [&](const Cell & c, const IntentRuleInput & input)
    {
        /// The fold sends the HEAD this names, and the rules require exactly that one, also before it is sent.
        const DecisionHeadNeed need = decisionHeadNeed(input);
        if (wellFormed(c))
            EXPECT_EQ(need, requiredHead(c)) << describe(c);
        if (!reachable(c))
        {
            ++unreachable_cells;
            return;
        }
        ++reachable_cells;
        heads_required += need != DecisionHeadNeed::None;
        const IntentDecision got = decideIntentStep(input);
        const Expected want = expected(c);
        const String where = describe(c);

        /// An unrequired HEAD never enables a body delete. It enables an intent delete only as a
        /// transition: a HEAD showing another incarnation is itself the evidence that `t` is gone.
        if (c.head != HeadKind::NotSent && requiredHead(c) == DecisionHeadNeed::None)
        {
            ++extra_heads;
            Cell without = c;
            without.head = HeadKind::NotSent;
            const IntentDecision baseline = decide(without, o);
            EXPECT_NE(got.step, IntentStep::DeleteBody) << where;
            if (got.intent_to_delete && got.intent_to_delete != baseline.intent_to_delete)
            {
                ++deletes_shown_by_an_extra_head;
                EXPECT_EQ(c.head, HeadKind::Other) << where;
                EXPECT_TRUE(replacesTheRow(c, got)) << where;
            }
        }

        EXPECT_EQ(got.step, want.step) << where << ": got " << name(got.step) << ", expected " << name(want.step);
        EXPECT_EQ(got.intent_to_create, identityOf(want.create, c, o))
            << where << ": creates " << render(got.intent_to_create);
        EXPECT_EQ(got.intent_to_delete, identityOf(want.remove, c, o))
            << where << ": deletes " << render(got.intent_to_delete);
        EXPECT_EQ(got.new_token.has_value(), want.new_token) << where;
        /// Every new token is the one the HEAD showed, another incarnation than the row's.
        if (want.new_token && got.new_token)
            EXPECT_EQ(got.new_token->canonical(), o.other.etag.canonical()) << where;
        if (got.new_token && input.head && input.head->observed())
            EXPECT_EQ(got.new_token->value, PersistedEtag::capture(input.head->observed()->etag).value) << where;

        /// The body delete: only a pending row with a canonical token, at an unsuppressed zero cut that folded no
        /// record of the blob, within the redelete budget, whose HEAD shows its own token.
        if (got.step == IntentStep::DeleteBody)
        {
            ++body_deletes;
            EXPECT_TRUE(c.row == RowState::Pending && c.canonical_token && c.zero && !c.touched && !c.suppressed
                        && c.redelete_budget && c.head == HeadKind::Same)
                << where;
        }
        /// The intent delete: a standing row at an unsuppressed zero cut with no transition, a transition in an
        /// unsuppressed round, or a spare of a pending or standing row in an unsuppressed round whose HEAD shows
        /// another incarnation; always the row's own canonical token.
        if (got.intent_to_delete)
        {
            ++intent_deletes;
            const bool by_removal = c.row == RowState::Standing && c.zero && !c.suppressed
                && c.head != HeadKind::Other && c.head != HeadKind::Same;
            const bool by_transition = c.row != RowState::None && c.zero && c.head == HeadKind::Other && !c.suppressed;
            const bool by_spare = (c.row == RowState::Pending || c.row == RowState::Standing) && !c.zero
                && c.head == HeadKind::Other && !c.suppressed;
            if (by_spare)
                ++spare_deletes;
            EXPECT_TRUE(by_removal || by_transition || by_spare) << where;
            EXPECT_TRUE(c.canonical_token) << where;
            EXPECT_EQ(got.intent_to_delete, o.canonical_row_token.canonical()) << where;
        }
        /// Another incarnation wins over both deletes.
        if (c.row != RowState::None && c.zero && c.head == HeadKind::Other)
        {
            ++transitions;
            EXPECT_TRUE(replacesTheRow(c, got)) << where;
        }
    });

    EXPECT_EQ(reachable_cells + unreachable_cells + unbuildable, kProductCells);
    const CellCounts want;
    EXPECT_EQ(reachable_cells, want.reachable);
    EXPECT_EQ(heads_required, want.required_heads);
    EXPECT_EQ(extra_heads, want.extra_heads) << "a HEAD that is not required is accepted";
    EXPECT_EQ(deletes_shown_by_an_extra_head, want.deletes_shown_by_an_extra_head)
        << "transitions of untouched rows whose intent stays without the HEAD";
    EXPECT_EQ(unbuildable, want.unbuildable) << "Same is built only for a canonical row token";
    /// Every dimension of a body delete is fixed but the create budget.
    EXPECT_EQ(body_deletes, 2u) << "a body delete of a pending row at an untouched zero, HEAD showing its own token";
    EXPECT_GT(intent_deletes, 0u) << "positive control";
    /// Pending and standing, each over (touched) x (create budget) x (redelete budget).
    EXPECT_EQ(spare_deletes, 2u * 2 * 2 * 2) << "a spare whose HEAD shows another incarnation";
    EXPECT_GT(transitions, 0u) << "positive control";
}

#ifndef DEBUG_OR_SANITIZER_BUILD
TEST(CASIntentRules, EveryUnreachableCellThrows)
{
    const Observations o = Observations::make();
    size_t unreachable_cells = 0;
    forEachCell(o, [&](const Cell & c, const IntentRuleInput & input)
    {
        if (reachable(c))
            return;
        ++unreachable_cells;
        try
        {
            const IntentDecision got = decideIntentStep(input);
            ADD_FAILURE() << describe(c) << ": expected LOGICAL_ERROR, got " << name(got.step);
        }
        catch (const DB::Exception & e)
        {
            EXPECT_EQ(e.code(), DB::ErrorCodes::LOGICAL_ERROR) << describe(c);
        }
    });
    const CellCounts want;
    EXPECT_EQ(unreachable_cells, kProductCells - want.reachable - want.unbuildable);
}
#endif

namespace
{

/// One input per check that refuses an unreachable shape, with the text that check reports.
struct Shape
{
    String what;
    IntentRuleInput input;
    String message;
};

std::vector<Shape> unreachableShapes(const Observations & o)
{
    std::vector<Shape> shapes;
    const auto add = [&](const String & what, const Cell & c, const String & message)
    {
        chassert(!reachable(c));
        shapes.push_back(Shape{what, inputOf(c, o).value(), message});
    };
    add("not a blob row", Cell{.row = RowState::NotABlob, .zero = false}, "the row is not a blob row");
    add("standing without delete_pending", Cell{.row = RowState::StandingNotPending, .zero = false},
        "a standing row without delete_pending");
    add("fresh transition without its HEAD", Cell{.fresh = true, .touched = true}, "the decision HEAD of this input is missing");
    add("pending row whose body-delete HEAD was not sent", Cell{.row = RowState::Pending},
        "the decision HEAD of this input is missing");
    add("fresh transition with a row", Cell{.row = RowState::Candidate, .fresh = true, .touched = true, .head = HeadKind::Absent},
        "fresh_transition is not");
    add("touched standing row without its HEAD", Cell{.row = RowState::Standing, .touched = true},
        "the decision HEAD of this input is missing");
    /// Without the spare `HEAD` the rules could not tell another incarnation from the row's own.
    add("spared pending row without its HEAD", Cell{.row = RowState::Pending, .zero = false, .touched = true},
        "the decision HEAD of this input is missing");
    add("spared standing row without its HEAD", Cell{.row = RowState::Standing, .zero = false},
        "the decision HEAD of this input is missing");

    /// A HEAD classified with no row, handed in beside a row whose token it shows.
    IntentRuleInput misclassified = inputOf(Cell{.row = RowState::Standing, .touched = true, .head = HeadKind::Absent}, o).value();
    misclassified.head = classifyDecisionHead(std::optional<Meta>(o.own));
    shapes.push_back(Shape{"HEAD classified against another token", misclassified, "classified against another token"});
    return shapes;
}

}

#ifndef DEBUG_OR_SANITIZER_BUILD
TEST(CASIntentRules, EachUnreachableShapeThrows)
{
    const Observations o = Observations::make();
    for (const auto & shape : unreachableShapes(o))
    {
        try
        {
            const IntentDecision got = decideIntentStep(shape.input);
            ADD_FAILURE() << shape.what << ": expected LOGICAL_ERROR, got " << name(got.step);
        }
        catch (const DB::Exception & e)
        {
            EXPECT_EQ(e.code(), DB::ErrorCodes::LOGICAL_ERROR) << shape.what;
            EXPECT_NE(e.message().find(shape.message), String::npos) << shape.what << ": " << e.message();
        }
    }
}
#else
TEST(CASIntentRulesDeathTest, EachUnreachableShapeThrows)
{
    const Observations o = Observations::make();
    for (const auto & shape : unreachableShapes(o))
        CAS_EXPECT_DEATH({ (void)decideIntentStep(shape.input); }, shape.message) << shape.what;
}
#endif

TEST(CASIntentRules, RespelledTokenIsTheSameIncarnation)
{
    DialectOverrideBackend backend(Dialect::ETag);
    const Meta live = liveHead(backend, "p/blobs/a", "x");
    const PersistedEtag captured = PersistedEtag::capture(live.etag);
    ASSERT_EQ(captured.dialect, "etag");
    const String bare = unquoted(captured.value);

    for (const String & spelling : {bare, "\"" + bare + "\""})
    {
        const PersistedEtag row{"etag", spelling};
        ASSERT_TRUE(sameIncarnation(row, live.etag)) << spelling;
        const DecisionHead head = classifyDecisionHead(row, live);
        EXPECT_EQ(head.seen(), HeadSeen::Same) << spelling;
        ASSERT_TRUE(head.observed().has_value());
        EXPECT_EQ(head.observed()->etag.render(), live.etag.render()) << "the raw token of this HEAD is kept for If-Match";
    }
}

TEST(CASIntentRules, HeadClassification)
{
    DialectOverrideBackend backend(Dialect::ETag);
    const Meta a = liveHead(backend, "p/blobs/a", "x");
    const Meta b = liveHead(backend, "p/blobs/b", "y");
    ASSERT_NE(a.etag.canonical(), b.etag.canonical()) << "positive control: two incarnations";
    const PersistedEtag row_a = PersistedEtag::capture(a.etag);

    EXPECT_EQ(classifyDecisionHead(row_a, a).seen(), HeadSeen::Same);
    EXPECT_EQ(classifyDecisionHead(row_a, b).seen(), HeadSeen::Other);
    EXPECT_EQ(classifyDecisionHead(row_a, std::nullopt).seen(), HeadSeen::Absent);
    EXPECT_FALSE(classifyDecisionHead(row_a, std::nullopt).observed().has_value());

    HeadValueOverrideBackend weak(Dialect::ETag, weakValue);
    const Meta w = liveHead(weak, "p/blobs/w", "z");
    ASSERT_FALSE(w.etag.canonical().has_value()) << "positive control: the weak token names no incarnation";
    EXPECT_EQ(classifyDecisionHead(row_a, w).seen(), HeadSeen::TokenRejected);
    EXPECT_EQ(classifyDecisionHead(PersistedEtag::capture(w.etag), w).seen(), HeadSeen::TokenRejected)
        << "a token that names no incarnation never shows the row's own";

    /// A row whose token does not canonicalise: a canonical body is another incarnation.
    const PersistedEtag uncanonical_row{"etag", "W/\"abc\""};
    EXPECT_EQ(classifyDecisionHead(uncanonical_row, a).seen(), HeadSeen::Other);
    EXPECT_EQ(classifyDecisionHead(uncanonical_row, std::nullopt).seen(), HeadSeen::Absent);
    EXPECT_EQ(classifyDecisionHead(PersistedEtag{"nonsense", "abc"}, a).seen(), HeadSeen::Other);

    /// With no row there is no own token: a canonical body is another incarnation.
    EXPECT_EQ(classifyDecisionHead(std::optional<Meta>(a)).seen(), HeadSeen::Other);
    EXPECT_EQ(classifyDecisionHead(std::optional<Meta>(w)).seen(), HeadSeen::TokenRejected);
    EXPECT_EQ(classifyDecisionHead(std::optional<Meta>()).seen(), HeadSeen::Absent);
}

/// A pending row at an unsuppressed zero whose `HEAD` shows its own token deletes the body only when the round
/// folded no record of the blob; a touched key is carried. The intent removal of a standing row needs no such proof.
TEST(CASIntentRules, PendingRowAtATouchedZeroIsCarried)
{
    const Observations o = Observations::make();
    const Cell touched{.row = RowState::Pending, .touched = true, .head = HeadKind::Same};
    EXPECT_EQ(decisionHeadNeed(inputOf(touched, o).value()), DecisionHeadNeed::TouchedKey);
    const IntentDecision carried = decide(touched, o);
    EXPECT_EQ(carried.step, IntentStep::Carry) << name(carried.step);
    EXPECT_FALSE(carried.intent_to_delete.has_value());
    EXPECT_FALSE(carried.intent_to_create.has_value());
    EXPECT_FALSE(carried.new_token.has_value());

    Cell untouched = touched;
    untouched.touched = false;
    EXPECT_EQ(decisionHeadNeed(inputOf(untouched, o).value()), DecisionHeadNeed::PendingBody);
    const IntentDecision deletes = decide(untouched, o);
    EXPECT_EQ(deletes.step, IntentStep::DeleteBody) << name(deletes.step);
    EXPECT_FALSE(deletes.intent_to_delete.has_value());

    const IntentDecision removes = decide(Cell{.row = RowState::Standing, .touched = true, .head = HeadKind::Absent}, o);
    EXPECT_EQ(removes.step, IntentStep::DeleteIntent) << name(removes.step);
    EXPECT_EQ(removes.intent_to_delete, o.canonical_row_token.canonical());
}

/// Two spellings of one token are one incarnation: a spare never reads a respelled row token as another.
TEST(CASIntentRules, SpareComparesCanonicalIdentities)
{
    DialectOverrideBackend backend(Dialect::ETag);
    const Meta live = liveHead(backend, "p/blobs/a", "x");
    const Meta replaced = liveHead(backend, "p/blobs/b", "y");
    const String bare = unquoted(PersistedEtag::capture(live.etag).value);
    for (const String & spelling : {bare, "\"" + bare + "\""})
    {
        IntentRuleInput input;
        RetiredEntry row;
        row.ref = blobRef(1);
        row.token = PersistedEtag{"etag", spelling};
        row.condemn_round = 3;
        row.delete_pending = true;
        input.row = row;
        input.key_touched = true;

        input.head = classifyDecisionHead(row.token, live);
        EXPECT_FALSE(decideIntentStep(input).intent_to_delete.has_value()) << spelling;

        /// Positive control: the same row over another incarnation deletes the intent of its canonical identity.
        input.head = classifyDecisionHead(row.token, replaced);
        EXPECT_EQ(decideIntentStep(input).intent_to_delete, live.etag.canonical()) << spelling;
    }
}

namespace
{

const DB::UInt128 kGcId = DB::UInt128(1);

std::vector<WriteOnceKey> makeIntentKeys(const Pool & store, size_t count)
{
    std::vector<WriteOnceKey> keys;
    for (size_t i = 1; i <= count; ++i)
        keys.push_back(store.layout().writeOnceBlobIntentKey(blobRef(i), CanonicalIdentity{Dialect::Emulated, "616263"}));
    return keys;
}

/// Records the input before an injected failure, including attempts that never touch storage.
class IntentRequestBackend : public BatchCapabilityBackend
{
public:
    std::function<void(size_t)> before_delete;
    std::function<void()> before_limit_read;
    std::vector<std::pair<size_t, size_t>> attempts;

    size_t bulkDeleteKeyLimit() const override
    {
        if (before_limit_read)
            before_limit_read();
        return BatchCapabilityBackend::bulkDeleteKeyLimit();
    }

    void removeManyWriteOnce(const std::vector<WriteOnceKey> & keys, TransportAccess & access) override
    {
        attempts.emplace_back(access.attemptNo(), keys.size());
        if (before_delete)
            before_delete(attempts.size());
        BatchCapabilityBackend::removeManyWriteOnce(keys, access);
    }
};

struct IntentDeleteFixture
{
    std::shared_ptr<IntentRequestBackend> backend = std::make_shared<IntentRequestBackend>();
    PoolPtr store;
    std::unique_ptr<Gc> gc;
    std::vector<WriteOnceKey> keys;

    explicit IntentDeleteFixture(size_t key_count, bool create = true, size_t limit = 2)
    {
        store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_bulk_delete_chunk_keys = limit, .gc_io_concurrency = 1});
        gc = std::make_unique<Gc>(store, kGcId);
        const CanonicalIdentity identity{Dialect::Emulated, "616263"};
        OperationForTest op(*backend);
        for (uint64_t i = 1; i <= key_count; ++i)
        {
            keys.push_back(store->layout().writeOnceBlobIntentKey(blobRef(i), identity));
            if (create)
                EXPECT_TRUE(std::holds_alternative<Committed>((*op).create(keys.back().str(), blobIntentRecord(), Retry::once())));
        }
        backend->clearJournal();
        backend->attempts.clear();
    }

    std::vector<std::vector<String>> removeRequests() const
    {
        std::vector<std::vector<String>> out;
        for (const auto & entry : backend->journal())
            if (entry.verb == JournalVerb::RemoveMany)
                out.push_back(entry.keys);
        return out;
    }

    bool anyPresent()
    {
        OperationForTest op(*backend);
        for (const auto & key : keys)
            if ((*op).head(key.str(), Retry::once()))
                return true;
        return false;
    }
};

/// Two 32-key requests start with the same parameters. The first changes the ceiling before
/// the late answer arrives. The four-key tail proves that another assignment has observed the change.
class LateIntentAnswerBackend : public BatchCapabilityBackend
{
public:
    String first_key;
    String late_key;
    String tail_key;
    uint64_t slow_answer_us = 0;
    std::atomic<uint64_t> now_us{0};
    std::atomic<size_t> tails{0};

    void removeManyWriteOnce(const std::vector<WriteOnceKey> & keys, TransportAccess & access) override
    {
        if (!keys.empty() && keys.front().str() == late_key)
            late_request.arriveAndWait();
        if (!keys.empty() && keys.front().str() == first_key)
        {
            late_request.waitUntilArrived();
            now_us.fetch_add(slow_answer_us);
        }
        if (!keys.empty() && keys.front().str() == tail_key)
        {
            ++tails;
            late_request.release();
        }
        BatchCapabilityBackend::removeManyWriteOnce(keys, access);
    }

private:
    DB::Cas::tests::ManualBarrier late_request;
};

class BackoffIntentBackend : public BatchCapabilityBackend
{
public:
    std::optional<std::thread::id> round_thread;
    DB::Cas::tests::ManualBarrier inline_request;
    std::atomic<size_t> pooled_attempts{0};

    void removeManyWriteOnce(const std::vector<WriteOnceKey> & keys, TransportAccess & access) override
    {
        if (round_thread)
        {
            if (std::this_thread::get_id() == *round_thread)
                inline_request.arriveAndWait();
            else
            {
                if (++pooled_attempts > 1)
                {
                    inline_request.release();
                    throw DB::Exception(DB::ErrorCodes::READONLY, "unexpected retry after cancellation");
                }
                inline_request.waitUntilArrived();
                throw Poco::TimeoutException("pool worker did not reach storage");
            }
        }
        BatchCapabilityBackend::removeManyWriteOnce(keys, access);
    }
};

class OverlappingFirstAttemptsBackend : public BatchCapabilityBackend
{
public:
    std::atomic<size_t> requests_together{0};

    void removeManyWriteOnce(const std::vector<WriteOnceKey> & keys, TransportAccess & access) override
    {
        if (requests_together && access.attemptNo() == 1)
        {
            {
                std::unique_lock lock(mutex);
                ++arrived;
                all_arrived.notify_all();
                if (!all_arrived.wait_for(lock, std::chrono::seconds(20), [this] { return arrived >= requests_together; }))
                    throw DB::Exception(DB::ErrorCodes::CORRUPTED_DATA, "only {} intent requests were in flight together", arrived);
            }
            throw Poco::TimeoutException("the first attempt did not reach the store");
        }
        BatchCapabilityBackend::removeManyWriteOnce(keys, access);
    }

private:
    std::mutex mutex;
    std::condition_variable all_arrived;
    size_t arrived = 0;
};

class TestSignal
{
public:
    void send() { promise.set_value(); }

    void wait() const
    {
        if (future.wait_for(std::chrono::seconds(20)) != std::future_status::ready)
            throw DB::Exception(DB::ErrorCodes::CORRUPTED_DATA, "CAS test signal timed out");
    }

private:
    std::promise<void> promise;
    std::shared_future<void> future = promise.get_future().share();
};

class TwoWorkerIntentBackend : public BatchCapabilityBackend
{
public:
    std::optional<std::thread::id> round_thread;
    std::function<void(size_t)> on_round_thread_request;
    std::function<void(size_t)> on_pool_thread_request;

    void removeManyWriteOnce(const std::vector<WriteOnceKey> & keys, TransportAccess & access) override
    {
        if (round_thread)
            (std::this_thread::get_id() == *round_thread ? on_round_thread_request : on_pool_thread_request)(keys.size());
        BatchCapabilityBackend::removeManyWriteOnce(keys, access);
    }
};

class FailingLimitReadsBackend : public BatchCapabilityBackend
{
public:
    std::atomic<bool> armed{false};

    size_t bulkDeleteKeyLimit() const override
    {
        const size_t read = armed ? ++reads : 0;
        if (read == 2 || read == 3)
        {
            (read == 2 ? second_read : third_read).send();
            waitUntilTwoWorkersReadTheLimit();
            throw DB::Exception(DB::ErrorCodes::CORRUPTED_DATA, "limit read failed");
        }
        return BatchCapabilityBackend::bulkDeleteKeyLimit();
    }

    void removeManyWriteOnce(const std::vector<WriteOnceKey> & keys, TransportAccess & access) override
    {
        if (armed)
            waitUntilTwoWorkersReadTheLimit();
        BatchCapabilityBackend::removeManyWriteOnce(keys, access);
    }

private:
    void waitUntilTwoWorkersReadTheLimit() const
    {
        second_read.wait();
        third_read.wait();
    }

    mutable std::atomic<size_t> reads{0};
    mutable TestSignal second_read;
    mutable TestSignal third_read;
};

struct TwoWorkerIntentFixture
{
    const size_t keys_per_request;
    std::shared_ptr<TwoWorkerIntentBackend> backend = std::make_shared<TwoWorkerIntentBackend>();
    PoolPtr store = Pool::open(backend, PoolConfig{
        .pool_prefix = "p", .server_root_id = "test", .gc_bulk_delete_chunk_keys = keys_per_request, .gc_io_concurrency = 2});
    Gc gc{store, kGcId};
    std::vector<WriteOnceKey> keys = makeIntentKeys(*store, 2 * keys_per_request);
    FakeClock clock;
    CasRequests requests{backend, Fence::open(), clock.nowFn(), clock.sleepFn(), nullptr, kDefaultRequestWindowMs};
    std::shared_ptr<int> operation_token = std::make_shared<int>();
    CasOperation op = requests.resume(requests.admit().generation(), {}, [this, token = operation_token](uint64_t ms)
    {
        clock.now += ms;
    });
    long tokens_before_send = 0;

    explicit TwoWorkerIntentFixture(size_t keys_per_request_ = 4)
        : keys_per_request(keys_per_request_)
    {
    }

    IntentDeleteResult send()
    {
        backend->round_thread = std::this_thread::get_id();
        tokens_before_send = operation_token.use_count();
        SCOPE_EXIT({ backend->round_thread.reset(); });
        return gc.sendIntentDeletes(op, keys);
    }

    void waitUntilOnlyTheRoundWorkerIsLeft() const
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (operation_token.use_count() > tokens_before_send + 1)
        {
            if (std::chrono::steady_clock::now() > deadline)
                throw DB::Exception(DB::ErrorCodes::CORRUPTED_DATA, "the pool worker did not finish");
            std::this_thread::yield();
        }
        std::atomic_thread_fence(std::memory_order_acquire);
    }
};

/// Fails every `removeManyWriteOnce` whose first key is `failing_key`, with `error`.
class FailingChunkBackend : public BatchCapabilityBackend
{
public:
    void failChunkStartingAt(const String & key, std::function<void()> raise)
    {
        failing_key = key;
        raise_error = std::move(raise);
    }

    void removeManyWriteOnce(const std::vector<WriteOnceKey> & keys, TransportAccess & access) override
    {
        if (!keys.empty() && keys.front().str() == failing_key)
            raise_error();
        BatchCapabilityBackend::removeManyWriteOnce(keys, access);
    }

private:
    String failing_key;
    std::function<void()> raise_error;
};

void expectChunkFailureNamesItsKey(const std::function<void()> & raise)
{
    auto backend = std::make_shared<FailingChunkBackend>();
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_bulk_delete_chunk_keys = 2, .gc_io_concurrency = 1});
    /// The open's intent probe sent a request of its own.
    const size_t requests_at_open = backend->requestSizes().size();
    Gc gc(store, kGcId);
    std::vector<WriteOnceKey> keys;
    for (uint64_t i = 1; i <= 5; ++i)
        keys.push_back(store->layout().writeOnceBlobIntentKey(blobRef(i), CanonicalIdentity{Dialect::Emulated, "616263"}));
    backend->failChunkStartingAt(keys[2].str(), raise);

    FakeClock clock;
    CasRequests requests(backend, Fence::open(), clock.nowFn(), clock.sleepFn(), nullptr, kDefaultRequestWindowMs);
    CasOperation op = requests.admit();
    const auto result = gc.sendIntentDeletes(op, keys);
    try
    {
        result.rethrowIfFailed();
        FAIL() << "the failed chunk did not throw";
    }
    catch (const DB::Exception & e)
    {
        EXPECT_NE(e.message().find(keys[2].str()), String::npos) << e.message();
    }
    const std::vector<size_t> sizes = backend->requestSizes();
    EXPECT_EQ(std::vector<size_t>(sizes.begin() + requests_at_open, sizes.end()), std::vector<size_t>{2})
        << "the chunk before the failed one was sent, and none after it";
}

}

TEST(CASGcIntentDeletes, ChunksShareOneBatchRequest)
{
    IntentDeleteFixture f(5);
    OperationForTest op(*f.backend);
    ASSERT_NO_THROW(f.gc->sendIntentDeletes(*op, f.keys).rethrowIfFailed());

    const auto requests = f.removeRequests();
    ASSERT_EQ(requests.size(), 3u);
    EXPECT_EQ(requests[0], (std::vector<String>{f.keys[0].str(), f.keys[1].str()}));
    EXPECT_EQ(requests[1], (std::vector<String>{f.keys[2].str(), f.keys[3].str()}));
    EXPECT_EQ(requests[2], (std::vector<String>{f.keys[4].str()}));
    EXPECT_FALSE(f.anyPresent());
}

TEST(CASGcIntentDeletes, LateSlowSuccessConfirmsItsRangeWithoutExtendingTheHold)
{
    auto backend = std::make_shared<LateIntentAnswerBackend>();
    auto store = Pool::open(backend, PoolConfig{
        .pool_prefix = "p", .server_root_id = "test", .gc_bulk_delete_chunk_keys = 32, .gc_io_concurrency = 2});
    Gc gc(store, kGcId);
    backend->pinConditionalBatchDeleteSupport(true);
    gc.setConditionalDeleteKeysPerChunkForTest(32);
    gc.setDeleteClockForTest([&] { return backend->now_us.load(); });
    OperationForTest op(*backend);
    std::vector<WriteOnceKey> keys;
    for (size_t i = 1; i <= 68; ++i)
        keys.push_back(store->layout().writeOnceBlobIntentKey(blobRef(i), CanonicalIdentity{Dialect::Emulated, "616263"}));
    backend->first_key = keys[0].str();
    backend->late_key = keys[32].str();
    backend->tail_key = keys[64].str();
    backend->slow_answer_us = store->poolConfig().cas_request_budget.attempt_timeout_ms * 500 + 1;

    const auto result = gc.sendIntentDeletes(*op, keys);
    ASSERT_NO_THROW(result.rethrowIfFailed());
    EXPECT_EQ(backend->tails.load(), 1u);
    EXPECT_EQ(result.stats.requests, 3u);
    EXPECT_EQ(result.stats.keys_confirmed, 68u);
    EXPECT_EQ(result.stats.size_reductions, 1u);
    EXPECT_EQ(result.stats.keys_ceiling, 8u);
    EXPECT_EQ(result.stats.keys_per_chunk, 8u);
    EXPECT_EQ(gc.conditionalDeleteKeysPerChunk(), 32u);
    EXPECT_EQ(gc.conditionalDeleteKeysCeiling(), 0u);

    backend->first_key.clear();
    backend->late_key.clear();
    backend->tail_key.clear();
    /// The four-key tail consumed one clean answer. A stale slow answer must not restart the hold.
    keys.clear();
    for (size_t i = 1; i <= 8 * (kBlobChunkCeilingHoldMin - 1); ++i)
        keys.push_back(store->layout().writeOnceBlobIntentKey(blobRef(i), CanonicalIdentity{Dialect::Emulated, "616263"}));
    const auto recovery = gc.sendIntentDeletes(*op, keys);
    ASSERT_NO_THROW(recovery.rethrowIfFailed());
    EXPECT_EQ(recovery.stats.requests, kBlobChunkCeilingHoldMin - 1);
    EXPECT_EQ(recovery.stats.keys_ceiling, 0u);
}

TEST(CASGcIntentDeletes, PooledRetryHonorsParentSleepAndOwnerWhileAdmittedPeerCompletes)
{
    auto backend = std::make_shared<BackoffIntentBackend>();
    auto store = Pool::open(backend, PoolConfig{
        .pool_prefix = "p", .server_root_id = "test", .gc_bulk_delete_chunk_keys = 4, .gc_io_concurrency = 2});
    Gc gc(store, kGcId);
    FakeClock clock;
    CasRequests requests(backend, Fence::open(), clock.nowFn(), clock.sleepFn(), nullptr, kDefaultRequestWindowMs);
    auto admitted = requests.admit();
    std::atomic<bool> stopped{false};
    auto op = requests.resume(admitted.generation(), {}, [&](uint64_t ms)
    {
        clock.now += ms;
        stopped = true;
    });

    std::vector<WriteOnceKey> keys;
    for (size_t i = 1; i <= 8; ++i)
    {
        keys.push_back(store->layout().writeOnceBlobIntentKey(blobRef(i), CanonicalIdentity{Dialect::Emulated, "616263"}));
        ASSERT_TRUE(std::holds_alternative<Committed>(op.create(keys.back().str(), blobIntentRecord(), Retry::once())));
    }

    backend->round_thread = std::this_thread::get_id();
    const auto result = [&]
    {
        auto owner = OwnerScope::background([&]
        {
            if (stopped)
            {
                backend->inline_request.release();
                throw DB::Exception(DB::ErrorCodes::READONLY, "intent owner stopped in backoff");
            }
        });
        return gc.sendIntentDeletes(op, keys);
    }();
    DB::Cas::tests::expectThrowsCodeWithMessage(
        DB::ErrorCodes::READONLY, "intent owner stopped in backoff", [&] { result.rethrowIfFailed(); });
    EXPECT_TRUE(stopped.load());
    EXPECT_EQ(backend->pooled_attempts.load(), 1u);
    EXPECT_EQ(result.stats.requests, 2u);
    EXPECT_EQ(result.stats.keys_confirmed, 4u);
    ASSERT_EQ(result.confirmed_by_position.size(), keys.size());
    for (size_t i = 0; i < keys.size(); ++i)
        EXPECT_EQ(result.confirmed_by_position[i] != 0, !op.head(keys[i].str(), Retry::once()));

    backend->round_thread.reset();
    ASSERT_NO_THROW(gc.sendIntentDeletes(op, keys).rethrowIfFailed());
}

TEST(CASGcIntentDeletes, EnqueueRefusalPreservesAppliedIntentPositionsAndAllowsAnotherSend)
{
    for (const size_t refuse_at : {0u, 1u})
    {
        SCOPED_TRACE(refuse_at);
        auto backend = std::make_shared<BatchCapabilityBackend>();
        auto store = Pool::open(backend, PoolConfig{
            .pool_prefix = "p", .server_root_id = "test", .gc_bulk_delete_chunk_keys = 2,
            .gc_io_concurrency = 4, .gc_io_pool_refuse_at_for_test = refuse_at});
        Gc gc(store, kGcId);
        OperationForTest op(*backend);
        std::vector<WriteOnceKey> keys;
        for (size_t i = 1; i <= 8; ++i)
        {
            keys.push_back(store->layout().writeOnceBlobIntentKey(blobRef(i), CanonicalIdentity{Dialect::Emulated, "616263"}));
            ASSERT_TRUE(std::holds_alternative<Committed>((*op).create(keys.back().str(), blobIntentRecord(), Retry::once())));
        }

        const auto result = gc.sendIntentDeletes(*op, keys);
        try
        {
            result.rethrowIfFailed();
            FAIL() << "expected enqueue refusal";
        }
        catch (const DB::Exception & e)
        {
            EXPECT_EQ(e.code(), DB::ErrorCodes::CANNOT_SCHEDULE_TASK) << e.message();
        }
        if (refuse_at == 0)
            EXPECT_EQ(result.stats.requests, 0u);
        ASSERT_EQ(result.confirmed_by_position.size(), keys.size());
        size_t absent = 0;
        for (size_t i = 0; i < keys.size(); ++i)
        {
            const bool removed = !(*op).head(keys[i].str(), Retry::once());
            EXPECT_EQ(result.confirmed_by_position[i] != 0, removed);
            absent += removed;
        }
        EXPECT_EQ(result.stats.keys_confirmed, absent);
        /// Two positions can refer to the same write-once key. Both receive an answer.
        keys.push_back(keys.front());
        const auto retry = gc.sendIntentDeletes(*op, keys);
        ASSERT_NO_THROW(retry.rethrowIfFailed());
        ASSERT_EQ(retry.confirmed_by_position.size(), keys.size());
        EXPECT_TRUE(std::ranges::all_of(retry.confirmed_by_position, [](auto confirmed) { return confirmed == 1; }));
        EXPECT_EQ(retry.stats.keys_confirmed, keys.size());
    }
}

TEST(CASGcIntentDeletes, WorkerCountIsBoundedByConcurrencyByRequestCountAndByFour)
{
    struct Case
    {
        size_t concurrency;
        size_t key_count;
        size_t workers;
    };
    for (const auto & [concurrency, key_count, workers] :
         {Case{8, 12, 4}, Case{3, 12, 3}, Case{8, 5, 3}, Case{8, 4, 2}, Case{8, 2, 1}, Case{1, 12, 1}})
    {
        const auto send = [&](size_t refuse_at)
        {
            auto backend = std::make_shared<BatchCapabilityBackend>();
            auto store = Pool::open(backend, PoolConfig{
                .pool_prefix = "p", .server_root_id = "test", .gc_bulk_delete_chunk_keys = 2,
                .gc_io_concurrency = concurrency, .gc_io_pool_refuse_at_for_test = refuse_at});
            Gc gc(store, kGcId);
            OperationForTest op(*backend);
            return gc.sendIntentDeletes(*op, makeIntentKeys(*store, key_count));
        };
        SCOPED_TRACE(testing::Message() << "concurrency " << concurrency << ", keys " << key_count);

        if (workers > 1)
            DB::Cas::tests::expectThrowsCode(DB::ErrorCodes::CANNOT_SCHEDULE_TASK, [&] { send(workers - 2).rethrowIfFailed(); });

        const auto result = send(workers - 1);
        ASSERT_NO_THROW(result.rethrowIfFailed());
        EXPECT_EQ(result.stats.requests, (key_count + 1) / 2);
        EXPECT_EQ(result.stats.keys_confirmed, key_count);
    }
}

TEST(CASGcIntentDeletes, WorkerCountFollowsTheSizeLearnedByThePreviousSend)
{
    for (const size_t refuse_at : {2u, 3u})
    {
        SCOPED_TRACE(refuse_at);
        auto backend = std::make_shared<FailingChunkBackend>();
        auto store = Pool::open(backend, PoolConfig{
            .pool_prefix = "p", .server_root_id = "test", .gc_bulk_delete_chunk_keys = 8,
            .gc_io_concurrency = 4, .gc_io_pool_refuse_at_for_test = refuse_at});
        Gc gc(store, kGcId);
        FakeClock clock;
        CasRequests requests(backend, Fence::open(), clock.nowFn(), clock.sleepFn(), nullptr, kDefaultRequestWindowMs);
        auto op = requests.admit();
        const auto keys = makeIntentKeys(*store, 8);
        std::atomic<size_t> timeouts{0};
        backend->failChunkStartingAt(keys[0].str(), [&]
        {
            if (timeouts++ == 0)
                throw Poco::TimeoutException("the first request timed out");
        });

        const auto first_send = gc.sendIntentDeletes(op, keys);
        ASSERT_NO_THROW(first_send.rethrowIfFailed());
        EXPECT_EQ(first_send.stats.keys_per_chunk, 2u);

        const auto second_send = gc.sendIntentDeletes(op, keys);
        if (refuse_at == 2)
        {
            DB::Cas::tests::expectThrowsCode(DB::ErrorCodes::CANNOT_SCHEDULE_TASK, [&] { second_send.rethrowIfFailed(); });
            continue;
        }
        ASSERT_NO_THROW(second_send.rethrowIfFailed());
        EXPECT_EQ(second_send.stats.requests, 4u);
        EXPECT_EQ(second_send.stats.keys_confirmed, 8u);
    }
}

TEST(CASGcIntentDeletes, StatsSumTheRequestsAndAttemptsOfEveryWorker)
{
    constexpr size_t workers = 4;
    auto backend = std::make_shared<OverlappingFirstAttemptsBackend>();
    auto store = Pool::open(backend, PoolConfig{
        .pool_prefix = "p", .server_root_id = "test", .gc_bulk_delete_chunk_keys = 1, .gc_io_concurrency = workers});
    Gc gc(store, kGcId);
    FakeClock clock;
    CasRequests requests(backend, Fence::open(), clock.nowFn(), clock.sleepFn(), nullptr, kDefaultRequestWindowMs);
    auto op = requests.admit();
    backend->requests_together = workers;

    const auto result = gc.sendIntentDeletes(op, makeIntentKeys(*store, workers));
    ASSERT_NO_THROW(result.rethrowIfFailed());
    EXPECT_EQ(result.stats.requests, workers);
    EXPECT_EQ(result.stats.attempts, 2 * workers);
    EXPECT_EQ(result.stats.keys_confirmed, workers);
    EXPECT_GT(result.stats.microseconds, 0u);
    EXPECT_EQ(result.stats.size_reductions, 0u);
    EXPECT_EQ(result.stats.keys_per_chunk, 1u);
    EXPECT_EQ(result.confirmed_by_position, std::vector<uint8_t>(workers, 1));
}

TEST(CASGcIntentDeletes, WorkerThatCannotJoinTheQueryFailsTheSendAndKeepsConfirmedPositions)
{
    CAS_SKIP_WITHOUT_FAILPOINTS();
    auto backend = std::make_shared<BatchCapabilityBackend>();
    auto store = Pool::open(backend, PoolConfig{
        .pool_prefix = "p", .server_root_id = "test", .gc_bulk_delete_chunk_keys = 2, .gc_io_concurrency = 2});
    Gc gc(store, kGcId);
    OperationForTest op(*backend);
    const auto keys = makeIntentKeys(*store, 8);
    for (const auto & key : keys)
        ASSERT_TRUE(std::holds_alternative<Committed>((*op).create(key.str(), blobIntentRecord(), Retry::once())));

    IntentDeleteResult result;
    DB::Cas::tests::onKillableQueryThread([&](DB::Cas::tests::CasKillableQuery &)
    {
        SCOPE_EXIT({ DB::FailPointInjection::disableFailPoint(DB::FailPoints::thread_group_switcher_post_attach_failure); });
        DB::FailPointInjection::enableFailPoint(DB::FailPoints::thread_group_switcher_post_attach_failure);
        result = gc.sendIntentDeletes(*op, keys);
    });

    DB::Cas::tests::expectThrowsCodeWithMessage(
        DB::ErrorCodes::CANNOT_SCHEDULE_TASK, "CAS GC intent delete worker", [&] { result.rethrowIfFailed(); });
    EXPECT_FALSE(result.failed_position);
    ASSERT_EQ(result.confirmed_by_position.size(), keys.size());
    size_t absent = 0;
    for (size_t i = 0; i < keys.size(); ++i)
    {
        const bool removed = !(*op).head(keys[i].str(), Retry::once());
        EXPECT_EQ(result.confirmed_by_position[i] != 0, removed);
        absent += removed;
    }
    EXPECT_EQ(result.stats.keys_confirmed, absent);
    EXPECT_EQ(result.stats.requests, absent / 2);

    const auto retry = gc.sendIntentDeletes(*op, keys);
    ASSERT_NO_THROW(retry.rethrowIfFailed());
    EXPECT_EQ(retry.stats.keys_confirmed, keys.size());
}

namespace
{

class LostAnswerWave final : public DeleteWave
{
public:
    explicit LostAnswerWave(DeleteWave & wave_)
        : wave(wave_)
    {
    }

    DeleteRequestResult sendRequest(
        CasOperation & op, const std::vector<size_t> & key_positions, const std::function<size_t()> & shorten_request) override
    {
        DeleteRequestResult result = wave.sendRequest(op, key_positions, shorten_request);
        result.outcomes.back().reset();
        return result;
    }

private:
    DeleteWave & wave;
};

IntentDeleteResult deleteIntentsLosingTheLastAnswer()
{
    constexpr size_t key_count = 3;
    IntentDeleteFixture f(key_count, /*create=*/true, /*limit=*/key_count);
    OperationForTest op(*f.backend);
    ThreadPool pool{CurrentMetrics::LocalThread, CurrentMetrics::LocalThreadActive, CurrentMetrics::LocalThreadScheduled, 1};
    AdaptiveDeleteChunkSize controller(key_count);
    const LoggerPtr logger = getLogger("CasGc");
    const std::function<uint64_t()> mono_us_fn = [] { return uint64_t{0}; };
    std::optional<size_t> refuse_enqueue_at;
    const IntentDeleteDependencies dependencies{
        .pool = pool,
        .concurrency = 1,
        .controller = controller,
        .get_max_keys_per_request = [] { return key_count; },
        .mono_us_fn = mono_us_fn,
        .attempt_timeout_ms = 1000,
        .logger = logger,
        .refuse_enqueue_at_for_test = refuse_enqueue_at};
    IntentDeleteWave wave(f.keys, dependencies);
    LostAnswerWave lost_answer_wave(wave);
    std::mutex mutex;
    const DeleteTestHooks hooks;
    DeleteCoordinator coordinator(
        lost_answer_wave,
        {.key_count = key_count, .workers = 1, .max_keys_per_request = key_count, .attempt_timeout_ms = 1000},
        {.chunk_size = controller, .mutex = mutex},
        hooks);
    coordinator.runWorkerLoop(*op);
    return wave.takeResult(std::move(coordinator));
}

}

#ifndef DEBUG_OR_SANITIZER_BUILD
TEST(CASGcIntentDeletes, KeyWithoutAnswerAndWithoutFailureFailsTheSend)
{
    const IntentDeleteResult result = deleteIntentsLosingTheLastAnswer();
    EXPECT_EQ(result.confirmed_by_position, (std::vector<uint8_t>{1, 1, 0}));
    EXPECT_EQ(result.failed_position, std::optional<size_t>{2});
    DB::Cas::tests::expectThrowsCode(DB::ErrorCodes::LOGICAL_ERROR, [&] { result.rethrowIfFailed(); });
}
#else
TEST(CASGcIntentDeletesDeathTest, KeyWithoutAnswerAndWithoutFailureFailsTheSend)
{
    CAS_EXPECT_DEATH((void)deleteIntentsLosingTheLastAnswer(), "no failure was recorded");
}
#endif

TEST(CASGcIntentDeletes, FailedFirstLimitReadSendsNothing)
{
    IntentDeleteFixture f(4);
    OperationForTest op(*f.backend);
    f.backend->before_limit_read = [] { throw DB::Exception(DB::ErrorCodes::CORRUPTED_DATA, "limit read failed"); };

    const auto result = f.gc->sendIntentDeletes(*op, f.keys);
    DB::Cas::tests::expectThrowsCodeWithMessage(
        DB::ErrorCodes::CORRUPTED_DATA, "limit read failed", [&] { result.rethrowIfFailed(); });
    EXPECT_TRUE(result.confirmed_by_position.empty());
    EXPECT_FALSE(result.failed_position);
    EXPECT_EQ(result.stats, IntentDeleteStats{});
    EXPECT_TRUE(f.backend->attempts.empty());
}

TEST(CASGcIntentDeletes, FailedLimitReadBetweenRangesKeepsTheAnsweredRange)
{
    IntentDeleteFixture f(4);
    OperationForTest op(*f.backend);
    f.backend->before_limit_read = [&, failed = false]() mutable
    {
        if (f.backend->attempts.size() == 1 && !std::exchange(failed, true))
            throw DB::Exception(DB::ErrorCodes::CORRUPTED_DATA, "limit read failed");
    };

    const auto result = f.gc->sendIntentDeletes(*op, f.keys);
    DB::Cas::tests::expectThrowsCodeWithMessage(
        DB::ErrorCodes::CORRUPTED_DATA, "limit read failed", [&] { result.rethrowIfFailed(); });
    EXPECT_EQ(result.confirmed_by_position, (std::vector<uint8_t>{1, 1, 0, 0}));
    EXPECT_FALSE(result.failed_position);
    EXPECT_EQ(result.stats.requests, 1u);
    EXPECT_EQ(result.stats.attempts, 1u);
    EXPECT_EQ(result.stats.keys_confirmed, 2u);
    EXPECT_EQ(result.stats.keys_per_chunk, 2u);
    EXPECT_EQ(f.removeRequests(), (std::vector<std::vector<String>>{{f.keys[0].str(), f.keys[1].str()}}));
}

TEST(CASGcIntentDeletes, FailedFinalLimitReadReportsTheLastLimitOfTheWave)
{
    for (const bool batches_rejected : {false, true})
    {
        SCOPED_TRACE(batches_rejected);
        IntentDeleteFixture f(8, /*create=*/true, /*limit=*/4);
        OperationForTest op(*f.backend);
        f.backend->setStoreRejectsBatches(batches_rejected);
        f.backend->before_delete = [&](size_t call)
        {
            if (call == 1 && !batches_rejected)
                f.backend->setStorageLimit(2);
        };
        const size_t last_attempt = batches_rejected ? 9 : 3;
        f.backend->before_limit_read = [&]
        {
            if (f.backend->attempts.size() == last_attempt)
                throw DB::Exception(DB::ErrorCodes::CORRUPTED_DATA, "limit read failed");
        };
        DB::Cas::tests::ScopedLogCapture capture("CasGc", "error");

        const auto result = f.gc->sendIntentDeletes(*op, f.keys);
        ASSERT_NO_THROW(result.rethrowIfFailed());
        EXPECT_EQ(f.backend->attempts.size(), last_attempt);
        EXPECT_EQ(capture.count("limit read failed"), 1u);
        EXPECT_EQ(result.stats.keys_confirmed, 8u);
        EXPECT_EQ(result.stats.requests, last_attempt);
        EXPECT_EQ(result.stats.keys_per_chunk, batches_rejected ? 1u : 2u);
        EXPECT_EQ(result.stats.keys_ceiling, 0u);
        EXPECT_FALSE(f.anyPresent());
    }
}

TEST(CASGcIntentDeletes, FailedFinalLimitReadKeepsTheErrorOfTheDelete)
{
    IntentDeleteFixture f(4);
    OperationForTest op(*f.backend);
    f.backend->before_delete = [](size_t call)
    {
        if (call == 2)
            throw DB::Exception(DB::ErrorCodes::READONLY, "second range refused");
    };
    f.backend->before_limit_read = [&]
    {
        if (f.backend->attempts.size() == 2)
            throw DB::Exception(DB::ErrorCodes::CORRUPTED_DATA, "limit read failed");
    };

    const auto result = f.gc->sendIntentDeletes(*op, f.keys);
    DB::Cas::tests::expectThrowsCodeWithMessage(DB::ErrorCodes::READONLY, f.keys[2].str(), [&] { result.rethrowIfFailed(); });
    EXPECT_EQ(result.failed_position, std::optional<size_t>{2});
    EXPECT_EQ(result.confirmed_by_position, (std::vector<uint8_t>{1, 1, 0, 0}));
    EXPECT_EQ(result.stats.requests, 2u);
    EXPECT_EQ(result.stats.attempts, 2u);
    EXPECT_EQ(result.stats.keys_confirmed, 2u);
    EXPECT_EQ(result.stats.keys_per_chunk, 2u);
}

TEST(CASGcIntentDeletes, FailedLimitReadAfterAShorterRetryKeepsTheConfirmedKeys)
{
    IntentDeleteFixture f(8, /*create=*/true, /*limit=*/8);
    FakeClock clock;
    CasRequests requests(f.backend, Fence::open(), clock.nowFn(), clock.sleepFn(), nullptr, kDefaultRequestWindowMs);
    auto op = requests.admit();
    f.backend->before_delete = [](size_t call)
    {
        if (call == 1)
            throw Poco::TimeoutException("the first attempt timed out");
    };
    f.backend->before_limit_read = [&, failed = false]() mutable
    {
        if (f.backend->attempts.size() == 2 && !std::exchange(failed, true))
            throw DB::Exception(DB::ErrorCodes::CORRUPTED_DATA, "limit read failed");
    };
    DB::Cas::tests::ScopedLogCapture capture("CasGc", "warning");

    const auto result = f.gc->sendIntentDeletes(op, f.keys);
    DB::Cas::tests::expectThrowsCodeWithMessage(
        DB::ErrorCodes::CORRUPTED_DATA, "limit read failed", [&] { result.rethrowIfFailed(); });
    EXPECT_FALSE(result.failed_position);
    EXPECT_EQ(result.confirmed_by_position, (std::vector<uint8_t>{1, 1, 0, 0, 0, 0, 0, 0}));
    EXPECT_EQ(result.stats.requests, 1u);
    EXPECT_EQ(result.stats.attempts, 2u);
    EXPECT_EQ(result.stats.keys_confirmed, 2u);
    EXPECT_EQ(result.stats.keys_per_chunk, 2u);
    EXPECT_EQ(result.stats.size_reductions, 1u);
    EXPECT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>{{1, 8}, {2, 2}}));
    EXPECT_EQ(capture.captured(), "");
}

TEST(CASGcIntentDeletes, TwoRequestsThatFailTogetherReportOneErrorAndLogTheOther)
{
    TwoWorkerIntentFixture f;
    TestSignal round_sent;
    TestSignal pool_sent;
    f.backend->on_round_thread_request = [&](size_t)
    {
        round_sent.send();
        pool_sent.wait();
        throw DB::Exception(DB::ErrorCodes::READONLY, "intent delete refused");
    };
    f.backend->on_pool_thread_request = [&](size_t)
    {
        pool_sent.send();
        round_sent.wait();
        throw DB::Exception(DB::ErrorCodes::READONLY, "intent delete refused");
    };
    DB::Cas::tests::ScopedLogCapture capture("CasGc", "warning");

    const auto result = f.send();
    ASSERT_TRUE(result.failed_position == std::optional<size_t>{0} || result.failed_position == std::optional<size_t>{4});
    const size_t reported = *result.failed_position;
    const size_t logged = 4 - reported;
    DB::Cas::tests::expectThrowsCodeWithMessage(
        DB::ErrorCodes::READONLY, f.keys[reported].str(), [&] { result.rethrowIfFailed(); });
    EXPECT_EQ(result.stats.requests, 2u);
    EXPECT_EQ(result.stats.attempts, 2u);
    EXPECT_EQ(result.stats.keys_confirmed, 0u);
    EXPECT_EQ(result.stats.keys_per_chunk, 4u);
    EXPECT_EQ(capture.count("intent delete refused"), 1u) << capture.captured();
    EXPECT_EQ(capture.count(f.keys[logged].str()), 1u) << capture.captured();
    EXPECT_EQ(capture.count(f.keys[reported].str()), 0u) << capture.captured();
}

TEST(CASGcIntentDeletes, LimitReadsThatFailInTwoWorkersReportOneErrorAndLogTheOther)
{
    auto backend = std::make_shared<FailingLimitReadsBackend>();
    auto store = Pool::open(backend, PoolConfig{
        .pool_prefix = "p", .server_root_id = "test", .gc_bulk_delete_chunk_keys = 2, .gc_io_concurrency = 3});
    Gc gc(store, kGcId);
    OperationForTest op(*backend);
    const auto keys = makeIntentKeys(*store, 6);
    DB::Cas::tests::ScopedLogCapture capture("CasGc", "warning");
    backend->armed = true;

    const auto result = gc.sendIntentDeletes(*op, keys);
    DB::Cas::tests::expectThrowsCodeWithMessage(
        DB::ErrorCodes::CORRUPTED_DATA, "limit read failed", [&] { result.rethrowIfFailed(); });
    EXPECT_FALSE(result.failed_position);
    EXPECT_GE(result.stats.keys_confirmed, 2u);
    EXPECT_EQ(capture.count("limit read failed"), 1u) << capture.captured();
}

TEST(CASGcIntentDeletes, RetryRefusedByTheStoppedWaveIsNotLoggedAsAFailure)
{
    TwoWorkerIntentFixture f;
    TestSignal round_sent;
    TestSignal pool_sent;
    f.backend->on_round_thread_request = [&](size_t)
    {
        round_sent.send();
        pool_sent.wait();
        f.waitUntilOnlyTheRoundWorkerIsLeft();
        throw Poco::TimeoutException("the round worker will want a retry");
    };
    f.backend->on_pool_thread_request = [&](size_t)
    {
        pool_sent.send();
        round_sent.wait();
        throw DB::Exception(DB::ErrorCodes::READONLY, "intent delete refused");
    };
    DB::Cas::tests::ScopedLogCapture capture("CasGc", "warning");

    const auto result = f.send();
    DB::Cas::tests::expectThrowsCodeWithMessage(
        DB::ErrorCodes::READONLY, "intent delete refused", [&] { result.rethrowIfFailed(); });
    EXPECT_EQ(result.stats.requests, 2u);
    EXPECT_EQ(result.stats.attempts, 2u);
    EXPECT_EQ(result.stats.keys_confirmed, 0u);
    EXPECT_EQ(result.stats.size_reductions, 0u);
    EXPECT_EQ(capture.captured(), "");
}

TEST(CASGcIntentDeletes, FirstOfTwoDifferentFailuresIsReportedAndTheOtherIsLogged)
{
    TwoWorkerIntentFixture f;
    TestSignal round_sent;
    TestSignal pool_sent;
    f.backend->on_round_thread_request = [&](size_t)
    {
        round_sent.send();
        pool_sent.wait();
        f.waitUntilOnlyTheRoundWorkerIsLeft();
        throw DB::Exception(DB::ErrorCodes::READONLY, "the later refusal");
    };
    f.backend->on_pool_thread_request = [&](size_t)
    {
        pool_sent.send();
        round_sent.wait();
        throw DB::Exception(DB::ErrorCodes::READONLY, "the earlier refusal");
    };
    DB::Cas::tests::ScopedLogCapture capture("CasGc", "warning");

    const auto result = f.send();
    DB::Cas::tests::expectThrowsCodeWithMessage(
        DB::ErrorCodes::READONLY, "the earlier refusal", [&] { result.rethrowIfFailed(); });
    EXPECT_EQ(capture.count("the later refusal"), 1u) << capture.captured();
    EXPECT_EQ(capture.count("the earlier refusal"), 0u) << capture.captured();
}

TEST(CASGcIntentDeletes, RetryObeysTheKeyLimitLoweredByAnotherWorker)
{
    TwoWorkerIntentFixture f(/*keys_per_request_=*/8);
    TestSignal round_sent;
    TestSignal pool_sent;
    TestSignal pool_sent_one_key;
    std::vector<size_t> round_sizes;
    std::vector<size_t> pool_sizes;
    f.backend->on_round_thread_request = [&](size_t key_count)
    {
        round_sizes.push_back(key_count);
        if (round_sizes.size() > 1)
            return;
        round_sent.send();
        pool_sent.wait();
        pool_sent_one_key.wait();
        throw Poco::TimeoutException("the round worker will want a retry");
    };
    f.backend->on_pool_thread_request = [&](size_t key_count)
    {
        pool_sizes.push_back(key_count);
        if (pool_sizes.size() == 2)
            pool_sent_one_key.send();
        if (key_count == 1)
            return;
        pool_sent.send();
        round_sent.wait();
        throw DB::Exception(DB::ErrorCodes::NOT_IMPLEMENTED, "batch delete unsupported");
    };

    const auto result = f.send();
    ASSERT_NO_THROW(result.rethrowIfFailed());
    for (const auto & sizes : {round_sizes, pool_sizes})
    {
        ASSERT_GE(sizes.size(), 2u);
        EXPECT_EQ(sizes.front(), 8u);
        EXPECT_EQ(static_cast<size_t>(std::ranges::count(sizes, size_t{1})), sizes.size() - 1);
    }
    EXPECT_EQ(round_sizes.size() + pool_sizes.size(), 18u);
    EXPECT_EQ(result.stats.keys_confirmed, 16u);
}

TEST(CASGcIntentDeletes, DeletionOneByOneStopsAfterAnotherWorkerFails)
{
    TwoWorkerIntentFixture f;
    f.backend->setStoreRejectsBatches(true);
    TestSignal round_batch;
    TestSignal pool_batch;
    TestSignal round_single;
    f.backend->on_round_thread_request = [&, singles = 0](size_t key_count) mutable
    {
        if (key_count > 1)
        {
            round_batch.send();
            pool_batch.wait();
        }
        else if (singles++ == 0)
        {
            round_single.send();
            f.waitUntilOnlyTheRoundWorkerIsLeft();
        }
    };
    f.backend->on_pool_thread_request = [&](size_t key_count)
    {
        if (key_count > 1)
        {
            pool_batch.send();
            round_batch.wait();
            return;
        }
        round_single.wait();
        throw DB::Exception(DB::ErrorCodes::READONLY, "intent delete refused");
    };
    DB::Cas::tests::ScopedLogCapture capture("CasGc", "warning");

    const auto result = f.send();
    ASSERT_TRUE(result.failed_position);
    DB::Cas::tests::expectThrowsCodeWithMessage(
        DB::ErrorCodes::READONLY, f.keys[*result.failed_position].str(), [&] { result.rethrowIfFailed(); });
    ASSERT_EQ(result.confirmed_by_position.size(), f.keys.size());
    const auto confirmed = std::ranges::find(result.confirmed_by_position, uint8_t{1});
    ASSERT_NE(confirmed, result.confirmed_by_position.end());
    const size_t confirmed_position = static_cast<size_t>(confirmed - result.confirmed_by_position.begin());
    const std::set<size_t> single_key_requests{*result.failed_position, confirmed_position};
    const std::set<std::set<size_t>> possible_single_key_requests{{0, 1}, {0, 4}, {4, 5}};
    EXPECT_TRUE(possible_single_key_requests.contains(single_key_requests))
        << "failed position " << *result.failed_position << ", confirmed position " << confirmed_position;
    EXPECT_EQ(result.stats.requests, 4u);
    EXPECT_EQ(result.stats.attempts, 4u);
    EXPECT_EQ(result.stats.keys_confirmed, 1u);
    EXPECT_EQ(result.stats.keys_per_chunk, 1u);
    EXPECT_EQ(capture.captured(), "");
}

TEST(CASGcIntentDeletes, AShorterRetrySetsTheSizeForTheNextSend)
{
    IntentDeleteFixture f(8, /*create=*/true, /*limit=*/8);
    FakeClock clock;
    CasRequests requests(f.backend, Fence::open(), clock.nowFn(), clock.sleepFn(), nullptr, kDefaultRequestWindowMs);
    auto op = requests.admit();
    f.backend->before_delete = [](size_t call)
    {
        if (call == 1)
            throw Poco::TimeoutException("the first request timed out before applying");
    };

    const auto first_send = f.gc->sendIntentDeletes(op, f.keys);
    ASSERT_NO_THROW(first_send.rethrowIfFailed());
    EXPECT_EQ(first_send.stats.keys_confirmed, 8u);
    EXPECT_EQ(first_send.stats.size_reductions, 1u);
    EXPECT_EQ(first_send.stats.keys_per_chunk, 2u);
    EXPECT_FALSE(f.anyPresent());
    EXPECT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>{{1, 8}, {2, 2}, {1, 2}, {1, 2}, {1, 2}}));

    f.backend->before_delete = {};
    f.backend->attempts.clear();
    ASSERT_NO_THROW(f.gc->sendIntentDeletes(op, f.keys).rethrowIfFailed());
    EXPECT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>(4, {1, 2})));
}

TEST(CASGcIntentDeletes, SubsequentSendStaysBelowTheStoresTimeoutThreshold)
{
    IntentDeleteFixture f(32, /*create=*/true, /*limit=*/32);
    FakeClock clock;
    CasRequests requests(f.backend, Fence::open(), clock.nowFn(), clock.sleepFn(), nullptr, kDefaultRequestWindowMs);
    auto op = requests.admit();
    f.backend->before_delete = [&](size_t)
    {
        if (f.backend->attempts.back().second > 2)
            throw Poco::TimeoutException("requests above two keys always time out");
    };

    /// The store continues to advertise 32 and to time out above two keys on both sends.
    for (size_t pass = 0; pass < 2; ++pass)
    {
        SCOPED_TRACE(pass);
        f.backend->attempts.clear();
        f.backend->clearJournal();
        const auto result = f.gc->sendIntentDeletes(op, f.keys);
        ASSERT_NO_THROW(result.rethrowIfFailed());
        EXPECT_EQ(result.stats.keys_confirmed, 32u);
        EXPECT_EQ(result.stats.size_reductions, pass == 0 ? 2u : 0u);
        EXPECT_EQ(result.stats.requests, 16u);
        std::vector<std::pair<size_t, size_t>> expected;
        if (pass == 0)
            expected = {{1, 32}, {2, 8}, {3, 2}};
        else
            expected = {{1, 2}};
        expected.insert(expected.end(), 15, {1, 2});
        EXPECT_EQ(result.stats.attempts, expected.size());
        EXPECT_EQ(f.backend->attempts, expected);
        const auto confirmed = f.removeRequests();
        ASSERT_EQ(confirmed.size(), 16u);
        for (size_t i = 0; i < confirmed.size(); ++i)
            EXPECT_EQ(confirmed[i], (std::vector<String>{f.keys[2 * i].str(), f.keys[2 * i + 1].str()}));
        EXPECT_FALSE(f.anyPresent());
    }
}

TEST(CASGcIntentDeletes, ConsecutiveFailuresLowerTheSizeAcrossSends)
{
    IntentDeleteFixture f(1000, /*create=*/false, /*limit=*/1000);
    FakeClock clock;
    CasRequests requests(f.backend, Fence::open(), clock.nowFn(), clock.sleepFn(), nullptr, kDefaultRequestWindowMs);
    auto op = requests.admit();
    const auto blob_chunk_size = f.gc->conditionalDeleteKeysPerChunk();
    f.backend->before_delete = [&](size_t call)
    {
        if (call > 1)
            clock.now += kDefaultRequestWindowMs;
        throw Poco::TimeoutException("no reply");
    };

    const auto first_failure = f.gc->sendIntentDeletes(op, f.keys);
    EXPECT_THROW(first_failure.rethrowIfFailed(), DB::Exception);
    EXPECT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>{{1, 1000}, {2, 250}}));
    EXPECT_EQ(first_failure.stats.requests, 1u);
    EXPECT_EQ(first_failure.stats.attempts, 2u);
    EXPECT_EQ(first_failure.stats.keys_confirmed, 0u);
    EXPECT_EQ(first_failure.stats.keys_per_chunk, 62u);
    EXPECT_EQ(first_failure.stats.keys_ceiling, 62u);
    EXPECT_EQ(first_failure.stats.size_reductions, 2u);
    const auto empty_send = f.gc->sendIntentDeletes(op, {});
    ASSERT_NO_THROW(empty_send.rethrowIfFailed());
    EXPECT_EQ(empty_send.stats, IntentDeleteStats{});
    EXPECT_EQ(f.backend->attempts.size(), 2u);

    const auto second_failure = f.gc->sendIntentDeletes(op, f.keys);
    EXPECT_THROW(second_failure.rethrowIfFailed(), DB::Exception);
    EXPECT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>{{1, 1000}, {2, 250}, {1, 62}}));
    EXPECT_EQ(second_failure.stats.keys_per_chunk, 15u);
    EXPECT_EQ(second_failure.stats.keys_ceiling, 15u);
    EXPECT_EQ(second_failure.stats.size_reductions, 1u);
    EXPECT_EQ(second_failure.stats.attempts, 1u);

    f.backend->before_delete = {};
    f.backend->attempts.clear();
    const auto successful_send = f.gc->sendIntentDeletes(op, f.keys);
    ASSERT_NO_THROW(successful_send.rethrowIfFailed());
    ASSERT_FALSE(f.backend->attempts.empty());
    EXPECT_EQ(f.backend->attempts.front(), (std::pair<size_t, size_t>{1, 15}));
    EXPECT_EQ(successful_send.stats.keys_confirmed, 1000u);
    EXPECT_EQ(successful_send.stats.keys_per_chunk, 15u);
    EXPECT_EQ(successful_send.stats.size_reductions, 0u);
    f.backend->attempts.clear();
    const auto next_send = f.gc->sendIntentDeletes(op, f.keys);
    ASSERT_NO_THROW(next_send.rethrowIfFailed());
    ASSERT_FALSE(f.backend->attempts.empty());
    EXPECT_EQ(f.backend->attempts.front(), (std::pair<size_t, size_t>{1, 15}));
    EXPECT_EQ(next_send.stats.keys_confirmed, 1000u);
    EXPECT_EQ(next_send.stats.keys_ceiling, 15u);
    EXPECT_EQ(f.gc->conditionalDeleteKeysPerChunk(), blob_chunk_size);
}

TEST(CASGcIntentDeletes, RetainedSizeRespectsALowerBackendLimitAndUsesFreshKeys)
{
    IntentDeleteFixture f(8, /*create=*/true, /*limit=*/8);
    FakeClock clock;
    CasRequests requests(f.backend, Fence::open(), clock.nowFn(), clock.sleepFn(), nullptr, kDefaultRequestWindowMs);
    auto op = requests.admit();
    f.backend->before_delete = [&](size_t)
    {
        clock.now += kDefaultRequestWindowMs;
        throw Poco::TimeoutException("no retry");
    };
    const auto timeout = f.gc->sendIntentDeletes(op, f.keys);
    EXPECT_THROW(timeout.rethrowIfFailed(), DB::Exception);
    EXPECT_EQ(timeout.stats.keys_per_chunk, 2u);
    EXPECT_EQ(timeout.stats.size_reductions, 1u);
    f.backend->before_delete = {};
    f.backend->setStorageLimit(1);
    const auto singleton_send = f.gc->sendIntentDeletes(op, {f.keys[6], f.keys[7], f.keys[6]});
    ASSERT_NO_THROW(singleton_send.rethrowIfFailed());
    EXPECT_EQ(f.removeRequests(), (std::vector<std::vector<String>>{{f.keys[6].str()}, {f.keys[7].str()}, {f.keys[6].str()}}));
    EXPECT_EQ(singleton_send.stats.keys_confirmed, 3u);
    EXPECT_EQ(singleton_send.stats.size_reductions, 0u);
    EXPECT_EQ(singleton_send.stats.keys_per_chunk, 1u);
}

TEST(CASGcIntentDeletes, UnsupportedAnswerEndsMultiKeyRequestsForTheWholeWave)
{
    IntentDeleteFixture f(8, /*create=*/true, /*limit=*/4);
    OperationForTest op(*f.backend);
    f.backend->before_delete = [&](size_t)
    {
        if (f.backend->attempts.back().second > 1)
            throw DB::Exception(DB::ErrorCodes::NOT_IMPLEMENTED, "batch delete unsupported");
    };

    const auto result = f.gc->sendIntentDeletes(*op, f.keys);
    ASSERT_NO_THROW(result.rethrowIfFailed());
    std::vector<std::pair<size_t, size_t>> expected{{1, 4}};
    expected.insert(expected.end(), 8, {1, 1});
    EXPECT_EQ(f.backend->attempts, expected);
    EXPECT_GT(f.backend->bulkDeleteKeyLimit(), 1u) << "the store never lowers its limit";
    EXPECT_EQ(result.stats.requests, 9u);
    EXPECT_EQ(result.stats.keys_confirmed, 8u);
    EXPECT_FALSE(f.anyPresent());
}

TEST(CASGcIntentDeletes, SlowRequestsUnderALimitOfOneKeyKeepTheSizeForLaterSends)
{
    IntentDeleteFixture f(8, /*create=*/true, /*limit=*/8);
    OperationForTest op(*f.backend);
    uint64_t now_us = 0;
    f.gc->setDeleteClockForTest([&] { return now_us; });
    f.backend->setStorageLimit(1);
    f.backend->before_delete = [&](size_t) { now_us += f.store->poolConfig().cas_request_budget.attempt_timeout_ms * 1000; };

    const auto slow_send = f.gc->sendIntentDeletes(*op, f.keys);
    ASSERT_NO_THROW(slow_send.rethrowIfFailed());
    EXPECT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>(8, {1, 1})));
    EXPECT_EQ(slow_send.stats.size_reductions, 0u);
    EXPECT_EQ(slow_send.stats.keys_ceiling, 0u);

    f.backend->before_delete = {};
    f.backend->setStorageLimit(8);
    f.backend->attempts.clear();
    ASSERT_NO_THROW(f.gc->sendIntentDeletes(*op, f.keys).rethrowIfFailed());
    EXPECT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>{{1, 8}}));
}

TEST(CASGcIntentDeletes, KeyRepeatedInOneRequestConfirmsEveryPosition)
{
    IntentDeleteFixture f(2, /*create=*/true, /*limit=*/4);
    OperationForTest op(*f.backend);

    const auto result = f.gc->sendIntentDeletes(*op, {f.keys[0], f.keys[1], f.keys[0]});
    ASSERT_NO_THROW(result.rethrowIfFailed());
    EXPECT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>{{1, 3}}));
    EXPECT_EQ(result.confirmed_by_position, (std::vector<uint8_t>{1, 1, 1}));
    EXPECT_EQ(result.stats.keys_confirmed, 3u);
    EXPECT_FALSE(f.anyPresent());
}

TEST(CASGcIntentDeletes, SlowFinalSingletonHoldsTheSizeAcrossSendsUntilRecovery)
{
    for (const uint64_t extra_us : {0, 1})
    {
        IntentDeleteFixture f(1001, /*create=*/false, /*limit=*/1000);
        OperationForTest op(*f.backend);
        const uint64_t half_timeout_us = f.store->poolConfig().cas_request_budget.attempt_timeout_ms * 500;
        uint64_t now_us = 0;
        f.gc->setDeleteClockForTest([&] { return now_us; });
        f.backend->before_delete = [&](size_t call)
        {
            if (call == 2)
                now_us += half_timeout_us + extra_us;
        };
        const auto initial_send = f.gc->sendIntentDeletes(*op, f.keys);
        ASSERT_NO_THROW(initial_send.rethrowIfFailed());
        EXPECT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>{{1, 1000}, {1, 1}}));
        EXPECT_EQ(initial_send.stats.keys_confirmed, 1001u);
        EXPECT_EQ(initial_send.stats.keys_per_chunk, extra_us ? 1u : 1000u);
        EXPECT_EQ(initial_send.stats.keys_ceiling, extra_us ? 1u : 0u);
        EXPECT_EQ(initial_send.stats.size_reductions, extra_us ? 1u : 0u);
        f.backend->before_delete = {};
        f.backend->attempts.clear();
        ASSERT_NO_THROW(f.gc->sendIntentDeletes(*op, {f.keys.begin(), f.keys.begin() + 32}).rethrowIfFailed());
        if (extra_us == 0)
        {
            EXPECT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>{{1, 32}}));
            continue;
        }
        EXPECT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>(32, {1, 1})));

        /// The first 32 answers counted toward the hold. Finish it in another send and
        /// give the controller enough keys for its recovery request in the following send.
        f.backend->attempts.clear();
        const auto hold = f.gc->sendIntentDeletes(*op, {f.keys.begin() + 32, f.keys.begin() + kBlobChunkCeilingHoldMin});
        ASSERT_NO_THROW(hold.rethrowIfFailed());
        EXPECT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>(kBlobChunkCeilingHoldMin - 32, {1, 1})));
        EXPECT_EQ(hold.stats.keys_ceiling, 0u);
        f.backend->attempts.clear();
        const auto recovery = f.gc->sendIntentDeletes(*op, {f.keys.begin(), f.keys.begin() + 1000});
        ASSERT_NO_THROW(recovery.rethrowIfFailed());
        EXPECT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>{{1, 1000}}));
        EXPECT_EQ(recovery.stats.keys_per_chunk, 1000u);
    }
}

TEST(CASGcIntentDeletes, LosingAuthorityDuringBackoffDoesNotPenalizeTheSize)
{
    IntentDeleteFixture f(8, /*create=*/true, /*limit=*/8);
    FakeClock clock;
    bool live = true;
    CasRequests requests(f.backend, Fence::open(), clock.nowFn(), [&](uint64_t) { live = false; }, nullptr, kDefaultRequestWindowMs);
    auto op = requests.admit([&] { return live; });
    f.backend->before_delete = [](size_t) { throw Poco::TimeoutException("before applying"); };

    const auto interrupted_send = f.gc->sendIntentDeletes(op, f.keys);
    EXPECT_THROW(interrupted_send.rethrowIfFailed(), DB::Exception);
    EXPECT_FALSE(live);
    EXPECT_EQ(interrupted_send.stats.attempts, 1u);
    EXPECT_EQ(interrupted_send.stats.keys_confirmed, 0u);
    EXPECT_EQ(interrupted_send.stats.keys_per_chunk, 8u);
    EXPECT_EQ(interrupted_send.stats.size_reductions, 0u);
    const auto rejected_send = f.gc->sendIntentDeletes(op, f.keys);
    EXPECT_THROW(rejected_send.rethrowIfFailed(), DB::Exception);
    EXPECT_EQ(rejected_send.stats.requests, 1u);
    EXPECT_EQ(rejected_send.stats.attempts, 0u);
    EXPECT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>{{1, 8}}));
    EXPECT_TRUE(f.anyPresent());
}

TEST(CASGcIntentDeletes, FallbackAccountsForRetriesAndStopsAtTheFirstUnconfirmedKey)
{
    for (bool refuse_before_backend : {false, true})
    {
        IntentDeleteFixture f(4, /*create=*/true, /*limit=*/4);
        FakeClock clock;
        CasRequests requests(f.backend, Fence::open(), clock.nowFn(), clock.sleepFn(), nullptr, kDefaultRequestWindowMs);
        auto op = requests.admit([&] { return !refuse_before_backend || f.backend->attempts.size() < 4; });
        f.backend->setStoreRejectsBatches(true);
        f.backend->before_delete = [](size_t call)
        {
            if (call == 2)
                throw Poco::TimeoutException("first singleton timed out");
            if (call == 5)
                throw DB::Exception(DB::ErrorCodes::READONLY, "third singleton refused");
        };

        const auto result = f.gc->sendIntentDeletes(op, f.keys);
        EXPECT_THROW(result.rethrowIfFailed(), DB::Exception);
        EXPECT_EQ(result.stats.requests, 4u);
        EXPECT_EQ(result.stats.attempts, refuse_before_backend ? 4u : 5u);
        EXPECT_EQ(result.failed_position, std::optional<size_t>{2});
        EXPECT_EQ(result.stats.keys_confirmed, 2u);
        EXPECT_EQ(result.stats.keys_per_chunk, 1u);
        EXPECT_EQ(result.stats.size_reductions, 0u);
        EXPECT_EQ(f.removeRequests(), (std::vector<std::vector<String>>{{f.keys[0].str()}, {f.keys[1].str()}}));
        OperationForTest check(*f.backend);
        for (size_t i = 0; i < f.keys.size(); ++i)
            EXPECT_EQ((*check).head(f.keys[i].str(), Retry::once()).has_value(), i >= 2);
    }
}

TEST(CASGcIntentDeletes, AShortenedFallbackRechecksTheStorageLimitForTheSuffix)
{
    IntentDeleteFixture f(8, /*create=*/true, /*limit=*/8);
    FakeClock clock;
    CasRequests requests(f.backend, Fence::open(), clock.nowFn(), clock.sleepFn(), nullptr, kDefaultRequestWindowMs);
    auto op = requests.admit();
    f.backend->setStoreRejectsBatches(true);
    f.backend->before_delete = [](size_t call)
    {
        if (call == 1)
            throw Poco::TimeoutException("first batch timed out");
    };
    const auto fallback = f.gc->sendIntentDeletes(op, f.keys);
    ASSERT_NO_THROW(fallback.rethrowIfFailed());
    EXPECT_EQ(fallback.stats.requests, 9u);
    EXPECT_EQ(fallback.stats.attempts, 10u);
    EXPECT_EQ(fallback.stats.keys_confirmed, 8u);
    EXPECT_EQ(fallback.stats.keys_per_chunk, 1u);
    EXPECT_EQ(fallback.stats.size_reductions, 1u);
    EXPECT_FALSE(f.anyPresent());
    const auto requests_sent = f.removeRequests();
    ASSERT_EQ(requests_sent.size(), 8u);
    for (size_t i = 0; i < requests_sent.size(); ++i)
        EXPECT_EQ(requests_sent[i], std::vector<String>{f.keys[i].str()});
    f.backend->before_delete = {};
    f.backend->setBatchDeleteSupported(true);
    f.backend->attempts.clear();
    ASSERT_NO_THROW(f.gc->sendIntentDeletes(op, f.keys).rethrowIfFailed());
    EXPECT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>(4, {1, 2})));
}

TEST(CASGcIntentDeletes, LastBatchCanDisableBulkDeletesBeforeTheSnapshot)
{
    IntentDeleteFixture f(4, /*create=*/true, /*limit=*/4);
    f.backend->setStoreRejectsBatches(true);
    OperationForTest op(*f.backend);
    const auto result = f.gc->sendIntentDeletes(*op, f.keys);
    ASSERT_NO_THROW(result.rethrowIfFailed());
    EXPECT_EQ(result.stats.requests, 5u);
    EXPECT_EQ(result.stats.keys_confirmed, 4u);
    EXPECT_EQ(result.stats.keys_per_chunk, 1u);
    EXPECT_EQ(result.stats.size_reductions, 0u);
    EXPECT_FALSE(f.anyPresent());
}

TEST(CASGcIntentDeletes, RaisingTheBackendLimitAllowsALargerHealthySend)
{
    IntentDeleteFixture f(4, /*create=*/true, /*limit=*/4);
    OperationForTest op(*f.backend);
    f.backend->setStorageLimit(1);
    f.gc = std::make_unique<Gc>(f.store, kGcId);
    ASSERT_NO_THROW(f.gc->sendIntentDeletes(*op, {f.keys[0], f.keys[1]}).rethrowIfFailed());
    ASSERT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>{{1, 1}, {1, 1}}));
    f.backend->setStorageLimit(4);
    f.backend->attempts.clear();
    ASSERT_NO_THROW(f.gc->sendIntentDeletes(*op, f.keys).rethrowIfFailed());
    EXPECT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>{{1, 4}}));
    EXPECT_FALSE(f.anyPresent());
}

TEST(CASGcIntentDeletes, UnsupportedSingletonFallsBackExactlyOnce)
{
    IntentDeleteFixture f(1);
    OperationForTest op(*f.backend);
    f.backend->before_delete = [](size_t) { throw DB::Exception(DB::ErrorCodes::NOT_IMPLEMENTED, "single delete refused"); };
    const auto result = f.gc->sendIntentDeletes(*op, f.keys);
    EXPECT_THROW(result.rethrowIfFailed(), DB::Exception);
    EXPECT_EQ(result.stats.requests, 2u);
    EXPECT_EQ(result.stats.attempts, 2u);
    EXPECT_EQ(result.stats.keys_confirmed, 0u);
    EXPECT_TRUE(f.anyPresent());
}

TEST(CASGcIntentDeletes, StopReasonsBelongToOneRequestEvenWhenTheOperationIsReused)
{
    using Stop = CasOperation::LeadingKeysDeleteReport::Stop;
    IntentDeleteFixture f(8, /*create=*/true, /*limit=*/8);
    FakeClock clock;
    Fence fence = Fence::open();
    auto admission = Fence::Admit::Ok;
    fence.admit = [&](uint64_t, uint64_t) { return admission; };
    CasRequests requests(f.backend, std::move(fence), clock.nowFn(), clock.sleepFn(), nullptr, kDefaultRequestWindowMs);
    auto op = requests.admit();
    CasOperation::LeadingKeysDeleteReport report;
    const auto send = [&](const Retry & policy)
    {
        auto request = f.keys;
        return op.removeLeadingWriteOnceKeys(request, policy, report, [] { return 2; }, [&] { return clock.now.load() * 1000; });
    };

    f.backend->before_delete = [&](size_t)
    {
        clock.now += kDefaultRequestWindowMs;
        throw Poco::TimeoutException("no time for a retry");
    };
    EXPECT_THROW(send(Retry::standard()), DB::Exception);
    EXPECT_EQ(report.stop, Stop::PolicyExhausted);
    EXPECT_TRUE(report.transient_failure);
    EXPECT_EQ(report.attempts, 1u);
    EXPECT_EQ(report.submitted_keys, 8u);
    admission = Fence::Admit::NoBudget;
    EXPECT_THROW(send(Retry::standard()), DB::Exception);
    EXPECT_EQ(report.stop, Stop::NoBudgetLease);
    EXPECT_FALSE(report.transient_failure);
    EXPECT_EQ(report.attempts, 0u);
    EXPECT_EQ(report.submitted_keys, 0u);
    admission = Fence::Admit::LostOrRearmed;
    EXPECT_THROW(send(Retry::standard()), DB::Exception);
    EXPECT_EQ(report.stop, Stop::FenceLost);
    admission = Fence::Admit::Ok;
    EXPECT_THROW(send(Retry::within(0)), DB::Exception);
    EXPECT_EQ(report.stop, Stop::PolicyExhausted);
    EXPECT_FALSE(report.transient_failure);
    EXPECT_EQ(report.attempts, 0u);
    {
        auto owner = OwnerScope::background([] { throw DB::Exception(DB::ErrorCodes::NOT_IMPLEMENTED, "owner stopped"); });
        EXPECT_THROW(send(Retry::standard()), DB::Exception);
        EXPECT_EQ(report.stop, Stop::Cancelled);
        EXPECT_EQ(report.attempts, 0u);
    }
    f.backend->before_delete = [](size_t) { throw std::runtime_error("local failure"); };
    EXPECT_THROW(send(Retry::standard()), std::runtime_error);
    EXPECT_EQ(report.stop, Stop::LocalFailure);
    EXPECT_EQ(report.attempts, 1u);
    EXPECT_EQ(f.backend->attempts.size(), 2u);

    f.backend->before_delete = [](size_t) { throw Poco::TimeoutException("one attempt only"); };
    EXPECT_THROW(send(Retry::once()), Poco::TimeoutException);
    EXPECT_EQ(report.stop, Stop::PolicyExhausted);
    EXPECT_TRUE(report.transient_failure);
    EXPECT_EQ(report.attempts, 1u);
}

TEST(CASGcIntentDeletes, MemoryLimitDoesNotPenalizeTheRequestSize)
{
    IntentDeleteFixture f(4, /*create=*/true, /*limit=*/4);
    OperationForTest op(*f.backend);
    f.backend->before_delete = [](size_t)
    {
        throw DB::Exception(DB::ErrorCodes::MEMORY_LIMIT_EXCEEDED, "local allocation failed");
    };
    const auto result = f.gc->sendIntentDeletes(*op, f.keys);
    try
    {
        result.rethrowIfFailed();
        FAIL() << "the allocation failure must propagate";
    }
    catch (const DB::Exception & e)
    {
        EXPECT_EQ(e.code(), DB::ErrorCodes::MEMORY_LIMIT_EXCEEDED);
    }
    EXPECT_EQ(result.stats.attempts, 1u);
    EXPECT_EQ(result.stats.keys_confirmed, 0u);
    EXPECT_EQ(result.stats.keys_per_chunk, 4u);
    EXPECT_EQ(result.stats.size_reductions, 0u);
}

#if USE_AWS_S3
TEST(CASGcIntentDeletes, FuseAndCredentialRefreshRetryTheSameKeysWithoutSamplingWaits)
{
    using S3Errors = Aws::S3::S3Errors;
    IntentDeleteFixture f(8, /*create=*/true, /*limit=*/8);
    f.backend->setRefreshCredentialsResult(true);
    FakeClock clock;
    uint64_t now_us = 0;
    f.gc->setDeleteClockForTest([&] { return now_us; });
    CasRequests requests(f.backend, Fence::open(), clock.nowFn(), [&](uint64_t) { now_us += 10'000'000; }, nullptr, kDefaultRequestWindowMs);
    auto op = requests.admit();
    f.backend->before_delete = [&](size_t call)
    {
        if (call == 1)
            throw DB::S3Exception("Timeout", S3Errors::NETWORK_CONNECTION);
        if (call == 2)
            throw DB::S3Exception("expired", S3Errors::ACCESS_DENIED, "ExpiredToken");
    };

    const auto result = f.gc->sendIntentDeletes(op, f.keys);
    ASSERT_NO_THROW(result.rethrowIfFailed());
    EXPECT_EQ(f.backend->refreshCredentialsCalls(), 1u);
    EXPECT_GE(now_us, 10'000'000u);
    EXPECT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>{{1, 8}, {2, 8}, {3, 8}}));
    EXPECT_EQ(result.stats.keys_confirmed, 8u);
    EXPECT_EQ(result.stats.size_reductions, 0u);
}

TEST(CASGcIntentDeletes, EntityTooLargeIsARefusalAndDoesNotShrinkTheNextRequest)
{
    IntentDeleteFixture f(8, /*create=*/true, /*limit=*/8);
    OperationForTest op(*f.backend);
    f.backend->before_delete = [](size_t)
    {
        throw DB::S3Exception("refused", Aws::S3::S3Errors::UNKNOWN, "EntityTooLarge");
    };
    const auto refused_send = f.gc->sendIntentDeletes(*op, f.keys);
    EXPECT_THROW(refused_send.rethrowIfFailed(), DB::S3Exception);
    EXPECT_EQ(refused_send.stats.keys_confirmed, 0u);
    EXPECT_EQ(refused_send.stats.keys_ceiling, 0u);
    EXPECT_EQ(refused_send.stats.size_reductions, 0u);
    f.backend->before_delete = {};
    ASSERT_NO_THROW(f.gc->sendIntentDeletes(*op, f.keys).rethrowIfFailed());
    EXPECT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>{{1, 8}, {1, 8}}));
}

TEST(CASGcIntentDeletes, SlowDownShrinksToOneAndRetriesThatKeyWithinTheSameWindow)
{
    IntentDeleteFixture f(2);
    FakeClock clock;
    CasRequests requests(f.backend, Fence::open(), clock.nowFn(), clock.sleepFn(), nullptr, kDefaultRequestWindowMs);
    auto op = requests.admit();
    f.backend->before_delete = [](size_t call)
    {
        if (call <= 2)
            throw DB::S3Exception(Aws::S3::S3Errors::SLOW_DOWN, "SlowDown");
    };
    const auto result = f.gc->sendIntentDeletes(op, f.keys);
    ASSERT_NO_THROW(result.rethrowIfFailed());
    EXPECT_EQ(f.backend->attempts, (std::vector<std::pair<size_t, size_t>>{{1, 2}, {2, 1}, {3, 1}, {1, 1}}));
    EXPECT_EQ(f.removeRequests(), (std::vector<std::vector<String>>{{f.keys[0].str()}, {f.keys[1].str()}}));
    EXPECT_EQ(result.stats.requests, 2u);
    EXPECT_EQ(result.stats.attempts, 4u);
    EXPECT_EQ(result.stats.size_reductions, 1u);
    EXPECT_EQ(result.stats.keys_confirmed, 2u);
}
#endif

TEST(CASGcIntentDeletes, AbsentKeyIsSuccess)
{
    IntentDeleteFixture f(3, /*create=*/ false);
    ASSERT_FALSE(f.anyPresent()) << "positive control: no key exists";
    OperationForTest op(*f.backend);
    ASSERT_NO_THROW(f.gc->sendIntentDeletes(*op, f.keys).rethrowIfFailed());
    EXPECT_EQ(f.removeRequests().size(), 2u) << "the deletes were sent";
}

TEST(CASGcIntentDeletes, RefusedChunkThrowsNamingAKey)
{
    expectChunkFailureNamesItsKey([] { throw Poco::TimeoutException("the response was lost"); });
#if USE_AWS_S3
    expectChunkFailureNamesItsKey([]
    {
        throw DB::S3Exception("simulated denial", Aws::S3::S3Errors::ACCESS_DENIED, "AccessDenied");
    });
#endif
}

TEST(CASGcIntentDeletes, AbsentKeyIsSuccessOneByOne)
{
    IntentDeleteFixture f(3, /*create=*/ false);
    f.backend->setStoreRejectsBatches(true);
    ASSERT_FALSE(f.anyPresent()) << "positive control: no key exists";
    OperationForTest op(*f.backend);
    ASSERT_NO_THROW(f.gc->sendIntentDeletes(*op, f.keys).rethrowIfFailed());
    EXPECT_EQ(f.removeRequests().size(), 3u) << "one delete per key was sent";
}

TEST(CASGcIntentDeletes, OneByOneOnAStoreWithoutBatchDelete)
{
    IntentDeleteFixture f(5);
    f.backend->setStoreRejectsBatches(true);
    OperationForTest op(*f.backend);
    ASSERT_NO_THROW(f.gc->sendIntentDeletes(*op, f.keys).rethrowIfFailed());

    const auto requests = f.removeRequests();
    ASSERT_EQ(requests.size(), 5u);
    for (size_t i = 0; i < requests.size(); ++i)
        EXPECT_EQ(requests[i], std::vector<String>{f.keys[i].str()});
    EXPECT_GT(f.backend->callSizes().size(), requests.size()) << "positive control: a batch was refused first";
    EXPECT_FALSE(f.anyPresent());
}
