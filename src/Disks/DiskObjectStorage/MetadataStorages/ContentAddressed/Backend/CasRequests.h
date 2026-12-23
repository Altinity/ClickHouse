#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasFence.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasEtag.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasHotKeys.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequestBudget.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRetry.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasWriteResult.h>
#include <Common/Exception.h>
#include <IO/ReadBuffer.h>
#include <base/types.h>

#include <cstdint>
#include <exception>
#include <functional>
#include <memory>

namespace DB::ErrorCodes
{
    extern const int CAS_OWNERSHIP_CONFLICT;
    extern const int CANNOT_PARSE_ESCAPE_SEQUENCE;
    extern const int CORRUPTED_DATA;
    extern const int TOO_DEEP_RECURSION;
    extern const int UNKNOWN_FORMAT_VERSION;
}
#include <optional>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace DB::Cas
{

class CasOperation;

/// TRUE when the store's own answer proves this attempt never applied: a malformed request, an entity
/// too large, an access denial, or a credential failure; for a local store, `READONLY` or an `errno` of
/// `EACCES`, `EPERM` or `EROFS`. For an eligible credential refusal the engine may try one refresh per
/// call. If the refresh installs credentials and no earlier attempt is unanswered, admission and stop
/// checks decide whether to resend. If an earlier attempt is still unanswered, this reply cannot produce
/// `Refused`. Other exceptions are outside this classifier.
bool isDefinitelyRefusedWrite(const std::exception & e);

/// TRUE when a transport failure's text says the CONNECTION itself failed: no free local port, a
/// refused or unreachable peer, or the connect poll's own timeout. A hint, not a verdict: the same
/// errno can be reported after `send` or `recv`, so a hinted attempt keeps every property of an
/// ambiguous one; what the hint changes is only that the engine reissues before spending a read.
bool isConnectFailureHint(const std::exception & e);

/// TRUE when a FIRST physical attempt (`attempt_no == 1`) failed with the adaptive first-attempt
/// timeout: an `S3Exception` naming `NETWORK_CONNECTION` whose text is the generic transport-timeout
/// one, not a connect-failure hint (checked first, so a hinted attempt stays hinted -- the failed
/// connection it names is a different condition from the fuse, and must not be claimed by it). A
/// connection-quality answer about a fresh connection, not a store fault -- attempt 2 runs under the
/// full attempt budget, so the right response is to re-send at once rather than pace it like a fault.
bool isFirstAttemptFuseTimeout(const std::exception & e, size_t attempt_no);

/// Deterministic caller/local bugs, surfaced unchanged by every loop here: reissuing only replays the
/// same failure and buries the root cause behind a retryable exception. The set is `LOGICAL_ERROR`,
/// `NOT_IMPLEMENTED`, `BAD_ARGUMENTS` and `CORRUPTED_DATA`.
bool isDeterministicLocalFailure(int code);
/// A `MEMORY_LIMIT_EXCEEDED` raised by the memory tracker, whatever it was allocating for.
bool isMemoryLimitExceeded(const std::exception & e);
/// A GC decode of a stored ref log or manifest failed because the bytes are malformed. Any other error says nothing
/// about the bytes and must propagate. The JSON reader does not translate a bad escape or an unknown key nested past
/// its depth limit to `CORRUPTED_DATA`, so those two parse codes are listed here.
inline bool isMalformedStoredRecordError(int code)
{
    return code == ErrorCodes::CORRUPTED_DATA || code == ErrorCodes::UNKNOWN_FORMAT_VERSION
        || code == ErrorCodes::CANNOT_PARSE_ESCAPE_SEQUENCE || code == ErrorCodes::TOO_DEEP_RECURSION;
}
inline bool isMalformedStoredRecordError(const Exception & e)
{
    return isMalformedStoredRecordError(e.code());
}
/// An exception the store or the transport raised, as opposed to a local fault.
bool isStoreAnswer(const std::exception & e);
/// A store or transport failure a resend may cure: not a local fault, a refusal, a credential failure or an
/// authoritative absence.
bool isTransientStoreFault(const std::exception & e);
/// The store refused the request for its rate: `SlowDown`, `ServiceUnavailable` (HTTP 503), HTTP 429 or `Throttling`.
bool isStoreThrottling(const std::exception & e);
/// `VERB key: refused|transport code message`; `code` is the store's error name when it sent one.
String describeRequestFailure(std::string_view verb, const String & key, const std::exception & e);

/// Throw the recoverable "CAS write could not be committed, retry later" condition.
///
/// WHY NETWORK_ERROR (this replaces an earlier ABORTED throw):
/// A content-addressed write can fail for a reason that is neither the caller's fault
/// nor permanent: the mount-lease / write fence was lost (e.g. a renewal PUT timed out
/// against a slow or throttling object store), or a conditional PUT exhausted its retry
/// budget mid-outage. The right response is "abandon this attempt, try again later" --
/// which is precisely what a transient error means.
///
/// It previously threw `ABORTED`, which was actively harmful to background merges:
/// `ReplicatedMergeMutateTaskBase` treats `ABORTED` as "merge deliberately cancelled
/// (shutdown / `DROP` / merges-blocker), not an error", so it neither records
/// `last_exception_time_ms` nor lets `ReplicatedMergeTreeQueue`'s exponential backoff
/// engage. Under a sustained store outage the queue re-executed the merge roughly every
/// 2 seconds, recomputing the whole (possibly multi-GiB) output part every time for the
/// entire outage -- hundreds of full recomputes, and invisible in system.replication_queue.
///
/// `NETWORK_ERROR` is the best-fitting EXISTING code:
///   - it is NOT in the merge "retry silently, no backoff" exemption set (only `ABORTED`
///     and `PART_IS_TEMPORARILY_LOCKED` are), so the existing backoff -- capped by
///     `max_postpone_time_for_failed_replicated_merges_ms` -- engages automatically;
///   - it is already in ClickHouse's transient/retryable taxonomy
///     (`checkDataPart::isRetryableException` lists it beside `ABORTED`), so a part under
///     verification is not misread as corrupted;
///   - nothing on the merge / insert / replication commit path special-cases it in a way
///     that would misfire (ZooKeeper retriability keys on `Coordination::Exception`, a
///     different type), and it is not caught specially on the CAS write path.
///
/// SCOPE: only the ESCAPING retry-later throws route here (fence lost or a controlled write outcome
/// remaining uncertain). Startup/decommission and generic live-lock-brake `ABORTED` values keep
/// their meaning and are not rerouted here.
[[noreturn]] void throwCasWriteRetryLater(const String & why);

/// Same class as `throwCasWriteRetryLater` (`NETWORK_ERROR`, retry later), worded for a request that is not a
/// commit: a read, a probe, a delete, or recovery and maintenance work.
[[noreturn]] void throwCasRequestRetryLater(const String & why);

/// For a loop that capped its own iterations and has no `WriteResult` to carry `GaveUp::Why::Attempts`.
/// Same class as `throwCasWriteRetryLater`; `unit` names what `count` counts.
[[noreturn]] void throwDidNotConverge(std::string_view what, uint32_t count, std::string_view unit);

/// Same classification as `throwCasWriteRetryLater`, but returns the exception as a
/// `std::exception_ptr` for call sites that fail a pending future/promise rather than throw directly.
/// Both entry points route through the SAME construction internally, so the error code / message shape
/// has exactly one place that decides it.
std::exception_ptr makeCasWriteRetryLaterExceptionPtr(const String & why);
/// The same exception by value, for a caller that throws it as a subclass.
Exception makeCasWriteRetryLaterException(const String & why);

/// Throw `CAS_OWNERSHIP_CONFLICT`: the committed ref a caller read moved, dropped or changed owner before the
/// caller's write landed; the caller must re-resolve the part before trying again.
template <typename... Args>
[[noreturn]] void throwCasOwnershipConflict(FormatStringHelper<Args...> fmt, Args &&... args)
{
    throw Exception(ErrorCodes::CAS_OWNERSHIP_CONFLICT, std::move(fmt), std::forward<Args>(args)...);
}

/// Throw the recoverable "this content-addressed disk cannot serve the request right now" condition.
/// Sibling of `throwCasWriteRetryLater`, same class for the same reasons, differing only in what it
/// describes: that one names a WRITE whose commit did not land, this one names a DISK STATE that
/// refused the request before it started -- on either plane.
///
/// `subject` names the refusing disk or pool (e.g. "content-addressed disk 'ca'") and `condition` states
/// the CA condition truthfully, INCLUDING any promise about how it clears -- only the site knows whether
/// it can make one. What is appended HERE is the classification alone, so it cannot drift between call
/// sites. Unlike `throwCasWriteRetryLater` this deliberately does not log: these sites can fire
/// repeatedly per refused operation and every caller already reports the exception it receives.
[[noreturn]] void throwCasTransientUnavailable(const String & subject, const String & condition);

/// The failure class a FRESH CREDENTIAL could fix -- a subset of `isDefinitelyRefusedWrite`, exposed
/// because a caller whose own loop makes the next physical attempt must not treat it as terminal: the
/// engine refreshes once before it gives the answer, and the caller's next attempt signs with what the
/// refresh installed.
bool isRefreshableCredentialError(const std::exception & e);

/// TRUE for an access denial or a credential failure: `isRefreshableCredentialError` plus the store's
/// other access-denied answers. The access part of `isDefinitelyRefusedWrite`.
bool isAccessRefusal(const std::exception & e);

/// Facts the fence cannot see, sampled by the caller. Non-throwing; FALSE ends the operation exactly
/// like a lost fence, because the engine does not need to know which of the two refused.
using Liveness       = std::function<bool()>;
/// `decide` sees the current object (or absence) and returns the bytes to write, or nullopt for
/// "nothing to do". It may throw: the exception is the caller's control flow and propagates unchanged.
using DecideOnObject = std::function<std::optional<String>(const std::optional<Object> &)>;
using DecideOnMeta   = std::function<std::optional<String>(const std::optional<Meta> &)>;

/// One key returned by `list`. `etag` is present only on a backend that surfaces per-key
/// incarnations through LIST -- see `Backend::supportsListTokens`.
struct ListedKey
{
    String key;
    uint64_t size;
    std::optional<Etag> etag;
};
/// One page of an enumeration. `next_cursor` resumes strictly after the last returned key; empty
/// marks the end.
struct ListPage
{
    std::vector<ListedKey> keys;
    String next_cursor;
};
/// The walk's callback: FALSE stops the walk.
using ListedKeyFn = std::function<bool(const ListedKey &)>;

/// Live progress of one operation, called on its thread inside the engine's retry loops; must not throw.
struct RequestObserver
{
    /// A conditional write is about to send its `attempts_sent`-th physical attempt.
    std::function<void(uint32_t attempts_sent)> on_write_attempt;
    /// A conditional `PUT` or a body `GET` failed with a store answer (`isStoreAnswer`).
    std::function<void(std::string_view verb, const String & key, const std::exception & e)> on_failure;
};

namespace detail
{
/// The engine's per-attempt counters, behind functions so the header need not declare the events.
void recordReissue();
/// For a credential refusal whose retry a stopped query vetoed: the retry-later class carrying it, so the refusal is
/// not read as damage.
[[noreturn]] void throwVetoedCredentialRetry(std::string_view verb, const String & subject, const std::exception & e);
}

/// What a read does when an admitted attempt fails with `MEMORY_LIMIT_EXCEEDED`.
enum class OnMemoryLimit : uint8_t { Reissue, Propagate };

/// The only caller of `Backend`. It owns the three things a physical request must be measured
/// against -- the transport, the mount fence, and the clock -- and it is the sole minter of
/// `Etag`, so a caller can hold one only by way of a request this class admitted.
///
/// It is constructed with a fence because a fence is a property of whoever holds the lease, not of a
/// call: the mount plane passes the mount fence, the GC plane and the offline tools an open one. A
/// verb is never called here; verbs live on `CasOperation`, which carries the generation the caller
/// was admitted under.
class CasRequests
{
public:
    /// `now_ms` defaults to `CLOCK_BOOTTIME` milliseconds -- the same clock a mount lease deadline is
    /// expressed on, so `Retry::untilLeaseSafe` and this engine compare like with like. `sleep_ms`
    /// defaults to a real sleep. `attempt_reservation_ms` is taken from the backend's own attempt
    /// envelope (attempt timeout plus its connect caps): it is what the engine reserves before it
    /// starts anything. `hot_keys` is the pool's
    /// write lane, shared by its planes; without one this object owns a private lane with no cache,
    /// so a write through it costs today's read and write. `default_window_ms` is the window of a
    /// policy that names none (`Retry::standard`, `Retry::once`); it has no default, so a plane that
    /// forgets the disk's `cas_request_window_ms` does not compile.
    CasRequests(BackendPtr backend_, Fence fence_,
                std::function<uint64_t()> now_ms_, std::function<void(uint64_t)> sleep_ms_,
                CasHotKeys * hot_keys_, uint64_t default_window_ms_);

    /// Both may be called concurrently on one `CasRequests`: neither writes a member, and the only
    /// state either reads is the backend and the fence -- whose closures must therefore be thread-safe
    /// too. The test setters below DO write members: they belong to setup, before any operation runs
    /// and before a pool's background workers start (`Pool::openForDecommission` starts them).
    ///
    /// Admitted now, under the fence's current generation.
    CasOperation admit(Liveness liveness = {});
    /// Admitted earlier: the generation came from a persisted runtime record, and an operation that
    /// resumes under a generation the fence has since moved past gives up rather than writing.
    /// A non-empty `sleep_ms` replaces the plane's inter-attempt sleep for this operation only.
    CasOperation resume(uint64_t admitted_generation, Liveness liveness = {}, std::function<void(uint64_t)> sleep_ms = {});

    /// The capability predicates and `dialect()`.
    Backend & backendForCapabilityPredicates() { return *backend; }

    /// A caller's own inter-iteration wait, paced through the same clock the engine's own sleeps use --
    /// so a test that replaces the sleep sees no real time pass in either. `CasOperation` carries the
    /// same call for the loops that hold an operation rather than the plane it was admitted on.
    void sleepFor(uint64_t ms) { sleep_ms(ms); }

    void setNowFnForTest(std::function<uint64_t()> now_ms_);
    void setSleepFnForTest(std::function<void(uint64_t)> sleep_ms_);
    void setAttemptReservationForTest(uint64_t ms) { attempt_reservation_ms = ms; }

    /// What every write on this plane reserves before it starts an attempt (the backend's own attempt
    /// envelope). A caller that derives its OWN policy window from a write's cost -- rather than from a
    /// constant that predates this reservation -- reads it here instead of duplicating the backend call.
    uint64_t attemptReservationMs() const { return attempt_reservation_ms; }

    /// The clock every policy on this plane is bound to.
    uint64_t nowMs() const { return now_ms(); }

private:
    friend class CasOperation;
    /// `CasOperation::owner` is a `CasRequests &`: `CasOperation`'s own friendship with `CasHotKeys`
    /// does not extend to what that reference points at, so the lane needs its own grant to reach the
    /// clock and sleep it reads and paces through `op.owner`.
    friend class CasHotKeys;

    /// The one place a transport key is created. Every verb reaches the store through this, so no
    /// engine code -- and nothing outside it -- can name the key's type, let alone construct one.
    /// `attempt_no` is the caller's own 1-based physical-attempt count, threaded to the transport
    /// through `TransportAccess::attemptNo()` so a reissue is seen as attempt >= 2.
    template <typename Fn>
    auto withTransportAccess(size_t attempt_no, Fn && fn)
    {
        TransportAccess access(attempt_no);
        return std::forward<Fn>(fn)(access);
    }

    /// `policy` bound to this plane's clock and default window.
    Retry::Bound bindPolicy(const Retry & policy) const { return policy.bind(now_ms(), default_window_ms); }

    /// The store's answer for `key`, as an incarnation. Throws `CORRUPTED_DATA` naming the key when
    /// the value fails this backend's dialect grammar.
    Etag mint(const String & key, String value) const;
    /// `mint` without the verdict, for the one caller that must treat a malformed value as an
    /// ambiguity to settle by reading rather than as corruption: a write's own 2xx response.
    std::optional<Etag> tryMint(const String & key, String value) const;
    /// The transport value to send as a precondition. Throws `LOGICAL_ERROR` when the incarnation
    /// names another key or another backend -- a precondition built from it would silently mean
    /// something else.
    const String & valueFor(const String & key, const Etag & inc) const;

    BackendPtr backend;
    Fence fence;
    std::function<uint64_t()> now_ms;
    std::function<void(uint64_t)> sleep_ms;
    uint64_t attempt_reservation_ms;
    uint64_t default_window_ms;
    /// The private lane of a `CasRequests` built without a pool; null when `hot_keys` is the pool's.
    std::unique_ptr<CasHotKeys> own_hot_keys;
    CasHotKeys * hot_keys;
};

/// The cap on one `removeManyWriteOnce` chunk -- also the ceiling a batch-delete request can carry.
inline constexpr size_t kBulkDeleteMaxKeys = 1000;

struct ConditionalRemove
{
    String key;
    Etag expected_token;
};

/// Updated at the backend call boundary so failed attempts are visible even if the operation throws.
struct ConditionalDeleteAttemptStats
{
    uint64_t attempts_no_response = 0;
    uint64_t keys_resent = 0;
    /// Attempts the store throttled, for the whole request or for at least one key.
    uint64_t throttle_answers = 0;
};

/// One admitted operation: the unit a policy, a fence generation and a liveness predicate apply to.
/// Move-only, and every request it makes re-checks its admission -- before each attempt, before each
/// sleep, and once more after a proven commit, so a write whose fence was lost while it was in flight
/// is never reported as committed.
///
/// SINGLE-THREADED: it carries mutable per-call state, so one operation belongs to one task. A caller
/// that fans work out gives each task its own, built from `generation()` through `CasRequests::resume`.
class CasOperation
{
public:
    CasOperation(CasOperation &&) = default;
    CasOperation(const CasOperation &) = delete;
    CasOperation & operator=(const CasOperation &) = delete;

    uint64_t generation() const { return admitted_generation; }
    /// Prepare on the owning thread. Each worker gets fresh attempt state, the original admission
    /// generation, sleep override and liveness check, plus its own group's stop check.
    CasOperation forConcurrentWorker(Liveness group_running) const;
    /// The dialect of the backend this operation was admitted on.
    Dialect backendDialect() const;
    /// A caller's own inter-iteration wait, paced through the same clock the engine's own sleeps use --
    /// so a test that replaces the sleep sees no real time pass in either. For the hand-written loops
    /// that reissue something the engine must not reissue for them. It only sleeps: no owner, fence or deadline check.
    void sleepFor(uint64_t ms) { sleep(ms); }
    /// The pause before a loop re-decides after `unresolved`. Returns the give-up instead of sleeping
    /// when the fence is lost, the mount lease has no room for the pause, or the pause does not fit before `policy`'s
    /// lease or absolute deadline; and after sleeping when any of these holds at wake-up, or when the query stopped
    /// during it. No window is consulted: the next decision's requests bind their own.
    std::optional<GaveUp> pauseAfterUnresolvedWrite(uint64_t ms, const GaveUp & unresolved, const Retry & policy);
    /// The verdict point: is this operation still admitted? For the sites that guard a decision rather
    /// than a request.
    bool admitted() const { return gate(0) == Gate::Ok; }
    /// Requests sent by the latest `readLoop` request of this operation, whether it returned or threw;
    /// overwritten by the next one.
    uint32_t lastReadAttempts() const { return last_read_attempts; }
    enum class AdmissionLoss : uint8_t { Fence, Lease };
    /// Why this operation is no longer admitted, or nullopt while it is. A loop asks at its count cap: a
    /// fence lost or a lease spent during the last request is the answer, not the count.
    std::optional<AdmissionLoss> lostAdmission() const;
    void observeRequests(RequestObserver observer_) { observer = std::move(observer_); }

    /// The write lane for keys several writers of this pool share.
    CasHotKeys & hotKeys() const { return *owner.hot_keys; }

    /// Would a read verb (one envelope; a conditional write reserves two) start its first attempt now under
    /// `policy`? The same deadline test the verb applies before it sends, lease bound included, not its
    /// fence check. A caller with a deadline of its own asks first, so its running out of time is its own
    /// error and not the verb's retry-later give-up.
    bool oneAttemptFits(const Retry & policy) const;
    /// The same, before an absolute `deadline_ms` and without any lease bound.
    bool oneAttemptFitsBefore(uint64_t deadline_ms) const;

    /// `OnMemoryLimit::Propagate` makes a `MEMORY_LIMIT_EXCEEDED` from an admitted attempt escape at once: the
    /// reader that hit its own memory limit gains nothing from the loop replaying the GET until the window ends.
    /// Only a read that loads data for its caller may ask; settlement and maintenance reads keep reissuing.
    std::optional<Object> read(const String & key, const Retry & policy, OnMemoryLimit on_memory_limit = OnMemoryLimit::Reissue);
    std::optional<Meta>   head(const String & key, const Retry & policy);
    ListPage               list(const String & prefix, const String & cursor, size_t limit, const Retry & policy);
    /// The store returns at most 1000 keys per request, and a page needs one key more than its size to prove
    /// the prefix continues, so a page and its sentinel fit one store response.
    static constexpr size_t kCasListPageKeys = 999;
    /// Walks every key under `prefix` exactly once. The policy governs EACH PAGE, not the walk: a walk
    /// is an unbounded number of requests, and a silently truncated enumeration is the error a
    /// coverage record exists to prevent. `on_page_fetched` fires once per page DELIVERED; a page that
    /// took several reissues still fires once. `before_next_page` runs before each request after the first; it
    /// throws to end the walk, which a growing prefix would otherwise keep going.
    void forEachListedKey(const String & prefix, const ListedKeyFn & fn, const Retry & per_page,
                          size_t page_limit = kCasListPageKeys, const std::function<void()> & on_page_fetched = {},
                          const std::function<void()> & before_next_page = {});
    Removal remove(const String & key, const Etag & seen, const Retry & policy);
    /// `head` then `remove` of what it saw, repeating on `Mismatch`. `Gone` when the key is already
    /// absent; never returns `Mismatch` -- under `once`, where there is no reissue to resolve one, a
    /// `Mismatch` is the retry-later throw the read verbs use when their policy is exhausted.
    Removal removeCurrent(const String & key, const Retry & policy);
    /// `removeCurrent` that also says whether its first `head` found the key. `Gone` after a found key means the key
    /// went away meanwhile: a delete of this call whose answer was lost and was reissued, or a concurrent remover.
    struct CurrentRemoval
    {
        Removal removal;
        bool found_at_start;
    };
    CurrentRemoval removeCurrentFound(const String & key, const Retry & policy);
    /// Deletes ONE chunk of up to `kBulkDeleteMaxKeys` write-once keys as one request under the
    /// policy: admission, fence, budget, deadline, backoff and reissue exactly as `remove`. A reissue
    /// resends the whole chunk; a key the failed attempt already deleted is absent, and absence is
    /// success. Throws when the policy is exhausted. More keys than the cap is a caller bug: the
    /// consumer chunks, so that every chunk that succeeded is recorded before a later one can fail.
    void removeManyWriteOnce(const std::vector<WriteOnceKey> & keys, const Retry & policy);

    /// The last prefix submitted can be shorter than the original request, even on failure. A throw
    /// never confirms a position. Only policy exhaustion with a transient failure of the current
    /// prefix is evidence about its size. An owner or admission refusal takes precedence.
    struct PrefixDeleteObservation
    {
        enum class Stop : uint8_t { None, PolicyExhausted, FenceLost, NoBudgetLease, Cancelled, Refused, Unsupported, LocalFailure };

        Stop stop = Stop::None;
        size_t submitted_keys = 0;
        uint64_t attempts = 0;
        uint64_t last_attempt_us = 0;
        bool transient_failure = false;
    };

    /// Retry within one policy window. Only an admitted ordinary retry of a multi-key request
    /// asks for a shorter prefix. Erase the suffix from the caller's scratch vector and return
    /// the number of acknowledged positions. Neither callback escapes this synchronous call.
    size_t removeWriteOncePrefix(
        std::vector<WriteOnceKey> & keys, const Retry & policy, PrefixDeleteObservation & observation,
        const std::function<size_t()> & shorter_prefix, const std::function<uint64_t()> & mono_us_fn);
    /// `answered`, when given, gets one entry per key of `removals`: the outcome a reply gave that key, or nullopt. It is
    /// filled on a throw too, so a caller that sent one attempt keeps what the reply settled.
    std::vector<Removal> removeManyByConditional(
        const std::vector<ConditionalRemove> & removals, const Retry & policy, ConditionalDeleteAttemptStats * stats = nullptr,
        std::vector<std::optional<Removal>> * answered = nullptr);
    /// The one primitive that reports failure as a value, so the policy reissues on the OUTCOME:
    /// `Indeterminate` is retried, the four authoritative outcomes return at once, and an
    /// `Indeterminate` that outlives the bound is returned rather than thrown. A lost fence or a spent
    /// lease budget throws at any point, and so does a deadline reached before the first probe.
    SentinelProbeResult probeSentinel(const String & key, const Retry & policy);
    /// The OPEN is under the policy; the body is the SDK's.
    std::unique_ptr<ReadBuffer> stream(const String & key, const Retry & policy);
    /// The INITIATION is under the policy; the transfer is the SDK's.
    void publish(const BlobPublishRequest & request, const Retry & policy);

    WriteResult create(const String & key, const String & bytes, const Retry & policy);
    WriteResult replace(const String & key, const String & bytes, const Etag & seen, const Retry & policy);
    /// Read, decide, write; on a conflict, pause, read again and re-decide on that read. `decide`
    /// returning nullopt is `Declined`.
    WriteResult readModifyWrite(const String & key, const DecideOnObject & decide, const Retry & policy);
    /// The same loop over `head`, settling a refused precondition with a `head` too. Proving that an
    /// ambiguous attempt landed needs the bytes, so that one path does read a body; either way the verb
    /// reports a `Meta` and never an `Object`.
    WriteResult readModifyWriteOnPresence(const String & key, const DecideOnMeta & decide, const Retry & policy);

private:
    friend bool probeConditionalBatchDelete(CasOperation & op, const String & probe_prefix, const ConditionalRemove & absent_key);

    enum class ConditionalDeletePurpose { Remove, Probe };
    std::vector<Removal> removeManyByConditional(
        const std::vector<ConditionalRemove> & removals, const Retry & policy, ConditionalDeletePurpose purpose,
        ConditionalDeleteAttemptStats * stats, std::vector<std::optional<Removal>> * answered = nullptr);
    std::vector<Backend::RawConditionalRemove> prepareRawRemovals(const std::vector<ConditionalRemove> & removals) const;

    friend class CasRequests;
    /// The lane waits on this operation's own admission and reads and writes through its verbs; it
    /// needs the gate, the reservation, the resolve read and the give-up helpers, never the transport.
    friend class CasHotKeys;

    CasOperation(CasRequests & owner_, uint64_t admitted_generation_, Liveness liveness_,
                 std::function<void(uint64_t)> own_sleep_ms_ = {})
        : owner(owner_), admitted_generation(admitted_generation_), liveness(std::move(liveness_))
        , own_sleep_ms(std::move(own_sleep_ms_))
    {
    }

    void sleep(uint64_t ms) { own_sleep_ms ? own_sleep_ms(ms) : owner.sleep_ms(ms); }

    enum class Gate : uint8_t { Ok, FenceLost, NoBudget };
    /// The admission point: the fence for `needed_ms` from now, then the caller's own facts.
    Gate gate(uint64_t needed_ms) const;

    /// Everything ONE logical write call accumulates. `attempts_sent`, `sent_any`, `last_seen`,
    /// `reissues` and `refresh_attempted` outlive each attempt and, for `readModifyWrite`, each inner
    /// write, so a `GaveUp` reports what the whole call did rather than what its last attempt did.
    struct WriteState
    {
        uint32_t attempts_sent = 0;
        bool sent_any = false;
        /// The one field that belongs to the INNER write instead: `any_ambiguous` tracks whether an attempt
        /// of this inner write ended without proof of whether it applied. Its attempts send the same bytes.
        /// Once a settling read shows that the original precondition no longer holds, the engine treats
        /// matching bytes as evidence of commitment. A `Conflict` after an ambiguous attempt means the
        /// settling read found the original precondition no longer held and found no matching bytes. A
        /// credential refusal does not introduce ambiguity for the refused attempt.
        bool any_ambiguous = false;
        Observation last_seen = NotObserved{};
        uint32_t reissues = 0;
        /// The current run of consecutive clean lost races, which sets the length of the conflict pause.
        uint32_t clean_conflicts = 0;
        bool refresh_attempted = false;
        /// An operation of this call failed and saw its query stopped: a write attempt, its settling read, or the
        /// pause before a reissue. The call starts no further discretionary request, also after a settled conflict.
        bool observed_stop = false;
        /// Under `Retry::attempt_spacing_ms`: that spacing, and when the latest attempt was sent.
        struct Spacing
        {
            uint64_t spacing_ms = 0;
            uint64_t attempt_started_ms = 0;
        };
        std::optional<Spacing> spacing;
    };

    /// Why a read-class request stopped without an answer. Every give-up below throws the same
    /// `NETWORK_ERROR`, so a caller that SWALLOWS the exception -- only the resolve read does -- cannot
    /// recover from it which bound refused, and reporting a lease refusal as a policy deadline is the
    /// confusion `GaveUp::Source` exists to prevent. `PolicyExhausted` names the `Retry` bound, whose
    /// own source is `Bound::source`.
    enum class ReadStop : uint8_t { FenceLost, NoBudgetLease, PolicyExhausted };
    /// What refuses the next attempt of a read-class request bound to `bound`, if anything: the fence, the lease
    /// budget for one request envelope, then the bound itself.
    std::optional<ReadStop> refusedReadAttempt(const Retry::Bound & bound) const;

    /// What the resolve read saw, and why it stopped when it saw nothing. `stop` is set ONLY when a
    /// bound refused; a read that failed at the transport leaves it empty, and that is the one case
    /// `NotObserved` is still the whole story. `source` is the source of the read's own bound.
    struct Resolved
    {
        Observation seen;
        std::optional<ReadStop> stop;
        GaveUp::Source source = GaveUp::Source::Policy;
        /// The read failed and saw its query stopped.
        bool observed_stop = false;
    };

    /// An ordinary transport failure can justify shortening a retry. The fuse and a credential
    /// refresh keep the same request. The caller clears the flag when it settles that request.
    struct ReadRetryFeedback
    {
        bool transient_failure = false;
        bool cancelled = false;
        bool refused = false;
    };

    /// One read-class request under the policy: admission, attempt, classification, jittered reissue,
    /// all within the window it binds at its start. Returns whatever `once` returns, or throws -- the
    /// read surface reports failure by exception.
    template <typename Fn>
    auto readLoop(std::string_view verb, const String & subject, const Retry & policy,
                  Fn && once, OnMemoryLimit on_memory_limit = OnMemoryLimit::Reissue, ReadRetryFeedback * feedback = nullptr);

    std::optional<Object> readUnder(const String & key, const Retry & policy,
                                    OnMemoryLimit on_memory_limit = OnMemoryLimit::Reissue);
    std::optional<Meta>   headUnder(const String & key, const Retry & policy);
    ListPage               listUnder(const String & prefix, const String & cursor, size_t limit, const Retry & policy);
    Removal               removeUnder(const String & key, const String & expected_value, const Retry & policy);

    /// How a write settles a REFUSED PRECONDITION, which needs only to know what is at the key. An
    /// ambiguous attempt always reads the body, whichever this says, because only the bytes can prove
    /// the attempt landed.
    enum class ResolveWith : uint8_t { Body, Presence };

    /// The write engine: one call, any policy. `Committed` and `Conflict` are proven by an exact read
    /// or by the reissue's own 2xx before they are reported; an attempt whose transport error named a
    /// failed connection is reissued before its read. `Refused`, `Declined` and `GaveUp` report what
    /// the store or the bounds said. The window bound at entry governs every send of these bytes; the
    /// read that settles an attempt is a request of its own and binds its own window from `policy`.
    /// What a clean refused precondition (no attempt of this call left unanswered) returns. `ReturnUnobserved`
    /// skips the settling read and returns `Conflict{NotObserved}`, for a caller that pauses and reads again
    /// before its next decision, which would overwrite that read unused.
    enum class OnCleanRefusal : uint8_t { Settle, ReturnUnobserved };

    WriteResult writeLoop(const String & key, const String & bytes, const std::optional<Etag> & expected,
                          const Retry & policy, WriteState & state, ResolveWith resolve_refusal_with,
                          OnCleanRefusal on_clean_refusal = OnCleanRefusal::Settle);
    /// The resolve read: an exact read (a `HEAD` for `Presence`) under its own window from `policy`, reporting
    /// what it saw and, when it saw nothing, which of its bounds stopped it. A stopped owner's failure is
    /// `NotObserved` only when a bound refused the read or inside `owed`; otherwise it propagates.
    Resolved observe(const String & key, const Retry & policy, ResolveWith what = ResolveWith::Body);
    /// The read that settles this inner write's latest attempt, run `owed`. A body read once an attempt is ambiguous.
    Resolved settlingRead(const String & key, const Retry & policy, const WriteState & state, ResolveWith resolve_refusal_with);
    /// What the settling read proves: `Committed`, `Conflict` or the bound that refused it. Nullopt
    /// when a resend under the same precondition could still apply.
    std::optional<WriteResult> adjudicate(const Resolved & resolved, const String & bytes, const std::optional<Etag> & expected,
                                          WriteState & state, const Retry::Bound & write_bound);

    WriteResult postCommit(Etag inc, bool resolved_by_read, WriteState & state, const Retry::Bound & bound);
    GaveUp gaveUp(GaveUp::Why why, GaveUp::Source source, WriteState & state) const;
    /// The bound that refused the resolve read, reported as the outcome it actually is.
    WriteResult gaveUpForReadStop(ReadStop stop, GaveUp::Source source, WriteState & state) const;
    /// A resolve read that produced nothing. The fence is NOT resampled: a second sample reports a
    /// state the read never saw, which is how a lease refusal used to be reported as a policy deadline.
    WriteResult gaveUpAfterFailedObservation(const Resolved & resolved, WriteState & state) const;
    /// The loops' answer after their last allowed decision lost its race.
    WriteResult gaveUpAfterDecisionCap(WriteState & state, const Retry & policy) const;

    /// Why a pause between decisions ended the call.
    /// `QueryStopped` follows only `PauseAfter::Failure`.
    enum class PauseStop : uint8_t { FenceLost, NoBudget, Lease, OutsideCap, QueryStopped };
    /// What the pause follows. A query's stop is consulted only after a failure: a conflict is an answer,
    /// and the work after it proceeds for a killed query as on plain S3.
    enum class PauseAfter : uint8_t { Conflict, Failure };
    /// The pause between two decisions: admission for the pause, then the policy's explicit lease and outside cap,
    /// then the sleep, then admission, lease and cap again so no `decide` runs past them. It consults
    /// no window: the next decision's requests bind their own when they are sent. With `zero_is_no_pause`, a
    /// pause of 0 ms runs the checks once and neither records nor sleeps. A null `record` records nothing.
    std::optional<PauseStop> pauseUnderPolicy(uint64_t ms, const Retry & policy, PauseAfter after, void (*record)(),
                                              bool zero_is_no_pause = false);
    /// `pauseUnderPolicy` reported as a give-up. A value means the call ended; nullopt means
    /// `decide` may run again.
    std::optional<GaveUp> pauseBetweenDecisions(uint64_t ms, WriteState & state, const Retry & policy, PauseAfter after,
                                                void (*record)() = detail::recordReissue, bool zero_is_no_pause = false);
    /// The read-modify-write loops' step after a lost decision: the decision cap, else the pause before the next
    /// decision. A value means the call ended.
    std::optional<WriteResult> pauseAfterConflict(uint32_t decisions, WriteState & state, const Retry & policy);
    /// The loop behind `readModifyWrite` (`Seen = Object`, GET) and `readModifyWriteOnPresence` (`Seen = Meta`, HEAD).
    template <typename Seen>
    WriteResult readModifyWriteImpl(const String & key, const std::function<std::optional<String>(const std::optional<Seen> &)> & decide,
                                    const Retry & policy);
    /// How the read-modify-write loops' write of decision number `decisions` answers a clean refusal.
    static OnCleanRefusal onCleanRefusalBefore(uint32_t decisions, const Retry & policy);
    /// The caller may send another attempt.
    struct ResumeAfterPause {};
    /// A query stopped in the pause and vetoes the next attempt; the pause also set `state.observed_stop`.
    struct QueryVetoedResend {};
    /// How a gated pause ended: resume, a query's veto, or the call's outcome.
    using PauseOutcome = std::variant<ResumeAfterPause, QueryVetoedResend, WriteResult>;
    /// The shared shape behind every gated pause below: admission for `envelopes` attempt reservations
    /// plus `pause_ms`, the deadline check, the counter this pause records itself under, then the sleep
    /// -- called even with a zero `pause_ms` UNLESS `should_sleep` is false, which is reserved for the
    /// fuse's zero-pause reissue (a pace of "no pause", not "a zero-length one").
    PauseOutcome gatedPause(uint64_t pause_ms, uint32_t envelopes, WriteState & state,
                            const Retry::Bound & bound, void (*record)(), bool should_sleep);
    /// Admission, then the jittered sleep. Under `WriteState::spacing` this and the two siblings below
    /// sleep `reissuePause` instead. Only a write's own reissues use these, with the write's own bound.
    PauseOutcome pauseAndReissue(WriteState & state, const Retry::Bound & bound);
    /// The sibling for a failure text that named a failed connection. The same admission and the same
    /// reservation, a flat `kConnectHintPauseMs` sleep, and `state.reissues` untouched.
    PauseOutcome pauseFlat(WriteState & state, const Retry::Bound & bound);
    /// The sibling for a first-attempt fuse timeout: the same admission and the same reservation, NO
    /// sleep at all, and `state.reissues` untouched -- the fuse is a connection-quality answer about a
    /// fresh connection, not a store fault, so nothing here is paced against it.
    PauseOutcome reissueAtOnce(WriteState & state, const Retry::Bound & bound);
    /// The pause before a write reissue: `unspaced_ms`, or `Retry::pauseAfterAttempt` under `state.spacing`.
    uint64_t reissuePause(const WriteState & state, uint64_t unspaced_ms) const;

    /// `sleep_ms` plus `envelopes` attempt reservations, saturating.
    uint64_t reservedFor(uint64_t sleep_ms, uint32_t envelopes) const;
    /// Is there room to START something needing `needed_ms` before the bound? The guarantee is on the
    /// start side: nothing is begun that could not finish inside it.
    bool fits(uint64_t needed_ms, const Retry::Bound & bound) const;

    /// One failed read-class attempt, classified. A credential failure is refreshed HERE so the reissue
    /// signs with the new client, at most once per call -- `refresh_attempted` is the caller's, and a
    /// second credential failure under the same call is classified as if no refresh were available.
    /// `refreshed` is set true only when THIS call installed new credentials, mirroring the write
    /// loop's own local of the same name, so the caller can keep a credential reissue from also
    /// inflating a counter whose text it happens to match. TRUE means the failure must surface unchanged.
    bool refreshAndClassifyReadFault(const std::exception & e, bool & refresh_attempted, bool & refreshed);

    /// Each records its cause in `last_read_stop` before throwing, so the resolve read can report it.
    [[noreturn]] void giveUpReadFenceLost(std::string_view verb, const String & subject, std::string_view when);
    [[noreturn]] void giveUpReadNoBudget(std::string_view verb, const String & subject, std::string_view what);
    /// `last_failure`, when given, is named in the message: the deadline alone does not say what the store answered.
    [[noreturn]] void giveUpReadDeadline(std::string_view verb, const String & subject,
                                         GaveUp::Source source, uint32_t attempts_made,
                                         const std::exception_ptr & last_failure = nullptr);

    CasRequests & owner;
    uint64_t admitted_generation;
    Liveness liveness;
    std::function<void(uint64_t)> own_sleep_ms;
    /// Written immediately before a read-class give-up throws, cleared and read only by the resolve
    /// read that swallows it. Every other caller lets the exception carry the verdict.
    std::optional<ReadStop> last_read_stop;
    /// The source of the bound the latest read-class request was given, for the same reader.
    GaveUp::Source last_read_source = GaveUp::Source::Policy;
    uint32_t last_read_attempts = 0;
    RequestObserver observer;
};

template <typename Fn>
auto CasOperation::readLoop(std::string_view verb, const String & subject, const Retry & policy,
                            Fn && once, OnMemoryLimit on_memory_limit, ReadRetryFeedback * feedback)
{
    const Retry::Bound bound = owner.bindPolicy(policy);
    const GaveUp::Source source = bound.source == Retry::Bound::Source::Lease ? GaveUp::Source::Lease : GaveUp::Source::Policy;
    last_read_source = source;
    last_read_attempts = 0;
    bool refresh_attempted = false;
    uint64_t attempt_started_ms = 0;
    std::exception_ptr last_failure;
    /// Two counters, deliberately kept separate: `attempt_no` is the PHYSICAL attempt count handed to
    /// the transport (so a reissue is seen as attempt >= 2); `ordinary_reissues` is the
    /// exponential-backoff index. They advance together on an ordinary failure, but the first-attempt
    /// fuse below advances `attempt_no` alone (no backoff pause) so a following ordinary failure's
    /// backoff still starts from `backoff(1)`, undisturbed.
    for (uint32_t attempt_no = 1, ordinary_reissues = 0;; ++attempt_no)
    {
        /// Not before the first attempt: a healthy read is never refused, as on a plain S3 disk.
        if (attempt_no > 1)
        {
            if (feedback)
                feedback->cancelled = true;
            throwIfBackgroundStopped();
            if (feedback)
                feedback->cancelled = false;
        }
        if (const std::optional<ReadStop> refused = refusedReadAttempt(bound))
        {
            switch (*refused)
            {
                case ReadStop::FenceLost:       giveUpReadFenceLost(verb, subject, "before the request");
                case ReadStop::NoBudgetLease:   giveUpReadNoBudget(verb, subject, "for one more request");
                case ReadStop::PolicyExhausted: giveUpReadDeadline(verb, subject, source, attempt_no - 1, last_failure);
            }
        }

        last_read_attempts = attempt_no;
        if (policy.attempt_spacing_ms)
            attempt_started_ms = owner.now_ms();
        try
        {
            return owner.withTransportAccess(attempt_no, [&](auto & access) { return once(access); });
        }
        catch (const std::exception & e)
        {
            /// A local fault surfaces unchanged, as in the write loop; a query's stored cause can carry any code.
            if (!isStoreAnswer(e) && !isQueryStoredCause(std::current_exception()))
                throw;
            /// Checked even inside `owed`, before classifying: a stopped owner's failure is not reissued. A background
            /// owner reports its verdict; a stopped query keeps the failure, as on a plain S3 disk.
            if (auto stop = backgroundStopRequested())
            {
                if (feedback)
                    feedback->cancelled = true;
                std::rethrow_exception(stop);
            }
            if (queryStopRequested())
            {
                if (feedback)
                    feedback->cancelled = true;
                if (!refresh_attempted && !policy.single_attempt && isRefreshableCredentialError(e)
                    && !isQueryStoredCause(std::current_exception()))
                    detail::throwVetoedCredentialRetry(verb, subject, e);
                throw;
            }
            if (observer.on_failure && verb == "read" && isStoreAnswer(e))
                observer.on_failure("GET", subject, e);
            if (on_memory_limit == OnMemoryLimit::Propagate && isMemoryLimitExceeded(e))
                throw;
            bool refreshed = false;
            if (refreshAndClassifyReadFault(e, refresh_attempted, refreshed))
            {
                if (feedback)
                    feedback->refused = true;
                throw;
            }
            const bool fuse = isFirstAttemptFuseTimeout(e, attempt_no);
            if (feedback && !fuse && !refreshed)
                feedback->transient_failure = true;
            if (policy.single_attempt)
            {
                if (feedback)
                    last_read_stop = ReadStop::PolicyExhausted;
                throw;
            }
            last_failure = std::current_exception();

            const auto admit_reissue = [&](uint64_t pause_ms)
            {
                const uint64_t needed = reservedFor(pause_ms, 1);
                switch (gate(needed))
                {
                    case Gate::FenceLost: giveUpReadFenceLost(verb, subject, "before the reissue");
                    case Gate::NoBudget:  giveUpReadNoBudget(verb, subject, "for the reissue");
                    case Gate::Ok: break;
                }
                if (!fits(needed, bound))
                    giveUpReadDeadline(verb, subject, source, attempt_no, last_failure);
                detail::recordReissue();
            };
            /// A first-attempt fuse is a connection-quality answer, not a store fault: re-check
            /// admission for the reissue alone and send it at once. `ordinary_reissues` stays put, so a
            /// following ordinary failure's backoff starts at `backoff(1)`, exactly as if this attempt
            /// had never happened.
            if (fuse)
            {
                admit_reissue(0);
                continue;
            }

            ++ordinary_reissues;
            const uint64_t pause_ms = policy.attempt_spacing_ms
                ? Retry::pauseAfterAttempt(*policy.attempt_spacing_ms, attempt_started_ms, owner.now_ms())
                : Retry::backoff(ordinary_reissues);
            admit_reissue(pause_ms);
            if (!sleepUnlessQueryStops(pause_ms, [this](uint64_t ms) { sleep(ms); }))
            {
                if (feedback)
                    feedback->cancelled = true;
                if (refreshed)
                    detail::throwVetoedCredentialRetry(verb, subject, e);
                throw;
            }
        }
    }
}

}
