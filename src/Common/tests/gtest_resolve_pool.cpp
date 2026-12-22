#include <IO/WriteBufferFromFile.h>
#include <Common/CurrentMemoryTracker.h>
#include <Common/CurrentThread.h>
#include <Common/HostResolvePool.h>
#include <Common/MemoryTracker.h>
#include <Common/NetException.h>
#include <Common/ThreadStatus.h>
#include <Common/scope_guard_safe.h>
#include <base/defines.h>
#include <base/scope_guard.h>

#include <gtest/gtest.h>

#include <optional>
#include <chrono>
#include <future>
#include <thread>


namespace DB::ErrorCodes
{
    extern const int DNS_ERROR;
}

namespace ProfileEvents
{
    extern const Event AddressesLatencyReported;
}

using namespace std::literals::chrono_literals;


static auto now()
{
    return std::chrono::steady_clock::now();
}

void sleep_until(auto time_point)
{
    std::this_thread::sleep_until(time_point);
}

void sleep_for(auto duration)
{
    std::this_thread::sleep_for(duration);
}

size_t toMilliseconds(auto duration)
{
   return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
}

const auto epsilon = 1ms;

class ResolvePoolMock : public DB::HostResolver
{
public:
    using ResolveFunction = DB::HostResolver::ResolveFunction;

    ResolvePoolMock(String host_, Poco::Timespan history_, ResolveFunction && func)
    : DB::HostResolver(std::move(func), std::move(host_), history_)
    {
    }
};

class ResolvePoolTest : public testing::Test
{
protected:
    ResolvePoolTest()
    {
        DB::HostResolversPool::instance().dropCache();
    }

    void SetUp() override {
        DB::CurrentThread::getProfileEvents().resetCounters();

        ASSERT_EQ(0, CurrentMetrics::get(metrics.active_count));
        ASSERT_EQ(0, CurrentMetrics::get(metrics.banned_count));

        addresses = std::multiset<String>{"127.0.0.1", "127.0.0.2", "127.0.0.3"};
        // Code here will be called immediately after the constructor (right
        // before each test).
    }

    void TearDown() override {
        // Code here will be called immediately after each test (right
        // before the destructor).
    }

    DB::HostResolver::Ptr make_resolver(size_t history_ms = 200)
    {
        auto resolve_func = [&] (const String &)
        {
            if (slow_refreshes > 0)
            {
                --slow_refreshes;
                sleep_for(refresh_delay);
            }

            std::vector<Poco::Net::IPAddress> result;
            result.reserve(addresses.size());
            for (const auto & item : addresses)
            {
                result.push_back(Poco::Net::IPAddress(item));
            }
            return result;
        };


        return std::make_shared<ResolvePoolMock>("some_host", Poco::Timespan(history_ms * 1000), std::move(resolve_func));
    }

    /// Makes the next `count` DNS refreshes take `delay`. A refresh is the only work that can
    /// separate the ban's timestamp from a test's own clock reading, so this is what turns the
    /// timing defects below into deterministic tests. Per-fixture, so it is parallel-safe.
    void slow_down_refreshes(size_t count, std::chrono::milliseconds delay)
    {
        slow_refreshes = count;
        refresh_delay = delay;
    }

    DB::HostResolverMetrics metrics = DB::HostResolver::getMetrics();
    std::multiset<String> addresses;
    size_t slow_refreshes = 0;
    std::chrono::milliseconds refresh_delay{0};
};

TEST_F(ResolvePoolTest, CanResolve)
{
    auto resolver = make_resolver();
    auto address = resolver->resolve();

    ASSERT_TRUE(addresses.contains(*address));

    ASSERT_EQ(addresses.size(), DB::CurrentThread::getProfileEvents()[metrics.discovered]);
    ASSERT_EQ(addresses.size(), CurrentMetrics::get(metrics.active_count));
}

TEST_F(ResolvePoolTest, CanResolveAll)
{
    auto resolver = make_resolver();

    std::set<String> results;
    while (results.size() != addresses.size())
    {
        auto next_addr = resolver->resolve();
        results.insert(*next_addr);
    }

    ASSERT_EQ(addresses.size(), DB::CurrentThread::getProfileEvents()[metrics.discovered]);
}

static size_t getSum(std::map<String, size_t> container)
{
    size_t sum = 0;
    for (auto & [_, val] : container)
    {
        sum += val;
    }
    return sum;
}

static size_t getMin(std::map<String, size_t> container)
{
    if (container.empty())
        return 0;

    size_t min_val = container.begin()->second;
    for (auto & [_, val] : container)
    {
        min_val = std::min(min_val, val);
    }
    return min_val;
}

static double getMean(std::map<String, size_t> container)
{
    return 1.0 * static_cast<double>(getSum(container)) / static_cast<double>(container.size());
}

static double getMaxDiff(std::map<String, size_t> container, double ref_val)
{
    double diff = 0.0;
    for (auto & [_, val] : container)
    {
        diff = std::max(std::fabs(static_cast<double>(val) - ref_val), diff);
    }

    return diff;
}

TEST_F(ResolvePoolTest, CanResolveEvenly)
{
    auto resolver = make_resolver();

    std::map<String, size_t> results;

    for (size_t i = 0; i < 50000; ++i)
    {
        auto next_addr = resolver->resolve();
        if (results.contains(*next_addr))
        {
            results[*next_addr] += 1;
        }
        else
        {
            results[*next_addr] = 1;
        }
    }

    auto mean = getMean(results);
    auto diff = getMaxDiff(results, mean);

    ASSERT_GT(0.3 * mean, diff);
}

TEST_F(ResolvePoolTest, CanMerge)
{
    auto resolver = make_resolver(100000);
    auto address = resolver->resolve();

    ASSERT_TRUE(addresses.contains(*address));

    ASSERT_EQ(addresses.size(), DB::CurrentThread::getProfileEvents()[metrics.discovered]);

    auto old_addresses = addresses;
    addresses = std::multiset<String>{"127.0.0.4", "127.0.0.5"};


    resolver->update();
    ASSERT_EQ(addresses.size() + old_addresses.size(), DB::CurrentThread::getProfileEvents()[metrics.discovered]);
    ASSERT_EQ(addresses.size() + old_addresses.size(), CurrentMetrics::get(metrics.active_count));

    std::set<String> results;
    while (results.size() != addresses.size() + old_addresses.size())
    {
        auto next_addr = resolver->resolve();
        results.insert(*next_addr);
    }
}

TEST_F(ResolvePoolTest, CanGainEven)
{
    auto resolver = make_resolver();
    auto address = resolver->resolve();

    std::map<String, size_t> results;
    for (size_t i = 0; i < 40000; ++i)
    {
        auto next_addr = resolver->resolve();
        if (results.contains(*next_addr))
        {
            results[*next_addr] += 1;
        }
        else
        {
            results[*next_addr] = 1;
        }
    }

    ASSERT_GT(getMin(results), 10000);

    addresses.insert("127.0.0.4");
    addresses.insert("127.0.0.5");

    resolver->update();

    /// return mostly new addresses
    for (size_t i = 0; i < 3000; ++i)
    {
        auto next_addr = resolver->resolve();
        if (results.contains(*next_addr))
        {
            results[*next_addr] += 1;
        }
        else
        {
            results[*next_addr] = 1;
        }
    }

    ASSERT_EQ(results.size(), 5);

    ASSERT_GT(getMin(results), 1000);
}

TEST_F(ResolvePoolTest, CanFail)
{
    auto resolver = make_resolver(10000);

    auto failed_addr = resolver->resolve();
    failed_addr.setFail();

    ASSERT_EQ(1, DB::CurrentThread::getProfileEvents()[metrics.failed]);
    ASSERT_EQ(addresses.size(), CurrentMetrics::get(metrics.active_count));
    ASSERT_EQ(1, CurrentMetrics::get(metrics.banned_count));
    ASSERT_EQ(addresses.size(), DB::CurrentThread::getProfileEvents()[metrics.discovered]);

    for (size_t i = 0; i < 1000; ++i)
    {
        auto next_addr = resolver->resolve();

        ASSERT_TRUE(addresses.contains(*next_addr));
        ASSERT_NE(*next_addr, *failed_addr);
    }
}

TEST_F(ResolvePoolTest, WeightsConsistentWhenFailRefreshThrows)
{
    /// `setFail` records the per-address failure and then performs a DNS refresh via
    /// `update`, which can throw (e.g. NXDOMAIN or an empty result). The failed address
    /// must still be excluded from selection right away: its selection weight has to be
    /// recomputed under the lock before the throwing refresh, otherwise `selectBest`
    /// would keep handing out the just-failed address from a stale weight table.
    bool throw_on_resolve = false;
    std::multiset<String> local_addresses{"127.0.0.1", "127.0.0.2", "127.0.0.3"};

    auto resolve_func = [&] (const String &)
    {
        std::vector<Poco::Net::IPAddress> result;
        if (throw_on_resolve)
            return result; /// Empty result makes `HostResolver::update` throw `DNS_ERROR`.
        result.reserve(local_addresses.size());
        for (const auto & item : local_addresses)
            result.push_back(Poco::Net::IPAddress(item));
        return result;
    };

    /// Large history so the ban does not expire and no background refresh fires during the loop.
    auto resolver = std::make_shared<ResolvePoolMock>("some_host", Poco::Timespan(10 * 1000 * 1000), std::move(resolve_func));

    auto failed_addr = resolver->resolve();
    String failed = *failed_addr;

    /// Force the DNS refresh triggered inside `setFail` to throw.
    throw_on_resolve = true;
    EXPECT_ANY_THROW(failed_addr.setFail());
    throw_on_resolve = false;

    /// The just-failed address must not be selected anymore despite the failed refresh.
    for (size_t i = 0; i < 1000; ++i)
    {
        auto next_addr = resolver->resolve();
        ASSERT_NE(*next_addr, failed);
        next_addr.setUnused();
    }
}

