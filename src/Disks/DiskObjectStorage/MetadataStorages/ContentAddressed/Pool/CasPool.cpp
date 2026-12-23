#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasRefCatalog.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasCodecUtil.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRefLogFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasGcStateFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasTextFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInstrumentedBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasBlobEnvelopeFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasProbe.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasSentinelProbe.h>
#include <IO/ReadBufferFromMemory.h>
#include <IO/ReadHelpers.h>
#include <IO/WriteBufferFromString.h>
#include <IO/WriteHelpers.h>
#include <Common/Exception.h>
#include <Common/ProfileEvents.h>
#include <Common/logger_useful.h>
#include <Common/setThreadName.h>
#include <Common/Stopwatch.h>
#include <Common/thread_local_rng.h>
#include <base/scope_guard.h>
#include <fmt/format.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <thread>
#include <unordered_set>

namespace DB
{
namespace ErrorCodes
{
    extern const int NOT_IMPLEMENTED;
    extern const int ABORTED;
    extern const int CAS_OWNERSHIP_CONFLICT;
    extern const int BAD_ARGUMENTS;
    extern const int CORRUPTED_DATA;
    extern const int FILE_DOESNT_EXIST;
    extern const int LIMIT_EXCEEDED;
    extern const int LOGICAL_ERROR;
    extern const int INVALID_STATE;
    extern const int UNKNOWN_FORMAT_VERSION;
}
}

namespace ProfileEvents
{
    extern const Event CASPartFolderManifestGets;
    extern const Event CASRelinkConfirmRefusedSlotMoved;
    extern const Event CASRelinkConfirmRefusedSlotUnreadable;
    extern const Event CASMountRemountsFailed;
    extern const Event CASRemountHeldTransient;
    extern const Event CASRefBatchFlushes;
    extern const Event CASRefBatchedMutations;
    extern const Event CASRefQueueWaitMicroseconds;
    extern const Event CASRefRecoveryRetries;
    extern const Event CASRefAppendWedged;
    extern const Event CASRefAppendUnwedged;
    extern const Event CASRefTableEvictions;
    extern const Event CASRefSnapshotPutBytes;
    extern const Event CASRefSnapshotPublishDispatched;
}

namespace DB::Cas
{

void deliverDeferredMountRenewObservability(uint64_t remount_attempt_no) noexcept;

namespace
{

std::atomic<uint64_t> remount_attempt_sequence{0};

/// `claimMount` builds every `Claimed` body with the marker; a body without it fails the mount as an
/// ordinary refusal instead of escaping as `std::bad_optional_access`.
uint64_t claimedLastUncleanEpoch(const MountClaimResult & claim, const String & srid)
{
    if (!claim.body)
        throw Exception(ErrorCodes::ABORTED,
            "CAS mount '{}': the mount claim succeeded but returned no lease body", srid);
    if (!claim.body->last_unclean_epoch)
        throw Exception(ErrorCodes::ABORTED,
            "CAS mount '{}': the claimed mount lease carries no `last_unclean_epoch`", srid);
    return *claim.body->last_unclean_epoch;
}

/// What a mount that skipped the capability battery did not prove about its store. Said once per open at
/// the default level, because nothing else tells an operator the checks did not run.
void logSkippedCapabilityProbe(const String & srid, const String & pool_prefix, std::string_view reason)
{
    LOG_INFO(getLogger("CasPool"),
        "CAS pool '{}' (prefix '{}'): the capability probe was skipped ({}); unverified on this mount: bucket "
        "versioning, conditional-write support, list-after-write visibility, conditional batch deletion",
        srid, pool_prefix, reason);
}

/// Validate every writable factory's lease/request/cadence relationship before it can publish
/// owner, epoch, mount, or probe authority. Decommission forces background renewal before calling
/// this helper, so it is held to the same cadence window as an ordinary production mount.
void validateWritableMountTiming(const PoolConfig & config)
{
    if (config.mount_lease_ttl_ms.count() <= 0 || config.mount_renew_period.count() < 0)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "CAS mount timing rejected: lease TTL must be positive and renewal period non-negative");
    const uint64_t ttl_ms = static_cast<uint64_t>(config.mount_lease_ttl_ms.count());
    const uint64_t period_ms = static_cast<uint64_t>(config.mount_renew_period.count());
    validateCasRequestBudget(config.cas_request_budget, ttl_ms, period_ms, config.background_watermark);
}

/// The verdict of the pool-lifecycle identity gate (step 0 of `tryRemountOnce`, spec §2). Exactly one
/// `Recover` path falls through to the existing fresh-incarnation recovery; every other verdict is
/// resolved by the gate itself (a terminal transition, or staying transient to retry).
enum class LifecycleGateVerdict : uint8_t
{
    Recover,        /// `_pool_meta` present + identity matches: proceed with the existing recovery.
    Replaced,       /// `_pool_meta` present + a FOREIGN pool_id: `Vanished(replaced)` immediately.
    IdentityLost,   /// both sentinels (`_pool_meta` + owner) authoritatively absent: fail-loud terminal.
    StayTransient,  /// a probe error, an undecodable meta, or any ambiguous observation: retry as today.
};

struct LifecycleGate
{
    LifecycleGateVerdict verdict;
    String reason;   /// human-readable detail for the WARN / typed error (only meaningful for Replaced).
};

/// Authoritative, cache-bypassing evaluation of the §2 verdict table. Reads ONLY; never claims,
/// allocates, or writes. `expected_pool_id`/`expected_blob_header_len` are the identity this Pool
/// established at open — the comparison is over those two fields ONLY; `algos_used` and
/// `min_reader_generation` are legally mutable and are deliberately not compared (the format gate is the
/// decode itself succeeding).
LifecycleGate probePoolLifecycleGate(
    CasOperation & op, const Layout & layout, const String & srid,
    UInt128 expected_pool_id, uint64_t expected_blob_header_len)
{
    /// `once` on both probes: an inconclusive answer IS this gate's verdict (`StayTransient`), and the
    /// recovery loop that called it is what retries. Reissuing here would spend the loop's whole
    /// interval inside a single probe and make a terminal transition wait for it.
    const SentinelProbeResult meta_probe = probeSentinel(op, layout.poolMetaKey(), Retry::once());
    switch (meta_probe.outcome)
    {
        case ProbeOutcome::Present:
        {
            /// Format gate = a successful, compatible decode. A present-but-undecodable body proves
            /// neither identity nor a foreign pool_id, so it stays transient rather than being declared
            /// replaced (throw-when-uncertain).
            PoolMeta fresh;
            try
            {
                if (!meta_probe.body)
                    return {LifecycleGateVerdict::StayTransient, "_pool_meta probed Present without a body"};
                fresh = decodePoolMeta(*meta_probe.body);
            }
            catch (...)
            {
                return {LifecycleGateVerdict::StayTransient, "_pool_meta present but could not be decoded"};
            }
            if (fresh.pool_id == expected_pool_id && fresh.blob_header_len == expected_blob_header_len)
                return {LifecycleGateVerdict::Recover, {}};
            return {LifecycleGateVerdict::Replaced,
                    fmt::format("data root replaced by a foreign pool (pool_id {} != {})",
                                u128ToHex(fresh.pool_id), u128ToHex(expected_pool_id))};
        }
        case ProbeOutcome::KeyAbsent:
        {
            /// `_pool_meta` is authoritatively gone. Require the OTHER sentinel (the owner anchor) to be
            /// conclusively absent too before declaring identity lost — any surviving sentinel, or an
            /// undecidable owner probe, keeps us transient (throw-when-uncertain). BOTH sentinels
            /// authoritatively absent ⇒ `IdentityLost` (a fail-loud terminal state), regardless of whatever
            /// else remains under the prefix. Erasure is never PROVEN by the system — only asserted by the
            /// operator's `FORGET` — so there is no prefix-emptiness leg here.
            const SentinelProbeResult owner_probe = probeSentinel(op, layout.ownerKey(srid), Retry::once());
            if (owner_probe.outcome != ProbeOutcome::KeyAbsent)
                return {LifecycleGateVerdict::StayTransient,
                        "_pool_meta absent but the owner sentinel was not conclusively absent"};
            return {LifecycleGateVerdict::IdentityLost,
                    "pool sentinels (_pool_meta + owner) authoritatively absent"};
        }
        default:   /// ContainerAbsent / AccessDenied / Indeterminate — absence was never proven.
            return {LifecycleGateVerdict::StayTransient, "pool-meta probe inconclusive"};
    }
}

}

Pool::Pool(BackendPtr backend_, PoolConfig config_, PoolMeta meta_)
    : pool_backend(std::move(backend_))
    , config(std::move(config_))
    , meta(std::move(meta_))
    , hot_keys(config.hot_key_cache_bytes)
    /// The mount plane's fence reaches `mount_runtime`, declared far below: the closures capture
    /// `this` and run only after construction, exactly like `ref_ledger`'s callbacks. All three planes
    /// take the fence's own clock, so a policy bound to a mount-lease deadline and the fence that
    /// enforces it are read from the same source.
    , mount_requests(pool_backend, Fence{
          [this] { return mount_runtime.fenceGeneration(); },
          [this](uint64_t g, uint64_t needed) { return mount_runtime.admit(g, needed); },
          [this](uint64_t g) { mount_runtime.checkFenceOrThrow(g); }},
          config.boot_ms_fn,
          config.retry_sleep_fn ? config.retry_sleep_fn : mountPlaneSleepFn(),
          &hot_keys, config.cas_request_budget.request_window_ms)
    , lease_requests(
          pool_backend,
          Fence::open(),
          config.boot_ms_fn,
          config.retry_sleep_fn ? config.retry_sleep_fn : mountPlaneSleepFn(),
          &hot_keys, config.cas_request_budget.request_window_ms)
    /// The open plane's fence is the pool's teardown flag: generation 0 forever, exactly like
    /// `Fence::open`, but `admit` refuses once `beginTeardown` ran. A GC round, an FSCK or a probe in
    /// flight is then refused at its next request instead of running to completion under a disk that
    /// is being torn down. The ref ledger and the farewell live on the other two planes, so
    /// teardown's own I/O never meets this fence. A write already proven durable is admitted ONCE
    /// MORE (`postCommit`), so an armed teardown can turn a landed `gc/state` into a give-up rather
    /// than a commit. That is safe and not merely tolerable: the round is one-pass, so the next round
    /// reads the state this one committed and re-derives the rest, exactly as after a crash at that
    /// instant -- and every step of the tail the give-up skipped is admitted on THIS plane, so it
    /// would have been refused anyway. What it costs is the round number on the round's own row.
    , gc_requests(pool_backend, Fence{
          [] { return uint64_t{0}; },
          [this](uint64_t, uint64_t) { return teardownBegun() ? Fence::Admit::LostOrRearmed : Fence::Admit::Ok; },
          [](uint64_t) {}},
          config.boot_ms_fn,
          config.retry_sleep_fn ? config.retry_sleep_fn : openPlaneSleepFn(),
          &hot_keys, config.cas_request_budget.request_window_ms)
    /// Seed the monotone admitted-algo cache from the pool state `createOrValidate` already
    /// established (fresh create, steady-state member, or a just-completed admission union) --
    /// register-before-first-write means this Pool's own `writeAlgo()` is ALWAYS a
    /// member by the time the constructor runs.
    , admitted_algos(meta.algos_used)
    /// `Layout` no longer captures a pool algo -- every blob key is built from a
    /// `BlobRef` (algo + digest) directly, so the constructor takes only the pool prefix.
    , pool_layout(config.pool_prefix)
    /// Plain-object surface component, on the MOUNT plane: the namespace-file and mountpoint writes it
    /// offers are durable mutations whose right to land is the mount lease.
    , plain_objects(mount_requests, pool_layout)
    /// Manifest reader component, on the MOUNT plane: a content read on a mount whose lease is gone is
    /// refused, which is what the reader's own contract promises and what the metadata storage's op gate
    /// already does for every content read. A reader for work that outlives the lease (GC) is a separate
    /// reader over that plane, never this one shared across two. The event sink is installed by the
    /// factory before writable mounting starts.
    , manifest_reader(mount_requests, pool_layout, meta, event_sink_, config.manifest_decode_cache_bytes)
    /// Ref-log / ref-table subsystem, on the MOUNT plane: a ref-lane write and a mount-lease renewal
    /// are then measured against the same fence and the same clock. Injected with the
    /// RefLedgerConfig slice + the event-sink reference + the pool `cas_request_budget`, plus callbacks
    /// into the mount/watermark state that lives
    /// on `mount_runtime` (reached through Pool delegates). The callbacks capture `this`; they are
    /// invoked only at runtime (post-construction), so referencing `mount_runtime` (declared AFTER
    /// `ref_ledger`, hence constructed after it) is safe -- exactly as the pre-3.5 layout referenced the
    /// mount raw-members that also followed `ref_ledger`. Declared/constructed BEFORE `mount_runtime`,
    /// preserving the original member order verbatim (see the header note).
    , ref_ledger(
          mount_requests, pool_layout, config.refLedgerConfig(), event_sink_, config.cas_request_budget,
          config.server_root_id,
          [this] { return liveWriterEpoch(); },
          [this] { return mount_runtime.liveEpochPair(); },
          [this] { return refAppendFenceOk(); },
          [this] { return mount_runtime.fenceGeneration(); },
          [this] { return bootMsNow(); },
          [this] { return mayMutate(); },
          [this] (const String & key, const String & reason, const std::optional<String> & offending_ns)
              { reportImpossibleInterference(key, reason, offending_ns); },
          [this] (std::function<void(DetachedStopToken)> task) { return tryDispatchDetached(std::move(task)); },
          config.publish_error_hook_for_test,
          [this] (const RootNamespace & ns) { cancelInflightBuildsForNamespace(ns); },
          config.recovery_pre_first_request_hook_for_test)
    /// Mount / write-fence / build-watermark / self-remount runtime. Injected with
    /// backend/layout + the mount and lease planes + the `MountConfig` slice + `server_root_id` + the event-sink reference + the pool
    /// `cas_request_budget` + the `remount_attempt` callback (== `Pool::tryRemountOnce`, whose claim/
    /// recovery ORCHESTRATION stays on Pool). The callback captures `this`; it is invoked only at runtime
    /// (post-construction). Declared/constructed AFTER `ref_ledger`, preserving the original member order
    /// verbatim (mount destroyed first, ledger last; both orders proven safe -- see the header note).
    , mount_runtime(
          pool_backend, mount_requests, lease_requests,
          pool_layout, config.mountConfig(), config.server_root_id, event_sink_,
          config.cas_request_budget,
          [this] { return tryRemountOnce(); })
{
}

bool Pool::isAlgoAdmitted(BlobHashAlgo algo) const
{
    const auto v = static_cast<uint8_t>(algo);
    std::lock_guard lock(admitted_algos_mutex);
    return std::binary_search(admitted_algos.begin(), admitted_algos.end(), v);
}

std::vector<uint8_t> Pool::refreshAdmittedAlgos()
{
    /// A direct GET+decode of `_pool_meta`, not a re-run of `createOrValidate`'s admission logic --
    /// this Pool's OWN algo is already admitted, so all this
    /// needs is the CURRENT authoritative `algos_used`, unioned into the monotone cache.
    CasOperation op = gc_requests.admit();
    const auto existing = op.read(pool_layout.poolMetaKey(), Retry::standard());

    std::lock_guard lock(admitted_algos_mutex);
    if (existing)
    {
        const PoolMeta fresh = decodePoolMeta(existing->bytes);
        for (uint8_t v : fresh.algos_used)
            if (!std::binary_search(admitted_algos.begin(), admitted_algos.end(), v))
            {
                admitted_algos.push_back(v);
                std::sort(admitted_algos.begin(), admitted_algos.end());
            }
    }
    return admitted_algos;
}

/// ==== mount-runtime delegates ==== The mount lease renewer, the local write
/// fence, the per-server build watermark, the live-incarnation epoch, and the self-remount recovery
/// thread live in the `mount_runtime` member (Pool/CasMountRuntime.h); Pool keeps these thin public
/// forwarders so the wiring, PartWriteTxn, Gc, the ref-ledger callbacks, and every test call site are unchanged.
uint64_t Pool::bootMs()
{
    return CasMountRuntime::bootMs();
}

