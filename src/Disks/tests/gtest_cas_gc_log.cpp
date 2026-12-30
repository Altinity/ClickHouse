#include <gtest/gtest.h>
#include <numeric>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequestMetrics.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcScheduler.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcPhaseTimer.h>
#include <Disks/tests/cas_test_helpers.h>
#include <Disks/tests/cas_killable_query.h>

#include <Common/Exception.h>
#include <Common/ProfileEvents.h>
#include <Common/CurrentThread.h>
#include <Common/ThreadStatus.h>
#include <Common/tests/gtest_global_context.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasEtag.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasBlobIntentFormat.h>
#include <base/scope_guard.h>
#include <Interpreters/ContentAddressedGarbageCollectionLog.h>
#include <Poco/Exception.h>
#include <magic_enum.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <regex>
#include <span>
#include <condition_variable>
#include <map>
#include <mutex>
#include <functional>
#include <optional>
#include <set>
#include <thread>
#include <string>
#include <vector>

/// Unit coverage for the CA GC scheduler's logging sink (the source of
/// `system.cas_gc_log`). The scheduler emits a Start + Finish
/// `GcRoundLogRecord` per round through the injected `GcRoundLogger`; here we capture the records in
/// a vector and assert their shape over a real (in-memory) Pool driven through a dropped-then-
/// collectable object — the same Pool/Backend fixture the dangle reclaim test uses.
///
/// NOTE on ProfileEvents: a round run on the bare gtest thread, which has no `ThreadStatus`, has empty
/// `profile_events`. The tests that assert them run the round on a thread with a `ThreadStatus`.

namespace ProfileEvents
{
    extern const Event S3GetObject;
    extern const Event S3HeadObject;
    extern const Event S3ListObjects;
}

namespace DB::ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int CORRUPTED_DATA;
    extern const int NETWORK_ERROR;
    extern const int ABORTED;
    extern const int QUERY_WAS_CANCELLED;
}

using namespace DB::Cas;
using DB::Cas::tests::idOf;
using DB::Cas::tests::u128Of;
using Rec = DB::Cas::GcRoundLogRecord;

namespace
{

/// Publish one part `ref` with a single content blob whose payload is `payload`. Returns the manifest id.
ManifestId publishPart(const PoolPtr & s, const String & ns, const String & ref, const String & payload)
{
    const RootNamespace nsr{ns};
    PartWriteInfo info;
    info.intended_ref = ns + "/" + ref;
    auto build = s->beginPartWrite(info);

    ManifestEntry e;
    e.path = "data.bin";
    e.placement = EntryPlacement::Blob;
    e.ref = DB::Cas::BlobRef{DB::Cas::BlobHashAlgo::CityHash128, DB::Cas::BlobDigest::fromU128(u128Of(payload))};

    e.blob_size = payload.size();

    const ManifestId id = build->stageManifest({e});
    build->precommitAdd(nsr, ref, id);
    build->putBlob(idOf(payload), BlobSource::fromString(payload));
    build->promote(nsr, ref, build->buildId(), id);
    return id;
}

}

namespace
{
/// One round emits a Start, then one Phase row per GC phase it reached, then a Finish. Tests that care
/// only about the round-outcome rows filter the phase rows out through this.
std::vector<Rec> roundRowsOnly(const std::vector<Rec> & rows)
{
    std::vector<Rec> out;
    for (const Rec & r : rows)
        if (r.event_type != Rec::EventType::PhaseFinish)
            out.push_back(r);
    return out;
}

/// `status` of a row as its stored name, so a mismatch prints the name.
String statusOf(const Rec & r)
{
    return String(magic_enum::enum_name(r.status));
}
}

/// The happy path: a marking round (blobs_newly_condemned > 0). Each `runOneRoundNow` must emit exactly one
/// RoundStart, then its phase rows, then one RoundFinish, with `disk_name`/`gc_id` set.
///
/// It drives the PRODUCTION scheduler, so it covers both halves of the pipeline: a MARKING round
/// (candidates condemned, nothing deleted) and, some rounds later once the mount's ack floor graduates
/// them, a DELETING round whose Finish carries the count through. The ordering is asserted, because a
/// deletion reported before its marking would mean the row is not describing the round it names.
TEST(CASGCLog, EmitsStartFinishWithCounts)
{
    auto backend = std::make_shared<InMemoryBackend>();
    /// gc_fold_max_defer_rounds=0: this test drives up to 16 consecutive rounds through the scheduler
    /// (no direct Gc handle to override per-instance) expecting each to fold; force fold-every-round
    /// (Phase-4 Lever A would otherwise defer once the pool quiesces, stalling the mark-then-delete
    /// pipeline within the round budget).
    auto store = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
    const RootNamespace ns{"srv1/tbl"};

    /// Publish a part, then drop it so its blob/tree become collectable.
    publishPart(store, ns.string(), "all_0_0_0", "hello-cas-gc-log");
    store->dropRef(ns, "all_0_0_0");
    /// Advance the durable watermark floor past the build's seq so the build-watermark guard no
    /// longer spares the now-dropped objects (the background renewer is off in this test).
    store->renewWatermarkOnce();

    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, std::chrono::seconds(1), "test::gc", "ca",
        [&](const Rec & r) { rows.push_back(r); });

    /// Drive rounds until we observe both a marking round and a deletion round. Under the ack-floor
    /// pipeline a candidate is marked (condemned) in one round and physically deleted a few rounds later,
    /// once the mount's ack floor graduates it — so advance the store's own mount ack after each round
    /// (renewWatermarkOnce runs the beat) and give the pipeline a generous round budget. Each
    /// runOneRoundNow call appends a Start, the round's phase rows, and a Finish.
    bool saw_marked = false;
    bool saw_deleted = false;
    size_t marking_finish_idx = 0;
    size_t deleting_finish_idx = 0;
    uint64_t total_deleted = 0;
    constexpr size_t max_rounds = 16;
    for (size_t round = 0; round < max_rounds; ++round)
    {
        const size_t before = rows.size();
        sched.runOneRoundNow(Rec::Trigger::Manual);
        store->renewWatermarkOnce();

        /// Each call emits exactly one Start (first) and one Finish (last), with the round's phase rows
        /// in between.
        ASSERT_GE(rows.size(), before + 2u) << "each round must emit at least a Start and a Finish";
        ASSERT_EQ(rows[before].event_type, Rec::EventType::RoundStart);
        ASSERT_EQ(rows.back().event_type, Rec::EventType::RoundFinish);
        for (size_t i = before + 1; i + 1 < rows.size(); ++i)
            ASSERT_EQ(rows[i].event_type, Rec::EventType::PhaseFinish)
                << "only Phase rows may sit between a round's Start and Finish";

        const size_t finish_idx = rows.size() - 1;
        const Rec & fin = rows[finish_idx];
        if (!saw_marked && fin.blobs_newly_condemned > 0)
        {
            saw_marked = true;
            marking_finish_idx = finish_idx;
        }
        if (!saw_deleted && fin.blobs_deleted > 0)
        {
            saw_deleted = true;
            deleting_finish_idx = finish_idx;
        }
        total_deleted += fin.blobs_deleted;
    }

    ASSERT_TRUE(saw_marked) << "expected a round that marked at least one candidate";
    EXPECT_GT(rows[marking_finish_idx].blobs_newly_condemned, 0u);
    ASSERT_TRUE(saw_deleted) << "expected a round that physically deleted at least one object";
    EXPECT_GE(deleting_finish_idx, marking_finish_idx)
        << "an object cannot be reported deleted before the round that condemned it";
    EXPECT_GT(total_deleted, 0u)
        << "the deleted count must reach the Finish row, not stop inside the round";

    /// Identity + timing fields are set on every record.
    for (const Rec & r : rows)
    {
        EXPECT_EQ(r.disk_name, "ca");
        EXPECT_FALSE(r.gc_id.empty());
        EXPECT_EQ(r.trigger, Rec::Trigger::Manual);
    }
    /// The round rows alternate RoundStart, RoundFinish once the phase rows are filtered out. A start row
    /// reads `Ok`; so does the finish of a round that folded, and it says the attempt committed.
    const std::vector<Rec> round_rows = roundRowsOnly(rows);
    ASSERT_EQ(round_rows.size() % 2, 0u);
    for (size_t i = 0; i < round_rows.size(); ++i)
    {
        EXPECT_EQ(round_rows[i].event_type,
                  i % 2 == 0 ? Rec::EventType::RoundStart : Rec::EventType::RoundFinish);
        EXPECT_EQ(statusOf(round_rows[i]), "Ok") << i;
    }
    for (size_t i = 1; i < round_rows.size(); i += 2)
    {
        EXPECT_TRUE(round_rows[i].gc_generation.has_value()) << i;
        EXPECT_GT(round_rows[i].gc_round_number, 0u) << i;
        EXPECT_GT(round_rows[i].duration_microseconds, 0u) << i;
    }
    for (size_t i = 0; i < round_rows.size(); i += 2)
        EXPECT_FALSE(round_rows[i].gc_generation.has_value()) << i;
    const std::vector<Rec>::const_iterator phase = std::ranges::find_if(rows,
        [](const Rec & r) { return r.event_type == Rec::EventType::PhaseFinish; });
    ASSERT_NE(phase, rows.end());
    EXPECT_EQ(statusOf(*phase), "Ok") << "a phase that returned reads `Ok`";
}

namespace
{

/// A backend that throws on `list`, the first thing the GC round does (namespace discovery via the
/// roots registry / listing). Used to drive the Aborted-Finish path: the round throws, the scheduler
/// emits an Aborted Finish with the exception text, and `runOneRoundNow` rethrows.
class ThrowingBackend : public InMemoryBackend
{
public:
    /// Unhide the names the primitive overrides below would otherwise shadow.
    using InMemoryBackend::head;
    using InMemoryBackend::list;

    RawListPage list(const String & prefix, const String & cursor, size_t limit, TransportAccess & access) override
    {
        if (arm)
            throw DB::Exception(DB::ErrorCodes::BAD_ARGUMENTS, "injected backend list failure");
        return InMemoryBackend::list(prefix, cursor, limit, access);
    }

    std::optional<Raw> read(const String & key, TransportAccess & access) override
    {
        if (arm)
            throw DB::Exception(DB::ErrorCodes::BAD_ARGUMENTS, "injected backend get failure");
        return InMemoryBackend::read(key, access);
    }

    std::optional<RawMeta> head(const String & key, TransportAccess & access) override
    {
        if (arm)
            throw DB::Exception(DB::ErrorCodes::BAD_ARGUMENTS, "injected backend head failure");
        return InMemoryBackend::head(key, access);
    }

    /// Armed only after Pool::open, so opening (which reads/initialises gc state) succeeds.
    std::atomic<bool> arm{false};
};

}

/// A7-HIGH-fix: the manual `SYSTEM ... GC` path (runOneRoundNow) reuses ONE stable Gc instance across
/// calls (A7 — the lease's observation-window steal protocol compares consecutive observations of the
/// SAME observer), but it must be OBSERVE-ONLY with respect to STEALING: the protocol's safety argument
/// requires the two observations that flag an incumbent "frozen" to be spaced by real wall time (>= the
/// heartbeat cadence H) so a live incumbent gets a chance to pulse in between — a guarantee only the
/// background loop's own interval-paced ticks provide. Two manual calls have no such guarantee (they
/// can land microseconds apart in a real query), so a manual round must NEVER execute the steal CAS,
/// no matter how many times it re-observes the same frozen tuple. Dead-incumbent recovery stays the
/// loop's job (bounded ~2*interval; covered by the CASGCLease loop-driven steal tests in
/// gtest_cas_gc_round.cpp, e.g. StealAfterObservedNonRenewalBumpsEpoch / FailoverStealOnceHeartbeatStops).
/// Deterministic: "time" is the order of runRegularRound calls; no sleep, no clock, no threads.
TEST(CASGCSchedulerSteal, ManualRoundNeverStealsEvenADeadIncumbent)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});

    /// A foreign incumbent takes the lease and then DIES (never renews, never heartbeats).
    const UInt128 kIncumbent = hexToU128("00000000000000000000000000000abc");
    Gc incumbent(store, kIncumbent);
    ASSERT_TRUE(incumbent.runRegularRound().acquired_lease);

    DB::Cas::CasGcScheduler sched(store, std::chrono::seconds(1), "test::gc", "ca");

    /// obs #1: records the incumbent's (owner, seq, hb=absent).
    EXPECT_FALSE(sched.runOneRoundNow(Rec::Trigger::Manual).acquired_lease);
    /// obs #2 and #3: the same frozen (owner, seq, hb) observed repeatedly would be steal-eligible on
    /// the loop path (see the Core-level test this mirrors), but the manual path keeps backing off.
    EXPECT_FALSE(sched.runOneRoundNow(Rec::Trigger::Manual).acquired_lease);
    EXPECT_FALSE(sched.runOneRoundNow(Rec::Trigger::Manual).acquired_lease);
}

/// Negative-control companion to the test above (reviewer-requested): with the incumbent visibly alive
/// (its heartbeat advancing between the manual round's observations, exactly like
/// CASGCLease.HeartbeatBlocksFalseStealOfAliveLeader at the Core level), the manual round must still
/// correctly back off — confirming the new observe-only branch didn't regress the PRE-EXISTING
/// incumbent_renewed/hb_alive liveness detection (this test would already pass on the protocol's own
/// terms even without the A7-HIGH-fix; it pins that the fix didn't break it).
TEST(CASGCSchedulerSteal, ManualRoundNeverStealsALiveHeartbeatingIncumbent)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});

    const UInt128 kIncumbent = hexToU128("00000000000000000000000000000abc");
    Gc incumbent(store, kIncumbent);
    ASSERT_TRUE(incumbent.runRegularRound().acquired_lease);

    DB::Cas::CasGcScheduler sched(store, std::chrono::seconds(1), "test::gc", "ca");

    /// obs #1: records (owner=incumbent, seq, hb=absent).
    EXPECT_FALSE(sched.runOneRoundNow(Rec::Trigger::Manual).acquired_lease);
    Gc::pulseHeartbeat(*store, kIncumbent);   /// the incumbent is alive and pulsing (hb 0->1)
    /// obs #2: hb advanced since obs #1 => alive => no steal (never reaches the observe-only branch).
    EXPECT_FALSE(sched.runOneRoundNow(Rec::Trigger::Manual).acquired_lease);
    Gc::pulseHeartbeat(*store, kIncumbent);   /// hb 1->2
    EXPECT_FALSE(sched.runOneRoundNow(Rec::Trigger::Manual).acquired_lease);
}

