#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasMountRuntime.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Common/Exception.h>
#include <Common/LockMemoryExceptionInThread.h>
#include <Common/ProfileEvents.h>
#include <Common/logger_useful.h>
#include <Common/setThreadName.h>
#include <Common/thread_local_rng.h>
#include <base/scope_guard.h>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <thread>
#include <type_traits>
#include <vector>

namespace DB
{
namespace ErrorCodes
{
    extern const int LOGICAL_ERROR;
}
}

namespace ProfileEvents
{
    extern const Event CASDisksIdentityLost;
    extern const Event CASDisksVanished;
    extern const Event CASMountLeasesLost;
    extern const Event CASMountRenewalDeadlineExceeded;
    extern const Event CASMountWritePauses;
    extern const Event CASMountRenewalRetries;
}

namespace DB::Cas
{

void reportMountRenewCompletion(const MountRenewResult & result) noexcept;
void configureMountRenewObservability(
    const String * server_root_id, const CasEventSink * event_sink, bool deferred) noexcept;

namespace
{
/// Wall-clock seconds since epoch — the `since` timestamp the lifecycle snapshot reports (spec §7). A
/// wall clock, deliberately unlike the fence's `CLOCK_BOOTTIME`: this is an operator-facing DateTime, not
/// an interval measured across a possible VM suspend.
int64_t wallClockNowSeconds()
{
    return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

/// For a handler whose exception must not escape. The arguments of `tryLogCurrentException` allocate in the
/// caller, outside its own memory-limit lock, so a direct call can throw out of the handler.
void logCurrentExceptionNoThrow(const char * message) noexcept
{
    try
    {
        LockMemoryExceptionInThread lock_memory_tracker(VariableContext::Global);
        tryLogCurrentException(getLogger("CasPool"), message);
    }
    catch (...)   // NOLINT(bugprone-empty-catch)
    {
    }
}
}

CasMountRuntime::CasMountRuntime(
    BackendPtr backend_ptr_,
    CasRequests & mount_requests_,
    CasRequests & lease_requests_,
    const Layout & layout_,
    MountConfig config_,
    String server_root_id_,
    const CasEventSink & event_sink_,
    CasRequestBudget cas_request_budget_,
    std::function<bool()> remount_attempt_)
    : backend_ptr(std::move(backend_ptr_))
    , mount_requests(mount_requests_)
    , lease_requests(lease_requests_)
    , layout(layout_)
    , config(std::move(config_))
    , server_root_id(std::move(server_root_id_))
    , event_sink(event_sink_)
    , cas_request_budget(cas_request_budget_)
    , remount_attempt(std::move(remount_attempt_))
{
}

uint64_t CasMountRuntime::bootMs()
{
#if defined(OS_DARWIN)
    constexpr clockid_t clock_id = CLOCK_MONOTONIC;
#else
    constexpr clockid_t clock_id = CLOCK_BOOTTIME;
#endif
    struct timespec ts{};
    clock_gettime(clock_id, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000 + static_cast<uint64_t>(ts.tv_nsec) / 1000000;
}

uint64_t CasMountRuntime::bootMsNow() const
{
    return config.boot_ms_fn ? config.boot_ms_fn() : bootMs();
}

void CasMountRuntime::waitSleep(uint64_t ms) const
{
    if (config.wait_sleep_fn)
        config.wait_sleep_fn(ms);
    else
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

bool CasMountRuntime::mayMutate() const
{
    return !mount_fence.lost.load(std::memory_order_acquire)
        && bootMsNow() < mount_fence.deadline_boot_ms.load(std::memory_order_acquire);
}

std::shared_ptr<const MountSlotOwnership> CasMountRuntime::slotOwnership() const
{
    std::lock_guard lock(driver_mutex);
    return mount_renewer ? mount_renewer->slotOwnership() : nullptr;
}

bool CasMountRuntime::slotHeldBy(const MountSlotOwnership & ownership, const Retry & policy, Liveness liveness) const
{
    /// A fresh read every call: an observation older than the caller's snapshot proves nothing about it.
    CasOperation op = mount_requests.admit(std::move(liveness));
    const std::optional<Object> slot = op.read(layout.mountKey(server_root_id), policy);
    return slot && ownership.holds(*slot);
}

void CasMountRuntime::tripMountLost()
{
    mount_fence.lost.store(true, std::memory_order_release);
    /// A durable-effect caller admitted under the incarnation this trip just ended must never conclude
    /// the fence is fine again just because a LATER `armMountFence` happens to re-arm it.
    fence_generation.fetch_add(1, std::memory_order_acq_rel);
    /// FORGET publishes terminal intent before tripping the fence. That deliberate decommission is not
    /// an operational loss/recovery generation and must not pass through the transient-loss accounting
    /// edge. Ordinary external or renewal loss has no terminal intent and retains the single CAS winner.
    if (!vanishedIntentPublished())
        (void)noteLeaseLost();
}

void CasMountRuntime::tripFenceWithoutOperationalLoss()
{
    mount_fence.lost.store(true, std::memory_order_release);
    fence_generation.fetch_add(1, std::memory_order_acq_rel);
}

void CasMountRuntime::checkFenceOrThrow(uint64_t admitted_generation) const
{
    /// Tell only what is known here. A tripped fence (or a bumped generation) means this node no
    /// longer holds the mount incarnation the caller was admitted under -- but this same guard trips for a
    /// transient lease blip AND for a deliberate terminal decommission (FORGET) or a lost identity, and this
    /// code cannot tell them apart. So the CONDITION must NOT promise recovery ("temporarily unreachable"
    /// would misdiagnose the terminal case); it names both possibilities and points at the authoritative
    /// lifecycle. The CLASS is the write plane's uniform transient one (its 32 sibling write-transient sites
    /// already mint it): under genuine ambiguity the refusal must be retried, never consumed as damage.
    if (!mayMutate() || fenceGeneration() != admitted_generation)
        throwCasTransientUnavailable(
            fmt::format("content-addressed pool '{}'", server_root_id),
            "mount fence tripped: the durable write is refused because the mount lease has too little time "
            "left (writes are paused and resume once the lease renewal is confirmed), or because this node "
            "no longer holds the mount incarnation it was admitted under -- either a lease loss the disk "
            "auto-recovers from, or a FORGET decommission / lost identity that does NOT recover; consult "
            "system.cas_disks (`state`, `state_detail`) for the disk before retrying");
}

Fence::Admit CasMountRuntime::admit(uint64_t admitted_generation, uint64_t needed_ms) const
{
    if (mount_fence.lost.load(std::memory_order_acquire) || fenceGeneration() != admitted_generation)
        return Fence::Admit::LostOrRearmed;
    const uint64_t now = bootMsNow();
    const uint64_t deadline = mount_fence.deadline_boot_ms.load(std::memory_order_acquire);
    if (now >= deadline)
        return Fence::Admit::NoBudget;
    /// Compared by subtraction rather than as the sum `needed_ms + margin`, which can wrap for an
    /// absurd configuration and then read as if there were room.
    const uint64_t remaining = deadline - now;
    if (needed_ms >= remaining || cas_request_budget.lease_safety_margin_ms >= remaining - needed_ms)
        return Fence::Admit::NoBudget;
    return Fence::Admit::Ok;
}

uint64_t CasMountRuntime::writeReservationMs() const
{
    const uint64_t envelope_ms = cas_request_budget.attemptEnvelopeMs();
    return envelope_ms > std::numeric_limits<uint64_t>::max() / 2 ? std::numeric_limits<uint64_t>::max() : 2 * envelope_ms;
}

bool CasMountRuntime::refAppendFenceOk() const
{
    /// A write and its settlement read, which is what `writeLoop` reserves, so a ref-log attempt is not
    /// started when it cannot plausibly finish, safety margin included, before the lease expires.
    return admit(fenceGeneration(), writeReservationMs()) == Fence::Admit::Ok;
}

std::optional<uint64_t> CasMountRuntime::writesPausedSinceBootMs() const
{
    if (lifecycle() != PoolLifecycle::Live || mount_fence.lost.load(std::memory_order_acquire) || refAppendFenceOk())
        return std::nullopt;
    const uint64_t deadline = mount_fence.deadline_boot_ms.load(std::memory_order_acquire);
    const uint64_t reservation_ms = writeReservationMs();
    const uint64_t closing_ms = reservation_ms > std::numeric_limits<uint64_t>::max() - cas_request_budget.lease_safety_margin_ms
        ? std::numeric_limits<uint64_t>::max()
        : reservation_ms + cas_request_budget.lease_safety_margin_ms;
    return deadline > closing_ms ? deadline - closing_ms : 0;
}

std::optional<uint64_t> CasMountRuntime::writeAdmissionRemainingMs() const
{
    if (mount_fence.lost.load(std::memory_order_acquire))
        return 0;
    const uint64_t deadline = mount_fence.deadline_boot_ms.load(std::memory_order_acquire);
    if (deadline == std::numeric_limits<uint64_t>::max())
        return std::nullopt;
    const uint64_t now = bootMsNow();
    if (now >= deadline)
        return 0;
    const uint64_t reservation_ms = writeReservationMs();
    const uint64_t closing_ms = reservation_ms > std::numeric_limits<uint64_t>::max() - cas_request_budget.lease_safety_margin_ms
        ? std::numeric_limits<uint64_t>::max()
        : reservation_ms + cas_request_budget.lease_safety_margin_ms;
    const uint64_t remaining = deadline - now;
    return remaining > closing_ms ? remaining - closing_ms : 0;
}

void CasMountRuntime::countWritePause() const
{
    const uint64_t deadline = mount_fence.deadline_boot_ms.load(std::memory_order_acquire);
    if (!writesPausedSinceBootMs())
        return;
    /// A fence lost after the check above, or a renewal that moved the deadline during it, makes the verdict
    /// stale or not a short-lease pause; the next call decides.
    if (mount_fence.lost.load(std::memory_order_acquire)
        || mount_fence.deadline_boot_ms.load(std::memory_order_acquire) != deadline)
        return;
    /// Monotonic, so a delayed observation of an older deadline cannot count it again. No trace collection:
    /// callers are a renewal attempt, which can hold driver locks, and the metrics thread.
    uint64_t counted = write_pause_counted_deadline.load(std::memory_order_relaxed);
    while (counted < deadline)
    {
        if (write_pause_counted_deadline.compare_exchange_weak(counted, deadline, std::memory_order_relaxed))
        {
            ProfileEvents::incrementNoTrace(ProfileEvents::CASMountWritePauses);
            return;
        }
    }
}

void CasMountRuntime::warnOnceIfWritesPaused()
{
    countWritePause();
    const std::optional<uint64_t> paused_at = writesPausedSinceBootMs();
    if (!paused_at || writes_paused_warned.exchange(true, std::memory_order_relaxed))
        return;
    std::optional<String> last_error;
    {
        std::lock_guard lock(renewal_progress_mutex);
        last_error = renewal_progress.last_error;
    }
    const uint64_t now = bootMsNow();
    /// Written at the first attempt after the pause began, so a renewal stuck in a request reports late;
    /// the age says by how much.
    LOG_WARNING(getLogger("CasPool"),
        "CAS mount lease of '{}' under writer_epoch {} has too little time left for a write: writes are paused "
        "since {} ms ago and resume once the renewal, which keeps retrying, is confirmed with enough lease left. "
        "Last renewal error: {}",
        server_root_id, liveWriterEpoch(), now > *paused_at ? now - *paused_at : 0, last_error.value_or("none"));
}

void CasMountRuntime::setMountDeadline(uint64_t deadline_boot_ms)
{
    mount_fence.deadline_boot_ms.store(deadline_boot_ms, std::memory_order_release);
}

void CasMountRuntime::armMountFence(uint64_t deadline_boot_ms)
{
    mount_fence.deadline_boot_ms.store(deadline_boot_ms, std::memory_order_release);
    writes_paused_warned.store(false, std::memory_order_relaxed);
    /// A fresh lease incarnation is a fresh generation too: a durable-effect caller admitted under the
    /// PRIOR incarnation must re-check and abort rather than ride this re-arm through.
    fence_generation.fetch_add(1, std::memory_order_acq_rel);
    if (arm_mount_fence_interposition_hook_for_test)
        arm_mount_fence_interposition_hook_for_test();
    /// Open the gate LAST. A caller that observes `lost == false` with acquire semantics must also see
    /// the fresh generation; publishing the latch first exposes one admission window in which the dead
    /// generation looks live again.
    mount_fence.lost.store(false, std::memory_order_release);
}

uint64_t CasMountRuntime::minActive()
{
    std::lock_guard lk(builds_mutex);
    return active_build_seqs.empty() ? next_build_seq : *active_build_seqs.begin();
}

uint64_t CasMountRuntime::peekNextBuildSeq()
{
    std::lock_guard lk(builds_mutex);
    return next_build_seq;
}

void CasMountRuntime::renewWatermarkOnce()
{
    auto call = admitRenewerCall(RenewalDriverState::Dormant, RenewalDriverState::DirectCall);
    (void)renewRenewerOnce(
        std::move(call),
        RenewalDriverState::DirectCall,
        /*propagate_failure=*/true,
        /*worker_call=*/false);
}

uint64_t CasMountRuntime::allocateBuildSeq()
{
    std::lock_guard lk(builds_mutex);
    const uint64_t s = next_build_seq++;
    active_build_seqs.insert(s);
    return s;
}

void CasMountRuntime::registerInflightBuild(uint64_t seq, const PartWriteTxnPtr & build)
{
    /// The caller owns the build's shared pointer. Keep only a weak reference here so the registry does
    /// not extend the build lifetime; publication, abandonment, or destruction removes the entry.
    std::lock_guard lk(builds_mutex);
    inflight_builds[seq] = build;
}

void CasMountRuntime::retireBuildSeq(uint64_t seq)
{
    std::lock_guard lk(builds_mutex);
    active_build_seqs.erase(seq);
    inflight_builds.erase(seq);
}

void CasMountRuntime::cancelInflightBuildsForNamespace(const RootNamespace & ns)
{
    /// The removal callback is invoked only after the namespace-removal transaction is durable. Keep
    /// cancellation outside `builds_mutex`; `cancelForNamespaceRemoval` changes the build's atomic
    /// cancellation state and does not require the registry lock.
    std::vector<PartWriteTxnPtr> builds_to_check;
    {
        std::lock_guard lk(builds_mutex);
        for (const auto & entry : inflight_builds)
            if (auto build = entry.second.lock())
                builds_to_check.push_back(std::move(build));
    }
    for (const auto & build : builds_to_check)
        build->cancelForNamespaceRemoval(ns);
}

void CasMountRuntime::mintRandomProcessEpoch()
{
    /// Mint a nonzero equality-only identity. Keep it away from the zero/unarmed and UINT64_MAX/retired
    /// sentinels; 52 random bits are sufficient for the expected collision risk of this token.
    constexpr uint64_t EPOCH_MASK = (1ULL << 52) - 1;
    process_epoch.store(
        (thread_local_rng() ^ (static_cast<uint64_t>(thread_local_rng()) << 32)) & EPOCH_MASK,
        std::memory_order_relaxed);
    if (process_epoch.load(std::memory_order_relaxed) == 0)
        process_epoch.store(1, std::memory_order_relaxed);
}

void CasMountRuntime::setProcessEpoch(uint64_t v, std::memory_order order)
{
    process_epoch.store(v, order);
}

void CasMountRuntime::setLiveWriterEpoch(uint64_t writer_epoch, uint64_t last_unclean_epoch)
{
    /// The marker goes first: a reader that sees the new epoch then sees its marker. The reverse order would let a
    /// new epoch pair with the old, lower marker, and recovery would skip a tombstone it needs.
    live_last_unclean_epoch.store(last_unclean_epoch, std::memory_order_release);
    live_writer_epoch.store(writer_epoch, std::memory_order_release);
}

LiveEpochPair CasMountRuntime::liveEpochPair() const
{
    /// The epoch first, the mirror of `setLiveWriterEpoch`. An old epoch can pair with a newer, higher marker, which
    /// costs only a tombstone write.
    const uint64_t writer_epoch = live_writer_epoch.load(std::memory_order_acquire);
    return LiveEpochPair{.writer_epoch = writer_epoch, .last_unclean_epoch = live_last_unclean_epoch.load(std::memory_order_acquire)};
}

CasMountRuntime::DriverLease::DriverLease(CasMountRuntime & runtime_, RenewalDriverState active_)
    : runtime(runtime_)
    , active(active_)
{
}

bool CasMountRuntime::renewalWorkerMayRenew() const
{
    return renewal_driver_state == RenewalDriverState::WorkerIdle
        && mount_renewer
        && mount_renewer->state() == MountLeaseRenewerState::Active;
}

CasMountRuntime::DriverLease::~DriverLease()
{
    if (finished)
        return;
    std::lock_guard lock(runtime.driver_mutex);
    if (runtime.workers_stop_requested)
        runtime.renewal_driver_state = RenewalDriverState::Stopping;
    else if (active == RenewalDriverState::WorkerCall
             && runtime.renewal_driver_state == RenewalDriverState::ParkRequested)
        runtime.renewal_driver_state = RenewalDriverState::Parked;
    else if (active == RenewalDriverState::WorkerCall)
        runtime.renewal_driver_state = RenewalDriverState::WorkerIdle;
    else if (active == RenewalDriverState::RemountCall)
        runtime.renewal_driver_state = RenewalDriverState::Parked;
    else
        runtime.renewal_driver_state = RenewalDriverState::Dormant;
    runtime.driver_cv.notify_all();
}

RenewalDriverState CasMountRuntime::DriverLease::finish(
    RenewalDriverState ordinary_destination,
    const MountRenewResult * result)
{
    std::lock_guard lock(runtime.driver_mutex);
    /// Published before the driver leaves the call, so a remount cannot arm a new epoch between this
    /// renewal's commit and its deadline. The renewer cannot change meanwhile: `installRenewer` requires
    /// a dormant or parked driver.
    if (result && result->outcome == MountRenewOutcome::Committed)
        runtime.publishRenewedDeadline(result->attempt_start_boot_ms);
    if (runtime.workers_stop_requested)
        runtime.renewal_driver_state = RenewalDriverState::Stopping;
    else if (active == RenewalDriverState::WorkerCall
             && runtime.renewal_driver_state == RenewalDriverState::ParkRequested)
        runtime.renewal_driver_state = RenewalDriverState::Parked;
    else
        runtime.renewal_driver_state = ordinary_destination;
    if (result && result->outcome == MountRenewOutcome::Terminal)
    {
        if (runtime.renewal_driver_state == RenewalDriverState::WorkerIdle
            || active == RenewalDriverState::DirectCall)
        {
            runtime.tripMountLost();
            runtime.schedule_remount_calls_for_test.fetch_add(1, std::memory_order_relaxed);
            if (runtime.config.background_watermark
                && !runtime.workers_stop_requested
                && !runtime.remountTerminal())
            {
                ++runtime.remount_requested_generation;
                if (active == RenewalDriverState::WorkerCall)
                    runtime.renewal_driver_state = RenewalDriverState::Parked;
            }
        }
        else if (runtime.renewal_driver_state == RenewalDriverState::Stopping
                 || active == RenewalDriverState::StartupCall)
        {
            runtime.tripFenceWithoutOperationalLoss();
        }
    }
    finished = true;
    runtime.driver_cv.notify_all();
    return runtime.renewal_driver_state;
}

CasMountRuntime::AdmittedRenewerCall CasMountRuntime::admitRenewerCall(
    RenewalDriverState required,
    RenewalDriverState active)
{
    std::lock_guard lock(driver_mutex);
    if (active == RenewalDriverState::DirectCall && config.background_watermark)
        throw Exception(
            ErrorCodes::LOGICAL_ERROR,
            "CAS mount runtime: direct renewal is disabled when background ownership is configured");
    if (renewal_driver_state != required)
        throw Exception(
            ErrorCodes::LOGICAL_ERROR,
            "CAS mount runtime: renewal driver is not admitted from the required state");
    if (!mount_renewer)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS mount runtime: renewal without a renewer");
    if (mount_renewer->state() != MountLeaseRenewerState::Active)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS mount runtime: renewal requires an Active renewer");
    MountLeaseRenewer * renewer = mount_renewer.get();
    auto lease = std::make_unique<DriverLease>(*this, active);
    renewal_driver_state = active;
    driver_cv.notify_all();
    return AdmittedRenewerCall{std::move(lease), renewer};
}

void CasMountRuntime::installRenewer(
    UInt128 our_uuid,
    uint64_t writer_epoch,
    uint64_t last_unclean_epoch,
    const std::function<uint64_t()> & now_ms)
{
    auto replacement = std::make_unique<MountLeaseRenewer>(
        mount_requests, lease_requests, layout, server_root_id, our_uuid, writer_epoch, last_unclean_epoch,
        config.mount_lease_ttl_ms, now_ms,
        [this] { return minActive(); },
        CasEventSink([this](CasEvent e) { emitEvent(std::move(e)); }, [this] { return static_cast<bool>(event_sink); }),
        std::chrono::milliseconds(cas_request_budget.lease_safety_margin_ms),
        [this] { return bootMsNow(); });

    std::lock_guard lock(driver_mutex);
    if (renewal_driver_state != RenewalDriverState::Dormant
        && renewal_driver_state != RenewalDriverState::Parked)
        throw Exception(
            ErrorCodes::LOGICAL_ERROR,
            "CAS mount runtime: renewer replacement requires Dormant or Parked renewal ownership");
    mount_renewer = std::move(replacement);
}

uint64_t CasMountRuntime::startRenewer()
{
    RenewalDriverState active;
    RenewalDriverState destination;
    MountLeaseRenewer * renewer;
    {
        std::lock_guard lock(driver_mutex);
        if (!mount_renewer)
            throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS mount runtime: startRenewer without a renewer");
        if (mount_renewer->state() != MountLeaseRenewerState::New)
            throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS mount runtime: startRenewer requires a New renewer");
        if (renewal_driver_state == RenewalDriverState::Dormant)
        {
            active = RenewalDriverState::StartupCall;
            destination = RenewalDriverState::Dormant;
        }
        else if (renewal_driver_state == RenewalDriverState::Parked)
        {
            active = RenewalDriverState::RemountCall;
            destination = RenewalDriverState::Parked;
        }
        else
        {
            throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS mount runtime: startRenewer is not admitted in the current state");
        }
        renewer = mount_renewer.get();
        renewal_driver_state = active;
        driver_cv.notify_all();
    }

    DriverLease lease(*this, active);
    const uint64_t anchor = renewer->start([this] { return !renewalCancelled(); });
    (void)lease.finish(destination);
    return anchor;
}

RenewalProgress CasMountRuntime::renewalProgress() const
{
    std::lock_guard lock(renewal_progress_mutex);
    return renewal_progress;
}

MountRenewOperationEnvironment CasMountRuntime::renewalEnvironment(bool worker_call)
{
    uint64_t refusal_pause_ms = 0;
    if (worker_call)
    {
        std::lock_guard lock(driver_mutex);
        refusal_pause_ms = static_cast<uint64_t>(std::max<int64_t>(0, renewal_period.count()));
    }
    return MountRenewOperationEnvironment{
        .boot_ms = [this] { return bootMsNow(); },
        .live = [this, worker_call]
        {
            return config.renewal_live_for_test ? config.renewal_live_for_test() : renewalLive(worker_call);
        },
        .cancelled = [this] { return renewalCancelled(); },
        .requests = RequestObserver{
            .on_write_attempt = [this](uint32_t attempts_sent)
            {
                warnOnceIfWritesPaused();
                std::lock_guard lock(renewal_progress_mutex);
                renewal_progress.attempts_sent = attempts_sent;
                if (attempts_sent > 1)
                    ProfileEvents::incrementNoTrace(ProfileEvents::CASMountRenewalRetries);
            },
            .on_failure = [this](std::string_view verb, const String & key, const std::exception & e)
            {
                /// Runs inside the engine's catch; a formatting failure must not change how the renewal ends.
                try
                {
                    String error = describeRequestFailure(verb, key, e);
                    std::lock_guard lock(renewal_progress_mutex);
                    renewal_progress.last_error = std::move(error);
                }
                catch (...)
                {
                }
            },
        },
        .refusal_pause_ms = refusal_pause_ms,
    };
}

bool CasMountRuntime::renewalLive(bool worker_call) const
{
    std::lock_guard lock(driver_mutex);
    if (workers_stop_requested)
        return false;
    return !(worker_call
        && (renewal_driver_state == RenewalDriverState::ParkRequested
            || renewal_driver_state == RenewalDriverState::Parked
            || lifecycle() != PoolLifecycle::Live
            || mount_fence.lost.load(std::memory_order_acquire)));
}

bool CasMountRuntime::renewalCancelled() const
{
    std::lock_guard lock(driver_mutex);
    return workers_stop_requested;
}

void CasMountRuntime::sleepInterruptibly(uint64_t ms)
{
    std::unique_lock lock(driver_mutex);
    driver_cv.wait_for(lock, std::chrono::milliseconds(ms), [this]
    {
        return renewal_driver_state == RenewalDriverState::Stopping || renewal_driver_state == RenewalDriverState::ParkRequested;
    });
}

void CasMountRuntime::consumeRenewResult(
    const MountRenewResult & result,
    RenewalDriverState active_state,
    RenewalDriverState returned_state,
    bool propagate_failure)
{
    /// Driver ownership has already been restored by `DriverLease::finish`; this is the single logical
    /// consumption boundary and it runs without `driver_mutex` or renewer access.
    if (result.outcome == MountRenewOutcome::Terminal
        && result.deadline_source == GaveUp::Source::Lease)
        ProfileEvents::incrementNoTrace(ProfileEvents::CASMountRenewalDeadlineExceeded);

    if (result.outcome != MountRenewOutcome::Terminal)
    {
        reportMountRenewCompletion(result);
        return;
    }

    if (!result.failure)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS mount runtime: terminal renewal has no failure");
    try
    {
        std::rethrow_exception(result.failure);
    }
    catch (const Exception & e)
    {
        if (e.code() == ErrorCodes::LOGICAL_ERROR)
            throw;
    }
    catch (...)
    {
    }

    reportMountRenewCompletion(result);

    (void)active_state;
    (void)returned_state;

    if (propagate_failure)
        std::rethrow_exception(result.failure);
}

void CasMountRuntime::publishRenewedDeadline(uint64_t attempt_start_boot_ms)
{
    const uint64_t ttl_ms = static_cast<uint64_t>(config.mount_lease_ttl_ms.count());
    const uint64_t deadline = attempt_start_boot_ms > std::numeric_limits<uint64_t>::max() - ttl_ms
        ? std::numeric_limits<uint64_t>::max()
        : attempt_start_boot_ms + ttl_ms;
    setMountDeadline(deadline);
    if (!writesPausedSinceBootMs())
        writes_paused_warned.store(false, std::memory_order_relaxed);
}

uint64_t CasMountRuntime::renewRenewerOnce(
    AdmittedRenewerCall call,
    RenewalDriverState active,
    bool propagate_failure,
    bool worker_call)
{
    /// Configuration is pointer/POD-only. A parked redo retains its completed observation for the
    /// whole-chain finalizer to deliver after `remount_mutex` is released.
    configureMountRenewObservability(
        &server_root_id, &event_sink, active == RenewalDriverState::RemountCall);
    /// The remount redo re-anchors the lease BEFORE `armMountFence`, with the fence still latched lost,
    /// so it renews on the renewer's open plane: admitted under the mount fence it could only ever give
    /// up, and every remount would fail at this step. `RemountCall` is reached from
    /// `renewRenewerForRemountOnce` alone.
    {
        std::lock_guard lock(renewal_progress_mutex);
        renewal_progress = RenewalProgress{.in_progress = true, .attempts_sent = 0, .last_error = std::nullopt};
    }
    MountRenewResult result;
    {
        SCOPE_EXIT({ std::lock_guard lock(renewal_progress_mutex); renewal_progress.in_progress = false; });
        if (active == RenewalDriverState::RemountCall)
            result = call.renewer->renewForRemount(renewalEnvironment(worker_call));
        else if (worker_call && !config.bounded_background_renewal)
            result = call.renewer->renewUntilDefinitive(renewalEnvironment(worker_call));
        else
            result = call.renewer->renew(renewalEnvironment(worker_call));
    }
    const RenewalDriverState destination = active == RenewalDriverState::WorkerCall
        ? RenewalDriverState::WorkerIdle
        : (active == RenewalDriverState::RemountCall ? RenewalDriverState::Parked : RenewalDriverState::Dormant);
    const RenewalDriverState returned_state = call.lease->finish(destination, &result);
    if (config.renewal_finished_hook_for_test)
        config.renewal_finished_hook_for_test(result);
    if (result.outcome == MountRenewOutcome::Terminal && config.renewal_terminal_deposited_hook_for_test)
        config.renewal_terminal_deposited_hook_for_test();
    consumeRenewResult(result, active, returned_state, propagate_failure);
    return result.attempt_start_boot_ms;
}

uint64_t CasMountRuntime::renewRenewerForStartupOnce()
{
    auto call = admitRenewerCall(RenewalDriverState::Dormant, RenewalDriverState::StartupCall);
    return renewRenewerOnce(
        std::move(call),
        RenewalDriverState::StartupCall,
        /*propagate_failure=*/true,
        /*worker_call=*/false);
}

uint64_t CasMountRuntime::renewRenewerForRemountOnce()
{
    auto call = admitRenewerCall(RenewalDriverState::Parked, RenewalDriverState::RemountCall);
    return renewRenewerOnce(
        std::move(call),
        RenewalDriverState::RemountCall,
        /*propagate_failure=*/true,
        /*worker_call=*/false);
}

void CasMountRuntime::renewerReset()
{
    std::lock_guard lock(driver_mutex);
    if (renewal_driver_state != RenewalDriverState::Dormant
        && renewal_driver_state != RenewalDriverState::Parked)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS mount runtime: renewer reset while renewal is active");
    mount_renewer.reset();
}

ThreadFromGlobalPool CasMountRuntime::makeWorker(std::function<void()> body)
{
    if (config.worker_factory)
        return config.worker_factory(std::move(body));
    return ThreadFromGlobalPool(std::move(body));
}

void CasMountRuntime::startBackgroundWorkers(std::chrono::milliseconds period)
{
    {
        std::lock_guard lock(driver_mutex);
        if (renewal_driver_state != RenewalDriverState::Dormant
            || workers_starting || workers_started
            || renewal_worker.joinable() || remount_worker.joinable())
            throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS mount runtime: background workers cannot start in the current state");
        if (!mount_renewer || mount_renewer->state() != MountLeaseRenewerState::Active)
            throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS mount runtime: background workers require an Active renewer");
        workers_starting = true;
        workers_stop_requested = false;
        worker_loops_released = false;
        renewal_period = period;
        renewal_driver_state = RenewalDriverState::WorkerIdle;
    }

    ThreadFromGlobalPool first;
    ThreadFromGlobalPool second;
    try
    {
        first = makeWorker([this] { renewalLoop(); });
        second = makeWorker([this] { remountLoop(); });
    }
    catch (...)
    {
        {
            std::lock_guard lock(driver_mutex);
            workers_stop_requested = true;
            worker_loops_released = true;
            renewal_driver_state = RenewalDriverState::Stopping;
            driver_cv.notify_all();
        }
        if (first.joinable())
            first.join();
        if (second.joinable())
            second.join();
        {
            std::lock_guard lock(driver_mutex);
            workers_starting = false;
            workers_started = false;
            renewal_driver_state = RenewalDriverState::Dormant;
        }
        tripFenceWithoutOperationalLoss();
        throw;
    }

    {
        std::lock_guard lock(driver_mutex);
        renewal_worker = std::move(first);
        remount_worker = std::move(second);
        workers_starting = false;
        workers_started = true;
        worker_loops_released = true;
        driver_cv.notify_all();
    }
}

void CasMountRuntime::renewalLoop()
{
    setThreadName(ThreadName::CAS_LEASE_RENEWER);
    /// The tracker still counts this thread's allocations but never throws on them: a renewal must not
    /// fail on the server memory limit. `Global`, because a `User`-level lock leaves that limit enforced.
    LockMemoryExceptionInThread memory_exception_lock(VariableContext::Global);
    {
        std::unique_lock lock(driver_mutex);
        driver_cv.wait(lock, [this] { return worker_loops_released; });
        if (workers_stop_requested || remountTerminal())
            return;
    }

    while (true)
    {
        if (config.renewal_before_driver_lock_hook_for_test)
            config.renewal_before_driver_lock_hook_for_test();

        AdmittedRenewerCall call;
        {
            std::unique_lock lock(driver_mutex);
            if (workers_stop_requested || remountTerminal())
                return;
            if (renewal_driver_state == RenewalDriverState::ParkRequested)
            {
                renewal_driver_state = RenewalDriverState::Parked;
                driver_cv.notify_all();
            }
            if (!renewalWorkerMayRenew())
            {
                driver_cv.wait(lock, [this]
                {
                    const bool terminal = remountTerminal();
                    if (!workers_stop_requested
                        && !terminal
                        && !renewalWorkerMayRenew()
                        && config.renewal_parked_predicate_false_hook_for_test)
                        config.renewal_parked_predicate_false_hook_for_test();
                    return workers_stop_requested || terminal || renewalWorkerMayRenew();
                });
                if (workers_stop_requested || remountTerminal())
                    return;
                continue;
            }

            const uint64_t last_anchor = mount_renewer->lastCommittedAttemptStartBootMs();
            const uint64_t period_ms = static_cast<uint64_t>(std::max<int64_t>(0, renewal_period.count()));
            const uint64_t due = last_anchor > std::numeric_limits<uint64_t>::max() - period_ms
                ? std::numeric_limits<uint64_t>::max()
                : last_anchor + period_ms;
            const uint64_t now = bootMsNow();
            if (now < due)
            {
                /// Every runtime notification can change the cadence decision: park/resume may happen
                /// entirely while this worker is idle, and a remount may publish an already-overdue
                /// renewer anchor. Re-sample state and BOOTTIME after any wake instead of retaining the
                /// old relative wait until its wall-clock timeout.
                driver_cv.wait_for(lock, std::chrono::milliseconds(due - now));
                continue;
            }
            MountLeaseRenewer * renewer = mount_renewer.get();
            auto lease = std::make_unique<DriverLease>(*this, RenewalDriverState::WorkerCall);
            renewal_driver_state = RenewalDriverState::WorkerCall;
            driver_cv.notify_all();
            call = AdmittedRenewerCall{std::move(lease), renewer};
        }

        if (config.renewal_admitted_hook_for_test)
            config.renewal_admitted_hook_for_test();
        try
        {
            (void)renewRenewerOnce(
                std::move(call),
                RenewalDriverState::WorkerCall,
                /*propagate_failure=*/false,
                /*worker_call=*/true);
        }
        catch (...)
        {
            /// The worker path does not propagate renewal failures, so anything arriving here is this
            /// loop's own state machine reporting that it was driven out of contract. A background loop
            /// must not take the process down, but it must not keep driving a state machine that just
            /// proved wrong either: every later renewal would be unaudited.
            ///
            /// Exiting is safe because write admission is bounded by the fence deadline, not by this
            /// thread's existence -- `mayMutate` requires `bootMsNow() < mount_fence.deadline_boot_ms`, so
            /// writes stop being admitted within one TTL whether or not anyone is renewing. Tripping the
            /// fence first brings that boundary forward instead of waiting for the TTL to lapse.
            ///
            /// Residual, deliberately not handled here: `scheduleRemount` also has an external caller, so
            /// a later remount can still re-arm the fence and buy another bounded TTL. That makes the pool
            /// flap rather than settle. Pairing this exit with a terminal publication would settle it, but
            /// which terminal state means "this runtime's own driver broke" is a user-visible choice that
            /// does not belong in a rescue path.
            tripMountLost();
            logCurrentExceptionNoThrow("CAS mount-lease renewal loop");
            chassert(false);
            return;
        }
    }
}

void CasMountRuntime::remountLoop()
{
    setThreadName(ThreadName::CAS_REMOUNT);
    {
        std::unique_lock lock(driver_mutex);
        driver_cv.wait(lock, [this] { return worker_loops_released; });
        if (workers_stop_requested || remountTerminal())
            return;
    }

    uint64_t backoff_ms = 1000;
    while (true)
    {
        uint64_t snapshot;
        {
            std::unique_lock lock(driver_mutex);
            driver_cv.wait(lock, [this]
            {
                return workers_stop_requested
                    || remountTerminal()
                    || remount_requested_generation > remount_handled_generation;
            });
            if (workers_stop_requested || remountTerminal())
                return;
            snapshot = remount_requested_generation;

            if (renewal_driver_state == RenewalDriverState::WorkerCall)
                renewal_driver_state = RenewalDriverState::ParkRequested;
            else if (renewal_driver_state == RenewalDriverState::WorkerIdle)
                renewal_driver_state = RenewalDriverState::Parked;
            driver_cv.notify_all();
            driver_cv.wait(lock, [this]
            {
                return workers_stop_requested || remountTerminal()
                    || renewal_driver_state == RenewalDriverState::Parked;
            });
            if (workers_stop_requested || remountTerminal())
                return;
            if (config.remount_parked_hook_for_test)
                config.remount_parked_hook_for_test();
        }

        bool recovered = false;
        try
        {
            recovered = remount_attempt();
        }
        catch (...)
        {
            logCurrentExceptionNoThrow("CAS self-remount attempt failed");
        }

        if (!recovered)
        {
            std::unique_lock lock(driver_mutex);
            if (remountTerminal())
                return;
            driver_cv.wait_for(lock, std::chrono::milliseconds(backoff_ms), [this]
            {
                return workers_stop_requested || remountTerminal();
            });
            if (workers_stop_requested || remountTerminal())
                return;
            backoff_ms = std::min<uint64_t>(backoff_ms * 2, 30000);
            continue;
        }

        backoff_ms = 1000;
        {
            std::lock_guard lock(driver_mutex);
            if (workers_stop_requested || remountTerminal())
                return;
            remount_handled_generation = std::max(remount_handled_generation, snapshot);
            if (remount_requested_generation > remount_handled_generation)
                continue;
            if (lifecycle() == PoolLifecycle::Live
                && mount_renewer
                && mount_renewer->state() == MountLeaseRenewerState::Active)
            {
                renewal_driver_state = RenewalDriverState::WorkerIdle;
                driver_cv.notify_all();
            }
        }
    }
}

void CasMountRuntime::stopBackgroundWorkers()
{
    ThreadFromGlobalPool * renewal_to_join = nullptr;
    ThreadFromGlobalPool * remount_to_join = nullptr;
    {
        std::lock_guard lock(driver_mutex);
        if (!workers_started && !workers_starting
            && !renewal_worker.joinable() && !remount_worker.joinable())
            return;
        workers_stop_requested = true;
        worker_loops_released = true;
        renewal_driver_state = RenewalDriverState::Stopping;
        driver_cv.notify_all();
        renewal_to_join = &renewal_worker;
        remount_to_join = &remount_worker;
    }

    if (renewal_to_join->joinable())
        renewal_to_join->join();
    if (remount_to_join->joinable())
        remount_to_join->join();

    {
        std::lock_guard lock(driver_mutex);
        workers_starting = false;
        workers_started = false;
        renewal_driver_state = RenewalDriverState::Dormant;
        driver_cv.notify_all();
    }
}
bool CasMountRuntime::isVanished() const
{
    const PoolLifecycle s = lifecycle();
    return s == PoolLifecycle::VanishedReplaced
        || s == PoolLifecycle::VanishedForgotten;
}

void CasMountRuntime::setLifecycleForTest(PoolLifecycle lc)
{
    /// Direct store, no precondition — the test harness pins an exact cell of the class × state table.
    /// A `Vanished*` value also latches `vanished_intent` so the forced terminal state matches what a
    /// natural `enterVanished` would leave behind (its truth semantics never depend on how it was reached).
    /// Stamp `since` to match a naturally-reached state (release-store before the state store below, so a
    /// snapshot reader that acquire-observes the forced state also observes the timestamp): 0 for `Live`,
    /// now for every non-`Live` value. Keeps the forced cell of the class × state table indistinguishable
    /// from a real transition for the introspection snapshot.
    lifecycle_since_wall_s.store(lc == PoolLifecycle::Live ? 0 : wallClockNowSeconds(), std::memory_order_release);
    pool_lifecycle.store(lc, std::memory_order_release);
    if (lc == PoolLifecycle::VanishedReplaced
        || lc == PoolLifecycle::VanishedForgotten)
    {
        vanished_intent.store(true, std::memory_order_release);
        /// Keep the terminal-state guard consistent with the forced state, so a later `enterVanished`
        /// (unusual, but not forbidden) is a clean no-op rather than re-storing / re-logging.
        terminal_state_published.store(true, std::memory_order_release);
    }
}

bool CasMountRuntime::noteLeaseLost()
{
    /// `Live -> TransientNotLive`, and nothing else. A compare-exchange FROM `Live` leaves every other
    /// state untouched, so a terminal state is never downgraded and a repeated call is a no-op. This is
    /// the only transition the runtime renewal consumer performs, and it needs no lock because of that discipline.
    PoolLifecycle expected = PoolLifecycle::Live;
    if (pool_lifecycle.compare_exchange_strong(
            expected, PoolLifecycle::TransientNotLive, std::memory_order_acq_rel, std::memory_order_acquire))
    {
        /// The `since` the lifecycle snapshot reports for `not_live` — the wall-clock instant this became
        /// non-`Live`. Only the winning transition writes it (the guard above), so it is not re-stamped.
        lifecycle_since_wall_s.store(wallClockNowSeconds(), std::memory_order_release);
        /// This transition can be reached while the renewal driver or remount serializer lock is
        /// held. Trace-profile collection may allocate and enqueue a stack trace, so the lock-safe
        /// observability path must remain the direct atomic increment.
        ProfileEvents::incrementNoTrace(ProfileEvents::CASMountLeasesLost);
        return true;
    }
    return false;
}

void CasMountRuntime::noteRemounted()
{
    /// `TransientNotLive -> Live` on a successful reclaim. A compare-exchange FROM `TransientNotLive`
    /// never revives `IdentityLost` or a `Vanished` state and is a no-op if already `Live`.
    PoolLifecycle expected = PoolLifecycle::TransientNotLive;
    if (pool_lifecycle.compare_exchange_strong(
            expected, PoolLifecycle::Live, std::memory_order_acq_rel, std::memory_order_acquire))
    {
        /// Back to `Live`: the lifecycle snapshot reports no `since` (0) for a live pool.
        lifecycle_since_wall_s.store(0, std::memory_order_release);
    }
}

std::unique_lock<std::mutex> CasMountRuntime::lockTerminalPublication()
{
    if (config.terminal_publication_waiting_for_driver_lock_hook_for_test)
        config.terminal_publication_waiting_for_driver_lock_hook_for_test();

    std::unique_lock lock(driver_mutex, std::try_to_lock);
    if (!lock.owns_lock())
    {
        if (config.terminal_publication_driver_lock_contended_hook_for_test)
            config.terminal_publication_driver_lock_contended_hook_for_test();
        lock.lock();
    }

    if (config.terminal_publication_driver_lock_acquired_hook_for_test)
        config.terminal_publication_driver_lock_acquired_hook_for_test();
    return lock;
}

void CasMountRuntime::enterIdentityLost(const String & reason)
{
    /// `TransientNotLive -> IdentityLost`, one way. The compare-exchange FROM `TransientNotLive` gives
    /// the "from TransientNotLive only" precondition, idempotency (a second call finds the state
    /// already `IdentityLost` and its exchange fails), and safety against a concurrent renewer
    /// `noteLeaseLost` (which only ever moves `Live -> TransientNotLive`, never away from it). It does NOT
    /// set `vanished_intent` (that latch is reserved for the `Vanished*` idempotency/FORGET protocol);
    /// `IdentityLost` is a fail-loud TERMINAL state through `remountTerminal`, which folds it
    /// into the worker-exit boundary alongside `vanished_intent`, so the remount/GC workers
    /// self-exit rather than demote.
    /// `since` for the `identity_lost` snapshot row — the wall-clock instant the observer proved the
    /// sentinels gone. Stamped (release) BEFORE the CAS that publishes `IdentityLost`, so a reader that
    /// acquire-observes `IdentityLost` is guaranteed to observe this timestamp too (the winning CAS's
    /// release carries this prior store) — the same before-publish ordering `enterVanished` uses. Safe to
    /// stamp before the CAS here, unlike the lock-free `noteLeaseLost`: this runs only from
    /// `TransientNotLive` under `Pool::remount_mutex` (a `Vanished` pool bailed at the caller's
    /// `isVanished` gate and the caller guards `!= IdentityLost`), so the CAS wins deterministically and
    /// the stamp can never land on a state we did not transition.
    bool transitioned = false;
    {
        auto lock = lockTerminalPublication();
        lifecycle_since_wall_s.store(wallClockNowSeconds(), std::memory_order_release);

        PoolLifecycle expected = PoolLifecycle::TransientNotLive;
        transitioned = pool_lifecycle.compare_exchange_strong(
            expected, PoolLifecycle::IdentityLost, std::memory_order_acq_rel, std::memory_order_acquire);
    }

    if (!transitioned)
        return;

    driver_cv.notify_all();

    ProfileEvents::increment(ProfileEvents::CASDisksIdentityLost);
    LOG_WARNING(getLogger("CasPool"),
        "Content-addressed pool '{}' entered IdentityLost: {}. This is a fail-loud TERMINAL state: "
        "store-class access now fails loud and this pool's remount + GC threads self-exit. "
        "Recover by restart or SYSTEM CAS FORGET — a matching-sentinel restore does NOT "
        "auto-revive this disk.",
        server_root_id, reason);
}

void CasMountRuntime::enterVanished(PoolLifecycle which, const String & reason)
{
    /// Validate the target BEFORE mutating any state — `enterVanished` takes only the two `Vanished*`
    /// values (`VanishedReplaced`/`VanishedForgotten`); fail loud on a call-site bug rather than store a
    /// non-terminal value or mislabel it.
    const char * label = nullptr;
    switch (which)
    {
        case PoolLifecycle::VanishedReplaced:  label = "replaced"; break;
        case PoolLifecycle::VanishedForgotten: label = "forgotten"; break;
        case PoolLifecycle::Live:
        case PoolLifecycle::TransientNotLive:
        case PoolLifecycle::IdentityLost:
            throw Exception(ErrorCodes::LOGICAL_ERROR,
                "CasMountRuntime::enterVanished called with a non-terminal lifecycle value");
    }

    if (terminal_state_published.load(std::memory_order_acquire))
        return;

    if (config.vanished_reason_prepare_hook_for_test)
        config.vanished_reason_prepare_hook_for_test();
    String prepared_reason = reason;
    const int64_t prepared_since_wall_s = wallClockNowSeconds();
    static_assert(std::is_nothrow_move_assignable_v<String>);

    bool transitioned = false;
    /// The guard is published LAST. Reason preparation above is the only potentially-throwing step;
    /// once this block begins, the statically-proven-noexcept move and atomic stores either publish
    /// one complete terminal transition or observe that an earlier transition already completed.
    {
        auto lock = lockTerminalPublication();
        if (!terminal_state_published.load(std::memory_order_acquire))
        {
            transitioned = true;

            /// Publish the terminal-intent latch (spec §3). For a natural transition this is the FIRST
            /// publish; for FORGET, `publishVanishedIntent` already set it at step 1. Either way it is
            /// published before the state store below and while holding the mutex used by every
            /// `driver_cv` terminal predicate.
            vanished_intent.store(true, std::memory_order_release);

            /// Record the reason BEFORE the state's release-store, so a reader that acquire-observes the
            /// terminal state (e.g. `Pool::throwIfLifecycleTerminal`) also observes this string. Written
            /// exactly once.
            vanished_reason = std::move(prepared_reason);

            /// The `since` the lifecycle snapshot reports for the `vanished` row — the wall-clock instant
            /// of the terminal transition. Written before the `pool_lifecycle` release-store below, same
            /// as the reason, so an acquire-observer of the terminal state also observes it.
            lifecycle_since_wall_s.store(prepared_since_wall_s, std::memory_order_release);

            /// The driver mutex serializes terminal transitions, and no non-terminal transition can move
            /// a `Vanished` state (their compare-exchanges are keyed on `Live`/`TransientNotLive`), so this
            /// value is absorbing.
            pool_lifecycle.store(which, std::memory_order_release);
            terminal_state_published.store(true, std::memory_order_release);
        }
    }

    driver_cv.notify_all();
    if (!transitioned)
        return;

    ProfileEvents::increment(ProfileEvents::CASDisksVanished);
    LOG_WARNING(getLogger("CasPool"),
        "Content-addressed pool '{}' entered Vanished({}): {}. The disk stays registered but store-class "
        "access now fails loud with a typed error (truth); restart re-registers the name.",
        server_root_id, label, reason);
}

void CasMountRuntime::publishVanishedIntent()
{
    /// spec §5 step 1: publish the terminal-intent latch WITHOUT settling the state. The terminal consumer
    /// and the remount loop both consult `vanished_intent` at their step boundaries, so
    /// this stops new remount scheduling and makes an in-flight remount loop bail at its next step —
    /// bounding FORGET's subsequent joins to one step + one backend timeout. The state store + WARN follow
    /// in `enterVanished` (step 6). Idempotent.
    {
        auto lock = lockTerminalPublication();
        vanished_intent.store(true, std::memory_order_release);
    }
    driver_cv.notify_all();
}

bool CasMountRuntime::scheduleRemount()
{
    schedule_remount_calls_for_test.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard lock(driver_mutex);
    if (workers_stop_requested || remountTerminal())
        return false;
    ++remount_requested_generation;
    if (renewal_driver_state == RenewalDriverState::WorkerCall)
        renewal_driver_state = RenewalDriverState::ParkRequested;
    else if (renewal_driver_state == RenewalDriverState::WorkerIdle)
        renewal_driver_state = RenewalDriverState::Parked;
    driver_cv.notify_all();
    return workers_started;
}

bool CasMountRuntime::scheduleRemountForTest()
{
    return scheduleRemount();
}

void CasMountRuntime::beginShutdownForTest()
{
    std::lock_guard lock(driver_mutex);
    workers_stop_requested = true;
    renewal_driver_state = RenewalDriverState::Stopping;
    driver_cv.notify_all();
}

RenewalDriverState CasMountRuntime::renewalDriverState() const
{
    std::lock_guard lock(driver_mutex);
    return renewal_driver_state;
}

RenewalDriverState CasMountRuntime::renewalDriverStateForTest() const
{
    return renewalDriverState();
}

void CasMountRuntime::waitForRenewalDriverStateForTest(RenewalDriverState expected) const
{
    std::unique_lock lock(driver_mutex);
    if (!driver_cv.wait_for(lock, std::chrono::seconds(20), [this, expected]
        {
            return renewal_driver_state == expected;
        }))
        throw Exception(ErrorCodes::LOGICAL_ERROR, "CAS mount runtime: timed out waiting for renewal driver state");
}

bool CasMountRuntime::workersRunningForTest() const
{
    std::lock_guard lock(driver_mutex);
    return workers_started && renewal_worker.joinable() && remount_worker.joinable();
}

uint64_t CasMountRuntime::remountRequestedGenerationForTest() const
{
    std::lock_guard lock(driver_mutex);
    return remount_requested_generation;
}

void CasMountRuntime::finishTeardown(bool drained)
{
    stopBackgroundWorkers();

    if (!mount_renewer)
        return;
    if (drained && mount_renewer->state() == MountLeaseRenewerState::Active && writesPausedSinceBootMs())
    {
        /// The farewell needs the lease room a pause no longer has; GC fences the slot after observing it.
        LOG_INFO(getLogger("CasPool"),
            "CAS mount lease of '{}' has too little time left for the farewell; the slot is left for observation",
            server_root_id);
    }
    else if (drained && mount_renewer->state() == MountLeaseRenewerState::Active)
    {
        try
        {
            mount_renewer->release();
        }
        catch (...)
        {
            logCurrentExceptionNoThrow("CAS mount-lease: release during Pool teardown failed");
        }
    }
    else if (!drained)
    {
        LOG_WARNING(
            getLogger("CasPool"),
            "CAS store shutdown with an unresolved write: skipping the clean-release marker; "
            "the next mount will treat this end as unclean");
    }
}
}
