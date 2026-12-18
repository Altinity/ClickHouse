#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasRefCatalog.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasHotKeys.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <Common/Exception.h>
#include <Common/ProfileEvents.h>
#include <Common/thread_local_rng.h>
#include <base/defines.h>
#include <fmt/format.h>
#include <algorithm>
#include <exception>
#include <variant>

namespace ProfileEvents
{
    extern const Event CASRefCatalogConflictPause;
}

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

/// The one verdict for an absent mandatory catalog, so the read entry point and the mutation's own
/// `decide` cannot drift apart on what absence means.
[[noreturn]] void throwMandatoryCatalogAbsent(const String & key)
{
    throw Exception(ErrorCodes::CORRUPTED_DATA,
        "Mandatory CAS ref catalog '{}' is absent -- refusing to interpret opaque life "
        "objects as an empty ownership universe",
        key);
}

/// Every non-committed alternative of a catalog write, as the exception its meaning already implies.
/// `Declined` cannot reach here: `create` never declines, and no `decide` in this file returns
/// nothing to write.
[[noreturn]] void throwCatalogWriteFailure(WriteResult result, const String & what)
{
    orThrow(std::move(result), what);
    throw Exception(ErrorCodes::LOGICAL_ERROR, "{}: the write was declined, which this call cannot produce", what);
}

CasRefCatalog::Snapshot readOptionalForBootstrap(CasOperation & op, const Layout & layout,
                                                const Retry & policy = Retry::standard())
{
    const std::optional<Object> got = op.read(layout.refCatalogKey(), policy);
    if (!got)
    {
        RefCatalog empty;
        return CasRefCatalog::Snapshot{
            .catalog = empty, .etag = std::nullopt, .life_index = CatalogLifeIndex(empty)};
    }
    RefCatalog catalog = decodeRefCatalog(got->bytes);
    return CasRefCatalog::Snapshot{
        .catalog = catalog, .etag = got->etag, .life_index = CatalogLifeIndex(catalog)};
}

}

CasRefCatalog::Snapshot CasRefCatalog::read(CasOperation & op, const Layout & layout, const Retry & policy)
{
    Snapshot snapshot = readOptionalForBootstrap(op, layout, policy);
    if (!snapshot.etag)
        throwMandatoryCatalogAbsent(layout.refCatalogKey());
    return snapshot;
}

CasRefCatalog::Snapshot CasRefCatalog::initializeEmptyForNewPool(CasOperation & op, const Layout & layout)
{
    const String key = layout.refCatalogKey();
    RefCatalog empty;
    const String canonical_empty = encodeRefCatalog(empty);
    WriteResult result = op.create(key, canonical_empty, Retry::standard());
    if (const auto * committed = std::get_if<Committed>(&result))
        return Snapshot{.catalog = empty, .etag = committed->etag, .life_index = CatalogLifeIndex(empty)};

    /// A second opener can win after both proved the prefix empty. The refused precondition was
    /// settled by an exact read, so the winner's object is decoded from what that read observed;
    /// a conflict is never a license to continue with an assumed empty catalog or an arbitrary body.
    const auto * conflict = std::get_if<Conflict>(&result);
    if (!conflict)
        throwCatalogWriteFailure(std::move(result), fmt::format("CAS ref catalog '{}' bootstrap create", key));

    const auto * occupant = std::get_if<Object>(&conflict->seen);
    if (!occupant)
        throw Exception(ErrorCodes::CORRUPTED_DATA,
            "CAS ref catalog '{}' disappeared after bootstrap create conflict", key);
    RefCatalog catalog = decodeRefCatalog(occupant->bytes);
    if (!catalog.entries.empty() || occupant->bytes != canonical_empty)
        throw Exception(ErrorCodes::CORRUPTED_DATA,
            "CAS ref catalog '{}' conflicts with bootstrap's required canonical empty catalog", key);
    return Snapshot{.catalog = std::move(catalog), .etag = occupant->etag,
                    .life_index = CatalogLifeIndex(empty)};
}

std::optional<NamespaceLifeId> CasRefCatalog::lifeIfCataloged(
    CasOperation & op, const Layout & layout, const RootNamespace & ns)
{
    const Snapshot snap = read(op, layout);
    for (const CatalogEntry & entry : snap.catalog.entries)
        if (entry.ns.string() == ns.string() && entry.state != NsState::Creating)
            return snap.life_index.resolve(entry.incarnation);
    return std::nullopt;
}

std::vector<NamespaceLifeId> CasRefCatalog::liveUniverse(CasOperation & op, const Layout & layout)
{
    const Snapshot snap = read(op, layout);
    snap.life_index.throwIfAmbiguous("CAS live namespace discovery");
    std::vector<NamespaceLifeId> universe;
    universe.reserve(snap.catalog.entries.size());
    for (const CatalogEntry & entry : snap.catalog.entries)
    {
        if (entry.state == NsState::Creating)
            continue;
        universe.push_back(NamespaceLifeId::fromCatalogEntry(entry.ns, entry.incarnation));
    }
    return universe;
}

