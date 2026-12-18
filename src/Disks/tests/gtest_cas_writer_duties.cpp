#include <gtest/gtest.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasServerRootFormats.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/tests/cas_killable_query.h>
#include <Disks/tests/cas_test_helpers.h>
#include <Common/ThreadStatus.h>
#include <Common/tests/gtest_global_context.h>
#include <base/scope_guard.h>

#include <Poco/Exception.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace DB::ErrorCodes
{
extern const int ABORTED;
extern const int CORRUPTED_DATA;
extern const int NETWORK_ERROR;
}

using namespace DB::Cas;
using DB::Cas::tests::SharedWaitLog;
using DB::Cas::tests::StoppedBy;
using DB::Cas::tests::exceptionCodeOf;

namespace
{

PoolConfig singleAttemptConfig()
{
    PoolConfig config{
        .pool_prefix = "p",
        .server_root_id = "test",
        .background_watermark = false,
    };
    config.cas_request_budget.attempt_timeout_ms = 100;
    config.cas_request_budget.lease_safety_margin_ms = 100;
    return config;
}

template <typename BackendT>
PoolPtr openSingleAttemptPool(const std::shared_ptr<BackendT> & backend)
{
    DB::Cas::tests::seedPoolMetaForRestart(*backend);
    /// What the request engine reserves per attempt is the BACKEND's attempt timeout, not the budget
    /// field alone; pair the two so the fence math these single-attempt fixtures drive matches what admits.
    backend->setAttemptTimeoutMs(singleAttemptConfig().cas_request_budget.attempt_timeout_ms);
    return Pool::open(backend, singleAttemptConfig());
}

template <typename BackendT>
PoolPtr openFrozenSingleAttemptPool(const std::shared_ptr<BackendT> & backend)
{
    DB::Cas::tests::seedPoolMetaForRestart(*backend);
    PoolConfig config = singleAttemptConfig();
    config.boot_ms_fn = [] { return uint64_t{0}; };
    config.mount_renew_period = std::chrono::hours{1};
    backend->setAttemptTimeoutMs(config.cas_request_budget.attempt_timeout_ms);
    return Pool::open(backend, config);
}

PartWriteTxnPtr stageEmptyManifest(
    const PoolPtr & store, const RootNamespace & ns, const String & ref_name, ManifestId & id)
{
    PartWriteInfo info;
    info.intended_namespace = ns;
    info.intended_ref = ns.string() + "/" + ref_name;
    auto build = store->beginPartWrite(std::move(info));
    id = build->stageManifest({});
    return build;
}

void publishEmptyRef(const PoolPtr & store, const RootNamespace & ns, const String & ref_name)
{
    ManifestId id;
    auto build = stageEmptyManifest(store, ns, ref_name, id);
    build->precommitAdd(ns, ref_name, id);
    build->promote(ns, ref_name, build->buildId(), id);
}

uint64_t leaveRejectedCleanupDuty(const PoolPtr & store, const RootNamespace & ns)
{
    ManifestId rejected_id;
    auto rejected = stageEmptyManifest(store, ns, "rejected", rejected_id);
    const uint64_t rejected_seq = rejected->buildSeq();

    store->setMountDeadline(100);
    DB::Cas::tests::expectThrowsCode(
        DB::ErrorCodes::NETWORK_ERROR,
        [&] { rejected->precommitAdd(ns, "rejected", rejected_id); });
    EXPECT_EQ(rejected->precommitState(), PartWriteTxn::PrecommitState::Uncertain);

    rejected.reset();
    EXPECT_EQ(store->minActive(), rejected_seq);
    store->setMountDeadline(30000);
    return rejected_seq;
}

using DB::Cas::tests::LatchedChunkFaultBackend;

/// Latches `backend` and drives `f` to a NETWORK_ERROR give-up, then disarms the fault completely so a
/// caller's next mutation reaches the store normally. The caller must have installed a
/// `VirtualRetryClock` on the store first, or the give-up paces through a real sleep instead of a
/// virtual one.
///
/// A give-up is not by itself proof that the engine actually retried: a `once` policy reaches the same
/// outcome by propagating its first failure. Asserting the fault double's own hit count and the
/// clock's pause count is what tells the two apart -- both fire more than once only when reissues
/// really happened, whether the fault re-arms on every write attempt (`Unresolved`) or the resolving
/// read keeps retrying against a persistently lost response (`LandedThenLost`).
void driveToNetworkErrorGiveUp(LatchedChunkFaultBackend & backend, DB::Cas::tests::VirtualRetryClock & clock,
                               const std::function<void()> & f)
{
    backend.latched = true;
    const int fault_hits_before = backend.fault_hits;
    const size_t pauses_before = clock.pauseCount();
    DB::Cas::tests::expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, f);
    EXPECT_GE(backend.fault_hits - fault_hits_before, 1) << "the fault double must actually have fired";
    /// ONE pause is the whole discriminator: a reissue is paced by a backoff the engine sleeps
    /// through, and a `once` policy -- which reaches this same give-up by propagating its first
    /// failure -- never sleeps at all. How many MORE pauses follow is deliberately not asserted: the
    /// backoff is full jitter, so the reissues that fit before the call gives up are a random small
    /// number, and demanding two of them failed about one run in eight against a schedule that was
    /// behaving exactly as designed.
    EXPECT_GE(clock.pauseCount() - pauses_before, 1u)
        << "a give-up after a single attempt cannot distinguish a retrying `standard` policy from one "
        << "that never reissues at all";
    backend.disarm();
}

}

/// Removing the deferred-cleanup transfer from `~PartWriteTxn` makes this test fail at the first
/// `minActive` assertion: the old unconditional destructor retirement advances the build floor while
/// the owner-grant outcome is still unknown. The later assertions pin the other half of the duty: the
/// next mutation resolves the durable wedge, removes the exact old precommit, and only then retires it.
TEST(CASWriterDuties, UncertainAdoptedGrantStaysActiveUntilTheNextMutationRemovesIt)
{
    auto backend = std::make_shared<LatchedChunkFaultBackend>();
    auto store = openSingleAttemptPool(backend);
    auto clock = DB::Cas::tests::VirtualRetryClock::installOn(store);
    const RootNamespace ns{"srv1/writer_duty_adopt"};
    DB::Cas::tests::casAdmitRecoverableEntry(*backend, store->layout(), ns, store->liveWriterEpoch());

    ManifestId abandoned_id;
    auto abandoned = stageEmptyManifest(store, ns, "abandoned", abandoned_id);
    const uint64_t abandoned_seq = abandoned->buildSeq();
    const String abandoned_manifest_key = store->layout().manifestKey(abandoned_id);

    backend->fault_substr = store->layout().namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    backend->mode = DB::Cas::tests::ChunkFaultBackend::Mode::LandedThenLost;
    backend->fault_count = 1;
    driveToNetworkErrorGiveUp(*backend, *clock, [&] { abandoned->precommitAdd(ns, "abandoned", abandoned_id); });
    ASSERT_TRUE(store->refLaneWedgedForTest(ns));
    ASSERT_EQ(abandoned->precommitState(), PartWriteTxn::PrecommitState::Uncertain);

    abandoned.reset();
    EXPECT_EQ(store->minActive(), abandoned_seq)
        << "an unresolved owner grant must keep its build active after the transaction object is gone";

    backend->mode = DB::Cas::tests::ChunkFaultBackend::Mode::None;
    ManifestId successor_id;
    auto successor = stageEmptyManifest(store, ns, "successor", successor_id);
    const uint64_t successor_seq = successor->buildSeq();
    successor->precommitAdd(ns, "successor", successor_id);

    EXPECT_FALSE(store->refLaneWedgedForTest(ns));
    EXPECT_EQ(store->minActive(), successor_seq)
        << "the abandoned build retires only after its exact cleanup duty settles";
    EXPECT_EQ(
        store->livePrecommitsForTest(ns),
        (std::set<std::pair<String, ManifestRef>>{{"successor", successor_id.ref}}));
    {
        DB::Cas::tests::OperationForTest verify_op(*backend);
        EXPECT_TRUE((*verify_op).head(abandoned_manifest_key, Retry::once()).has_value())
            << "the removed precommit body remains GC-owned until its decrement is sealed";
    }

    successor->abandon();
    EXPECT_TRUE(store->livePrecommitsForTest(ns).empty());
}