TEST_F(ResolvePoolTest, FailedAddressStaysBannedWhenRefreshAddsHealthyOne)
{
    /// Regression: when the only cached address fails and the subsequent DNS refresh
    /// in `setFail` discovers an additional healthy address, the just-failed address
    /// must stay pessimized. `setFail` must recompute the selection weights without
    /// running the "all addresses banned" fallback (which un-bans every record once
    /// the total weight hits zero) - otherwise the failed address is silently un-banned
    /// before the refresh and remains selectable alongside the new healthy one.
    std::vector<Poco::Net::IPAddress> current{Poco::Net::IPAddress("127.0.0.1")};

    auto resolve_func = [&] (const String &)
    {
        return current;
    };

    /// Large history so the ban does not expire and no background refresh fires during the loop.
    auto resolver = std::make_shared<ResolvePoolMock>("some_host", Poco::Timespan(10 * 1000 * 1000), resolve_func);

    auto failed_addr = resolver->resolve();
    String failed = *failed_addr;
    ASSERT_EQ(failed, "127.0.0.1");

    /// The refresh triggered inside `setFail` now also discovers a second, healthy address.
    current.emplace_back(Poco::Net::IPAddress("127.0.0.2"));
    failed_addr.setFail();

    ASSERT_EQ(1, CurrentMetrics::get(metrics.banned_count));

    /// Only the healthy address must be handed out; the failed one stays banned.
    for (size_t i = 0; i < 1000; ++i)
    {
        auto next_addr = resolver->resolve();
        ASSERT_NE(*next_addr, failed);
        ASSERT_EQ(*next_addr, "127.0.0.2");
        next_addr.setUnused();
    }

    ASSERT_EQ(1, CurrentMetrics::get(metrics.banned_count));
}

TEST_F(ResolvePoolTest, SelectBestSurvivesTransientZeroTotalWeight)
{
    /// Regression for a logical error (`it != records.end()`) / out-of-bounds read in
    /// `selectBest`: when the single resolved address fails, `setFail` zeroes its weight
    /// under the lock and then releases the lock to run a DNS refresh (`update`), which
    /// restores a usable weight only afterwards. While the lock is free the selection
    /// table has a zero total weight, so a concurrent `resolve` reaches `selectBest` with
    /// `getTotalWeight() == 0`; `getTotalWeight() - 1` then underflows to `SIZE_MAX` and
    /// `partition_point` returns `records.end()`.
    ///
    /// Reproduce that window deterministically without threads: `update` calls
    /// `resolve_function` without holding the lock and exactly at the point where the
    /// weights are still zeroed, so re-entering `resolve` from inside `resolve_function`
    /// exercises `selectBest` in the all-banned state.
    std::vector<Poco::Net::IPAddress> current{Poco::Net::IPAddress("127.0.0.1")};
    DB::HostResolver * resolver_raw = nullptr;
    bool reenter = false;
    std::optional<String> reentered_address;

    auto resolve_func = [&] (const String &)
    {
        if (reenter)
        {
            /// Reset first so the nested resolve cannot recurse here again even if it
            /// were to trigger its own refresh.
            reenter = false;
            auto nested = resolver_raw->resolve();
            reentered_address = *nested;
            nested.setUnused();
        }
        return current;
    };

    /// Large history so `resolve_interval` (history / 3) keeps `isUpdateNeeded` false for the
    /// nested resolve - it must reach `selectBest` directly rather than refreshing first.
    auto resolver = std::make_shared<ResolvePoolMock>("some_host", Poco::Timespan(10 * 1000 * 1000), resolve_func);
    resolver_raw = resolver.get();

    auto addr = resolver->resolve();
    ASSERT_EQ(*addr, "127.0.0.1");

    reenter = true;
    /// Must not abort with a logical error; the nested resolve must return the only address.
    addr.setFail();

    ASSERT_TRUE(reentered_address.has_value());
    ASSERT_EQ(*reentered_address, "127.0.0.1");
}

TEST_F(ResolvePoolTest, SuccessThroughZeroWeightBranchUnbansAddress)
{
    /// Regression: `selectBest`'s zero-total-weight branch can hand out a still-failed
    /// address during the transient window when every address is banned (see
    /// `SelectBestSurvivesTransientZeroTotalWeight`). If the connection to that address then
    /// succeeds, the address is reachable and must be un-banned. Otherwise `Record::setSuccess`
    /// only resets `consecutive_fail_count` (which also disables the backoff un-ban path), so
    /// the address would stay pessimized with zero weight while another address keeps the total
    /// weight positive - the "all addresses banned" fallback never fires and the healthy address
    /// is excluded from selection indefinitely.
    ///
    /// Reproduce deterministically without threads, like the test above: pre-fail one address so
    /// it stays banned, then fail the second one. Inside the second `setFail`'s refresh both
    /// addresses are banned (zero total weight), so the re-entrant `resolve` hits the zero-weight
    /// branch; letting its `Entry` succeed (no `setUnused`) records a success on a failed address.
    std::vector<Poco::Net::IPAddress> current{Poco::Net::IPAddress("127.0.0.1"), Poco::Net::IPAddress("127.0.0.2")};
    DB::HostResolver * resolver_raw = nullptr;
    bool reenter = false;
    std::optional<String> succeeded_address;

    auto resolve_func = [&] (const String &)
    {
        if (reenter)
        {
            reenter = false;
            /// The nested resolve reaches `selectBest` with zero total weight and is handed a
            /// failed address. Let the `Entry` destruct normally so the success is recorded.
            auto nested = resolver_raw->resolve();
            succeeded_address = *nested;
        }
        return current;
    };

    /// Large history so the ban does not expire and no background refresh fires during the loop.
    auto resolver = std::make_shared<ResolvePoolMock>("some_host", Poco::Timespan(10 * 1000 * 1000), resolve_func);
    resolver_raw = resolver.get();

    /// Persistently ban the first address: with the second one still healthy the total weight
    /// stays positive, so the refresh inside `setFail` does not un-ban it.
    {
        auto first = resolver->resolve();
        first.setFail();
    }
    ASSERT_EQ(1, CurrentMetrics::get(metrics.banned_count));

    /// Failing the (only) remaining healthy address drives the total weight to zero and triggers
    /// the re-entrant resolve + success through the zero-weight branch.
    reenter = true;
    {
        auto second = resolver->resolve();
        second.setFail();
    }

    ASSERT_TRUE(succeeded_address.has_value());

    /// Exactly one address stays banned: the one that did not get a success recorded. The
    /// succeeded address was un-banned. Without the fix the all-banned fallback would have
    /// un-banned both (banned_count == 0).
    ASSERT_EQ(1, CurrentMetrics::get(metrics.banned_count));

    /// Only the succeeded address is selectable; the other stays pessimized.
    std::set<String> handed_out;
    for (size_t i = 0; i < 1000; ++i)
    {
        auto next_addr = resolver->resolve();
        handed_out.insert(*next_addr);
        next_addr.setUnused();
    }
    ASSERT_EQ(1u, handed_out.size());
    ASSERT_EQ(*succeeded_address, *handed_out.begin());
}

TEST_F(ResolvePoolTest, SetUnusedHasNoSideEffects)
{
    auto resolver = make_resolver();

    /// `setUnused` is for the case where the caller selected an address via `resolve` but never
    /// actually attempted a connection (e.g. the address duplicated one tried earlier in the same
    /// scope). It must suppress the destructor's `setSuccess` callback without recording a
    /// failure to the pool, otherwise duplicate hits would inflate `HostResolverFailed` and
    /// trigger spurious DNS refreshes.
    {
        auto addr = resolver->resolve();
        addr.setUnused();
    }

    ASSERT_EQ(0, DB::CurrentThread::getProfileEvents()[metrics.failed]);
    ASSERT_EQ(0, CurrentMetrics::get(metrics.banned_count));
    /// Only the initial resolve happened, no extra DNS refresh from `setUnused`.
    ASSERT_EQ(addresses.size(), DB::CurrentThread::getProfileEvents()[metrics.discovered]);
}

TEST_F(ResolvePoolTest, CanFailAndHeal)
{
    auto resolver = make_resolver();
    ASSERT_EQ(0, CurrentMetrics::get(metrics.banned_count));

    auto failed_addr = resolver->resolve();
    failed_addr.setFail();
    ASSERT_EQ(1, CurrentMetrics::get(metrics.banned_count));

    while (true)
    {
        auto next_addr = resolver->resolve();
        if (*failed_addr == *next_addr)
        {
            ASSERT_EQ(0, CurrentMetrics::get(metrics.banned_count));
            break;
        }
    }
}


TEST_F(ResolvePoolTest, CanExpire)
{
    auto history = 5ms;
    auto resolver = make_resolver(toMilliseconds(history));

    auto expired_addr = resolver->resolve();
    ASSERT_TRUE(addresses.contains(*expired_addr));
    addresses.erase(*expired_addr);

    sleep_for(history + epsilon);

    for (size_t i = 0; i < 1000; ++i)
    {
        auto next_addr = resolver->resolve();

        ASSERT_TRUE(addresses.contains(*next_addr));
        ASSERT_NE(*next_addr, *expired_addr);
    }

    ASSERT_EQ(addresses.size() + 1, DB::CurrentThread::getProfileEvents()[metrics.discovered]);
    ASSERT_EQ(1, DB::CurrentThread::getProfileEvents()[metrics.expired]);
}


TEST_F(ResolvePoolTest, DuplicatesInAddresses)
{
    auto resolver = make_resolver();

    size_t unuque_addresses = addresses.size();

    ASSERT_EQ(3, unuque_addresses);
    ASSERT_EQ(3, DB::CurrentThread::getProfileEvents()[metrics.discovered]);

    ASSERT_TRUE(!addresses.empty());
    addresses.insert(*addresses.begin());
    addresses.insert(*addresses.begin());

    size_t total_addresses = addresses.size();

    ASSERT_EQ(addresses.count(*addresses.begin()), 3);
    ASSERT_EQ(unuque_addresses + 2, total_addresses);

    resolver->update();
    ASSERT_EQ(3, DB::CurrentThread::getProfileEvents()[metrics.discovered]);
}