uint64_t Pool::bootMsNow() const
{
    return mount_runtime.bootMsNow();
}

bool Pool::mayMutate() const
{
    return mount_runtime.mayMutate();
}

void Pool::tripMountLost()
{
    mount_runtime.tripMountLost();
}

bool Pool::refAppendFenceOk() const
{
    return mount_runtime.refAppendFenceOk();
}

void Pool::setMountDeadline(uint64_t deadline_boot_ms)
{
    mount_runtime.setMountDeadline(deadline_boot_ms);
}

void Pool::armMountFence(UInt128 server_uuid, uint64_t writer_epoch, uint64_t deadline_boot_ms)
{
    mount_runtime.armMountFence(server_uuid, writer_epoch, deadline_boot_ms);
}

namespace
{

enum class WritesPausedCause : uint8_t
{
    LeaseLost,
    LeaseTooShort,
    FenceLost,
};

/// The detail of a disk whose writes are paused but whose pool is not terminal: the cause and what clears it.
String writesPausedDetail(WritesPausedCause cause)
{
    switch (cause)
    {
        case WritesPausedCause::LeaseLost:
            return "the mount lease was lost and the server is remounting; writes resume when the remount succeeds";
        case WritesPausedCause::LeaseTooShort:
            return "the remaining mount lease is too short for a write; writes resume when a renewal restores it";
        case WritesPausedCause::FenceLost:
            return "the mount fence is lost while the pool is still published, as during a forget; writes are refused";
    }
    return {};
}

}

String Pool::lifecycleReasonDetail(PoolLifecycle lc) const
{
    /// The per-reason detail (spec §1) — named once here so the typed error and the introspection
    /// snapshot always agree. No `content-addressed pool '<id>' ` prefix (callers add it if they want one).
    switch (lc)
    {
        case PoolLifecycle::Live:
            return {};
        case PoolLifecycle::TransientNotLive:
            return writesPausedDetail(WritesPausedCause::LeaseLost);
        case PoolLifecycle::IdentityLost:
            return "identity lost — the pool sentinels are absent, or the owner moved to another life; access fails "
                   "loud. Find out why the identity changed before a restart: the server can come back with an empty disk "
                   "(a matching-sentinel restore does not auto-revive it).";
        case PoolLifecycle::VanishedReplaced:
            return "data root replaced by a foreign pool (pool_id mismatch) — our generation is gone; "
                   "restart re-registers the name.";
        case PoolLifecycle::VanishedForgotten:
        {
            /// The forgotten detail carries the operator's decommission TIMESTAMP, threaded through
            /// `enterVanished`'s reason by `forgetDisk` (`vanishedReason()`). A forced-for-test
            /// `VanishedForgotten` (no real FORGET ran) has no stored reason, so fall back to the static
            /// text — it still names the sub-state and keeps "erasure was NOT verified".
            const String & reason = mount_runtime.vanishedReason();
            if (!reason.empty())
                return reason;
            return "decommissioned by SYSTEM CAS FORGET — erasure was NOT verified; if this "
                   "was a mistake the data may be intact (restart re-registers the name).";
        }
    }
    return {};   /// unreachable — every `PoolLifecycle` value is handled above (`-Wswitch` enforces it).
}

void Pool::throwIfLifecycleTerminal() const
{
    /// The typed error carries the sub-state in its message so a wrong diagnosis is impossible from the
    /// first error line. `Live`/`TransientNotLive` proceed here — the transient class is
    /// still gated only by the write fence; the destructive gate additionally requires the other
    /// lifecycle proofs.
    const PoolLifecycle lc = mount_runtime.lifecycle();
    if (lc == PoolLifecycle::Live || lc == PoolLifecycle::TransientNotLive)
        return;
    throw Exception(ErrorCodes::INVALID_STATE,
        "content-addressed pool '{}' {}", config.server_root_id, lifecycleReasonDetail(lc));
}

Pool::LifecycleSnapshot Pool::lifecycleSnapshot() const
{
    /// Non-gated, I/O-free (spec §7). Read the lifecycle ONCE (acquire), then the detail/`since` it
    /// implies. `lifecycleReasonDetail` reads `vanishedReason()` only for a terminal state we have already
    /// acquire-observed here, and `since` was release-stored before the same transition — so this coherent
    /// triple never mixes a terminal state with a pre-terminal detail/timestamp.
    LifecycleSnapshot snap;
    snap.lifecycle = mount_runtime.lifecycle();
    snap.detail = lifecycleReasonDetail(snap.lifecycle);
    snap.since = mount_runtime.lifecycleSinceWallS();
    if (snap.lifecycle == PoolLifecycle::Live)
    {
        mount_runtime.countWritePause();
        if (mount_runtime.mountFenceLost())
        {
            snap.writes_paused = true;
            snap.detail = writesPausedDetail(WritesPausedCause::FenceLost);
        }
        if (const std::optional<uint64_t> paused_at = mount_runtime.writesPausedSinceBootMs())
        {
            snap.writes_paused = true;
            snap.detail = writesPausedDetail(WritesPausedCause::LeaseTooShort);
            const uint64_t now_ms = mount_runtime.bootMsNow();
            const uint64_t ago_s = (now_ms > *paused_at ? now_ms - *paused_at : 0) / 1000;
            snap.since = ::time(nullptr) - static_cast<time_t>(ago_s);
        }
    }
    return snap;
}

Pool::LocalState Pool::localState()
{
    LocalState state;
    state.lifecycle = lifecycleSnapshot();
    if (!config.read_only)
    {
        if (const uint64_t epoch = mount_runtime.liveWriterEpoch())
            state.writer_epoch = epoch;
        if (state.lifecycle.lifecycle == PoolLifecycle::Live || state.lifecycle.lifecycle == PoolLifecycle::TransientNotLive)
            state.write_admission_remaining_ms = mount_runtime.writeAdmissionRemainingMs();
    }
    state.renewal_driver_state = mount_runtime.renewalDriverState();
    state.renewal_progress = mount_runtime.renewalProgress();
    state.wedged_namespaces = wedgedRefLaneCount();
    return state;
}

void requireGeneration4Pool(const PoolMeta & meta, Dialect backend_dialect, PoolOpenPurpose purpose)
{
    if (meta.min_reader_generation < G_BLOB_INTENTS && purpose == PoolOpenPurpose::Read)
        throw Exception(ErrorCodes::UNKNOWN_FORMAT_VERSION,
            "CAS pool meta: pool is at reader generation {}, this build reads only generation {}; inspect it with the "
            "build that writes it (its `cas-fsck`), or migrate it first: stop every server of the pool, then run `{}`",
            meta.min_reader_generation, G_BLOB_INTENTS, kMigratePoolCommandLine);
    if (meta.min_reader_generation < G_BLOB_INTENTS)
        throw Exception(ErrorCodes::UNKNOWN_FORMAT_VERSION,
            "CAS pool meta: pool is at reader generation {}, this build needs {}; stop every server of the pool, then run `{}`",
            meta.min_reader_generation, G_BLOB_INTENTS, kMigratePoolCommandLine);
    if (!meta.token_dialect)
        throw Exception(ErrorCodes::CORRUPTED_DATA, "CAS pool meta: token_dialect is missing at reader generation {}",
            meta.min_reader_generation);
    if (*meta.token_dialect != backend_dialect)
        throw Exception(ErrorCodes::BAD_ARGUMENTS,
            "CAS pool records token dialect '{}', this disk uses '{}': identities are not comparable",
            dialectWord(*meta.token_dialect), dialectWord(backend_dialect));
}

namespace
{

/// A backend that already counts its requests is not wrapped again; a second layer would count each request twice.
BackendPtr instrumented(BackendPtr backend, const String & pool_prefix)
{
    if (std::dynamic_pointer_cast<InstrumentedBackend>(backend))
        return backend;
    return std::make_shared<InstrumentedBackend>(std::move(backend), pool_prefix);
}

}

PoolPtr Pool::open(BackendPtr backend, PoolConfig config)
{
    if (config.read_only)
        validateCasRequestWindow(config.cas_request_budget);
    else
        validateWritableMountTiming(config);

    /// Wrap the pool backend once, so every CA store call — probe, pool-meta, writer, GC, watermark — is
    /// counted. The decorator only delegates and counts; it changes no behavior (read-only opens stay write-free).
    backend = instrumented(std::move(backend), config.pool_prefix);

    /// FAIL-CLOSED: the capability probe throws NOT_IMPLEMENTED on any failed check, and
    /// PoolMeta::createOrValidate is pool-authoritative — the config constants apply only at creation.
    Layout layout(config.pool_prefix);
    /// The whole bootstrap runs on an OPEN fence: there is no mount lease yet, and the claim below is
    /// what establishes one.
    CasRequests bootstrap_requests(
        backend, Fence::open(), config.boot_ms_fn, {}, nullptr, config.cas_request_budget.request_window_ms);
    bool initialize_empty_catalog = false;
    /// The probe writes and deletes throwaway keys to verify conditional-op enforcement. A read-only
    /// open must never mutate the pool it inspects; fsck writes nothing here, and deletes only `.meta`
    /// markers under an explicit `--fix legacy-markers`, so skip it. (Pool meta below is
    /// read-only when the pool already exists; a missing pool meta on a read-only backend fails closed.)
    if (!config.read_only)
    {
        /// (0) Zero-write residual check FIRST — before ANY probe write. `pool_prefix` is
        /// EXCLUSIVELY CAS-owned; `createOrValidate` below may mint a fresh `_pool_meta` only over a
        /// genuinely empty prefix. The MUTATING capability battery must run AFTER this proof (it writes
        /// `_probe/` debris, which would itself make the prefix look non-empty), and the emptiness
        /// classification IGNORES structurally-valid `_probe/` debris so a normal restart after a
        /// crash-mid-battery still bootstraps cleanly. This closes the "restart poisons a
        /// partially-erased pool" hole: a missing `_pool_meta` over residual data now fails startup loud
        /// with zero writes, instead of minting a fresh identity on top of the old objects.
        CasOperation residual_op = bootstrap_requests.admit();
        std::optional<String> pool_meta_bytes;
        switch (probePoolBootstrapResidual(residual_op, layout, pool_meta_bytes))
        {
            case BootstrapResidual::PoolMetaPresent:
                /// The battery and the algorithm admission below write; a pool this build cannot serve is refused first.
                if (!pool_meta_bytes)
                {
                    std::optional<Object> got = residual_op.read(layout.poolMetaKey(), Retry::standard());
                    if (!got)
                        throw Exception(ErrorCodes::INVALID_STATE,
                            "content-addressed pool '{}' (prefix '{}'): `{}` is listed but its read finds nothing; its "
                            "generation is unknown, so the open writes nothing",
                            config.server_root_id, config.pool_prefix, layout.poolMetaKey());
                    pool_meta_bytes = std::move(got->bytes);
                }
                requireGeneration4Pool(decodePoolMeta(*pool_meta_bytes), residual_op.backendDialect());
                break;   /// authoritative existing pool; its catalog is mandatory below.
            case BootstrapResidual::EmptyOrProbeOnly:
            case BootstrapResidual::CanonicalEmptyCatalogOnly:
                if (layout.poolPrefix().size() > Layout::maxPoolPrefixBytesForBlobIntents())
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "pool prefix of {} bytes leaves no room for blob intent keys; the limit is {}",
                        layout.poolPrefix().size(), Layout::maxPoolPrefixBytesForBlobIntents());
                initialize_empty_catalog = true;
                break;   /// proven-new or canonical catalog-only pre-meta bootstrap state.
            case BootstrapResidual::ResidualWithoutMeta:
            {
                /// RECREATION QUIESCE. Reaching here means the prefix holds objects but no authoritative
                /// `_pool_meta` -- the shape a pool recreation leaves behind. Before telling the operator
                /// anything about residual data, ask the one question whose answer changes the remedy: is
                /// a writer still entitled to this prefix? Refusing an OLD-FORMAT open fences nothing --
                /// a server that mounted before the erase is still running, still holds its lease, and
                /// still has queued writes; if the operator answers the residual message below by
                /// clearing the prefix and recreating, that writer's next flush lands its old-format
                /// transactions inside the NEW pool. So a non-terminal slot fails closed with its own
                /// message: stop the writer first.
                ///
                /// This gate is the PRIMARY defence, not a nicety, because the mount fence cannot be
                /// relied on to catch a straggler afterwards. Clearing the prefix also destroys the
                /// durable writer-epoch counter, so a recreation by the SAME server uuid is handed the
                /// very `(uuid, epoch)` the survivor still holds -- and the two are then indistinguishable
                /// to the lease protocol, which reads the survivor's renewal as its own renewer adopting a
                /// refreshed body. The fence only bites when the recreating mount is DISTINGUISHABLE (a
                /// different server uuid, or a surviving epoch counter): then the survivor's next renewal
                /// finds a slot it cannot hold and its local fence latches shut.
                ///
                /// What catches the ambiguous case is INV-1, after the fact: the straggler's append lands
                /// at `{E, 1}`-relative ids in a table the recreated pool sees as empty, and the first
                /// recovery of that namespace refuses the stream as non-contiguous rather than absorbing
                /// it. That is a loud post-mortem, not prevention -- which is why the refusal here, BEFORE
                /// anything is cleared, is the one that matters.
                ///
                /// Only on this arm: `EmptyOrProbeOnly` proves there is no slot object to read (a mount
                /// lease is itself residual), and `PoolMetaPresent` is not a recreation at all -- neither
                /// pays for the scan.
                CasOperation slots_op = bootstrap_requests.admit();
                const std::vector<NonTerminalMountSlot> held = probeNonTerminalMountSlots(slots_op, layout);
                if (!held.empty())
                {
                    String detail;
                    for (const NonTerminalMountSlot & slot : held)
                        detail += fmt::format("\n  server root '{}': {}", slot.server_root_id, slot.detail);
                    throw Exception(ErrorCodes::INVALID_STATE,
                        "content-addressed pool '{}' (prefix '{}'): missing _pool_meta, but {} mount "
                        "lease(s) under this prefix are still held — refusing to recreate the pool while "
                        "a writer may still be using it. Stop (or decommission) the holder(s) so their "
                        "mount slots become terminal, then retry; do NOT clear the prefix first, which "
                        "would leave the surviving writer appending into the new pool.{}",
                        config.server_root_id, config.pool_prefix, held.size(), detail);
                }
                throw Exception(ErrorCodes::INVALID_STATE,
                    "content-addressed pool '{}' (prefix '{}'): missing _pool_meta over a non-empty pool "
                    "prefix — refusing to bootstrap over residual data; recreate the pool or restore "
                    "_pool_meta. The pool prefix is exclusively CAS-owned.",
                    config.server_root_id, config.pool_prefix);
            }
            case BootstrapResidual::Indeterminate:
                throw Exception(ErrorCodes::INVALID_STATE,
                    "content-addressed pool '{}' (prefix '{}'): could not authoritatively list the pool "
                    "prefix to prove it is safe to bootstrap — refusing to create _pool_meta while "
                    "residual data cannot be ruled out (fail-closed).",
                    config.server_root_id, config.pool_prefix);
        }

        if (!config.skip_access_check)
        {
            /// The two STORE-LEVEL gates run before the battery writes anything, so a backend this build
            /// must refuse is refused without leaving `_probe/` debris behind. They ask the backend
            /// directly because an admitted operation deliberately has no route back to it; the predicates
            /// come from the same engine the probe operation is admitted from, so they can never be asked
            /// of a different backend than the one probed.
            Backend & probe_backend = bootstrap_requests.backendForCapabilityPredicates();
            probe_backend.checkPoolPreconditions();
            probe_backend.checkConditionalWriteSingleAttemptSupport();

            /// Give each mount a PER-MOUNT UNIQUE probe key prefix so two servers mounting the SAME
            /// shared pool concurrently never collide on the (formerly fixed) `<pool>/_probe/token` /
            /// `<pool>/_probe/cas` keys. Without this, the loser of the `putIfAbsent` race aborts startup
            /// with PreconditionFailed (and the winner's cleanup delete can cascade into the loser). With a
            /// fresh random 128-bit id per `Pool::open`, each mounter validates conditional-op support
            /// independently. A crashed mount leaves harmless `_probe/<rand>/...` debris under the `_probe/`
            /// namespace only (never the content planes) — acceptable.
            const UInt128 probe_uid = (static_cast<UInt128>(thread_local_rng()) << 64) | thread_local_rng();
            CasOperation probe_op = bootstrap_requests.admit();
            const CapabilityProbeResult probe_result = runCapabilityProbe(
                probe_op, config.pool_prefix + "/_probe/" + u128ToHex(probe_uid), config.probe_conditional_batch_delete);
            /// A writable mount may run GC, which creates and deletes intents; its writers read them.
            runIntentPrefixProbe(probe_op, layout, IntentPrefixRights::ReadWrite);
            probe_backend.pinConditionalBatchDeleteSupport(probe_result.conditional_batch_delete_supported);
        }
        else
        {
            /// skip_access_check: skip the access-check-class probe I/O (the store-precondition gate and
            /// the `_probe/` round trip above) but NOT the two fail-closed gates below — see
            /// `PoolConfig::skip_access_check`.
            ///
            /// First, whether this backend may skip the battery AT ALL. A generation-dialect (GCS)
            /// backend may not: the battery is the only thing that proves a token-exact DELETE
            /// actually carries its generation precondition, so skipping it here would let GC delete
            /// an incarnation it never condemned. Asking the backend keeps that policy where the
            /// dialect is known, instead of type-testing the concrete object storage from here.
            backend->checkSkipAccessCheckSupport();
            /// Then the single-attempt conditional-write gate, so a Native-mode backend with no
            /// working single-attempt client still fails closed at open instead of silently
            /// corrupting CAS state under blind retries later.
            backend->checkConditionalWriteSingleAttemptSupport();
            logSkippedCapabilityProbe(config.server_root_id, config.pool_prefix, "skip_access_check");
        }
    }
    /// The catalog is mandatory for every minted pool. Make it durable before `_pool_meta`: otherwise
    /// an acknowledgement-loss or definite catalog-write failure could strand an authoritative meta
    /// that makes every later open refuse the absent catalog. The catalog-only residual proof above is
    /// the narrowly-defined retry path when this opener (or a concurrent opener) completed this step
    /// but did not reach the pool-meta create.
    if (initialize_empty_catalog)
    {
        CasOperation catalog_op = bootstrap_requests.admit();
        CasRefCatalog::initializeEmptyForNewPool(catalog_op, layout);
    }
    /// `allow_mint` = writable open only: a writable `Pool::open` reaches here having just passed the
    /// zero-write residual proof above, so minting a missing `_pool_meta` is safe. A read-only/observe
    /// open never ran that proof (and there is no truly-read-only backend — `openPoolView` opens the same
    /// writable object storage and only sets `read_only`), so it must NEVER mint: an absent meta fails
    /// closed instead (spec §2).
    CasOperation meta_op = bootstrap_requests.admit();
    PoolMeta meta = PoolMeta::createOrValidate(
        meta_op, layout, config.blob_header_len, config.gc_shards, config.blob_hash_algo,
        /*allow_new=*/config.blob_hash_allow_new && !config.read_only,   /// an observe open validates, never admits
        /*allow_mint=*/!config.read_only,
        /*initial_min_reader_generation=*/mount_reader_floor);
    requireGeneration4Pool(meta, meta_op.backendDialect(), config.read_only ? PoolOpenPurpose::Read : PoolOpenPurpose::Write);
    LOG_INFO(getLogger("CasPool"), "CAS pool `{}`: reader generation {}, token dialect {}",
        layout.poolPrefix(), meta.min_reader_generation, dialectWord(*meta.token_dialect));
    if (config.gc_shards_set_explicitly && config.gc_shards != meta.gc_shards)
        LOG_WARNING(getLogger("CasPool"),
            "CAS pool `{}`: cas_gc_shards is configured {} but the pool was created with stored {}; the stored value is used",
            layout.poolPrefix(), config.gc_shards, meta.gc_shards);
    config.gc_shards = meta.gc_shards;
    const BlobHashAlgo write_algo = config.blob_hash_algo;   /// `config` is moved-from just below

    /// Private ctor: make_shared cannot reach it.
    PoolPtr store(new Pool(std::move(backend), std::move(config), std::move(meta)));
    store->setEventSink(std::move(store->config.event_sink));

    /// Register-before-first-write, belt-and-braces: `createOrValidate` above already
    /// admitted/validated the write algo, so the freshly-seeded cache must already contain it -- a
    /// violation here would mean a build/write could reach this Pool naming an algo that was never
    /// durably admitted (the invariant this whole design rests on).
    chassert(store->isAlgoAdmitted(write_algo));

    /// Per-server watermark: mint the random NONZERO `process_epoch`
    /// once per Pool (GC checks it for equality only -- a different epoch == a dead incarnation). The
    /// masking/redraw detail lives in `CasMountRuntime::mintRandomProcessEpoch`.
    store->mount_runtime.mintRandomProcessEpoch();

    /// W-ANCHOR: the per-server watermark must be durable BEFORE any object PUT. A read-only open
    /// must never mutate the pool (the probe is skipped above for the same reason), so the watermark
    /// — which rides inside the `gc/server-roots/<server_root_id>/mount` lease object — is only
    /// constructed and anchored on a writable open.
    if (!store->config.read_only)
        mountWritable(store, store->config.server_id, MountClaimPolicy::WaitForExpiry);

    return store;
}