/// Removing the absent-owner arm makes the deferred duty either stay forever or try to remove an owner
/// that was never transmitted. A controller pre-attempt refusal proves the grant absent; the next
/// healthy mutation must drain that duty as a no-op and retire the old build before publishing itself.
TEST(CASWriterDuties, ProvenAbsentGrantDrainsAsNoOpBeforeTheNextMutation)
{
    auto backend = std::make_shared<DB::Cas::InMemoryBackend>();
    DB::Cas::tests::seedPoolMetaForRestart(*backend);
    PoolConfig config = singleAttemptConfig();
    config.boot_ms_fn = [] { return uint64_t{0}; };
    config.mount_renew_period = std::chrono::hours{1};
    /// What the request engine reserves per attempt is the BACKEND's attempt timeout, not the budget
    /// field alone; pair the two so the fence math this single-attempt fixture drives matches what admits.
    backend->setAttemptTimeoutMs(config.cas_request_budget.attempt_timeout_ms);
    auto store = Pool::open(backend, config);
    const RootNamespace ns{"srv1/writer_duty_reject"};

    ManifestId rejected_id;
    auto rejected = stageEmptyManifest(store, ns, "rejected", rejected_id);
    const uint64_t rejected_seq = rejected->buildSeq();

    store->setMountDeadline(100);
    DB::Cas::tests::expectThrowsCode(
        DB::ErrorCodes::NETWORK_ERROR,
        [&] { rejected->precommitAdd(ns, "rejected", rejected_id); });
    ASSERT_FALSE(store->refLaneWedgedForTest(ns));
    ASSERT_EQ(rejected->precommitState(), PartWriteTxn::PrecommitState::Uncertain);

    rejected.reset();
    EXPECT_EQ(store->minActive(), rejected_seq)
        << "the destructor cannot retire even an uncertain grant whose rejection has not been consumed";

    store->setMountDeadline(30000);
    ManifestId successor_id;
    auto successor = stageEmptyManifest(store, ns, "successor", successor_id);
    const uint64_t successor_seq = successor->buildSeq();
    successor->precommitAdd(ns, "successor", successor_id);

    EXPECT_EQ(store->minActive(), successor_seq);
    EXPECT_EQ(
        store->livePrecommitsForTest(ns),
        (std::set<std::pair<String, ManifestRef>>{{"successor", successor_id.ref}}));

    successor->abandon();
    EXPECT_TRUE(store->livePrecommitsForTest(ns).empty());
}

/// The model gate recorded both wedge-resolution witnesses (adopt and reject); the C++ suite drove
/// only the adopt arm above. This drives an uncertain grant into an ACTUAL wedged lane -- unlike
/// `ProvenAbsentGrantDrainsAsNoOpBeforeTheNextMutation`'s controller pre-attempt refusal, which never
/// wedges at all -- and resolves it as REJECT: `Mode::Unresolved` lands nothing, so the next attempt's
/// resolve-before-reissue GET proves the key absent. The duty must then drain as a no-op: no
/// `OwnerTransition` removal is owed for an absent precommit, the wedge clears, and `minActive` advances
/// past the rejected build exactly as the no-wedge reject arm does.
TEST(CASWriterDuties, WedgeResolvedAsRejectDrainsTheDutyAsNoOp)
{
    auto backend = std::make_shared<LatchedChunkFaultBackend>();
    auto store = openSingleAttemptPool(backend);
    auto clock = DB::Cas::tests::VirtualRetryClock::installOn(store);
    const RootNamespace ns{"srv1/writer_duty_wedge_reject"};
    DB::Cas::tests::casAdmitRecoverableEntry(*backend, store->layout(), ns, store->liveWriterEpoch());

    ManifestId rejected_id;
    auto rejected = stageEmptyManifest(store, ns, "rejected", rejected_id);
    const uint64_t rejected_seq = rejected->buildSeq();

    backend->fault_substr = store->layout().namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    backend->mode = DB::Cas::tests::ChunkFaultBackend::Mode::Unresolved;
    backend->fault_count = 1;
    driveToNetworkErrorGiveUp(*backend, *clock, [&] { rejected->precommitAdd(ns, "rejected", rejected_id); });
    ASSERT_TRUE(store->refLaneWedgedForTest(ns));
    ASSERT_EQ(rejected->precommitState(), PartWriteTxn::PrecommitState::Uncertain);

    rejected.reset();
    EXPECT_EQ(store->minActive(), rejected_seq)
        << "an unresolved owner grant must keep its build active after the transaction object is gone";

    backend->mode = DB::Cas::tests::ChunkFaultBackend::Mode::None;
    ManifestId successor_id;
    auto successor = stageEmptyManifest(store, ns, "successor", successor_id);
    const uint64_t successor_seq = successor->buildSeq();
    successor->precommitAdd(ns, "successor", successor_id);

    EXPECT_FALSE(store->refLaneWedgedForTest(ns));
    EXPECT_EQ(store->minActive(), successor_seq)
        << "the rejected build retires only after its exact cleanup duty settles as a no-op";
    EXPECT_EQ(
        store->livePrecommitsForTest(ns),
        (std::set<std::pair<String, ManifestRef>>{{"successor", successor_id.ref}}));

    successor->abandon();
    EXPECT_TRUE(store->livePrecommitsForTest(ns).empty());
}

