#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasEvent.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasServerRootFormats.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRefCatalogFormat.h>
#include <Disks/DiskObjectStorage/ObjectStorages/IObjectStorage.h>
#include <Common/Exception.h>
#include <Common/Logger.h>
#include <base/types.h>
#include <base/extended_types.h>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

namespace DB
{
namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int ABORTED;
}
}

namespace DB::Cas
{

enum class MountLeaseRenewerState : uint8_t
{
    New,
    Active,
    RenewalTerminal,
    Released,
};

enum class MountRenewOutcome : uint8_t
{
    Committed,
    NotAttempted,
    Terminal,
};

struct MountRenewResult
{
    MountRenewOutcome outcome = MountRenewOutcome::Terminal;
    uint64_t attempt_start_boot_ms = 0;
    /// Physical attempts this renewal sent, for every terminal ending the engine can count: a commit,
    /// a give-up, a conflict, or a store refusal.
    uint32_t attempts_sent = 0;
    bool resolved_by_read = false;
    bool sent_any = false;
    /// Which bound ended a renewal that ran out of time; unset for every other ending, including a
    /// committed one -- no deadline ended it, so naming one would invent a fact.
    std::optional<GaveUp::Source> deadline_source;
    std::exception_ptr failure;
};

struct MountRenewOperationEnvironment
{
    std::function<uint64_t()> boot_ms;
    /// Facts the mount fence cannot see (park requested, pool no longer live, shutdown). FALSE ends
    /// the renewal exactly as a lost fence does; the engine does not need to know which refused.
    std::function<bool()> live;
    /// Read once the write has given up. A renewal refused before its first attempt is reported as
    /// `NotAttempted` rather than terminal when this node has been asked to stop by then.
    std::function<bool()> cancelled;
    RequestObserver requests;
    /// The background renewal's wait after the store refused a request: the store said it cannot serve
    /// it, and each engine call may refresh the credentials once, so a pace of one spacing would hammer
    /// the store and refresh every second.
    uint64_t refusal_pause_ms = 0;
};

/// Validate a `server_root_id` — the explicit, configured identity of the content-addressed layout
/// subtree a server owns. It composes into object keys (`gc/server-roots/<srid>/...`, `roots/<srid>/...`)
/// as ONE path component: non-empty, at most 255 bytes, no '/', not '.' or '..', not the reserved
/// "_files" / "_manifests". A '/' is refused even for an id that already owns its owner object, because
/// decommission and the staging sweep select a member's objects by key prefix.
/// Throws `ErrorCodes::BAD_ARGUMENTS` on any violation. Fail closed — there is no sanitizing fallback.
inline void validateServerRootId(const String & id)
{
    if (id.empty())
        throw DB::Exception(DB::ErrorCodes::BAD_ARGUMENTS, "server_root_id must be non-empty");

    if (id.size() > 255)
        throw DB::Exception(DB::ErrorCodes::BAD_ARGUMENTS,
            "server_root_id '{}' is too long ({} > 255 bytes)", id, id.size());

    if (id.find('/') != String::npos)
        throw DB::Exception(DB::ErrorCodes::BAD_ARGUMENTS,
            "server_root_id '{}' contains '/'. A decommission selects a member's objects by key prefix, so a "
            "member 'a/b' would be drained by a decommission of 'a'. Recreate the server that uses this id under a new "
            "<cas_server_root_id> without '/'; the objects of the old id stay in the pool and are not visible "
            "under the new id",
            id);
    if (id == "." || id == "..")
        throw DB::Exception(DB::ErrorCodes::BAD_ARGUMENTS,
            "server_root_id '{}' uses a relative segment ('.' or '..')", id);
    if (id == "_files")
        throw DB::Exception(DB::ErrorCodes::BAD_ARGUMENTS,
            "server_root_id '{}' uses the reserved segment '_files'", id);
    if (id == "_manifests")
        throw DB::Exception(DB::ErrorCodes::BAD_ARGUMENTS,
            "server_root_id '{}' uses the reserved segment '_manifests'", id);
}

/// The per-server-root control objects (owner, epoch, and mount lease) and their text codecs are kept
/// in `Formats/CasServerRootFormats`. This header includes those definitions so the protocol logic
/// below can use `OwnerObject`, `ServerEpoch`, `MountLease`, and their `encode`/`decode` functions
/// without duplicating the wire-format implementation.

class Layout;

/// Mount-safety claim logic. These are the identity and epoch-allocation steps a server
/// runs at startup over its `server_root_id` subtree, BEFORE any ordinary data write. They fail
/// closed (`ErrorCodes::CORRUPTED_DATA`); there is no re-mint or silent-recreate fallback.

/// True iff the successfully decoded catalog names no current life owned by `server_root_id`, and
/// exact-component probes find neither `cas/manifests/<srid>/` nor `roots/<srid>/` work. Opaque
/// `cas/ns/` debris alone does not identify a logical owner.
bool serverRootSubtreeEmpty(
    CasOperation & op, const Layout & l, const String & srid, const RefCatalog & catalog_observation);

/// The first part of a server root's subtree that is not empty, checked in this order.
enum class ServerRootLeftover
{
    None,
    CatalogRows,
    Manifests,
    RootsObjects,
};

ServerRootLeftover serverRootLeftover(
    CasOperation & op, const Layout & l, const String & srid, const RefCatalog & catalog_observation);

/// Supplied by the pool layer so the low-level server-root protocol always observes the mandatory
/// catalog. Every absent-control retry obtains a fresh, successfully decoded observation.
using ObserveRefCatalog = std::function<RefCatalog()>;

/// Read the owner anchor (`gc/server-roots/<srid>/owner`) WITHOUT claiming or validating identity —
/// a plain GET+decode. nullopt = anchor absent. Pool-member decommission uses this to read the
/// victim UUID before mounting writable; `claimOwnerOrThrow` below is the identity-claiming
/// counterpart used by normal opens and reuses this GET+decode path.
std::optional<UInt128> readOwnerUuid(CasOperation & op, const Layout & l, const String & server_root_id);

enum class RetiredOwnerPolicy : uint8_t
{
    Refuse,                  /// a remount, and every check after the owner claim, never accept a tombstoned owner
    AcceptForDecommission,   /// the decommission admin impersonates a retired victim to drain or rerun
    RejoinIfVerified,        /// a server start takes over a verified, drained retirement as an empty member
};

/// Claim or validate the owner anchor that binds `srid` to a server uuid, and return the owner life.
///   - present, equal `our_uuid`, not tombstoned → the stored life;
///   - present and tombstoned, under `RejoinIfVerified` (a server start), any non-zero uuid → rejoin as an
///     empty member: the owner becomes `{our_uuid, owner_life + 1}` and that life is returned. Refused with
///     `CORRUPTED_DATA` (zero uuid, `epoch` or `mount` missing, retirement not verified) or `ABORTED` (slot held,
///     data of the old life left, owner or slot changing on every decision);
///   - present, equal `our_uuid`, tombstoned → `CORRUPTED_DATA` under `Refuse`; the stored life under
///     `AcceptForDecommission`;
///   - present, different uuid, outside a rejoin → `CORRUPTED_DATA` (foreign owner), tombstoned or not;
///   - absent, subtree provably empty → create `{our_uuid, owner_life = 1}` and return 1;
///   - absent, subtree non-empty → `CORRUPTED_DATA` (identity lost over data).
/// The returned life is 0 for a body written before the field existed.
/// The owner object is never deleted; a rejoin is the one supported change of its uuid.
/// `sink` receives one `MountClaim` event per rejoin write.
uint64_t claimOwnerOrThrow(
    CasOperation & op, const Layout & l, const String & srid, UInt128 our_uuid,
    const ObserveRefCatalog & observe_catalog, RetiredOwnerPolicy retired_policy = RetiredOwnerPolicy::Refuse,
    const CasEventSink & sink = {});

/// Why a self-remount can never resume under `(our_uuid, recorded_life)`: the owner belongs to another server, is
/// retired, or is at another life. Empty when the owner allows it or is absent; the claim decides the absent case.
/// A tombstone written by 26.6.4 drops `owner_life` and reads as life 0, so the retirement is checked on its own.
String remountOwnerRefusal(CasOperation & op, const Layout & l, const String & srid, UInt128 our_uuid, uint64_t recorded_life);

/// What a claimer requires of the owner: after its body is in the slot and before it installs the renewer,
/// and, for a foreign terminal body, before the reclaim write.
struct OwnerExpectation
{
    UInt128 server_uuid;
    uint64_t owner_life;
    RetiredOwnerPolicy retired;
};

/// One `GET owner` after `claimMount` returned `Claimed`. Throws `CORRUPTED_DATA` unless the owner is exactly
/// `(expected.server_uuid, expected.owner_life)` and, under `Refuse`, not retired. Before throwing it rewrites
/// the claimer's own `(uuid, our_epoch)` body `gc_fenced`, so a successor need not wait the lease out; a
/// failed fence write is logged and the refusal is still thrown.
void recheckOwnerAfterClaim(
    CasOperation & op, const Layout & l, const String & srid, const OwnerExpectation & expected,
    uint64_t our_epoch, const CasEventSink & sink = {});

/// Allocate the next durable-monotone `writer_epoch` by CAS-bumping the sticky `epoch` object
/// (`ServerEpoch{next_writer_epoch, allocation_nonce}`), returning the value the caller adopts as its writer_epoch.
///   - `epoch` absent AND the subtree is non-empty → throw `CORRUPTED_DATA` (missing epoch over
///     data is a reset hazard);
///   - `epoch` absent AND the subtree is empty → the absent-epoch branch is a LIFECYCLE decision,
///     so it uses `probeSentinelRaw`'s authoritative outcomes, never plain `get`-absence (which
///     flattens transport faults into "not found"), to decide whether the mount object is really
///     gone:
///       - `KeyAbsent` → authoritative absence, mint epoch 1 (fresh-root bootstrap);
///       - `Present` → throw `CORRUPTED_DATA` (durable epoch state was lost while a mount is live or
///         recently live; refusing to re-mint epoch 1 is how a same-(uuid, epoch) twin is avoided. If no
///         server uses this root, start with a new server_root_id; a decommission never recreates a counter);
///       - anything else (`ContainerAbsent`/`AccessDenied`/`Indeterminate`) → throw
///         `CORRUPTED_DATA` (absence was never proven; fail closed);
///   - otherwise read `next = current.next_writer_epoch`, write `{next + 1}` against the observed
///     incarnation, re-deciding on conflict, and return `next`.
/// Every decision writes a fresh `allocation_nonce`, so an unclear write counts as ours only when the
/// stored bytes are exactly ours; a same-uuid twin bumping to the same value is a conflict.
uint64_t allocateWriterEpoch(CasOperation & op, const Layout & l, const String & srid,
                             const ObserveRefCatalog & observe_catalog);

/// Which certificate of death, or the operator's explicit unsafe authorization, justified a
/// older-epoch mount reclaim (`Fenced` and `Clean` also cover another uuid's terminal body). `None` when no
/// reclaim of that kind happened (a fresh claim, `LiveDoubleStart`, `ForeignOwner`, `FencedSelf`).
enum class MountPriorState
{
    None,
    Clean,             /// the predecessor's own graceful farewell (`min_active_build_sequence == UINT64_MAX`)
    Fenced,            /// the GC leader's own (already threshold-gated) fence-out (`gc_fenced`)
    UncleanObserved,   /// OUR observation watched the incarnation hold stable for the full threshold
    UncleanUnsafe,     /// the operator's explicit `cas_unsafe_remount_no_delay` authorization carried the slot's exact token
};

/// Startup decision for the mount lease (`gc/server-roots/<srid>/mount`), run AFTER the owner gate
/// (so `our_uuid` is the established owner). The lease is LIVENESS, not identity — the owner object
/// already settled who may write; the lease settles whether a live incarnation currently holds the
/// slot. Decision over `get(mountKey)`:
///   - absent → write our body via `create` → `Claimed`;
///   - same `server_uuid` and a NEWER `writer_epoch` than `our_epoch` → throw `ABORTED`, no write: an
///     older allocation never replaces a newer incarnation, whatever certifies its end;
///   - same `server_uuid` AND same `writer_epoch` → another process was allocated our epoch; never
///     refreshed:
///       - `gc_fenced` → terminal for THIS (uuid, epoch) → `FencedSelf` (no write);
///       - otherwise → `LiveDoubleStart` (no write);
///   - same `server_uuid`, OLDER `writer_epoch` → reclaimed ONLY on a certificate of death, or the
///     operator's explicit unsafe authorization, that
///     needs no fresh wall-clock trust (see
///     `claimMountAwaitingExpiry` below for how a plain "looks expired" reading is turned into one):
///       - `gc_fenced` (the GC leader already, itself, threshold-gated this incarnation dead; a fence
///         costs an epoch, so its renewer can never renew again) → reclaim, `prior = Fenced`;
///       - the clean marker (`min_active_build_sequence == UINT64_MAX`, the predecessor's own graceful farewell) →
///         reclaim, `prior = Clean`;
///       - `proven_dead_incarnation` matches the CURRENTLY OBSERVED incarnation (the caller itself
///         watched that exact incarnation hold stable for the full observation threshold) → reclaim, `prior =
///         UncleanObserved`;
///       - `unsafe_reclaim_authorization` matches the CURRENTLY OBSERVED incarnation (the operator's
///         explicit `cas_unsafe_remount_no_delay` authorization, carrying the exact token read, with NO
///         observation at all) → reclaim, `prior = UncleanUnsafe`;
///       - none of the above → `LiveDoubleStart` (do NOT write). In particular `expires_at_ms <=
///         now_ms` ALONE is never sufficient — comparing a predecessor's stamp against OUR wall clock
///         is unsafe because a clock-skewed or merely late-observing
///         caller must never conclude death from a bare timestamp read);
///   - different `server_uuid` → `ForeignOwner`, no write, unless the body is terminal (`gc_fenced` or the
///     clean marker), its `writer_epoch` is below `our_epoch`, and a fresh owner read matches
///     `foreign_reclaim_owner`: then it is reclaimed like an older epoch of our own (`prior = Fenced` or
///     `Clean`). A rejoin under a new uuid leaves such a body.
struct MountClaimResult
{
    /// Plain (unscoped) enum: callers compare with `MountClaimResult::Claimed` directly.
    enum Kind
    {
        Claimed,
        LiveDoubleStart,
        ForeignOwner,
        /// Same (uuid, epoch) as ours, but the body is `gc_fenced`: terminal for THIS epoch — a fence
        /// costs an epoch. The caller must re-open with a fresh `writer_epoch`; refreshing or adopting
        /// a fenced body in place is never correct.
        FencedSelf,
    };
    Kind kind = ForeignOwner;
    /// The lease this result is ABOUT. For `Claimed` it is the body this server installed; for
    /// `ForeignOwner`, `FencedSelf` and `LiveDoubleStart` it is the body that was observed at the key,
    /// which is what `mountDoubleStartMessage` renders as the existing mount. EMPTY exactly when a
    /// raced write's conflict settled to no observation at all -- nobody was seen, so no operator
    /// message may name a holder, and the lease this server merely PROPOSED is not one. An optional
    /// rather than the proposal, because a caller cannot check a convention it cannot see.
    std::optional<MountLease> body;
    /// Which certificate of death, or the operator's explicit unsafe authorization, justified a
    /// same-uuid, older-epoch `Claimed` reclaim (`None` for
    /// every other `Kind`, and for the absent-slot `Claimed` case).
    MountPriorState prior = MountPriorState::None;
    /// The incarnation of the body this result observed, for
    /// `LiveDoubleStart` only (a fresh `Claimed`/`FencedSelf`/`ForeignOwner` write/observe has no
    /// separate "prior body's incarnation to remember" use). `claimMountAwaitingExpiry`'s observation
    /// loop would otherwise re-read the mount key just to recover what `claimMount` had already read
    /// one line earlier and thrown away -- one wasted read per iteration. Empty for every other
    /// `Kind` (nothing to compare against).
    std::optional<Etag> etag;
};

/// Thrown when a mount operation observes that OUR OWN (uuid, epoch) slot was `gc_fenced` by the GC
/// after our lease expired — a RECOVERABLE state ("a fence costs an epoch"): the caller re-opens with
/// a fresh `writer_epoch`. A CAS-local typed exception rather than a new `ErrorCodes` number: a fork
/// carries these edits indefinitely and the numbered `ErrorCodes` list conflicts with upstream on
/// every rebase. Catch sites match BY TYPE (`catch (const MountFencedException &)`), never by code;
/// the base code is `ABORTED` so an uncaught one still surfaces as a clean startup abort.
class MountFencedException : public DB::Exception
{
public:
    explicit MountFencedException(const String & msg)
        : DB::Exception(msg, DB::ErrorCodes::ABORTED) {}