/// A round whose backend throws must produce a Finish with `outcome == Aborted` and a non-empty
/// `error`, and `runOneRoundNow` must rethrow the exception (the round failure is observable, not
/// swallowed — the logging sink itself is best-effort, but the round error propagates).
TEST(CASGCLog, AbortedFinishOnThrowingRound)
{
    auto backend = std::make_shared<ThrowingBackend>();
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});

    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, std::chrono::seconds(1), "test::gc", "ca",
        [&](const Rec & r) { rows.push_back(r); });

    backend->arm.store(true);

    EXPECT_THROW(sched.runOneRoundNow(Rec::Trigger::Manual), DB::Exception);

    /// A throwing round still emits its round rows and the row of the phase it died in, written while the
    /// exception unwinds: `Failed`, with no error text, which the RoundFinish row carries.
    const std::vector<Rec> round_rows = roundRowsOnly(rows);
    ASSERT_EQ(round_rows.size(), 2u) << "a throwing round still emits a RoundStart and a RoundFinish";
    ASSERT_EQ(rows.size(), 3u);
    EXPECT_EQ(rows[1].event_type, Rec::EventType::PhaseFinish);
    EXPECT_EQ(statusOf(rows[1]), "Failed");
    EXPECT_TRUE(rows[1].error.empty());
    EXPECT_EQ(rows[1].error_code, 0);
    EXPECT_FALSE(round_rows[1].gc_generation.has_value());
    EXPECT_EQ(round_rows[1].gc_round_number, 0u) << "the lease was never held, so the round number is unknown";
    EXPECT_EQ(round_rows[0].event_type, Rec::EventType::RoundStart);
    EXPECT_EQ(round_rows[1].event_type, Rec::EventType::RoundFinish);
    EXPECT_EQ(statusOf(round_rows[1]), "Failed")
        << "BAD_ARGUMENTS is not on the transient list, so the row must read as a real failure";
    EXPECT_EQ(round_rows[1].error_code, DB::ErrorCodes::BAD_ARGUMENTS)
        << "the Finish row must carry the structured exception code, not only the message text";
    EXPECT_FALSE(round_rows[1].error.empty()) << "a failed Finish must carry the exception text";
    EXPECT_EQ(round_rows[1].disk_name, "ca");
    EXPECT_FALSE(round_rows[1].gc_id.empty());
    EXPECT_FALSE(round_rows[1].gc_round_attempt_id.empty());
    for (const Rec & r : rows)
        EXPECT_EQ(r.gc_round_attempt_id, round_rows[0].gc_round_attempt_id)
            << "every row of a FAILED round must still correlate through gc_round_attempt_id";
}

/// A round that dies with a TRANSIENT code -- the backend was unreachable, timed out, or another
/// actor moved shared state -- must be classified `Aborted`, not `Failed`: the next scheduled round
/// is the retry and nothing durable is wrong. The classifier keys on the exception CODE
/// (`isTransientGcRoundError`), never on message wording.
class NetworkThrowingBackend : public InMemoryBackend
{
public:
    /// Unhide the names the primitive overrides below would otherwise shadow.
    using InMemoryBackend::list;

    RawListPage list(const String & prefix, const String & cursor, size_t limit, TransportAccess & access) override
    {
        if (arm)
            throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "injected backend outage");
        return InMemoryBackend::list(prefix, cursor, limit, access);
    }
    std::atomic<bool> arm{false};
};

TEST(CASGCLog, TransientThrowIsClassifiedAborted)
{
    auto backend = std::make_shared<NetworkThrowingBackend>();
    /// A PERSISTENT transient fault is reissued for the whole retry window, so the window has to run
    /// on a clock this test advances -- otherwise one read spends a real request window. Heap-owned, not
    /// a plain local: the Pool can outlive this stack frame (a background publish holds
    /// `shared_from_this()`), so a by-reference capture of a local -- even an already-atomic one --
    /// would dangle once the frame returns.
    auto engine_now_ms = std::make_shared<std::atomic<uint64_t>>(0);
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    store->setCasRequestNowFnForTest([engine_now_ms] { return engine_now_ms->fetch_add(10'000) + 10'000; });
    store->setCasRetrySleepForTest([](uint64_t) {});

    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, std::chrono::seconds(1), "test::gc", "ca",
        [&](const Rec & r) { rows.push_back(r); });

    backend->arm.store(true);
    EXPECT_THROW(sched.runOneRoundNow(Rec::Trigger::Manual), DB::Exception);

    const std::vector<Rec> round_rows = roundRowsOnly(rows);
    ASSERT_EQ(round_rows.size(), 2u);
    EXPECT_EQ(round_rows[1].event_type, Rec::EventType::RoundFinish);
    EXPECT_EQ(statusOf(round_rows[1]), "Failed")
        << "NETWORK_ERROR names a transient condition; the row must not read as a GC defect";
    EXPECT_EQ(round_rows[1].error_code, DB::ErrorCodes::NETWORK_ERROR);
    EXPECT_FALSE(round_rows[1].error.empty());
}

/// The `Information` line of a finished round, as the scheduler formats it.
namespace
{
String finishLineHead(const Rec & fin)
{
    return fmt::format(
        "GC round finished: gc_round_number={} status={} trigger=Manual duration_microseconds={} blobs_deleted={} "
        "blobs_newly_condemned={} error_code={}",
        fin.gc_round_number, magic_enum::enum_name(fin.status), fin.duration_microseconds,
        fin.blobs_deleted, fin.blobs_newly_condemned, fin.error_code);
}
}

TEST(CASGCLog, FinishLogLineMatchesCasGcLogRow)
{
    {
        auto backend = std::make_shared<InMemoryBackend>();
        auto store = Pool::open(backend,
            PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
        publishPart(store, "srv1/tbl", "all_0_0_0", "hello-cas-gc-log-line");
        store->dropRef(RootNamespace{"srv1/tbl"}, "all_0_0_0");
        store->renewWatermarkOnce();
        std::vector<Rec> rows;
        DB::Cas::CasGcScheduler sched(store, std::chrono::seconds(1), "test::gc", "ca", [&](const Rec & r) { rows.push_back(r); });

        DB::Cas::tests::ScopedLogCapture capture("test::gc", "information");
        ASSERT_TRUE(sched.runOneRoundNow(Rec::Trigger::Manual).acquired_lease);

        const Rec & fin = rows.back();
        ASSERT_EQ(fin.event_type, Rec::EventType::RoundFinish);
        ASSERT_EQ(fin.status, Rec::Status::Ok);
        EXPECT_EQ(capture.count("GC round finished"), 1u) << capture.captured();
        EXPECT_EQ(capture.count(finishLineHead(fin)), 1u) << capture.captured();
        EXPECT_EQ(capture.count(" keys_listed="), 1u) << capture.captured();

        std::optional<UInt64> defer_keys_listed;
        for (const Rec & r : rows)
            if (r.event_type == Rec::EventType::PhaseFinish && r.phase == gcPhaseName(GcPhase::PlanFold))
                if (const auto it = r.phase_metrics.find(GcKey::ref_keys_listed); it != r.phase_metrics.end())
                    defer_keys_listed = it->second;
        ASSERT_TRUE(defer_keys_listed.has_value());
        EXPECT_GT(*defer_keys_listed, 0u);
        EXPECT_EQ(capture.count(finishLineHead(fin) + fmt::format(" keys_listed={}", *defer_keys_listed)), 1u)
            << capture.captured();
    }
    {
        auto backend = std::make_shared<InMemoryBackend>();
        auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
        Gc incumbent(store, hexToU128("00000000000000000000000000000abc"));
        ASSERT_TRUE(incumbent.runRegularRound().acquired_lease);

        std::vector<Rec> rows;
        DB::Cas::CasGcScheduler sched(store, std::chrono::seconds(1), "test::gc", "ca", [&](const Rec & r) { rows.push_back(r); });
        DB::Cas::tests::ScopedLogCapture capture("test::gc", "information");
        EXPECT_FALSE(sched.runOneRoundNow(Rec::Trigger::Manual).acquired_lease);

        ASSERT_EQ(rows.back().event_type, Rec::EventType::RoundFinish);
        EXPECT_EQ(statusOf(rows.back()), "NotLeader");
        EXPECT_EQ(capture.count("GC round finished"), 0u) << capture.captured();
    }
}

/// The first round this scheduler leads names the blob-delete request limit; a later round it leads does not repeat it.
TEST(CASGCLog, TheFirstLedRoundLogsTheBlobDeleteRequestLimit)
{
    auto backend = std::make_shared<InMemoryBackend>();
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
    config.gc_bulk_delete_chunk_keys = 64;
    auto store = Pool::open(backend, std::move(config));
    DB::Cas::CasGcScheduler sched(store, std::chrono::seconds(1), "test::gc", "ca", [](const Rec &) {});

    DB::Cas::tests::ScopedLogCapture capture("test::gc", "information");
    ASSERT_TRUE(sched.runOneRoundNow(Rec::Trigger::Manual).acquired_lease);
    ASSERT_TRUE(sched.runOneRoundNow(Rec::Trigger::Manual).acquired_lease);
    EXPECT_EQ(capture.count("CA GC: this mount leads GC; a conditional blob-delete request carries at most 64 keys"), 1u)
        << capture.captured();
}

/// A `Deferred` round completed as leader: it counts as a success for health, and like `NotALeader` it
/// writes no `Information` line.
TEST(CASGCLog, ADeferredRoundCountsAsASuccessAndLogsNoFinishLine)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(store, std::chrono::seconds(1), "test::gc", "ca", [&](const Rec & r) { rows.push_back(r); });
    ASSERT_FALSE(sched.gcHealth().ever_succeeded);

    DB::Cas::tests::ScopedLogCapture capture("test::gc", "information");
    const RoundReport rep = sched.runOneRoundNow(Rec::Trigger::Manual);
    ASSERT_TRUE(rep.acquired_lease);
    ASSERT_TRUE(rep.deferred);

    ASSERT_EQ(rows.back().event_type, Rec::EventType::RoundFinish);
    EXPECT_EQ(statusOf(rows.back()), "TooFewChanges");
    EXPECT_FALSE(rows.back().gc_generation.has_value());
    EXPECT_EQ(capture.count("GC round finished"), 0u) << capture.captured();
    const auto health = sched.gcHealth();
    EXPECT_TRUE(health.ever_succeeded);
    EXPECT_TRUE(health.is_leader);
}

TEST(CASGCLog, AnAbortedRoundLogsExactlyOneFinishLine)
{
    auto backend = std::make_shared<NetworkThrowingBackend>();
    auto engine_now_ms = std::make_shared<std::atomic<uint64_t>>(0);
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    store->setCasRequestNowFnForTest([engine_now_ms] { return engine_now_ms->fetch_add(10'000) + 10'000; });
    store->setCasRetrySleepForTest([](uint64_t) {});

    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(store, std::chrono::seconds(1), "test::gc", "ca", [&](const Rec & r) { rows.push_back(r); });

    backend->arm.store(true);
    DB::Cas::tests::ScopedLogCapture capture("test::gc", "information");
    EXPECT_THROW(sched.runOneRoundNow(Rec::Trigger::Manual), DB::Exception);

    const Rec & fin = rows.back();
    ASSERT_EQ(fin.event_type, Rec::EventType::RoundFinish);
    ASSERT_EQ(statusOf(fin), "Failed");
    ASSERT_NE(fin.error_code, 0);
    EXPECT_EQ(capture.count("GC round finished"), 1u) << capture.captured();
    EXPECT_EQ(capture.count(finishLineHead(fin)), 1u) << capture.captured();
}

/// The classifier itself, pinned direct: the transient list is exact and everything else fails closed.
TEST(CASGCLog, TransientErrorClassifierFailsClosed)
{
    EXPECT_TRUE(DB::Cas::isTransientGcRoundError(DB::ErrorCodes::NETWORK_ERROR));
    EXPECT_FALSE(DB::Cas::isTransientGcRoundError(DB::ErrorCodes::BAD_ARGUMENTS));
    EXPECT_FALSE(DB::Cas::isTransientGcRoundError(0));
    EXPECT_FALSE(DB::Cas::isTransientGcRoundError(-1));
}

/// A backend that REFUSES the round-closing `gc/state` write -- the one that advances
/// `snap_generation` -- and lets every other write through, the lease acquire/renew included. The round
/// therefore does all of its pre-CAS work, condemning the dropped part included, and dies at
/// `CommitRound`.
///
/// A refusal and not a throw, for two reasons. A thrown transport error is an ambiguity the engine
/// settles by an exact read and, while the precondition it named is unmoved, reissues to the policy
/// deadline -- so an armed fault would spend the whole retry window and end as a transport give-up. And
/// the arm is keyed on the generation rather than on a call count, because the acquire on a fresh pool
/// is an UNCONDITIONAL create that no count of conditional writes can see.
class StateCommitRefusingBackend : public InMemoryBackend
{
public:
    std::expected<String, RawConflict> write(
        const String & key, const String & bytes, const std::optional<String> & expected_value,
        TransportAccess & access) override
    {
        if (arm.load() && expected_value && key.ends_with("gc/state"))
        {
            const auto stored = InMemoryBackend::read(key, access);
            if (stored
                && decodeGcState(bytes).snap_generation > decodeGcState(stored->bytes).snap_generation)
            {
                arm.store(false);
                /// A store refuses a precondition only when the object moved, so move it: the same
                /// bytes under a fresh incarnation is the smallest faithful move, and it leaves the
                /// content alone so the assertions below stay about this round.
                (void)InMemoryBackend::write(key, stored->bytes, stored->value, access);
                return std::unexpected(RawConflict{});
            }
        }
        return InMemoryBackend::write(key, bytes, expected_value, access);
    }
    std::atomic<bool> arm{false};
};

/// The RoundFinish row of a THROWING round must still carry the counters of everything the round did
/// before it died, so a round that condemned entries and then lost its commit is told apart from a round
/// that never got past the lease.
TEST(CASGCLog, AbortedFinishCarriesProgressiveCounters)
{
    auto backend = std::make_shared<StateCommitRefusingBackend>();
    auto store = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
    const RootNamespace ns{"srv1/tbl"};

    publishPart(store, ns.string(), "all_0_0_0", "hello-progressive-counters");
    store->dropRef(ns, "all_0_0_0");
    store->renewWatermarkOnce();

    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, std::chrono::seconds(1), "test::gc", "ca",
        [&](const Rec & r) { rows.push_back(r); });

    backend->arm.store(true);
    EXPECT_THROW(sched.runOneRoundNow(Rec::Trigger::Manual), DB::Exception);

    const std::vector<Rec> round_rows = roundRowsOnly(rows);
    ASSERT_EQ(round_rows.size(), 2u);
    const Rec & fin = round_rows[1];
    EXPECT_EQ(statusOf(fin), "Failed");
    /// A refused precondition is settled by one exact read and reported as a conflict, so the round
    /// is dropped whole and names the conflict rather than a transport error.
    EXPECT_EQ(fin.error_code, DB::ErrorCodes::ABORTED);
    EXPECT_FALSE(fin.gc_generation.has_value()) << "the commit never landed";
    EXPECT_GT(fin.gc_round_number, 0u) << "the attempt held the lease, so it knows the round it worked toward";
    EXPECT_GT(fin.blobs_newly_condemned + fin.blobs_scheduled_for_deletion
              + fin.blob_deletes_answered + fin.blobs_deleted + fin.mounts_fenced, 0u)
        << "the pre-CAS work the round performed must survive into its failure row";
}