namespace
{

/// Thrown from inside a `casUpdate` `mutate` closure to signal a refusal that must STOP the attempt
/// rather than be treated as a refused precondition to retry: `casUpdateImpl` propagates whatever
/// `mutate` throws straight out, uncaught, which is exactly the behavior these three need. Retrying
/// any of them against a freshly re-read catalog would just re-decide against an entry that is, by
/// definition, no longer `observed` -- token-exactness means the FIRST mismatch is final, not a reason
/// to loop. Each is caught by its own exact type right where it is thrown; deriving from
/// `std::exception` is only so the throw itself is well-formed, never so a caller catches these by
/// base class.
struct CatalogFenceMovedMarker : std::exception {};
struct CatalogEntryMismatchMarker : std::exception {};
struct CatalogCreatorStillLiveMarker : std::exception {};

/// Proven absence of the catalog, for a caller that takes it as an answer rather than as corruption.
struct CatalogAbsentMarker : std::exception {};

/// What `decide` threw, which `casUpdateImpl` delivers unchanged: a decision is not a sent write.
struct CatalogDecisionFailure : std::exception
{
    explicit CatalogDecisionFailure(std::exception_ptr error_) : error(std::move(error_)) {}
    std::exception_ptr error;
};

/// Shared body of `casUpdate`/`casAdmitEntry`. `encode` turns a freshly `mutate`d candidate into the
/// bytes to write: the plain path just grammar-checks (`encodeRefCatalog`), the admitting path also
/// runs both admission predicates (`checkCatalogAdmission`) first. A refused precondition re-runs
/// `mutate` against a fresh read, never re-encoding the stale candidate.
RefCatalog casUpdateImpl(
    CasOperation & op, const Layout & layout,
    const std::function<RefCatalog(const RefCatalog &)> & mutate,
    const std::function<String(const RefCatalog &)> & encode,
    const Retry & policy = Retry::standard(), bool absence_is_an_answer = false)
{
    const String key = layout.refCatalogKey();
    const String what = fmt::format("CAS ref catalog '{}' update", key);
    /// The candidate the LAST `decide` produced, which is the one the engine wrote: every earlier one
    /// belongs to an attempt whose precondition was refused.
    std::optional<RefCatalog> written;

    const auto decide = [&](const std::optional<Object> & current) -> std::optional<String>
    {
        try
        {
            /// Absence of the mandatory catalog is corruption, not a fresh bootstrap. Refusing here is
            /// what stops any mutation from replacing every other namespace with a one-update catalog.
            if (!current)
            {
                if (absence_is_an_answer)
                    throw CatalogAbsentMarker{};
                throwMandatoryCatalogAbsent(key);
            }
            const RefCatalog durable = decodeRefCatalog(current->bytes);
            CatalogLifeIndex(durable).throwIfAmbiguous("CAS ref catalog mutation");
            RefCatalog candidate = mutate(durable);
            String bytes = encode(candidate);
            written = std::move(candidate);
            return bytes;
        }
        catch (...)
        {
            throw CatalogDecisionFailure(std::current_exception());
        }
    };

    /// Set once a submission sent a write whose outcome stayed unresolved. That write can still land, so every exit
    /// below but a commit, the typed outcomes, a failed decision and a local fault reports it.
    bool sent_unresolved = false;
    try
    {
        /// One hold at a time per pool on this key, from the pool's last known catalog when the lane holds
        /// one; the lane itself retries a clean loss on that cached catalog at once. The loop is this
        /// function's: a `Conflict` is a lost race against another server (the lane never conflicts with
        /// itself), repaid after `Retry::conflictBackoff` of the run of consecutive clean losses, or after the fault
        /// schedule when the conflict settled a transport fault; the next submission reads after the pause.
        /// Under a single-attempt policy the first `Conflict` is the answer, as the engine's own verb answers
        /// it. Each request binds its own window, so the count of submissions is what ends a loop that keeps
        /// losing; one submission may run `decide` twice on a cached catalog, so `decide` calls are not counted.
        ///
        /// Under `resend_unresolved = false` the engine returns an attempt whose fate is unknown instead of
        /// resending its bytes, and this loop decides again on a fresh read. Attempt numbering continues,
        /// so the next write is not a first attempt with the adaptive timeout again.
        Retry attempt_policy = policy;
        uint32_t settled_faults = 0;
        uint32_t clean_losses = 0;
        for (uint32_t submissions = 1;; ++submissions)
        {
            /// Every submission after the first follows a pause, so it reads rather than start from a body
            /// another holder of this pool remembered during that pause.
            if (submissions > 1)
                throwIfBackgroundStopped();
            WriteResult result = op.hotKeys().submit(key, op, attempt_policy, decide,
                submissions > 1 ? CasHotKeys::Start::Read : CasHotKeys::Start::CacheOrRead,
                submissions < kCasMaxDecisions ? CasHotKeys::OnLoss::SubmitAgain : CasHotKeys::OnLoss::End);
            if (std::holds_alternative<Committed>(result))
                return std::move(*written);

            /// Every other final outcome ends the call here, so the cap below never meets an operation that must end.
            const auto * conflict = std::get_if<Conflict>(&result);
            const auto * gave_up = std::get_if<GaveUp>(&result);
            /// A write decided on a cached body can be refused by a deletion; its settling read already proved it.
            if (absence_is_an_answer && conflict && std::holds_alternative<ProvenAbsent>(conflict->seen))
                throw CatalogAbsentMarker{};
            /// The fence can be lost in two places and both mean the same to a lifecycle caller: inside
            /// `decide`, which throws the marker itself, and between two attempts, where the engine
            /// notices it first and no further `decide` runs. Normalising the second onto the first is
            /// what keeps "the fence moved" a returned outcome rather than an exception.
            if (gave_up && gave_up->why == GaveUp::Why::FenceLost)
                throw CatalogFenceMovedMarker{};

            /// The only two reasons to submit again: another writer won the race, or the policy decides again
            /// after a write whose outcome is unknown.
            const bool lost_race = conflict && !conflict->observed_stop && !policy.single_attempt;
            const bool decide_again_on_unresolved = gave_up && gave_up->why == GaveUp::Why::Unresolved
                && gave_up->sent_any && !policy.resend_unresolved && !policy.single_attempt;
            if (!lost_race && !decide_again_on_unresolved)
                throwCatalogWriteFailure(std::move(result), what);
            sent_unresolved = sent_unresolved || decide_again_on_unresolved;

            if (submissions == kCasMaxDecisions)
            {
                const std::optional<CasOperation::AdmissionLoss> lost = op.lostAdmission();
                if (!lost)
                    throwDidNotConverge(what, kCasMaxDecisions, "submissions");
                if (*lost == CasOperation::AdmissionLoss::Fence)
                    throw CatalogFenceMovedMarker{};
                throwCasWriteRetryLater(fmt::format("{}: gave up at the lease deadline after {} submissions", what, kCasMaxDecisions));
            }
            if (lost_race)
            {
                /// The pause follows the run of consecutive clean losses; a settled fault ends that run.
                if (conflict->any_ambiguous)
                {
                    clean_losses = 0;
                    const uint64_t pause_ms = Retry::backoff(++settled_faults);
                    op.sleepFor(pause_ms);
                }
                else if (const uint64_t pause_ms = Retry::conflictBackoff(++clean_losses); pause_ms > 0)
                {
                    ProfileEvents::incrementNoTrace(ProfileEvents::CASRefCatalogConflictPause);
                    op.sleepFor(pause_ms);
                }
                continue;
            }
            clean_losses = 0;
            attempt_policy.attempts_already_sent += gave_up->attempts_sent;
            std::optional<GaveUp> stopped = op.pauseAfterUnresolvedWrite(Retry::backoff(++settled_faults), *gave_up, policy);
            if (!stopped)
                continue;
            if (stopped->why == GaveUp::Why::FenceLost)
                throw CatalogFenceMovedMarker{};
            throwCatalogWriteFailure(std::move(*stopped), what);
        }
    }
    catch (const CatalogDecisionFailure & failure)
    {
        std::rethrow_exception(failure.error);
    }
    catch (const CatalogFenceMovedMarker &)
    {
        throw;
    }
    catch (const CatalogAbsentMarker &)
    {
        throw;
    }
    catch (...)
    {
        if (!sent_unresolved || isLocalFault(std::current_exception()))
            throw;
        throwCasWriteRetryLater(fmt::format("{}: a sent write's outcome is unresolved; the call ended with: {}", what,
            getCurrentExceptionMessage(/*with_stacktrace=*/false, /*check_embedded_stacktrace=*/false,
                /*with_extra_info=*/false, /*with_version=*/false)));
    }
}

/// `casUpdate`'s own guard, shared with the two lifecycle callers that need to catch the fence marker
/// the public entry point translates away.
std::function<RefCatalog(const RefCatalog &)> identityPreserving(
    const std::function<RefCatalog(const RefCatalog &)> & mutate)
{
    return [&mutate](const RefCatalog & current) -> RefCatalog
    {
        RefCatalog candidate = mutate(current);
        if (candidate.entries.size() != current.entries.size())
            throw Exception(ErrorCodes::LOGICAL_ERROR,
                "CasRefCatalog::casUpdate cannot add or delete catalog entries -- use casAdmitEntry, "
                "deleteCompletedRemovingAtSnapshot, or cancelStalledCreating");
        for (size_t i = 0; i < current.entries.size(); ++i)
        {
            if (candidate.entries[i].ns != current.entries[i].ns
                || candidate.entries[i].incarnation != current.entries[i].incarnation)
                throw Exception(ErrorCodes::LOGICAL_ERROR,
                    "CasRefCatalog::casUpdate cannot replace catalog identity at row {} -- namespace "
                    "and incarnation are immutable outside the narrow admission/deletion APIs",
                    i);
        }
        return candidate;
    };
}

/// Two `thread_local_rng` draws composed into a `UInt128`, the same pattern already used throughout
/// this tree to mint build ids and incarnation tags (`CasPartWriteTxn.cpp`'s `mintU128`,
/// `ContentAddressedTransaction.cpp`'s `incarnation_tag`). Retried on the astronomically unlikely `0`
/// draw: unlike those callers, this value must never be zero (`CatalogEntry::incarnation == 0` is
/// always invalid -- "0 never names a life"), and this is the one mint site in that family with a
/// grammar rule to uphold.
UInt128 mintFreshIncarnation()
{
    UInt128 v = 0;
    while (v == 0)
        v = (static_cast<UInt128>(thread_local_rng()) << 64) | thread_local_rng();
    return v;
}

/// Shared by every function below that needs "the current entry for this namespace, if any" --
/// keeping ONE lookup rather than three independently-written `find_if`s that could drift apart on
/// what counts as a match.
std::vector<CatalogEntry>::const_iterator findEntry(const RefCatalog & catalog, const RootNamespace & ns)
{
    return std::find_if(catalog.entries.begin(), catalog.entries.end(),
        [&](const CatalogEntry & e) { return e.ns.string() == ns.string(); });
}

/// Thrown from `createNamespaceStep1`'s own `mutate` (below) when a FRESH read -- the first one, or
/// any `Conflict` retry's re-read -- already carries an entry for the namespace being admitted. Never
/// thrown by the public `casAdmitEntry`: that function keeps its documented "already-present is a
/// caller bug, let `encodeRefCatalog` abort" contract for its many single-namespace-per-catalog test
/// callers -- it has no production caller at all; `createNamespaceStep1` below duplicates its
/// admission shape rather than calling it, precisely so this recheck can be added without weakening
/// `casAdmitEntry` itself. `createNamespace` alone needs the other answer, because ITS
/// "already present" can be a sibling opener's OWN in-flight step 1 landing between createNamespace's
/// pre-check read and this loop's read -- a race the design already names and resumes through
/// `Superseded`, not a caller bug.
struct CatalogEntryAlreadyPresentMarker : std::exception {};

/// Fires once, synchronously, right before `createNamespaceStep1`'s own first catalog read -- i.e.
/// after `createNamespace`'s pre-check read already observed no entry. Lets a test land a sibling
/// opener's full `createNamespace` call in that exact window, driving the interleaving
/// `CatalogEntryAlreadyPresentMarker` exists to catch instead of relying on real thread scheduling.
/// Empty (no-op) in production, mirroring every other `*_hook_for_test` in this tree.
std::function<void()> create_namespace_step1_pre_read_hook_for_test;

/// Fires once, synchronously, right before `createNamespace`'s own pre-check read -- the window in
/// which a sibling opener of the SAME namespace can complete an entire birth (or begin a removal) that
/// this call's pre-check then observes. Lets a test land that interleaving deterministically instead of
/// relying on real thread scheduling. Empty (no-op) in production, mirroring every other
/// `*_hook_for_test` in this tree.
std::function<void()> create_namespace_pre_check_hook_for_test;

/// Step 1 of `createNamespace`, split out so it can recheck presence on EVERY catalog read this loop
/// performs (the first one, and any `Conflict` retry's re-read), not only the snapshot-in-time read
/// `createNamespace` itself already did before calling in. That single upfront read cannot see a
/// sibling opener's OWN step 1 landing between it and this loop's read; without the recheck here, this
/// loop would blindly insert a second row for the same namespace and let `encodeRefCatalog`'s
/// canonical-order/no-duplicate grammar check abort the process with `LOGICAL_ERROR` for what is, at
/// this call site only, an ordinary race outcome.
///
/// Each decision mints a fresh incarnation, and an attempt whose fate is unknown is decided again
/// rather than resent (`resend_unresolved = false`). The catalog has no revision field: cancelling an
/// added row restores the old bytes and ETag, so a late copy of a resent row could revive a cancelled
/// life. This removes resends only; a late first attempt still relies on the store applying one
/// conditional write at most once. The ETag is restored only when it is content-derived; a minted one
/// never repeats. Returns the row that landed.
CatalogEntry createNamespaceStep1(
    CasOperation & op, const Layout & layout, uint64_t gc_shards, const RootNamespace & ns,
    const CreatorFence & creator, const Retry & policy)
{
    /// Moved into a local before invoking, not called on the global directly: a hook that reassigns
    /// `create_namespace_step1_pre_read_hook_for_test` from inside its own body (a test driving a
    /// one-shot interleaving) would otherwise reassign the very `std::function` object whose `operator()`
    /// is executing it -- undefined behavior, not merely untidy. The local copy is a distinct object the
    /// hook body cannot reach.
    if (create_namespace_step1_pre_read_hook_for_test)
    {
        std::function<void()> hook_to_run;
        std::swap(hook_to_run, create_namespace_step1_pre_read_hook_for_test);
        hook_to_run();
    }

    const auto mutate = [&ns, &creator](const RefCatalog & cur) -> RefCatalog
    {
        if (findEntry(cur, ns) != cur.entries.end())
            throw CatalogEntryAlreadyPresentMarker{};
        const CatalogEntry entry{.ns = ns, .state = NsState::Creating,
                                  .incarnation = mintFreshIncarnation(), .creator = creator};
        RefCatalog next = cur;
        const auto it = std::lower_bound(next.entries.begin(), next.entries.end(), entry,
            [](const CatalogEntry & a, const CatalogEntry & b) { return a.ns.string() < b.ns.string(); });
        next.entries.insert(it, entry);
        return next;
    };
    Retry step1_policy = policy;
    step1_policy.resend_unresolved = false;
    const RefCatalog landed = casUpdateImpl(op, layout, mutate,
        [&ns, gc_shards, &layout](const RefCatalog & c)
        {
            return checkCatalogAdmission(c, gc_shards, layout, ns);
        },
        step1_policy);
    const auto row = findEntry(landed, ns);
    if (row == landed.entries.end())
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "CAS ref catalog '{}': namespace '{}' is absent from the catalog its step 1 write landed",
            layout.refCatalogKey(), ns.string());
    return *row;
}

}