PoolPtr Pool::openForMigration(BackendPtr backend, PoolConfig config)
{
    validateCasRequestWindow(config.cas_request_budget);
    config.read_only = true;
    config.background_watermark = false;
    backend = instrumented(std::move(backend), config.pool_prefix);

    const Layout layout(config.pool_prefix);
    CasRequests bootstrap_requests(
        backend, Fence::open(), config.boot_ms_fn, config.retry_sleep_fn, nullptr, config.cas_request_budget.request_window_ms);
    CasOperation meta_op = bootstrap_requests.admit();
    const std::optional<Object> stored = meta_op.read(layout.poolMetaKey(), Retry::standard());
    if (!stored)
        throwNoPoolToMigrate(config);
    PoolMeta meta = decodePoolMeta(stored->bytes);
    if (meta.min_reader_generation < G_WRITE_FLOOR)
        throw Exception(ErrorCodes::UNKNOWN_FORMAT_VERSION, "CAS pool meta: reader generation {} is below {}",
            meta.min_reader_generation, G_WRITE_FLOOR);
    config.gc_shards = meta.gc_shards;

    PoolPtr store(new Pool(std::move(backend), std::move(config), std::move(meta)));
    store->setEventSink(std::move(store->config.event_sink));
    return store;
}

void Pool::throwNoPoolToMigrate(const PoolConfig & config)
{
    throw Exception(ErrorCodes::INVALID_STATE,
        "content-addressed pool '{}' (prefix '{}'): no _pool_meta, so there is no pool to migrate",
        config.server_root_id, config.pool_prefix);
}

MountIncarnation Pool::captureMountIncarnation() const
{
    /// Admission first, then the epoch, then the admission again: a remount publishes the new epoch
    /// before it bumps the generation, so a generation that held across the epoch read dates the epoch.
    const uint64_t generation = mount_requests.admit().generation();
    if (incarnation_capture_hook_for_test)
        incarnation_capture_hook_for_test();
    const uint64_t writer_epoch = liveWriterEpoch();
    checkFenceOrThrow(generation);
    return MountIncarnation{.writer_epoch = writer_epoch, .fence_generation = generation};
}

void Pool::raiseReaderFloorToRefChain()
{
    constexpr uint64_t generation = G_REF_CHAIN;
    if (meta.min_reader_generation >= generation)
        return;
    CasOperation raise_op = gc_requests.admit();
    const uint64_t floor_before = meta.min_reader_generation;
    const PoolMeta raised = PoolMeta::raiseMinReaderGeneration(raise_op, pool_layout, generation);
    LOG_WARNING(getLogger("CasPool"),
        "Content-addressed pool '{}': min_reader_generation raised {} -> {}; readers below generation {} can no longer mount this pool",
        u128ToHex(meta.pool_id), floor_before, raised.min_reader_generation, generation);
    /// Only the floor is written: the rest of `meta` is already what the pool opened with.
    meta.min_reader_generation = raised.min_reader_generation;
}