namespace
{
/// Lets every request through until the round's `gc/state` commit, then makes the second bulk delete of
/// manifests fail with a code no retry covers. With one key per request, the first manifest of the cohort is
/// deleted and acknowledged before the failure.
class PostCommitManifestDeleteFailingBackend : public InMemoryBackend
{
public:
    std::expected<String, RawConflict> write(
        const String & key, const String & bytes, const std::optional<String> & expected_value,
        TransportAccess & access) override
    {
        auto written = InMemoryBackend::write(key, bytes, expected_value, access);
        if (written && expected_value && key.ends_with("gc/state"))
            committed.store(true);
        return written;
    }

    void removeManyWriteOnce(const std::vector<WriteOnceKey> & keys, TransportAccess & access) override
    {
        const bool manifests = !keys.empty() && keys.front().str().contains("/cas/manifests/");
        if (manifests && committed.load() && ++manifest_requests == 2)
            throw DB::Exception(DB::ErrorCodes::BAD_ARGUMENTS, "injected manifest delete failure");
        InMemoryBackend::removeManyWriteOnce(keys, access);
    }

    size_t bulkDeleteKeyLimit() const override { return 1; }

    std::atomic<bool> committed{false};
    std::atomic<size_t> manifest_requests{0};
};

/// Fails the write of a round's outcome log once a blob body was removed, so the round fails after the store
/// answered its deletes and before the outcome logs are written.
class OutcomeLogFailingBackend : public InMemoryBackend
{
public:
    RawRemoval remove(const String & key, const String & expected_value, TransportAccess & access) override
    {
        const RawRemoval removal = InMemoryBackend::remove(key, expected_value, access);
        if (removal == RawRemoval::Removed && key.contains("/blobs/"))
            blob_removed.store(true);
        return removal;
    }

    std::expected<String, RawConflict> write(
        const String & key, const String & bytes, const std::optional<String> & expected_value,
        TransportAccess & access) override
    {
        if (blob_removed.load() && key.contains("/outcomes/"))
            throw DB::Exception(DB::ErrorCodes::BAD_ARGUMENTS, "injected outcome log failure");
        return InMemoryBackend::write(key, bytes, expected_value, access);
    }

    std::atomic<bool> blob_removed{false};
};

/// Runs manual rounds until one throws; returns the rows of that round, or nothing after `max_rounds`.
std::optional<std::vector<Rec>> rowsOfFirstFailingRound(DB::Cas::CasGcScheduler & sched, const PoolPtr & store, std::vector<Rec> & rows, size_t max_rounds)
{
    for (size_t round = 0; round < max_rounds; ++round)
    {
        const size_t before = rows.size();
        try
        {
            sched.runOneRoundNow(Rec::Trigger::Manual);
        }
        catch (const DB::Exception &)
        {
            return std::vector<Rec>(rows.begin() + before, rows.end());
        }
        store->renewWatermarkOnce();
    }
    return std::nullopt;
}
}

/// A round that fails after its `gc/state` commit reads `Failed` and committed. The phase that threw writes one
/// `Failed` row, the round stops there, and the manifests the store acknowledged before the failure are counted.
TEST(CASGCLog, RoundFailingAfterItsCommitIsCommittedAndFailed)
{
    auto backend = std::make_shared<PostCommitManifestDeleteFailingBackend>();
    auto store = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
    const RootNamespace ns{"srv1/tbl"};
    publishPart(store, ns.string(), "all_0_0_0", "post-commit-a");
    publishPart(store, ns.string(), "all_1_1_0", "post-commit-b");
    store->dropRef(ns, "all_0_0_0");
    store->dropRef(ns, "all_1_1_0");
    store->renewWatermarkOnce();

    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(store, std::chrono::seconds(1), "test::gc", "ca", [&](const Rec & r) { rows.push_back(r); });
    const auto failed = rowsOfFirstFailingRound(sched, store, rows, 8);
    ASSERT_TRUE(failed.has_value()) << "no round deleted two released manifests";

    const Rec & fin = failed->back();
    ASSERT_EQ(fin.event_type, Rec::EventType::RoundFinish);
    EXPECT_EQ(statusOf(fin), "Failed");
    EXPECT_EQ(fin.error_code, DB::ErrorCodes::BAD_ARGUMENTS);
    EXPECT_TRUE(fin.gc_generation.has_value());
    EXPECT_GT(fin.gc_round_number, 0u);
    EXPECT_EQ(fin.manifests_deleted, 1u) << "the first request was acknowledged before the second failed";

    const Rec & last_phase = (*failed)[failed->size() - 2];
    ASSERT_EQ(last_phase.event_type, Rec::EventType::PhaseFinish);
    EXPECT_EQ(last_phase.phase, gcPhaseName(GcPhase::DeleteRemovedPartManifests));
    EXPECT_EQ(statusOf(last_phase), "Failed");
    EXPECT_TRUE(last_phase.error.empty()) << "the error is on the RoundFinish row";
    size_t failed_phases = 0;
    for (const Rec & r : *failed)
        if (r.event_type == Rec::EventType::PhaseFinish && r.status == Rec::Status::Failed)
            ++failed_phases;
    EXPECT_EQ(failed_phases, 1u);
}

/// The blob answers of a round count where the store gave them, so a failure before the outcome logs are
/// written leaves them on the RoundFinish row.
TEST(CASGCLog, BlobAnswersCountWhenTheOutcomeLogWriteFails)
{
    auto backend = std::make_shared<OutcomeLogFailingBackend>();
    auto store = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
    const RootNamespace ns{"srv1/tbl"};
    publishPart(store, ns.string(), "all_0_0_0", "outcome-log-failure");
    store->dropRef(ns, "all_0_0_0");
    store->renewWatermarkOnce();

    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(store, std::chrono::seconds(1), "test::gc", "ca", [&](const Rec & r) { rows.push_back(r); });
    const auto failed = rowsOfFirstFailingRound(sched, store, rows, 16);
    ASSERT_TRUE(failed.has_value()) << "no round deleted a blob body";

    const Rec & fin = failed->back();
    ASSERT_EQ(fin.event_type, Rec::EventType::RoundFinish);
    EXPECT_EQ(statusOf(fin), "Failed");
    EXPECT_FALSE(fin.gc_generation.has_value());
    EXPECT_GT(fin.blob_deletes_answered, 0u);
    EXPECT_GT(fin.blobs_deleted, 0u) << "the store answered `removed` before the failure";
    EXPECT_LE(fin.blobs_already_absent, fin.blobs_deleted);
    EXPECT_EQ(fin.blobs_deleted + fin.blobs_replaced, fin.blob_deletes_answered);
}

namespace
{
/// Records every phase record the timer emits.
struct PhaseRecords
{
    std::vector<GcPhaseRecord> records;
    GcPhaseHooks hooks() { return GcPhaseHooks{.sink = [this](const GcPhaseRecord & r) { records.push_back(r); }, .live = nullptr}; }
};
}

/// A phase that throws emits one record, marked failed, with the keys it set before the throw.
TEST(CASGCPhaseTimer, ThrowingPhaseEmitsOneFailedRecordWithItsKeys)
{
    PhaseRecords sink;
    const GcPhaseHooks hooks = sink.hooks();
    try
    {
        GcPhaseTimer timer(hooks, GcPhase::ReduceBlobReferences);
        timer.metric("set_before_the_throw", 7);
        throw std::runtime_error("phase failed");
    }
    catch (const std::runtime_error &) // NOLINT(bugprone-empty-catch)
    {
    }
    {
        GcPhaseTimer timer(hooks, GcPhase::WriteFoldSeal);
    }
    ASSERT_EQ(sink.records.size(), 2u);
    EXPECT_TRUE(sink.records[0].failed);
    EXPECT_EQ(sink.records[0].metrics, (std::map<String, UInt64>{{"set_before_the_throw", 7}}));
    EXPECT_FALSE(sink.records[1].failed);
}

/// A phase that returns while an outer exception unwinds did not fail.
TEST(CASGCPhaseTimer, PhaseThatReturnsDuringAnUnwindIsNotFailed)
{
    PhaseRecords sink;
    const GcPhaseHooks hooks = sink.hooks();
    struct RunsAPhaseOnDestruction
    {
        const GcPhaseHooks & hooks;
        ~RunsAPhaseOnDestruction()
        {
            GcPhaseTimer timer(hooks, GcPhase::DeleteFoldedRefObjects);
        }
    };
    try
    {
        RunsAPhaseOnDestruction guard{hooks};
        throw std::runtime_error("outer failure");
    }
    catch (const std::runtime_error &) // NOLINT(bugprone-empty-catch)
    {
    }
    ASSERT_EQ(sink.records.size(), 1u);
    EXPECT_FALSE(sink.records[0].failed);
}

/// A sink that throws does not escape the timer's destructor.
TEST(CASGCPhaseTimer, ThrowingSinkDoesNotEscapeTheDestructor)
{
    const GcPhaseHooks hooks{.sink = [](const GcPhaseRecord &) { throw std::runtime_error("sink failed"); }, .live = nullptr};
    EXPECT_NO_THROW({ GcPhaseTimer timer(hooks, GcPhase::AcquireLease); });
}

namespace
{
/// The typed rows and the `Finish` row of ONE round, sliced out of a growing sink and record vector by the counts
/// taken before the round ran.
struct RoundSlice
{
    std::vector<CasEvent> rows;
    std::vector<Rec> finishes;
};

RoundSlice sliceRound(
    const DB::Cas::tests::SharedEventLog & sink, size_t events_before, const std::vector<Rec> & rows, size_t rows_before)
{
    RoundSlice out;
    const auto events = sink.snapshot();
    for (size_t i = events_before; i < events.size(); ++i)
        out.rows.push_back(events[i]);
    for (size_t i = rows_before; i < rows.size(); ++i)
        if (rows[i].event_type == Rec::EventType::RoundFinish)
            out.finishes.push_back(rows[i]);
    return out;
}

/// Every row of the round names the scheduler's attempt and the round number it ran as.
void expectRowsOfAttempt(const RoundSlice & slice, const String & round_id, UInt64 round)
{
    for (const CasEvent & e : slice.rows)
    {
        EXPECT_EQ(e.gc_round_attempt_id, round_id) << magic_enum::enum_name(e.event_type);
        EXPECT_EQ(e.gc_round_number, round) << magic_enum::enum_name(e.event_type);
    }
}

bool hasRow(const RoundSlice & slice, CasLogEventType type)
{
    return std::ranges::any_of(slice.rows, [&](const CasEvent & e) { return e.event_type == type; });
}
}

/// The rows of a scheduled round carry the round id of its `system.cas_gc_log` rows and the number its commit
/// writes, so either column joins the two logs.
TEST(CASGCLog, RoundRowsCarryTheSchedulerAttempt)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto sink = std::make_shared<DB::Cas::tests::SharedEventLog>();
    auto store = DB::Cas::tests::openPoolForTest(backend, 0);
    store->setEventSink([sink](CasEvent e) { sink->push(std::move(e)); });
    const RootNamespace ns{"srv1/tbl"};

    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, std::chrono::seconds(1), "test::gc", "ca",
        [&](const Rec & r) { rows.push_back(r); });

    UInt64 previous_round = 0;
    String previous_id;
    for (const auto type : {CasLogEventType::ManifestActivate, CasLogEventType::ManifestRelease})
    {
        if (type == CasLogEventType::ManifestActivate)
            publishPart(store, ns.string(), "all_0_0_0", "round-rows-attempt");
        else
            store->dropRef(ns, "all_0_0_0");
        const size_t events_before = sink->snapshot().size();
        const size_t rows_before = rows.size();
        sched.runOneRoundNow(Rec::Trigger::Manual);
        const RoundSlice slice = sliceRound(*sink, events_before, rows, rows_before);

        ASSERT_EQ(slice.finishes.size(), 1u);
        const Rec & fin = slice.finishes[0];
        ASSERT_EQ(fin.status, Rec::Status::Ok);
        ASSERT_TRUE(hasRow(slice, type)) << "positive control: the round wrote " << magic_enum::enum_name(type);
        ASSERT_FALSE(fin.gc_round_attempt_id.empty());
        ASSERT_FALSE(slice.rows.empty());
        expectRowsOfAttempt(slice, fin.gc_round_attempt_id, fin.gc_round_number);
        if (previous_round > 0)
        {
            EXPECT_EQ(fin.gc_round_number, previous_round + 1);
            EXPECT_NE(fin.gc_round_attempt_id, previous_id);
        }
        previous_round = fin.gc_round_number;
        previous_id = fin.gc_round_attempt_id;
    }
}

/// A round whose commit is lost writes its rows under its own attempt id and the candidate number; the retry that
/// commits reuses the number under a new id.
TEST(CASGCLog, LostCommitKeepsCandidateAndRetryReusesIt)
{
    auto backend = std::make_shared<StateCommitRefusingBackend>();
    auto sink = std::make_shared<DB::Cas::tests::SharedEventLog>();
    auto store = DB::Cas::tests::openPoolForTest(backend, 0);
    store->setEventSink([sink](CasEvent e) { sink->push(std::move(e)); });

    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, std::chrono::seconds(1), "test::gc", "ca",
        [&](const Rec & r) { rows.push_back(r); });

    auto run = [&](bool expect_throw)
    {
        const size_t events_before = sink->snapshot().size();
        const size_t rows_before = rows.size();
        if (expect_throw)
            EXPECT_THROW(sched.runOneRoundNow(Rec::Trigger::Manual), DB::Exception);
        else
            sched.runOneRoundNow(Rec::Trigger::Manual);
        return sliceRound(*sink, events_before, rows, rows_before);
    };

    const RoundSlice first = run(false);
    ASSERT_EQ(first.finishes.size(), 1u);
    ASSERT_EQ(first.finishes[0].status, Rec::Status::Ok);
    const UInt64 n1 = first.finishes[0].gc_round_number;
    ASSERT_GT(n1, 0u);

    publishPart(store, "srv1/tbl", "all_0_0_0", "lost-commit-rows");
    backend->arm.store(true);
    const RoundSlice lost = run(true);
    ASSERT_EQ(lost.finishes.size(), 1u);
    EXPECT_EQ(statusOf(lost.finishes[0]), "Failed");
    EXPECT_EQ(lost.finishes[0].gc_round_number, n1 + 1) << "the lost attempt names the round it worked toward";
    EXPECT_FALSE(lost.finishes[0].gc_generation.has_value());
    ASSERT_TRUE(hasRow(lost, CasLogEventType::ManifestActivate)) << "positive control: the lost attempt folded the part";
    ASSERT_FALSE(lost.rows.empty());
    expectRowsOfAttempt(lost, lost.finishes[0].gc_round_attempt_id, n1 + 1);

    const RoundSlice retry = run(false);
    ASSERT_EQ(retry.finishes.size(), 1u) << "the refusing backend disarms itself after one refusal";
    ASSERT_EQ(retry.finishes[0].status, Rec::Status::Ok);
    EXPECT_EQ(retry.finishes[0].gc_round_number, n1 + 1);
    EXPECT_TRUE(retry.finishes[0].gc_generation.has_value());
    ASSERT_TRUE(hasRow(retry, CasLogEventType::ManifestActivate)) << "the retry folds the same log again";
    expectRowsOfAttempt(retry, retry.finishes[0].gc_round_attempt_id, n1 + 1);
    EXPECT_NE(lost.finishes[0].gc_round_attempt_id, retry.finishes[0].gc_round_attempt_id);
}