RefCatalog CasRefCatalog::casUpdate(
    CasOperation & op, const Layout & layout, const std::function<RefCatalog(const RefCatalog &)> & mutate)
{
    try
    {
        return casUpdateImpl(
            op, layout, identityPreserving(mutate), [](const RefCatalog & c) { return encodeRefCatalog(c); });
    }
    catch (const CatalogFenceMovedMarker &)
    {
        /// The marker is this file's private signal; a caller outside it gets the exception class every
        /// other admission refusal raises.
        throwCasTransientUnavailable(
            fmt::format("CAS ref catalog '{}' update", layout.refCatalogKey()),
            "mount fence tripped: the update was admitted under an incarnation this node no longer holds");
    }
}

RefCatalog CasRefCatalog::casAdmitEntry(
    CasOperation & op, const Layout & layout, uint64_t gc_shards, const CatalogEntry & entry)
{
    if (entry.state == NsState::Removing)
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "CasRefCatalog::casAdmitEntry cannot admit namespace '{}' directly as Removing -- "
            "removal is an exact transition of an existing Live row",
            entry.ns.string());

    /// The mutation shape is FIXED (insert `entry` at its canonical position) rather than a
    /// caller-supplied lambda -- see the header comment on why that is the point, not an
    /// inconvenience. A namespace that already has an entry is not de-duplicated here: the insert
    /// makes the candidate carry two adjacent equal-ns rows, and `encodeRefCatalog`'s own
    /// canonical-order/no-duplicate check (run inside `checkCatalogAdmission` below) rejects that
    /// shape -- one place owns that rule, not two.
    const auto mutate = [&entry](const RefCatalog & cur) -> RefCatalog
    {
        RefCatalog next = cur;
        const auto it = std::lower_bound(next.entries.begin(), next.entries.end(), entry,
            [](const CatalogEntry & a, const CatalogEntry & b) { return a.ns.string() < b.ns.string(); });
        next.entries.insert(it, entry);
        return next;
    };
    try
    {
        return casUpdateImpl(op, layout, mutate,
            [&entry, gc_shards, &layout](const RefCatalog & c)
            {
                return checkCatalogAdmission(c, gc_shards, layout, entry.ns);
            });
    }
    catch (const CatalogFenceMovedMarker &)
    {
        /// The marker is this file's private signal; a caller outside it gets the exception class every
        /// other admission refusal raises.
        throwCasTransientUnavailable(
            fmt::format("CAS ref catalog '{}' update", layout.refCatalogKey()),
            "mount fence tripped: the update was admitted under an incarnation this node no longer holds");
    }
}