void Pool::mountWritable(PoolPtr & store, UInt128 our_uuid, MountClaimPolicy policy)
{
    /// === Mount-safety startup protocol ===
    /// STRICT ORDER: validate id → claim owner (identity) → allocate durable writer_epoch → claim
    /// the mount lease (liveness) → re-read the owner → install the renewer
    /// → arm the local write fence → anchor the watermark. owner / epoch / mount / watermark are BOOTSTRAP-CONTROL writes: they
    /// establish the very right to write and run BEFORE the write fence gates ordinary data/ref/manifest
    /// mutations. Fail closed throughout.
    /// Shared by `open` (`policy = WaitForExpiry`, `our_uuid = config.server_id`) and
    /// `openForDecommission` (`policy = NoWait`, `our_uuid` = the impersonated victim owner uuid;
    /// -- the two differ only in WHO they mount
    /// as and whether a non-`Claimed`/`FencedSelf` mount result gets `open`'s bounded observation wait
    /// or an immediate refusal.
    const String & srid = store->config.server_root_id;

    /// 1. The server_root_id is a clean relative path (mirrors the config-read validation; cheap to
    ///    re-check here so a Pool opened directly in tests is held to the same contract).
    validateServerRootId(srid);

    const ObserveRefCatalog observe_catalog = [s = store.get()]()
    {
        CasOperation op = s->gc_requests.admit();
        CasRefCatalog::Snapshot snapshot = CasRefCatalog::read(op, s->pool_layout);
        snapshot.life_index.throwIfAmbiguous("CAS server-root mount safety");
        return snapshot.catalog;
    };
    /// Existing matching owner and epoch objects take fast paths that do not need an emptiness
    /// observation. Validate the mandatory authority object unconditionally before either fast path
    /// can reach a slot mutation; the callback remains available for fresh conflict rechecks below.
    (void)observe_catalog();

    /// 2. Owner anchor — IDENTITY (clock-free). A foreign uuid fails closed unless it is a verified, drained
    ///    retirement (rejoin); an absent owner over a non-empty subtree is CORRUPTED_DATA; a fresh empty root
    ///    is claimed.
    /// Every step of this protocol runs on the OPEN plane. These are bootstrap-control writes: they
    /// establish the very right to write, and the mount fence they would otherwise be gated on is
    /// either unarmed (a first open) or latched lost (a self-remount, which could then never reclaim).
    const bool is_decommission = policy == MountClaimPolicy::NoWait;
    const RetiredOwnerPolicy claim_retired_policy
        = is_decommission ? RetiredOwnerPolicy::AcceptForDecommission : RetiredOwnerPolicy::RejoinIfVerified;
    const RetiredOwnerPolicy recheck_retired_policy
        = is_decommission ? RetiredOwnerPolicy::AcceptForDecommission : RetiredOwnerPolicy::Refuse;
    CasOperation owner_op = store->gc_requests.admit();
    const uint64_t owner_life = claimOwnerOrThrow(
        owner_op, store->pool_layout, srid, our_uuid, observe_catalog, claim_retired_policy,
        store->mountEventSink());
    store->recorded_owner_life = owner_life;

    const auto now_ms = []() -> uint64_t
    {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    };

    /// 3. Durable-monotone writer_epoch — CAS-bump the sticky `epoch` object. THE BRIDGE: this
    ///    durable value REPLACES the random `process_epoch` for identity, so the watermark + every
    ///    manifest ref carries it (the random mint above stays for the read-only
    ///    path, which never reaches here). The epoch-aware sweep reads this value.
    /// Mutable: a GC fence of our fresh lease during open (expiry mid-open racing a GC round) is
    /// recoverable — a fence costs an epoch, so the fence-recovery loop below re-allocates a fresh
    /// writer_epoch and re-claims (the TLA+-checked `NoPermanentWedge` invariant).
    CasOperation epoch_op = store->gc_requests.admit();
    uint64_t writer_epoch = allocateWriterEpoch(
        epoch_op, store->pool_layout, srid, observe_catalog);
    store->mount_runtime.setProcessEpoch(writer_epoch, std::memory_order_relaxed);

    /// 4. Mount lease — LIVENESS. Decide over the current mount object using the wall-clock `now_ms`
    ///    hoisted above.
    const uint64_t ttl_ms = static_cast<uint64_t>(store->config.mount_lease_ttl_ms.count());

    /// `Pool::open` validated the CAS request budget before any writable publication. The controller
    /// gates Pool's ref-mutation paths; the values below derive observation and publication horizons.
    /// Poll twice per renew period so a live holder's renewal is always observed within the
    /// observation window. Derived from existing config — no new knob.
    const uint64_t poll_interval_ms = std::max<uint64_t>(
        1, static_cast<uint64_t>(store->config.mount_renew_period.count()) / 2);
    /// routes through `mount_runtime.waitSleep` (which itself routes through
    /// `config.wait_sleep_fn` when a test injected one) rather than a bare `sleep_for` directly, so
    /// a test intercepting `wait_sleep_fn` observes every wait `open` can block on. This observation poll is
    /// the only one.
    const auto sleep_ms = [s = store.get()](uint64_t ms) { s->mount_runtime.waitSleep(ms); };
    /// Operator-visible log the moment startup decides to watch a stale-looking self-mount (the
    /// disk-open path blocks up to ~threshold_ms here, so a silent block would be confusing). May
    /// fire more than once per open: the observation restarts (and re-logs) every time the watched
    /// lease's write-token changes before the full threshold elapses.
    const auto on_wait_start = [&srid](const MountLease & held, uint64_t threshold_ms)
    {
        LOG_INFO(getLogger("CasPool"),
            "CAS mount '{}': a stale-looking mount lease is held by uuid={} epoch={} pid={} "
            "hostname={} (expires_at_ms={}); observing its write-token for up to ~{} ms before "
            "reclaiming. If a second server is genuinely live, its renewals will keep restarting "
            "the observation and startup will eventually abort as a live double-start.",
            srid, u128ToHex(held.server_uuid), held.writer_epoch, held.pid, held.hostname,
            held.expires_at_ms, threshold_ms);
    };

    /// Mount-slot writer audit (the "foreign writer" instrument): route every mount-slot
    /// write/conflict event through the Pool's own sink. The factory installs the configured sink
    /// before this mount protocol starts, including before either runtime worker can emit.
    /// The sink is falsy while no event can be delivered. It points at the `Pool`: the runtime-owned
    /// renewer and workers that use it stop before `Pool` destruction reaches the event dispatcher.
    const CasEventSink emit_mount_event = store->mountEventSink();

    Pool * raw = store.get();

    /// Crash-recovery (`WaitForExpiry` only): a hard-killed prior incarnation leaves a stale,
    /// unreleased mount lease. Rather than aborting, OBSERVE that lease's write-token (never its
    /// stamped `expires_at_ms` against our wall clock) until it has held stable for the full
    /// rate-bound threshold, then reclaim it; a genuinely live second server keeps renewing the
    /// token and is (after bounded restarts) reported as LiveDoubleStart. The reclaim is
    /// token-guarded (see `claimMountAwaitingExpiry`), so a live twin is never stolen from.
    /// `NoWait` skips this observation entirely (see the policy branch below).
    ///
    /// Fence-recovery loop: if the GC fences our own fresh lease while we are opening
    /// (the lease expired mid-open — e.g. a slow first beat — and a GC round fenced it), that is a
    /// RECOVERABLE state, not a wedge: a fence costs an epoch, so allocate a fresh writer_epoch and
    /// re-claim. Bounded so a pathological fence storm still fails closed. The fence can surface two
    /// ways: `claimMount` observes an already-fenced own slot (`FencedSelf`), or the renewer's adopt
    /// races a fence between its GET and CAS (`MountFencedException` from `start()`).
    /// which certificate of death (if any) justified the reclaim FINALLY adopted below
    /// (the last iteration's `claim` before `break` -- `claim` itself is loop-scoped). Read after the
    /// loop to classify (and log) an unclean reclaim.
    MountPriorState claimed_prior = MountPriorState::None;
    /// The `last_unclean_epoch` the adopted claim wrote, published with the epoch below.
    uint64_t claimed_last_unclean_epoch = 0;
    /// The pre-I/O boot-clock instant of the claim attempt FINALLY adopted below -- survives the
    /// `break` so the arm below can detect a claim that consumed the lease TTL and re-anchor before
    /// arming.
    uint64_t claim_anchor_boot_ms = 0;
    constexpr int max_fence_recoveries = 3;
    for (int fence_recovery = 0; ; ++fence_recovery)
    {
        MountClaimResult claim;
        if (policy == MountClaimPolicy::WaitForExpiry)
        {
            CasOperation claim_op = store->gc_requests.admit();
            const OwnerExpectation foreign_reclaim_owner{
                .server_uuid = our_uuid, .owner_life = owner_life, .retired = RetiredOwnerPolicy::Refuse};
            const bool unsafe = store->config.unsafe_remount_no_delay;
            if (unsafe)
            {
                /// One bare attempt first: a slot held by OUR uuid under an older epoch is reclaimed at
                /// once under the operator's authorization, carrying the exact token this read saw so a
                /// slot that moves in between is refused. Every outcome but a claim (an absent slot
                /// freshly minted) falls through to the ordinary observed path
                /// below.
                claim = claimMount(claim_op, store->pool_layout, srid, our_uuid, writer_epoch, now_ms(), ttl_ms,
                                   /*proven_dead_incarnation=*/{}, emit_mount_event, /*unsafe_reclaim_authorization=*/{}, foreign_reclaim_owner);
                if (claim.kind == MountClaimResult::LiveDoubleStart && claim.etag
                    && claim.body && claim.body->server_uuid == our_uuid)
                    claim = claimMount(claim_op, store->pool_layout, srid, our_uuid, writer_epoch, now_ms(), ttl_ms,
                                       {}, emit_mount_event, /*unsafe_reclaim_authorization=*/claim.etag, foreign_reclaim_owner);
            }
            /// A `FencedSelf`, a foreign-uuid `LiveDoubleStart`/`ForeignOwner`, or a raced
            /// `LiveDoubleStart` the authorization above did not cover falls through here and re-runs
            /// the bare `claimMount` a second time inside `claimMountAwaitingExpiry`'s own loop; under
            /// the knob that means the same conflict is recorded twice in the mount audit stream for
            /// one open. The outcome this open ends in is unaffected -- only the audit stream gains a
            /// duplicate row, and only when the knob is set.
            if (!unsafe || claim.kind != MountClaimResult::Claimed)
                claim = claimMountAwaitingExpiry(
                    claim_op, store->pool_layout, srid, our_uuid, writer_epoch,
                    [&now_ms]() { return now_ms(); }, [raw] { return raw->bootMsNow(); },
                    ttl_ms, poll_interval_ms, sleep_ms, on_wait_start, emit_mount_event, foreign_reclaim_owner);
        }
        else
        {
            /// NoWait (decommission gate): a single unobserved attempt -- no bounded wait-and-retry
            /// for a stale-looking lease to lapse. Anything but Claimed/FencedSelf below is refused
            /// immediately.
            /// No owner expectation: the admin impersonates the owner it retires, so whose life counts as
            /// "ours" is ambiguous, and it never reclaims another uuid's body.
            CasOperation claim_op = store->gc_requests.admit();
            claim = claimMount(claim_op, store->pool_layout, srid, our_uuid, writer_epoch,
                now_ms(), ttl_ms, /*proven_dead_incarnation=*/{}, emit_mount_event);
        }
        if (claim.kind == MountClaimResult::FencedSelf)
        {
            if (fence_recovery >= max_fence_recoveries)
                throw Exception(ErrorCodes::ABORTED,
                    "CAS mount '{}': our own mount lease was GC-fenced repeatedly during open "
                    "({} recoveries exhausted) — a fresh writer_epoch kept being fenced before we "
                    "could adopt it. This should not persist; investigate GC fence-out timing.",
                    srid, max_fence_recoveries);
            CasOperation reallocate_op = store->gc_requests.admit();
            writer_epoch = allocateWriterEpoch(
                reallocate_op, store->pool_layout, srid, observe_catalog);
            store->mount_runtime.setProcessEpoch(writer_epoch, std::memory_order_relaxed);
            continue;
        }
        if (claim.kind != MountClaimResult::Claimed)
        {
            if (policy == MountClaimPolicy::NoWait)
            {
                /// No FORCE variant, no wait-and-observe: the decommission gate treats any live-looking
                /// or foreign-owner lease as an immediate refusal, and names the terminal states it
                /// accepts, because `Expired` in system.cas_pool_members is wall-clock arithmetic this claim
                /// never trusts. A raced write that observed nobody has no holder to describe.
                const String holder = claim.body
                    ? fmt::format("mount lease held by uuid={} epoch={} pid={} hostname={} (expires_at_ms={})",
                                  u128ToHex(claim.body->server_uuid), claim.body->writer_epoch,
                                  claim.body->pid, claim.body->hostname, claim.body->expires_at_ms)
                    : String("the conditional write that lost the mount slot observed nothing at the key, "
                             "so the holder is unknown to this server");
                throw Exception(ErrorCodes::ABORTED,
                    "CAS decommission '{}': pool member is alive or contended — {}. Refusing; there is no FORCE "
                    "variant. A member can be removed only once its mount slot is terminal in system.cas_pool_members "
                    "(server_root_id = '{}'): state = 'Terminated' (the server stopped cleanly) or state = 'Fenced' "
                    "(its lease was durably revoked). A hard-killed member shows state = 'Expired' first and is not removable "
                    "yet. The disk's GC leader fences it at the start of a GC round, once it has seen the lease unchanged "
                    "for about one cas_mount_lease_ttl_ms plus one cas_mount_renew_period_ms, so the wait can be one "
                    "GC round longer. SYSTEM CAS GC RUN on the leader (is_leader = 1 in system.cas_gc) can "
                    "trigger the fence, but the run that fences must come at least that long after the first run "
                    "that saw the lease. "
                    "Then rerun this command.",
                    srid, holder, srid);
            }
            /// LiveDoubleStart (waited out the bound → a live twin) or ForeignOwner → fail closed
            /// with the actionable, multi-line startup error.
            throw Exception(ErrorCodes::ABORTED, "{}", mountDoubleStartMessage(srid, claim.body));
        }
        claimed_prior = claim.prior;
        claimed_last_unclean_epoch = claimedLastUncleanEpoch(claim, srid);

        /// The owner may have moved since the claim began: a tombstone, a rollback or a rejoin. Nothing
        /// below runs under an owner this process did not start under.
        CasOperation recheck_op = store->gc_requests.admit();
        recheckOwnerAfterClaim(recheck_op, store->pool_layout, srid,
            OwnerExpectation{.server_uuid = our_uuid, .owner_life = owner_life, .retired = recheck_retired_policy},
            writer_epoch, emit_mount_event);

        /// The mount object now holds OUR live (uuid, epoch) body. `installRenewer` constructs the renewer
        /// -- which ADOPTS that very (uuid, epoch) slot rather than self-tripping the double-start guard --
        /// AND wires its `minActive` build-watermark reader, its event sink, and the fence-coupling
        /// runtime-owned synchronous renewal driver, all captured on `mount_runtime`.
        store->mount_runtime.installRenewer(our_uuid, writer_epoch, claimed_last_unclean_epoch, now_ms);
        try
        {
            claim_anchor_boot_ms = store->mount_runtime.startRenewer();
        }
        catch (const MountFencedException &)
        {
            /// The GC fenced our fresh lease between the renewer's adopt GET and CAS. Recoverable:
            /// drop this renewer, take a fresh epoch, and re-claim.
            if (fence_recovery >= max_fence_recoveries)
                throw;
            store->mount_runtime.renewerReset();
            CasOperation refenced_epoch_op = store->gc_requests.admit();
            writer_epoch = allocateWriterEpoch(
                refenced_epoch_op, store->pool_layout, srid, observe_catalog);
            store->mount_runtime.setProcessEpoch(writer_epoch, std::memory_order_relaxed);
            continue;
        }
        break;
    }

    /// A reclaim over a predecessor whose death was NOT proven clean may still have a conditional PUT
    /// from that predecessor in flight -- `Fenced`, `UncleanObserved`, and `UncleanUnsafe` are exactly
    /// the three `MountPriorState`s with no such proof (`UncleanUnsafe` has no proof at all, not merely
    /// no proof of a CLEAN death: it is the operator's explicit `cas_unsafe_remount_no_delay`
    /// acceptance of that risk, with no observation behind it). `Clean`, drained farewell, and `None`, a
    /// fresh mount with nothing to hand over, are the proven ones.
    /// An EXHAUSTIVE switch, not a positive allowlist -- a future `MountPriorState`
    /// enumerator with no proof of clean death must fail the BUILD (a missing `-Wswitch` case), never
    /// silently fall through to "clean".
    ///
    /// There is no wait here. Recovery does not trust listings: it walks each ref stream from `_ckpt` and
    /// closes a chain that ends in an epoch that may have ended uncleanly (`last_unclean_epoch`) with a
    /// tombstone in the slot after its last record, written as a conditional create. A straggler's own
    /// conditional create then loses to the occupied slot whenever it arrives. After a clean end the lanes
    /// were drained before the farewell; a recovery tombstone may still be in flight, but only into a chain
    /// at or below `last_unclean_epoch`, which this claim inherits and never lowers, so recovery seals that
    /// chain too. What this classification keeps is an operator-visible line for an unclean predecessor,
    /// and the exhaustive switch as the build-time guard.
    bool unclean_reclaim = false;
    switch (claimed_prior)
    {
        case MountPriorState::None:
        case MountPriorState::Clean:
            unclean_reclaim = false;
            break;
        case MountPriorState::Fenced:
        case MountPriorState::UncleanObserved:
        case MountPriorState::UncleanUnsafe:
            unclean_reclaim = true;
            break;
    }
    if (unclean_reclaim)
    {
        LOG_INFO(getLogger("CasPool"),
            "Content-addressed mount {} follows a predecessor whose death was not proven clean "
            "(writer_epoch {}). Opening without a grace period: a still-in-flight conditional PUT from "
            "that predecessor is fenced by the recovery seal, whenever it arrives.{}", srid, writer_epoch,
            claimed_prior == MountPriorState::UncleanUnsafe
                ? " (reclaimed without observation under cas_unsafe_remount_no_delay)"
                : "");
    }

    /// Arm the local write fence: cache (uuid, epoch) and set the boottime deadline at the claim
    /// attempt's anchor + ttl (NOT `bootMsNow()` here -- arming from a post-I/O instant would authorize
    /// mutations under a deadline the durable lease never actually backs). From here ordinary ref
    /// mutations (appendRefOps) are fence-gated via mayMutate.
    const uint64_t ttl_ms_u = static_cast<uint64_t>(store->config.mount_lease_ttl_ms.count());
    const uint64_t safety_ms = store->config.cas_request_budget.lease_safety_margin_ms;
    const uint64_t safe_deadline = claim_anchor_boot_ms > std::numeric_limits<uint64_t>::max() - ttl_ms_u
        ? std::numeric_limits<uint64_t>::max() - safety_ms
        : claim_anchor_boot_ms + ttl_ms_u - safety_ms;
    const uint64_t now_boot_ms = store->bootMsNow();
    const uint64_t period_ms = static_cast<uint64_t>(store->config.mount_renew_period.count());
    const uint64_t envelope_ms = store->config.cas_request_budget.attemptEnvelopeMs();
    const uint64_t two_envelopes_ms = envelope_ms > std::numeric_limits<uint64_t>::max() / 2
        ? std::numeric_limits<uint64_t>::max() : 2 * envelope_ms;
    const uint64_t renewal_window_ms = store->config.background_watermark
        ? (two_envelopes_ms > std::numeric_limits<uint64_t>::max() - period_ms
              ? std::numeric_limits<uint64_t>::max() : period_ms + two_envelopes_ms)
        : two_envelopes_ms;
    /// Preserve one ordinary cadence followed by one physical renewal attempt (a write and its
    /// settlement read: two envelopes) inside the safe lease window. If that publication horizon was
    /// consumed, re-anchor synchronously before opening the fence; the renewer independently retains
    /// its per-request deadline checks. STRICT, like `CasMountRuntime::admit`: a horizon that fits
    /// exactly still starts a renewal the fence would then refuse.
    const bool renewal_window_fits = now_boot_ms <= safe_deadline
        && renewal_window_ms < safe_deadline - now_boot_ms;
    if (!renewal_window_fits)
    {
        /// The claim path outlived the lease TTL: its anchor can no longer authorize an armed fence (a
        /// successor may have legally started reclaiming). Re-anchor with ONE fresh conditional lease
        /// write -- it fails closed if anything took the slot meanwhile -- and arm from the new attempt's
        /// anchor.
        ///
        /// Reaching this means the claim's adoption write outran the safe lease window
        /// TTL, which `validateCasRequestBudget` already refuses to configure. It stays because a stalled
        /// socket can still outlive a budget, and its recovery is one conditional write that fails closed;
        /// it is LOUD rather than fatal because a slow open under a healthy protocol is not a reason to
        /// refuse to start.
        const uint64_t since_claim_ms = now_boot_ms > claim_anchor_boot_ms ? now_boot_ms - claim_anchor_boot_ms : 0;
        LOG_WARNING(getLogger("CasPool"),
            "Content-addressed mount {}: the open took {} ms since the mount claim, which left too little of the "
            "lease TTL ({} ms) to arm the write fence; re-writing the lease first",
            srid, since_claim_ms, ttl_ms_u);
        claim_anchor_boot_ms = store->mount_runtime.renewRenewerForStartupOnce();
    }
    store->mount_runtime.setLiveWriterEpoch(writer_epoch, claimed_last_unclean_epoch);
    store->armMountFence(
        our_uuid,
        writer_epoch,
        claim_anchor_boot_ms > std::numeric_limits<uint64_t>::max() - ttl_ms_u
            ? std::numeric_limits<uint64_t>::max()
            : claim_anchor_boot_ms + ttl_ms_u);
    /// Gate the two persistent runtime workers with `background_watermark`: production sets it
    /// (`background_watermark` = context != nullptr && !read_only) and `openForDecommission` forces it,
    /// so the decommission tests run the pair too. The other unit-test opens leave it off and drive
    /// `renewWatermarkOnce` explicitly, relying on the armed sub-TTL deadline, never on a loop.
    /// The synchronous renewer is still started above (it must adopt the mount and arm the fence on
    /// every writable open); only the worker pair is conditional. The merged
    /// heartbeat renews at `mount_renew_period` — one beat now renews the lease and the floor.
    if (store->config.background_watermark)
        store->mount_runtime.startBackgroundWorkers(store->config.mount_renew_period);
}