void check_no_failed_address(size_t iteration, auto & resolver, auto & addresses, auto & failed_addr, auto & metrics, auto deadline,
                             std::optional<std::chrono::milliseconds> deadline_from_entry = std::nullopt)
{
    ASSERT_EQ(iteration, DB::CurrentThread::getProfileEvents()[metrics.failed]);

    /// Tests pinning the entry path derive the deadline here, so it is alive by construction and
    /// re-reading the clock below could only turn a preemption into a spurious skip.
    if (deadline_from_entry)
        deadline = now() + *deadline_from_entry;
    /// Otherwise the window can already be over: the caller's anchor is a lower bound on the ban's
    /// own timestamp, so it may sit a whole DNS refresh earlier. Nothing can be asserted about a
    /// ban that is provably expired, so skip instead of reporting a defect.
    else if (now() > deadline)
        return;

    for (size_t i = 0; i < 100; ++i)
    {
        auto next_addr = resolver->resolve();

        if (now() > deadline)
        {
            /// Crossing before the first sample measured nothing at all, so there is no
            /// observation to report; only a crossing after a successful check is one.
            if (i == 0)
                return;
            break;
        }

        ASSERT_TRUE(addresses.contains(*next_addr));
        ASSERT_NE(*next_addr, *failed_addr);
    }
}

TEST_F(ResolvePoolTest, BannedForConsiquenceFail)
{
    auto history = 100ms;
    auto resolver = make_resolver(toMilliseconds(history));

    auto failed_addr = resolver->resolve();
    ASSERT_TRUE(addresses.contains(*failed_addr));


    // `setFail` stamps the ban's anchor before refreshing DNS, so the anchor lies in
    // [before, after]. Deadlines gating "still banned" must use `before`, waits for expiry
    // `after`; one anchor taken after `setFail` can outlive the ban it waits on.

    /// The refresh is slow on purpose: a window narrower than one refresh cannot survive it,
    /// and the assertion below then reads 0.
    slow_down_refreshes(1, 20ms);
    auto before = now();
    failed_addr.setFail();
    auto after = now();

    ASSERT_EQ(3, CurrentMetrics::get(metrics.active_count));
    ASSERT_EQ(1, CurrentMetrics::get(metrics.banned_count));
    check_no_failed_address(1, resolver, addresses, failed_addr, metrics, before + history - epsilon);

    sleep_until(after + history + epsilon);

    resolver->update();
    ASSERT_EQ(3, CurrentMetrics::get(metrics.active_count));
    ASSERT_EQ(0, CurrentMetrics::get(metrics.banned_count));

    before = now();
    failed_addr.setFail();
    after = now();

    check_no_failed_address(2, resolver, addresses, failed_addr, metrics, before + history - epsilon);

    sleep_until(after + history + epsilon);

    resolver->update();

    // too much time has passed
    if (now() > before + 2*history - epsilon)
        return;

    ASSERT_EQ(3, CurrentMetrics::get(metrics.active_count));
    ASSERT_EQ(1, CurrentMetrics::get(metrics.banned_count));

    // ip still banned adter history_ms + update, because it was his second consiquent fail
    check_no_failed_address(2, resolver, addresses, failed_addr, metrics, before + 2*history - epsilon);
}

TEST_F(ResolvePoolTest, NoAditionalBannForConcurrentFail)
{
    auto history = 100ms;
    auto resolver = make_resolver(toMilliseconds(history));

    auto failed_addr = resolver->resolve();
    ASSERT_TRUE(addresses.contains(*failed_addr));

    // Anchors bracket the ban's own timestamp; see BannedForConsiquenceFail. `setFail` restamps
    // it on every call, so the window belongs to the last one: bracketing all three would be
    // sound but needlessly loose by two whole DNS refreshes.
    failed_addr.setFail();
    failed_addr.setFail();

    /// Arm only the refresh the window is anchored on, as in BannedForConsiquenceFail.
    slow_down_refreshes(1, 20ms);
    auto before = now();
    failed_addr.setFail();
    auto after = now();

    ASSERT_EQ(3, CurrentMetrics::get(metrics.active_count));
    ASSERT_EQ(1, CurrentMetrics::get(metrics.banned_count));
    check_no_failed_address(3, resolver, addresses, failed_addr, metrics, before + history - epsilon);

    sleep_until(after + history + epsilon);

    resolver->update();

    // ip is cleared after just 1 history_ms interval.
    ASSERT_EQ(3, CurrentMetrics::get(metrics.active_count));
    ASSERT_EQ(0, CurrentMetrics::get(metrics.banned_count));
}

TEST_F(ResolvePoolTest, BanSurvivesSlowFailRefresh)
{
    auto history = 100ms;
    auto resolver = make_resolver(toMilliseconds(history));

    auto failed_addr = resolver->resolve();
    ASSERT_TRUE(addresses.contains(*failed_addr));

    /// `setFail` stamps the ban and only then refreshes DNS, and expiry is measured against the
    /// refresh's own timestamp. A refresh slower than `history` therefore un-bans the address
    /// immediately, so the window has to be wide enough to cover one.
    slow_down_refreshes(1, 20ms);
    failed_addr.setFail();

    ASSERT_EQ(3, CurrentMetrics::get(metrics.active_count));
    ASSERT_EQ(1, CurrentMetrics::get(metrics.banned_count));
}

TEST_F(ResolvePoolTest, NoSampleBeforeDeadlineIsNotAFailure)
{
    auto history = 100ms;
    auto resolver = make_resolver(toMilliseconds(history));

    auto failed_addr = resolver->resolve();
    ASSERT_TRUE(addresses.contains(*failed_addr));

    failed_addr.setFail();

    /// Age the resolver past `resolve_interval` (history / 3) so the helper's own first
    /// `resolve()` has to refresh DNS, and make that refresh slower than the deadline below.
    sleep_for(history / 3 + epsilon);
    slow_down_refreshes(1, 30ms);

    /// The deadline is alive on entry and expires during that first refresh, so the helper
    /// crosses it having sampled nothing. There is no observation to judge, so it must return
    /// rather than report the absence of samples as a defect.
    check_no_failed_address(1, resolver, addresses, failed_addr, metrics, now() + 5ms, 5ms);

    /// The armed refresh must have been spent, otherwise the deadline expired before the first
    /// `resolve()` and the crossing this test pins was never reached.
    ASSERT_EQ(0u, slow_refreshes);
}

TEST_F(ResolvePoolTest, BanWindowAnchoredOnFailTimestamp)
{
    auto history = 100ms;
    auto resolver = make_resolver(toMilliseconds(history));

    auto failed_addr = resolver->resolve();
    ASSERT_TRUE(addresses.contains(*failed_addr));

    /// Fail once and let the ban lapse, so the next fail is consecutive and bans for 2 * history.
    failed_addr.setFail();
    auto first_fail_at = now();
    sleep_until(first_fail_at + history + epsilon);
    resolver->update();
    ASSERT_EQ(0, CurrentMetrics::get(metrics.banned_count));

    /// Only `setFail`'s own refresh separates the ban's timestamp from a reading taken after it,
    /// so it is long; the second merely delays the final reading and would eat the margin of the
    /// `ASSERT_LE` below, so it is short.
    slow_down_refreshes(1, 150ms);

    auto before = now();
    failed_addr.setFail();
    auto after = now();

    sleep_until(after + history + epsilon);
    slow_down_refreshes(1, 5ms);
    resolver->update();

    /// Measured from `before` the window is provably over, so declining to assert is the only
    /// sound outcome; anchored on `after` this guard would instead proceed into the assertion
    /// and read a ban that is already gone. The skip is asserted so this cannot pass vacuously.
    bool window_over = now() > before + 2*history - epsilon;
    if (!window_over)
        ASSERT_EQ(1, CurrentMetrics::get(metrics.banned_count));

    ASSERT_TRUE(window_over);
    ASSERT_EQ(0, CurrentMetrics::get(metrics.banned_count));

    /// An `after`-anchored deadline must still be open here, otherwise both anchors agree and this
    /// test no longer discriminates the mechanism it exists to pin.
    ASSERT_LE(now(), after + 2*history - epsilon);

    /// An expired deadline has to be declined by the helper rather than reported as a defect.
    check_no_failed_address(2, resolver, addresses, failed_addr, metrics, before + 2*history - epsilon);
}

TEST_F(ResolvePoolTest, UnbannedAfterConcurrentSuccess)
{
    /// Two connections borrow the same address concurrently. One of them fails, banning the
    /// address, while the other is still in flight. When the in-flight connection then succeeds
    /// it proves the address is reachable, so `Record::setSuccess` clears the `failed` flag and
    /// decrements `banned_count` instead of leaving the address pessimized (see the comment on
    /// `HostResolver::Record::setSuccess`).
    auto history = 5ms;
    auto resolver = make_resolver(toMilliseconds(history));

    auto failed_addr = resolver->resolve();
    ASSERT_TRUE(addresses.contains(*failed_addr));

    std::optional<decltype(resolver->resolve())> again_addr;
    while (true)
    {
        auto addr = resolver->resolve();
        if (*addr == *failed_addr)
        {
            again_addr.emplace(std::move(addr));
            break;
        }
    }
    chassert(again_addr);

    auto start_at = now();
    failed_addr.setFail();

    ASSERT_EQ(3, CurrentMetrics::get(metrics.active_count));
    ASSERT_EQ(1, CurrentMetrics::get(metrics.banned_count));
    check_no_failed_address(1, resolver, addresses, failed_addr, metrics, start_at + history - epsilon);

    again_addr = std::nullopt; // the in-flight connection succeeds, un-banning the address

    ASSERT_EQ(3, CurrentMetrics::get(metrics.active_count));
    ASSERT_EQ(0, CurrentMetrics::get(metrics.banned_count));
}