CasRefCatalog::BeginRemovingOutcome CasRefCatalog::beginRemoving(
    CasOperation & op, const Layout & layout, const CatalogEntry & observed,
    uint64_t removal_started_round, const Retry & policy)
{
    if (observed.state != NsState::Live || observed.creator || observed.removal_started_round)
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "CasRefCatalog::beginRemoving: namespace '{}' is not an exact Live entry",
            observed.ns.string());

    const auto mutate = [&](const RefCatalog & cur) -> RefCatalog
    {
        if (!op.admitted())
            throw CatalogFenceMovedMarker{};

        const auto it = findEntry(cur, observed.ns);
        if (it == cur.entries.end() || *it != observed)
            throw CatalogEntryMismatchMarker{};

        RefCatalog next = cur;
        CatalogEntry & entry = next.entries[it - cur.entries.begin()];
        entry.state = NsState::Removing;
        entry.removal_started_round = removal_started_round;
        return next;
    };

    try
    {
        casUpdateImpl(op, layout, mutate, [](const RefCatalog & c) { return encodeRefCatalog(c); }, policy);
    }
    catch (const CatalogFenceMovedMarker &)
    {
        return BeginRemovingOutcome::FencedOut;
    }
    catch (const CatalogEntryMismatchMarker &)
    {
        const Snapshot current = read(op, layout, policy);
        const auto it = findEntry(current.catalog, observed.ns);
        if (it != current.catalog.entries.end()
            && it->incarnation == observed.incarnation
            && it->state == NsState::Removing)
            return BeginRemovingOutcome::AlreadyRemoving;
        return BeginRemovingOutcome::EntryChanged;
    }
    return BeginRemovingOutcome::Transitioned;
}