PoolPtr Pool::openForDecommission(BackendPtr backend, PoolConfig config, const String & victim_srid)
{
    backend = instrumented(std::move(backend), config.pool_prefix);
    validateServerRootId(victim_srid);

    config.server_root_id = victim_srid;
    config.read_only = false;
    /// The pool exists (the calling disk validated it), so no probe writes are needed. This also
    /// means the capability battery never runs here, and — unlike the writable `Pool::open` path —
    /// `checkSkipAccessCheckSupport` is deliberately NOT consulted, so a generation-dialect (GCS)
    /// backend can still be decommissioned. The fail-closed tradeoff inverts for this operation:
    /// refusing an ordinary mount costs availability and protects data, whereas refusing a
    /// decommission strands a pool with a dead replica in it and leaves the operator no way forward.
    config.skip_access_check = true;
    logSkippedCapabilityProbe(
        victim_srid, config.pool_prefix, fmt::format("decommission of pool member '{}'", victim_srid));
    /// The admin claim must be RENEWED like any writable mount: the host disk may be observe-only
    /// (background_watermark=false), but an unrenewed claim (one mount lease TTL) aborts any long drain midway.
    config.background_watermark = true;
    /// Bounded by the lease, like the startup re-anchor: an admin claim that cannot renew ends rather than
    /// pauses.
    config.bounded_background_renewal = true;
    validateWritableMountTiming(config);

    Layout layout(config.pool_prefix);

    /// Impersonate the victim: decommission acts as "the next incarnation of that server". The claim
    /// below is then EXACTLY the crash-recovery reclaim semantics (`MountClaimPolicy::NoWait`): a
    /// fenced/terminated/clean-farewell lease reclaims; a live lease refuses immediately (no bounded
    /// observation wait -- see `mountWritable`). Owner anchor absent + mount absent = nothing to
    /// decommission. A tombstoned owner of the victim is accepted: a rerun resumes over its own tombstone.
    /// The open plane: this factory impersonates the victim to take its mount, so there is no lease of
    /// ours to be gated on until the claim below establishes one. `config.retry_sleep_fn` must travel
    /// with `config.boot_ms_fn`: a retry loop bound to a frozen test clock that only a fake sleep
    /// advances would otherwise retry forever against this engine's default REAL sleep, which never
    /// calls it -- the deadline it measures against would never appear to elapse.
    CasRequests bootstrap_requests(
        backend, Fence::open(), config.boot_ms_fn, config.retry_sleep_fn, nullptr, config.cas_request_budget.request_window_ms);
    CasOperation owner_op = bootstrap_requests.admit();
    std::optional<UInt128> victim_uuid = readOwnerUuid(owner_op, layout, victim_srid);
    if (!victim_uuid)
    {
        if (const auto mount = owner_op.read(layout.mountKey(victim_srid), Retry::standard()))
            victim_uuid = decodeMountLease(mount->bytes).server_uuid;   /// partial hand-cleanup: adopt from the lease
        else
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "CAS decommission '{}': unknown pool member (no owner anchor and no mount lease). "
                "Nothing to decommission; if victim objects linger without a slot, run cas-fsck.",
                victim_srid);
    }
    config.server_id = *victim_uuid;

    /// A member of this build always has a counter next to its owner. An absent counter is a state left by
    /// 26.6.4 or by a process that died between the owner create and the counter create; minting one here
    /// would hand out epoch 1 again over whatever that member wrote.
    if (!owner_op.read(layout.epochKey(victim_srid), Retry::standard()))
        throw Exception(ErrorCodes::CORRUPTED_DATA,
            "CAS decommission '{}': no epoch counter '{}'; a decommission never creates one. Start the server with a new "
            "server_root_id; see decommission compatibility in the CAS migration docs",
            victim_srid, layout.epochKey(victim_srid));

    backend->checkConditionalWriteSingleAttemptSupport();
    /// Decommission operates on an EXISTING pool member (an owner anchor / mount lease was just found), so
    /// `_pool_meta` must already be present. It never bootstraps: `allow_mint=false` so an absent meta
    /// (a partially-erased pool whose owner anchor survives) fails closed with INVALID_STATE rather than
    /// minting a fresh identity here (spec §2).
    CasOperation meta_op = bootstrap_requests.admit();
    PoolMeta meta = PoolMeta::createOrValidate(
        meta_op, layout, config.blob_header_len, config.gc_shards, config.blob_hash_algo, /*allow_new=*/false,   /// a tool never admits a new algorithm
        /*allow_mint=*/false);
    requireGeneration4Pool(meta, meta_op.backendDialect());
    config.gc_shards = meta.gc_shards;
    const BlobHashAlgo write_algo = config.blob_hash_algo;   /// `config` is moved-from just below

    /// Private ctor: make_shared cannot reach it.
    PoolPtr store(new Pool(std::move(backend), std::move(config), std::move(meta)));
    store->setEventSink(std::move(store->config.event_sink));
    store->decommission_admin = true;

    /// Before `mountWritable` below: it starts the lease renewer, and a sleep installed after that races
    /// with it. The three request planes took the same sleep in the constructor.
    if (store->config.retry_sleep_fn)
        store->ref_ledger.setCasRetrySleepForTest(store->config.retry_sleep_fn);

    /// Register-before-first-write, belt-and-braces: same invariant `open` asserts.
    chassert(store->isAlgoAdmitted(write_algo));

    /// No random `process_epoch` mint here: `open` pays that prologue because its read-only path
    /// never reaches `mountWritable` and so needs SOME nonzero epoch, but this factory is
    /// writer-only -- `mountWritable` below unconditionally overwrites `process_epoch` with the
    /// freshly allocated durable `writer_epoch` before anything could observe the zero-initialized
    /// default.
    mountWritable(store, *victim_uuid, MountClaimPolicy::NoWait);
    return store;
}

Pool::~Pool()
{
    /// Nothing here may escape: a destructor is `noexcept` by default, so any throw terminates the
    /// process. Each phase is guarded separately because `finishTeardown` re-enters
    /// `stopBackgroundWorkers`; guarding only the first call would leave the second one unguarded.
    const auto guarded = [](auto && phase, const char * what)
    {
        try
        {
            phase();
        }
        catch (...)
        {
            /// `tryLogCurrentException` allocates, and can itself throw under the memory pressure that
            /// caused the teardown failure.
            try
            {
                tryLogCurrentException(getLogger("CasPool"), what);
            }
            catch (...) // NOLINT(bugprone-empty-catch)
            {
            }
        }
    };

    /// 1. Stop and join both persistent mount-runtime workers before draining or releasing the renewer.
    guarded([this]
    {
        if (config.teardown_phase1_throw_for_test)
            config.teardown_phase1_throw_for_test();
        mount_runtime.stopBackgroundWorkers();
    }, "CAS pool teardown: stopping background workers");

    /// 2. The farewell marker the renewer's `release` writes is a certificate that no append or lane
    /// tombstone of this incarnation can land after it. A recovery tombstone with an unknown outcome is not
    /// drained; it targets a chain at or below `last_unclean_epoch`, which the successor inherits and seals
    /// too. A successor treats the marker as proof of a
    /// clean death (`MountPriorState::Clean`, no observation wait needed). Writing it without an actual
    /// drain would be a protocol-safety bug: an uncertain PUT this incarnation is still resolving could
    /// land after the successor already reclaimed and started mutating. `drainRefLanesForShutdown` is
    /// bounded by one attempt's worth of budget plus the lease safety margin, and stays on `Pool`
    /// between the two mount-runtime teardown steps.
    ///
    /// False by default, rather than assigned from the drain: swallowing a drain failure must never
    /// forge the clean-release marker.
    bool drained = false;
    guarded([this, &drained]
    {
        if (config.teardown_phase2_throw_for_test)
            config.teardown_phase2_throw_for_test();
        const bool ref_lanes_drained = ref_ledger.drainRefLanesForShutdown(
            config.cas_request_budget.attemptEnvelopeMs() + config.cas_request_budget.lease_safety_margin_ms);
        drained = ref_lanes_drained && !writerCleanupDutiesPending() && !farewell_withheld;
    }, "CAS pool teardown: draining ref lanes");

    /// 3. Retire the merged heartbeat. This always runs after phase 2, even when that phase failed, and
    /// gets the captured fail-closed drain result.
    guarded([this, drained]
    {
        if (config.teardown_phase3_throw_for_test)
            config.teardown_phase3_throw_for_test();
        mount_runtime.finishTeardown(drained);
    }, "CAS pool teardown: finishing mount teardown");
}

bool Pool::tryDispatchDetached(std::function<void(DetachedStopToken)> task)
{
    /// Admission is exception-safe in this order: allocate FIRST, then check-and-count under the
    /// mutex, then arm. Counting before allocating would strand a count that nothing can decrement,
    /// and every later drain would then run to its full deadline.
    DetachedTaskLease lease(shared_from_this(), detached_work, config.detached_lease_release_hook_for_test);
    DetachedStopToken token(detached_work);

    if (config.detached_dispatch_fault_for_test == DetachedDispatchFault::ThrowBeforeLaunch)
        throw Exception(ErrorCodes::ABORTED, "CAS detached dispatch: injected pre-admission failure");

    {
        std::lock_guard lock(detached_work->mutex);
        if (detached_work->stopping)
            return false;
        ++detached_work->in_flight;
    }
    lease.arm();

    try
    {
        if (config.detached_dispatch_fault_for_test == DetachedDispatchFault::RefuseLaunch)
            throw Exception(ErrorCodes::ABORTED, "CAS detached dispatch: injected launch failure");

        ThreadFromGlobalPool([lease, token, task]() mutable
        {
            task(token);
        }).detach();
    }
    catch (...)
    {
        /// The launch failed. `lease` is destroyed as this scope unwinds and performs the release in
        /// order. Log best-effort under a nested guard: `tryLogCurrentException` allocates, and memory
        /// pressure is one of the conditions that brings us here.
        try
        {
            tryLogCurrentException(getLogger("CasPool"), "CAS detached dispatch failed to launch");
        }
        catch (...) // NOLINT(bugprone-empty-catch)
        {
        }
        return false;
    }
    return true;
}

void Pool::cancelIdleOwnCreatingRows(const std::function<bool()> & stop_requested)
{
    /// The pass keeps the mount fence but backs off on the open plane's sleep, which `beginTeardown` wakes;
    /// the mount plane's sleep would hold a scheduler join for a whole pause.
    ref_ledger.cancelIdleOwnCreatingRows(
        [this] { return !teardownBegun(); }, [this](uint64_t ms) { gc_requests.sleepFor(ms); }, stop_requested);
}

void Pool::beginTeardown() noexcept
{
    {
        std::lock_guard lock(detached_work->mutex);
        detached_work->stopping.store(true, std::memory_order_release);
    }
    detached_work->cv.notify_all();
}

bool Pool::teardownBegun() const noexcept
{
    return detached_work->stopping.load(std::memory_order_acquire);
}

bool Pool::stopAndDrainDetachedWork(uint64_t deadline_ms)
{
    beginTeardown();
    std::unique_lock lock(detached_work->mutex);
    return detached_work->cv.wait_for(lock, std::chrono::milliseconds(deadline_ms),
                                      [this] { return detached_work->in_flight == 0; });
}

uint64_t Pool::detachedWorkInFlight() const
{
    std::lock_guard lock(detached_work->mutex);
    return detached_work->in_flight;
}

bool Pool::detachedWorkStoppingForTest() const
{
    return teardownBegun();
}

void Pool::setDetachedDrainDeadlineBudgetForTest(const CasRequestBudget & budget)
{
    config.cas_request_budget = budget;
}

void Pool::forgetDisk(const std::function<void()> & stop_and_join_gc, const String & reason)
{
    /// FORGET joins both mount-runtime workers (and, via `stop_and_join_gc`, the GC threads), so it
    /// MUST run on the admin/query thread — never a pool thread, whose join of itself would deadlock. The
    /// guard is a programming-error assertion (a self-join hangs; it never corrupts), so a chassert is the
    /// right severity, not a release fail-close.
    const ThreadName tn = getThreadName();
    chassert(tn != ThreadName::CAS_REMOUNT && tn != ThreadName::CAS_GC_SCHEDULER
             && tn != ThreadName::CAS_GC_HEARTBEAT
             && "SYSTEM CAS FORGET must not run on a CAS pool thread (self-join deadlock)");

    /// Idempotent: an already-terminal `Vanished` pool (a second FORGET, or a pool that naturally vanished
    /// as replaced) is already the terminal truth — nothing to force, and re-running the teardown
    /// would double-retire the renewer. `IdentityLost`/`TransientNotLive`/`Live` all proceed (FORGET is
    /// their escape hatch). Reading `isVanished()` here without the lock is safe: only a terminal transition
    /// sets it, terminal states are absorbing, and a natural transition that wins concurrently below merely
    /// makes our own `enterVanished` a no-op (first terminal transition wins).
    if (mount_runtime.isVanished())
        return;

    /// This protocol deliberately does NOT arm the open plane. The GC join at (3+4) would be bounded
    /// by it, but an already-latched self-remount completes its current step before the loop bails at
    /// (5a), and that step's pool-identity probe is admitted on the open plane -- an arm here refuses
    /// it, so the reclaim `finishTeardown` is written to override could never happen. Server shutdown
    /// arms instead: it joins the same scheduler with no remount step to preserve.
    ///
    /// (1) Publish the terminal-intent latch FIRST (spec §5). The runtime stops latching remounts and
    /// the remount loop bails at its next step boundary, so every join below is bounded to one step + one
    /// backend timeout.
    mount_runtime.publishVanishedIntent();

    /// (2) Trip the local fence — the deliberate decommission act (allowed on a live disk). No durable-
    /// effect write admits past this point (the fence-generation gate). The lifecycle does not move: with the
    /// intent published, `tripMountLost` skips `noteLeaseLost`, so the pool stays `Live` until `enterVanished`.
    mount_runtime.tripMountLost();

    /// (3+4) Stop the GC scheduler (clears its leadership and JOINS its worker + heartbeat threads) BEFORE
    /// the Pool-side teardown, so no round writes `gc/state` under a disk we are decommissioning. Injected
    /// because the scheduler is owned above the Pool (a no-op in unit / read-only / clickhouse-disks
    /// contexts that run none). Runs OUTSIDE `remount_mutex` (spec §3 join discipline).
    if (stop_and_join_gc)
        stop_and_join_gc();

    /// (5a) Stop and join both persistent mount-runtime workers outside `remount_mutex`.
    mount_runtime.stopBackgroundWorkers();

    /// A remount attempt already IN FLIGHT when step 1 published the intent completes its current step
    /// before the loop bails (the "one step + one backend timeout" bound of §5), and a successful reclaim in
    /// that window re-arms the local fence (`lost = false`). Now that the remount worker is JOINED and can
    /// never run again, re-latch the fence so the terminal `mayMutate() == false` holds regardless of any
    /// such raced reclaim. Idempotent; the durable mount lease the reclaim wrote is retired by the
    /// `finishTeardown` below (it operates on whatever renewer is current — the reclaimed one).
    mount_runtime.tripMountLost();

    /// (5b) Drain the ref lanes (bounded by one attempt's budget + safety margin) to learn whether a clean
    /// farewell is EARNED — exactly the `~Pool` rule.
    const bool ref_lanes_drained = ref_ledger.drainRefLanesForShutdown(
        config.cas_request_budget.attemptEnvelopeMs() + config.cas_request_budget.lease_safety_margin_ms);
    const bool drained = ref_lanes_drained && !writerCleanupDutiesPending();

    /// (3+5c) Retire the merged heartbeat: a clean-release farewell ONLY if the lanes provably drained,
    /// otherwise publish NO terminal marker so the lease expires by observation (never an unearned
    /// clean farewell). The workers were already joined above. Outside `remount_mutex`.
    mount_runtime.finishTeardown(drained);

    /// The pool object OUTLIVES this FORGET (it stays registered, `Vanished(forgotten)`, until DROP/restart),
    /// so `~Pool` will re-run the same teardown. Drop the renewer now so that later teardown finds none and
    /// skips it: `MountLeaseRenewer::release` is admitted only from `Active`, so a renewer already released
    /// here must not be released again. `renewerReset` is safe now: both renewer-driving workers are joined.
    mount_runtime.renewerReset();

    /// (6) Publish the terminal state + WARN, under remount serialization — matching the natural-transition
    /// contract. Every pool thread is already joined, so taking `remount_mutex` here cannot self-deadlock.
    /// `reason` is the message (with the operator's decommission timestamp) that
    /// `throwIfLifecycleTerminal` surfaces to store-class callers.
    {
        std::lock_guard g(remount_mutex);
        mount_runtime.enterVanished(PoolLifecycle::VanishedForgotten, reason);
    }
}

/// The plain-object surface (namespace files + mountpoint objects) is implemented by the stateless
/// `plain_objects` component; these are thin delegates preserving the API.
void Pool::putNamespaceFile(const NamespaceLifeId & life, const String & name, const String & bytes)
{
    plain_objects.putNamespaceFile(life, name, bytes);
}

std::optional<String> Pool::getNamespaceFile(const NamespaceLifeId & life, const String & name)
{
    return plain_objects.getNamespaceFile(life, name);
}

std::vector<String> Pool::listNamespaceFiles(const NamespaceLifeId & life)
{
    return plain_objects.listNamespaceFiles(life);
}

uint64_t Pool::minActive()
{
    return mount_runtime.minActive();
}

uint64_t Pool::peekNextBuildSeq()
{
    return mount_runtime.peekNextBuildSeq();
}