/// CONTROL: a deferred round folds nothing and writes no row.
TEST(CASGCLog, DeferredRoundWritesNoRow)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto sink = std::make_shared<DB::Cas::tests::SharedEventLog>();
    auto store = DB::Cas::tests::openPoolForTest(backend);
    store->setEventSink([sink](CasEvent e) { sink->push(std::move(e)); });
    publishPart(store, "srv1/tbl", "all_0_0_0", "deferred-control");

    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, std::chrono::seconds(1), "test::gc", "ca",
        [&](const Rec & r) { rows.push_back(r); });

    UInt64 committed = 0;
    bool reached = false;
    for (int i = 0; i < 4 && !reached; ++i)
    {
        const size_t events_before = sink->snapshot().size();
        const size_t rows_before = rows.size();
        sched.runOneRoundNow(Rec::Trigger::Manual);
        const RoundSlice slice = sliceRound(*sink, events_before, rows, rows_before);
        ASSERT_EQ(slice.finishes.size(), 1u) << "round " << i;
        const Rec & fin = slice.finishes[0];
        if (fin.status == Rec::Status::TooFewChanges)
        {
            reached = true;
            ASSERT_GT(committed, 0u) << "a fold must precede the deferred round";
            EXPECT_TRUE(slice.rows.empty()) << magic_enum::enum_name(slice.rows.front().event_type);
            EXPECT_EQ(fin.gc_round_number, committed + 1) << "a deferred attempt names the round it would have committed";
            EXPECT_FALSE(fin.gc_generation.has_value());
        }
        else
        {
            ASSERT_EQ(fin.status, Rec::Status::Ok) << "round " << i;
            ASSERT_GT(fin.gc_round_number, 0u);
            if (i == 0)
                EXPECT_TRUE(hasRow(slice, CasLogEventType::ManifestActivate)) << "positive control: the fold wrote rows";
            committed = fin.gc_round_number;
        }
    }
    ASSERT_TRUE(reached) << "no round deferred within four rounds";
}

/// A round that commits names the generation of the `gc/state` it wrote; the generation moves with every commit.
TEST(CASGCLog, CommittedRoundNamesTheGenerationItWrote)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
    publishPart(store, "srv1/tbl", "all_0_0_0", "generation-of-the-commit");
    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, std::chrono::seconds(1), "test::gc", "ca",
        [&](const Rec & r) { rows.push_back(r); });

    std::vector<UInt64> logged;
    std::vector<UInt64> stored;
    for (int i = 0; i < 2; ++i)
    {
        sched.runOneRoundNow(Rec::Trigger::Manual);
        const Rec & fin = rows.back();
        ASSERT_EQ(fin.event_type, Rec::EventType::RoundFinish);
        ASSERT_EQ(statusOf(fin), "Ok") << fin.error;
        ASSERT_TRUE(fin.gc_generation.has_value()) << "round " << i;
        logged.push_back(*fin.gc_generation);
        DB::Cas::tests::OperationForTest raw_op(*backend);
        const auto state = (*raw_op).read(store->layout().gcStateKey(), Retry::once());
        ASSERT_TRUE(state.has_value());
        stored.push_back(decodeGcState(state->bytes).snap_generation);
    }
    EXPECT_EQ(logged, stored);
    EXPECT_EQ(logged[1], logged[0] + 1) << "each folding round writes the next generation";
}

/// A phase row's `phase_number` is its position among the phases of the round, and a round row has 0. A folding
/// round runs every phase, so its phase rows count 1, 2, 3, ... in the order they are written.
TEST(CASGCLog, PhaseNumberCountsThePhasesOfTheRound)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
    publishPart(store, "srv1/tbl", "all_0_0_0", "phase-number");
    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, std::chrono::seconds(1), "test::gc", "ca",
        [&](const Rec & r) { rows.push_back(r); });
    sched.runOneRoundNow(Rec::Trigger::Manual);

    std::vector<UInt8> numbers;
    for (const Rec & r : rows)
    {
        if (r.event_type == Rec::EventType::PhaseFinish)
            numbers.push_back(r.phase_number);
        else
            EXPECT_EQ(r.phase_number, 0) << magic_enum::enum_name(r.event_type);
    }
    std::vector<UInt8> expected(numbers.size());
    std::iota(expected.begin(), expected.end(), UInt8{1});
    EXPECT_EQ(numbers.size(), magic_enum::enum_count<GcPhase>() - 1) << "a folding round runs every phase but `ReplayOwners`";
    EXPECT_EQ(numbers, expected);
}

/// The pacing loop drops leadership only on a NON-transient round failure. A transient failure
/// (backend outage class) keeps `i_am_leader` set, so the advisory heartbeat keeps pulsing and a
/// live leader blocked on a flaky store is not deposed -- dropping the flag on every failure was
/// half of the dead-leader signature (`!incumbent_renewed && !hb_alive`) and produced leadership
/// ping-pong under backend fault windows. A non-transient failure must still clear the flag: a
/// logic-broken leader has to stay depositable.
class ModalThrowingBackend : public InMemoryBackend
{
public:
    /// Unhide the names the primitive overrides below would otherwise shadow.
    using InMemoryBackend::list;

    enum Mode : int { Off = 0, Transient = 1, Logic = 2 };
    RawListPage list(const String & prefix, const String & cursor, size_t limit, TransportAccess & access) override
    {
        const int m = mode.load();
        if (m == Transient)
            throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "injected backend outage");
        if (m == Logic)
            throw DB::Exception(DB::ErrorCodes::BAD_ARGUMENTS, "injected logic failure");
        return InMemoryBackend::list(prefix, cursor, limit, access);
    }
    std::expected<String, RawConflict> write(
        const String & key, const String & bytes, const std::optional<String> & expected_value,
        TransportAccess & access) override
    {
        if (key.ends_with("gc/hb"))
            ++hb_puts;
        return InMemoryBackend::write(key, bytes, expected_value, access);
    }
    std::atomic<int> mode{Off};
    std::atomic<uint64_t> hb_puts{0};
};

TEST(CASGCScheduler, TransientRoundFailureKeepsLeadershipAndHeartbeat)
{
    auto backend = std::make_shared<ModalThrowingBackend>();
    /// See `TransientThrowIsClassifiedAborted`: the transient mode is persistent while it is armed, so
    /// the retry window runs on a clock this test advances. Heap-owned, not a plain local: the Pool can
    /// outlive this stack frame (a background publish holds `shared_from_this()`), so a by-reference
    /// capture of a local -- even an already-atomic one -- would dangle once the frame returns.
    auto engine_now_ms = std::make_shared<std::atomic<uint64_t>>(0);
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    store->setCasRequestNowFnForTest([engine_now_ms] { return engine_now_ms->fetch_add(10'000) + 10'000; });
    store->setCasRetrySleepForTest([](uint64_t) {});

    std::mutex rows_mutex;
    std::condition_variable rows_cv;
    std::vector<Rec> finishes;
    DB::Cas::CasGcScheduler sched(
        store, std::chrono::seconds(1), "test::gc", "ca",
        [&](const Rec & r)
        {
            if (r.event_type != Rec::EventType::RoundFinish)
                return;
            std::lock_guard g(rows_mutex);
            finishes.push_back(r);
            rows_cv.notify_all();
        });

    const auto wait_for_finish = [&](size_t count) -> Rec
    {
        std::unique_lock lock(rows_mutex);
        const bool ok = rows_cv.wait_for(lock, std::chrono::seconds(30), [&] { return finishes.size() >= count; });
        EXPECT_TRUE(ok) << "timed out waiting for Finish row #" << count;
        return finishes.at(count - 1);
    };
    /// Bounded poll for an ASYNC flag change. The loop stores `i_am_leader` after `runRoundLogged`
    /// returns (after the Finish row was emitted), so the row alone is not a happens-before for the
    /// flag -- poll to the expected value instead of asserting a racy instantaneous read.
    const auto poll_leader = [&](bool expected) -> bool
    {
        for (int i = 0; i < 3000; ++i)
        {
            if (sched.gcHealth().is_leader == expected)
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return sched.gcHealth().is_leader == expected;
    };

    sched.start();
    sched.requestRoundSoon();
    const Rec first = wait_for_finish(1);
    EXPECT_TRUE(first.status == Rec::Status::Ok || first.status == Rec::Status::TooFewChanges)
        << statusOf(first);
    EXPECT_TRUE(poll_leader(true)) << "a successful round must establish leadership";

    backend->mode.store(ModalThrowingBackend::Transient);
    sched.requestRoundSoon();
    const Rec aborted = wait_for_finish(2);
    EXPECT_EQ(statusOf(aborted), "Failed");
    /// Leadership kept => the advisory heartbeat keeps pulsing. Waiting for a NEW pulse after the
    /// failed round is the happens-after proof that the flag survived; with the flag dropped the
    /// heartbeat loop skips every pulse until the next successful round, and this wait times out.
    const uint64_t hb_before = backend->hb_puts.load();
    bool pulsed = false;
    for (int i = 0; i < 3000 && !pulsed; ++i)
    {
        pulsed = backend->hb_puts.load() > hb_before;
        if (!pulsed)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(pulsed) << "a transient round failure must not silence the advisory heartbeat";
    EXPECT_TRUE(sched.gcHealth().is_leader) << "a transient round failure must not drop leadership";

    backend->mode.store(ModalThrowingBackend::Logic);
    sched.requestRoundSoon();
    const Rec failed = wait_for_finish(3);
    EXPECT_EQ(statusOf(failed), "Failed");
    EXPECT_TRUE(poll_leader(false)) << "a non-transient round failure must still surrender leadership";

    backend->mode.store(ModalThrowingBackend::Off);
    sched.stop("test");
}

/// Every row of one round attempt carries the SAME non-empty `gc_round_attempt_id`, and two attempts carry
/// different ones: unlike `gc_round_number`, it exists for an attempt that never held the lease.
TEST(CASGCLog, EveryRowOfARoundSharesOneRoundId)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
    const RootNamespace ns{"srv1/tbl"};
    publishPart(store, ns.string(), "all_0_0_0", "hello-round-id");
    store->dropRef(ns, "all_0_0_0");
    store->renewWatermarkOnce();

    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, std::chrono::seconds(1), "test::gc", "ca",
        [&](const Rec & r) { rows.push_back(r); });

    sched.runOneRoundNow(Rec::Trigger::Manual);
    const size_t after_first = rows.size();
    ASSERT_GE(after_first, 2u);
    const String first_id = rows.front().gc_round_attempt_id;
    EXPECT_FALSE(first_id.empty());
    for (size_t i = 0; i < after_first; ++i)
        EXPECT_EQ(rows[i].gc_round_attempt_id, first_id) << "row " << i << " of the first round has a different round_attempt_id";

    store->renewWatermarkOnce();
    sched.runOneRoundNow(Rec::Trigger::Manual);
    ASSERT_GT(rows.size(), after_first);
    const String second_id = rows[after_first].gc_round_attempt_id;
    EXPECT_FALSE(second_id.empty());
    EXPECT_NE(second_id, first_id) << "two rounds must not share a gc_round_attempt_id";
    for (size_t i = after_first; i < rows.size(); ++i)
        EXPECT_EQ(rows[i].gc_round_attempt_id, second_id);
}

namespace
{
/// The phase names of one round, in emission order.
std::vector<String> phaseNames(const std::vector<Rec> & rows, size_t from)
{
    std::vector<String> out;
    for (size_t i = from; i < rows.size(); ++i)
        if (rows[i].event_type == Rec::EventType::PhaseFinish)
            out.push_back(rows[i].phase);
    return out;
}

/// The `phase_metrics` of the named phase of one round. Fails the caller's expectation if absent.
std::map<String, UInt64> metricsOf(const std::vector<Rec> & rows, size_t from, const String & phase)
{
    for (size_t i = from; i < rows.size(); ++i)
        if (rows[i].event_type == Rec::EventType::PhaseFinish && rows[i].phase == phase)
            return rows[i].phase_metrics;
    ADD_FAILURE() << "no row of phase " << phase;
    return {};
}
}

/// A FOLDING round emits every phase, in execution order, and each phase's row carries the semantic
/// counts only that phase can compute. This is the test that would catch an instrumentation site
/// silently dropping out of the round -- a phase that stops emitting reads exactly like a phase that
/// costs nothing, which is the failure mode this whole change exists to prevent.
///
/// ProfileEvents are deliberately NOT asserted: `runOneRoundNow` runs on the bare gtest thread, which
/// has no attached `ThreadStatus`, so per-phase capture degrades to an empty map exactly as the
/// round-level capture already does (see the note at the top of this file).
TEST(CASGCLog, FoldingRoundEmitsEveryPhaseInOrder)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
    const RootNamespace ns{"srv1/tbl"};
    publishPart(store, ns.string(), "all_0_0_0", "hello-cas-gc-phases");
    store->dropRef(ns, "all_0_0_0");
    store->renewWatermarkOnce();

    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, std::chrono::seconds(1), "test::gc", "ca",
        [&](const Rec & r) { rows.push_back(r); });

    const DB::Cas::RoundReport report = sched.runOneRoundNow(Rec::Trigger::Manual);
    ASSERT_TRUE(report.acquired_lease);

    const std::vector<String> expected = {
        gcPhaseName(GcPhase::AcquireLease), gcPhaseName(GcPhase::ReconcileNamespaceCatalog), gcPhaseName(GcPhase::CheckMountLeases), gcPhaseName(GcPhase::PlanFold), gcPhaseName(GcPhase::LoadParentRuns),
        gcPhaseName(GcPhase::GroupRefObjects), gcPhaseName(GcPhase::LoadFoldState), gcPhaseName(GcPhase::ReadRefChanges), gcPhaseName(GcPhase::ListDeletionIntents),
        gcPhaseName(GcPhase::ReduceBlobReferences), gcPhaseName(GcPhase::WriteFoldSeal), gcPhaseName(GcPhase::WritePoolStatistics),
        gcPhaseName(GcPhase::DeleteScheduledBlobs), gcPhaseName(GcPhase::CommitRound), gcPhaseName(GcPhase::ReclaimUnusedGenerations),
        gcPhaseName(GcPhase::DeleteRemovedPartManifests), gcPhaseName(GcPhase::DeleteOrphanManifests), gcPhaseName(GcPhase::DeleteRemovedNamespaceObjects), gcPhaseName(GcPhase::DeleteFoldedRefObjects)};
    EXPECT_EQ(phaseNames(rows, 0), expected);

    /// Every phase row is a Phase row of THIS round and carries a duration field (0 is a legitimate
    /// microsecond reading for a phase that did nothing, so only the shape is asserted).
    for (const Rec & r : rows)
        if (r.event_type == Rec::EventType::PhaseFinish)
        {
            EXPECT_EQ(r.gc_round_attempt_id, rows.front().gc_round_attempt_id);
            EXPECT_FALSE(r.phase.empty());
            EXPECT_TRUE(r.error.empty());
        }

    const auto plan = metricsOf(rows, 0, gcPhaseName(GcPhase::PlanFold));
    EXPECT_GT(plan.at(GcKey::ref_log_keys_listed), 0u);
    EXPECT_GT(plan.at(GcKey::ref_keys_listed), 0u);

    const auto intake = metricsOf(rows, 0, gcPhaseName(GcPhase::ReadRefChanges));
    EXPECT_GT(intake.at(GcKey::ref_logs_applied), 0u);

    /// The operator facts of the fold reach the RoundFinish row, and every row after the lease names the round.
    const Rec & fin = rows.back();
    ASSERT_EQ(fin.event_type, Rec::EventType::RoundFinish);
    EXPECT_EQ(fin.namespaces_in_frontier, 1u);
    EXPECT_EQ(fin.namespaces_proven, 1u);
    EXPECT_EQ(fin.namespaces_held, 0u);
    EXPECT_FALSE(fin.is_deletion_suppressed);
    EXPECT_EQ(fin.blobs_pending_delete, report.blobs_pending_delete);
    EXPECT_EQ(fin.gc_round_attempt_id, report.round_attempt_id);
    EXPECT_EQ(fin.duration_microseconds, report.duration_microseconds);
    for (const auto & field : DB::Cas::roundReportFields())
        if (field.name == "blobs_pending_delete")
            EXPECT_EQ(std::get<uint64_t>(field.value(report)), fin.blobs_pending_delete);
    ASSERT_GT(fin.gc_round_number, 0u);
    for (const Rec & r : rows)
        if (r.event_type == Rec::EventType::PhaseFinish)
            EXPECT_EQ(r.gc_round_number, r.phase == gcPhaseName(GcPhase::AcquireLease) ? 0u : fin.gc_round_number) << r.phase;
}