CasRefCatalog::CompletedRemovingDeleteResult CasRefCatalog::deleteCompletedRemovingAtSnapshot(
    CasOperation & op, const Layout & layout, Snapshot catalog_snapshot,
    const CatalogEntry & observed, const CasFoldSeal & authoritative_parent,
    const std::function<void()> & refresh_authority,
    const std::function<void(const NamespaceLifeId &)> & before_erase,
    const std::function<void(const NamespaceLifeId &)> & erase_acknowledged)
{
    if (observed.state != NsState::Removing || !observed.removal_started_round)
        return {
            .outcome = CompletedRemovingDeleteOutcome::ProofRefused,
            .invalidated_life = std::nullopt,
            .catalog_snapshot = std::nullopt};

    const auto parent_it = authoritative_parent.ref_lives.find(observed.incarnation);
    if (parent_it == authoritative_parent.ref_lives.end()
        || !parent_it->second.cleanup_evidence
        || parent_it->second.coverage.hold)
        return {
            .outcome = CompletedRemovingDeleteOutcome::ProofRefused,
            .invalidated_life = std::nullopt,
            .catalog_snapshot = std::nullopt};

    const NamespaceLifeId old_life
        = NamespaceLifeId::fromCatalogEntry(observed.ns, observed.incarnation);
    const auto resolved_result = [&](CompletedRemovingDeleteOutcome outcome)
    {
        const auto current_it = findEntry(catalog_snapshot.catalog, observed.ns);
        const bool old_life_still_cataloged = current_it != catalog_snapshot.catalog.entries.end()
            && current_it->incarnation == observed.incarnation;
        return CompletedRemovingDeleteResult{
            .outcome = outcome,
            .invalidated_life = old_life_still_cataloged
                ? std::nullopt
                : std::optional<NamespaceLifeId>{old_life},
            .catalog_snapshot = std::move(catalog_snapshot)};
    };

    const Retry policy = Retry::standard();

    bool retirement_announced = false;
    uint32_t clean_losses = 0;
    /// Each request binds its own window, so only the count ends a loop that keeps losing the catalog.
    for (uint32_t attempt = 0; attempt < kCasMaxDecisions; ++attempt)
    {
        /// So the admission consulted below is not one reading taken before the first attempt. A later
        /// attempt refreshes right after its pause, below.
        if (refresh_authority && attempt == 0)
            refresh_authority();

        catalog_snapshot.life_index.throwIfAmbiguous("CAS completed-removal deletion");
        /// A caller-supplied cut without an incarnation cannot state a precondition, and an erase that
        /// fell back to an unconditional write would delete whatever a concurrent writer had put there.
        if (!catalog_snapshot.etag)
            throwMandatoryCatalogAbsent(layout.refCatalogKey());
        const auto observed_it = findEntry(catalog_snapshot.catalog, observed.ns);
        if (observed_it == catalog_snapshot.catalog.entries.end() || *observed_it != observed)
            return resolved_result(CompletedRemovingDeleteOutcome::EntryChanged);

        /// Nothing is attempted without admission, and a refusal here has sent nothing.
        if (!op.admitted())
            return resolved_result(CompletedRemovingDeleteOutcome::FencedOut);

        if (before_erase && !retirement_announced)
        {
            before_erase(old_life);
            retirement_announced = true;
        }

        RefCatalog candidate = catalog_snapshot.catalog;
        candidate.entries.erase(candidate.entries.begin() + (observed_it - catalog_snapshot.catalog.entries.begin()));
        WriteResult erase = op.replace(layout.refCatalogKey(), encodeRefCatalog(candidate),
                                       *catalog_snapshot.etag, policy);
        if (erase_acknowledged && std::holds_alternative<Committed>(erase))
            erase_acknowledged(old_life);

        /// The erase saw its query stop on a failure: no further erase follows it.
        const auto * conflict = std::get_if<Conflict>(&erase);
        const bool erase_again = conflict && !conflict->observed_stop;
        /// Pause before the read: that read is the snapshot the next erase is conditioned on, and a
        /// write landing during a pause taken after it would refuse that erase every time.
        /// A clean refusal is paced by the run of consecutive clean ones, which a refusal that settled a transport
        /// fault ends; that one is paced by the fault schedule. No erase follows the last attempt, so nothing waits for it.
        /// The next attempt's refresh follows the pause and precedes the read, so no request sits between
        /// that read and the erase on it. A stopped background owner makes no next attempt, so it skips it.
        if (erase_again && attempt + 1 < kCasMaxDecisions)
        {
            if (conflict->any_ambiguous)
            {
                clean_losses = 0;
                op.sleepFor(Retry::backoff(attempt + 1));
            }
            else if (const uint64_t pause_ms = Retry::conflictBackoff(++clean_losses); pause_ms > 0)
                op.sleepFor(pause_ms);
            if (refresh_authority && !backgroundStopRequested())
                refresh_authority();
        }

        /// An operation whose admission is gone cannot issue the resolution read either, so the call
        /// ends HERE and reports the cut it was given rather than a fresh one. There is nothing further
        /// this actor may learn, and nothing further it may do.
        if (!op.admitted())
            return resolved_result(CompletedRemovingDeleteOutcome::FencedOut);

        /// The response to a conditional erase is not authority for what became durable. Resolve every
        /// attempted erase through one complete catalog read. This snapshot is also the next
        /// retry/selection cut, so no second read separates them.
        try
        {
            /// Owed to the attempted erase: a landed erase must be observed.
            const auto owed = OwnerScope::owed();
            catalog_snapshot = read(op, layout, policy);
        }
        catch (...)
        {
            /// The erase may still land, so a stopped owner's failed read keeps its "outcome unknown" exit. A local
            /// fault says nothing about the erase and propagates unchanged.
            const auto * gave_up = std::get_if<GaveUp>(&erase);
            if (gave_up && gave_up->why == GaveUp::Why::Unresolved && gave_up->sent_any && ownerStopRequested()
                && !isLocalFault(std::current_exception()))
                throwCatalogWriteFailure(std::move(erase), fmt::format(
                    "CAS ref catalog erase for namespace '{}'", observed.ns.string()));
            throw;
        }

        const auto current_it = findEntry(catalog_snapshot.catalog, observed.ns);
        const bool old_life_still_cataloged = current_it != catalog_snapshot.catalog.entries.end()
            && current_it->incarnation == observed.incarnation;
        if (!old_life_still_cataloged)
            return resolved_result(current_it == catalog_snapshot.catalog.entries.end()
                ? CompletedRemovingDeleteOutcome::Deleted
                : CompletedRemovingDeleteOutcome::EntryChanged);

        /// The row survived the attempt. Only a refused precondition may be tried again against the
        /// mandatory resolution snapshot above; every other alternative is terminal for this call, and
        /// a commit the resolution read contradicts is reported rather than believed.
        if (!erase_again)
        {
            if (std::holds_alternative<Committed>(erase))
                throwCasWriteRetryLater(fmt::format(
                    "CAS ref catalog erase for namespace '{}' reported committed, but a complete resolution read "
                    "still observed incarnation {}",
                    observed.ns.string(), u128ToHex(observed.incarnation)));
            throwCatalogWriteFailure(std::move(erase), fmt::format(
                "CAS ref catalog erase for namespace '{}'", observed.ns.string()));
        }
        throwIfBackgroundStopped();
    }

    throwDidNotConverge(fmt::format("CAS ref catalog erase for namespace '{}'", observed.ns.string()), kCasMaxDecisions, "attempts");
}