/// A promote whose append landed but reported an unknown outcome consumes the precommit; the stale
/// transaction's `abandon` must then treat the absent binding as settled instead of reporting corruption.
TEST(CASWriterDuties, AbandonAfterLandedPromoteWithUnknownOutcomeIsANoOp)
{
    auto backend = std::make_shared<LatchedChunkFaultBackend>();
    auto store = openSingleAttemptPool(backend);
    auto clock = DB::Cas::tests::VirtualRetryClock::installOn(store);
    const RootNamespace ns{"srv1/abandon_after_landed_promote"};
    DB::Cas::tests::casAdmitRecoverableEntry(*backend, store->layout(), ns, store->liveWriterEpoch());

    ManifestId id;
    auto build = stageEmptyManifest(store, ns, "r", id);
    build->precommitAdd(ns, "r", id);
    ASSERT_EQ(build->precommitState(), PartWriteTxn::PrecommitState::Durable);

    backend->fault_substr = store->layout().namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    backend->mode = DB::Cas::tests::ChunkFaultBackend::Mode::LandedThenLost;
    backend->fault_count = 1;
    driveToNetworkErrorGiveUp(*backend, *clock, [&] { build->promote(ns, "r", build->buildId(), id); });
    ASSERT_TRUE(store->refLaneWedgedForTest(ns));
    ASSERT_EQ(build->commitState(), PartWriteTxn::CommitState::Uncertain);
    ASSERT_EQ(build->precommitState(), PartWriteTxn::PrecommitState::Durable);

    backend->mode = DB::Cas::tests::ChunkFaultBackend::Mode::None;
    publishEmptyRef(store, ns, "other");
    ASSERT_FALSE(store->refLaneWedgedForTest(ns));
    EXPECT_EQ(store->livePrecommitsForTest(ns).count({"r", id.ref}), 0u) << "the landed promote consumed the precommit";
    const auto committed = store->resolveRef(ns, "r");
    ASSERT_TRUE(committed.has_value()) << "the promote landed, so the ref is committed";
    EXPECT_EQ(committed->manifest_id.ref, id.ref);

    const uint64_t writes_before = backend->writeTotal();
    const uint64_t deletes_before = backend->deleteTotal();
    EXPECT_NO_THROW(build->abandon());
    EXPECT_EQ(backend->writeTotal(), writes_before) << "abandoning a consumed precommit writes nothing";
    EXPECT_EQ(backend->deleteTotal(), deletes_before) << "abandoning a consumed precommit deletes nothing";
    const auto after = store->resolveRef(ns, "r");
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->manifest_id.ref, id.ref) << "the published part is still the ref's";
    EXPECT_EQ(build->precommitState(), PartWriteTxn::PrecommitState::Settled);
    EXPECT_GT(store->minActive(), build->buildSeq()) << "abandon itself must retire the build";
}

/// Same state, but `abandon` is the first mutation after the outage and resolves the wedge itself.
TEST(CASWriterDuties, AbandonResolvingTheWedgeAfterLandedPromoteIsANoOp)
{
    auto backend = std::make_shared<LatchedChunkFaultBackend>();
    auto store = openSingleAttemptPool(backend);
    auto clock = DB::Cas::tests::VirtualRetryClock::installOn(store);
    const RootNamespace ns{"srv1/abandon_resolves_wedge"};
    DB::Cas::tests::casAdmitRecoverableEntry(*backend, store->layout(), ns, store->liveWriterEpoch());

    ManifestId id;
    auto build = stageEmptyManifest(store, ns, "r", id);
    build->precommitAdd(ns, "r", id);

    backend->fault_substr = store->layout().namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    backend->mode = DB::Cas::tests::ChunkFaultBackend::Mode::LandedThenLost;
    backend->fault_count = 1;
    driveToNetworkErrorGiveUp(*backend, *clock, [&] { build->promote(ns, "r", build->buildId(), id); });
    ASSERT_TRUE(store->refLaneWedgedForTest(ns));
    backend->mode = DB::Cas::tests::ChunkFaultBackend::Mode::None;

    EXPECT_NO_THROW(build->abandon());
    EXPECT_FALSE(store->refLaneWedgedForTest(ns));
    EXPECT_EQ(build->precommitState(), PartWriteTxn::PrecommitState::Settled);
    const auto committed = store->resolveRef(ns, "r");
    ASSERT_TRUE(committed.has_value());
    EXPECT_EQ(committed->manifest_id.ref, id.ref);
}

/// An `abandon` whose removal landed with an unknown outcome consumed the binding, so its retry must
/// find the precommit absent and settle instead of reporting corruption.
TEST(CASWriterDuties, SecondAbandonAfterLandedRemovalWithUnknownOutcomeIsANoOp)
{
    auto backend = std::make_shared<LatchedChunkFaultBackend>();
    auto store = openSingleAttemptPool(backend);
    auto clock = DB::Cas::tests::VirtualRetryClock::installOn(store);
    const RootNamespace ns{"srv1/second_abandon_after_landed_removal"};
    DB::Cas::tests::casAdmitRecoverableEntry(*backend, store->layout(), ns, store->liveWriterEpoch());

    ManifestId id;
    auto build = stageEmptyManifest(store, ns, "r", id);
    build->precommitAdd(ns, "r", id);
    ASSERT_EQ(build->precommitState(), PartWriteTxn::PrecommitState::Durable);

    backend->fault_substr = store->layout().namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    backend->mode = DB::Cas::tests::ChunkFaultBackend::Mode::LandedThenLost;
    backend->fault_count = 1;
    driveToNetworkErrorGiveUp(*backend, *clock, [&] { build->abandon(); });
    ASSERT_TRUE(store->refLaneWedgedForTest(ns));
    ASSERT_EQ(build->precommitState(), PartWriteTxn::PrecommitState::Durable);

    backend->mode = DB::Cas::tests::ChunkFaultBackend::Mode::None;
    publishEmptyRef(store, ns, "other");
    ASSERT_FALSE(store->refLaneWedgedForTest(ns));
    EXPECT_EQ(store->livePrecommitsForTest(ns).count({"r", id.ref}), 0u) << "the landed removal consumed the precommit";

    const uint64_t writes_before = backend->writeTotal();
    const uint64_t deletes_before = backend->deleteTotal();
    EXPECT_NO_THROW(build->abandon());
    EXPECT_EQ(backend->writeTotal(), writes_before) << "the retry of a landed removal writes nothing";
    EXPECT_EQ(backend->deleteTotal(), deletes_before) << "the retry of a landed removal deletes nothing";
    EXPECT_EQ(build->precommitState(), PartWriteTxn::PrecommitState::Settled);
    EXPECT_GT(store->minActive(), build->buildSeq()) << "the settled build no longer holds the active-build floor";
}

/// A promote refused before its append is reported as `Uncertain` too, but the precommit is still bound,
/// so `abandon` must still remove it.
TEST(CASWriterDuties, AbandonAfterRefusedPromoteRemovesThePrecommit)
{
    auto backend = std::make_shared<DB::Cas::InMemoryBackend>();
    auto store = openFrozenSingleAttemptPool(backend);
    const RootNamespace ns{"srv1/abandon_after_refused_promote"};

    ManifestId id;
    auto build = stageEmptyManifest(store, ns, "r", id);
    build->precommitAdd(ns, "r", id);

    store->setMountDeadline(100);
    DB::Cas::tests::expectThrowsCode(
        DB::ErrorCodes::NETWORK_ERROR, [&] { build->promote(ns, "r", build->buildId(), id); });
    ASSERT_EQ(build->commitState(), PartWriteTxn::CommitState::Uncertain);
    store->setMountDeadline(30000);
    ASSERT_EQ(store->livePrecommitsForTest(ns).count({"r", id.ref}), 1u);

    EXPECT_NO_THROW(build->abandon());
    EXPECT_TRUE(store->livePrecommitsForTest(ns).empty());
}