    /// Copies of this exception (`copyMutableException`) must keep the type that catch sites match.
    MountFencedException * clone() const override { return new MountFencedException(*this); }
    void rethrow() const override { throw *this; } // NOLINT
};

/// The `last_unclean_epoch` a claim at `claimer_epoch` writes. `predecessor` is the body the claim replaces,
/// nullopt when the slot was absent. No slot: `claimer_epoch - 1`. A clean farewell that carries the field
/// passes its value on. Any other end, and a body without the field, yields the predecessor's `writer_epoch`.
uint64_t lastUncleanEpochAfter(const std::optional<MountLease> & predecessor, MountPriorState prior, uint64_t claimer_epoch);

/// A fresh mount-lease body for `(uuid, epoch)` with the given `seq`, stamped from `now_ms`.
MountLease makeMountBody(UInt128 uuid, uint64_t epoch, uint64_t seq, uint64_t now_ms, uint64_t ttl_ms, uint64_t last_unclean_epoch);

/// A caller never claims twice with one `writer_epoch`; a retry allocates a new one. That is why a
/// body of our own `(uuid, epoch)` found in the slot belongs to another process.
/// `proven_dead_incarnation`: the incarnation of a same-uuid, different-epoch lease that the CALLER
/// already proved dead by observation (see `claimMountAwaitingExpiry`) — matching it against the
/// CURRENTLY observed incarnation is the ONLY way (besides `gc_fenced` / the clean marker) a
/// same-uuid different-epoch lease is ever reclaimed. Absent (`{}`, the default) for a bare claim
/// attempt with no such proof.
/// `unsafe_reclaim_authorization`: the exact token the operator's `cas_unsafe_remount_no_delay` read
/// off a same-uuid, different-epoch slot before authorizing this reclaim, with no observation at all.
/// Never reused from `proven_dead_incarnation`: that one says the token was OBSERVED dead, this one
/// says the operator accepted the risk. Absent (`{}`, the default) when the knob is off.
MountClaimResult claimMount(
    CasOperation & op, const Layout & l, const String & srid, UInt128 our_uuid, uint64_t our_epoch,
    uint64_t now_ms, uint64_t ttl_ms, const std::optional<Etag> & proven_dead_incarnation = {},
    const CasEventSink & sink = {}, const std::optional<Etag> & unsafe_reclaim_authorization = {},
    const std::optional<OwnerExpectation> & foreign_reclaim_owner = {});

/// Format the operator-actionable startup error shown when the mount lease is held by a genuinely
/// live second server (the same `server_root_id` is mounted twice). Produced only AFTER this server
/// has already waited for the lease to lapse (see `claimMountAwaitingExpiry`) and it did not — so the
/// remediation is about a live twin, not about waiting.
/// `existing` empty renders the identity block as "could not be observed": a raced write whose
/// conflict saw nothing has no holder to name, and naming the proposer would point an operator at this
/// very process.
String mountDoubleStartMessage(const String & srid, const std::optional<MountLease> & existing);

/// Observation-based mount claim for restart recovery.
/// Wraps `claimMount` in a loop:
///   - `foreign_reclaim_owner` is forwarded to `claimMount`, so `Claimed` can also come from another
///     uuid's terminal body; any other foreign body is `ForeignOwner` at once, never observed;
///   - first attempt decided immediately for `Claimed` (fresh / reclaimed via `Fenced` or `Clean`),
///     `ForeignOwner`, `FencedSelf`, or a `LiveDoubleStart` on our own (uuid, epoch);
///   - a `LiveDoubleStart` from OUR OWN uuid with an older epoch (a stale lease from a prior incarnation of this server,
///     OR a genuinely live twin — the two are indistinguishable from a bare read) is resolved by
///     WATCHING the lease's incarnation on OUR OWN clock (`mono_ms_fn`), NEVER by comparing the
///     lease's stamped `expires_at_ms` against any clock: once the observed incarnation has held stable for
///     the threshold `mountObservationThresholdMs(ttl_ms, declaredMountLeaseMs(body), poll_interval_ms)` —
///     after it, a holder that last renewed before the observation began is outside its own lease,
///     whichever lease it runs;
///     that incarnation is handed to `claimMount` as `proven_dead_incarnation`, which then reclaims
///     incarnation-guarded (`prior = UncleanObserved`). If the incarnation changes DURING the wait (the
///     holder renewed, or a genuine twin is alive) the observation RESTARTS from the new one; bounded to
///     a handful of restarts before giving up and returning the last `LiveDoubleStart` (a holder whose incarnation keeps
///     changing across that many restarts is alive, not dead).
/// `now_ms_fn` is WALL clock, used only for stamping the body we (may) write / diagnostics — it never
/// participates in the reclaim decision. `mono_ms_fn` is the OBSERVATION clock: monotonic on this
/// process, never compared against any other node's clock, and the ONLY clock the threshold is
/// measured against. `sleep_ms_fn` paces the poll. All three, plus `on_wait_start`, are injected so
/// tests drive fake clocks with no real sleeping. `on_wait_start` (default no-op) fires once per
/// observation-window start (including restarts), with the currently-observed lease and the
/// threshold, for an operator-visible startup log.
/// The lease a mount body declares: `expires_at_ms - started_at_ms` when `started_at_ms` is set and the
/// interval is positive, else 0. A body without the stamps decodes them as 0; a farewell stamps them equal.
uint64_t declaredMountLeaseMs(const MountLease & m);

/// How long an observer watches one slot's token on its own clock before treating the holder as dead:
/// `L + L / 20 + cadence_ms` with `L = max(own_lease_ms, declared_lease_ms)`, saturating at `UINT64_MAX`.
/// The longer lease wins: a holder may write for its own lease after its last confirmed renewal,
/// whatever the observer's lease is. `L / 20` allows a five-percent clock-rate difference; `cadence_ms`
/// is the observer's own poll step (restart reclaim: `max(1, mount_renew_period / 2)`; GC: the period).
uint64_t mountObservationThresholdMs(uint64_t own_lease_ms, uint64_t declared_lease_ms, uint64_t cadence_ms);

/// Bounded number of observation restarts `claimMountAwaitingExpiry` allows before giving up on a
/// same-uuid slot whose write-token keeps changing (see the function comment above): each restart
/// means the token changed DURING the observation window, i.e. something is actively renewing it.
/// Exposed here (rather than kept file-local in the `.cpp`) so tests can size a fixture's poll count
/// against the exact bound the engine enforces.
constexpr size_t kMaxObservationRestarts = 3;

MountClaimResult claimMountAwaitingExpiry(
    CasOperation & op, const Layout & l, const String & srid, UInt128 our_uuid, uint64_t our_epoch,
    const std::function<uint64_t()> & now_ms_fn,
    const std::function<uint64_t()> & mono_ms_fn,
    uint64_t ttl_ms, uint64_t poll_interval_ms,
    const std::function<void(uint64_t)> & sleep_ms_fn,
    const std::function<void(const MountLease &, uint64_t)> & on_wait_start = {},
    const CasEventSink & sink = {},
    const std::optional<OwnerExpectation> & foreign_reclaim_owner = {});

/// One `server_root_id`'s cross-round incarnation-stability observation,
/// owned by the GC leader instance (`Cas::Gc::mount_obs`) and threaded through consecutive
/// `computeHeartbeatFloor` calls. `first_seen_mono_ms` is the reading taken when the slot read
/// that first returned `etag` came back.
struct MountIncarnationObservation
{
    Etag etag;
    uint64_t first_seen_mono_ms = 0;