CasRefCatalog::StalledCreatingCancelOutcome CasRefCatalog::cancelStalledCreating(
    CasOperation & op, const Layout & layout, const CatalogEntry & observed,
    const std::function<bool(const CreatorFence &)> & is_creator_fence_terminal,
    const std::function<void(const Retry &)> & refresh_authority, const Retry & policy, bool * catalog_absent)
{
    if (observed.state != NsState::Creating || !observed.creator)
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "CasRefCatalog::cancelStalledCreating: namespace '{}' is not a Creating entry with a "
            "creator fence",
            observed.ns.string());

    const auto mutate = [&](const RefCatalog & cur) -> RefCatalog
    {
        /// Inside the lane: a leader deposed while it queued must not write on a reading taken before.
        refresh_authority(policy);
        if (!op.admitted())
            throw CatalogFenceMovedMarker{};

        const auto it = findEntry(cur, observed.ns);
        if (it == cur.entries.end() || *it != observed)
            throw CatalogEntryMismatchMarker{};
        if (!is_creator_fence_terminal(*observed.creator))
            throw CatalogCreatorStillLiveMarker{};

        RefCatalog next = cur;
        next.entries.erase(next.entries.begin() + (it - cur.entries.begin()));
        return next;
    };

    /// A resend after the lease is lost is harmless: it lands only on the unchanged catalog, so on this same, still
    /// unfinished life.
    try
    {
        casUpdateImpl(op, layout, mutate, [](const RefCatalog & c) { return encodeRefCatalog(c); }, policy,
                      /*absence_is_an_answer=*/catalog_absent != nullptr);
    }
    catch (const CatalogAbsentMarker &)
    {
        *catalog_absent = true;
        return StalledCreatingCancelOutcome::EntryChanged;
    }
    catch (const CatalogFenceMovedMarker &) { return StalledCreatingCancelOutcome::FencedOut; }
    catch (const CatalogEntryMismatchMarker &) { return StalledCreatingCancelOutcome::EntryChanged; }
    catch (const CatalogCreatorStillLiveMarker &) { return StalledCreatingCancelOutcome::CreatorFenceStillLive; }
    return StalledCreatingCancelOutcome::Cancelled;
}