/// A durable precommit whose promote was never attempted cannot legitimately be absent, so `abandon`
/// keeps reporting it.
TEST(CASWriterDuties, AbandonReportsAbsentPrecommitWhenPromoteWasNeverAttempted)
{
    auto backend = std::make_shared<DB::Cas::InMemoryBackend>();
    auto store = openFrozenSingleAttemptPool(backend);
    const RootNamespace ns{"srv1/abandon_strict_absent"};

    ManifestId id;
    auto build = stageEmptyManifest(store, ns, "r", id);
    build->precommitAdd(ns, "r", id);
    ASSERT_EQ(build->commitState(), PartWriteTxn::CommitState::NotAttempted);

    store->appendRefOps(ns, MutationScope::ref("r"),
        [ref = String("r"), manifest = id.ref](const RefTableState &) -> std::vector<RefOp>
        {
            RefOp op;
            op.kind = RefOpKind::OwnerTransition;
            op.old_binding = RefOwnerBinding{RefOwnerKind::Precommit, ref, manifest};
            return {op};
        },
        RootMutationOrigin::Writer, RootMutationKind::Abandon);
    ASSERT_EQ(store->livePrecommitsForTest(ns).count({"r", id.ref}), 0u);

    DB::Cas::tests::expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { build->abandon(); });
}

/// A strict `abandon` that reported an absent precommit appended nothing, so a retry must report it again
/// instead of settling the absence it already called corruption.
TEST(CASWriterDuties, AbandonRetryAfterStrictAbsenceReportsItAgain)
{
    auto backend = std::make_shared<DB::Cas::InMemoryBackend>();
    auto store = openFrozenSingleAttemptPool(backend);
    const RootNamespace ns{"srv1/abandon_strict_absent_retry"};

    ManifestId id;
    auto build = stageEmptyManifest(store, ns, "r", id);
    build->precommitAdd(ns, "r", id);
    store->appendRefOps(ns, MutationScope::ref("r"),
        [ref = String("r"), manifest = id.ref](const RefTableState &) -> std::vector<RefOp>
        {
            RefOp op;
            op.kind = RefOpKind::OwnerTransition;
            op.old_binding = RefOwnerBinding{RefOwnerKind::Precommit, ref, manifest};
            return {op};
        },
        RootMutationOrigin::Writer, RootMutationKind::Abandon);
    ASSERT_EQ(store->livePrecommitsForTest(ns).count({"r", id.ref}), 0u);

    DB::Cas::tests::expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { build->abandon(); });
    DB::Cas::tests::expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { build->abandon(); });
}

/// A precommit of a manifest that is already committed at the ref appends no binding, so the same build's
/// `abandon` has nothing to remove and must not report the missing binding as corruption.
static void expectAbandonAfterIdempotentPrecommitIsANoOp(const bool with_sink)
{
    auto backend = std::make_shared<DB::Cas::tests::CountingBackend>();
    auto store = openFrozenSingleAttemptPool(backend);
    const RootNamespace ns{"srv1/abandon_after_idempotent_precommit"};

    ManifestId id;
    auto first = stageEmptyManifest(store, ns, "r", id);
    first->precommitAdd(ns, "r", id);
    first->promote(ns, "r", first->buildId(), id);

    if (with_sink)
        store->setEventSink([](const CasEvent &) {});
    auto second = store->beginPartWrite(PartWriteInfo{.intended_ref = ns.string() + "/r", .intended_namespace = ns});
    second->precommitAdd(ns, "r", id);
    const uint64_t writes_before = backend->writeTotal();
    const uint64_t deletes_before = backend->deleteTotal();
    EXPECT_NO_THROW(second->abandon());
    EXPECT_EQ(backend->writeTotal(), writes_before) << "abandoning an idempotent precommit writes nothing";
    EXPECT_EQ(backend->deleteTotal(), deletes_before) << "abandoning an idempotent precommit deletes nothing";
    store->setEventSink(nullptr);

    EXPECT_EQ(second->precommitState(), PartWriteTxn::PrecommitState::Settled);
    const auto committed = store->resolveRef(ns, "r");
    ASSERT_TRUE(committed.has_value());
    EXPECT_EQ(committed->manifest_id.ref, id.ref);
}

TEST(CASWriterDuties, AbandonAfterIdempotentPrecommitIsANoOpWithSink)
{
    expectAbandonAfterIdempotentPrecommitIsANoOp(true);
}

TEST(CASWriterDuties, AbandonAfterIdempotentPrecommitIsANoOpWithoutSink)
{
    expectAbandonAfterIdempotentPrecommitIsANoOp(false);
}

/// Removing `mutateRefsAfterWriterCleanup` from the `dropRef` delegate leaves the rejected build at
/// `minActive` even though the ref removal succeeds. The observable floor proves the direct API
/// serviced the inherited cleanup duty before performing its own mutation.
/// A precommit append refused after admission may already be on its way, so it keeps its cleanup duty and the build
/// floor. Only a closed removal lane refuses before the append is queued, and that refusal owes nothing.
TEST(CASWriterDuties, PrecommitRefusedAfterAdmissionKeepsItsDuty)
{
    auto backend = std::make_shared<DB::Cas::InMemoryBackend>();
    auto store = openFrozenSingleAttemptPool(backend);
    const RootNamespace ns{"srv1/writer_duty_refused_after_admission"};
    publishEmptyRef(store, ns, "target");
    leaveRejectedCleanupDuty(store, ns);
    EXPECT_TRUE(store->writerCleanupDutiesPendingForTest());
}

TEST(CASWriterDuties, DropRefServicesPendingDutyBeforeRemovingTheRef)
{
    auto backend = std::make_shared<DB::Cas::InMemoryBackend>();
    auto store = openFrozenSingleAttemptPool(backend);
    const RootNamespace ns{"srv1/writer_duty_drop_ref"};
    publishEmptyRef(store, ns, "target");
    leaveRejectedCleanupDuty(store, ns);

    store->dropRef(ns, "target");

    EXPECT_FALSE(store->resolveRef(ns, "target").has_value());
    EXPECT_EQ(store->minActive(), store->peekNextBuildSeq());
}