namespace
{

/// The switch is process-wide, so a test that turns it on must not leak it into the next one.
class LatencyAwareSelectionScope
{
public:
    explicit LatencyAwareSelectionScope(bool enabled) { DB::HostResolver::setLatencyAwareSelection(enabled); }
    ~LatencyAwareSelectionScope() { DB::HostResolver::setLatencyAwareSelection(false); }
};

}

TEST_F(ResolvePoolTest, LatencyEwma)
{
    LatencyAwareSelectionScope scope(false);
    auto resolver = make_resolver();
    resolver->resolve(); /// populate the records

    const Poco::Net::IPAddress fast("127.0.0.1");
    const Poco::Net::IPAddress slow("127.0.0.2");
    const Poco::Net::IPAddress unknown("127.0.0.9");

    const UInt64 reported_before = DB::CurrentThread::getProfileEvents()[ProfileEvents::AddressesLatencyReported];

    ASSERT_EQ(0.0, resolver->getLatencySnapshot().lookupLatencyMs(fast));
    ASSERT_EQ(0.0, resolver->getLatencySnapshot().min_non_failed_ms);

    resolver->reportLatency(fast, 1000);
    ASSERT_DOUBLE_EQ(1.0, resolver->getLatencySnapshot().lookupLatencyMs(fast));

    /// EWMA with alpha = 0.2: 0.2 * 2 + 0.8 * 1.
    resolver->reportLatency(fast, 2000);
    ASSERT_DOUBLE_EQ(1.2, resolver->getLatencySnapshot().lookupLatencyMs(fast));

    resolver->reportLatency(slow, 10000);
    ASSERT_DOUBLE_EQ(10.0, resolver->getLatencySnapshot().lookupLatencyMs(slow));
    ASSERT_DOUBLE_EQ(1.2, resolver->getLatencySnapshot().min_non_failed_ms);

    /// A zero sample and an unknown address are ignored.
    resolver->reportLatency(fast, 0);
    resolver->reportLatency(unknown, 5000);
    ASSERT_DOUBLE_EQ(1.2, resolver->getLatencySnapshot().lookupLatencyMs(fast));
    ASSERT_EQ(0.0, resolver->getLatencySnapshot().lookupLatencyMs(unknown));

    /// Only the three accepted samples are counted; the zero sample and the unknown address are not.
    ASSERT_EQ(reported_before + 3, DB::CurrentThread::getProfileEvents()[ProfileEvents::AddressesLatencyReported]);
}

TEST_F(ResolvePoolTest, ErrorResponsePenalizesLatency)
{
    LatencyAwareSelectionScope scope(true);
    auto resolver = make_resolver();
    resolver->resolve(); /// populate the records

    const Poco::Net::IPAddress failing("127.0.0.1");
    const Poco::Net::IPAddress mid("127.0.0.2");
    const Poco::Net::IPAddress slow("127.0.0.3");
    const Poco::Net::IPAddress unknown("127.0.0.9");

    /// Nothing to penalize without a measurement, and an unknown address is ignored.
    resolver->reportErrorResponse(failing);
    resolver->reportErrorResponse(unknown);
    ASSERT_EQ(0.0, resolver->getLatencySnapshot().lookupLatencyMs(failing));
    ASSERT_EQ(0.0, resolver->getLatencySnapshot().lookupLatencyMs(unknown));

    resolver->reportLatency(failing, 1000);  /// 1 ms
    resolver->reportLatency(mid, 10000);     /// 10 ms
    resolver->reportLatency(slow, 20000);    /// 20 ms
    resolver->resolve(); /// recompute the weights, which refreshes the cached median (10 ms)

    /// The fast address that starts failing: `max(2 * 1, median 10)` = 10 ms, so it no longer ranks first.
    resolver->reportErrorResponse(failing);
    ASSERT_DOUBLE_EQ(10.0, resolver->getLatencySnapshot().lookupLatencyMs(failing));
    ASSERT_DOUBLE_EQ(10.0, resolver->getLatencySnapshot().min_non_failed_ms);

    /// Repeated failures keep growing the EWMA, but it is capped at 4 times the median.
    for (size_t i = 0; i < 10; ++i)
    {
        resolver->reportErrorResponse(failing);
        resolver->resolve();
    }
    const double capped = resolver->getLatencySnapshot().lookupLatencyMs(failing);
    ASSERT_GT(capped, 10.0);
    ASSERT_LE(capped, 4 * 20.0);

    /// An address that is already above the cap is never lowered by a penalty.
    resolver->reportLatency(slow, 1'000'000); /// 1000 ms
    const double slow_before = resolver->getLatencySnapshot().lookupLatencyMs(slow);
    resolver->reportErrorResponse(slow);
    ASSERT_GE(resolver->getLatencySnapshot().lookupLatencyMs(slow), slow_before);

    /// The address recovers through successful samples.
    for (size_t i = 0; i < 50; ++i)
        resolver->reportLatency(failing, 1000);
    ASSERT_LT(resolver->getLatencySnapshot().lookupLatencyMs(failing), 2.0);
}

TEST_F(ResolvePoolTest, ErrorPenaltyKeepsLatencyEwmaBounded)
{
    LatencyAwareSelectionScope scope(true);
    /// Same ceiling as `HostResolver::MAX_LATENCY_MS_EWMA`.
    constexpr double max_latency_ms = 5000.0;

    /// One measured address: the median is that address's own EWMA, so the median-relative cap
    /// rises with every penalty. Errors before the first weight recompute see a median of 0.
    addresses = {"127.0.0.1"};
    auto single = make_resolver();
    single->resolve();
    const Poco::Net::IPAddress only("127.0.0.1");
    single->reportLatency(only, 10000); /// 10 ms
    for (size_t i = 0; i < 40; ++i)
        single->reportErrorResponse(only);
    ASSERT_LE(single->getLatencySnapshot().lookupLatencyMs(only), max_latency_ms);

    for (size_t i = 0; i < 40; ++i)
    {
        single->reportErrorResponse(only);
        single->resolve();
    }
    ASSERT_DOUBLE_EQ(max_latency_ms, single->getLatencySnapshot().lookupLatencyMs(only));

    /// A later success recovers from the ceiling instead of staying at `inf`.
    for (size_t i = 0; i < 50; ++i)
        single->reportLatency(only, 10000);
    ASSERT_LT(single->getLatencySnapshot().lookupLatencyMs(only), 20.0);

    /// A sample above the ceiling is stored as the ceiling.
    single->reportLatency(only, 60'000'000); /// 60 s
    ASSERT_LE(single->getLatencySnapshot().lookupLatencyMs(only), max_latency_ms);

    /// Two addresses, both throttled: the median follows both EWMAs.
    addresses = {"127.0.0.1", "127.0.0.2"};
    auto both = make_resolver();
    both->resolve();
    const Poco::Net::IPAddress first("127.0.0.1");
    const Poco::Net::IPAddress second("127.0.0.2");
    both->reportLatency(first, 10000);
    both->reportLatency(second, 10000);
    for (size_t i = 0; i < 40; ++i)
    {
        both->reportErrorResponse(first);
        both->reportErrorResponse(second);
        both->resolve();
    }
    ASSERT_LE(both->getLatencySnapshot().lookupLatencyMs(first), max_latency_ms);
    ASSERT_LE(both->getLatencySnapshot().lookupLatencyMs(second), max_latency_ms);
}

TEST_F(ResolvePoolTest, FailingAddressLosesNewConnectionsToHealthyOnes)
{
    LatencyAwareSelectionScope scope(true);
    auto resolver = make_resolver(100000);
    resolver->resolve(); /// populate the records

    const Poco::Net::IPAddress failing("127.0.0.1");
    resolver->reportLatency(failing, 1000);
    resolver->reportLatency(Poco::Net::IPAddress("127.0.0.2"), 10000);
    resolver->reportLatency(Poco::Net::IPAddress("127.0.0.3"), 10000);

    /// The failing front-end answers with fast `5xx`: no latency samples, only penalties.
    for (size_t i = 0; i < 5; ++i)
    {
        resolver->reportErrorResponse(failing);
        resolver->resolve();
    }

    std::map<String, size_t> results;
    for (size_t i = 0; i < 10000; ++i)
    {
        auto entry = resolver->resolve();
        ++results[*entry];
    }

    /// Without the penalty the failing address keeps its 1 ms EWMA and gets about 16 times the
    /// weight of each healthy one.
    ASSERT_LT(results["127.0.0.1"], results["127.0.0.2"] + results["127.0.0.3"]);
}

TEST_F(ResolvePoolTest, LatencyAwareSelectionPrefersFastAddress)
{
    LatencyAwareSelectionScope scope(true);
    auto resolver = make_resolver();
    resolver->resolve(); /// populate the records

    resolver->reportLatency(Poco::Net::IPAddress("127.0.0.1"), 1000);
    resolver->reportLatency(Poco::Net::IPAddress("127.0.0.2"), 10000);
    resolver->reportLatency(Poco::Net::IPAddress("127.0.0.3"), 10000);

    std::map<String, size_t> results;
    for (size_t i = 0; i < 3000; ++i)
    {
        auto entry = resolver->resolve();
        ++results[*entry];
    }

    ASSERT_EQ(size_t(3), results.size());
    ASSERT_GT(results["127.0.0.1"], 3 * results["127.0.0.2"]);
    ASSERT_GT(results["127.0.0.1"], 3 * results["127.0.0.3"]);

    /// A slow address keeps a floor of weight, so it is still probed and can recover.
    ASSERT_GT(results["127.0.0.2"], 0);
    ASSERT_GT(results["127.0.0.3"], 0);
}