bool Pool::tryRemountOnce()
{
    const uint64_t attempt_no = remount_attempt_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    const String & srid = config.server_root_id;
    std::string_view step = "entry";
    bool succeeded = false;
    uint64_t result_writer_epoch = 0;
    String error;
    /// The row's verdict, set before each return: the scope exit below cannot tell the returns apart.
    CasEventStatus row_status = CasEventStatus::Failed;
    CasReasonCode row_reason = CasReasonCode::None;
    Int32 row_error_code = 0;
    String gate_reason;
    SCOPE_EXIT(
    {
        /// A parked redo completed while the whole-chain serializer was held. Drain its POD snapshot
        /// first, after lock destruction, so renewal recovery/failure precedes and correlates with the
        /// containing remount result without any callback or allocation under `remount_mutex`.
        deliverDeferredMountRenewObservability(attempt_no);

        if (!succeeded)
            ProfileEvents::increment(ProfileEvents::CASMountRemountsFailed);

        try
        {
            if (hasEventSink())
            {
                CasEvent event;
                if (succeeded)
                    classifyEvent(event, CasLogEventType::MountRemount, CasEventStatus::Ok);
                else
                    classifyEvent(event, CasLogEventType::MountRemount, row_status, row_reason);
                event.writer_epoch = result_writer_epoch;
                event.remount_number = attempt_no;
                event.error_code = row_error_code;
                if (const String & detail = error.empty() ? gate_reason : error; !detail.empty())
                    event.error = fmt::format("{}: {}", step, detail);
                emitEvent(std::move(event));
            }
        }
        catch (...)
        {
            /// The audit sink cannot alter the already-decided remount result.
        }

        try
        {
            if (succeeded)
                LOG_INFO(
                    getLogger("CasPool"),
                    "CAS whole-chain remount attempt {} succeeded at step '{}' for server_root_id='{}' "
                    "(writer_epoch={})",
                    attempt_no,
                    step,
                    srid,
                    result_writer_epoch);
            else
                LOG_WARNING(
                    getLogger("CasPool"),
                    "CAS whole-chain remount attempt {} failed at step '{}' for server_root_id='{}' ({})",
                    attempt_no,
                    step,
                    srid,
                    error.empty() ? "step returned without restoring Live" : error);
        }
        catch (...)
        {
            /// Logging allocation cannot alter the already-decided remount result.
        }
    });

    /// The result finalizer above was declared before the lock, so it emits only after serialization
    /// has been released. No event/log allocation happens while `remount_mutex` is held.
    std::lock_guard serialize(remount_mutex);

    const UInt128 our_uuid = config.server_id;
    const auto now_ms = []() -> uint64_t
    {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    };
    const uint64_t ttl_ms = static_cast<uint64_t>(config.mount_lease_ttl_ms.count());
    const uint64_t poll_interval_ms = std::max<uint64_t>(
        1, static_cast<uint64_t>(config.mount_renew_period.count()) / 2);

    /// ==== Step 0: pool lifecycle identity gate — BEFORE any claim/allocate/mount write ====
    /// A remount attempt means the lease is presumed lost, so first ensure we are at least transient
    /// (production reaches here already transient via `tripMountLost`; a direct/forced call may still be
    /// `Live`). Then authoritatively probe the pool sentinels and dispatch per the §2 verdict table. Only
    /// `Recover` (a present `_pool_meta` whose identity matches, in a non-`IdentityLost` state) falls
    /// through to the existing recovery below; every other verdict resolves here and returns false.
    step = "lease_loss_transition";
    mount_runtime.noteLeaseLost();
    /// A fully-terminal `Vanished` pool never probes/claims/writes again.
    step = "terminal_gate";
    if (mount_runtime.isVanished())
    {
        row_status = CasEventStatus::Skipped;
        row_reason = CasReasonCode::PoolVanished;
        return false;
    }
    {
        step = "pool_identity_probe";
        /// The open plane: this runs with the mount fence latched lost -- that is what a remount is
        /// recovering from -- so an operation admitted under the fence could never issue the probe.
        ///
        /// Admitted with NO liveness predicate. Refusing the probe once the pool is already terminal
        /// would be circular -- this probe is what establishes terminality -- and it would make the
        /// verdicts below unreachable in exactly the states they exist for, the mid-FORGET `Replaced`
        /// bail among them. A predicate is also the wrong instrument for ending it: the engine samples
        /// one before the first request and reports a refusal as a THROWN fence loss, which is not how
        /// a remount step reports anything. Both sentinel reads are `once`, so the probe is at most two
        /// physical requests and cannot outlast a shutdown.
        CasOperation probe_op = gc_requests.admit();
        LifecycleGate gate{LifecycleGateVerdict::StayTransient, {}};
        try
        {
            gate = probePoolLifecycleGate(
                probe_op, pool_layout, config.server_root_id, meta.pool_id, meta.blob_header_len);
        }
        catch (...)
        {
            /// The same contract as the startup-protocol steps below: a remount attempt reports failure
            /// by returning false, never by throwing at whoever called it. A probe that could not reach
            /// the store proved nothing, so the pool stays where it was and the loop retries.
            row_reason = CasReasonCode::PoolUnreachable;
            row_error_code = getCurrentExceptionCode();
            try
            {
                error = getCurrentExceptionMessage(/*with_stacktrace*/ false);
            }
            catch (...)   // NOLINT(bugprone-empty-catch)
            {
            }
            return false;
        }
        switch (gate.verdict)
        {
            case LifecycleGateVerdict::Recover:
                /// No auto-revival: a matching-sentinel observation while `IdentityLost` does NOT
                /// bring the disk back — the state is terminal; only a restart recovers.
                if (mount_runtime.lifecycle() == PoolLifecycle::IdentityLost)
                {
                    row_reason = CasReasonCode::PoolIdentityLost;
                    return false;
                }
                break;   /// fall through to the existing fresh-incarnation recovery.
            case LifecycleGateVerdict::Replaced:
                /// NOT while a FORGET is in progress (spec §9). `forgetDisk` publishes the
                /// terminal-intent latch at step 1 (`publishVanishedIntent`), then joins the remount worker;
                /// a `tryRemountOnce` already IN FLIGHT — one that passed the step-0 `isVanished()` gate
                /// BEFORE the intent was published, which that gate therefore cannot catch — could otherwise
                /// settle `Vanished(replaced)` mid-FORGET, stranding FORGET's own
                /// `enterVanished(VanishedForgotten)` (first terminal STATE transition wins) and mislabeling
                /// the operator-visible reason. The bail lives HERE, at the terminal settle, so the
                /// Recover/`armMountFence` reclaim path is untouched — its mid-FORGET fence re-arm is the
                /// SEPARATE hazard `forgetDisk`'s post-join re-trip (trip#2) guards. Post-excision this is the
                /// ONLY surviving mid-FORGET natural-terminal race (the old erasure-proof promotion is gone).
                if (mount_runtime.vanishedIntentPublished())
                {
                    row_status = CasEventStatus::Skipped;
                    row_reason = CasReasonCode::ForgetInProgress;
                    return false;
                }
                mount_runtime.enterVanished(PoolLifecycle::VanishedReplaced, gate.reason);
                row_status = CasEventStatus::Conflict;
                row_reason = CasReasonCode::PoolReplaced;
                gate_reason = std::move(gate.reason);
                return false;
            case LifecycleGateVerdict::IdentityLost:
                /// Both sentinels authoritatively absent. Enter `IdentityLost` once (from `TransientNotLive`);
                /// a repeat probe while already `IdentityLost` is a no-op. `IdentityLost` is a
                /// fail-loud TERMINAL state — the remount worker self-exits at its next boundary (see
                /// `CasMountRuntime::remountTerminal`), so there is no demoted observer.
                if (mount_runtime.lifecycle() != PoolLifecycle::IdentityLost)
                    mount_runtime.enterIdentityLost(gate.reason);
                row_reason = CasReasonCode::PoolIdentityLost;
                gate_reason = std::move(gate.reason);
                return false;
            case LifecycleGateVerdict::StayTransient:
                /// Uncertain — remain transient and let the recovery loop retry. The probe's own reason is
                /// the only account of WHY, and it is the difference between a transient store hiccup and
                /// a pool this build can never open again: an undecodable `_pool_meta` is what a pool
                /// predating the contiguous-ref-stream format floor looks like from here (`decodePoolMeta`
                /// throws, the gate catches it), and silently retrying forever would leave that pool's
                /// operator with a fenced mount and nothing to read. Say it, and count it.
                ProfileEvents::increment(ProfileEvents::CASRemountHeldTransient);
                LOG_WARNING(getLogger("CasPool"),
                    "content-addressed pool '{}' (prefix '{}'): remount held TRANSIENT — {}. The mount "
                    "stays fenced closed and the remount loop will retry. If this repeats, the pool "
                    "metadata is unreadable to this build (a pool below its format floor must be "
                    "recreated) rather than merely unavailable.",
                    config.server_root_id, config.pool_prefix, gate.reason);
                row_status = CasEventStatus::Deferred;
                row_reason = CasReasonCode::PoolStateUnknown;
                gate_reason = std::move(gate.reason);
                return false;
        }
    }

    /// The same startup protocol as Pool::open steps 2-4, as a FRESH incarnation (the old one is
    /// dead by the fence-out contract and its renewer never re-mints). Open THROWS on any failure
    /// (startup is fail-closed); the remount RETURNS false instead — the recovery loop retries.
    try
    {
        const ObserveRefCatalog observe_catalog = [this]()
        {
            CasOperation op = gc_requests.admit();
            CasRefCatalog::Snapshot snapshot = CasRefCatalog::read(op, pool_layout);
            snapshot.life_index.throwIfAmbiguous("CAS server-root remount safety");
            return snapshot.catalog;
        };
        /// The present-owner/present-epoch fast path would otherwise skip the observer entirely.
        /// Require the catalog before allocating a new epoch or replacing the mount slot.
        step = "ref_catalog_observe";
        (void)observe_catalog();
        /// The open plane throughout: the mount fence is latched lost here (starting the renewer does
        /// not clear it), so an operation admitted under the fence could never make the claim that
        /// re-establishes it.
        CasOperation owner_op = gc_requests.admit();
        /// No retry can undo a foreign, retired or rewritten owner, so stop for good before the claim and the epoch.
        step = "owner_check";
        error = remountOwnerRefusal(owner_op, pool_layout, srid, our_uuid, recorded_owner_life);
        if (!error.empty())
        {
            if (decommission_admin)
                error = fmt::format("the SYSTEM CAS DROP POOL MEMBER run for '{}' lost its admin claim and does not "
                                    "remount; the run reports its own outcome ({})", srid, error);
            mount_runtime.enterIdentityLost(error);
            row_status = CasEventStatus::Conflict;
            row_reason = CasReasonCode::OwnerChanged;
            return false;
        }
        step = "owner_claim";
        const uint64_t owner_life = claimOwnerOrThrow(owner_op, pool_layout, srid, our_uuid, observe_catalog);
        if (owner_life != recorded_owner_life)
        {
            /// A rejoin or a rollback moved the owner since this process started. No retry can bring the old
            /// life back, so stop for good before an epoch is allocated; a restart runs under the current life.
            error = fmt::format("the owner moved from life {} to life {} since this process started; restart the server",
                                recorded_owner_life, owner_life);
            mount_runtime.enterIdentityLost(error);
            row_status = CasEventStatus::Conflict;
            row_reason = CasReasonCode::OwnerChanged;
            return false;
        }
        step = "writer_epoch_allocate";
        CasOperation epoch_op = gc_requests.admit();
        const uint64_t writer_epoch = allocateWriterEpoch(
            epoch_op, pool_layout, srid, observe_catalog);
        result_writer_epoch = writer_epoch;

        /// Mount-slot writer audit: `this` is already fully open (setEventSink ran long ago), so
        /// unlike the initial `open`, every event fired below reaches the real sink immediately.
        const CasEventSink emit_mount_event = mountEventSink();

        /// Routes through `mount_runtime.waitSleep` (which itself routes through `config.wait_sleep_fn`
        /// when a test injected one) rather than a bare `sleep_for` directly, so a test intercepting
        /// `wait_sleep_fn` observes every wait a self-remount can block on, exactly like `Pool::open`'s
        /// own observation poll above.
        const auto sleep_ms = [this](uint64_t ms) { mount_runtime.waitSleep(ms); };
        step = "mount_claim";
        CasOperation claim_op = gc_requests.admit();
        const MountClaimResult claim = claimMountAwaitingExpiry(
            claim_op, pool_layout, srid, our_uuid, writer_epoch,
            now_ms, [this] { return bootMsNow(); }, ttl_ms, poll_interval_ms, sleep_ms,
            [&srid](const MountLease & held, uint64_t threshold_ms)
            {
                LOG_INFO(getLogger("CasPool"),
                    "CAS self-remount '{}': observing a stale-looking mount's write-token (uuid={} "
                    "epoch={} expires_at_ms={}) for up to ~{} ms before reclaiming",
                    srid, u128ToHex(held.server_uuid), held.writer_epoch, held.expires_at_ms, threshold_ms);
            },
            emit_mount_event,
            OwnerExpectation{.server_uuid = our_uuid, .owner_life = recorded_owner_life, .retired = RetiredOwnerPolicy::Refuse});
        if (claim.kind != MountClaimResult::Claimed)
        {
            switch (claim.kind)
            {
                case MountClaimResult::ForeignOwner:
                    row_status = CasEventStatus::Conflict;
                    row_reason = CasReasonCode::HolderForeign;
                    break;
                case MountClaimResult::FencedSelf:
                    row_status = CasEventStatus::Conflict;
                    row_reason = CasReasonCode::SlotFenced;
                    break;
                case MountClaimResult::LiveDoubleStart:
                    row_status = CasEventStatus::Deferred;
                    row_reason = CasReasonCode::HolderMaybeAlive;
                    break;
                case MountClaimResult::Claimed:
                    break;
            }
            LOG_WARNING(getLogger("CasPool"),
                "CAS self-remount '{}': mount not claimable ({}); will retry", srid,
                claim.kind == MountClaimResult::ForeignOwner ? "foreign live body, or the owner did not match — not taking over"
                                                             : "a live twin holds the lease");
            return false;
        }

        step = "owner_recheck";
        CasOperation recheck_op = gc_requests.admit();
        recheckOwnerAfterClaim(recheck_op, pool_layout, srid,
            OwnerExpectation{.server_uuid = our_uuid, .owner_life = recorded_owner_life, .retired = RetiredOwnerPolicy::Refuse},
            writer_epoch, emit_mount_event);

        /// No wait here: a wedged ref-log conditional `PUT` from the dying epoch loses its create to the
        /// tombstone that recovery writes in the slot after the chain's last record, when the chain ends in
        /// an epoch at or below `last_unclean_epoch`. This remount claims over its own fenced body, so that
        /// marker is the dying epoch.
        ///
        /// The one precondition is that the incarnation we are about to install outranks the dying one. If
        /// the epoch did not strictly advance, the straggler's chain does not end below the live epoch and
        /// recovery writes no tombstone. `allocateWriterEpoch` mints from a durable monotone counter, so
        /// this holds by construction; the assert makes a reused epoch across a remount fail the tests.
        chassert(writer_epoch > mount_runtime.liveWriterEpoch());

        /// The persistent renewal worker is parked before this callback is entered, so renewer
        /// replacement cannot race any synchronous lease operation.
        step = "renewer_install";
        const uint64_t last_unclean_epoch = claimedLastUncleanEpoch(claim, srid);
        mount_runtime.installRenewer(our_uuid, writer_epoch, last_unclean_epoch, now_ms);
        step = "renewer_start";
        uint64_t remount_anchor_boot_ms = mount_runtime.startRenewer();

        /// Re-establish the ref-protocol incarnation BEFORE re-arming the fence. Order is load-bearing:
        /// Starting the renewer does NOT clear `lost`, so the fence stays closed here and no append/publish can race the
        /// swap.
        /// 1. Bump the live epoch so every subsequent `allocateRefTxnId` sorts strictly above any older
        ///    (dead-incarnation or twin) durable log. Do this BEFORE `armMountFence` so there is no window
        ///    where the gate is open while the epoch is still stale. Keep `process_epoch` (the identity
        ///    accessors) equal to it.
        step = "publish_writer_epoch";
        mount_runtime.setLiveWriterEpoch(writer_epoch, last_unclean_epoch);
        mount_runtime.setProcessEpoch(writer_epoch, std::memory_order_release);
        if (config.remount_epoch_published_hook_for_test)
            config.remount_epoch_published_hook_for_test();
        /// 2. CANCEL OR JOIN every in-flight ref-table recovery, and BLOCK here until none is left (spec
        ///    §3: "self-remount cancels or waits out recovery before rearming"). A recovery admitted under
        ///    the outgoing incarnation may WRITE -- stamp `_ckpt` and create a tombstone -- so it must be
        ///    stopped at this boundary rather than caught one site at a time
        ///    after the incarnation has already changed underneath it. Strictly before the quiesce below
        ///    so a cancelled walk unwinds while its runtime is still attached, and strictly before the
        ///    re-arm so no old-generation write can straddle it.
        step = "cancel_ref_recovery";
        ref_ledger.cancelRecoveriesAndAwaitQuiescence();
        /// 3. Drain publishers and drop the cached tables so each re-recovers under the new epoch on next
        ///    touch (and any leader still holding an orphaned runtime fails closed). While the fence is lost.
        step = "quiesce_ref_tables";
        ref_ledger.quiesceRefTablesForRemount();
        if (config.remount_quiesce_hook_for_test)
            config.remount_quiesce_hook_for_test();

        /// Quiescence may consume most of the new lease. The same renewal-window gate used at startup
        /// admits one synchronous parked redo while at least one physical attempt still fits the old
        /// authority window and before the fence is armed.
        const uint64_t safety_ms = config.cas_request_budget.lease_safety_margin_ms;
        const uint64_t safe_deadline = remount_anchor_boot_ms > std::numeric_limits<uint64_t>::max() - ttl_ms
            ? std::numeric_limits<uint64_t>::max() - safety_ms
            : remount_anchor_boot_ms + ttl_ms - safety_ms;
        const uint64_t now_boot_ms = mount_runtime.bootMsNow();
        const uint64_t period_ms = static_cast<uint64_t>(config.mount_renew_period.count());
        const uint64_t envelope_ms = config.cas_request_budget.attemptEnvelopeMs();
        const uint64_t two_envelopes_ms = envelope_ms > std::numeric_limits<uint64_t>::max() / 2
            ? std::numeric_limits<uint64_t>::max() : 2 * envelope_ms;
        const uint64_t renewal_window_ms = config.background_watermark
            ? (two_envelopes_ms > std::numeric_limits<uint64_t>::max() - period_ms
                  ? std::numeric_limits<uint64_t>::max() : period_ms + two_envelopes_ms)
            : two_envelopes_ms;
        /// STRICT, like the open path and `CasMountRuntime::admit`: a horizon that fits exactly still
        /// starts a renewal the fence would then refuse.
        const bool renewal_window_fits = now_boot_ms <= safe_deadline
            && renewal_window_ms < safe_deadline - now_boot_ms;
        if (!renewal_window_fits)
        {
            step = "renewer_redo";
            remount_anchor_boot_ms = mount_runtime.renewRenewerForRemountOnce();
        }

        /// No-throw commit section: publish the fence and lifecycle only after epoch, renewer, recovery
        /// cancellation, and ref-runtime quiescence are complete.
        step = "arm_fence";
        mount_runtime.armMountFence(
            our_uuid,
            writer_epoch,
            remount_anchor_boot_ms > std::numeric_limits<uint64_t>::max() - ttl_ms
                ? std::numeric_limits<uint64_t>::max()
                : remount_anchor_boot_ms + ttl_ms);
        step = "publish_live";
        mount_runtime.noteRemounted();
        succeeded = true;
        return true;
    }
    catch (...)
    {
        row_error_code = getCurrentExceptionCode();
        try
        {
            error = getCurrentExceptionMessage(/*with_stacktrace*/ false);
        }
        catch (...)
        {
            /// The final result still names the failed step if formatting the original exception fails.
        }
        return false;
    }
}