/// Removing the shared drain seam from `updateRefPublishedAt` lets the timestamp mutation overtake a
/// pending writer duty. The update remains observable, while the independent watermark assertion
/// catches that bypass.
TEST(CASWriterDuties, UpdateRefPublishedAtServicesPendingDutyBeforeUpdatingTheRef)
{
    auto backend = std::make_shared<DB::Cas::InMemoryBackend>();
    auto store = openFrozenSingleAttemptPool(backend);
    const RootNamespace ns{"srv1/writer_duty_update_ref"};
    publishEmptyRef(store, ns, "target");
    leaveRejectedCleanupDuty(store, ns);

    store->updateRefPublishedAt(ns, "target", [](RefPublishedAtUpdate & update) { update.published_at_ms = 17; });

    const auto resolved = store->resolveRef(ns, "target");
    ASSERT_TRUE(resolved.has_value());
    EXPECT_EQ(resolved->published_at_ms, 17);
    EXPECT_EQ(store->minActive(), store->peekNextBuildSeq());
}

/// Each public namespace-removal overload has its own Pool delegate. Omitting the shared seam from
/// either one still removes the namespace but strands the rejected build at the active floor, so the
/// two independent cases protect both forwarding paths.
TEST(CASWriterDuties, DropNamespaceOverloadsServicePendingDutyBeforeRemoval)
{
    {
        auto backend = std::make_shared<DB::Cas::InMemoryBackend>();
        auto store = openFrozenSingleAttemptPool(backend);
        const RootNamespace ns{"srv1/writer_duty_drop_namespace"};
        publishEmptyRef(store, ns, "target");
        leaveRejectedCleanupDuty(store, ns);

        store->dropNamespace(ns);

        EXPECT_TRUE(store->listRefs(ns).empty());
        EXPECT_EQ(store->minActive(), store->peekNextBuildSeq());
    }

    {
        auto backend = std::make_shared<DB::Cas::InMemoryBackend>();
        auto store = openFrozenSingleAttemptPool(backend);
        const RootNamespace ns{"srv1/writer_duty_drop_namespace_life"};
        publishEmptyRef(store, ns, "target");
        const NamespaceLifeId life = store->namespaceLife(ns);
        leaveRejectedCleanupDuty(store, ns);

        store->dropNamespace(life);

        EXPECT_TRUE(store->listRefs(ns).empty());
        EXPECT_EQ(store->minActive(), store->peekNextBuildSeq());
    }
}

/// The explicit snapshot/checkpoint attempt is the audited sibling mutation: without the common seam
/// it may publish ledger state while leaving the older writer duty pinned. Its return value is allowed
/// to be false; advancing the active floor is the cleanup contract under test.
TEST(CASWriterDuties, SnapshotAttemptServicesPendingDutyBeforePublishingLedgerState)
{
    auto backend = std::make_shared<DB::Cas::InMemoryBackend>();
    auto store = openFrozenSingleAttemptPool(backend);
    const RootNamespace ns{"srv1/writer_duty_snapshot"};
    publishEmptyRef(store, ns, "target");
    leaveRejectedCleanupDuty(store, ns);

    static_cast<void>(store->tryPublishSnapshotAndAdvanceCheckpointOnce(ns));

    EXPECT_EQ(store->minActive(), store->peekNextBuildSeq());
}

/// Removing the pending-duty term from `Pool` teardown makes this test fail at the farewell
/// assertion: a clean marker would falsely certify that the durable precommit below has no remaining
/// writer work. The unclean handoff forces a fresh writer epoch; its arithmetic recovery seal then
/// makes the ordinary stale-precommit sweep the crash-remnant cleanup path.
TEST(CASWriterDuties, PendingDutySkipsCleanFarewellAndSuccessorSweepsTheCrashRemnant)
{
    auto backend = std::make_shared<DB::Cas::InMemoryBackend>();
    DB::Cas::tests::seedPoolMetaForRestart(*backend);
    const CasRequestBudget budget{
        .attempt_timeout_ms = 50,
        .lease_safety_margin_ms = 50,
        .connect_timeout_cap_ms = std::nullopt,
    };
    /// What the request engine reserves per attempt is the BACKEND's attempt timeout, not the budget
    /// field alone; pair the two so the mount lease's admission arithmetic sees what the budget claims.
    backend->setAttemptTimeoutMs(budget.attempt_timeout_ms);
    const RootNamespace ns{"srv1/writer_duty_crash"};

    auto predecessor = Pool::open(backend, PoolConfig{
        .pool_prefix = "p",
        .server_id = UInt128(1),
        .server_root_id = "test",
        .background_watermark = false,
        .mount_lease_ttl_ms = std::chrono::milliseconds(500),
        .mount_renew_period = std::chrono::milliseconds(100),
        .cas_request_budget = budget,
    });
    DB::Cas::tests::casAdmitRecoverableEntry(
        *backend, predecessor->layout(), ns, predecessor->liveWriterEpoch());

    ManifestId abandoned_id;
    auto abandoned = stageEmptyManifest(predecessor, ns, "abandoned", abandoned_id);
    abandoned->precommitAdd(ns, "abandoned", abandoned_id);
    const uint64_t predecessor_epoch = predecessor->writerEpoch();
    const Layout layout = predecessor->layout();
    const String mount_key = layout.mountKey("test");

    abandoned.reset();
    predecessor.reset();

    DB::Cas::tests::OperationForTest mount_op(*backend);
    const auto mount = (*mount_op).read(mount_key, Retry::once());
    ASSERT_TRUE(mount.has_value());
    EXPECT_NE(decodeMountLease(mount->bytes).min_active_build_sequence, std::numeric_limits<uint64_t>::max())
        << "a live writer-cleanup duty forbids the clean-release certificate";

    /// Held in shared, heap-owned state, not plain locals: the hooks below mutate them, and the Pool
    /// can outlive this stack frame (a background publish holds `shared_from_this()`), so a
    /// by-reference capture of a local would dangle.
    auto fake_boot = std::make_shared<std::atomic<uint64_t>>(0);
    auto waits = std::make_shared<SharedWaitLog>();
    auto successor_store = Pool::open(backend, PoolConfig{
        .pool_prefix = "p",
        .server_id = UInt128(1),
        .server_root_id = "test",
        .background_watermark = false,
        .mount_lease_ttl_ms = std::chrono::milliseconds(500),
        .mount_renew_period = std::chrono::milliseconds(100),
        .cas_request_budget = budget,
        .boot_ms_fn = [fake_boot]
        {
            return fake_boot->load();
        },
        .wait_sleep_fn = [fake_boot, waits](uint64_t ms)
        {
            *fake_boot += ms;
            waits->push(ms);
        },
    });
    ASSERT_GT(successor_store->writerEpoch(), predecessor_epoch);
    ASSERT_FALSE(waits->empty()) << "the predecessor supplied no clean-death certificate";

    ManifestId successor_id;
    auto successor = stageEmptyManifest(successor_store, ns, "successor", successor_id);
    successor->precommitAdd(ns, "successor", successor_id);

    EXPECT_EQ(
        successor_store->livePrecommitsForTest(ns),
        (std::set<std::pair<String, ManifestRef>>{{"successor", successor_id.ref}}));
    /// Recovery closed the predecessor's epoch with a tombstone in it, and the successor's first record
    /// names that tombstone.
    {
        const RefTxnId head_id{successor_store->writerEpoch(), 1};
        DB::Cas::tests::OperationForTest log_op(*backend);
        const auto head = (*log_op).read(layout.refLogKey(DB::Cas::tests::fixture::fixtureLife(ns), head_id), Retry::once());
        ASSERT_TRUE(head.has_value());
        const RefLogTxn decoded = decodeRefLogTxn(openObject(FormatId::RefLog, head->bytes), ns.string(), head_id);
        ASSERT_TRUE(decoded.prev_epoch_seal.has_value());
        EXPECT_EQ(decoded.prev_epoch_seal->writer_epoch, predecessor_epoch);
    }

    successor->abandon();
}

