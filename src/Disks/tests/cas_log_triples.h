#pragma once

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasEvent.h>

#include <tuple>
#include <vector>

namespace DB::Cas::tests
{

/// Every (`event_type`, `status`, `reason`) a producer writes. The documentation of `system.cas_log` gives each one a
/// sentence; a new triple needs a sentence there.
inline const std::vector<std::tuple<CasLogEventType, CasEventStatus, CasReasonCode>> & casLogTriples()
{
    using T = CasLogEventType;
    using S = CasEventStatus;
    using R = CasReasonCode;
    static const std::vector<std::tuple<T, S, R>> triples = {
        {T::BuildStart, S::Ok, R::None},
        {T::BlobIntentObserve, S::Ok, R::None},
        {T::BlobReuse, S::Ok, R::None},
        {T::BlobReuse, S::Ok, R::BlobReferencedByManifest},
        {T::BlobWrite, S::Ok, R::None},
        {T::BlobWrite, S::Ok, R::IntentPresent},
        {T::BlobWrite, S::Ok, R::VersionUnrecognized},
        {T::ManifestWrite, S::Ok, R::None},
        {T::PrecommitAdd, S::Ok, R::None},
        {T::RefPublish, S::Ok, R::None},
        {T::RefRepoint, S::Ok, R::None},
        {T::RefMove, S::Ok, R::None},
        {T::RefDrop, S::Ok, R::None},
        {T::BuildAbort, S::Ok, R::None},
        {T::BuildAbort, S::Ok, R::NamespaceRemoved},
        {T::PrecommitRemove, S::Ok, R::None},
        {T::PrecommitRemove, S::Ok, R::WriterSuperseded},
        {T::PrecommitRemove, S::Skipped, R::ObjectAbsent},
        {T::ManifestRead, S::Failed, R::ObjectAbsent},
        {T::ManifestRead, S::Failed, R::ManifestIdMismatch},
        {T::ManifestRead, S::Failed, R::ManifestNamespaceMismatch},
        {T::ManifestRead, S::Failed, R::ManifestInvalid},
        {T::ManifestActivate, S::Ok, R::None},
        {T::ManifestRelease, S::Ok, R::None},
        {T::BlobCondemn, S::Ok, R::None},
        {T::BlobCondemn, S::Skipped, R::ObjectAbsent},
        {T::BlobCondemn, S::Skipped, R::VersionUnrecognized},
        {T::BlobDeleteSchedule, S::Ok, R::None},
        {T::BlobSpare, S::Ok, R::None},
        {T::BlobDelete, S::Ok, R::None},
        {T::BlobDelete, S::Ok, R::ObjectAbsent},
        {T::BlobDelete, S::Skipped, R::ObjectAbsent},
        {T::BlobDelete, S::Conflict, R::None},
        {T::BlobIntentAdopt, S::Ok, R::None},
        {T::BlobIntentAdopt, S::Ok, R::BodyAbsentOrReplaced},
        {T::BlobIntentDelete, S::Ok, R::None},
        {T::BlobIntentDelete, S::Ok, R::BlobReferencedAgain},
        {T::BlobHeaderValidate, S::Failed, R::None},
        {T::BlobHeaderValidate, S::Failed, R::BlobReferencedAgain},
        {T::ManifestDelete, S::Ok, R::None},
        {T::ManifestDelete, S::Ok, R::ObjectAbsent},
        {T::ManifestDelete, S::Skipped, R::ObjectAbsent},
        {T::ManifestDelete, S::Failed, R::None},
        {T::NamespaceFoldHold, S::Deferred, R::RefLogGap},
        {T::NamespaceFoldHold, S::Deferred, R::RefLogSealUnconsumed},
        {T::NamespaceFoldHold, S::Deferred, R::PrecommitManifestPending},
        {T::NamespaceFoldHold, S::Deferred, R::HeldManifestMissing},
        {T::NamespaceFoldHold, S::Failed, R::CheckpointInvalid},
        {T::NamespaceFoldHold, S::Failed, R::RefLogInvalid},
        {T::NamespaceFoldHold, S::Failed, R::ManifestMissing},
        {T::NamespaceFoldHold, S::Failed, R::ReleasedManifestMissing},
        {T::NamespaceFoldHold, S::Failed, R::RefLogWitnessLost},
        {T::PrecommitSkip, S::Skipped, R::WriterDead},
        {T::MountFence, S::Ok, R::HolderObservedDead},
        {T::GCStateRebuild, S::Ok, R::None},
        {T::GCStateRebuild, S::Skipped, R::GcStateHealthy},
        {T::GCStateRebuild, S::Conflict, R::GcLeaseHeld},
        {T::GCStateRebuild, S::Conflict, R::None},
        {T::GCStateRebuild, S::Failed, R::GcStateInvalid},
        {T::GCStateRebuild, S::Failed, R::None},
        {T::MountClaim, S::Ok, R::SlotAbsent},
        {T::MountClaim, S::Ok, R::SlotOwnedBySelf},
        {T::MountClaim, S::Ok, R::MemberRejoined},
        {T::MountClaim, S::Ok, R::OwnerRetired},
        {T::MountClaim, S::Ok, R::HolderRetired},
        {T::MountClaim, S::Ok, R::HolderFenced},
        {T::MountClaim, S::Ok, R::HolderShutDown},
        {T::MountClaim, S::Ok, R::HolderObservedDead},
        {T::MountClaim, S::Ok, R::DelayDisabled},
        {T::MountClaim, S::Conflict, R::HolderForeign},
        {T::MountClaim, S::Conflict, R::HolderEpochNewer},
        {T::MountClaim, S::Conflict, R::HolderEpochDiffers},
        {T::MountClaim, S::Conflict, R::HolderEpochSame},
        {T::MountClaim, S::Conflict, R::SlotFenced},
        {T::MountClaim, S::Deferred, R::HolderMaybeAlive},
        {T::MountLeaseRenew, S::Ok, R::AttemptRetried},
        {T::MountLeaseRenew, S::Ok, R::OutcomeReadBack},
        {T::MountLeaseRenew, S::Conflict, R::SlotFenced},
        {T::MountLeaseRenew, S::Conflict, R::SlotStateUncertain},
        {T::MountLeaseRenew, S::Conflict, R::HolderEpochNewer},
        {T::MountLeaseRenew, S::Conflict, R::HolderForeign},
        {T::MountLeaseRenew, S::Conflict, R::ObjectAbsent},
        {T::MountLeaseRenew, S::Failed, R::None},
        {T::MountLeaseRenew, S::Failed, R::ErrorPermanent},
        {T::MountLeaseRenew, S::Failed, R::ServerStopping},
        {T::MountLeaseRenew, S::Failed, R::FenceLost},
        {T::MountLeaseRenew, S::Failed, R::LeaseDeadlineExceeded},
        {T::MountLeaseRenew, S::Failed, R::RequestDeadlineExceeded},
        {T::MountLeaseRenew, S::Failed, R::OutcomeUnresolved},
        {T::MountRemount, S::Ok, R::None},
        {T::MountRemount, S::Skipped, R::PoolVanished},
        {T::MountRemount, S::Skipped, R::ForgetInProgress},
        {T::MountRemount, S::Conflict, R::PoolReplaced},
        {T::MountRemount, S::Conflict, R::OwnerChanged},
        {T::MountRemount, S::Conflict, R::HolderForeign},
        {T::MountRemount, S::Conflict, R::SlotFenced},
        {T::MountRemount, S::Deferred, R::PoolStateUnknown},
        {T::MountRemount, S::Deferred, R::HolderMaybeAlive},
        {T::MountRemount, S::Failed, R::None},
        {T::MountRemount, S::Failed, R::PoolUnreachable},
        {T::MountRemount, S::Failed, R::PoolIdentityLost},
        {T::MountRelease, S::Ok, R::None},
        {T::MountRelease, S::Ok, R::ServerStopping},
        {T::ForeignInterferenceDetect, S::Conflict, R::None},
        {T::PoolMemberRemoveStart, S::Ok, R::None},
        {T::NamespaceRemove, S::Ok, R::None},
        {T::PoolMemberRemove, S::Ok, R::None},
        {T::PoolMemberRemove, S::Failed, R::RetirementUnverified},
        {T::PoolMemberRemove, S::Failed, R::None},
        {T::BlobProbe, S::Ok, R::AttemptRetried},
        {T::BlobProbe, S::Failed, R::RequestDeadlineExceeded},
        {T::BlobRead, S::Failed, R::ObjectAbsent},
    };
    return triples;
}

inline bool isKnownCasLogTriple(CasLogEventType type, CasEventStatus status, CasReasonCode reason)
{
    for (const auto & [known_type, known_status, known_reason] : casLogTriples())
        if (known_type == type && known_status == status && known_reason == reason)
            return true;
    return false;
}

}