    /// `sample_ms` is taken before the read that confirmed `etag`. A sample older than the sighting
    /// says nothing about how long the token held, so it never counts as held.
    bool heldFor(uint64_t threshold_ms, uint64_t sample_ms) const;
};

/// Keyed by `server_root_id`. In-memory only: a fresh leader (after a steal, or a process restart)
/// starts with an empty map, which only delays fencing an already-dead mount by one extra round while
/// it (re)establishes the observation — safe (never fences early), never unsafe.
using MountObservationMap = std::map<String, MountIncarnationObservation>;

/// GC heartbeat gate (GC round protocol step 1). Run by the GC leader at the top of a round: LIST
/// `gc/server-roots/` (O(servers), single-digit counts), GET each mount body, and classify + fence out
/// dead mounts (liveness only — row decisions pace on GC rounds, not on heartbeat acks).
/// Classification per body:
///   - `gc_fenced` already set → excluded (`already_fenced`); a fenced mount is terminal, no PUT;
///   - terminated (`min_active_build_sequence == UINT64_MAX`, the farewell sentinel stamped by
///     `MountLeaseRenewer::terminate`) → excluded (`terminated`). `expires_at_ms` alone cannot
///     distinguish a graceful farewell from an unclean stop, so the sentinel — not the timestamps — is the
///     terminated marker;
///   - otherwise, observation-based liveness (the same
///     principle `claimMountAwaitingExpiry` uses for a mount's OWN reopen, applied here to the GC's
///     fence-out): `obs` remembers, per srid, the incarnation last seen and the reading of the
///     leader's OWN monotonic clock (`mono_ms_fn`) when it first saw it. A body whose
///     CURRENT incarnation differs from (or is absent from) `obs` is (re)started fresh — counted `live`,
///     never fenced this call, regardless of what its stamped `expires_at_ms` claims (a bare
///     wall-clock stamp is never trusted — see `claimMount`'s "certificate of death" doc). Only once
///     the SAME incarnation has held, on the leader's own clock, for
///     `mountObservationThresholdMs(observer_lease_ms, declaredMountLeaseMs(body), cadence_ms)` does the body
///     become FENCE-eligible;
///   - FENCE-eligible → one incarnation-guarded `replace` preserving the WHOLE body, setting
///     `gc_fenced = true` and `seq + 1`. On `Committed` → excluded (`fenced_now`); on `Conflict`
///     (the holder renewed concurrently — a live incarnation change) → re-read and reclassify from the top
///     (bounded retries; the reclassify sees the new incarnation and restarts the observation, counting it
///     `live` — conservative, never exclude a heartbeat without a landed fence-out).
///
/// `now_ms` is WALL clock, used only for the audit/diagnostic log line — it never participates in the
/// fence decision (mirrors `claimMountAwaitingExpiry`'s `now_ms_fn` vs `mono_ms_fn` split).
/// `mono_ms_fn` is the OBSERVATION clock: the caller's OWN monotonic clock, never compared against
/// any other node's clock. It is sampled once at entry for the stability test and after the read for
/// each sighting. `obs` is owned by the caller and threaded across consecutive calls (one GC
/// leader instance, `Cas::Gc::mount_obs`) — a fresh leader starts with an empty map (safe: delays
/// fencing one round, never fences early).
/// A body whose declared lease is non-zero and differs from `observer_lease_ms` is named in one `WARNING`
/// per srid; `lease_mismatch_warned` holds the srids already named. The check never changes a classification
/// or a write. `obs` and `lease_mismatch_warned` drop every srid this pass did not list.
///
/// The fence-out is BOTH safety and liveness. Safety: a sleeper's later renewal permanently fails
/// (its `replace` now mismatches the fenced incarnation → `tripMountLost`), so it can never re-arm
/// without a fresh `open`. Liveness: a dead server's stale mount slot must not linger forever.
/// Preserving the body keeps restart recovery intact: a same-uuid reopen reads the current body and
/// reclaims through the normal expired-our-uuid branch.
struct HeartbeatFloor
{
    size_t live = 0;
    size_t terminated = 0;
    size_t fenced_now = 0;
    size_t already_fenced = 0;
    /// The srids of every mount fenced-out THIS call (one GcFenceOut audit event each).
    std::vector<String> fenced_srids;
};

/// `throw_if_stopped` runs before each page of the slot listing after the first, with the slots counted and fenced so
/// far; it throws to end the walk. `on_fenced` runs with the srid right after each fence is written, so a fence is
/// reported even when a later slot read throws and no `HeartbeatFloor` is returned.
HeartbeatFloor computeHeartbeatFloor(CasOperation & op, const Layout & l, uint64_t now_ms,
                                     const std::function<uint64_t()> & mono_ms_fn,
                                     uint64_t observer_lease_ms, uint64_t cadence_ms, MountObservationMap & obs,
                                     std::set<String> & lease_mismatch_warned,
                                     const std::function<void(const HeartbeatFloor & so_far)> & throw_if_stopped = {},
                                     const std::function<void(const String & srid)> & on_fenced = {});

/// One `gc/server-roots/<srid>/mount` slot whose holder is not provably finished with the prefix.
struct NonTerminalMountSlot
{
    String server_root_id;
    /// What was read: the lease's identifying fields, or why the body could not be interpreted.
    String detail;
};

/// Read-only scan of every mount slot under the pool prefix, answering ONE question: is some writer
/// still entitled to this prefix? A slot counts as terminal on exactly the two clock-free certificates
/// the mount protocol already recognises (`computeHeartbeatFloor`'s own classification): `gc_fenced`
/// (the GC leader fenced that incarnation out, and a fence costs an epoch, so its renewer can never
/// renew again) and `min_active_build_sequence == UINT64_MAX` (the holder's own graceful farewell). Everything else is
/// reported, INCLUDING a body this build cannot decode -- an unreadable lease of some other format
/// generation is precisely the case that must block, not the one to wave through.
///
/// Deliberately no wall-clock judgement: `expires_at_ms` alone never proves death (comparing another
/// node's stamp against our clock is exactly what `claimMount` refuses to do), and this is not the
/// place to run an observation window either -- the answer to "someone may still be writing here" is
/// for the operator to stop that writer, not for us to wait it out.
///
/// The caller is pool RECREATION (`Pool::open`'s bootstrap over a prefix with no authoritative
/// `_pool_meta`): minting a fresh pool identity while a live writer still holds a slot would leave that
/// writer appending its old-format transactions into the new pool. Writes nothing.
std::vector<NonTerminalMountSlot> probeNonTerminalMountSlots(CasOperation & op, const Layout & l);

/// State of a mount slot as `listMounts` classifies it. The numbers are those of `system.cas_pool_members.state`.
///   Live        lease within TTL plus skew margin.
///   Expired     the lease ran out; the next GC round's heartbeat floor fences it.
///   Terminated  clean farewell: `min_active_build_sequence == UINT64_MAX`.
///   Fenced      `gc_fenced`.
///   Retired     terminated or fenced, owner tombstoned; one more `GET` per such row.
///   Corrupt     the body failed to decode. Surfaced as a row, never an exception.
enum class MountSlotState : int8_t
{
    Live = 1,
    Expired = 2,
    Terminated = 3,
    Fenced = 4,
    Retired = 5,
    Corrupt = 6,
};

/// A read-only snapshot of one server's mount slot, for introspection (`system.cas_pool_members`).
struct MountInfo
{
    String srid;
    MountLease lease;
    MountSlotState state = MountSlotState::Corrupt;
    /// For a `Retired` row: whether a decommission verified the retirement. A rerun is for an unverified one only.
    bool retirement_verified = false;
};

/// Enumerate every mount slot under `gc/server-roots/`, decoded and classified — the read-only sibling
/// of `computeHeartbeatFloor`: ZERO writes (no fence-out); an undecodable mount body, or an undecodable owner of a
/// terminal row, is a `Corrupt` row. One LIST, one GET per slot, and one more per terminated or fenced slot.
std::vector<MountInfo> listMounts(CasOperation & op, const Layout & layout, uint64_t now_ms, uint64_t skew_margin_ms);

/// Whether the mounted writer identified by `(server_root_id, writer_epoch)` (the two fields of a
/// `CatalogEntry::creator` / `CreatorFence`, `ref_catalog`'s spec INV-3 §3, that this predicate actually
/// needs) is PROVABLY unable to complete anything more — the gate
/// `CasRefCatalog::reconcileStaleCreator` requires before a stalled `Creating` entry may be stolen by a
/// NEW actor.
///
/// Takes the two scalars rather than a whole `CreatorFence`: that type lives on the
/// ref-catalog side (`Formats/CasRefCatalogFormat.h`), and this file is already widely included
/// through `CasPool.h` (mount/server-root plumbing reaches nearly every CAS translation unit), so
/// naming that type here would make the mount layer depend on the ref-catalog format instead of the
/// other way round, for a struct this function reads only two fields of. A caller holding a
/// `CreatorFence` passes `fence.server_root_id, fence.writer_epoch` directly.
///
/// `fence_generation` is deliberately NOT one of the two scalars this function takes, and not because
/// it is unavailable -- the catalog persists it (`cfg` in `CasRefCatalogFormat.cpp`) -- but because it
/// is not the property this predicate needs. It mirrors `CasMountRuntime::fence_generation`, an
/// in-process atomic that every mount bumps from its OWN zero on every open, so a DIFFERENT actor's
/// counter (or the SAME actor's after a restart) starts over at the same small values and cannot
/// answer "is the incarnation that minted this entry still alive" -- comparing it across actors
/// compares two unrelated counts that happen to share a name. This reads the durable, cross-process
/// proof instead: `server_root_id`'s CURRENT mount slot (`Layout::mountKey`), classified by the SAME
/// two clock-free certificates `probeNonTerminalMountSlots`/`computeHeartbeatFloor` already use for the
/// identical question at pool-prefix and GC-heartbeat granularity —
///   - `gc_fenced` (the GC leader already fenced this incarnation; a fence costs an epoch, so its
///     renewer can never renew again),
///   - the clean-farewell sentinel `min_active_build_sequence == UINT64_MAX`,
/// (both count only while the slot still holds `writer_epoch` itself),
/// PLUS one more certificate available here that neither of those needs: a strictly GREATER `writer_epoch`
/// at that slot proves `writer_epoch`'s specific incarnation is superseded regardless of
/// its OWN certificate — `allocateWriterEpoch`/`claimMount` are why an epoch, once superseded, is never
/// reclaimed by its former holder. The classification is an EXHAUSTIVE switch over these three
/// certificates, not a positive allowlist -- mirrors `CasPool.cpp`'s own exhaustive switch over
/// `MountPriorState` (the classification `claimMount`, in THIS file, only PRODUCES; the switch
/// consuming it lives in the caller) deliberately: a future certificate with no verdict assigned here
/// must fail the BUILD (a missing `-Wswitch` case), never silently read as terminal.
///
/// Deliberately conservative on the three cases that are NOT proof of death: an ABSENT mount slot
/// (a read finding the key absent answers nothing about liveness — it is not proof either way),
/// an UNDECODABLE body (an unreadable lease of some other format generation is precisely the case
/// that must block, not the one to wave through, mirroring `probeNonTerminalMountSlots`'s own stated
/// discipline for that case) and a slot holding a LOWER `writer_epoch` (an older incarnation,
/// whatever it certifies about itself) all return `false` — refuse reconciliation rather than guess.
/// A merely `expired` lease (a wall-clock reading past `expires_at_ms`) is likewise NEVER
/// treated as a certificate, for the same reason `claimMount` itself refuses to trust one: comparing
/// another node's stamp against a clock is exactly the unsafe comparison the mount protocol exists to
/// avoid, and there is not even a caller-supplied clock offered here to make that comparison with.
///
/// WHAT THIS DOES NOT PROVE, stated rather than left implicit: `true` means the CURRENT mount-slot body
/// carries a certificate against `writer_epoch` specifically -- it is not a claim about the server
/// root's OTHER activity, about whether `server_root_id` will ever mount again, or about
/// anything beyond this one slot's current body at the instant of this GET. A caller that needs a
/// stronger, race-free guarantee (e.g. "and it will never come back") must build that from a WIDER
/// observation, the way `claimMountAwaitingExpiry`'s stability window does for its own decision --
/// this function performs no such window and answers from one point-in-time read alone. Answering
/// "unknown" (`false`, refuse) is the fail-closed choice on every path already listed above; there is
/// no path where this function answers `true` on evidence weaker than one of the three certificates.
bool isCreatorFenceTerminal(CasOperation & op, const Layout & layout, const String & server_root_id,
                            uint64_t writer_epoch, const Retry & policy = Retry::standard());

/// What `server_root_id`'s mount slot says about a creator at `writer_epoch`.
enum class CreatorSlotStatus : uint8_t
{
    Terminal,     /// one of the three certificates `isCreatorFenceTerminal` accepts
    Live,         /// the slot decodes and certifies nothing against this epoch: the creator may still finish
    Absent,       /// no mount slot
    Undecodable,  /// the slot body does not decode
};

/// The one read behind `isCreatorFenceTerminal`, which is true exactly for `Terminal`. A store failure throws.
/// When `observed_slot_epoch` is non-null it is reset on entry and set to the slot's writer epoch once the
/// slot decodes; `Absent` and `Undecodable` leave it empty.
CreatorSlotStatus probeCreatorSlot(CasOperation & op, const Layout & layout, const String & server_root_id,
                                   uint64_t writer_epoch, const Retry & policy = Retry::standard(),
                                   std::optional<uint64_t> * observed_slot_epoch = nullptr);

/// Which mount-slot body this renewer owns: the last one it landed, and the one it is writing.
/// A takeover or fence writes a new body, so the slot read is either one we wrote or one `holds`
/// rejects. Shared with readers, so a reader keeps comparing against the incarnation it captured.
class MountSlotOwnership
{
public:
    MountSlotOwnership(UInt128 server_uuid_, uint64_t writer_epoch_)
        : server_uuid(server_uuid_), writer_epoch(writer_epoch_)
    {
    }