/// The duty queue above only ever resolves the ref
/// table's precommit BINDING -- a rejected grant's manifest BODY is orphan from birth (no owner ever
/// named it, so the edge-before-observe `+1` a durable precommit would have folded never landed
/// either) and its reclaim is entirely the orphan sweep's job, gated on the one thing the duty queue
/// cannot give it: the build's own epoch durably closed. This drives that closure (the same crash
/// pattern as `PendingDutySkipsCleanFarewellAndSuccessorSweepsTheCrashRemnant`, but the predecessor's
/// build is REJECTED rather than adopted) and then runs real GC rounds until the body is gone.
TEST(CASWriterDuties, RejectedAttemptBodyIsEventuallyNominatedAndSwept)
{
    auto backend = std::make_shared<LatchedChunkFaultBackend>();
    DB::Cas::tests::seedPoolMetaForRestart(*backend);
    const CasRequestBudget budget{
        .attempt_timeout_ms = 50,
        .lease_safety_margin_ms = 50,
        .connect_timeout_cap_ms = std::nullopt,
    };
    /// What the request engine reserves per attempt is the BACKEND's attempt timeout, not the budget
    /// field alone; pair the two so the mount lease's admission arithmetic sees what the budget claims.
    backend->setAttemptTimeoutMs(budget.attempt_timeout_ms);
    /// Rooted under the POOL's OWN `server_root_id` ("test", unlike this file's other fixtures, which
    /// stay under "srv1" precisely because they never drive the orphan sweep): `buildPrefixEligibleUnderFloor`'s
    /// watermark floor is looked up by walking the NAMESPACE's own prefix segments for a live mount
    /// lease, so a namespace rooted under any other server-root would find no floor and retain forever
    /// regardless of epoch/coverage.
    const RootNamespace ns{"test/writer_duty_rejected_sweep"};

    /// The mount fence's own budget is read off the BOOT clock, while the retry window below is read
    /// off the virtual one `VirtualRetryClock` installs -- so with a real boot clock the wall time
    /// this test spends publishing the anchor and staging the manifest is subtracted from a 500 ms
    /// lease, and on a loaded machine the give-up below stops being a retry give-up and becomes a
    /// no-budget refusal before the first attempt. Freeze the boot clock, exactly as the successor
    /// pool further down already does, so the only bound on that give-up is the one it asserts.
    /// Captured by value: `predecessor_boot` is never mutated in this test, and the Pool can outlive
    /// this stack frame (a background publish holds `shared_from_this()`), so a by-reference capture
    /// would dangle.
    const uint64_t predecessor_boot = 0;
    auto predecessor = Pool::open(backend, PoolConfig{
        .pool_prefix = "p",
        .server_id = UInt128(1),
        .server_root_id = "test",
        .manifest_sweep_list_budget_keys = 100,
        .manifest_sweep_delete_budget_keys = 100,
        .gc_fold_max_defer_rounds = 0,
        .background_watermark = false,
        .mount_lease_ttl_ms = std::chrono::milliseconds(500),
        .mount_renew_period = std::chrono::milliseconds(100),
        .cas_request_budget = budget,
        .boot_ms_fn = []
        {
            return predecessor_boot;
        },
    });
    auto clock = DB::Cas::tests::VirtualRetryClock::installOn(predecessor);

    /// A real, fully-promoted ref through the ordinary production write path (no seeded catalog/ckpt)
    /// gives the namespace genuine epoch-1 content, so the successor's recovery below has something
    /// real to close -- unlike a pre-attempt-refused grant, which never touches the backend at all and
    /// so leaves the namespace's fold coverage exactly where it started.
    publishEmptyRef(predecessor, ns, "anchor");

    ManifestId rejected_id;
    auto rejected = stageEmptyManifest(predecessor, ns, "rejected", rejected_id);
    const String rejected_manifest_key = predecessor->layout().manifestKey(rejected_id);
    {
        DB::Cas::tests::OperationForTest verify_op(*backend);
        ASSERT_TRUE((*verify_op).head(rejected_manifest_key, Retry::once()).has_value())
            << "stageManifest's body write is unconditional; only the owner grant is refused below";
    }

    /// `Unresolved` lands nothing, so the wedge it leaves resolves as a conclusive REJECT once the
    /// successor's own recovery walks past it -- unlike the ADOPT-arm crash-remnant test, this
    /// manifest never becomes a live owner in any epoch. `anchor`'s real birth just above minted a
    /// genuine (random) incarnation, so the fault key is computed from the namespace's ACTUAL life,
    /// not the deterministic `fixtureLife` fallback a raw, never-touched fixture would use.
    backend->fault_substr = predecessor->layout().namespaceStreamPrefix(predecessor->namespaceLife(ns)) + "_log/";
    backend->mode = DB::Cas::tests::ChunkFaultBackend::Mode::Unresolved;
    backend->fault_count = 1;
    driveToNetworkErrorGiveUp(*backend, *clock, [&] { rejected->precommitAdd(ns, "rejected", rejected_id); });
    ASSERT_TRUE(predecessor->refLaneWedgedForTest(ns));
    ASSERT_EQ(rejected->precommitState(), PartWriteTxn::PrecommitState::Uncertain);
    const uint64_t predecessor_epoch = predecessor->writerEpoch();

    rejected.reset();
    predecessor.reset();

    /// Held in shared, heap-owned state, not plain locals: the hooks below mutate them, and the Pool
    /// can outlive this stack frame (a background publish holds `shared_from_this()`), so a
    /// by-reference capture of a local would dangle.
    auto fake_boot = std::make_shared<std::atomic<uint64_t>>(0);
    auto waits = std::make_shared<SharedWaitLog>();
    auto successor_store = Pool::open(backend, PoolConfig{
        .pool_prefix = "p",
        .server_id = UInt128(1),
        .server_root_id = "test",
        .manifest_sweep_list_budget_keys = 100,
        .manifest_sweep_delete_budget_keys = 100,
        .orphan_manifest_sweep_interval_sec = 0,
        .gc_fold_max_defer_rounds = 0,
        .background_watermark = false,
        .mount_lease_ttl_ms = std::chrono::milliseconds(500),
        .mount_renew_period = std::chrono::milliseconds(100),
        .cas_request_budget = budget,
        .boot_ms_fn = [fake_boot]
        {
            return fake_boot->load();
        },
        .wait_sleep_fn = [fake_boot, waits](uint64_t ms)
        {
            *fake_boot += ms;
            waits->push(ms);
        },
    });
    ASSERT_GT(successor_store->writerEpoch(), predecessor_epoch);
    ASSERT_FALSE(waits->empty()) << "the predecessor supplied no clean-death certificate";

    /// An ordinary successor mutation drains the inherited duty as a no-op (the rejected grant was never
    /// durable); the predecessor's epoch is closed by the tombstone -- the fact rule (1) of the sweep's
    /// deletion premise reads.
    ManifestId successor_id;
    auto successor = stageEmptyManifest(successor_store, ns, "successor", successor_id);
    successor->precommitAdd(ns, "successor", successor_id);

    EXPECT_EQ(
        successor_store->livePrecommitsForTest(ns),
        (std::set<std::pair<String, ManifestRef>>{{"successor", successor_id.ref}}));
    /// Recovery closed the predecessor's epoch with a tombstone in it, and the successor's first record
    /// names that tombstone.
    {
        const RefTxnId head_id{successor_store->writerEpoch(), 1};
        DB::Cas::tests::OperationForTest log_op(*backend);
        const auto head = (*log_op).read(successor_store->layout().refLogKey(successor_store->namespaceLife(ns), head_id), Retry::once());
        ASSERT_TRUE(head.has_value());
        const RefLogTxn decoded = decodeRefLogTxn(openObject(FormatId::RefLog, head->bytes), ns.string(), head_id);
        ASSERT_TRUE(decoded.prev_epoch_seal.has_value());
        EXPECT_EQ(decoded.prev_epoch_seal->writer_epoch, predecessor_epoch);
    }

    Gc gc(successor_store, hexToU128("000000000000000000000000000000e1"));
    DB::Cas::tests::OperationForTest sweep_op(*backend);
    for (int round = 0; round < 16 && (*sweep_op).head(rejected_manifest_key, Retry::once()).has_value(); ++round)
        DB::Cas::tests::runRegularRoundReclaiming(gc);

    EXPECT_FALSE((*sweep_op).head(rejected_manifest_key, Retry::once()).has_value())
        << "the rejected attempt's orphan manifest must eventually be nominated and swept once its "
           "build epoch is durably closed";

    successor->abandon();
}