/// The persistent self-remount and merged-heartbeat renewal workers live in `mount_runtime`
/// (`Pool/CasMountRuntime.h`); these are thin delegates. `mount_runtime`'s `remount_attempt` callback is
/// bound to `Pool::tryRemountOnce` (the claim/recovery orchestration that stays on Pool).
bool Pool::scheduleRemountForTest()
{
    return mount_runtime.scheduleRemountForTest();
}

void Pool::beginShutdownForTest()
{
    mount_runtime.beginShutdownForTest();
}

void Pool::renewWatermarkOnce()
{
    mount_runtime.renewWatermarkOnce();
}

void Pool::retireBuildSeq(uint64_t seq)
{
    mount_runtime.retireBuildSeq(seq);
}

void Pool::enqueueWriterCleanupDuty(
    const RootNamespace & ns, const String & ref_name, const ManifestRef & manifest, uint64_t build_seq) noexcept
{
    try
    {
        auto duty = std::make_shared<WriterCleanupDuty>(WriterCleanupDuty{
            .ref_name = ref_name,
            .manifest = manifest,
            .build_seq = build_seq,
        });
        std::lock_guard lock(writer_cleanup_mutex);
        writer_cleanup_queues[ns].pending.push_back(std::move(duty));
        writer_cleanup_cv.notify_all();
    }
    catch (...)
    {
        /// The build deliberately remains active. Advancing `min_active_build_sequence` after losing the only cleanup
        /// duty would make an uncertain owner grant look dead; pinning the floor until process exit is
        /// the safe failure direction, and successor recovery handles the durable remnant.
        writer_cleanup_queue_failed.store(true, std::memory_order_release);
        try
        {
            tryLogCurrentException(
                getLogger("CasPool"),
                "CAS writer cleanup duty could not be queued; retaining the build in the active watermark");
        }
        catch (...) // NOLINT(bugprone-empty-catch)
        {
            /// `noexcept` destructor path: the sticky bit above is the safety mechanism.
        }
    }
}

bool Pool::writerCleanupDutiesPending() const
{
    if (writer_cleanup_queue_failed.load(std::memory_order_acquire))
        return true;
    std::lock_guard lock(writer_cleanup_mutex);
    return std::any_of(
        writer_cleanup_queues.begin(), writer_cleanup_queues.end(),
        [](const auto & item) { return !item.second.pending.empty(); });
}

bool Pool::writerCleanupDrainingForTest(const RootNamespace & ns) const
{
    std::lock_guard lock(writer_cleanup_mutex);
    const auto it = writer_cleanup_queues.find(ns);
    return it != writer_cleanup_queues.end() && it->second.draining;
}

void Pool::drainWriterCleanupDuties(const RootNamespace & ns)
{
    {
        std::unique_lock lock(writer_cleanup_mutex);
        Cas::waitStoppable(writer_cleanup_cv, lock, [&]
        {
            const auto it = writer_cleanup_queues.find(ns);
            const bool ready = it == writer_cleanup_queues.end() || !it->second.draining;
            if (!ready && writer_cleanup_wait_hook_for_test)
                writer_cleanup_wait_hook_for_test();
            return ready;
        });

        const auto it = writer_cleanup_queues.find(ns);
        if (it == writer_cleanup_queues.end() || it->second.pending.empty())
            return;
        it->second.draining = true;
    }

    try
    {
        while (true)
        {
            std::shared_ptr<const WriterCleanupDuty> duty;
            {
                std::lock_guard lock(writer_cleanup_mutex);
                const auto it = writer_cleanup_queues.find(ns);
                chassert(it != writer_cleanup_queues.end() && it->second.draining);
                if (it->second.pending.empty())
                {
                    writer_cleanup_queues.erase(it);
                    writer_cleanup_cv.notify_all();
                    return;
                }
                duty = it->second.pending.front();
            }
            /// Before each duty, so a stop never falls between a settled duty and its retirement.
            Cas::throwIfBackgroundStopped();

            ref_ledger.appendRefOps(
                ns,
                MutationScope::ref(duty->ref_name),
                [ref_name = duty->ref_name, manifest = duty->manifest]
                (const RefTableState & state) -> std::vector<RefOp>
                {
                    /// Absence is a conclusive settlement, not an error: the original uncertain grant
                    /// was rejected, a promote atomically consumed it, or another exact owner-removal
                    /// path already discharged it. Presence owes one exact removal.
                    if (!state.getPrecommits().contains({ref_name, manifest}))
                        return {};
                    RefOp op;
                    op.kind = RefOpKind::OwnerTransition;
                    op.old_binding = RefOwnerBinding{RefOwnerKind::Precommit, ref_name, manifest};
                    return {op};
                },
                RootMutationOrigin::Writer,
                RootMutationKind::Abandon);

            /// Removal/absence is now durable in the same state observation. Only now may the active
            /// build floor advance beyond the manifest's build sequence.
            retireBuildSeq(duty->build_seq);

            std::lock_guard lock(writer_cleanup_mutex);
            const auto it = writer_cleanup_queues.find(ns);
            chassert(it != writer_cleanup_queues.end() && it->second.draining);
            chassert(!it->second.pending.empty() && it->second.pending.front() == duty);
            it->second.pending.pop_front();
        }
    }
    catch (...)
    {
        std::lock_guard lock(writer_cleanup_mutex);
        const auto it = writer_cleanup_queues.find(ns);
        if (it != writer_cleanup_queues.end())
            it->second.draining = false;
        writer_cleanup_cv.notify_all();
        throw;
    }
}

PartWriteTxnPtr Pool::beginPartWrite(PartWriteInfo info)
{
    /// Mint a globally-unique build id from two thread_local_rng draws (random u128).
    const UInt64 hi = thread_local_rng();
    const UInt64 lo = thread_local_rng();
    const UInt128 build_id = (static_cast<UInt128>(hi) << 64) | lo;

    /// Strictly-increasing per-process build_seq carried by the `PartWriteTxn`. The `PartWriteTxn` is
    /// added to the active set here and retired on publish/abandon/dtor, so minActive — the GC floor
    /// the Pool-owned watermark renews — tracks in-flight builds. The build registry lives on
    /// `mount_runtime`.
    const uint64_t seq = mount_runtime.allocateBuildSeq();
    bool registered = false;
    SCOPE_EXIT({ if (!registered) retireBuildSeq(seq); });

    auto build = std::make_shared<PartWriteTxn>(shared_from_this(), build_id, seq, liveWriterEpoch(), std::move(info));
    /// Register for `dropNamespace`'s post-durable build cancellation. weak_ptr:
    /// the wiring owns the returned shared_ptr; `retireBuildSeq` (publish/abandon/dtor) removes the entry.
    mount_runtime.registerInflightBuild(seq, build);
    registered = true;
    return build;
}

/// The manifest read path (readManifest / readManifestShared / locate) + its decode cache live in
/// the `manifest_reader` component (Pool/CasManifestReader.h); these are thin delegates.
std::shared_ptr<const PartManifest> Pool::readManifestShared(const ManifestId & id, OnMemoryLimit on_memory_limit)
{
    return manifest_reader.readManifestShared(id, on_memory_limit);
}

PartManifest Pool::readManifest(const ManifestId & id)
{
    return manifest_reader.readManifest(id);
}

BlobLocation Pool::locate(const ManifestEntry & entry) const
{
    return manifest_reader.locate(entry);
}

void Pool::reportImpossibleInterference(const String & key, const String & reason,
                                          const std::optional<String> & offending_ns)
{
    LOG_ERROR(getLogger("CasPool"),
        "CAS anomaly policy: impossible foreign interference for server_root '{}' (namespace='{}', key='{}'): "
        "{} -- fencing this mount closed and scheduling a remount",
        config.server_root_id, offending_ns.value_or(String{}), key, reason);

    /// Contained: the fence below must trip whatever happens to the row.
    EventEmitter{*this}.emitContained([&](CasEvent & e)
    {
        classifyEvent(e, CasLogEventType::ForeignInterferenceDetect, CasEventStatus::Conflict);
        if (offending_ns)
            e.namespace_ = *offending_ns;
        e.object_key = key;
        e.error_code = ErrorCodes::CAS_OWNERSHIP_CONFLICT;
        e.error = reason;
        e.writer_epoch = liveWriterEpoch();
    });

    /// Incidental-only detection has the same fail-closed reaction as a foreign/superseded lease
    /// renewal. The fence and persistent self-remount ownership live on `mount_runtime`.
    mount_runtime.tripMountLost();
    mount_runtime.scheduleRemount();

    /// Diagnosis off the critical path: a background task may spend a FEW
    /// requests -- never the caller's thread, and never blocking this call's own return.
    try
    {
        /// The lease owns the pool reference until it releases it; capturing one here as well would
        /// put it outside the lease's release ordering.
        const bool dispatched = tryDispatchDetached([this, key](DetachedStopToken token)
        {
            setThreadName(ThreadName::CAS_ANOMALY_DIAG);
            if (token.stopping())
                return;
            try
            {
                /// The open plane: this diagnostic runs after the fence was deliberately tripped a few
                /// lines above, and a stop request ends it through the operation's own liveness.
                CasOperation op = gc_requests.admit([token] { return !token.stopping(); });
                const auto got = op.read(key, Retry::standard());
                if (!got)
                {
                    LOG_ERROR(getLogger("CasPool"),
                        "CAS anomaly diagnostics: the offending object at '{}' had already vanished by the "
                        "time the background diagnostic GET ran", key);
                    return;
                }
                if (const auto peek = peekRefLogMeta(got->bytes))
                    LOG_ERROR(getLogger("CasPool"),
                        "CAS anomaly diagnostics: offending object at '{}' ({} bytes) decodes as a ref-log "
                        "header: namespace='{}', writer_epoch={}, ref_sequence={}",
                        key, got->bytes.size(), peek->ns, peek->writer_epoch, peek->ref_sequence);
                else
                    LOG_ERROR(getLogger("CasPool"),
                        "CAS anomaly diagnostics: offending object at '{}' ({} bytes) does not decode as a "
                        "ref-log header -- raw and unidentified", key, got->bytes.size());
            }
            catch (...)
            {
                tryLogCurrentException(getLogger("CasPool"),
                    "CAS anomaly diagnostics: background GET failed for '" + key + "'");
            }
        });
        (void)dispatched;   /// best-effort: a refused diagnostic is not an error for the caller
    }
    catch (...)
    {
        /// Pool exhaustion: every part of best-effort logging may allocate and must never replace the
        /// caller's own fail-closed exception.
        try
        {
            if (config.diagnostic_dispatch_error_hook_for_test)
                config.diagnostic_dispatch_error_hook_for_test();
            tryLogCurrentException(getLogger("CasPool"), "CAS anomaly diagnostics dispatch failed to launch for '" + key + "'");
        }
        catch (...) // NOLINT(bugprone-empty-catch)
        {
        }
    }
}

uint64_t Pool::currentGcRound() const
{
    /// Read `gc/state` once (no CAS loop — a point-in-time read is sufficient; a concurrent
    /// GC advance only makes the returned round larger, which is strictly more conservative for the
    /// `precommitAdd` self-floor). Returns 0 when absent (pool never GC'd — no round to floor to).
    CasOperation op = gc_requests.admit();
    const auto state_bytes = op.read(pool_layout.gcStateKey(), Retry::standard());
    if (!state_bytes)
        return 0;
    return decodeGcState(state_bytes->bytes).round;
}

bool Pool::removeNamespaceFile(const NamespaceLifeId & life, const String & name)
{
    return plain_objects.removeNamespaceFile(life, name);
}

void Pool::putMountpointObject(const String & key, const String & bytes)
{
    plain_objects.putMountpointObject(key, bytes);
}

std::optional<String> Pool::getMountpointObject(const String & key)
{
    return plain_objects.getMountpointObject(key);
}

bool Pool::mountpointObjectExists(const String & key)
{
    return plain_objects.mountpointObjectExists(key);
}

bool Pool::removeMountpointObject(const String & key)
{
    return plain_objects.removeMountpointObject(key);
}

NamespaceListing Pool::listNamespaces(const String & prefix)
{
    /// The catalog is the logical namespace authority. Physical stream/state keys expose only an
    /// opaque life id and therefore cannot mint a namespace during discovery.
    std::unordered_set<String> found;
    std::vector<UnattributableNamespaceKey> skipped;
    /// The mount plane, like every other content read: enumerating a namespace on a mount whose lease
    /// is gone must be refused, not answered.
    CasOperation catalog_op = mount_requests.admit();
    const CasRefCatalog::Snapshot cut = CasRefCatalog::read(catalog_op, pool_layout);
    for (const CatalogEntry & entry : cut.catalog.entries)
    {
        try
        {
            if (const auto life = cut.life_index.resolve(entry.incarnation);
                life && life->ns.string().starts_with(prefix))
                found.insert(life->ns.string());
        }
        catch (const Exception & e)
        {
            if (e.code() != ErrorCodes::CORRUPTED_DATA)
                throw;
            skipped.push_back(UnattributableNamespaceKey{
                pool_layout.refCatalogKey() + "#" + renderIncarnation(entry.incarnation), e.message()});
        }
    }

    return NamespaceListing{{found.begin(), found.end()}, std::move(skipped)};
}