TEST_F(ResolvePoolTest, LatencyIsIgnoredWhenLatencyAwareSelectionIsOff)
{
    LatencyAwareSelectionScope scope(false);
    auto resolver = make_resolver();
    resolver->resolve(); /// populate the records

    resolver->reportLatency(Poco::Net::IPAddress("127.0.0.1"), 1000);
    resolver->reportLatency(Poco::Net::IPAddress("127.0.0.2"), 100000);
    resolver->reportLatency(Poco::Net::IPAddress("127.0.0.3"), 100000);

    std::map<String, size_t> results;
    for (size_t i = 0; i < 50000; ++i)
    {
        auto entry = resolver->resolve();
        ++results[*entry];
    }

    auto mean = getMean(results);
    auto diff = getMaxDiff(results, mean);

    ASSERT_GT(0.3 * mean, diff);
}

TEST_F(ResolvePoolTest, TogglingLatencyAwareSelectionRecomputesWeights)
{
    LatencyAwareSelectionScope scope(false);
    /// Large history so `resolve_interval` (history / 3) keeps the DNS refresh, which recomputes
    /// the weights, out of the way: only the toggle may trigger a recomputation here.
    auto resolver = make_resolver(100000);
    resolver->resolve(); /// populate the records

    const auto count_picks = [&](size_t n)
    {
        std::map<String, size_t> results;
        for (size_t i = 0; i < n; ++i)
        {
            auto entry = resolver->resolve();
            ++results[*entry];
        }
        return results;
    };

    /// Move every address past the last `usage` threshold of `Record::getWeight`; crossing one
    /// recomputes the weights (`setSuccess`) and would hide a missing recomputation on a toggle flip.
    count_picks(40000);

    resolver->reportLatency(Poco::Net::IPAddress("127.0.0.1"), 1000);
    resolver->reportLatency(Poco::Net::IPAddress("127.0.0.2"), 100000);
    resolver->reportLatency(Poco::Net::IPAddress("127.0.0.3"), 100000);

    /// Turning the setting on after the latencies were reported biases the next picks, although
    /// no new sample marked the weights dirty.
    DB::HostResolver::setLatencyAwareSelection(true);
    {
        auto results = count_picks(3000);
        ASSERT_GT(results["127.0.0.1"], 3 * results["127.0.0.2"]);
    }

    /// Turning it off drops the bias on the next pick, without waiting for a DNS refresh.
    DB::HostResolver::setLatencyAwareSelection(false);
    {
        auto results = count_picks(50000);
        auto mean = getMean(results);
        auto diff = getMaxDiff(results, mean);
        ASSERT_GT(0.3 * mean, diff);
    }
}

TEST_F(ResolvePoolTest, LatencySnapshotFastExitAndLookup)
{
    LatencyAwareSelectionScope scope(true);
    auto resolver = make_resolver();
    resolver->resolve();

    /// Before any measurement, `getLatencySnapshot` takes the atomic fast path and returns empty.
    ASSERT_TRUE(resolver->getLatencySnapshot().empty());

    const Poco::Net::IPAddress fast("127.0.0.1");
    const Poco::Net::IPAddress mid("127.0.0.2");
    const Poco::Net::IPAddress unmeasured("127.0.0.3");
    const Poco::Net::IPAddress unknown("127.0.0.9");

    resolver->reportLatency(mid, 10000);
    resolver->reportLatency(fast, 2000);

    {
        auto snap = resolver->getLatencySnapshot();
        ASSERT_FALSE(snap.empty());
        ASSERT_EQ(2u, snap.entries.size());
        ASSERT_DOUBLE_EQ(2.0, snap.lookupLatencyMs(fast));
        ASSERT_DOUBLE_EQ(10.0, snap.lookupLatencyMs(mid));
        ASSERT_DOUBLE_EQ(0.0, snap.lookupLatencyMs(unmeasured));
        ASSERT_DOUBLE_EQ(0.0, snap.lookupLatencyMs(unknown));
        ASSERT_DOUBLE_EQ(2.0, snap.min_non_failed_ms);
    }

    /// `reset` clears the measured flag so the snapshot is empty again.
    resolver->reset();
    ASSERT_TRUE(resolver->getLatencySnapshot().empty());
}

TEST_F(ResolvePoolTest, ColdHostResolveDoesNotBlockHotResolverLookups)
{
    /// Regression test: latency-aware selection calls `tryGetResolver` on the request hot paths
    /// (`getConnection` and after every successful S3 `GET`/`HEAD`). Creating a resolver for a
    /// cold host runs its initial DNS lookup, so `HostResolversPool::getResolver` must not hold
    /// the global pool lock across that lookup, or one slow DNS query stalls every other host.
    SCOPE_EXIT({
        DB::HostResolversPool::instance().setResolverFactoryForTest({});
        DB::HostResolversPool::instance().dropCache();
    });

    const String hot_host = "hot-endpoint.invalid";
    const String cold_host = "slow-dns-endpoint.invalid";
    const Poco::Net::IPAddress hot_ip("127.0.0.1");
    const Poco::Net::IPAddress cold_ip("127.0.0.2");

    auto hot_resolver = std::make_shared<ResolvePoolMock>(
        hot_host,
        Poco::Timespan(60, 0),
        [hot_ip](const String &) -> std::vector<Poco::Net::IPAddress> { return {hot_ip}; });
    DB::HostResolversPool::instance().injectResolverForTest(hot_host, hot_resolver);

    std::promise<void> dns_entered;
    auto dns_entered_future = dns_entered.get_future();
    std::promise<void> allow_dns_finish;
    auto allow_dns_finish_future = allow_dns_finish.get_future().share();

    DB::HostResolversPool::instance().setResolverFactoryForTest(
        [&](const String & host) -> DB::HostResolver::Ptr
        {
            return std::make_shared<ResolvePoolMock>(
                host,
                Poco::Timespan(60, 0),
                [&, cold_ip](const String &) -> std::vector<Poco::Net::IPAddress>
                {
                    dns_entered.set_value();
                    allow_dns_finish_future.wait();
                    return {cold_ip};
                });
        });

    std::thread cold_resolve_thread([&]
    {
        auto resolver = DB::HostResolversPool::instance().getResolver(cold_host);
        ASSERT_NE(nullptr, resolver);
    });
    SCOPE_EXIT({
        if (cold_resolve_thread.joinable())
            cold_resolve_thread.join();
    });

    ASSERT_EQ(std::future_status::ready, dns_entered_future.wait_for(5s));

    /// While `cold_host` is blocked inside its initial DNS lookup, both `tryGetResolver` and
    /// `getResolver` for `hot_host` (and `tryGetResolver` for an unknown host) must finish
    /// immediately rather than waiting on `allow_dns_finish`.
    auto lookup_done = std::async(std::launch::async, [&]
    {
        EXPECT_EQ(hot_resolver, DB::HostResolversPool::instance().tryGetResolver(hot_host));
        EXPECT_EQ(hot_resolver, DB::HostResolversPool::instance().getResolver(hot_host));
        EXPECT_EQ(nullptr, DB::HostResolversPool::instance().tryGetResolver("unregistered.invalid"));
    });

    const auto status = lookup_done.wait_for(500ms);
    allow_dns_finish.set_value();
    lookup_done.get();
    cold_resolve_thread.join();

    ASSERT_EQ(std::future_status::ready, status);
    ASSERT_NE(nullptr, DB::HostResolversPool::instance().tryGetResolver(cold_host));
}

TEST_F(ResolvePoolTest, LatencyReportDoesNotUnbanAddressDuringFailRefresh)
{
    /// Regression: `setFail` zeroes the failed address's weight with `updateWeightsImpl` and then
    /// releases the lock to refresh DNS. It deliberately does not run the "all addresses banned"
    /// fallback (`updateWeights`) before the refresh, because that would un-ban the address it
    /// just failed even if the refresh discovers a healthy one. A latency report that lands in that
    /// window must not apply the fallback either.
    ///
    /// `update` calls `resolve_function` without the lock, exactly in that window, so reporting
    /// latency from inside `resolve_function` reproduces the interleaving deterministically.
    LatencyAwareSelectionScope scope(true);

    const Poco::Net::IPAddress ip("127.0.0.1");
    const std::vector<Poco::Net::IPAddress> current{ip};
    DB::HostResolver * resolver_raw = nullptr;
    bool report_in_refresh = false;
    std::optional<Int64> banned_during_refresh;

    auto resolve_func = [&](const String &)
    {
        if (report_in_refresh)
        {
            report_in_refresh = false;
            resolver_raw->reportLatency(ip, 5000);
            banned_during_refresh = CurrentMetrics::get(metrics.banned_count);
        }
        return current;
    };

    /// Large history so the ban does not expire and no background refresh fires.
    auto resolver = std::make_shared<ResolvePoolMock>("some_host", Poco::Timespan(10 * 1000 * 1000), resolve_func);
    resolver_raw = resolver.get();

    auto addr = resolver->resolve();
    ASSERT_EQ(*addr, "127.0.0.1");

    report_in_refresh = true;
    addr.setFail();

    ASSERT_TRUE(banned_during_refresh.has_value());
    ASSERT_EQ(1, *banned_during_refresh);
}

