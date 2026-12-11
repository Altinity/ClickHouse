#include <Disks/DiskObjectStorage/ObjectStorages/ObjectStorageIdentityCache.h>

#include <Common/CurrentMemoryTracker.h>
#include <Common/CurrentThread.h>
#include <Common/Exception.h>
#include <Common/MemoryTracker.h>
#include <Common/ThreadStatus.h>
#include <Common/scope_guard_safe.h>

#include <gtest/gtest.h>

#include <memory>

using namespace DB;

namespace
{

ObjectStorageIdentity makeIdentity(const String & etag)
{
    ObjectStorageIdentity identity;
    identity.etag = etag;
    identity.size = 10;
    return identity;
}

}

/// `SLRUCachePolicy::set` stores the entry first and evicts afterwards, and the eviction allocates, so a memory limit
/// can make it throw with the entry already in the cache. The entry holds the identity of the newer fetch then, and an
/// older fetch, which began before it, must not replace it with its older observation.
TEST(ObjectStorageIdentityCache, OlderFetchDoesNotOverwriteNewerStoreThatThrewAfterInsertion)
{
    MainThreadStatus::getInstance();
    auto & thread_tracker = CurrentThread::get().memory_tracker;

    const Int64 saved_untracked_limit = CurrentThread::get().untracked_memory_limit;
    const UInt64 saved_min_alloc_to_throw = CurrentMemoryTracker::getMinAllocationSizeBytesToThrow();

    auto lift_faults = [&]
    {
        thread_tracker.setFaultProbability(0);
        CurrentThread::get().untracked_memory_limit = saved_untracked_limit;
        CurrentMemoryTracker::setMinAllocationSizeBytesToThrow(saved_min_alloc_to_throw);
    };
    SCOPE_EXIT_SAFE(lift_faults());

    const String key = makeObjectStorageIdentityCacheKey("http://endpoint", "bucket", "path");
    size_t threw = 0;
    size_t threw_after_insertion = 0;

    for (size_t iteration = 0; iteration < 3000; ++iteration)
    {
        /// A fresh cache each time: a store that is interrupted by an injected failure is not meant to leave a cache
        /// that later iterations depend on.
        /// On the heap: the slot array is too big for the frame of a test body.
        auto cache_holder = std::make_unique<ObjectStorageIdentityCache>("SLRU", 1 << 20, 0.5);
        auto & cache = *cache_holder;

        const auto older = cache.beginFetch();
        const auto newer = cache.beginFetch();

        /// Every allocation reaches the tracker and can fail.
        CurrentMemoryTracker::setMinAllocationSizeBytesToThrow(1);
        CurrentThread::get().untracked_memory_limit = 0;
        CurrentThread::flushUntrackedMemory();
        thread_tracker.setFaultProbability(0.5);

        bool newer_threw = false;
        try
        {
            cache.setIfNotInvalidated(key, makeIdentity("newer"), newer);
        }
        catch (const Exception &) /// NOLINT(bugprone-empty-catch)
        {
            newer_threw = true;
        }

        /// Faults off before anything else: the checks below allocate.
        lift_faults();

        const auto stored = cache.tryGet(key, 0);
        if (newer_threw)
        {
            ++threw;
            if (stored)
                ++threw_after_insertion;
        }
        else
        {
            ASSERT_TRUE(stored.has_value());
        }

        cache.setIfNotInvalidated(key, makeIdentity("older"), older);

        const auto after = cache.tryGet(key, 0);
        if (stored)
        {
            ASSERT_TRUE(after.has_value());
            EXPECT_EQ(after->etag, "newer") << "the older fetch overwrote the entry of the newer fetch, newer threw: " << newer_threw;
        }
    }

    /// Without samples of a store that threw after the entry was stored, the loop would pass whatever the code does.
    EXPECT_GT(threw_after_insertion, 0u) << "of " << threw << " stores that threw, none had stored the entry";
}