    /// A claim or renewal of ours landed and created `etag`.
    void landed(const Etag & etag);
    /// A renewal with this attempt id is about to be sent and may land before its answer arrives.
    void attempting(UInt128 write_attempt_id);
    /// No renewal is in flight any more, whether or not the last one landed.
    void attemptEnded();

    /// True when `slot` is neither GC-fenced nor a clean release, carries our `(server_uuid, writer_epoch)`,
    /// and is either the last landed ETag or the in-flight attempt's body. No I/O. Throws `CORRUPTED_DATA`
    /// for an undecodable body.
    bool holds(const Object & slot) const;

private:
    const UInt128 server_uuid;
    const uint64_t writer_epoch;
    mutable std::mutex mutex;
    std::optional<Etag> last_etag;
    /// One slot suffices: a single renewal driver sets and clears it.
    std::optional<UInt128> in_flight_attempt_id;
};

/// Synchronous owner of the durable mount lease and merged build-watermark body. The stable
/// `CasMountRuntime` is the sole driver: this class never creates a thread, invokes a callback into the
/// runtime, or performs a durable write from its destructor.
///
/// ADOPT RULE (critical): the steady-state flow is `claimMount(...)` writes the live mount under
/// (our_uuid, our_epoch), THEN `renewer.start()`. So `start`'s `claim` hook must ADOPT a live mount
/// that is ALREADY ours — same `server_uuid` AND same `writer_epoch` — instead of self-tripping the
/// live-double-start guard. The discriminator is the (uuid, epoch) pair:
///   - same uuid + same epoch  → our own just-written claim (or a replay) → adopt: `replace`
///     against the observed incarnation to refresh seq/expiry (no fail);
///   - same uuid + DIFFERENT live epoch → a newer incarnation superseded us → fail closed;
///   - foreign uuid → fail closed;
///   - absent → `create`; expired-our-uuid (any epoch) → `replace` reclaim.
///
/// PLANES. The bounded renewal (`renew`: startup and direct calls) is admitted under the mount fence,
/// because it writes under the authority the fence tracks. The background renewal, the claim, the
/// remount re-anchor and the farewell run on the lease plane, whose fence is open: the background
/// renewal must outlive its lease, a self-remount claims with the fence already latched lost, and a
/// farewell refused because the fence ran down would leave the slot looking live until GC fences it
/// out. None is unguarded: every write is conditional, and a caller with shutdown facts hands them
/// over as a `Liveness`.
class MountLeaseRenewer
{
public:
    MountLeaseRenewer(
        CasRequests & mount_requests_, CasRequests & open_requests_, const Layout & layout_,
        const String & srid_, UInt128 server_uuid_,
        uint64_t writer_epoch_, uint64_t last_unclean_epoch_, std::chrono::milliseconds ttl_,
        std::function<uint64_t()> now_ms_fn_, std::function<uint64_t()> min_active_build_sequence_fn_,
        CasEventSink event_sink_ = {},
        std::chrono::milliseconds lease_safety_margin_ = std::chrono::milliseconds(2000),
        /// boot-domain clock for the on_renew_ok anchor; empty = real CLOCK_BOOTTIME. Injectable for
        /// tests and wired by CasMountRuntime::installRenewer.
        std::function<uint64_t()> boot_ms_fn_ = {});