/// A round that never leads emits ONLY the phase it reached, tied to its round rows by `gc_round_attempt_id`.
TEST(CASGCLog, NotALeaderRoundEmitsOnlyTheLeasePhase)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});

    /// A foreign incumbent holds the lease, so the scheduler's round backs off immediately.
    Gc incumbent(store, hexToU128("00000000000000000000000000000abc"));
    ASSERT_TRUE(incumbent.runRegularRound().acquired_lease);

    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, std::chrono::seconds(1), "test::gc", "ca",
        [&](const Rec & r) { rows.push_back(r); });
    EXPECT_FALSE(sched.runOneRoundNow(Rec::Trigger::Manual).acquired_lease);

    EXPECT_EQ(phaseNames(rows, 0), (std::vector<String>{gcPhaseName(GcPhase::AcquireLease)}));
    ASSERT_EQ(rows.size(), 3u);
    EXPECT_EQ(statusOf(rows.back()), "NotLeader");
    EXPECT_EQ(statusOf(rows[1]), "Ok") << "the lease phase returned; it found the lease taken";
    for (const Rec & r : rows)
        EXPECT_EQ(r.gc_round_attempt_id, rows.front().gc_round_attempt_id);
}

/// The scheduler exposes per-disk GC health for the asynchronous metrics (the process-
/// global CurrentMetrics gauges were clobbered with >= 2 CAS disks). Drive one leader round and
/// assert the health snapshot reflects leadership and a fresh success.
TEST(CASGCHealth, ReflectsLeadership)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
    const RootNamespace ns{"srv1/tbl"};
    publishPart(store, ns.string(), "all_0_0_0", "hello-cas-gc-health");
    store->dropRef(ns, "all_0_0_0");
    store->renewWatermarkOnce();

    DB::Cas::CasGcScheduler sched(store, std::chrono::seconds(1), "test::gc", "ca", {});

    const auto h0 = sched.gcHealth();
    EXPECT_FALSE(h0.is_leader);
    EXPECT_FALSE(h0.ever_succeeded);

    const RoundReport rep = sched.runOneRoundNow(Rec::Trigger::Manual);
    ASSERT_TRUE(rep.acquired_lease);

    const auto h1 = sched.gcHealth();
    EXPECT_TRUE(h1.is_leader);
    EXPECT_TRUE(h1.ever_succeeded);
    EXPECT_LT(h1.last_success_age_seconds, 60u);
}

namespace
{

/// A backend that arms the pool's teardown the moment a chosen key has been read -- after the read
/// returned, before the round can act on it -- so the arm lands mid-round at a known point.
class ArmAfterReadBackend : public InMemoryBackend
{
public:
    using InMemoryBackend::read;

    std::optional<Raw> read(const String & key, TransportAccess & access) override
    {
        auto result = InMemoryBackend::read(key, access);
        if (key == arm_key && on_read)
            on_read();
        return result;
    }

    String arm_key;
    std::function<void()> on_read;
};

}

/// A transient failure observed after the pool's teardown began reads `Failed`/`Cancelled` -- a correlation
/// the row records honestly. The arm lands right after the lease read; the round's next request is refused by
/// the open plane's fence, which the engine reports like any lost fence (a transient code).
TEST(CASGCLog, TransientFailureAfterTeardownBeganIsStopped)
{
    auto backend = std::make_shared<ArmAfterReadBackend>();
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    store->setCasRetrySleepForTest([](uint64_t) {});
    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, std::chrono::seconds(1), "test::gc", "ca",
        [&](const Rec & r) { rows.push_back(r); });

    backend->arm_key = store->layout().gcStateKey();
    backend->on_read = [&store] { store->beginTeardown(); };
    EXPECT_THROW(sched.runOneRoundNow(Rec::Trigger::Manual), DB::Exception);

    const std::vector<Rec> round_rows = roundRowsOnly(rows);
    ASSERT_EQ(round_rows.size(), 2u);
    EXPECT_EQ(round_rows[1].event_type, Rec::EventType::RoundFinish);
    EXPECT_EQ(statusOf(round_rows[1]), "Cancelled")
        << "a transient refusal after the arm is the teardown cutting the round short, not an incident";
    EXPECT_EQ(round_rows[1].error_code, DB::ErrorCodes::NETWORK_ERROR);
    EXPECT_FALSE(round_rows[1].error.empty());
}

/// The rule is fail-closed: a non-transient failure that coincides with the arm stays `Failed`/`None`. An
/// undecodable `gc/state` throws `CORRUPTED_DATA` out of the lease phase after the very read that arms.
TEST(CASGCLog, NonTransientFailureCoincidingWithTeardownStaysFailed)
{
    auto backend = std::make_shared<ArmAfterReadBackend>();
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    store->setCasRetrySleepForTest([](uint64_t) {});
    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, std::chrono::seconds(1), "test::gc", "ca",
        [&](const Rec & r) { rows.push_back(r); });

    {
        /// `gc/state` does not exist until a round writes it, so the undecodable value is planted,
        /// not substituted: the lease phase's own decode is what must fail.
        DB::Cas::tests::OperationForTest raw_op(*backend);
        const auto current = (*raw_op).read(store->layout().gcStateKey(), Retry::once());
        const WriteResult planted = current
            ? (*raw_op).replace(store->layout().gcStateKey(), "not a gc state", current->etag, Retry::once())
            : (*raw_op).create(store->layout().gcStateKey(), "not a gc state", Retry::once());
        ASSERT_TRUE(std::holds_alternative<Committed>(planted));
    }
    backend->arm_key = store->layout().gcStateKey();
    backend->on_read = [&store] { store->beginTeardown(); };
    EXPECT_THROW(sched.runOneRoundNow(Rec::Trigger::Manual), DB::Exception);

    const std::vector<Rec> round_rows = roundRowsOnly(rows);
    ASSERT_EQ(round_rows.size(), 2u);
    EXPECT_EQ(statusOf(round_rows[1]), "Failed")
        << "a bug that coincides with a restart is not masked as a cancellation";
    EXPECT_EQ(round_rows[1].error_code, DB::ErrorCodes::CORRUPTED_DATA);
}

namespace
{

/// Counts the `LIST` of `blob-intents/` as an S3 `ListObjects`, the counter a phase row of an S3 pool carries.
class IntentListCountingBackend : public InMemoryBackend
{
public:
    RawListPage list(const String & prefix, const String & cursor, size_t limit, TransportAccess & access) override
    {
        if (prefix.ends_with("/blob-intents/"))
            ProfileEvents::increment(ProfileEvents::S3ListObjects);
        return InMemoryBackend::list(prefix, cursor, limit, access);
    }
};

}

/// The keys of the same round that only the engine records: the round sealed coverage over exactly the logs it folded
/// (`ref_logs_accounted == ref_logs_applied`), and the grouping and deltas of the fold.
TEST(CASGCLog, FoldingRoundRecordsTheFoldIdentities)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
    const RootNamespace ns{"srv1/tbl"};
    publishPart(store, ns.string(), "all_0_0_0", "hello-cas-gc-phases");
    store->dropRef(ns, "all_0_0_0");
    store->renewWatermarkOnce();

    std::map<GcPhase, std::map<String, UInt64>> recorded;
    Gc gc(store, DB::UInt128{78});
    gc.setPhaseSink([&](const GcPhaseRecord & rec) { recorded[rec.kind] = rec.metrics; });
    ASSERT_TRUE(gc.runRegularRound().acquired_lease);

    const auto & ref_group = recorded.at(GcPhase::GroupRefObjects);
    EXPECT_EQ(ref_group.at(GcKey::is_ref_folding_aborted), 0u);
    EXPECT_GT(ref_group.at(GcKey::namespaces_with_ref_objects), 0u);
    const auto & intake = recorded.at(GcPhase::ReadRefChanges);
    EXPECT_EQ(intake.at(GcKey::ref_logs_accounted), intake.at(GcKey::ref_logs_applied));
    EXPECT_GT(intake.at(GcKey::ref_logs_applied), 0u);
    EXPECT_GT(intake.at(GcKey::deltas_emitted), 0u);
}

/// The intent sweep's `LIST` and its counts are in its own phase row and in no other row of the round.
TEST(CASGcIntents, IntentSweepListIsMeasuredInItsOwnPhaseOnly)
{
    /// Phase rows carry the thread's `ProfileEvents` only on a thread with a `ThreadStatus`.
    DB::ThreadStatus * const saved_thread = DB::current_thread;
    DB::current_thread = nullptr;
    SCOPE_EXIT({ DB::current_thread = saved_thread; });
    DB::ThreadStatus thread_status;

    auto backend = std::make_shared<IntentListCountingBackend>();
    auto store = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
    publishPart(store, "srv1/tbl", "all_0_0_0", "hello-intent-sweep");
    store->dropRef(RootNamespace{"srv1/tbl"}, "all_0_0_0");
    store->renewWatermarkOnce();
    {
        /// An intent with no row, so the page lists and nominates one key.
        const BlobRef orphan{BlobHashAlgo::CityHash128, BlobDigest::fromU128(u128Of("orphan-of-the-sweep"))};
        const String key = store->layout().blobIntentKey(orphan, *canonicalIdentity(Dialect::Emulated, "900001"));
        DB::Cas::tests::OperationForTest op(*backend);
        ASSERT_TRUE(std::holds_alternative<Committed>((*op).create(key, blobIntentRecord(), Retry::standard())));
    }

    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, std::chrono::seconds(1), "test::gc", "ca",
        [&](const Rec & r) { rows.push_back(r); });
    ASSERT_TRUE(sched.runOneRoundNow(Rec::Trigger::Manual).acquired_lease);

    const auto sweep = metricsOf(rows, 0, gcPhaseName(GcPhase::ListDeletionIntents));
    EXPECT_EQ(sweep.at(GcKey::intent_keys_listed), 1u);
    EXPECT_EQ(sweep.at(GcKey::blobs_nominated), 1u);
    EXPECT_EQ(sweep.at(GcKey::intent_keys_unparsed), 0u);

    std::map<String, UInt64> lists_by_phase;
    for (const Rec & r : rows)
        if (r.event_type == Rec::EventType::PhaseFinish)
            if (const auto it = r.profile_events.find("S3ListObjects"); it != r.profile_events.end())
                lists_by_phase[r.phase] += it->second;
    EXPECT_EQ(lists_by_phase, (std::map<String, UInt64>{{gcPhaseName(GcPhase::ListDeletionIntents), 1}}));
}

/// The engine names the kind of round each phase ran in: a rebuild between two folding rounds numbers its phases by
/// the rebuild's list, whoever started it.
TEST(CASGCLog, PhaseRecordsNameTheRoundKindTheyRanIn)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
    publishPart(store, "srv1/tbl", "all_0_0_0", "hello-cas-gc-round-kind");
    store->renewWatermarkOnce();

    std::vector<GcRoundKind> kinds;
    Gc gc(store, DB::UInt128{80});
    gc.setPhaseSink([&](const GcPhaseRecord & rec) { kinds.push_back(rec.round_kind); });
    ASSERT_TRUE(gc.runRegularRound().acquired_lease);
    const size_t folding = kinds.size();
    const RebuildReport rebuilt = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rebuilt.performed) << rebuilt.refusal;
    const size_t rebuild_end = kinds.size();
    store->renewWatermarkOnce();
    ASSERT_TRUE(gc.runRegularRound().acquired_lease);

    ASSERT_GT(folding, 0u);
    ASSERT_GT(rebuild_end, folding);
    ASSERT_GT(kinds.size(), rebuild_end);
    for (size_t i = 0; i < kinds.size(); ++i)
        EXPECT_EQ(kinds[i], i >= folding && i < rebuild_end ? GcRoundKind::Rebuild : GcRoundKind::Folding) << i;
}