CasRefCatalog::NamespaceCreationOutcome CasRefCatalog::completeCreation(
    CasOperation & op, const Layout & layout, const CatalogEntry & observed, const Retry & policy)
{
    if (observed.state != NsState::Creating || !observed.creator)
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "CasRefCatalog::completeCreation: namespace '{}' is not a Creating entry with a creator "
            "fence -- steps 2/3 only ever run over one of those", observed.ns.string());

    /// Step 2: the only writer that creates `_ckpt`, and so the one that sets `life_epoch`. A resumed
    /// creation meets the body an earlier attempt created and keeps its `life_epoch`. `FencedOut` ends
    /// the attempt without step 3 and leaves the entry `Creating` for whichever actor reconciles it next.
    if (!ckptPublicationDurable(createCkptAtCreation(op, layout,
            NamespaceLifeId::fromCatalogEntry(observed.ns, observed.incarnation), observed.creator->writer_epoch, policy)))
        return NamespaceCreationOutcome::FencedOut;

    /// Step 3. `mutate` is the fence re-check point `casUpdate`'s header doc names -- checked FIRST,
    /// after the read and before the CAS on every attempt, so a
    /// caller stale on BOTH axes between step 2 and here is reported `FencedOut`, never `Superseded`
    /// (both are truthful refusals of a CAS that was never sent; this is only which one speaks first).
    const auto mutate = [&](const RefCatalog & cur) -> RefCatalog
    {
        /// Typed, not propagated: the caller asked "did this land", and "the fence moved, so nothing
        /// was sent" is an answer, not a failure of the operation.
        if (!op.admitted())
            throw CatalogFenceMovedMarker{};

        const auto it = findEntry(cur, observed.ns);
        if (it == cur.entries.end() || *it != observed)
            throw CatalogEntryMismatchMarker{};

        RefCatalog next = cur;
        next.entries[static_cast<size_t>(it - cur.entries.begin())].state = NsState::Live;
        next.entries[static_cast<size_t>(it - cur.entries.begin())].creator = std::nullopt;
        return next;
    };

    try
    {
        casUpdateImpl(op, layout, identityPreserving(mutate),
                      [](const RefCatalog & c) { return encodeRefCatalog(c); }, policy);
    }
    catch (const CatalogFenceMovedMarker &) { return NamespaceCreationOutcome::FencedOut; }
    catch (const CatalogEntryMismatchMarker &) { return NamespaceCreationOutcome::Superseded; }
    return NamespaceCreationOutcome::Live;
}