    /// Adopt the already-claimed mount. Returns the exact pre-I/O BOOTTIME anchor. `liveness` carries
    /// the caller's shutdown terms; the mount fence is deliberately not consulted here.
    uint64_t start(Liveness liveness = {});
    /// The bounded renewal, admitted under the mount fence: the startup re-anchor and direct calls.
    MountRenewResult renew(const MountRenewOperationEnvironment & environment);
    /// The remount's re-anchor, which is bootstrap control rather than steady state: a remount renews
    /// BEFORE it arms the fence for the new incarnation, so the fence is still latched lost and an
    /// operation admitted under it would be refused before its first attempt. It admits on this
    /// renewer's own open plane, the one the claim and the farewell use, so there is no plane for a
    /// caller to get wrong. Same policy and same verdicts as `renew`.
    MountRenewResult renewForRemount(const MountRenewOperationEnvironment & environment = {});
    /// The background renewal, on the lease plane, retried until a definitive answer: a commit, a
    /// conflict the read observed, a local failure, or `environment.live` refusing. A refusal sends the
    /// same body again, and a refused precondition whose read failed repeats only the read.
    MountRenewResult renewUntilDefinitive(const MountRenewOperationEnvironment & environment);
    void release();

    MountLeaseRenewerState state() const { return renewer_state; }
    std::shared_ptr<const MountSlotOwnership> slotOwnership() const { return slot_ownership; }
    bool canRelease() const { return renewer_state == MountLeaseRenewerState::Active; }
    uint64_t lastCommittedAttemptStartBootMs() const { return last_committed_attempt_start_boot_ms; }

private:
    String encodeBody(uint64_t seq_, uint64_t wall_ms, uint64_t min_active_build_sequence, UInt128 write_attempt_id) const;
    /// The incarnation every guarded write of this slot names. Engaged for exactly the states that
    /// admit such a write: `start` establishes it and each committed renewal replaces it.
    const Etag & precondition() const;
    /// One renewal admitted on `plane`. `renew` and `renewForRemount` pass `until_definitive = false` (bounded by
    /// the lease); `renewUntilDefinitive` passes `true` (the background renewal's unbounded retry).
    MountRenewResult renewOn(CasRequests & plane, const MountRenewOperationEnvironment & environment, bool until_definitive);
    /// Repeats the read of a slot whose precondition was refused until it observes the slot: one spacing
    /// after the write attempt that started at `write_started_boot_ms`, then `refusal_pause_ms` after each
    /// refused read. `NotObserved` only when `op` is no longer admitted.
    Observation readUntilObserved(CasOperation & op, const Retry & policy,
                                  const MountRenewOperationEnvironment & environment, uint64_t write_started_boot_ms) const;
    Etag claim(CasOperation & op, const String & body);
    [[noreturn]] void throwRenewConflict(const Observation & seen) const;
    MountRenewResult terminalResult(MountRenewResult result);
    void terminate(CasOperation & op);

