#include <gtest/gtest.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasThrottlingBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/tests/cas_test_helpers.h>

#include "config.h"

#if USE_AWS_S3


using namespace DB::Cas;
using DB::Cas::tests::CountingBackend;

namespace
{

/// The PartWriteTxn fixture every pool test uses: stage an empty manifest, precommit it under `ref`,
/// promote it. Empty content is enough -- this gate exercises the request contract under throttling,
/// not the blob path.
void publishEmptyPart(const PoolPtr & store, const RootNamespace & ns, const String & ref)
{
    PartWriteInfo info;
    info.intended_namespace = ns;
    info.intended_ref = ns.string() + "/" + ref;
    auto build = store->beginPartWrite(info);
    const ManifestId id = build->stageManifest({});
    build->precommitAdd(ns, ref, id);
    build->promote(ns, ref, build->buildId(), id);
}

/// Every key the total per-key request count a `CountingBackend` observed, summed across every
/// primitive: whichever verb the throttled key was refused on, this is what "requested again later"
/// means.
uint64_t totalRequestsFor(const CountingBackend & inner, const String & key)
{
    return inner.getCount(key) + inner.headCount(key) + inner.listCount(key) + inner.writeCount(key)
        + inner.deleteCount(key) + inner.publishCount(key);
}

}

/// The `ThrottlingBackend` gate: every user-visible statement -- table creation, an
/// insert, a rename, a drop, the writable mount `Pool::open` itself performs, and one GC round -- must
/// still SUCCEED when every key it touches is refused exactly once (`FirstPerKey`, HTTP 429) before it
/// is honored. `refusals(key) == 1` for every key the gate recorded, and every one of them was requested
/// at least twice: once refused, at least once more to actually land.
///
/// EXCLUDED, by design, and never reached by these scenarios: the in-band recovery walk's epoch seal at
/// `{E, T+1}` -- nothing here trips a fence, forces a remount, or drives recovery.
TEST(CASThrottlingGate, EveryUserVisibleStatementSucceedsUnderFirstPerKeyThrottling)
{
    auto inner = std::make_shared<CountingBackend>();
    auto throttled = std::make_shared<ThrottlingBackend>(
        inner, ThrottlingBackend::Mode::FirstPerKey, /*n=*/0, /*status=*/429);

    /// The writable mount at open, probe included: `Pool::open` itself issues the identity probe, the
    /// mount claim and the epoch allocation under this same throttled backend.
    /// Each key is refused once, so a retry never has to wait: a no-op pause keeps the gate off the clock.
    auto store = Pool::open(throttled,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 8,
                   .retry_sleep_fn = [](uint64_t) {}});

    const RootNamespace ns{"test/throttle_gate"};

    /// CREATE-shaped: the namespace's first part write births it.
    ASSERT_NO_THROW(publishEmptyPart(store, ns, "created"));
    EXPECT_TRUE(store->resolveRef(ns, "created").has_value());

    /// INSERT-shaped: a second part write into the now-live namespace.
    ASSERT_NO_THROW(publishEmptyPart(store, ns, "inserted"));
    EXPECT_TRUE(store->resolveRef(ns, "inserted").has_value());

    /// RENAME-shaped: content addressing has no rename primitive (`PartFolderAccess::republishRef`'s own
    /// comment) -- a rename publishes equivalent content at the destination ref and drops the source.
    ASSERT_NO_THROW(publishEmptyPart(store, ns, "renamed"));
    ASSERT_NO_THROW(store->dropRef(ns, "inserted"));
    EXPECT_TRUE(store->resolveRef(ns, "renamed").has_value());
    EXPECT_FALSE(store->resolveRef(ns, "inserted").has_value());

    /// One GC round, still under throttling.
    Gc gc(store, UInt128{7101});
    ASSERT_NO_THROW(DB::Cas::tests::runRegularRoundReclaiming(gc));

    /// DROP-shaped: the whole namespace goes last, so the statements above still have something to act on.
    ASSERT_NO_THROW(store->dropNamespace(ns));

    /// `refusals(key) == 1` for every key is a class invariant of `FirstPerKey` mode itself
    /// (`refuseOrPass` refuses a key at most once, ever, by construction of `refused_keys.insert`), so
    /// asserting it here would prove nothing about THIS run's engine behavior -- it cannot fail. What
    /// can fail, and is the actual content of the gate: every key the gate decided was requested again
    /// afterwards (an inner post-refusal count of zero means the caller never retried at all, which the
    /// statements above already ruled out by succeeding), and at least one of them took more than one
    /// post-refusal request.
    size_t keys_needing_more_than_one_request = 0;
    for (const String & key : throttled->decidedKeys())
    {
        const uint64_t total = totalRequestsFor(*inner, key);
        EXPECT_GE(total, 1u)
            << "key: " << key << " -- one refusal plus at least one later success is 'requested at least twice'";
        if (total >= 2)
            ++keys_needing_more_than_one_request;
    }
    EXPECT_FALSE(throttled->decidedKeys().empty()) << "the gate must have actually decided some keys";
    EXPECT_GT(keys_needing_more_than_one_request, 0u)
        << "no throttled key needed more than one post-refusal request -- every refusal landed on a "
           "trivially-retried read/list/head";

    /// A refused ref-log create is ambiguous, so the engine reads the key before it writes again. The refused request
    /// never reaches the inner backend, so for a log key whose refused request was a mutation, the inner requests
    /// start with that settle read when the engine settles first.
    size_t log_keys_settled_by_read = 0;
    for (const String & key : throttled->decidedKeys())
    {
        if (!key.contains("/_log/") || !throttled->refusedMutation(key))
            continue;
        const String requests = DB::Cas::tests::renderOwnRequests(*inner, key);
        if (requests.starts_with('R') && requests.find('W', 1) != String::npos)
            ++log_keys_settled_by_read;
    }
    EXPECT_GT(log_keys_settled_by_read, 0u) << "no refused ref-log create was settled by a read before it was resent";
}

#endif