/// The settlement's own ordering is load-bearing: append the exact `OwnerTransition` removal (or
/// observe conclusive absence), only then retire the build seq, only then drop the duty -- a throw
/// between those steps must leave the duty owned by nobody but the queue. Faulting the SETTLEMENT's
/// append (not the original grant, which is a plain pre-attempt refusal here) proves the retry path
/// directly: the duty survives the throw and the mutation it was blocking aborts with it, then the
/// very next drain -- once the fault clears -- settles the duty and lets that mutation proceed.
TEST(CASWriterDuties, DutySurvivesSettlementFailureForRetry)
{
    auto backend = std::make_shared<LatchedChunkFaultBackend>();
    auto store = openFrozenSingleAttemptPool(backend);
    auto clock = DB::Cas::tests::VirtualRetryClock::installOn(store);
    const RootNamespace ns{"srv1/writer_duty_settlement_retry"};
    DB::Cas::tests::casAdmitRecoverableEntry(*backend, store->layout(), ns, store->liveWriterEpoch());
    publishEmptyRef(store, ns, "target");

    /// A plain, unfaulted precommit that is simply destroyed without promote/abandon: Durable, never
    /// settled, and (unlike a proven-absent grant) its duty's own settlement owes a REAL
    /// `OwnerTransition` removal -- exactly the append this test needs to fault.
    ManifestId durable_id;
    auto durable = stageEmptyManifest(store, ns, "durable", durable_id);
    const uint64_t durable_seq = durable->buildSeq();
    durable->precommitAdd(ns, "durable", durable_id);
    durable.reset();
    ASSERT_TRUE(store->writerCleanupDutiesPendingForTest());

    backend->fault_substr = store->layout().namespaceStreamPrefix(DB::Cas::tests::fixture::fixtureLife(ns)) + "_log/";
    backend->mode = DB::Cas::tests::ChunkFaultBackend::Mode::Unresolved;
    backend->fault_count = 1;
    driveToNetworkErrorGiveUp(*backend, *clock, [&] { store->dropRef(ns, "target"); });

    EXPECT_TRUE(store->writerCleanupDutiesPendingForTest())
        << "a settlement that throws must retain the duty for retry, never lose it";
    EXPECT_TRUE(store->resolveRef(ns, "target").has_value())
        << "the settlement's failure must abort the mutation it was blocking too, not just its own append";
    EXPECT_EQ(store->minActive(), durable_seq);

    store->dropRef(ns, "target");

    EXPECT_FALSE(store->writerCleanupDutiesPendingForTest());
    EXPECT_FALSE(store->resolveRef(ns, "target").has_value());
    EXPECT_EQ(store->minActive(), store->peekNextBuildSeq())
        << "the retried drain settles the retained duty and lets the mutation proceed";
}

namespace
{

constexpr auto STOP_WATCHDOG = std::chrono::seconds(30);

/// Leaves one duty per ref, each owing a real `OwnerTransition` removal: durable precommits destroyed
/// unsettled. Every precommit lands before the first destruction, since a precommit drains pending duties.
std::vector<uint64_t> leaveDurableCleanupDuties(const PoolPtr & store, const RootNamespace & ns, const std::vector<String> & ref_names)
{
    std::vector<PartWriteTxnPtr> builds;
    std::vector<uint64_t> seqs;
    for (const auto & ref_name : ref_names)
    {
        ManifestId id;
        builds.push_back(stageEmptyManifest(store, ns, ref_name, id));
        seqs.push_back(builds.back()->buildSeq());
        builds.back()->precommitAdd(ns, ref_name, id);
    }
    for (auto & build : builds)
        build.reset();
    return seqs;
}

/// Runs `call` on a thread with a killable query and a background owner; `arm` gets the stop of `owner` before
/// `call` runs.
int runAsStoppable(StoppedBy owner, const std::function<void(const std::function<void()> &)> & arm, const std::function<void()> & call)
{
    int code = 0;
    DB::Cas::tests::onKillableQueryThread([&](DB::Cas::tests::CasKillableQuery & query)
    {
        auto background_stopped = std::make_shared<std::atomic<bool>>(false);
        const auto background = DB::Cas::tests::backgroundOwnerStoppedBy(background_stopped);
        arm(DB::Cas::tests::stopperOf(owner, query, background_stopped));
        code = exceptionCodeOf(call);
    });
    return code;
}

void updateLater(const PoolPtr & store, const RootNamespace & ns)
{
    store->updateRefPublishedAt(ns, "later", [](RefPublishedAtUpdate & update) { update.published_at_ms = 17; });
}

}