    CasRequests & mount_requests;
    CasRequests & open_requests;
    String key;

    String srid;
    UInt128 server_uuid;
    uint64_t writer_epoch;
    /// Written into every body this renewer encodes, the farewell included.
    uint64_t last_unclean_epoch;
    std::chrono::milliseconds ttl;
    std::function<uint64_t()> now_ms_fn;
    std::function<uint64_t()> min_active_build_sequence_fn;
    CasEventSink event_sink;
    std::chrono::milliseconds lease_safety_margin;
    /// boot-domain clock for the on_renew_ok anchor; empty = real CLOCK_BOOTTIME. Injectable for
    /// tests and wired by CasMountRuntime::installRenewer.
    std::function<uint64_t()> boot_ms_fn;
    MountLeaseRenewerState renewer_state = MountLeaseRenewerState::New;
    uint64_t seq = 0;
    /// The incarnation our last landed write created; every renewal and the farewell name it as the
    /// precondition. Unset only before `start` has landed one.
    std::optional<Etag> last_etag;
    /// The bytes `last_etag` names. A read that returns them under that token says the slot did not move.
    String last_body;
    uint64_t confirmed_deadline_boot_ms = 0;
    uint64_t last_committed_attempt_start_boot_ms = 0;
    /// Not recorded at farewell: the clean-release body it writes is one `holds` rejects.
    const std::shared_ptr<MountSlotOwnership> slot_ownership;
};

/// Mount-lease-scoped staging sweeper for objects left behind by S3-native staging.
///
/// Staging keys are `staging/<srid>/<writer_epoch>/<random>.tmp`, minted from
/// `ContentAddressedMetadataStorage::stagingKeyPrefix()`. A key leaks when its transaction never ran
/// `cleanupPendingTempFiles` (the process died, or an exception hit between `sink->finalize()` and `on_finalized`
/// registering the key in `CaContentWriteBuffer::finalizeImpl`) or when its best-effort delete on commit or abort
/// was lost. While the member lives, this sweep is the only reclaimer. GC never lists `staging/`.
///
/// Deletes `<mount_staging_prefix><epoch>/<leaf>` with `epoch < live_writer_epoch`, and flat
/// `<mount_staging_prefix><leaf>` keys (epoch 0). The cutoff is the live epoch fixed at the start of the
/// sweep, so a successor's in-flight uploads (its epoch is not below the cutoff) survive. Every other path
/// is left alone, including another member's keys nested under this prefix. Pass your OWN mount's prefix.
///
/// Best-effort and never throws: a LIST failure or one stubborn key must not fail the mount.
void sweepOwnMountStaging(IObjectStorage & object_storage, const String & mount_staging_prefix, uint64_t live_writer_epoch) noexcept;

}
