#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <base/types.h>

#include <cstdint>

namespace DB
{
class IObjectStorage;
}

namespace DB::Cas
{

struct CapabilityProbeResult
{
    bool conditional_batch_delete_supported = false;
};

/// Run the capability battery against `op`, using throwaway keys under `probe_prefix`.
///
/// `op` must already be admitted. The two store-level precondition hooks —
/// `Backend::checkPoolPreconditions` and `Backend::checkConditionalWriteSingleAttemptSupport` — are the
/// CALLER's responsibility, run through `CasRequests::backendForCapabilityPredicates()` before admitting
/// `op` and calling this: an admitted `CasOperation` carries no route back to the raw backend, by design,
/// so this function cannot reach them itself.
///
/// The battery validates the backend preconditions required by a writable content-addressed pool:
///   1. `create` and `replace` are conditional and exact: `create` refuses an occupied key
///      (create-if-absent, conflict-on-existing) and `replace` refuses a stale incarnation
///      (conflict-on-stale), while a matching incarnation commits (commit-on-current).
///   2. Conditional-delete is enforced (`remove` with a stale incarnation is rejected and the object
///      survives).
///   3. Listing reflects both creation and deletion of a probe object.
///   4. Successful deletion does not create a versioning delete marker. A content-addressed pool cannot
///      reclaim storage correctly from a versioned bucket: garbage-collection deletes would archive old
///      versions instead of removing objects, and repeated ref updates would accumulate versions.
///   5. The token returned by `HEAD` has a canonical form for the backend dialect.
///
/// A failed mandatory check throws. A refused write preserves the store's error code.
/// After the mandatory checks pass, the result reports whether the store demonstrated conditional
/// multi-key deletion. The optional XML batch probe is skipped for generation tokens and when the caller passes
/// `probe_conditional_batch_delete = false`. Its setup writes, its batch request (one attempt) and its readback
/// are all covered: a logic error, a delete marker, an access or credentials error of the store and a lost
/// admission of `op` fail the mount; any other failure gives one warning and leaves batching off. A refused setup
/// write keeps only the store's error code, so an access refusal there gives the warning.
///
/// Cleanup of the probe key is best-effort and runs unconditionally: after the battery completes, or on
/// the failure path immediately before the check-failing exception is rethrown. Cleanup itself suppresses
/// exceptions so that it cannot hide the capability-check failure.
CapabilityProbeResult runCapabilityProbe(CasOperation & op, const String & probe_prefix, bool probe_conditional_batch_delete);

/// The batch probe puts this many keys in one request.
constexpr size_t kConditionalBatchProbeKeys = 4;

/// False when `storage` has batch delete off or a batch smaller than the probe's request: there is nothing to probe.
bool conditionalBatchProbeApplies(const IObjectStorage & storage);

class Layout;

/// What the protocol needs under `blob-intents/`. A writer and `cas-fsck` need an exact `GET` of an absent key that
/// answers absent, and a `LIST`; GC also creates with `If-None-Match` and deletes.
enum class IntentPrefixRights : uint8_t
{
    Read,
    ReadWrite,
};

/// Exercises `rights` under `Layout::blobIntentsProbePrefix`, which no intent key can name, and throws with a message
/// that names the missing right. `Read` writes nothing. Its probe object is removed on every exit path.
void runIntentPrefixProbe(CasOperation & op, const Layout & layout, IntentPrefixRights rights);

}
