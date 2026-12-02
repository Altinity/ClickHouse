#include <gtest/gtest.h>
#include <config.h>
#if USE_PARQUET

#include <Processors/Formats/Impl/Parquet/ReadCommon.h>

#include <functional>
#include <memory>

using namespace DB::Parquet;

namespace
{

std::shared_ptr<std::atomic<size_t>> makeCounter()
{
    return std::make_shared<std::atomic<size_t>>(0);
}

}

TEST(HedgeSlot, CapIsEnforcedAndSlotsAreGivenBack)
{
    auto counter = makeCounter();
    auto a = HedgeSlot::tryAcquire(counter, 2);
    auto b = HedgeSlot::tryAcquire(counter, 2);
    ASSERT_TRUE(a);
    ASSERT_TRUE(b);
    EXPECT_EQ(counter->load(), 2u);

    /// Over the cap: no slot, and the failed attempt leaves no trace.
    EXPECT_FALSE(HedgeSlot::tryAcquire(counter, 2));
    EXPECT_EQ(counter->load(), 2u);

    a.reset();
    EXPECT_EQ(counter->load(), 1u);
    auto c = HedgeSlot::tryAcquire(counter, 2);
    EXPECT_TRUE(c);
    EXPECT_EQ(counter->load(), 2u);

    b.reset();
    c.reset();
    EXPECT_EQ(counter->load(), 0u);
}

/// 0 means no limit, like `input_format_parquet_hedged_read_max_bytes`.
TEST(HedgeSlot, ZeroMeansNoLimit)
{
    auto counter = makeCounter();
    std::vector<std::shared_ptr<HedgeSlot>> slots;
    for (size_t i = 0; i < 100; ++i)
    {
        slots.push_back(HedgeSlot::tryAcquire(counter, 0));
        ASSERT_TRUE(slots.back());
    }
    EXPECT_EQ(counter->load(), 100u);
    slots.clear();
    EXPECT_EQ(counter->load(), 0u);
}

/// A hedge job that never runs (its reader was shut down while the job was in the queue, or the queue was
/// dropped) must give its slot back, or the query would have a smaller cap for the rest of its life.
TEST(HedgeSlot, SlotOfAJobThatNeverRunsIsReleased)
{
    auto counter = makeCounter();
    {
        auto slot = HedgeSlot::tryAcquire(counter, 1);
        ASSERT_TRUE(slot);
        /// The job holds a copy of the slot, like the lambda in `Prefetcher::maybeStartHedge`.
        std::function<void()> job = [_slot = slot] { FAIL() << "the job is not supposed to run"; };
        slot.reset(); // the scheduling code is over, the job in the queue is the only holder
        EXPECT_EQ(counter->load(), 1u);
        EXPECT_FALSE(HedgeSlot::tryAcquire(counter, 1)); // the slot is held while the job is queued
        EXPECT_EQ(counter->load(), 1u);
        /// `job` is destroyed without having been called.
    }
    EXPECT_EQ(counter->load(), 0u);
    EXPECT_TRUE(HedgeSlot::tryAcquire(counter, 1));
}

/// The slot keeps the counter alive: the reader that took it may be gone (together with the shared resources
/// of the query) before the job is destroyed.
TEST(HedgeSlot, SlotOutlivesTheOwnerOfTheCounter)
{
    auto counter = makeCounter();
    auto slot = HedgeSlot::tryAcquire(counter, 1);
    ASSERT_TRUE(slot);
    std::weak_ptr<std::atomic<size_t>> weak = counter;
    counter.reset();
    EXPECT_FALSE(weak.expired());
    slot.reset();
    EXPECT_TRUE(weak.expired());
}

#endif