CasRefCatalog::NamespaceCreationOutcome CasRefCatalog::createNamespace(
    CasOperation & op, const Layout & layout, uint64_t gc_shards,
    const RootNamespace & ns, const CreatorFence & creator, const Retry & policy)
{
    /// Read-first: a namespace that already
    /// carries an entry is THIS function's job to notice and report `Superseded` for, not
    /// `casAdmitEntry`'s duplicate-namespace grammar refusal (which would report a `LOGICAL_ERROR` about
    /// canonical order -- true, but useless to a caller whose create merely lost a race). A concurrent
    /// insert of the SAME namespace between this read and step 1 is still caught -- `casAdmitEntry`'s
    /// own grammar check is the backstop, not the only check.
    if (create_namespace_pre_check_hook_for_test)
    {
        std::function<void()> hook_to_run;
        std::swap(hook_to_run, create_namespace_pre_check_hook_for_test);
        hook_to_run();
    }
    const Snapshot snap = read(op, layout, policy);
    const auto existing = findEntry(snap.catalog, ns);
    if (existing != snap.catalog.entries.end())
    {
        /// This read is a snapshot taken AFTER the caller's own "no entry" read (`resolveNamespaceLife`'s
        /// loop, or any other dispatcher that only reaches `createNamespace` once it has seen nothing to
        /// adopt). A sibling opener of the SAME namespace -- concurrent threads of one server: parallel
        /// background movers, inserts, or per-part `FREEZE` -- can land anywhere in its own three-step
        /// sequence in the gap between those two reads, so EVERY state observed here is a race outcome,
        /// never a caller bug: `Creating` (a sibling landed step 1 only), `Live` (a sibling completed all
        /// three steps and already won birth), and `Removing` (a concurrent drop) are all reported
        /// `Superseded`, sending the loser back through its own resume loop rather than aborting the
        /// server for an outcome the design already names and handles. There the loop's fresh re-read
        /// tells the loser what actually happened: `Live` is adopted directly, `Removing` is refused by
        /// the loop's own `Removing` branch, and a still-`Creating` entry resumes through
        /// `reconcileStaleCreator` + `completeCreation` (or, if it is this caller's own fence, straight
        /// through `completeCreation`).
        return NamespaceCreationOutcome::Superseded;
    }

    /// The read above is a snapshot in time, not a lock: a sibling opener of the SAME namespace that
    /// also observed "no entry" can land its own step 1 between that read and this one. `casAdmitEntry`
    /// itself cannot be the backstop for that shape -- it retries its own `Conflict`s by blindly
    /// re-inserting `entry` into whatever it freshly reads, and a duplicate-namespace insert reaches
    /// `encodeRefCatalog`'s grammar check as an unconditional `LOGICAL_ERROR` abort. `createNamespaceStep1`
    /// is the same admission, but rechecks presence on every read this loop performs (not just the one
    /// above) and reports the race as `Superseded` instead.
    CatalogEntry entry;
    try
    {
        entry = createNamespaceStep1(op, layout, gc_shards, ns, creator, policy);   /// step 1
    }
    catch (const CatalogEntryAlreadyPresentMarker &)
    {
        return NamespaceCreationOutcome::Superseded;
    }
    catch (const CatalogFenceMovedMarker &)
    {
        /// The creator's own admission moved while step 1 waited its turn or wrote: an answer, not a
        /// failure, and the same one the two later steps already give.
        return NamespaceCreationOutcome::FencedOut;
    }
    return completeCreation(op, layout, entry, policy);
}

void CasRefCatalog::setCreateNamespaceStep1PreReadHookForTest(std::function<void()> hook)
{
    create_namespace_step1_pre_read_hook_for_test = std::move(hook);
}

void CasRefCatalog::setCreateNamespacePreCheckHookForTest(std::function<void()> hook)
{
    create_namespace_pre_check_hook_for_test = std::move(hook);
}

CasRefCatalog::ReconcileCreatorOutcome CasRefCatalog::reconcileStaleCreator(
    CasOperation & op, const Layout & layout, const CatalogEntry & observed, const CreatorFence & new_creator,
    const std::function<bool(const CreatorFence &)> & is_creator_fence_terminal, const Retry & policy)
{
    if (observed.state != NsState::Creating || !observed.creator)
        throw Exception(ErrorCodes::LOGICAL_ERROR,
            "CasRefCatalog::reconcileStaleCreator: namespace '{}' is not a Creating entry with a "
            "creator fence -- nothing to reconcile", observed.ns.string());

    /// The admission check comes FIRST, on every fresh read this retries -- the same placement
    /// `completeCreation` uses for exactly the same reason (see that function's own doc).
    /// Entry-exactness (the catalog's own entry, by full value) comes next: it is the cheaper, purely
    /// local comparison, and a mismatch here means the question "is the OLD creator's fence terminal" is
    /// moot -- `observed` no longer describes anything live to reconcile.
    const auto mutate = [&](const RefCatalog & cur) -> RefCatalog
    {
        /// Typed, not propagated: the caller asked "did this land", and "the fence moved, so nothing
        /// was sent" is an answer, not a failure of the operation.
        if (!op.admitted())
            throw CatalogFenceMovedMarker{};

        const auto it = findEntry(cur, observed.ns);
        if (it == cur.entries.end() || *it != observed)
            throw CatalogEntryMismatchMarker{};
        if (!is_creator_fence_terminal(*observed.creator))
            throw CatalogCreatorStillLiveMarker{};

        RefCatalog next = cur;
        next.entries[static_cast<size_t>(it - cur.entries.begin())].creator = new_creator;
        return next;
    };

    try
    {
        casUpdateImpl(op, layout, identityPreserving(mutate),
                      [](const RefCatalog & c) { return encodeRefCatalog(c); }, policy);
    }
    catch (const CatalogFenceMovedMarker &) { return ReconcileCreatorOutcome::FencedOut; }
    catch (const CatalogEntryMismatchMarker &) { return ReconcileCreatorOutcome::EntryChanged; }
    catch (const CatalogCreatorStillLiveMarker &) { return ReconcileCreatorOutcome::CreatorFenceStillLive; }
    return ReconcileCreatorOutcome::Reconciled;
}

void CasRefCatalog::checkPublicationAdmittedOrThrow(const RefCatalog & catalog, const RootNamespace & ns)
{
    const auto it = findEntry(catalog, ns);
    if (it != catalog.entries.end() && it->state == NsState::Creating)
        throwCasWriteRetryLater(fmt::format(
            "CAS ref catalog: namespace '{}' is still Creating -- no ref writes are admitted until "
            "its creation completes or is reconciled away", ns.string()));
}

}