/// A one-page `blob-intents/` prefix is swept whole in one round, so the next round starts again from the first key.
TEST(CASGcIntents, OnePageIntentSweepRecordsThatItWrapped)
{
    auto backend = std::make_shared<IntentListCountingBackend>();
    auto store = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
    publishPart(store, "srv1/tbl", "all_0_0_0", "hello-intent-sweep");
    store->dropRef(RootNamespace{"srv1/tbl"}, "all_0_0_0");
    store->renewWatermarkOnce();
    {
        const BlobRef orphan{BlobHashAlgo::CityHash128, BlobDigest::fromU128(u128Of("orphan-of-the-sweep"))};
        const String key = store->layout().blobIntentKey(orphan, *canonicalIdentity(Dialect::Emulated, "900001"));
        DB::Cas::tests::OperationForTest op(*backend);
        ASSERT_TRUE(std::holds_alternative<Committed>((*op).create(key, blobIntentRecord(), Retry::standard())));
    }

    std::optional<std::map<String, UInt64>> sweep;
    Gc gc(store, DB::UInt128{79});
    gc.setPhaseSink([&](const GcPhaseRecord & rec)
    {
        if (rec.kind == GcPhase::ListDeletionIntents)
            sweep = rec.metrics;
    });
    ASSERT_TRUE(gc.runRegularRound().acquired_lease);
    ASSERT_TRUE(sweep.has_value());
    EXPECT_EQ(sweep->at(GcKey::intent_keys_listed), 1u);
    EXPECT_EQ(sweep->at(GcKey::is_intent_sweep_wrapped), 1u);
}

/// The table's columns, names and types, in order. A change here rotates the table on upgrade.
TEST(CASGCLog, ColumnsAreTheGoldenList)
{
    const DB::ColumnsDescription columns = DB::ContentAddressedGarbageCollectionLogElement::getColumnsDescription();
    std::vector<String> actual;
    for (const auto & column : columns)
        actual.push_back(column.name + " " + column.type->getName());
    const std::vector<String> expected = {
        "hostname LowCardinality(String)",
        "event_date Date",
        "event_time DateTime",
        "event_time_microseconds DateTime64(6)",
        "query_id String",
        "thread_id UInt64",
        "thread_name String",
        "event_type LowCardinality(String)",
        "phase_number UInt8",
        "phase LowCardinality(String)",
        "status LowCardinality(String)",
        "error_code Int32",
        "error String",
        "duration_microseconds UInt64",
        "disk_name LowCardinality(String)",
        "server_root_id LowCardinality(String)",
        "gc_id String",
        "gc_round_attempt_id String",
        "gc_round_number UInt64",
        "gc_generation Nullable(UInt64)",
        "trigger LowCardinality(String)",
        "blobs_newly_condemned UInt64",
        "blobs_scheduled_for_deletion UInt64",
        "blobs_deleted UInt64",
        "blobs_already_absent UInt64",
        "blobs_replaced UInt64",
        "blobs_spared UInt64",
        "blob_delete_failures UInt64",
        "blob_deletes_answered UInt64",
        "manifests_deleted UInt64",
        "mounts_fenced UInt64",
        "anomalies UInt64",
        "is_deletion_suppressed UInt8",
        "namespaces_held UInt64",
        "namespaces_in_frontier UInt64",
        "namespaces_proven UInt64",
        "blobs_pending_delete UInt64",
        "phase_metrics Map(LowCardinality(String), UInt64)",
        "ProfileEvents Map(LowCardinality(String), UInt64)",
    };
    EXPECT_EQ(actual, expected);
    EXPECT_TRUE(DB::ContentAddressedGarbageCollectionLogElement::getNamesAndAliases().empty());
}

namespace
{

/// `count` parts of one blob each, all dropped, so the next round condemns every blob. Returns the blob keys.
std::vector<String> seedGarbageBlobs(const PoolPtr & store, size_t count)
{
    const RootNamespace ns{"srv1/tbl"};
    std::vector<String> keys;
    for (size_t i = 0; i < count; ++i)
    {
        const String payload = fmt::format("pool-attributed-blob-{}", i);
        const String ref = fmt::format("all_{}_{}_0", i, i);
        publishPart(store, ns.string(), ref, payload);
        store->dropRef(ns, ref);
        keys.push_back(store->layout().blobKey(BlobRef{BlobHashAlgo::CityHash128, BlobDigest::fromU128(u128Of(payload))}));
    }
    store->renewWatermarkOnce();
    return keys;
}

PoolPtr openPoolWithIoConcurrency(const std::shared_ptr<DB::Cas::tests::CountingBackend> & backend, size_t io_concurrency)
{
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0};
    config.gc_io_concurrency = io_concurrency;
    return Pool::open(backend, config);
}

uint64_t headsOf(const DB::Cas::tests::CountingBackend & backend, const std::vector<String> & keys)
{
    uint64_t total = 0;
    for (const String & key : keys)
        total += backend.headCount(key);
    return total;
}

/// Adds `S3HeadObject` for each blob `HEAD` on the thread that sends it, so a test can check
/// that a round's rows count a `HEAD` sent from an I/O worker.
template <typename Base>
class BlobHeadEventBackend : public Base
{
public:
    std::optional<DB::Cas::Backend::RawMeta> head(const String & key, DB::Cas::TransportAccess & access) override
    {
        if (classifyCasObject(key, "p") == CasObject::Blob)
            ProfileEvents::increment(ProfileEvents::S3HeadObject);
        return Base::head(key, access);
    }
};

uint64_t blobHeadEvents(const std::map<String, UInt64> & events)
{
    const auto it = events.find("S3HeadObject");
    return it == events.end() ? 0 : it->second;
}

const Rec * lastRowOf(const std::vector<Rec> & rows, Rec::EventType type, const String & phase = {})
{
    for (auto it = rows.rbegin(); it != rows.rend(); ++it)
        if (it->event_type == type && it->phase == phase)
            return &*it;
    return nullptr;
}

constexpr size_t kSeededBlobs = 64;

}

/// The `HEAD`s a manual round's I/O workers send are in its `Finish` row and in the phase that sent them.
TEST(CASGCLog, ManualRoundCountsPoolWorkInProfileEvents)
{
    auto backend = std::make_shared<BlobHeadEventBackend<DB::Cas::tests::CountingBackend>>();
    auto store = openPoolWithIoConcurrency(backend, 8);
    const std::vector<String> blob_keys = seedGarbageBlobs(store, kSeededBlobs);

    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, std::chrono::seconds(1), "test::gc", "ca",
        [&](const Rec & r) { rows.push_back(r); });

    uint64_t round_heads = 0;
    String query_id;
    DB::Cas::tests::onKillableQueryThread([&](DB::Cas::tests::CasKillableQuery &)
    {
        query_id = String(DB::CurrentThread::getQueryId());
        const uint64_t heads_before = headsOf(*backend, blob_keys);
        const RoundReport report = sched.runOneRoundNow(Rec::Trigger::Manual);
        round_heads = headsOf(*backend, blob_keys) - heads_before;
        EXPECT_EQ(report.candidates, kSeededBlobs);
    });
    ASSERT_GE(round_heads, kSeededBlobs) << "the round must HEAD every seeded blob";
    ASSERT_FALSE(query_id.empty());
    for (const Rec & r : rows)
        EXPECT_EQ(r.query_id, query_id) << "every row of a manual round names its query";

    const Rec * fin = lastRowOf(rows, Rec::EventType::RoundFinish);
    ASSERT_NE(fin, nullptr);
    EXPECT_EQ(blobHeadEvents(fin->profile_events), round_heads);

    const Rec * reduce = lastRowOf(rows, Rec::EventType::PhaseFinish, gcPhaseName(GcPhase::ReduceBlobReferences));
    ASSERT_NE(reduce, nullptr);
    EXPECT_EQ(blobHeadEvents(reduce->profile_events), round_heads);
}

namespace
{

/// Collects the rows a scheduler emits on its own thread and waits for the next `Finish` row.
struct RowSink
{
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<Rec> rows;

    DB::Cas::GcRoundLogger logger()
    {
        return [this](const Rec & r)
        {
            {
                std::lock_guard lock(mutex);
                rows.push_back(r);
            }
            cv.notify_all();
        };
    }

    /// Waits until `count` `Finish` rows were emitted. The bound only turns a hang into a failure.
    bool waitForFinishRows(size_t count)
    {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, std::chrono::seconds(60), [&]
        {
            return static_cast<size_t>(std::count_if(rows.begin(), rows.end(),
                [](const Rec & r) { return r.event_type == Rec::EventType::RoundFinish; })) >= count;
        });
    }

    std::vector<Rec> snapshot()
    {
        std::lock_guard lock(mutex);
        return rows;
    }
};

/// An interval no test reaches, so a scheduler runs only the rounds a test requests.
constexpr std::chrono::seconds kRequestedRoundsOnly{3600};

}

/// The `HEAD`s a scheduled round's I/O workers send are in its `Finish` row and in the phase that sent them.
TEST(CASGCLog, ScheduledRoundCountsPoolWorkInProfileEvents)
{
    auto backend = std::make_shared<BlobHeadEventBackend<DB::Cas::tests::CountingBackend>>();
    auto store = openPoolWithIoConcurrency(backend, 8);
    const std::vector<String> blob_keys = seedGarbageBlobs(store, kSeededBlobs);

    RowSink sink;
    DB::Cas::CasGcScheduler sched(
        store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger(), getContext().context);
    const uint64_t heads_before = headsOf(*backend, blob_keys);
    sched.start();
    sched.requestRoundSoon();
    ASSERT_TRUE(sink.waitForFinishRows(1));
    sched.stop("test");
    const uint64_t round_heads = headsOf(*backend, blob_keys) - heads_before;
    ASSERT_GE(round_heads, kSeededBlobs) << "the round must HEAD every seeded blob";

    const std::vector<Rec> rows = sink.snapshot();
    const Rec * fin = lastRowOf(rows, Rec::EventType::RoundFinish);
    ASSERT_NE(fin, nullptr);
    EXPECT_EQ(fin->trigger, Rec::Trigger::Scheduled);
    EXPECT_TRUE(fin->query_id.empty()) << "a scheduled round runs for no query";
    EXPECT_EQ(fin->blobs_newly_condemned, kSeededBlobs);
    EXPECT_EQ(blobHeadEvents(fin->profile_events), round_heads);

    const Rec * reduce = lastRowOf(rows, Rec::EventType::PhaseFinish, gcPhaseName(GcPhase::ReduceBlobReferences));
    ASSERT_NE(reduce, nullptr);
    EXPECT_EQ(blobHeadEvents(reduce->profile_events), round_heads);
}

namespace
{

/// Adds `S3GetObject` for each `GET` on the thread that sends it.
class GetEventBackend : public DB::Cas::tests::CountingBackend
{
public:
    std::optional<DB::Cas::Backend::Raw> read(const String & key, DB::Cas::TransportAccess & access) override
    {
        ProfileEvents::increment(ProfileEvents::S3GetObject);
        return CountingBackend::read(key, access);
    }
};

/// The `ReadRefChanges` row of the first round over a pool with `kSeededBlobs` dropped parts.
void runFirstIntake(size_t io_concurrency, Rec & out)
{
    auto backend = std::make_shared<GetEventBackend>();
    auto store = openPoolWithIoConcurrency(backend, io_concurrency);
    (void)seedGarbageBlobs(store, kSeededBlobs);

    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, kRequestedRoundsOnly, "test::gc", "ca", [&](const Rec & r) { rows.push_back(r); });
    DB::Cas::tests::onKillableQueryThread([&](DB::Cas::tests::CasKillableQuery &)
    {
        EXPECT_TRUE(sched.runOneRoundNow(Rec::Trigger::Manual).acquired_lease);
    });

    const Rec * intake = lastRowOf(rows, Rec::EventType::PhaseFinish, gcPhaseName(GcPhase::ReadRefChanges));
    ASSERT_NE(intake, nullptr);
    out = *intake;
}

}

/// The intake sends the same `GET`s whether the round thread or the I/O workers send them, and its row counts them all.
TEST(CASGCLog, IntakeRowCountsTheSameGetsAtIoConcurrencyOneAndEight)
{
    Rec one;
    Rec eight;
    ASSERT_NO_FATAL_FAILURE(runFirstIntake(1, one));
    ASSERT_NO_FATAL_FAILURE(runFirstIntake(8, eight));

    EXPECT_EQ(one.phase_metrics.at(GcKey::manifest_reads_ahead), 0u);
    EXPECT_GT(eight.phase_metrics.at(GcKey::manifest_reads_ahead), 0u) << "no worker read a manifest";
    EXPECT_GT(eight.phase_metrics.at(GcKey::ref_log_reads_ahead), 0u) << "no worker read a ref log";

    ASSERT_TRUE(one.profile_events.contains("S3GetObject"));
    ASSERT_TRUE(eight.profile_events.contains("S3GetObject"));
    EXPECT_GE(one.profile_events.at("S3GetObject"), kSeededBlobs) << "the intake reads the manifest of every part";
    EXPECT_EQ(eight.profile_events.at("S3GetObject"), one.profile_events.at("S3GetObject"));
}

/// Two disks' scheduled rounds that overlap each count only their own pool's requests. Disk A's round is held
/// inside its fold while disk B runs a whole round.
TEST(CASGCLog, TwoSchedulersDoNotMixRoundCounters)
{
    auto backend_a = std::make_shared<BlobHeadEventBackend<DB::Cas::tests::GetHookBackend>>();
    auto backend_b = std::make_shared<BlobHeadEventBackend<DB::Cas::tests::GetHookBackend>>();
    auto store_a = openPoolWithIoConcurrency(backend_a, 8);
    auto store_b = openPoolWithIoConcurrency(backend_b, 8);
    /// Different counts, so counters that crossed between the disks cannot match by coincidence.
    const std::vector<String> keys_a = seedGarbageBlobs(store_a, kSeededBlobs);
    const std::vector<String> keys_b = seedGarbageBlobs(store_b, kSeededBlobs / 2);

    RowSink sink_a;
    RowSink sink_b;
    DB::Cas::CasGcScheduler sched_a(store_a, kRequestedRoundsOnly, "test::gc_a", "a", sink_a.logger(), getContext().context);
    DB::Cas::CasGcScheduler sched_b(store_b, kRequestedRoundsOnly, "test::gc_b", "b", sink_b.logger(), getContext().context);
    const uint64_t heads_a_before = headsOf(*backend_a, keys_a);
    const uint64_t heads_b_before = headsOf(*backend_b, keys_b);

    backend_a->holdGet([](const String & key) { return key.find("/cas/manifests/") != String::npos; });
    /// Declared after the schedulers, so a failed wait releases the hold before their `stop` joins the round.
    SCOPE_EXIT({ backend_a->releaseHeldGet(); });
    sched_a.start();
    sched_b.start();
    sched_a.requestRoundSoon();
    backend_a->waitForHeldGet();
    sched_b.requestRoundSoon();
    ASSERT_TRUE(sink_b.waitForFinishRows(1));
    EXPECT_EQ(sink_a.snapshot().back().event_type, Rec::EventType::PhaseFinish) << "disk A's round must still be open";
    backend_a->releaseHeldGet();
    ASSERT_TRUE(sink_a.waitForFinishRows(1));
    sched_a.stop("test");
    sched_b.stop("test");

    const uint64_t heads_a = headsOf(*backend_a, keys_a) - heads_a_before;
    const uint64_t heads_b = headsOf(*backend_b, keys_b) - heads_b_before;
    ASSERT_GE(heads_a, kSeededBlobs);
    ASSERT_GE(heads_b, kSeededBlobs / 2);
    const std::vector<Rec> rows_a = sink_a.snapshot();
    const std::vector<Rec> rows_b = sink_b.snapshot();
    ASSERT_NE(lastRowOf(rows_a, Rec::EventType::RoundFinish), nullptr);
    ASSERT_NE(lastRowOf(rows_b, Rec::EventType::RoundFinish), nullptr);
    EXPECT_EQ(blobHeadEvents(lastRowOf(rows_a, Rec::EventType::RoundFinish)->profile_events), heads_a);
    EXPECT_EQ(blobHeadEvents(lastRowOf(rows_b, Rec::EventType::RoundFinish)->profile_events), heads_b);
}