namespace
{

/// A caller's owner stops in the cleanup-duty drain: once while it waits behind another drainer, once while it drains
/// itself between two duties.
void runCleanupDrainWithStoppedCaller(StoppedBy owner)
{
    {
        SCOPED_TRACE("waiting behind another drainer");
        auto backend = std::make_shared<DB::Cas::InMemoryBackend>();
        auto store = openFrozenSingleAttemptPool(backend);
        const RootNamespace ns{"srv1/writer_duty_stopped_waiter"};
        publishEmptyRef(store, ns, "target");
        publishEmptyRef(store, ns, "later");
        const uint64_t duty_seq = leaveDurableCleanupDuties(store, ns, {"durable"}).front();
        ASSERT_TRUE(store->writerCleanupDutiesPendingForTest());

        std::mutex mutex;
        std::condition_variable cv;
        bool drainer_parked = false;
        bool release_drainer = false;
        bool drainer_left = false;
        std::atomic<bool> entered{false};
        store->setRefPreCarveHookForTest([&]
        {
            if (entered.exchange(true))
                return;
            std::unique_lock lock(mutex);
            drainer_parked = true;
            cv.notify_all();
            cv.wait_for(lock, STOP_WATCHDOG, [&] { return release_drainer; });
            drainer_left = true;
        });
        SCOPE_EXIT({ store->setRefPreCarveHookForTest(nullptr); });
        /// A killed query keeps waiting, so the parked drainer is released once that caller is seen waiting.
        store->setWriterCleanupWaitHookForTest([&]
        {
            if (owner != StoppedBy::Query)
                return;
            std::lock_guard lock(mutex);
            release_drainer = true;
            cv.notify_all();
        });
        SCOPE_EXIT({ store->setWriterCleanupWaitHookForTest(nullptr); });
        std::future<int> drainer
            = std::async(std::launch::async, [&] { return exceptionCodeOf([&] { store->dropRef(ns, "target"); }); });
        {
            std::unique_lock lock(mutex);
            ASSERT_TRUE(cv.wait_for(lock, STOP_WATCHDOG, [&] { return drainer_parked; }));
        }

        bool returned_while_drainer_parked = false;
        bool draining_on_return = false;
        bool pending_on_return = false;
        uint64_t floor_on_return = 0;
        const int code = runAsStoppable(owner, [](const std::function<void()> & stop) { stop(); }, [&]
        {
            SCOPE_EXIT({
                draining_on_return = store->writerCleanupDrainingForTest(ns);
                pending_on_return = store->writerCleanupDutiesPendingForTest();
                floor_on_return = store->minActive();
                std::lock_guard lock(mutex);
                returned_while_drainer_parked = !drainer_left;
                release_drainer = true;
                cv.notify_all();
            });
            updateLater(store, ns);
        });
        ASSERT_EQ(drainer.wait_for(STOP_WATCHDOG), std::future_status::ready);

        if (owner == StoppedBy::Background)
        {
            EXPECT_EQ(code, DB::ErrorCodes::ABORTED);
            EXPECT_TRUE(returned_while_drainer_parked) << "the stopped caller waited for the other drainer";
            EXPECT_TRUE(draining_on_return) << "the other drainer's claim must stay";
            EXPECT_TRUE(pending_on_return);
            EXPECT_EQ(floor_on_return, duty_seq);
        }
        else
        {
            EXPECT_EQ(code, 0) << "a killed query waits for the other drainer and proceeds";
            EXPECT_FALSE(returned_while_drainer_parked) << "the killed query returned before the drainer was released";
            EXPECT_FALSE(draining_on_return);
            EXPECT_FALSE(pending_on_return);
        }
        EXPECT_EQ(drainer.get(), 0);
        EXPECT_FALSE(store->writerCleanupDutiesPendingForTest());
        EXPECT_EQ(store->minActive(), store->peekNextBuildSeq());
        EXPECT_NO_THROW(updateLater(store, ns)) << "a later caller is admitted";
    }

    {
        SCOPED_TRACE("draining, stopped between duties");
        auto backend = std::make_shared<DB::Cas::InMemoryBackend>();
        auto store = openFrozenSingleAttemptPool(backend);
        const RootNamespace ns{"srv1/writer_duty_stopped_drainer"};
        publishEmptyRef(store, ns, "later");
        const uint64_t next_seq = leaveDurableCleanupDuties(store, ns, {"settled", "next"}).back();

        std::atomic<bool> stopped{false};
        std::atomic<int> tenures_after_stop{0};
        const int code = runAsStoppable(owner, [&](const std::function<void()> & stop)
        {
            /// The first duty's append is installed when the owner stops; it completes as shared work.
            store->setCarveHookForTest([&, stop](CasRefLedger::CarvePhaseForTest phase)
            {
                if (phase == CasRefLedger::CarvePhaseForTest::PostInstallPreAck && !stopped.exchange(true))
                    stop();
            });
            store->setRefPreTenureHookForTest([&]
            {
                if (stopped.load())
                    ++tenures_after_stop;
            });
        }, [&] { updateLater(store, ns); });
        store->setCarveHookForTest(nullptr);
        store->setRefPreTenureHookForTest(nullptr);

        EXPECT_TRUE(stopped.load());
        EXPECT_FALSE(store->writerCleanupDrainingForTest(ns));
        if (owner == StoppedBy::Background)
        {
            EXPECT_EQ(code, DB::ErrorCodes::ABORTED);
            EXPECT_EQ(tenures_after_stop.load(), 0) << "a stopped drainer starts no append for the next duty";
            EXPECT_TRUE(store->writerCleanupDutiesPendingForTest());
            EXPECT_EQ(store->minActive(), next_seq) << "the settled duty is retired, the next one is not";
            const auto live = store->livePrecommitsForTest(ns);
            ASSERT_EQ(live.size(), 1u);
            EXPECT_EQ(live.begin()->first, "next");
            EXPECT_NO_THROW(updateLater(store, ns)) << "a later caller drains the next duty";
        }
        else
        {
            EXPECT_EQ(code, 0) << "a killed query drains every duty and runs its own mutation";
            EXPECT_GT(tenures_after_stop.load(), 0) << "the next duty's append ran after the kill";
            EXPECT_TRUE(store->livePrecommitsForTest(ns).empty());
        }
        EXPECT_FALSE(store->writerCleanupDutiesPendingForTest());
        EXPECT_EQ(store->minActive(), store->peekNextBuildSeq());
    }
}

}

/// A caller whose background owner stops leaves the cleanup-duty drain without changing it: waiting behind another
/// drainer, it leaves that drainer's claim, the queued duty and the build floor; draining itself, it stops between
/// duties only after the settled one is retired and popped, and starts no append for the next one.
TEST(CASWriterDuties, BackgroundStoppedCleanupDrainerLeavesDutyAndFloor)
{
    runCleanupDrainWithStoppedCaller(StoppedBy::Background);
}

/// A killed query is not a background owner: it waits for the other drainer, and drains every duty itself.
TEST(CASWriterDuties, KilledQueryWaitsForTheDrainerAndDrainsEveryDuty)
{
    runCleanupDrainWithStoppedCaller(StoppedBy::Query);
}
