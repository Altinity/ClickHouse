#pragma once
#include <base/types.h>
#include <base/extended_types.h>
#include <functional>
#include <limits>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace DB::Cas
{

/// The `event_type` column of `system.cas_log`, stored by name: the object first, the action second.
enum class CasLogEventType : int8_t
{
    BuildStart = 1,
    BlobIntentObserve = 2,
    BlobReuse = 3,
    BlobWrite = 4,
    ManifestWrite = 5,
    PrecommitAdd = 6,
    RefPublish = 7,
    RefRepoint = 8,
    RefMove = 9,
    RefDrop = 10,
    BuildAbort = 11,
    PrecommitRemove = 12,
    ManifestRead = 13,
    ManifestActivate = 14,
    ManifestRelease = 15,
    BlobCondemn = 16,
    BlobDeleteSchedule = 17,
    BlobSpare = 18,
    BlobDelete = 19,
    BlobIntentAdopt = 20,
    BlobIntentDelete = 21,
    BlobHeaderValidate = 22,
    ManifestDelete = 23,
    NamespaceFoldHold = 24,
    PrecommitSkip = 25,
    MountFence = 26,
    GCStateRebuild = 27,
    MountClaim = 28,
    MountLeaseRenew = 29,
    MountRemount = 30,
    MountRelease = 31,
    ForeignInterferenceDetect = 32,
    PoolMemberRemoveStart = 33,
    NamespaceRemove = 34,
    PoolMemberRemove = 35,
};

/// The `status` column of `system.cas_log`. `Ok`: the operation was done. `Skipped`: not attempted,
/// for the coded reason. `Conflict`: another actor's state prevented it. `Deferred`: not done now,
/// retried without intervention. `Failed`: an error, including every established corruption.
enum class CasEventStatus : int8_t
{
    Ok = 1,
    Skipped = 2,
    Conflict = 3,
    Deferred = 4,
    Failed = 5,
};

/// The `reason` column of `system.cas_log`, stored by name: the condition that made the event take its
/// status, read as "because ...". `None` is stored as an empty string.
enum class CasReasonCode : int8_t
{
    None = 0,
    AttemptRetried = 1,
    BlobReferencedAgain = 2,
    BlobReferencedByManifest = 3,
    BodyAbsentOrReplaced = 4,
    CheckpointInvalid = 5,
    DelayDisabled = 6,
    ErrorPermanent = 7,
    FenceLost = 8,
    ForgetInProgress = 9,
    HeldManifestMissing = 10,
    HolderEpochDiffers = 11,
    HolderEpochNewer = 12,
    HolderEpochSame = 13,
    HolderFenced = 14,
    HolderForeign = 15,
    HolderMaybeAlive = 16,
    HolderObservedDead = 17,
    HolderRetired = 18,
    HolderShutDown = 19,
    IntentPresent = 20,
    LeaseDeadlineExceeded = 21,
    ManifestIdMismatch = 22,
    ManifestInvalid = 23,
    ManifestMissing = 24,
    ManifestNamespaceMismatch = 25,
    MemberRejoined = 26,
    NamespaceRemoved = 27,
    ObjectAbsent = 28,
    OutcomeReadBack = 29,
    OutcomeUnresolved = 30,
    OwnerChanged = 31,
    OwnerRetired = 32,
    PoolIdentityLost = 33,
    PoolReplaced = 34,
    PoolStateUnknown = 35,
    PoolUnreachable = 36,
    PoolVanished = 37,
    PrecommitManifestPending = 38,
    RefLogGap = 39,
    RefLogInvalid = 40,
    RefLogSealUnconsumed = 41,
    RefLogWitnessLost = 42,
    ReleasedManifestMissing = 43,
    RequestDeadlineExceeded = 44,
    RetirementUnverified = 45,
    ServerStopping = 46,
    SlotAbsent = 47,
    SlotFenced = 48,
    SlotOwnedBySelf = 49,
    SlotStateUncertain = 50,
    VersionUnrecognized = 51,
    WriterDead = 52,
    WriterSuperseded = 53,
    GcLeaseHeld = 54,
    GcStateHealthy = 55,
    GcStateInvalid = 56,
};

/// Where a manifest file's bytes live; the stored values of `system.cas_log.files.storage`.
enum class CasLogFileStorage : int8_t
{
    Inline = 1,
    Blob = 2,
};

/// One entry of `system.cas_log.files`. `blob_hash` is empty for an inline file.
struct CasLogFile
{
    String name;
    CasLogFileStorage storage = CasLogFileStorage::Inline;
    UInt64 payload_bytes = 0;
    String blob_hash;
};

/// Pure-data event passed from the content-addressed core to the metadata-storage audit-log sink, which
/// turns it into a row of `system.cas_log` without any further mapping. Each field is the column of the same
/// name. An identity that does not apply stays empty or 0; a measure that does not apply or is not known stays
/// unset (`NULL`). A field prefixed `old_` holds the value the event replaced or met in place. Hashes are
/// lowercase hexadecimal.
struct CasEvent
{
    CasLogEventType event_type = CasLogEventType::BuildStart;
    CasEventStatus status = CasEventStatus::Ok;
    CasReasonCode reason = CasReasonCode::None;
    Int32 error_code = 0;
    String error;
    /// The server root the event is about; the sink fills in its own when empty.
    String server_root_id;
    String namespace_;
    String namespace_life_id;
    String ref_name;
    String manifest_id;
    String build_id;
    String ref_log_id;
    String blob_hash;
    String object_key;
    String object_version;
    UInt64 writer_epoch = 0;
    String old_ref_name;
    String old_manifest_id;
    String old_object_version;
    UInt64 old_writer_epoch = 0;
    UInt64 gc_round_number = 0;
    String gc_round_attempt_id;
    UInt64 gc_condemn_round_number = 0;
    UInt64 remount_number = 0;
    UInt64 lease_renewal_number = 0;
    String lease_write_id;
    std::optional<UInt64> payload_bytes;
    std::optional<UInt64> stored_bytes;
    std::optional<UInt64> duration_microseconds;
    /// Meaning per event is in the `cas_log` docs. On a blob event: publications (`PUT`) sent so far, `NULL` when none.
    std::optional<UInt64> attempts;
    /// Blob events only: `HEAD` requests sent before the upload, over all publication attempts of the blob.
    std::optional<UInt64> head_attempts;
    /// Blob events only: some `HEAD` of the blob had its first attempt cut by the first-attempt timeout.
    std::optional<bool> is_head_first_attempt_timed_out;
    String transport;
    /// Count of all files of the manifest, also when `files` is cut to `CasEventSink::maxFileListEntries`.
    UInt64 files_count = 0;
    bool is_files_truncated = false;
    std::vector<CasLogFile> files;
};

/// Sets the classification of `event`.
inline void classifyEvent(
    CasEvent & event, CasLogEventType type, CasEventStatus status, CasReasonCode reason = CasReasonCode::None)
{
    event.event_type = type;
    event.status = status;
    event.reason = reason;
}

/// Logs the exception being handled as an audit row that was dropped. Locks the memory tracker first:
/// the drop may itself be a memory-limit exception.
void logDroppedEvent() noexcept;

/// Receives events by value so emission sites can move the complete record, including its strings and
/// lists, into the sink instead of deep-copying it on the emitter thread. Emission sites pass an rvalue
/// for a completed event; the sink consumes that event while converting it to the system-log row.
///
/// A sink may carry an `enabled` predicate for a destination that can appear after the sink is
/// built (a system log initialized later). `operator bool` is the "build and emit events" gate every
/// emission site tests; it is true only while the sink is installed and enabled.
class CasEventSink
{
public:
    using Deliver = std::function<void(CasEvent)>;
    /// Emitters test it from `noexcept` functions and under ledger locks, so it must not throw or take a CAS lock.
    using Enabled = std::function<bool()>;

    CasEventSink() = default;
    CasEventSink(std::nullptr_t) {} /// NOLINT(google-explicit-constructor)

    template <typename F>
        requires(!std::is_same_v<std::decay_t<F>, CasEventSink> && std::is_invocable_v<F &, CasEvent>)
    CasEventSink(F && deliver_) : deliver(std::forward<F>(deliver_)) {} /// NOLINT(google-explicit-constructor)

    CasEventSink(Deliver deliver_, Enabled enabled_) : deliver(std::move(deliver_)), enabled(std::move(enabled_)) {}

    /// Same enabled predicate and list cap, different delivery.
    CasEventSink withDelivery(Deliver deliver_) const
    {
        CasEventSink result(std::move(deliver_), enabled);
        result.max_file_list_entries = max_file_list_entries;
        return result;
    }

    /// The same sink, whose producers list at most `value` files of a manifest in one event.
    CasEventSink withMaxFileListEntries(size_t value) const
    {
        CasEventSink result = *this;
        result.max_file_list_entries = value;
        return result;
    }

    /// The most entries a producer puts in `files` of one event; past it the list is cut and
    /// `is_files_truncated` set, so a large manifest never builds the full list.
    size_t maxFileListEntries() const noexcept { return max_file_list_entries; }

    /// Whether a delivery function is present, whatever its predicate says now.
    bool installed() const noexcept { return static_cast<bool>(deliver); }

    explicit operator bool() const { return installed() && (!enabled || enabled()); }

    void operator()(CasEvent event) const { deliver(std::move(event)); }

    /// Builds and delivers one event without ever throwing. For a failure path, where the row must not
    /// replace the exception being thrown; `build` runs only while the sink is enabled.
    template <typename Builder>
    void emitContained(Builder && build) const noexcept
    {
        try
        {
            if (!*this)
                return;
            CasEvent event;
            build(event);
            deliver(std::move(event));
        }
        catch (...)
        {
            logDroppedEvent();
        }
    }

private:
    Deliver deliver;
    Enabled enabled;
    size_t max_file_list_entries = std::numeric_limits<size_t>::max();
};

/// Builds and emits a `CasEvent` for a store that owns the event sink. The builder supplies the
/// per-event fields; the emitter supplies the sink owner shared by all events from that store.
///
/// If the store has no sink, the builder is not invoked and no event is constructed; the disabled
/// path is therefore only the sink-presence check. Otherwise, `emit` moves the completed event into
/// `emitEvent`, preserving the fields supplied by the builder without adding a copy. This class is
/// templated to avoid a header-layering cycle (`CasPool.h` includes this header); any `S` exposing
/// `hasEventSink` and `emitEvent` with the expected contracts can be used.
template <typename S>
class EventEmitter
{
public:
    /// Keeps a reference to the store; the store must outlive this short-lived emitter.
    explicit EventEmitter(const S & store_) : store(store_) {}

    template <typename Builder>
    /// Invokes `build` only when the store has an enabled sink, then moves the resulting event into
    /// the store. `Builder` must accept `CasEvent &` and may populate any applicable fields; any
    /// exception from the builder or the store is propagated to the caller.
    void emit(Builder && build) const
    {
        if (!store.hasEventSink())
            return;
        CasEvent event;
        build(event);
        store.emitEvent(std::move(event));
    }

    /// `emit` for a path where the row must not change the outcome: an exception from building or delivering
    /// the row is logged and dropped, so a failure being reported propagates and durable work stays successful.
    template <typename Builder>
    void emitContained(Builder && build) const noexcept
    {
        try
        {
            emit(std::forward<Builder>(build));
        }
        catch (...)
        {
            logDroppedEvent();
        }
    }

private:
    const S & store;
};

template <typename S>
EventEmitter(const S &) -> EventEmitter<S>;

}