/// A round on a thread without a `ThreadStatus` creates no thread group and reports no `ProfileEvents`.
TEST(CASGCLog, RoundWithoutThreadStatusHasEmptyProfileEvents)
{
    auto backend = std::make_shared<DB::Cas::tests::CountingBackend>();
    auto store = openPoolWithIoConcurrency(backend, 8);
    (void)seedGarbageBlobs(store, 8);

    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, kRequestedRoundsOnly, "test::gc", "ca", [&](const Rec & r) { rows.push_back(r); }, getContext().context);
    ASSERT_NO_THROW(DB::Cas::tests::onThread(false, [&]
    {
        ASSERT_FALSE(DB::CurrentThread::isInitialized());
        EXPECT_EQ(sched.runOneRoundNow(Rec::Trigger::Manual).candidates, 8u);
    }));

    ASSERT_NE(lastRowOf(rows, Rec::EventType::RoundFinish), nullptr);
    for (const Rec & r : rows)
        EXPECT_TRUE(r.profile_events.empty()) << "row " << r.phase << " has ProfileEvents";
}

namespace
{

/// Refuses the first `gc/state` write that moves the generation forward, so the armed round throws `ABORTED`
/// after its fold sent every candidate `HEAD`. A refusal and not a throw, for the reason given at
/// `StateCommitRefusingBackend`.
class StateCommitRefusingCountingBackend : public DB::Cas::tests::CountingBackend
{
public:
    std::expected<String, RawConflict> write(
        const String & key, const String & bytes, const std::optional<String> & expected_value,
        TransportAccess & access) override
    {
        if (arm.load() && expected_value && key.ends_with("gc/state"))
        {
            const auto stored = InMemoryBackend::read(key, access);
            if (stored && decodeGcState(bytes).snap_generation > decodeGcState(stored->bytes).snap_generation)
            {
                arm.store(false);
                (void)InMemoryBackend::write(key, stored->bytes, stored->value, access);
                return std::unexpected(RawConflict{});
            }
        }
        return CountingBackend::write(key, bytes, expected_value, access);
    }
    std::atomic<bool> arm{false};
};

/// Records, from the scheduler's own thread, whether it is outside any thread group at each tick and at
/// each tick failure.
struct GroupProbe
{
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<bool> ungrouped_at_tick;
    std::vector<bool> ungrouped_at_failure;

    std::function<void()> recorder(std::vector<bool> & into)
    {
        return [this, &into]
        {
            {
                std::lock_guard lock(mutex);
                into.push_back(DB::CurrentThread::getGroup() == nullptr);
            }
            cv.notify_all();
        };
    }

    /// The bound only turns a hang into a failure.
    bool waitFor(const std::vector<bool> & of, size_t count)
    {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, std::chrono::seconds(60), [&] { return of.size() >= count; });
    }
};

}

/// A manual round that throws after its workers' `HEAD`s reports them in its `Finish` row and leaves the
/// query's thread group as it found it.
TEST(CASGCLog, ThrowingRoundKeepsPoolCountersAndLeavesTheGroup)
{
    auto backend = std::make_shared<BlobHeadEventBackend<StateCommitRefusingCountingBackend>>();
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0};
    config.gc_io_concurrency = 8;
    auto store = Pool::open(backend, config);
    const std::vector<String> blob_keys = seedGarbageBlobs(store, kSeededBlobs);

    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, kRequestedRoundsOnly, "test::gc", "ca", [&](const Rec & r) { rows.push_back(r); }, getContext().context);

    uint64_t round_heads = 0;
    DB::Cas::tests::onKillableQueryThread([&](DB::Cas::tests::CasKillableQuery & query)
    {
        const uint64_t heads_before = headsOf(*backend, blob_keys);
        backend->arm.store(true);
        EXPECT_THROW(sched.runOneRoundNow(Rec::Trigger::Manual), DB::Exception);
        round_heads = headsOf(*backend, blob_keys) - heads_before;
        EXPECT_EQ(DB::CurrentThread::getGroup(), query.group);
    });
    ASSERT_FALSE(backend->arm.load()) << "the refusal must have fired";
    ASSERT_GE(round_heads, kSeededBlobs);

    const Rec * fin = lastRowOf(rows, Rec::EventType::RoundFinish);
    ASSERT_NE(fin, nullptr);
    EXPECT_EQ(fin->error_code, DB::ErrorCodes::ABORTED);
    EXPECT_FALSE(fin->error.empty());
    EXPECT_EQ(blobHeadEvents(fin->profile_events), round_heads);
}

/// The scheduled variant: the round thread leaves the attempt's group when a round throws and when it
/// succeeds, and the next round counts only its own requests.
TEST(CASGCLog, ThrowingScheduledRoundKeepsPoolCountersAndLeavesTheGroup)
{
    auto backend = std::make_shared<BlobHeadEventBackend<StateCommitRefusingCountingBackend>>();
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0};
    config.gc_io_concurrency = 8;
    auto store = Pool::open(backend, config);
    const std::vector<String> blob_keys = seedGarbageBlobs(store, kSeededBlobs);

    RowSink sink;
    GroupProbe probe;
    DB::Cas::CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger(), getContext().context);
    sched.setBeforeTickLockHookForTest(probe.recorder(probe.ungrouped_at_tick));
    sched.setTickFailureHookForTest(probe.recorder(probe.ungrouped_at_failure));

    backend->arm.store(true);
    const uint64_t heads_before = headsOf(*backend, blob_keys);
    sched.start();
    sched.requestRoundSoon();
    ASSERT_TRUE(probe.waitFor(probe.ungrouped_at_failure, 1));
    const uint64_t heads_after_failure = headsOf(*backend, blob_keys);

    /// A successful round, then one more tick, whose hook runs after the successful round left the group.
    sched.requestRoundSoon();
    ASSERT_TRUE(sink.waitForFinishRows(2));
    const uint64_t heads_after_success = headsOf(*backend, blob_keys);
    sched.requestRoundSoon();
    ASSERT_TRUE(sink.waitForFinishRows(3));
    sched.stop("test");

    {
        std::lock_guard lock(probe.mutex);
        EXPECT_EQ(probe.ungrouped_at_failure, (std::vector<bool>{true}));
        EXPECT_EQ(probe.ungrouped_at_tick, (std::vector<bool>{true, true, true}));
    }

    std::vector<Rec> finishes;
    for (const Rec & r : sink.snapshot())
        if (r.event_type == Rec::EventType::RoundFinish)
            finishes.push_back(r);
    ASSERT_EQ(finishes.size(), 3u);
    EXPECT_EQ(finishes[0].error_code, DB::ErrorCodes::ABORTED);
    ASSERT_GE(heads_after_failure - heads_before, kSeededBlobs);
    EXPECT_EQ(blobHeadEvents(finishes[0].profile_events), heads_after_failure - heads_before);
    EXPECT_EQ(finishes[1].status, Rec::Status::Ok);
    EXPECT_EQ(blobHeadEvents(finishes[1].profile_events), heads_after_success - heads_after_failure);
}

/// A manual round's workers run in its query's group: after a kill, a worker whose candidate `HEAD` failed does
/// not reissue it, and the round fails with that `HEAD`'s error. Under a live query the same worker retries and
/// the round succeeds.
TEST(CASGCLog, CancelledManualRoundStopsWorkersThroughTheQueryGroup)
{
    for (const bool killed : {true, false})
    {
        SCOPED_TRACE(killed ? "killed query" : "live query");
        auto backend = std::make_shared<DB::Cas::tests::HeadHookBackend>();
        auto store = openPoolWithIoConcurrency(backend, 8);
        const std::vector<String> blob_keys = seedGarbageBlobs(store, kSeededBlobs);
        const String & hooked_key = blob_keys.front();

        std::vector<Rec> rows;
        DB::Cas::CasGcScheduler sched(
            store, kRequestedRoundsOnly, "test::gc", "ca", [&](const Rec & r) { rows.push_back(r); }, getContext().context);

        DB::ThreadGroupPtr worker_group;
        std::thread::id worker_thread;
        std::thread::id round_thread;
        DB::ThreadGroupPtr query_group;
        uint64_t hooked_heads = 0;
        bool round_threw = false;
        DB::Cas::tests::onKillableQueryThread([&](DB::Cas::tests::CasKillableQuery & query)
        {
            round_thread = std::this_thread::get_id();
            query_group = query.group;
            const uint64_t heads_before = backend->headCount(hooked_key);
            backend->failNextHeadWith(hooked_key, std::make_exception_ptr(Poco::TimeoutException("injected HEAD timeout")));
            backend->armOnHead(hooked_key, [&]
            {
                worker_group = DB::CurrentThread::getGroup();
                worker_thread = std::this_thread::get_id();
                if (killed)
                    query.kill();
            });
            try
            {
                (void)sched.runOneRoundNow(Rec::Trigger::Manual);
            }
            catch (...)
            {
                round_threw = true;
            }
            hooked_heads = backend->headCount(hooked_key) - heads_before;
            EXPECT_EQ(DB::CurrentThread::getGroup(), query.group);
        });

        ASSERT_NE(worker_group, nullptr) << "the hooked HEAD was never sent";
        EXPECT_NE(worker_thread, round_thread) << "the hooked HEAD must come from an I/O worker";
        EXPECT_EQ(worker_group, query_group);
        const Rec * fin = lastRowOf(rows, Rec::EventType::RoundFinish);
        ASSERT_NE(fin, nullptr);
        if (killed)
        {
            EXPECT_TRUE(round_threw);
            EXPECT_EQ(hooked_heads, 1u) << "the failed HEAD was reissued after the kill";
            EXPECT_NE(fin->error.find("injected HEAD timeout"), String::npos) << fin->error;
        }
        else
        {
            EXPECT_FALSE(round_threw);
            EXPECT_EQ(hooked_heads, 2u) << "positive control: a live query's worker retries";
            EXPECT_EQ(fin->status, Rec::Status::Ok);
        }
    }
}

/// `stop` while a scheduled round's worker is inside a request: `stop` returns after the worker finished, and
/// the attempt's thread group is released by then.
TEST(CASGCLog, StopDuringAScheduledRoundReleasesTheGroupAfterTheWorkers)
{
    auto backend = std::make_shared<DB::Cas::tests::GetHookBackend>();
    auto store = openPoolWithIoConcurrency(backend, 8);
    (void)seedGarbageBlobs(store, kSeededBlobs);

    RowSink sink;
    GroupProbe probe;
    std::atomic<std::thread::id> scheduler_thread;
    DB::Cas::CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger(), getContext().context);
    sched.setBeforeTickLockHookForTest([&] { scheduler_thread = std::this_thread::get_id(); });
    sched.setTickFailureHookForTest(probe.recorder(probe.ungrouped_at_failure));

    const auto is_manifest = [](const String & key) { return key.find("/cas/manifests/") != String::npos; };
    /// Written by the callback on the thread of the held request, before the hold; read after `held_cv`.
    std::mutex held_mutex;
    std::condition_variable held_cv;
    std::weak_ptr<DB::ThreadGroup> held_group;
    std::atomic<std::thread::id> held_thread;
    bool held_captured = false;
    std::atomic<bool> held_get_served{false};
    backend->armBeforeGet(is_manifest, [&]
    {
        {
            std::lock_guard lock(held_mutex);
            held_group = DB::CurrentThread::getGroup();
            held_thread = std::this_thread::get_id();
            held_captured = true;
        }
        held_cv.notify_all();
    });
    backend->armAfterGet(
        [&](const String & key, bool) { return is_manifest(key) && std::this_thread::get_id() == held_thread.load(); },
        [&] { held_get_served = true; });
    backend->holdGet(is_manifest);
    /// Declared after the scheduler, so a failed wait releases the hold before its `stop` joins the round.
    SCOPE_EXIT({ backend->releaseHeldGet(); });

    sched.start();
    sched.requestRoundSoon();
    {
        std::unique_lock lock(held_mutex);
        ASSERT_TRUE(held_cv.wait_for(lock, std::chrono::seconds(60), [&] { return held_captured; }));
    }
    backend->waitForHeldGet();
    ASSERT_NE(held_group.lock(), nullptr) << "the held request must run in the attempt's group";
    EXPECT_NE(held_thread.load(), scheduler_thread.load()) << "the held request must come from an I/O worker";

    std::thread stopper([&] { sched.stop("test"); });
    /// `stop` flips the state before it joins, so this sees the stop requested while the request is held.
    while (!sched.stopRequested())
        std::this_thread::yield();
    backend->releaseHeldGet();
    stopper.join();

    EXPECT_TRUE(held_get_served.load());
    EXPECT_TRUE(held_group.expired()) << "the attempt's group outlived the scheduler's stop";
    EXPECT_EQ(sink.waitForFinishRows(1), true);
    std::lock_guard lock(probe.mutex);
    for (const bool ungrouped : probe.ungrouped_at_failure)
        EXPECT_TRUE(ungrouped) << "the scheduler thread failed its tick inside the attempt's group";
}

/// The phase names, in the order a folding round runs them, then the rebuild's own. A rename here renames a published
/// value.
TEST(CASGCPhaseNames, PhasesInRunOrder)
{
    std::vector<String> names;
    for (const GcPhase phase : magic_enum::enum_values<GcPhase>())
    {
        EXPECT_EQ(String(gcPhaseName(phase)), String(magic_enum::enum_name(phase)));
        names.push_back(gcPhaseName(phase));
    }
    EXPECT_EQ(names, (std::vector<String>{
        "AcquireLease", "ReconcileNamespaceCatalog", "CheckMountLeases", "PlanFold", "LoadParentRuns", "GroupRefObjects",
        "LoadFoldState", "ReadRefChanges", "ListDeletionIntents", "ReduceBlobReferences", "WriteFoldSeal",
        "WritePoolStatistics", "DeleteScheduledBlobs", "CommitRound", "ReclaimUnusedGenerations", "DeleteRemovedPartManifests",
        "DeleteOrphanManifests", "DeleteRemovedNamespaceObjects", "DeleteFoldedRefObjects", "ReplayOwners"}));
}