TEST_F(ResolvePoolTest, ReportLatencyDoesNotAllocateOrThrowUnderMemoryLimit)
{
#if defined(SANITIZER)
    GTEST_SKIP() << "operator new is not charged to the memory tracker under sanitizers";
#else
    /// Regression test: `PocoHTTPClient` calls `reportLatency` after `receiveResponse` has already
    /// read the HTTP response headers, and `reportLatency` runs under `HostResolver::mutex`.
    /// Previously `reportLatency` called `updateWeightsImpl` on every sample, which allocated a
    /// temporary `std::vector<double>` under `mutex` and threw `MEMORY_LIMIT_EXCEEDED` when the
    /// query/server memory tracker was at its limit - aborting a completed S3 read and doing an
    /// O(R) median + prefix-sum recomputation per request.
    DB::MainThreadStatus::getInstance();
    LatencyAwareSelectionScope scope(true);

    struct ZeroAllocInspector : public DB::HostResolver
    {
        using ResolveFunction = DB::HostResolver::ResolveFunction;
        ZeroAllocInspector(String h, Poco::Timespan history_, ResolveFunction f)
            : DB::HostResolver(std::move(f), std::move(h), history_)
        {}

        const Poco::Net::IPAddress & pickBestZeroAlloc()
        {
            std::lock_guard lock(mutex);
            return selectBest();
        }
    };

    /// Large history so no background `update` runs.
    const Poco::Net::IPAddress fast("127.0.0.1");
    const Poco::Net::IPAddress mid("127.0.0.2");
    const Poco::Net::IPAddress slow("127.0.0.3");
    auto resolver = std::make_shared<ZeroAllocInspector>(
        "zero_alloc_host",
        Poco::Timespan(60, 0),
        [fast, mid, slow](const String &) -> std::vector<Poco::Net::IPAddress> { return {fast, mid, slow}; });

    auto & thread_tracker = DB::CurrentThread::get().memory_tracker;
    const Int64 saved_untracked_limit = DB::CurrentThread::get().untracked_memory_limit;
    const Int64 saved_thread_hard_limit = thread_tracker.getHardLimit();
    const Int64 saved_total_hard_limit = total_memory_tracker.getHardLimit();
    const UInt64 saved_min_alloc_to_throw = CurrentMemoryTracker::getMinAllocationSizeBytesToThrow();

    SCOPE_EXIT_SAFE({
        total_memory_tracker.setHardLimit(saved_total_hard_limit);
        thread_tracker.setHardLimit(saved_thread_hard_limit);
        DB::CurrentThread::get().untracked_memory_limit = saved_untracked_limit;
        CurrentMemoryTracker::setMinAllocationSizeBytesToThrow(saved_min_alloc_to_throw);
    });

    /// Touch `thread_local_rng` via a warmup `resolve` before arming the memory limit, because
    /// C++ `thread_local` initialization (`randomSeed`) runs on first ODR-use in the thread.
    resolver->resolve().setUnused();

    CurrentMemoryTracker::setMinAllocationSizeBytesToThrow(1);
    DB::CurrentThread::get().untracked_memory_limit = 0;
    DB::CurrentThread::flushUntrackedMemory();
    total_memory_tracker.resetCounters();
    thread_tracker.resetCounters();
    total_memory_tracker.setHardLimit(1);
    thread_tracker.setHardLimit(1);

    /// Under a 1-byte hard limit, any heap allocation throws `MEMORY_LIMIT_EXCEEDED`. Both
    /// `reportLatency` and the lazy weight recomputation inside `selectBest` -> `updateWeightsImpl`
    /// must succeed with zero allocations (`Entry` construction is excluded because `Poco::Net::IPAddress`
    /// allocates its `IPv4AddressImpl` on copy).
    bool threw = false;
    try
    {
        resolver->reportLatency(fast, 1'000);
        resolver->reportLatency(mid, 20'000);
        resolver->reportLatency(slow, 20'000);
        const auto & picked = resolver->pickBestZeroAlloc();
        (void)picked;
    }
    catch (...)
    {
        threw = true;
    }

    total_memory_tracker.setHardLimit(saved_total_hard_limit);
    thread_tracker.setHardLimit(saved_thread_hard_limit);
    DB::CurrentThread::get().untracked_memory_limit = saved_untracked_limit;
    CurrentMemoryTracker::setMinAllocationSizeBytesToThrow(saved_min_alloc_to_throw);

    ASSERT_FALSE(threw) << "reportLatency / selectBest allocated memory under hard limit";

    /// Verify that the deferred weight recomputation actually took effect and biased `selectBest`
    /// toward `fast` (`1 ms` vs median `20 ms`).
    size_t fast_picks = 0;
    constexpr size_t trials = 2000;
    for (size_t i = 0; i < trials; ++i)
    {
        auto entry = resolver->resolve();
        if (*entry == "127.0.0.1")
            ++fast_picks;
        entry.setUnused();
    }
    ASSERT_GT(fast_picks, trials * 8 / 10);
#endif
}

TEST_F(ResolvePoolTest, LatencySnapshotHoldsOnlyItsEntryBuffer)
{
#if defined(SANITIZER)
    GTEST_SKIP() << "operator new is not charged to the memory tracker under sanitizers";
#else
    /// Regression test: `getLatencySnapshot` runs on every borrow, under the resolver mutex shared
    /// with `reportLatency`. Storing `Poco::Net::IPAddress` copies in the snapshot cost one extra
    /// heap allocation per address (the implementation object), so a snapshot of `R` addresses made
    /// `1 + R` allocations under the mutex. The snapshot must hold nothing but its entry buffer.
    DB::MainThreadStatus::getInstance();
    LatencyAwareSelectionScope scope(true);

    auto & thread_tracker = DB::CurrentThread::get().memory_tracker;
    const Int64 saved_untracked_limit = DB::CurrentThread::get().untracked_memory_limit;
    SCOPE_EXIT_SAFE({ DB::CurrentThread::get().untracked_memory_limit = saved_untracked_limit; });

    /// Large history so no background `update` runs.
    auto resolver = make_resolver(100000);
    resolver->resolve().setUnused();
    resolver->reportLatency(Poco::Net::IPAddress("127.0.0.1"), 1000);
    resolver->reportLatency(Poco::Net::IPAddress("127.0.0.2"), 2000);
    resolver->reportLatency(Poco::Net::IPAddress("127.0.0.3"), 3000);

    /// Account every allocation precisely instead of batching it in the per-thread untracked counter.
    DB::CurrentThread::get().untracked_memory_limit = 0;
    DB::CurrentThread::flushUntrackedMemory();

    const Int64 before = thread_tracker.get();
    auto snapshot = resolver->getLatencySnapshot();
    const Int64 held = thread_tracker.get() - before;

    ASSERT_EQ(size_t(3), snapshot.entries.size());
    using Entry = decltype(snapshot.entries)::value_type;
    ASSERT_EQ(static_cast<Int64>(snapshot.entries.capacity() * sizeof(Entry)), held);
#endif
}

TEST_F(ResolvePoolTest, DestroyingResolverReleasesItsStateUnderTheTotalTracker)
{
#if defined(SANITIZER)
    GTEST_SKIP() << "operator new is not charged to the memory tracker under sanitizers";
#else
    /// Regression test: the `records` and `measured_latencies_scratch` buffers and the
    /// `IPAddress` implementations of every record are allocated by `update` under
    /// `total_memory_tracker` (the resolver is global, not charged to a query), but the thread that
    /// drops the last reference runs the destructor under its own query tracker. Freeing them there
    /// credited the query with bytes it was never charged for.
    DB::MainThreadStatus::getInstance();

    constexpr size_t address_count = 200;
    std::vector<Poco::Net::IPAddress> resolved;
    resolved.reserve(address_count);
    for (size_t i = 0; i < address_count; ++i)
        resolved.emplace_back("10.0." + std::to_string(i / 250) + "." + std::to_string(i % 250 + 1));

    /// Large history so no background `update` runs.
    auto resolver = std::make_shared<ResolvePoolMock>(
        "tracker-symmetry-host",
        Poco::Timespan(60 * 1000 * 1000),
        [&resolved](const String &) -> std::vector<Poco::Net::IPAddress> { return resolved; });

    /// Interpose a "query" tracker between the thread tracker and `total_memory_tracker`.
    auto * thread_tracker = DB::CurrentThread::getMemoryTracker();
    MemoryTracker query_tracker(&total_memory_tracker, VariableContext::Process);
    auto * prev_parent = thread_tracker->getParent();
    const Int64 saved_untracked_limit = DB::CurrentThread::get().untracked_memory_limit;
    SCOPE_EXIT_SAFE({
        DB::CurrentThread::flushUntrackedMemory();
        thread_tracker->setParent(prev_parent);
        DB::CurrentThread::get().untracked_memory_limit = saved_untracked_limit;
    });
    DB::CurrentThread::get().untracked_memory_limit = 0;
    DB::CurrentThread::flushUntrackedMemory();
    thread_tracker->setParent(&query_tracker);

    /// A tracker's amount is clamped at zero, so charge the "query" first to make an over-release
    /// visible. This buffer is allocated and released while the query tracker is the parent.
    auto pre_charge = std::make_unique<char[]>(1 << 20);
    asm volatile("" : : "r"(pre_charge.get()) : "memory"); /// Keep the compiler from eliding the allocation.
    DB::CurrentThread::flushUntrackedMemory();

    const Int64 before = query_tracker.get();
    resolver.reset();
    DB::CurrentThread::flushUntrackedMemory();
    const Int64 delta = query_tracker.get() - before;

    pre_charge.reset();
    DB::CurrentThread::flushUntrackedMemory();
    thread_tracker->setParent(prev_parent);

    /// The resolver object and its control block were allocated before the "query" existed, so a
    /// few hundred bytes of slack are expected; the 200 records and their addresses are tens of KiB.
    ASSERT_GE(delta, -1024) << "resolver state freed against the query tracker";
#endif
}

TEST_F(ResolvePoolTest, FailedUpdateLeavesMetricsAndStateUnchanged)
{
#if defined(SANITIZER)
    GTEST_SKIP() << "operator new is not charged to the memory tracker under sanitizers";
#else
    /// Regression test: `updateImpl` used to change the address metrics (and `last_resolve_time`)
    /// while merging, and only then do the allocation that can still throw (the scratch buffer
    /// reserve). A failure there left `records` unchanged but the metrics already moved, so the next
    /// update counted the same expired addresses again.
    ///
    /// Fault injection sweep: allow `extra` more bytes than currently used, widening the budget one
    /// byte at a time, so that every allocation of `updateImpl` fails once. Each failed attempt must
    /// leave everything unchanged, and the attempt without a failure must apply the whole update.
    DB::MainThreadStatus::getInstance();

    struct UpdateInspector : public DB::HostResolver
    {
        using ResolveFunction = DB::HostResolver::ResolveFunction;
        UpdateInspector(String h, Poco::Timespan history_, ResolveFunction f)
            : DB::HostResolver(std::move(f), std::move(h), history_)
        {}

        /// Runs `updateImpl` under the lock, like `update` does after the DNS lookup.
        void applyUpdate(Poco::Timestamp now, std::vector<Poco::Net::IPAddress> next_gen)
        {
            std::lock_guard lock(mutex);
            updateImpl(now, next_gen);
        }

        size_t recordCount()
        {
            std::lock_guard lock(mutex);
            return records.size();
        }

        Poco::Timestamp lastResolveTime()
        {
            std::lock_guard lock(mutex);
            return last_resolve_time;
        }
    };

    auto resolver = std::make_shared<UpdateInspector>(
        "failed-update-host",
        Poco::Timespan(1, 0),
        [](const String &) -> std::vector<Poco::Net::IPAddress> { return {Poco::Net::IPAddress("10.0.0.1")}; });
    ASSERT_EQ(size_t(1), resolver->recordCount());

    /// The only known address expires (it is older than `history` at `future`), three others are discovered.
    Poco::Timestamp now;
    const Poco::Timestamp future = now + 10 * Poco::Timestamp::resolution();
    const std::vector<Poco::Net::IPAddress> next_gen{
        Poco::Net::IPAddress("10.1.0.1"), Poco::Net::IPAddress("10.1.0.2"), Poco::Net::IPAddress("10.1.0.3")};

    auto & thread_tracker = DB::CurrentThread::get().memory_tracker;
    const Int64 saved_untracked_limit = DB::CurrentThread::get().untracked_memory_limit;
    const Int64 saved_thread_hard_limit = thread_tracker.getHardLimit();
    const UInt64 saved_min_alloc_to_throw = CurrentMemoryTracker::getMinAllocationSizeBytesToThrow();
    SCOPE_EXIT_SAFE({
        thread_tracker.setHardLimit(saved_thread_hard_limit);
        DB::CurrentThread::get().untracked_memory_limit = saved_untracked_limit;
        CurrentMemoryTracker::setMinAllocationSizeBytesToThrow(saved_min_alloc_to_throw);
    });
    CurrentMemoryTracker::setMinAllocationSizeBytesToThrow(1);
    DB::CurrentThread::get().untracked_memory_limit = 0;
    DB::CurrentThread::flushUntrackedMemory();

    const Int64 active_before = CurrentMetrics::get(metrics.active_count);
    const Int64 banned_before = CurrentMetrics::get(metrics.banned_count);
    const UInt64 expired_before = DB::CurrentThread::getProfileEvents()[metrics.expired];
    const UInt64 discovered_before = DB::CurrentThread::getProfileEvents()[metrics.discovered];
    const Poco::Timestamp last_resolve_before = resolver->lastResolveTime();

    size_t failed_attempts = 0;
    bool applied = false;
    for (Int64 extra = 1; extra < (1 << 16) && !applied; ++extra)
    {
        thread_tracker.setHardLimit(thread_tracker.get() + extra);
        bool failed = false;
        try
        {
            resolver->applyUpdate(future, next_gen);
        }
        catch (const DB::Exception &)
        {
            failed = true;
        }
        thread_tracker.setHardLimit(saved_thread_hard_limit);

        if (!failed)
        {
            applied = true;
            break;
        }

        ++failed_attempts;
        ASSERT_EQ(size_t(1), resolver->recordCount()) << "extra=" << extra;
        ASSERT_EQ(active_before, CurrentMetrics::get(metrics.active_count)) << "extra=" << extra;
        ASSERT_EQ(banned_before, CurrentMetrics::get(metrics.banned_count)) << "extra=" << extra;
        ASSERT_EQ(expired_before, DB::CurrentThread::getProfileEvents()[metrics.expired]) << "extra=" << extra;
        ASSERT_EQ(discovered_before, DB::CurrentThread::getProfileEvents()[metrics.discovered]) << "extra=" << extra;
        ASSERT_EQ(last_resolve_before, resolver->lastResolveTime()) << "extra=" << extra;
    }

    ASSERT_TRUE(applied);
    ASSERT_GT(failed_attempts, size_t(0)) << "the sweep never injected a failure";

    ASSERT_EQ(size_t(3), resolver->recordCount());
    ASSERT_EQ(active_before + 2, CurrentMetrics::get(metrics.active_count));
    ASSERT_EQ(expired_before + 1, DB::CurrentThread::getProfileEvents()[metrics.expired]);
    ASSERT_EQ(discovered_before + 3, DB::CurrentThread::getProfileEvents()[metrics.discovered]);
#endif
}

TEST_F(ResolvePoolTest, ConcurrentGetResolverForColdHostRunsDnsOnce)
{
    /// Regression test: `getResolver` creates the resolver (and runs its initial DNS lookup)
    /// outside the pool lock. Two threads racing on the same cold host each used to run their own
    /// lookup and build their own resolver, and the loser was discarded after counting its
    /// addresses in `AddressesDiscovered`. The second thread must wait for the first one instead,
    /// while other hosts stay unaffected (see `ColdHostResolveDoesNotBlockHotResolverLookups`).
    const String host = "single-flight-endpoint.invalid";

    std::atomic<size_t> factory_calls{0};
    std::promise<void> first_entered;
    auto first_entered_future = first_entered.get_future();
    std::promise<void> allow_finish;
    auto allow_finish_future = allow_finish.get_future().share();
    bool released = false;

    /// Declared before the guard below: on a failed assertion the guard must release the blocked
    /// lookups before the futures are destroyed (their destructors wait for the threads).
    std::future<DB::HostResolver::Ptr> first;
    std::future<DB::HostResolver::Ptr> second;

    SCOPE_EXIT({
        if (!released)
            allow_finish.set_value();
        DB::HostResolversPool::instance().setResolverFactoryForTest({});
        DB::HostResolversPool::instance().dropCache();
    });

    DB::HostResolversPool::instance().setResolverFactoryForTest(
        [&](const String & host_to_create) -> DB::HostResolver::Ptr
        {
            if (factory_calls.fetch_add(1) == 0)
                first_entered.set_value();
            allow_finish_future.wait();
            return std::make_shared<ResolvePoolMock>(
                host_to_create,
                Poco::Timespan(60, 0),
                [](const String &) -> std::vector<Poco::Net::IPAddress> { return {Poco::Net::IPAddress("127.0.0.1")}; });
        });

    first = std::async(std::launch::async, [&] { return DB::HostResolversPool::instance().getResolver(host); });
    ASSERT_EQ(std::future_status::ready, first_entered_future.wait_for(5s));

    second = std::async(std::launch::async, [&] { return DB::HostResolversPool::instance().getResolver(host); });

    /// The second thread has every chance to start its own lookup while the first one is blocked
    /// inside the factory. It must not: it has to wait for the first one to finish.
    ASSERT_EQ(std::future_status::timeout, second.wait_for(300ms));
    ASSERT_EQ(size_t(1), factory_calls.load());

    allow_finish.set_value();
    released = true;

    auto first_resolver = first.get();
    auto second_resolver = second.get();
    ASSERT_NE(nullptr, first_resolver);
    ASSERT_EQ(first_resolver, second_resolver);
    ASSERT_EQ(size_t(1), factory_calls.load());
}

TEST_F(ResolvePoolTest, ConcurrentGetResolverForColdHostSharesFailedLookup)
{
    /// Regression test: when the initial lookup of a cold host fails, the threads waiting for it
    /// must get that failure instead of each running their own (slow) lookup one after another,
    /// and the failed attempt must not block or leak into the next one.
    const String host = "single-flight-failing-endpoint.invalid";

    std::atomic<size_t> factory_calls{0};
    std::promise<void> first_entered;
    auto first_entered_future = first_entered.get_future();
    std::promise<void> allow_finish;
    auto allow_finish_future = allow_finish.get_future().share();
    bool released = false;

    /// Declared before the guard below: on a failed assertion the guard must release the blocked
    /// lookup before the futures are destroyed (their destructors wait for the threads).
    std::future<String> first;
    std::future<String> second;
    std::future<String> third;

    SCOPE_EXIT({
        if (!released)
            allow_finish.set_value();
        DB::HostResolversPool::instance().setResolverFactoryForTest({});
        DB::HostResolversPool::instance().dropCache();
    });

    DB::HostResolversPool::instance().setResolverFactoryForTest(
        [&](const String & host_to_create) -> DB::HostResolver::Ptr
        {
            if (factory_calls.fetch_add(1) == 0)
            {
                first_entered.set_value();
                allow_finish_future.wait();
                throw DB::NetException(DB::ErrorCodes::DNS_ERROR, "no endpoints resolved for host {}", host_to_create);
            }
            return std::make_shared<ResolvePoolMock>(
                host_to_create,
                Poco::Timespan(60, 0),
                [](const String &) -> std::vector<Poco::Net::IPAddress> { return {Poco::Net::IPAddress("127.0.0.1")}; });
        });

    /// Each caller catches `DB::NetException &` and appends its own context via `addMessage`, just
    /// like `ReadBufferFromS3` and `copyS3File` do. Every caller (the leader and each waiter) must
    /// receive its own exception object so one caller's `addMessage` cannot leak into or race with
    /// another's.
    auto call_and_annotate = [&](const String & caller_tag) -> String
    {
        try
        {
            [[maybe_unused]] auto resolver = DB::HostResolversPool::instance().getResolver(host);
            return "DID_NOT_THROW";
        }
        catch (DB::NetException & e)
        {
            String before = e.message();
            e.addMessage(caller_tag);
            return before;
        }
    };

    first = std::async(std::launch::async, [&] { return call_and_annotate("context=leader"); });
    ASSERT_EQ(std::future_status::ready, first_entered_future.wait_for(5s));

    second = std::async(std::launch::async, [&] { return call_and_annotate("context=waiter1"); });
    third = std::async(std::launch::async, [&] { return call_and_annotate("context=waiter2"); });
    ASSERT_EQ(std::future_status::timeout, second.wait_for(300ms));
    ASSERT_EQ(std::future_status::timeout, third.wait_for(50ms));

    allow_finish.set_value();
    released = true;

    const String expected_message = "no endpoints resolved for host " + host;
    EXPECT_EQ(expected_message, first.get());
    EXPECT_EQ(expected_message, second.get());
    EXPECT_EQ(expected_message, third.get());
    ASSERT_EQ(size_t(1), factory_calls.load());

    /// The failed attempt left nothing behind: the next call runs its own lookup and succeeds.
    auto resolver = DB::HostResolversPool::instance().getResolver(host);
    ASSERT_NE(nullptr, resolver);
    ASSERT_EQ(size_t(2), factory_calls.load());
    ASSERT_EQ(resolver, DB::HostResolversPool::instance().tryGetResolver(host));
}

TEST_F(ResolvePoolTest, LeaderQueryMemoryLimitDoesNotFailGetResolverOrWaiter)
{
#if defined(SANITIZER)
    GTEST_SKIP() << "operator new is not charged to the memory tracker under sanitizers";
#else
    /// Regression test: `HostResolversPool` is global, so the `PendingResolver` slot, the
    /// `HostResolver` object, and the map nodes allocated during a cold-host `getResolver` belong
    /// to `total_memory_tracker`, not to the query whose thread happened to arrive first (and must
    /// be released under `total_memory_tracker` in `dropCache` as well). Charging them to the
    /// leader's query tracker both made a query at its memory limit fail `getResolver` and
    /// published that query-specific `MEMORY_LIMIT_EXCEEDED` to unrelated waiting queries.
    DB::MainThreadStatus::getInstance();

    /// Long host name so `String` heap-allocates (exceeds SSO) when emplaced into the pool maps.
    const String host = "cold-host-with-long-name-exceeding-sso-for-tracker-test.invalid";

    std::promise<void> leader_entered;
    auto leader_entered_future = leader_entered.get_future();
    std::promise<void> allow_finish;
    auto allow_finish_future = allow_finish.get_future().share();
    bool released = false;

    std::future<DB::HostResolver::Ptr> waiter;

    const UInt64 saved_min_alloc_to_throw = CurrentMemoryTracker::getMinAllocationSizeBytesToThrow();
    SCOPE_EXIT_SAFE({
        if (!released)
            allow_finish.set_value();
        CurrentMemoryTracker::setMinAllocationSizeBytesToThrow(saved_min_alloc_to_throw);
        DB::HostResolversPool::instance().setResolverFactoryForTest({});
        DB::HostResolversPool::instance().dropCache();
    });

    DB::HostResolversPool::instance().setResolverFactoryForTest(
        [&](const String & host_to_create) -> DB::HostResolver::Ptr
        {
            /// Allocate a dummy buffer first so the leader enters the factory even if `PendingResolver`
            /// was already switched to `total_memory_tracker`, allowing the waiter to attach before any
            /// failure inside the factory could throw (and publish `MEMORY_LIMIT_EXCEEDED` to the waiter).
            leader_entered.set_value();
            allow_finish_future.wait();
            /// Matches `HostResolver::create`: the resolver object itself is allocated here, while
            /// `HostResolver::update` inside the constructor switches to `total_memory_tracker`.
            return std::make_shared<ResolvePoolMock>(
                host_to_create,
                Poco::Timespan(60, 0),
                [](const String &) -> std::vector<Poco::Net::IPAddress> { return {Poco::Net::IPAddress("127.0.0.1")}; });
        });

    CurrentMemoryTracker::setMinAllocationSizeBytesToThrow(1);

    /// Run the leader on a worker thread with its own `ThreadStatus` whose query tracker has a
    /// 1-byte hard limit, and start an unconstrained waiter on another thread while the leader is
    /// in flight. Neither caller may fail with the leader's query memory limit.
    std::future<DB::HostResolver::Ptr> leader = std::async(
        std::launch::async,
        [&]() -> DB::HostResolver::Ptr
        {
            DB::ThreadStatus thread_status;
            MemoryTracker query_tracker(&total_memory_tracker, VariableContext::Process);
            query_tracker.setHardLimit(1);

            auto * thread_tracker = DB::CurrentThread::getMemoryTracker();
            auto * prev_parent = thread_tracker->getParent();
            DB::CurrentThread::get().untracked_memory_limit = 0;
            DB::CurrentThread::flushUntrackedMemory();
            thread_tracker->setParent(&query_tracker);
            SCOPE_EXIT_SAFE({
                DB::CurrentThread::flushUntrackedMemory();
                thread_tracker->setParent(prev_parent);
            });

            return DB::HostResolversPool::instance().getResolver(host);
        });

    /// Either the leader already threw before reaching the factory (unfixed code fails on
    /// `PendingResolver` allocation), or it entered the factory and is waiting for `allow_finish`.
    if (leader_entered_future.wait_for(500ms) == std::future_status::ready)
    {
        waiter = std::async(
            std::launch::async,
            [&]() -> DB::HostResolver::Ptr
            {
                DB::ThreadStatus waiter_status;
                return DB::HostResolversPool::instance().getResolver(host);
            });
        ASSERT_EQ(std::future_status::timeout, waiter.wait_for(200ms));
    }

    allow_finish.set_value();
    released = true;

    DB::HostResolver::Ptr leader_resolver = leader.get();
    ASSERT_NE(nullptr, leader_resolver);
    if (waiter.valid())
        ASSERT_EQ(leader_resolver, waiter.get());

    /// Dropping the cache while another query's tracker is active must also release the cached
    /// resolver and map node under `total_memory_tracker`, not credit the caller's query tracker.
    leader_resolver.reset();
    auto * main_thread_tracker = DB::CurrentThread::getMemoryTracker();
    MemoryTracker drop_query_tracker(&total_memory_tracker, VariableContext::Process);
    auto * prev_parent = main_thread_tracker->getParent();
    const Int64 saved_untracked_limit = DB::CurrentThread::get().untracked_memory_limit;
    SCOPE_EXIT_SAFE({
        DB::CurrentThread::flushUntrackedMemory();
        main_thread_tracker->setParent(prev_parent);
        DB::CurrentThread::get().untracked_memory_limit = saved_untracked_limit;
    });
    DB::CurrentThread::get().untracked_memory_limit = 0;
    DB::CurrentThread::flushUntrackedMemory();
    main_thread_tracker->setParent(&drop_query_tracker);

    auto pre_charge = std::make_unique<char[]>(1 << 16);
    asm volatile("" : : "r"(pre_charge.get()) : "memory");
    DB::CurrentThread::flushUntrackedMemory();

    const Int64 before_drop = drop_query_tracker.get();
    DB::HostResolversPool::instance().dropCache();
    DB::CurrentThread::flushUntrackedMemory();
    const Int64 drop_delta = drop_query_tracker.get() - before_drop;

    pre_charge.reset();
    DB::CurrentThread::flushUntrackedMemory();
    main_thread_tracker->setParent(prev_parent);

    ASSERT_EQ(Int64(0), drop_delta) << "dropCache credited the caller's query tracker";
#endif
}

TEST_F(ResolvePoolTest, DropCacheDuringColdHostLookupDoesNotCacheTheStaleResult)
{
    /// Regression test: `getResolver` runs the lookup outside the pool lock, so `dropCache` can run
    /// while it is in flight. The result of a lookup that started before the drop must not be
    /// published into the cache afterwards, and callers arriving after the drop must not join the
    /// pre-drop lookup: they start their own.
    const String host = "drop-cache-in-flight-endpoint.invalid";

    std::atomic<size_t> factory_calls{0};
    std::promise<void> first_entered;
    auto first_entered_future = first_entered.get_future();
    std::promise<void> allow_finish;
    auto allow_finish_future = allow_finish.get_future().share();
    bool released = false;

    std::future<DB::HostResolver::Ptr> first;
    std::future<DB::HostResolver::Ptr> second;

    SCOPE_EXIT({
        if (!released)
            allow_finish.set_value();
        DB::HostResolversPool::instance().setResolverFactoryForTest({});
        DB::HostResolversPool::instance().dropCache();
    });

    DB::HostResolversPool::instance().setResolverFactoryForTest(
        [&](const String & host_to_create) -> DB::HostResolver::Ptr
        {
            /// Only the first (pre-drop) lookup blocks.
            if (factory_calls.fetch_add(1) == 0)
            {
                first_entered.set_value();
                allow_finish_future.wait();
            }
            return std::make_shared<ResolvePoolMock>(
                host_to_create,
                Poco::Timespan(60, 0),
                [](const String &) -> std::vector<Poco::Net::IPAddress> { return {Poco::Net::IPAddress("127.0.0.1")}; });
        });

    first = std::async(std::launch::async, [&] { return DB::HostResolversPool::instance().getResolver(host); });
    ASSERT_EQ(std::future_status::ready, first_entered_future.wait_for(5s));

    DB::HostResolversPool::instance().dropCache();

    /// A caller after the drop starts its own lookup instead of joining the pre-drop one.
    second = std::async(std::launch::async, [&] { return DB::HostResolversPool::instance().getResolver(host); });
    ASSERT_EQ(std::future_status::ready, second.wait_for(5s));
    auto post_drop_resolver = second.get();
    ASSERT_NE(nullptr, post_drop_resolver);
    ASSERT_EQ(size_t(2), factory_calls.load());
    ASSERT_EQ(post_drop_resolver, DB::HostResolversPool::instance().tryGetResolver(host));

    allow_finish.set_value();
    released = true;

    /// The pre-drop lookup still answers its own caller, but it must not replace the cached entry.
    auto pre_drop_resolver = first.get();
    ASSERT_NE(nullptr, pre_drop_resolver);
    ASSERT_NE(pre_drop_resolver, post_drop_resolver);
    ASSERT_EQ(post_drop_resolver, DB::HostResolversPool::instance().tryGetResolver(host));
}