std::vector<String> Pool::listMirroredChildren(const String & prefix)
{
    /// Namespace children come from the catalog. `roots/` is still listed for loose mountpoint files,
    /// whose logical paths retain path identity.
    std::unordered_set<String> children;
    /// The mount plane: this is a content enumeration, the same class as `listNamespaces` above.
    CasOperation catalog_op = mount_requests.admit();
    const CasRefCatalog::Snapshot cut = CasRefCatalog::read(catalog_op, pool_layout);
    for (const CatalogEntry & entry : cut.catalog.entries)
    {
        if (!entry.ns.string().starts_with(prefix))
            continue;
        const std::string_view rest(entry.ns.string().data() + prefix.size(), entry.ns.string().size() - prefix.size());
        const size_t slash = rest.find('/');
        const std::string_view segment = slash == std::string_view::npos ? rest : rest.substr(0, slash);
        if (!segment.empty())
            children.emplace(segment);
    }

    const String roots_full = pool_layout.rootsPrefix() + prefix;
    CasOperation roots_op = mount_requests.admit();
    roots_op.forEachListedKey(roots_full, [&](const ListedKey & listed)
    {
        const String & key = listed.key;
        if (key.starts_with(roots_full))
        {
            const std::string_view rest(key.data() + roots_full.size(), key.size() - roots_full.size());
            const size_t slash = rest.find('/');
            const std::string_view seg = slash == std::string_view::npos ? rest : rest.substr(0, slash);
            if (!seg.empty())
                children.emplace(seg);
        }
        return true;
    }, Retry::standard());
    return {children.begin(), children.end()};
}


/// ==== ref-ledger delegates ==== The ref-log / ref-table subsystem lives in the
/// `ref_ledger` member (Pool/CasRefLedger.h); Pool keeps these thin public forwarders so the wiring,
/// PartWriteTxn, Gc, and every test call site is unchanged.

void Pool::setCasRetrySleepForTest(std::function<void(uint64_t)> sleep_fn)
{
    /// All three planes, not just the ledger's: a test that replaces the retry sleep must not be left
    /// with a real one on the plane the site under test happens to use.
    ref_ledger.setCasRetrySleepForTest(sleep_fn);
    /// `CasRequests` falls back to the engine's plain sleep for an empty argument -- which is none of
    /// the planes' defaults. Re-install them, so clearing the seam cannot leave a parked renewal held
    /// for a whole pause, or the open plane deaf to a teardown.
    gc_requests.setSleepFnForTest(sleep_fn ? sleep_fn : openPlaneSleepFn());
    lease_requests.setSleepFnForTest(sleep_fn ? sleep_fn : mountPlaneSleepFn());
    mount_requests.setSleepFnForTest(sleep_fn ? std::move(sleep_fn) : mountPlaneSleepFn());
}

void Pool::setCasRequestNowFnForTest(std::function<uint64_t()> now_fn)
{
    mount_requests.setNowFnForTest(now_fn);
    lease_requests.setNowFnForTest(now_fn);
    gc_requests.setNowFnForTest(std::move(now_fn));
}

void Pool::setRefRecoveryRetrySleepForTest(
    std::function<void(uint64_t, const std::optional<DetachedStopToken> &)> sleep_fn)
{
    ref_ledger.setRefRecoveryRetrySleepForTest(std::move(sleep_fn));
}

void Pool::setRefRecoveryRetrySliceSleepForTest(std::function<void(uint64_t)> sleep_fn)
{
    ref_ledger.setRefRecoveryRetrySliceSleepForTest(std::move(sleep_fn));
}

std::optional<Resolved> Pool::resolveRef(const RootNamespace & ns, const String & ref_name, ResolveAudit audit)
{
    return ref_ledger.resolveRef(ns, ref_name, audit);
}

std::map<String, Resolved> Pool::listRefs(const RootNamespace & ns)
{
    return ref_ledger.listRefs(ns);
}

bool Pool::hasAnyRefWithPrefix(const RootNamespace & ns, std::string_view prefix)
{
    return ref_ledger.hasAnyRefWithPrefix(ns, prefix);
}

void Pool::dropRef(const RootNamespace & ns, const String & ref_name)
{
    mutateRefsAfterWriterCleanup(ns, [&]
    {
        ref_ledger.dropRef(ns, ref_name);
    });
}

void Pool::updateRefPublishedAt(const RootNamespace & ns, const String & ref_name,
                             std::function<void(RefPublishedAtUpdate &)> mutator)
{
    mutateRefsAfterWriterCleanup(ns, [&]
    {
        ref_ledger.updateRefPublishedAt(ns, ref_name, std::move(mutator));
    });
}

DropNamespaceStats Pool::dropNamespace(const RootNamespace & ns)
{
    return mutateRefsAfterWriterCleanup(ns, [&]
    {
        return ref_ledger.dropNamespace(ns);
    });
}

DropNamespaceStats Pool::dropNamespace(const NamespaceLifeId & life)
{
    return mutateRefsAfterWriterCleanup(life.ns, [&]
    {
        return ref_ledger.dropNamespace(life);
    });
}

std::optional<CasRefLedger::PinnedResolution> Pool::resolveRefPinned(const RootNamespace & ns, const String & ref_name)
{
    return ref_ledger.resolveRefPinned(ns, ref_name);
}

ConfirmAnswer Pool::confirmExactRef(const RootNamespace & ns, const String & ref_name, const ManifestRef & manifest_ref) const
{
    /// One attempt: the peer that asked waits on its own timeout and retries the fetch from its queue.
    return confirmUnderSlot(
               ns, ref_name, [&] { return ConfirmVerdict{ref_ledger.confirmExactRef(ns, ref_name, manifest_ref)}; }, Retry::once())
        .answer;
}

ConfirmAnswer Pool::confirmPinnedRef(const CasRefLedger::TablePin & table, const RootNamespace & ns, const String & ref_name,
                                     const ManifestRef & manifest_ref) const
{
    const uint64_t started_ms = bootMsNow();
    const uint64_t window_ms = config.cas_request_budget.request_window_ms;
    const uint64_t deadline_ms = window_ms > std::numeric_limits<uint64_t>::max() - started_ms
        ? std::numeric_limits<uint64_t>::max() : started_ms + window_ms;
    /// Every pass repeats the ownership capture, the ledger snapshot and the slot read. The destination's reference is durable
    /// before the first pass and GC deletes a body only on an untouched zero of a complete cut, so a later full pass proves the
    /// same ownership overlap as an earlier one. An exact name and token may legitimately reappear after a move away and back.
    const Retry slot_read_policy = Retry::standard();
    for (uint32_t pass = 1;; ++pass)
    {
        throwIfConfirmTornDown(ns, ref_name);
        const ConfirmVerdict verdict = confirmUnderSlot(
            ns, ref_name, [&] { return ref_ledger.confirmPinnedRef(table, ns, ref_name, manifest_ref, deadline_ms); },
            slot_read_policy);
        if (verdict.answer != ConfirmAnswer::Unknown)
            return verdict.answer;
        /// A stopped background owner gets its own verdict instead of any `Unknown`, so `republishRef` never reads the
        /// destination for it.
        Cas::throwIfBackgroundStopped();
        if (verdict.refusal == ConfirmVerdict::Refusal::OneWay || ref_ledger.pinnedTableRetired(table, ns))
            return verdict.answer;
        const uint64_t now_ms = bootMsNow();
        if (now_ms >= deadline_ms)
            return verdict.answer;
        throwIfConfirmTornDown(ns, ref_name);
        /// Teardown does not wake this pause; the owner is asked before and after it.
        mount_requests.sleepFor(std::min(Retry::backoff(pass), deadline_ms - now_ms));
        Cas::throwIfBackgroundStopped();
        /// A pass starts only before the poll's end; a started pass finishes, its slot read binds its own window.
        if (bootMsNow() >= deadline_ms)
            return verdict.answer;
    }
}

void Pool::throwIfConfirmTornDown(const RootNamespace & ns, const String & ref_name) const
{
    if (teardownBegun())
        throw Exception(ErrorCodes::ABORTED,
            "CAS copy-source confirm of ref '{}' in namespace '{}': teardown began while waiting to confirm it",
            ref_name, ns.string());
}

ConfirmVerdict Pool::confirmUnderSlot(const RootNamespace & ns, const String & ref_name,
                                      const std::function<ConfirmVerdict()> & ledger_snapshot,
                                      const Retry & slot_read_policy) const
{
    /// Captured before the ledger snapshot: if a remount lands in between, this older ownership cannot
    /// hold the new slot, so the mismatch refuses. The order is safety-bearing;
    /// `RemountBetweenCaptureAndSnapshotAnswersUnknown` pins it.
    const std::shared_ptr<const MountSlotOwnership> ownership = mount_runtime.slotOwnership();
    if (confirm_after_ownership_capture_hook_for_test)
        confirm_after_ownership_capture_hook_for_test();
    const ConfirmVerdict verdict = ledger_snapshot();
    if (verdict.answer != ConfirmAnswer::Yes)
        return verdict;
    if (confirm_after_ledger_snapshot_hook_for_test)
        confirm_after_ledger_snapshot_hook_for_test();
    bool held = false;
    if (ownership)
    {
        try
        {
            held = mount_runtime.slotHeldBy(*ownership, slot_read_policy, [this] { return !teardownBegun(); });
        }
        catch (...)
        {
            throwIfConfirmTornDown(ns, ref_name);
            /// The owner's verdict is not a slot that could not be read; the counter is diagnostic, so a race here goes uncounted.
            if (!Cas::ownerStopRequested())
                ProfileEvents::increment(ProfileEvents::CASRelinkConfirmRefusedSlotUnreadable);
            throw;
        }
        /// A read that finished after teardown began answers for a mount that is going away.
        throwIfConfirmTornDown(ns, ref_name);
    }
    if (!held)
    {
        ProfileEvents::increment(ProfileEvents::CASRelinkConfirmRefusedSlotMoved);
        static const LoggerPtr log = getLogger("CasRefLedger");
        LOG_TRACE(log, "Relink confirm for ref '{}' in namespace '{}' is unknown: the mount slot read does not show this "
                  "mount's current lease", ref_name, ns.string());
        return {ConfirmAnswer::Unknown, ConfirmVerdict::Refusal::Transient};
    }
    return {ConfirmAnswer::Yes};
}

NamespaceLifeId Pool::namespaceLife(const RootNamespace & ns)
{
    return ref_ledger.namespaceLife(ns);
}

std::optional<NamespaceLifeId> Pool::namespaceFilesLifeIfReadable(const RootNamespace & ns)
{
    return ref_ledger.namespaceFilesLifeIfReadable(ns);
}

bool Pool::namespaceStillLogicallyPresent(const RootNamespace & ns)
{
    return ref_ledger.namespaceStillLogicallyPresent(ns);
}

void Pool::invalidateRemovedCatalogLife(const NamespaceLifeId & life)
{
    ref_ledger.invalidateRemovedCatalogLife(life);
}

void Pool::reconcileRefCatalogCut(const CasRefCatalog::Snapshot & catalog_cut)
{
    ref_ledger.reconcileCatalogCut(catalog_cut);
}

RefTxnId Pool::appendRefOps(const RootNamespace & ns, MutationScope scope,
                             std::function<std::vector<RefOp>(const RefTableState &)> build_ops,
                             RootMutationOrigin origin, RootMutationKind kind,
                             bool skip_stale_precommit_sweep, uint32_t * write_attempts)
{
    return mutateRefsAfterWriterCleanup(ns, [&]
    {
        return ref_ledger.appendRefOps(
            ns, std::move(scope), std::move(build_ops), origin, kind, skip_stale_precommit_sweep, write_attempts);
    });
}

bool Pool::tryPublishSnapshotAndAdvanceCheckpointOnce(const RootNamespace & ns)
{
    return mutateRefsAfterWriterCleanup(ns, [&]
    {
        return ref_ledger.tryPublishSnapshotAndAdvanceCheckpointOnce(ns);
    });
}

size_t Pool::wedgedRefLaneCount()
{
    return ref_ledger.wedgedRefLaneCount();
}

WriteResult Pool::stagingPutIfAbsent(const String & key, const String & bytes)
{
    return ref_ledger.stagingPutIfAbsent(key, bytes);
}

void Pool::cancelInflightBuildsForNamespace(const RootNamespace & ns)
{
    /// Delegate to `mount_runtime`. Invoked by
    /// `ref_ledger` through the `cancel_inflight_builds` callback once its removal transaction is durable,
    /// so that in-flight local builds targeting the removed namespace are cancelled.
    mount_runtime.cancelInflightBuildsForNamespace(ns);
}

uint64_t Pool::refRecoveryRestartsForTest(const RootNamespace & ns)
{
    return ref_ledger.refRecoveryRestartsForTest(ns);
}

bool Pool::refLaneWedgedForTest(const RootNamespace & ns)
{
    return ref_ledger.refLaneWedgedForTest(ns);
}

String Pool::wedgedKeyForTest(const RootNamespace & ns)
{
    return ref_ledger.wedgedKeyForTest(ns);
}

void Pool::forceWedgeForTest(const RootNamespace & ns, uint64_t writer_epoch, uint64_t ref_sequence,
                              const String & key, const String & bytes,
                              std::optional<uint64_t> admitted_generation)
{
    ref_ledger.forceWedgeForTest(ns, writer_epoch, ref_sequence, key, bytes, admitted_generation);
}

uint64_t Pool::wedgedAdmittedGenerationForTest(const RootNamespace & ns)
{
    return ref_ledger.wedgedAdmittedGenerationForTest(ns);
}

std::optional<RefTxnId> Pool::lastEpochSealForTest(const RootNamespace & ns)
{
    return ref_ledger.lastEpochSealForTest(ns);
}

RefLaneState Pool::laneStateForTest(const RootNamespace & ns)
{
    return ref_ledger.laneStateForTest(ns);
}

bool Pool::needsStalePrecommitSweepForTest(const RootNamespace & ns)
{
    return ref_ledger.needsStalePrecommitSweepForTest(ns);
}

void Pool::waitForSnapshotPublishSettleForTest(const RootNamespace & ns)
{
    ref_ledger.waitForSnapshotPublishSettleForTest(ns);
}

int Pool::pendingSnapshotPublishesForTest(const RootNamespace & ns)
{
    return ref_ledger.pendingSnapshotPublishesForTest(ns);
}

std::optional<RefTxnId> Pool::newestPublishedSnapshotIdForTest(const RootNamespace & ns)
{
    return ref_ledger.newestPublishedSnapshotIdForTest(ns);
}

uint64_t Pool::snapshotPublishBackoffMsForTest(const RootNamespace & ns)
{
    return ref_ledger.snapshotPublishBackoffMsForTest(ns);
}

bool Pool::refTableRecoveredForTest(const RootNamespace & ns)
{
    return ref_ledger.refTableRecoveredForTest(ns);
}

bool Pool::refRecoveryCancelRequestedForTest(const RootNamespace & ns)
{
    return ref_ledger.refRecoveryCancelRequestedForTest(ns);
}

void Pool::cancelRefRecoveriesAndAwaitQuiescence()
{
    ref_ledger.cancelRecoveriesAndAwaitQuiescence();
}

size_t Pool::tailSinceSnapshotCountForTest(const RootNamespace & ns)
{
    return ref_ledger.tailSinceSnapshotCountForTest(ns);
}

size_t Pool::committedOverlayEntriesForTest(const RootNamespace & ns)
{
    return ref_ledger.committedOverlayEntriesForTest(ns);
}

std::set<std::pair<String, ManifestRef>> Pool::livePrecommitsForTest(const RootNamespace & ns)
{
    return ref_ledger.livePrecommitsForTest(ns);
}

}