namespace
{

/// The `phase_metrics` keys `system.cas_gc_log` and `system.cas_gc` publish. A rename here renames a published key;
/// the docs page of `system.cas_gc_log` lists the same keys.
const std::map<String, std::set<String>> kPublishedPhaseKeys = {
    {"AcquireLease", {}},
    {"ReconcileNamespaceCatalog", {"removing_rows_erased", "creating_rows_cancelled"}},
    {"CheckMountLeases", {"mounts_live", "mounts_released", "mounts_already_fenced"}},
    {"PlanFold", {"namespaces_changed", "ref_log_keys_listed", "ref_keys_listed"}},
    {"LoadParentRuns", {}},
    {"GroupRefObjects", {}},
    {"LoadFoldState", {}},
    {"ReadRefChanges", {"ref_logs_applied", "namespaces_with_folded_logs", "namespaces_newly_held", "namespace_removals_folded", "checkpoint_reads_ahead", "checkpoint_reads_ahead_used", "checkpoint_reads_inline", "checkpoint_wait_microseconds", "ref_log_reads_ahead", "ref_log_reads_ahead_used", "ref_log_reads_inline", "ref_log_wait_microseconds", "manifest_reads_ahead", "manifest_reads_ahead_used", "manifest_reads_inline", "manifest_wait_microseconds"}},
    {"ListDeletionIntents", {"intent_keys_listed", "blobs_nominated", "intent_keys_unparsed"}},
    {"ReduceBlobReferences", {"blob_deletes_decided", "intents_adopted", "blobs_spared_by_merge", "is_frontier_complete", "is_parent_unconfirmed", "candidate_head_takes", "pending_head_reads_issued", "pending_head_takes", "pending_head_hinted_at_settle", "spare_head_reads_ahead", "spare_head_reads_ahead_used", "spare_head_reads_inline", "spare_head_hinted_at_settle", "reduce_wait_microseconds", "retirements_matched"}},
    {"WriteFoldSeal", {"seal_bytes"}},
    {"WritePoolStatistics", {"statistics_bytes", "is_statistics_written", "gc_shards_without_counts", "is_blob_sums_known", "is_manifest_sums_known"}},
    {"DeleteScheduledBlobs", {"blob_delete_jobs_scheduled", "blob_delete_errors", "delete_chunks", "delete_chunk_jobs_failed", "delete_chunk_job_schedule_failures", "delete_blob_attempts_no_response", "delete_blob_keys_resent", "delete_blob_keys_per_chunk", "delete_blob_keys_ceiling", "delete_blob_throttle_answers", "delete_blob_wave_microseconds", "delete_intent_requests", "delete_intent_attempts", "delete_intent_keys_confirmed", "delete_intent_keys_per_chunk", "delete_intent_keys_ceiling", "delete_intent_size_reductions", "delete_intent_microseconds", "outcome_rows_dropped"}},
    {"CommitRound", {}},
    {"ReclaimUnusedGenerations", {"generations_reclaim_attempted", "objects_delete_attempted"}},
    {"DeleteRemovedPartManifests", {"manifest_deletes_attempted"}},
    {"DeleteOrphanManifests", {"manifest_keys_listed", "orphan_manifests_deleted", "manifests_undecodable", "orphan_manifests_retained"}},
    {"DeleteRemovedNamespaceObjects", {"namespaces_with_cleanup_evidence", "removed_namespace_pages", "removed_namespace_objects_listed", "removed_namespace_objects_deleted", "removed_namespace_objects_leaked", "is_time_budget_exhausted"}},
    {"DeleteFoldedRefObjects", {"ref_objects_planned", "ref_objects_deleted", "namespaces_skipped", "is_stopped_by_lease_move", "is_stopped_by_unverified_authority"}},
    {"ReplayOwners", {"namespaces_read", "gc_shards", "refs_committed", "precommits_live", "blob_references", "adopted_seal_generation", "is_forced", "is_baseline_absent"}},
};

/// The keys each phase records, published or not.
const std::map<String, std::set<String>> kRecordedPhaseKeys = {
    {"AcquireLease", {}},
    {"ReconcileNamespaceCatalog", {"removing_rows_erased", "creating_rows_cancelled"}},
    {"CheckMountLeases", {"mounts_live", "mounts_released", "mounts_already_fenced"}},
    {"PlanFold", {"namespaces_changed", "ref_log_keys_listed", "ref_keys_listed", "is_row_decision_due", "is_orphan_sweep_due", "is_orphan_sweep_waiting_for_clock", "removed_namespace_ref_lives_listed", "walk_plan_namespaces", "parent_namespaces_dropped", "listed_ref_lives_dropped", "listed_tails_dropped", "rounds_deferred_before"}},
    {"LoadParentRuns", {"parent_seal_runs"}},
    {"GroupRefObjects", {"namespaces_with_ref_objects", "is_ref_folding_aborted"}},
    {"LoadFoldState", {"parent_namespaces"}},
    {"ReadRefChanges", {"ref_logs_applied", "namespaces_with_folded_logs", "namespaces_newly_held", "namespace_removals_folded", "checkpoint_reads_ahead", "checkpoint_reads_ahead_used", "checkpoint_reads_inline", "checkpoint_wait_microseconds", "ref_log_reads_ahead", "ref_log_reads_ahead_used", "ref_log_reads_inline", "ref_log_wait_microseconds", "manifest_reads_ahead", "manifest_reads_ahead_used", "manifest_reads_inline", "manifest_wait_microseconds", "ref_logs_accounted", "deltas_emitted", "held_namespaces_not_listed", "namespaces_tail_advanced", "namespaces_tail_unchanged", "namespaces_tail_below_cursor", "catalog_rows", "is_catalog_empty", "quiet_namespaces_probed", "namespaces_unprobed_over_budget", "ref_log_absent_reads", "tombstones_crossed", "checkpoint_takes_waited", "checkpoint_between_takes_microseconds", "ref_log_takes_waited", "ref_log_between_takes_microseconds", "manifest_takes_waited", "manifest_between_takes_microseconds", "cold_cursor_resolves", "cold_cursor_resolve_microseconds"}},
    {"ListDeletionIntents", {"intent_keys_listed", "blobs_nominated", "intent_keys_unparsed", "is_intent_sweep_wrapped"}},
    {"ReduceBlobReferences", {"blob_deletes_decided", "intents_adopted", "blobs_spared_by_merge", "is_frontier_complete", "is_parent_unconfirmed", "candidate_head_takes", "pending_head_reads_issued", "pending_head_takes", "pending_head_hinted_at_settle", "spare_head_reads_ahead", "spare_head_reads_ahead_used", "spare_head_reads_inline", "spare_head_hinted_at_settle", "reduce_wait_microseconds", "retirements_matched", "gc_shards_carried", "intent_nominations_waiting", "read_ahead_blobs", "seal_blobs_condemned"}},
    {"WriteFoldSeal", {"seal_bytes", "seal_runs", "seal_namespaces"}},
    {"WritePoolStatistics", {"statistics_bytes", "is_statistics_written", "gc_shards_without_counts", "is_blob_sums_known", "is_manifest_sums_known", "is_parent_statistics_loaded"}},
    {"DeleteScheduledBlobs", {"blob_delete_jobs_scheduled", "blob_delete_errors", "delete_chunks", "delete_chunk_jobs_failed", "delete_chunk_job_schedule_failures", "delete_blob_attempts_no_response", "delete_blob_keys_resent", "delete_blob_keys_per_chunk", "delete_blob_keys_ceiling", "delete_blob_throttle_answers", "delete_blob_wave_microseconds", "delete_intent_requests", "delete_intent_attempts", "delete_intent_keys_confirmed", "delete_intent_keys_per_chunk", "delete_intent_keys_ceiling", "delete_intent_size_reductions", "delete_intent_microseconds", "outcome_rows_dropped"}},
    {"CommitRound", {"generations_visited", "retention_cursor_generation"}},
    {"ReclaimUnusedGenerations", {"generations_reclaim_attempted", "objects_delete_attempted", "is_deletion_suppressed"}},
    {"DeleteRemovedPartManifests", {"manifest_deletes_attempted", "delete_requests", "is_deletion_suppressed"}},
    {"DeleteOrphanManifests", {"manifest_keys_listed", "orphan_manifests_deleted", "manifests_undecodable", "is_manifest_page_listed", "is_manifest_sweep_wrapped", "is_deletion_suppressed", "orphan_manifests_skipped", "retained_no_coverage", "retained_hold", "retained_unconsumed_seal", "retained_tail_removal", "retained_work_budget"}},
    {"DeleteRemovedNamespaceObjects", {"namespaces_with_cleanup_evidence", "removed_namespace_objects_listed", "removed_namespace_objects_deleted", "removed_namespace_objects_leaked", "is_time_budget_exhausted", "is_deletion_suppressed", "removed_namespace_pages", "delete_requests"}},
    {"DeleteFoldedRefObjects", {"ref_objects_planned", "ref_objects_deleted", "namespaces_skipped", "is_stopped_by_lease_move", "is_stopped_by_unverified_authority", "is_deletion_suppressed"}},
    {"ReplayOwners", {"namespaces_read", "gc_shards", "refs_committed", "precommits_live", "blob_references", "adopted_seal_generation", "is_forced", "is_baseline_absent"}},
};

std::map<String, std::set<String>> declaredKeys(std::span<const char * const> (*keys_of)(GcPhase))
{
    std::map<String, std::set<String>> declared;
    for (const GcPhase phase : magic_enum::enum_values<GcPhase>())
    {
        std::set<String> & keys = declared[gcPhaseName(phase)];
        for (const char * key : keys_of(phase))
            keys.insert(key);
    }
    return declared;
}

}

TEST(CASGCPhaseNames, KeysOfEveryPhase)
{
    EXPECT_EQ(declaredKeys(&gcPublishedPhaseKeys), kPublishedPhaseKeys);
    EXPECT_EQ(declaredKeys(&gcPhaseKeys), kRecordedPhaseKeys);
}

/// The published keys are the keys of the rows of the phase-metrics table of the docs page, in both directions. A row may
/// name several keys. The test runs from the build directory or the repository root, so it looks for the page in the
/// current directory and its parents.
TEST(CASGCPhaseNames, PublishedKeysAreTheDocumentedOnes)
{
    namespace fs = std::filesystem;
    constexpr std::string_view page_path = "docs/en/operations/system-tables/cas_gc_log.md";
    fs::path dir = fs::current_path();
    while (!fs::exists(dir / page_path) && dir.has_parent_path() && dir != dir.parent_path())
        dir = dir.parent_path();
    std::ifstream page(dir / page_path);
    ASSERT_TRUE(page.is_open()) << page_path << " is not reachable from " << fs::current_path();

    std::map<String, std::set<String>> documented;
    for (const auto & [phase, keys] : kPublishedPhaseKeys)
        documented[phase];
    String line;
    bool in_section = false;
    while (std::getline(page, line))
    {
        if (line.starts_with("#"))
        {
            in_section = line.find("{#phase-metrics}") != String::npos;
            continue;
        }
        static const std::regex row(R"(^\| `(\w+)` \| ((?:`\w+`(?:, )?)+) \|)");
        static const std::regex key(R"(`(\w+)`)");
        std::smatch match;
        if (in_section && std::regex_search(line, match, row))
        {
            const String keys = match[2].str();
            for (std::sregex_iterator it(keys.begin(), keys.end(), key), end; it != end; ++it)
                documented[match[1].str()].insert((*it)[1].str());
        }
    }
    EXPECT_EQ(documented, declaredKeys(&gcPublishedPhaseKeys));
}

/// A folding round records every key declared for each phase it runs, and nothing else. A folding round runs every
/// phase but the rebuild's `ReplayOwners`.
TEST(CASGCLog, RecordedPhaseKeysAreTheDeclaredOnes)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
    const RootNamespace ns{"srv1/tbl"};
    publishPart(store, ns.string(), "all_0_0_0", "hello-cas-gc-recorded-keys");
    store->dropRef(ns, "all_0_0_0");
    store->renewWatermarkOnce();

    std::vector<GcPhaseRecord> records;
    Gc gc(store, DB::UInt128{77});
    gc.setPhaseSink([&](const GcPhaseRecord & rec) { records.push_back(rec); });
    for (int i = 0; i < 3; ++i)
    {
        ASSERT_TRUE(gc.runRegularRound({}, /*allow_steal*/ true).acquired_lease);
        store->renewWatermarkOnce();
    }

    std::set<String> phases_seen;
    for (const GcPhaseRecord & rec : records)
    {
        phases_seen.insert(rec.phase);
        std::set<String> declared;
        for (const char * key : gcPhaseKeys(rec.kind))
            declared.insert(key);
        std::set<String> recorded;
        for (const auto & [key, value] : rec.metrics)
            recorded.insert(key);
        EXPECT_EQ(recorded, declared) << rec.phase;
    }
    EXPECT_EQ(phases_seen.size(), magic_enum::enum_count<GcPhase>() - 1);
}

/// A `system.cas_gc_log` row carries exactly the published keys of its phase: every one, and no key recorded only for
/// tests.
TEST(CASGCLog, EmittedPhaseKeysAreTheDeclaredOnes)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto store = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
    const RootNamespace ns{"srv1/tbl"};
    publishPart(store, ns.string(), "all_0_0_0", "hello-cas-gc-phase-keys");
    store->dropRef(ns, "all_0_0_0");
    store->renewWatermarkOnce();

    std::vector<Rec> rows;
    DB::Cas::CasGcScheduler sched(
        store, std::chrono::seconds(1), "test::gc", "ca",
        [&](const Rec & r) { rows.push_back(r); });
    for (int i = 0; i < 3; ++i)
    {
        ASSERT_TRUE(sched.runOneRoundNow(Rec::Trigger::Manual).acquired_lease);
        store->renewWatermarkOnce();
    }

    std::set<String> phases_seen;
    for (const Rec & r : rows)
    {
        if (r.event_type != Rec::EventType::PhaseFinish)
            continue;
        const auto phase = magic_enum::enum_cast<GcPhase>(r.phase);
        ASSERT_TRUE(phase.has_value()) << r.phase;
        phases_seen.insert(r.phase);
        std::set<String> published;
        for (const char * key : gcPublishedPhaseKeys(*phase))
            published.insert(key);
        std::set<String> emitted;
        for (const auto & [key, value] : r.phase_metrics)
        {
            emitted.insert(key);
            EXPECT_TRUE(isPublishedPhaseKey(*phase, key)) << r.phase << ": " << key;
        }
        EXPECT_EQ(emitted, published) << r.phase;
    }
    EXPECT_FALSE(phases_seen.contains(gcPhaseName(GcPhase::ReplayOwners)));
    EXPECT_EQ(phases_seen.size(), magic_enum::enum_count<GcPhase>() - 1);
}
