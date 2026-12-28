#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <tuple>
#include <vector>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFoldSealFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasGcStateFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasBlobInDegree.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcPhaseNames.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcScheduler.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <IO/ReadBuffer.h>
#include <Common/Exception.h>
#include <Common/ProfileEvents.h>
#include <base/scope_guard.h>
#include <fmt/format.h>
#include "cas_test_helpers.h"

/// `SYSTEM CAS GC REBUILD` queues a request on the GC scheduler, and the scheduler's loop runs it as its next round
/// with trigger `Rebuild`, under its own identity, lease and heartbeat.

namespace ProfileEvents
{
extern const Event CASMountsFencedByGC;
extern const Event CASGCRoundsFailed;
extern const Event CASGCRoundsCancelled;
}

namespace DB::ErrorCodes
{
extern const int ABORTED;
extern const int BAD_ARGUMENTS;
extern const int CORRUPTED_DATA;
extern const int NETWORK_ERROR;
extern const int UNKNOWN_FORMAT_VERSION;
}

using namespace DB::Cas;
using namespace DB::Cas::tests;
using Rec = GcRoundLogRecord;

namespace
{

/// An interval no test reaches, so a scheduler runs only the rounds a test requests.
constexpr std::chrono::seconds kRequestedRoundsOnly{3600};
/// Bounds every wait: only turns a hang into a failure.
constexpr std::chrono::seconds kWaitBound{60};

const RootNamespace kNs{"test/rebuild_request@cas@"};

void publishPart(const PoolPtr & store, const RootNamespace & ns, const String & ref_name, const String & payload)
{
    ManifestEntry entry;
    entry.path = "f.bin";
    entry.placement = EntryPlacement::Blob;
    entry.ref = idOf(payload);
    entry.blob_size = payload.size();
    PartWriteInfo info;
    info.intended_ref = ns.string() + "/" + ref_name;
    auto build = store->beginPartWrite(info);
    const ManifestId id = build->stageManifest({entry});
    build->precommitAdd(ns, ref_name, id);
    build->putBlob(idOf(payload), BlobSource::fromString(payload));
    build->promote(ns, ref_name, build->buildId(), id);
}

/// One part whose blobs are `payloads`.
void publishPartOfBlobs(const PoolPtr & store, const RootNamespace & ns, const String & ref_name, const std::vector<String> & payloads)
{
    std::vector<ManifestEntry> entries;
    for (size_t i = 0; i < payloads.size(); ++i)
    {
        ManifestEntry entry;
        entry.path = "f" + std::to_string(i) + ".bin";
        entry.placement = EntryPlacement::Blob;
        entry.ref = idOf(payloads[i]);
        entry.blob_size = payloads[i].size();
        entries.push_back(std::move(entry));
    }
    PartWriteInfo info;
    info.intended_ref = ns.string() + "/" + ref_name;
    auto build = store->beginPartWrite(info);
    const ManifestId id = build->stageManifest(entries);
    build->precommitAdd(ns, ref_name, id);
    for (const String & payload : payloads)
        build->putBlob(idOf(payload), BlobSource::fromString(payload));
    build->promote(ns, ref_name, build->buildId(), id);
}

std::vector<String> payloadsNamed(const String & prefix, size_t count)
{
    std::vector<String> payloads;
    for (size_t i = 0; i < count; ++i)
        payloads.push_back(prefix + " " + std::to_string(i));
    return payloads;
}

/// Fails the commit of one generation: a conditional write of `gc/state` that installs `failed_generation`. A lease
/// renewal keeps the generation, so it passes.
class CommitOfGenerationFailsBackend final : public CountingBackend
{
public:
    std::atomic<uint64_t> failed_generation{0};
    String gc_state_key;

    std::expected<String, RawConflict> write(const String & key, const String & bytes,
                                             const std::optional<String> & expected_value,
                                             DB::Cas::TransportAccess & access) override
    {
        if (failed_generation && expected_value && key == gc_state_key
            && decodeGcState(bytes).snap_generation == failed_generation)
            throw std::runtime_error("CommitOfGenerationFailsBackend: the commit is lost");
        return CountingBackend::write(key, bytes, expected_value, access);
    }
};

/// Refuses the commit of one generation: `gc/state` is written again with its own bytes just before the conditional
/// write that installs `refused_generation`, so its token no longer matches. The lease in it stays the caller's.
class CommitOfGenerationIsRefusedBackend final : public CountingBackend
{
public:
    std::atomic<uint64_t> refused_generation{0};
    String gc_state_key;

    std::expected<String, RawConflict> write(const String & key, const String & bytes,
                                             const std::optional<String> & expected_value,
                                             DB::Cas::TransportAccess & access) override
    {
        if (refused_generation && expected_value && key == gc_state_key
            && decodeGcState(bytes).snap_generation == refused_generation)
        {
            const auto current = CountingBackend::read(key, access);
            EXPECT_TRUE(current && CountingBackend::write(key, current->bytes, current->value, access).has_value());
        }
        return CountingBackend::write(key, bytes, expected_value, access);
    }
};

std::optional<String> bytesAt(Backend & backend, const String & key)
{
    OperationForTest op(backend);
    if (const auto got = (*op).read(key, Retry::standard()))
        return got->bytes;
    return std::nullopt;
}

GcState stateOf(Backend & backend, const Layout & layout)
{
    return decodeGcState(*bytesAt(backend, layout.gcStateKey()));
}

void overwrite(Backend & backend, const String & key, const String & bytes)
{
    OperationForTest op(backend);
    if ((*op).head(key, Retry::standard()))
        ASSERT_EQ((*op).removeCurrent(key, Retry::standard()), Removal::Removed);
    ASSERT_TRUE(std::holds_alternative<Committed>((*op).create(key, bytes, Retry::standard())));
}

bool bodyReads(Backend & backend, const Layout & layout, const String & payload)
{
    const auto got = bytesAt(backend, layout.blobKey(idOf(payload)));
    return got.has_value() && got->ends_with(payload);
}

/// The source edges of every blob in the adopted baseline, keyed by the blob's payload as `payloads` names it.
std::map<String, int64_t> adoptedEdges(Backend & backend, const Layout & layout, const std::vector<String> & payloads)
{
    const GcState state = stateOf(backend, layout);
    const CasFoldSeal seal = decodeFoldSeal(*bytesAt(backend, layout.foldSealKey(state.snap_generation, state.snap_attempt)));
    std::map<String, String> payload_of;
    for (const String & payload : payloads)
        payload_of[layout.blobKey(idOf(payload))] = payload;
    OperationForTest op(backend);
    std::map<String, int64_t> edges;
    for (const RunRef & run : seal.blob_target_runs)
    {
        auto reader = openSourceEdgeRun(*op, run.key);
        SourceEdgeRecord rec;
        while (reader.next(rec))
            if (rec.marker == RunMarker::Edge)
            {
                const String key = layout.blobKey(rec.ref);
                const auto named = payload_of.find(key);
                ++edges[named != payload_of.end() ? named->second : key];
            }
    }
    return edges;
}

/// The rows a scheduler emits, collected on its round thread. `on_row` runs on that thread before the row is stored,
/// so it can hold the round at that row; set it before the scheduler starts.
struct RowSink
{
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<Rec> rows;
    std::function<void(const Rec &)> on_row;

    GcRoundLogger logger()
    {
        return [this](const Rec & r)
        {
            if (on_row)
                on_row(r);
            {
                std::lock_guard lock(mutex);
                rows.push_back(r);
            }
            cv.notify_all();
        };
    }

    static size_t finishes(const std::vector<Rec> & rows, std::optional<Rec::Trigger> trigger = std::nullopt)
    {
        return std::count_if(rows.begin(), rows.end(), [&](const Rec & r)
            { return r.event_type == Rec::EventType::RoundFinish && (!trigger || r.trigger == *trigger); });
    }

    bool waitForFinishes(size_t count, std::optional<Rec::Trigger> trigger = std::nullopt)
    {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, kWaitBound, [&] { return finishes(rows, trigger) >= count; });
    }

    std::vector<Rec> snapshot()
    {
        std::lock_guard lock(mutex);
        return rows;
    }

    /// The rows of the attempt whose `RoundFinish` is the last one with `trigger`.
    std::vector<Rec> lastAttemptOf(Rec::Trigger trigger)
    {
        const std::vector<Rec> all = snapshot();
        String attempt;
        for (const Rec & r : all)
            if (r.event_type == Rec::EventType::RoundFinish && r.trigger == trigger)
                attempt = r.gc_round_attempt_id;
        std::vector<Rec> result;
        for (const Rec & r : all)
            if (!attempt.empty() && r.gc_round_attempt_id == attempt)
                result.push_back(r);
        return result;
    }
};

const Rec & finishOf(const std::vector<Rec> & attempt)
{
    return attempt.back();
}

std::vector<String> phasesOf(const std::vector<Rec> & attempt)
{
    std::vector<String> phases;
    for (const Rec & r : attempt)
        if (r.event_type == Rec::EventType::PhaseFinish)
            phases.push_back(r.phase);
    return phases;
}

/// Holds the round thread at one point until the test releases it.
struct Gate
{
    std::mutex mutex;
    std::condition_variable cv;
    bool reached = false;
    bool released = false;

    void hold()
    {
        std::unique_lock lock(mutex);
        reached = true;
        cv.notify_all();
        cv.wait_for(lock, kWaitBound, [&] { return released; });
    }

    bool waitReached()
    {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, kWaitBound, [&] { return reached; });
    }

    void release()
    {
        {
            std::lock_guard lock(mutex);
            released = true;
        }
        cv.notify_all();
    }
};

bool isRebuildPhaseRow(const Rec & r, GcPhase phase)
{
    return r.trigger == Rec::Trigger::Rebuild && r.event_type == Rec::EventType::PhaseFinish && r.phase == gcPhaseName(phase);
}

/// Runs one requested round and waits for its `RoundFinish` row.
void requestedRound(CasGcScheduler & sched, RowSink & sink)
{
    const size_t before = RowSink::finishes(sink.snapshot());
    sched.requestRoundSoon();
    ASSERT_TRUE(sink.waitForFinishes(before + 1));
}

template <typename F>
DB::Exception refusalOf(F && f)
{
    try
    {
        f();
    }
    catch (const DB::Exception & e)
    {
        return e;
    }
    ADD_FAILURE() << "no refusal";
    return DB::Exception();
}

/// Runs `on_read` before every read it serves, except the reads `on_read` issues itself. Set `on_read` before a scheduler
/// starts.
class ReadHookBackend final : public CountingBackend
{
public:
    std::function<void(const String &)> on_read;

    std::optional<Raw> read(const String & key, DB::Cas::TransportAccess & access) override
    {
        if (on_read && !inside_hook)
        {
            inside_hook = true;
            try
            {
                on_read(key);
            }
            catch (...)
            {
                inside_hook = false;
                throw;
            }
            inside_hook = false;
        }
        return CountingBackend::read(key, access);
    }

private:
    static inline thread_local bool inside_hook = false;
};

bool journalHasWrites(const CountingBackend & backend)
{
    for (const JournalEntry & entry : backend.journal())
        if (entry.verb == JournalVerb::Write || entry.verb == JournalVerb::Remove || entry.verb == JournalVerb::RemoveMany
            || entry.verb == JournalVerb::Publish)
            return true;
    return false;
}

bool journalHasDeletes(const CountingBackend & backend)
{
    for (const JournalEntry & entry : backend.journal())
        if (entry.verb == JournalVerb::Remove || entry.verb == JournalVerb::RemoveMany)
            return true;
    return false;
}

}

/// The queued request runs as the loop's next round, under the scheduler's identity and lease, with the
/// phases of a regular round that a rebuild shares and no delete.
TEST(CASGcScheduler, RebuildRequestRunsAsTheNextRound)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPart(store, kNs, "a", "the blob of part a");

    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    sched.start();
    requestedRound(sched, sink);
    const GcState before = stateOf(*backend, layout);
    const String gc_id = sched.liveState().gc_id;
    ASSERT_EQ(u128ToHex(before.lease.owner), gc_id);

    backend->clearJournal();
    const RebuildRequestReport queued = sched.queueRebuild(/*force*/ true);
    EXPECT_EQ(queued.gc_id, gc_id);
    EXPECT_TRUE(queued.is_forced);
    ASSERT_TRUE(sink.waitForFinishes(1, Rec::Trigger::Rebuild));
    sched.stop("test");

    const std::vector<Rec> attempt = sink.lastAttemptOf(Rec::Trigger::Rebuild);
    ASSERT_FALSE(attempt.empty());
    EXPECT_EQ(attempt.front().event_type, Rec::EventType::RoundStart);
    for (const Rec & r : attempt)
    {
        EXPECT_EQ(r.trigger, Rec::Trigger::Rebuild) << r.phase;
        EXPECT_EQ(r.gc_id, gc_id) << r.phase;
    }
    EXPECT_EQ(phasesOf(attempt), (std::vector<String>{
        gcPhaseName(GcPhase::AcquireLease), gcPhaseName(GcPhase::ReconcileNamespaceCatalog), gcPhaseName(GcPhase::ReplayOwners),
        gcPhaseName(GcPhase::CheckMountLeases), gcPhaseName(GcPhase::WriteFoldSeal), gcPhaseName(GcPhase::WritePoolStatistics),
        gcPhaseName(GcPhase::CommitRound)}));
    std::vector<UInt8> phase_numbers;
    for (const Rec & r : attempt)
        if (r.event_type == Rec::EventType::PhaseFinish)
            phase_numbers.push_back(r.phase_number);
    EXPECT_EQ(phase_numbers, (std::vector<UInt8>{1, 2, 3, 4, 5, 6, 7})) << "the rebuild counts its own phases";
    const Rec & fin = finishOf(attempt);
    EXPECT_EQ(fin.status, Rec::Status::Ok) << fin.error;
    EXPECT_EQ(fin.gc_generation, stateOf(*backend, layout).snap_generation);

    const GcState after = stateOf(*backend, layout);
    EXPECT_EQ(after.lease.owner, before.lease.owner);
    EXPECT_GT(after.lease.seq, before.lease.seq);
    EXPECT_EQ(after.snap_attempt, after.lease.seq) << "the baseline is committed under the last reserved seq";
    EXPECT_GT(after.snap_generation, before.snap_generation);
    EXPECT_EQ(fin.gc_round_number, after.round);
    EXPECT_FALSE(journalHasDeletes(*backend)) << "the rebuild round sends no delete";
}

/// A server whose scheduler does not hold the lease refuses, names the holder and the holder's server
/// root, and writes nothing.
TEST(CASGCRebuildRound, NonLeaderRefusesAndWritesNothing)
{
    const uint64_t failed_before = ProfileEvents::global_counters[ProfileEvents::CASGCRoundsFailed];
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    publishPart(store, kNs, "a", "the blob of part a");

    RowSink sink_a;
    /// The follower runs only requested rounds and the leader ticks every second. A steal needs the lease frozen across
    /// two follower observations, and a leader round between the two moves it.
    CasGcScheduler leader(store, std::chrono::seconds(1), "test::gc_a", "ca", sink_a.logger());
    leader.start();
    ASSERT_TRUE(sink_a.waitForFinishes(1));
    const String leader_id = leader.liveState().gc_id;

    RowSink sink_b;
    CasGcScheduler follower(store, kRequestedRoundsOnly, "test::gc_b", "ca", sink_b.logger());
    follower.start();
    /// The follower reads the leader's statistics after its first round, before the second starts. A leader round
    /// between the two moves the lease, so the second does not steal.
    requestedRound(follower, sink_b);
    ASSERT_TRUE(sink_a.waitForFinishes(RowSink::finishes(sink_a.snapshot()) + 1));
    requestedRound(follower, sink_b);
    for (const Rec & r : sink_b.snapshot())
        if (r.event_type == Rec::EventType::RoundFinish)
            ASSERT_EQ(r.status, Rec::Status::NotLeader);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASGCRoundsFailed] - failed_before, 0u)
        << "`Ok` and `NotLeader` rounds are not failures";
    /// Stopping the leader can legitimately cancel a periodic round that is in flight, so the refusal is measured from here.
    leader.stop("test");
    const uint64_t failed_after_stop = ProfileEvents::global_counters[ProfileEvents::CASGCRoundsFailed];
    const uint64_t cancelled_after_stop = ProfileEvents::global_counters[ProfileEvents::CASGCRoundsCancelled];

    backend->clearJournal();
    const DB::Exception refusal = refusalOf([&] { follower.queueRebuild(/*force*/ true); });
    EXPECT_EQ(refusal.code(), DB::ErrorCodes::BAD_ARGUMENTS);
    EXPECT_NE(refusal.message().find(leader_id), String::npos) << refusal.message();
    EXPECT_NE(refusal.message().find("server root 'test'"), String::npos) << refusal.message();
    EXPECT_FALSE(journalHasWrites(*backend));
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASGCRoundsFailed], failed_after_stop) << "a refused request is not a round";
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASGCRoundsCancelled], cancelled_after_stop);
    follower.stop("test");
    EXPECT_EQ(RowSink::finishes(sink_b.snapshot(), Rec::Trigger::Rebuild), 0u);
}

/// During a long rebuild round, the heartbeat keeps a follower's loop from stealing the lease.
TEST(CASGCRebuildRound, FollowerDoesNotStealDuringALongRound)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    publishPart(store, kNs, "a", "the blob of part a");

    Gate gate;
    RowSink sink_a;
    sink_a.on_row = [&](const Rec & r)
    {
        if (isRebuildPhaseRow(r, GcPhase::ReconcileNamespaceCatalog))
            gate.hold();
    };
    /// Both intervals are one second. The leader's heartbeat pulses every quarter of its interval, so it moves between
    /// any two follower observations, which are one follower interval apart; a steal needs it frozen across them.
    CasGcScheduler leader(store, std::chrono::seconds(1), "test::gc_a", "ca", sink_a.logger());
    leader.start();
    requestedRound(leader, sink_a);
    ASSERT_EQ(finishOf(sink_a.snapshot()).status, Rec::Status::Ok);
    const String leader_id = leader.liveState().gc_id;

    leader.queueRebuild(/*force*/ true);
    ASSERT_TRUE(gate.waitReached());

    RowSink sink_b;
    CasGcScheduler follower(store, std::chrono::seconds(1), "test::gc_b", "ca", sink_b.logger());
    follower.start();
    /// The steal needs two ticks of the follower that see neither the lease nor the heartbeat move.
    ASSERT_TRUE(sink_b.waitForFinishes(3));
    follower.stop("test");
    gate.release();
    ASSERT_TRUE(sink_a.waitForFinishes(1, Rec::Trigger::Rebuild));
    leader.stop("test");

    for (const Rec & r : sink_b.snapshot())
        if (r.event_type == Rec::EventType::RoundFinish)
            EXPECT_EQ(r.status, Rec::Status::NotLeader) << "the follower took the lease during the rebuild round";
    EXPECT_EQ(finishOf(sink_a.lastAttemptOf(Rec::Trigger::Rebuild)).status, Rec::Status::Ok);
    EXPECT_EQ(u128ToHex(stateOf(*backend, store->layout()).lease.owner), leader_id);
}

/// The command on a scheduler that is not running refuses and names `SYSTEM CAS GC START`.
TEST(CASGCRebuildRequest, StoppedSchedulerRefusesNamingGcStart)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend);
    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    for (int started = 0; started < 2; ++started)
    {
        const DB::Exception refusal = refusalOf([&] { sched.queueRebuild(/*force*/ true); });
        EXPECT_EQ(refusal.code(), DB::ErrorCodes::BAD_ARGUMENTS);
        EXPECT_NE(refusal.message().find("SYSTEM CAS GC START"), String::npos) << refusal.message();
        sched.start();
        sched.stop("test");
    }
    EXPECT_TRUE(sink.snapshot().empty());
}

/// Without `FORCE` the command refuses a readable `gc/state`, and queues nothing.
TEST(CASGCRebuildRequest, ReadableStateWithoutForceRefuses)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    publishPart(store, kNs, "a", "the blob of part a");
    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    sched.start();
    requestedRound(sched, sink);

    const DB::Exception refusal = refusalOf([&] { sched.queueRebuild(/*force*/ false); });
    EXPECT_EQ(refusal.code(), DB::ErrorCodes::BAD_ARGUMENTS);
    EXPECT_NE(refusal.message().find("gc/state is readable; FORCE replaces a readable baseline"), String::npos)
        << refusal.message();
    requestedRound(sched, sink);
    sched.stop("test");
    EXPECT_EQ(RowSink::finishes(sink.snapshot(), Rec::Trigger::Rebuild), 0u);
}

/// A lease never held: on a pool with no `gc/state` the command queues without `FORCE`, and the round installs the
/// first baseline under the scheduler's identity.
TEST(CASGCRebuildRequest, AbsentStateIsQueuedWithoutForce)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPart(store, kNs, "a", "the blob of part a");
    ASSERT_FALSE(bytesAt(*backend, layout.gcStateKey()).has_value());

    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    sched.start();
    const RebuildRequestReport queued = sched.queueRebuild(/*force*/ false);
    EXPECT_FALSE(queued.is_forced);
    ASSERT_TRUE(sink.waitForFinishes(1, Rec::Trigger::Rebuild));
    EXPECT_EQ(finishOf(sink.lastAttemptOf(Rec::Trigger::Rebuild)).status, Rec::Status::Ok);
    const GcState state = stateOf(*backend, layout);
    EXPECT_EQ(u128ToHex(state.lease.owner), sched.liveState().gc_id);
    EXPECT_GE(state.snap_generation, 1u);

    requestedRound(sched, sink);
    sched.stop("test");
    EXPECT_EQ(finishOf(sink.snapshot()).trigger, Rec::Trigger::Scheduled);
    EXPECT_EQ(finishOf(sink.snapshot()).status, Rec::Status::Ok) << finishOf(sink.snapshot()).error;
}

/// A `gc/state` of a newer format is never replaced: the command refuses it, with and without `FORCE`.
TEST(CASGCRebuildRequest, NewerStateFormatRefuses)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPart(store, kNs, "a", "the blob of part a");
    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    sched.start();
    requestedRound(sched, sink);
    GcState newer = stateOf(*backend, layout);
    newer.header_generation = G_BUILD + 1;
    overwrite(*backend, layout.gcStateKey(), encodeGcState(newer));
    const String stored = *bytesAt(*backend, layout.gcStateKey());

    for (const bool force : {false, true})
    {
        const DB::Exception refusal = refusalOf([&] { sched.queueRebuild(force); });
        EXPECT_EQ(refusal.code(), DB::ErrorCodes::UNKNOWN_FORMAT_VERSION) << refusal.message();
    }
    sched.stop("test");
    EXPECT_EQ(RowSink::finishes(sink.snapshot(), Rec::Trigger::Rebuild), 0u);
    EXPECT_EQ(*bytesAt(*backend, layout.gcStateKey()), stored);
}

/// A `gc/state` below generation 4 is refused before anything is queued, with and without `FORCE`.
TEST(CASGCRebuildRequest, StateBelowGenerationFourRefuses)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPart(store, kNs, "a", "the blob of part a");
    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    sched.start();
    requestedRound(sched, sink);
    GcState older = stateOf(*backend, layout);
    older.header_generation = G_REF_CHAIN;
    overwrite(*backend, layout.gcStateKey(), encodeGcState(older));
    const String stored = *bytesAt(*backend, layout.gcStateKey());

    for (const bool force : {false, true})
    {
        const DB::Exception refusal = refusalOf([&] { sched.queueRebuild(force); });
        EXPECT_EQ(refusal.code(), DB::ErrorCodes::UNKNOWN_FORMAT_VERSION) << refusal.message();
        EXPECT_NE(refusal.message().find("gc/state is at generation 3 in a generation 4 pool"), String::npos)
            << refusal.message();
    }
    sched.stop("test");
    EXPECT_EQ(RowSink::finishes(sink.snapshot(), Rec::Trigger::Rebuild), 0u);
    EXPECT_EQ(*bytesAt(*backend, layout.gcStateKey()), stored);
}

/// An undecodable `gc/state` is queued without `FORCE`: the round replaces it under the scheduler's identity, and the
/// next round of the same scheduler is a regular one that commits.
TEST(CASGCRebuildRequest, UndecodableStateIsQueuedWithoutForce)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPart(store, kNs, "a", "the blob of part a");
    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    sched.start();
    requestedRound(sched, sink);
    const GcState adopted = stateOf(*backend, layout);
    overwrite(*backend, layout.gcStateKey(), "not a gc/state");

    const RebuildRequestReport queued = sched.queueRebuild(/*force*/ false);
    EXPECT_FALSE(queued.is_forced);
    ASSERT_TRUE(sink.waitForFinishes(1, Rec::Trigger::Rebuild));
    const Rec fin = finishOf(sink.lastAttemptOf(Rec::Trigger::Rebuild));
    EXPECT_EQ(fin.status, Rec::Status::Ok) << fin.error;
    EXPECT_TRUE(fin.gc_generation.has_value());
    const GcState rebuilt = stateOf(*backend, layout);
    EXPECT_EQ(u128ToHex(rebuilt.lease.owner), sched.liveState().gc_id);
    EXPECT_GT(rebuilt.snap_generation, adopted.snap_generation);
    EXPECT_EQ(fin.gc_round_number, rebuilt.round);

    requestedRound(sched, sink);
    sched.stop("test");
    EXPECT_EQ(finishOf(sink.snapshot()).trigger, Rec::Trigger::Scheduled);
    EXPECT_EQ(finishOf(sink.snapshot()).status, Rec::Status::Ok) << finishOf(sink.snapshot()).error;
    EXPECT_TRUE(bodyReads(*backend, layout, "the blob of part a"));
}

/// A `gc/state` the JSON reader rejects with its own parse code, not `CORRUPTED_DATA`, is as undecodable: a truncated
/// escape in a string, and an unknown field nested past the depth limit. `FORCE` queues it and the round replaces it.
TEST(CASGCRebuildRequest, StateWithAParseErrorOfItsOwnCodeIsRebuilt)
{
    for (const bool bad_escape : {true, false})
    {
        SCOPED_TRACE(bad_escape ? "truncated escape" : "nested too deep");
        auto backend = std::make_shared<CountingBackend>();
        auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
        const Layout & layout = store->layout();
        publishPart(store, kNs, "a", "the blob of part a");
        RowSink sink;
        CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
        sched.start();
        requestedRound(sched, sink);
        const GcState adopted = stateOf(*backend, layout);
        String text = encodeGcState(adopted);
        const String field = "\"manifest_sweep_cursor\":\"";
        const size_t at = text.find(field);
        ASSERT_NE(at, String::npos) << text;
        /// The reader rejects a `\u` escape with fewer than four bytes left in its line.
        if (bad_escape)
            text.replace(at + field.size(), text.find('\n', at) - at - field.size(), "\\u12");
        else
            text.insert(at, "\"nested\":" + String(5000, '[') + String(5000, ']') + ",");
        overwrite(*backend, layout.gcStateKey(), text);

        try
        {
            sched.queueRebuild(/*force*/ true);
        }
        catch (const DB::Exception & e)
        {
            ADD_FAILURE() << "the request was refused: " << e.message();
            sched.stop("test");
            continue;
        }
        ASSERT_TRUE(sink.waitForFinishes(1, Rec::Trigger::Rebuild));
        const Rec fin = finishOf(sink.lastAttemptOf(Rec::Trigger::Rebuild));
        EXPECT_EQ(fin.status, Rec::Status::Ok) << fin.error;
        const GcState rebuilt = stateOf(*backend, layout);
        EXPECT_GT(rebuilt.snap_generation, adopted.snap_generation);
        sched.stop("test");
    }
}

/// With `gc/state` absent on a pool with GC history, or undecodable, no server leads: the command queues on the server
/// it runs on, also on one that never led, and that server's round installs the baseline under its own identity.
TEST(CASGCRebuildRequest, LostStateIsQueuedOnAServerThatNeverLed)
{
    for (const bool garbage : {false, true})
    {
        SCOPED_TRACE(garbage ? "undecodable" : "absent");
        auto backend = std::make_shared<CountingBackend>();
        auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
        const Layout & layout = store->layout();
        publishPart(store, kNs, "a", "the blob of part a");
        RowSink sink_a;
        CasGcScheduler leader(store, kRequestedRoundsOnly, "test::gc_a", "ca", sink_a.logger());
        leader.start();
        requestedRound(leader, sink_a);
        const String leader_id = leader.liveState().gc_id;
        leader.stop("test");
        if (garbage)
        {
            overwrite(*backend, layout.gcStateKey(), "not a gc/state");
        }
        else
        {
            OperationForTest op(*backend);
            ASSERT_EQ((*op).removeCurrent(layout.gcStateKey(), Retry::standard()), Removal::Removed);
        }

        RowSink sink_b;
        CasGcScheduler other(store, kRequestedRoundsOnly, "test::gc_b", "ca", sink_b.logger());
        other.start();
        other.queueRebuild(/*force*/ false);
        ASSERT_TRUE(sink_b.waitForFinishes(1, Rec::Trigger::Rebuild));
        const Rec fin = finishOf(sink_b.lastAttemptOf(Rec::Trigger::Rebuild));
        EXPECT_EQ(fin.status, Rec::Status::Ok) << fin.error;
        const String other_id = other.liveState().gc_id;
        other.stop("test");
        ASSERT_NE(other_id, leader_id);
        EXPECT_EQ(u128ToHex(stateOf(*backend, layout).lease.owner), other_id);
        EXPECT_TRUE(bodyReads(*backend, layout, "the blob of part a"));
    }
}

/// A request whose tick finds the lease taken by another identity is dropped: the round declines the lease, writes a
/// `Skipped` row with trigger `Rebuild`, and the next tick runs a regular round.
TEST(CASGCRebuildRound, RequestWhoseTickFindsTheLeaseGoneIsDropped)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPart(store, kNs, "a", "the blob of part a");
    const UInt128 other = hexToU128("0000000000000000000000000000beef");

    std::atomic<bool> take_lease{false};
    ScopedLogCapture capture("test::gc", "warning");
    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    sched.setBeforeTickLockHookForTest([&]
    {
        if (!take_lease.exchange(false))
            return;
        GcState taken = stateOf(*backend, layout);
        taken.lease = GcLease{other, taken.lease.seq + 1};
        overwrite(*backend, layout.gcStateKey(), encodeGcState(taken));
    });
    sched.start();
    requestedRound(sched, sink);

    take_lease = true;
    sched.queueRebuild(/*force*/ true);
    ASSERT_TRUE(sink.waitForFinishes(1, Rec::Trigger::Rebuild));
    const Rec fin = finishOf(sink.lastAttemptOf(Rec::Trigger::Rebuild));
    EXPECT_EQ(fin.status, Rec::Status::NotLeader);
    EXPECT_NE(fin.error.find("another GC leader holds the lease"), String::npos) << fin.error;
    EXPECT_FALSE(fin.gc_generation.has_value());
    EXPECT_EQ(stateOf(*backend, layout).lease.owner, other);
    EXPECT_EQ(capture.count("the rebuild did not run, this server no longer holds the GC lease"), 1u) << capture.captured();

    requestedRound(sched, sink);
    sched.stop("test");
    EXPECT_EQ(finishOf(sink.snapshot()).trigger, Rec::Trigger::Scheduled) << "the request was kept";
    EXPECT_EQ(RowSink::finishes(sink.snapshot(), Rec::Trigger::Rebuild), 1u);
}

/// A request queued without `FORCE` over an undecodable `gc/state` whose tick finds the state healthy again refuses.
/// The refusal is `Failed`, not `NotLeader`: this server still holds the lease. It is refused before the round takes
/// the lease, so it is not counted in `CASGCRoundsFailed`.
TEST(CASGCRebuildRound, RequestWhoseTickFindsTheStateHealthyFails)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPart(store, kNs, "a", "the blob of part a");
    ScopedLogCapture capture("test::gc", "warning");
    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    std::atomic<bool> repair{false};
    String healthy_bytes;
    sched.setBeforeTickLockHookForTest([&]
    {
        if (repair.exchange(false))
            overwrite(*backend, layout.gcStateKey(), healthy_bytes);
    });
    sched.start();
    requestedRound(sched, sink);
    healthy_bytes = encodeGcState(stateOf(*backend, layout));
    overwrite(*backend, layout.gcStateKey(), "not a gc/state");

    repair = true;
    const uint64_t failed_before = ProfileEvents::global_counters[ProfileEvents::CASGCRoundsFailed];
    sched.queueRebuild(/*force*/ false);
    ASSERT_TRUE(sink.waitForFinishes(1, Rec::Trigger::Rebuild));
    const uint64_t failed_after = ProfileEvents::global_counters[ProfileEvents::CASGCRoundsFailed];
    sched.stop("test");
    ASSERT_FALSE(repair.load()) << "the tick did not repair the state";
    const Rec fin = finishOf(sink.lastAttemptOf(Rec::Trigger::Rebuild));
    EXPECT_EQ(fin.status, Rec::Status::Failed);
    EXPECT_EQ(failed_after - failed_before, 0u) << "a rebuild refused before it took the lease is not a failed round";
    /// A refusal throws nothing, so the refusal text is all a reader of the `Failed` row has.
    EXPECT_EQ(fin.error_code, 0);
    EXPECT_NE(fin.error.find("gc/state is readable; FORCE replaces a readable baseline"), String::npos) << fin.error;
    EXPECT_FALSE(fin.gc_generation.has_value());
    EXPECT_EQ(capture.count("the rebuild did not run: " + fin.error), 1u) << capture.captured();
}

/// The same request whose tick finds the state readable again, with a run of its seal gone, refuses too: the request
/// was queued without `FORCE`, and a readable state is replaced only with it.
TEST(CASGCRebuildRound, RequestWhoseTickFindsAReadableStateWithAMissingRunFails)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPart(store, kNs, "a", "the blob of part a");
    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    std::atomic<bool> repair{false};
    String readable_bytes;
    sched.setBeforeTickLockHookForTest([&]
    {
        if (repair.exchange(false))
            overwrite(*backend, layout.gcStateKey(), readable_bytes);
    });
    sched.start();
    requestedRound(sched, sink);
    const GcState readable = stateOf(*backend, layout);
    readable_bytes = encodeGcState(readable);
    const CasFoldSeal seal = decodeFoldSeal(*bytesAt(*backend, layout.foldSealKey(readable.snap_generation, readable.snap_attempt)));
    ASSERT_FALSE(seal.blob_target_runs.empty());
    {
        OperationForTest op(*backend);
        ASSERT_EQ((*op).removeCurrent(seal.blob_target_runs.front().key, Retry::standard()), Removal::Removed);
    }
    overwrite(*backend, layout.gcStateKey(), "not a gc/state");

    repair = true;
    sched.queueRebuild(/*force*/ false);
    ASSERT_TRUE(sink.waitForFinishes(1, Rec::Trigger::Rebuild));
    sched.stop("test");
    ASSERT_FALSE(repair.load()) << "the tick did not repair the state";
    const Rec fin = finishOf(sink.lastAttemptOf(Rec::Trigger::Rebuild));
    EXPECT_EQ(fin.status, Rec::Status::Failed);
    EXPECT_EQ(fin.error_code, 0);
    EXPECT_NE(fin.error.find("gc/state is readable; FORCE replaces a readable baseline"), String::npos) << fin.error;
    EXPECT_FALSE(fin.gc_generation.has_value());
    EXPECT_EQ(stateOf(*backend, layout).snap_generation, readable.snap_generation);
}

/// `SYSTEM CAS GC STOP` with a queued request returns, and the request never runs, also after `START`.
TEST(CASGCRebuildRound, StopWithAQueuedRequestDropsIt)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    publishPart(store, kNs, "a", "the blob of part a");

    Gate gate;
    std::atomic<bool> hold_next_round{false};
    RowSink sink;
    sink.on_row = [&](const Rec & r)
    {
        if (r.event_type == Rec::EventType::PhaseFinish && r.phase == gcPhaseName(GcPhase::AcquireLease)
            && hold_next_round.exchange(false))
            gate.hold();
    };
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    sched.start();
    requestedRound(sched, sink);

    hold_next_round = true;
    sched.requestRoundSoon();
    ASSERT_TRUE(gate.waitReached());
    sched.queueRebuild(/*force*/ true);
    std::thread stopper([&] { sched.stop("test"); });
    while (!sched.stopRequested())
        std::this_thread::yield();
    gate.release();
    stopper.join();

    sched.start();
    requestedRound(sched, sink);
    sched.stop("test");
    EXPECT_EQ(finishOf(sink.snapshot()).trigger, Rec::Trigger::Scheduled);
    for (const Rec & r : sink.snapshot())
        EXPECT_NE(r.trigger, Rec::Trigger::Rebuild) << "the dropped request ran";
}

/// A rebuild round that refuses does not count as a successful GC round in the scheduler's health; one that installs a
/// baseline does. The scheduler holds the lease and has run no other round. The refusal comes after the round took the
/// lease, so it counts in `CASGCRoundsFailed`.
TEST(CASGCRebuildRound, RefusedRebuildIsNotASuccessInTheHealth)
{
    for (const bool refused : {true, false})
    {
        SCOPED_TRACE(refused ? "refused" : "installed");
        auto backend = std::make_shared<CountingBackend>();
        auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
        const Layout & layout = store->layout();
        publishPart(store, kNs, "a", "the blob of part a");
        Gc first(store, hexToU128("000000000000000000000000000000f1"));
        ASSERT_TRUE(first.runRegularRound().acquired_lease);

        RowSink sink;
        CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
        sched.start();
        GcState handed = stateOf(*backend, layout);
        handed.lease = GcLease{hexToU128(sched.liveState().gc_id), handed.lease.seq + 1};
        overwrite(*backend, layout.gcStateKey(), encodeGcState(handed));
        if (refused)
        {
            OperationForTest op(*backend);
            std::vector<String> manifests;
            (*op).forEachListedKey(layout.manifestNamespacePrefix(kNs),
                [&](const ListedKey & k) { manifests.push_back(k.key); return true; }, Retry::standard());
            ASSERT_FALSE(manifests.empty());
            for (const String & key : manifests)
                ASSERT_EQ((*op).removeCurrent(key, Retry::standard()), Removal::Removed);
        }

        const uint64_t failed_before = ProfileEvents::global_counters[ProfileEvents::CASGCRoundsFailed];
        sched.queueRebuild(/*force*/ true);
        ASSERT_TRUE(sink.waitForFinishes(1, Rec::Trigger::Rebuild));
        const uint64_t failed_after = ProfileEvents::global_counters[ProfileEvents::CASGCRoundsFailed];
        const CasGcScheduler::GcHealth health = sched.gcHealth();
        sched.stop("test");
        const Rec fin = finishOf(sink.lastAttemptOf(Rec::Trigger::Rebuild));
        EXPECT_EQ(fin.status, refused ? Rec::Status::Failed : Rec::Status::Ok) << fin.error;
        EXPECT_EQ(failed_after - failed_before, refused ? 1u : 0u);
        EXPECT_EQ(health.ever_succeeded, !refused);
    }
}

/// The regular rounds after a rebuild round, on the same scheduler, reclaim a blob whose pending deletion the rebuild
/// dropped, and keep a referenced one.
TEST(CASGCRebuildRound, RegularRoundAfterTheRebuildReclaims)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const String kept = "the blob of the kept part";
    const String dropped = "the blob of the dropped part";
    publishPart(store, kNs, "kept", kept);
    publishPart(store, kNs, "dropped", dropped);

    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    sched.start();
    requestedRound(sched, sink);
    store->dropRef(kNs, "dropped");
    store->renewWatermarkOnce();
    requestedRound(sched, sink);
    ASSERT_TRUE(bodyReads(*backend, layout, dropped));
    ASSERT_TRUE(intentKeyOfCurrentBody(*backend, layout, idOf(dropped)).has_value())
        << "the round before the rebuild must have scheduled the deletion";

    sched.queueRebuild(/*force*/ true);
    ASSERT_TRUE(sink.waitForFinishes(1, Rec::Trigger::Rebuild));
    ASSERT_EQ(finishOf(sink.lastAttemptOf(Rec::Trigger::Rebuild)).status, Rec::Status::Ok);

    bool reclaimed = false;
    for (int round = 0; round < 8 && !reclaimed; ++round)
    {
        store->renewWatermarkOnce();
        requestedRound(sched, sink);
        reclaimed = !bodyReads(*backend, layout, dropped);
    }
    sched.stop("test");
    EXPECT_TRUE(reclaimed);
    EXPECT_TRUE(bodyReads(*backend, layout, kept));
}

/// `system.cas_gc` shows the rebuild round and its phase while the round is held inside the owner replay.
TEST(CASGCRebuildRound, LiveStateShowsThePhaseWhileHeld)
{
    auto backend = std::make_shared<GetHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPart(store, kNs, "a", "the blob of part a");

    Gate gate;
    RowSink sink;
    /// Armed at the end of the catalog drain, so the hold is the first checkpoint read of the owner replay.
    sink.on_row = [&](const Rec & r)
    {
        if (!isRebuildPhaseRow(r, GcPhase::ReconcileNamespaceCatalog))
            return;
        const String checkpoint_prefix = layout.namespaceStreamRootPrefix();
        backend->armBeforeGet([checkpoint_prefix](const String & key) { return key.starts_with(checkpoint_prefix); },
            [&] { gate.hold(); });
    };
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    sched.start();
    requestedRound(sched, sink);

    sched.queueRebuild(/*force*/ true);
    ASSERT_TRUE(gate.waitReached());
    const GcLiveState live = sched.liveState();
    gate.release();
    ASSERT_TRUE(sink.waitForFinishes(1, Rec::Trigger::Rebuild));
    sched.stop("test");

    EXPECT_EQ(live.state, GcLiveState::State::Running);
    EXPECT_EQ(live.trigger, Rec::Trigger::Rebuild);
    EXPECT_EQ(live.phase.name, gcPhaseName(GcPhase::ReplayOwners));
    EXPECT_EQ(finishOf(sink.lastAttemptOf(Rec::Trigger::Rebuild)).status, Rec::Status::Ok);
}

/// Every flush of a rebuild runs under an attempt the round reserved by a lease renewal. After a rebuild
/// whose commit is lost, an ordinary round at the same generation never meets one of its runs: neither a round by
/// another `Gc` that took the lease, nor the next round of the same scheduler.
TEST(CASGCRebuildRound, AttemptsComeFromTheLeaseSequence)
{
    {
        SCOPED_TRACE("another Gc");
        auto backend = std::make_shared<CommitOfGenerationFailsBackend>();
        auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
        const Layout & layout = store->layout();
        backend->gc_state_key = layout.gcStateKey();
        publishPartOfBlobs(store, kNs, "a", payloadsNamed("a", 24));
        Gc first(store, hexToU128("000000000000000000000000000000a1"));
        ASSERT_EQ(first.runRegularRound().acquired_lease, true);
        const GcState adopted = stateOf(*backend, layout);

        first.setRebuildEdgeBudgetForTest(1);
        backend->failed_generation = adopted.snap_generation + 1;
        String lost;
        try
        {
            (void)first.runRebuildRound(/*force*/ true, {}, nullptr, {});
        }
        catch (const std::exception & e)
        {
            lost = e.what();
        }
        EXPECT_NE(lost.find("the commit is lost"), String::npos) << lost;
        backend->failed_generation = 0;
        ASSERT_EQ(stateOf(*backend, layout).snap_generation, adopted.snap_generation) << "the commit was not lost";

        publishPartOfBlobs(store, kNs, "b", payloadsNamed("b", 24));
        /// `first` runs no further round and pulses no heartbeat, so `second` sees the lease frozen across its own two
        /// observations and takes it on the second.
        Gc second(store, hexToU128("000000000000000000000000000000a2"));
        EXPECT_FALSE(second.runRegularRound().acquired_lease);
        const RoundReport taken = second.runRegularRound();
        ASSERT_TRUE(taken.acquired_lease);
        const GcState after = stateOf(*backend, layout);
        EXPECT_EQ(after.lease.owner, hexToU128("000000000000000000000000000000a2"));
        EXPECT_EQ(after.snap_generation, adopted.snap_generation + 1);
    }
    {
        SCOPED_TRACE("the same scheduler");
        auto backend = std::make_shared<CommitOfGenerationFailsBackend>();
        PoolConfig config{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0};
        config.rebuild_edge_budget = 1;
        auto store = Pool::open(backend, config);
        const Layout & layout = store->layout();
        backend->gc_state_key = layout.gcStateKey();
        publishPartOfBlobs(store, kNs, "a", payloadsNamed("a", 24));
        RowSink sink;
        CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
        sched.start();
        requestedRound(sched, sink);
        const GcState adopted = stateOf(*backend, layout);

        backend->failed_generation = adopted.snap_generation + 1;
        sched.queueRebuild(/*force*/ true);
        ASSERT_TRUE(sink.waitForFinishes(1, Rec::Trigger::Rebuild));
        backend->failed_generation = 0;
        EXPECT_EQ(finishOf(sink.lastAttemptOf(Rec::Trigger::Rebuild)).status, Rec::Status::Failed);
        ASSERT_EQ(stateOf(*backend, layout).snap_generation, adopted.snap_generation) << "the commit was not lost";

        publishPartOfBlobs(store, kNs, "b", payloadsNamed("b", 24));
        requestedRound(sched, sink);
        sched.stop("test");
        const Rec fin = finishOf(sink.snapshot());
        EXPECT_EQ(fin.trigger, Rec::Trigger::Scheduled);
        EXPECT_EQ(fin.status, Rec::Status::Ok) << fin.error;
        EXPECT_EQ(stateOf(*backend, layout).snap_generation, adopted.snap_generation + 1);
    }
}

/// Two rebuilds in a row whose commit is refused. Each ends with a `Failed` row that carries the refusal, and the second
/// writes no key of the first: the part published between them makes their runs differ, so a shared key would end it
/// with an exception about divergent bytes instead of the refusal.
TEST(CASGCRebuildRound, TwoRefusedCommitsInARowWriteFailedRowsAndShareNoKey)
{
    auto backend = std::make_shared<CommitOfGenerationIsRefusedBackend>();
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0};
    config.rebuild_edge_budget = 1;
    auto store = Pool::open(backend, config);
    const Layout & layout = store->layout();
    backend->gc_state_key = layout.gcStateKey();
    publishPartOfBlobs(store, kNs, "a", payloadsNamed("a", 24));
    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    sched.start();
    requestedRound(sched, sink);
    const GcState adopted = stateOf(*backend, layout);
    const uint64_t generation = adopted.snap_generation + 1;

    backend->refused_generation = generation;
    backend->clearJournal();
    for (const size_t rebuild : {1UL, 2UL})
    {
        SCOPED_TRACE(rebuild);
        sched.queueRebuild(/*force*/ true);
        ASSERT_TRUE(sink.waitForFinishes(rebuild, Rec::Trigger::Rebuild));
        const Rec fin = finishOf(sink.lastAttemptOf(Rec::Trigger::Rebuild));
        EXPECT_EQ(fin.status, Rec::Status::Failed);
        EXPECT_NE(fin.error.find("changed under the rebuild"), String::npos) << fin.error;
        EXPECT_EQ(fin.error_code, 0) << "the refusal did not throw";
        EXPECT_FALSE(fin.gc_generation.has_value());
        ASSERT_EQ(stateOf(*backend, layout).snap_generation, adopted.snap_generation) << "the commit was not refused";
        publishPartOfBlobs(store, kNs, "after_" + std::to_string(rebuild), payloadsNamed("after " + std::to_string(rebuild), 24));
    }

    size_t seals = 0;
    std::set<String> written;
    for (const JournalEntry & entry : backend->journal())
        if (entry.verb == JournalVerb::Write)
            for (const String & key : entry.keys)
                if (key.starts_with(layout.gcGenPrefix(generation)))
                {
                    EXPECT_TRUE(written.insert(key).second) << "written twice: " << key;
                    seals += key.ends_with("/fold_seal");
                }
    EXPECT_EQ(seals, 2u) << "each refused rebuild writes a seal of the generation it could not commit";

    backend->refused_generation = 0;
    sched.queueRebuild(/*force*/ true);
    ASSERT_TRUE(sink.waitForFinishes(3, Rec::Trigger::Rebuild));
    sched.stop("test");
    const Rec fin = finishOf(sink.lastAttemptOf(Rec::Trigger::Rebuild));
    EXPECT_EQ(fin.status, Rec::Status::Ok) << fin.error;
    EXPECT_EQ(stateOf(*backend, layout).snap_generation, generation);
}

/// A rebuild whose lease another identity takes during the replay stops at its next lease renewal. It
/// writes nothing more under `gc/gen/`, installs no baseline, and leaves the thief's lease and `seq` as they are.
TEST(CASGCRebuildRound, DeposedLeaderInstallsNoBaselineAndKeepsSeq)
{
    auto backend = std::make_shared<GetHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPartOfBlobs(store, kNs, "a", payloadsNamed("a", 8));
    Gc leader(store, hexToU128("000000000000000000000000000000b1"));
    ASSERT_TRUE(leader.runRegularRound().acquired_lease);
    const GcState adopted = stateOf(*backend, layout);
    const UInt128 thief = hexToU128("000000000000000000000000000000b2");

    std::optional<GcState> stolen;
    size_t journal_at_steal = 0;
    const String checkpoint_prefix = layout.namespaceStreamRootPrefix();
    backend->armBeforeGet([checkpoint_prefix](const String & key) { return key.starts_with(checkpoint_prefix); }, [&]
    {
        GcState taken = stateOf(*backend, layout);
        taken.lease = GcLease{thief, taken.lease.seq + 1};
        overwrite(*backend, layout.gcStateKey(), encodeGcState(taken));
        stolen = stateOf(*backend, layout);
        journal_at_steal = backend->journal().size();
    });
    leader.setRebuildEdgeBudgetForTest(1);
    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "lost the GC lease",
        [&] { (void)leader.runRebuildRound(/*force*/ true, {}, nullptr, {}); });
    ASSERT_TRUE(stolen.has_value()) << "the replay read no checkpoint";

    const std::vector<JournalEntry> journal = backend->journal();
    for (size_t i = journal_at_steal; i < journal.size(); ++i)
        if (journal[i].verb == JournalVerb::Write || journal[i].verb == JournalVerb::Publish)
            for (const String & key : journal[i].keys)
                EXPECT_FALSE(key.starts_with("p/gc/gen/")) << "the deposed round wrote " << key;
    const GcState after = stateOf(*backend, layout);
    EXPECT_EQ(after.lease.owner, thief);
    EXPECT_EQ(after.lease.seq, stolen->lease.seq);
    EXPECT_EQ(after.snap_generation, adopted.snap_generation);
    EXPECT_EQ(after.snap_attempt, adopted.snap_attempt);
}

/// The statistics the scheduler shows after a rebuild round are those of the rebuilt baseline. It counts the parts at
/// the last regular round's cursor, so a part published after that round is not in them.
TEST(CASGCRebuildRound, SchedulerShowsTheRebuiltStatistics)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPartOfBlobs(store, kNs, "a", payloadsNamed("a", 4));
    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    sched.start();
    requestedRound(sched, sink);
    ASSERT_TRUE(sched.poolStatistics().head.has_value());
    const uint64_t before = sched.poolStatistics().head->generation;
    ASSERT_EQ(sched.poolStatistics().head->blob_references, 4u);
    publishPartOfBlobs(store, kNs, "b", {"a 0", "b 0", "b 1"});

    sched.queueRebuild(/*force*/ true);
    ASSERT_TRUE(sink.waitForFinishes(1, Rec::Trigger::Rebuild));
    sched.stop("test");
    ASSERT_EQ(finishOf(sink.lastAttemptOf(Rec::Trigger::Rebuild)).status, Rec::Status::Ok);
    const GcState rebuilt = stateOf(*backend, layout);
    const auto shown = sched.poolStatistics().head;
    ASSERT_TRUE(shown.has_value());
    EXPECT_GT(shown->generation, before);
    EXPECT_EQ(shown->generation, rebuilt.snap_generation);
    EXPECT_EQ(shown->round, rebuilt.round);
    EXPECT_EQ(shown->blobs_referenced, 4u);
    EXPECT_EQ(shown->blob_references, 4u);
    EXPECT_EQ(shown->namespaces_live, 1u);
    EXPECT_EQ(shown->namespaces_held, 0u);
    EXPECT_EQ(shown->blobs_condemned, 0u);
}

namespace
{

/// A pool with part `a` in one table. While `writing`, a writer appends one part to that table at each read of its ref
/// logs, up to `max_appends`; `log_reads` records those reads. The writer runs on its own thread, as a table's writer
/// does, so the round's stop does not reach it; `on_append` runs on the reading thread after each append.
struct BusyWriterRebuild
{
    std::shared_ptr<ReadHookBackend> backend = std::make_shared<ReadHookBackend>();
    PoolPtr store;
    std::optional<NamespaceLifeId> life;
    std::atomic<bool> writing{false};
    std::atomic<size_t> appends{0};
    std::atomic<bool> appending{false};
    std::mutex log_reads_mutex;
    std::vector<String> log_reads;
    std::function<void(size_t)> on_append;
    const size_t max_appends;

    explicit BusyWriterRebuild(size_t max_appends_) : max_appends(max_appends_)
    {
        store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
        publishPart(store, kNs, "a", "the blob of part a");
        life = NamespaceLifeId::fromCatalogEntry(kNs, catalogLifeIdForTest(*backend, store->layout(), kNs));
        const String first_log = store->layout().refLogKey(*life, RefTxnId{1, 1});
        const String log_prefix = first_log.substr(0, first_log.rfind('/') + 1);
        backend->on_read = [this, log_prefix](const String & key)
        {
            /// The writer's own reads run while `appending` is set.
            if (!writing || !key.starts_with(log_prefix) || appending)
                return;
            {
                std::lock_guard lock(log_reads_mutex);
                log_reads.push_back(key);
            }
            if (appends >= max_appends || appending.exchange(true))
                return;
            const size_t n = ++appends;
            std::thread([&] { publishPart(store, kNs, "busy_" + std::to_string(n), busyBlob(n)); }).join();
            appending = false;
            if (on_append)
                on_append(n);
        };
    }

    std::vector<String> logKeys(const std::vector<uint64_t> & sequences) const
    {
        std::vector<String> keys;
        for (const uint64_t sequence : sequences)
            keys.push_back(store->layout().refLogKey(*life, RefTxnId{1, sequence}));
        return keys;
    }

    /// Each appended part names a blob of its own, so a baseline that misses a part shows it.
    static String busyBlob(size_t n) { return "the blob of busy part " + std::to_string(n); }
};

}

/// The scheduler's stop, requested while the replay follows a table whose writer keeps appending, ends the round at the
/// next record of that table: nothing is committed and the old baseline stays adopted.
TEST(CASGCRebuildRound, SchedulerStopEndsTheRoundWithNothingCommitted)
{
    constexpr size_t stop_at = 3;
    BusyWriterRebuild s(/*max_appends*/ 100);
    const Layout & layout = s.store->layout();
    RowSink sink;
    CasGcScheduler sched(s.store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    std::optional<std::thread> stopper;
    s.on_append = [&](size_t n)
    {
        if (n != stop_at)
            return;
        stopper.emplace([&] { sched.stop("test"); });
        /// The stop flips the scheduler's state before it joins this thread.
        while (!sched.stopRequested())
            std::this_thread::yield();
    };
    sched.start();
    requestedRound(sched, sink);
    const GcState adopted = stateOf(*s.backend, layout);

    s.writing = true;
    sched.queueRebuild(/*force*/ true);
    ASSERT_TRUE(sink.waitForFinishes(1, Rec::Trigger::Rebuild));
    ASSERT_TRUE(stopper.has_value()) << "the replay did not reach the append that stops the scheduler";
    stopper->join();
    s.writing = false;

    EXPECT_TRUE(sched.isQuiescent());
    EXPECT_EQ(s.appends.load(), stop_at) << "the replay read on after the stop";
    const Rec fin = finishOf(sink.lastAttemptOf(Rec::Trigger::Rebuild));
    EXPECT_EQ(fin.status, Rec::Status::Cancelled) << fin.error;
    EXPECT_FALSE(fin.gc_generation.has_value());
    const GcState after = stateOf(*s.backend, layout);
    EXPECT_EQ(after.snap_generation, adopted.snap_generation);
    EXPECT_EQ(after.snap_attempt, adopted.snap_attempt);
    EXPECT_EQ(after.round, adopted.round);
}

/// The stop of the `Gc`'s scheduler, requested while the rebuild reads the manifests of a table's committed parts, ends
/// the round before the next manifest. The reads are sequential, so none is hinted ahead.
TEST(CASGCRebuildRound, StopDuringTheManifestReadsEndsTheRound)
{
    constexpr size_t parts = 12;
    auto backend = std::make_shared<ReadHookBackend>();
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0};
    config.gc_io_concurrency = 1;
    auto store = Pool::open(backend, config);
    const Layout & layout = store->layout();
    for (size_t i = 0; i < parts; ++i)
        publishPart(store, kNs, "p" + std::to_string(i), "the blob of part " + std::to_string(i));
    Gc gc(store, hexToU128("000000000000000000000000000000d1"));
    ASSERT_TRUE(gc.runRegularRound().acquired_lease);
    const GcState adopted = stateOf(*backend, layout);

    std::atomic<bool> stop{false};
    std::atomic<size_t> manifest_reads{0};
    const String manifest_prefix = layout.manifestNamespacePrefix(kNs);
    backend->on_read = [&](const String & key)
    {
        if (!key.starts_with(manifest_prefix))
            return;
        ++manifest_reads;
        stop = true;
    };
    gc.setStopSignal([&] { return stop.load(); });
    const DB::Exception stopped = refusalOf([&] { (void)gc.runRebuildRound(/*force*/ true, {}, nullptr, {}); });
    backend->on_read = {};

    EXPECT_EQ(stopped.code(), DB::ErrorCodes::ABORTED) << stopped.message();
    EXPECT_TRUE(gc.roundStopObserved());
    EXPECT_EQ(manifest_reads.load(), 1u) << "the rebuild read on after the stop";
    const GcState after = stateOf(*backend, layout);
    EXPECT_EQ(after.snap_generation, adopted.snap_generation);
    EXPECT_EQ(after.snap_attempt, adopted.snap_attempt);
}

/// A stop that a `START` withdraws before the rebuild re-reads the signal still ends the round, and the round reports
/// the stop, not a transient error. The signal answers true once to the rebuild's own thread, then false.
TEST(CASGCRebuildRound, StopWithdrawnBeforeTheRoundReReadsItIsStillObserved)
{
    auto backend = std::make_shared<ReadHookBackend>();
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0};
    config.gc_io_concurrency = 1;
    auto store = Pool::open(backend, config);
    const Layout & layout = store->layout();
    publishPart(store, kNs, "p0", "the blob of part 0");
    Gc gc(store, hexToU128("000000000000000000000000000000d1"));
    ASSERT_TRUE(gc.runRegularRound().acquired_lease);

    const std::thread::id round_thread = std::this_thread::get_id();
    std::atomic<bool> pulse{false};
    const String manifest_prefix = layout.manifestNamespacePrefix(kNs);
    backend->on_read = [&](const String & key)
    {
        if (key.starts_with(manifest_prefix))
            pulse = true;
    };
    gc.setStopSignal([&] { return std::this_thread::get_id() == round_thread && pulse.exchange(false); });
    const DB::Exception stopped = refusalOf([&] { (void)gc.runRebuildRound(/*force*/ true, {}, nullptr, {}); });
    backend->on_read = {};
    gc.setStopSignal({});

    EXPECT_EQ(stopped.code(), DB::ErrorCodes::ABORTED) << stopped.message();
    EXPECT_TRUE(gc.roundStopObserved());
}

/// A writer appends a part to the table at every read of its ref logs and never stops on its own. The replay of the
/// table ends at the key it read absent before it read the rest of the chain, and the round adopts. Over a lost state
/// the cursor is the record before that key. Over the adopted seal the walk from the adopted cursor ends at the same
/// key and the cursor stays. The next regular round folds the parts after the cursor, and reclaims a part removed after it.
TEST(CASGCRebuildRound, ReplayEndsAtTheEndItFoundWhileAWriterKeepsAppending)
{
    for (const bool lose_state : {false, true})
    {
        SCOPED_TRACE(lose_state ? "gc/state lost" : "gc/state adopted");
        /// The bound on the appends only turns a hang into a failure.
        BusyWriterRebuild s(/*max_appends*/ 200);
        const Layout & layout = s.store->layout();
        Gc gc(s.store, hexToU128("000000000000000000000000000000f1"));
        ASSERT_TRUE(gc.runRegularRound().acquired_lease);
        const GcState folded = stateOf(*s.backend, layout);
        const RefTxnId adopted_cursor = decodeFoldSeal(*bytesAt(*s.backend, layout.foldSealKey(folded.snap_generation, folded.snap_attempt)))
                                            .ref_lives.at(s.life->incarnation).coverage.last_folded_ref_id;
        if (lose_state)
        {
            OperationForTest op(*s.backend);
            ASSERT_EQ((*op).removeCurrent(layout.gcStateKey(), Retry::standard()), Removal::Removed);
        }

        s.writing = true;
        const RebuildReport rep = gc.runRebuildRound(/*force*/ true, {}, nullptr, {});
        s.writing = false;
        ASSERT_TRUE(rep.performed) << rep.refusal;
        std::vector<uint64_t> read_sequences{1, 2, 3, 4, 6, 10, 18, 14, 16, 17, 5, 7, 8, 9, 11, 12, 13, 15};
        /// Over the adopted seal the record at the cursor is read again for its successor, then every record after it
        /// up to the key the replay ended at.
        if (!lose_state)
            for (uint64_t sequence = adopted_cursor.ref_sequence; sequence < 18; ++sequence)
                read_sequences.push_back(sequence);
        EXPECT_EQ(s.log_reads, s.logKeys(read_sequences));
        EXPECT_EQ(s.appends.load(), s.log_reads.size());
        const GcState rebuilt = stateOf(*s.backend, layout);
        const CasFoldSeal seal = decodeFoldSeal(*bytesAt(*s.backend, layout.foldSealKey(rebuilt.snap_generation, rebuilt.snap_attempt)));
        const RefTxnId expected_cursor = lose_state ? RefTxnId{1, 17} : adopted_cursor;
        EXPECT_EQ(seal.ref_lives.at(s.life->incarnation).coverage.last_folded_ref_id, expected_cursor);
        /// Over the adopted seal only part `a` is an owner at the cursor.
        EXPECT_EQ(rep.committed_refs, lose_state ? 8u : 1u);
        EXPECT_EQ(rep.live_precommits, lose_state ? 1u : 0u);

        s.store->renewWatermarkOnce();
        ASSERT_TRUE(gc.runRegularRound().acquired_lease);
        std::vector<String> payloads{"the blob of part a"};
        for (size_t n = 1; n <= s.appends.load(); ++n)
            payloads.push_back(BusyWriterRebuild::busyBlob(n));
        std::map<String, int64_t> expected;
        for (const String & payload : payloads)
            expected[payload] = 1;
        EXPECT_EQ(adoptedEdges(*s.backend, layout, payloads), expected);

        const String last = BusyWriterRebuild::busyBlob(s.appends.load());
        s.store->dropRef(kNs, "a");
        s.store->dropRef(kNs, "busy_" + std::to_string(s.appends.load()));
        bool reclaimed = false;
        for (int round = 0; round < 8 && !reclaimed; ++round)
        {
            s.store->renewWatermarkOnce();
            runRegularRoundReclaiming(gc);
            reclaimed = !bodyReads(*s.backend, layout, "the blob of part a") && !bodyReads(*s.backend, layout, last);
        }
        EXPECT_TRUE(reclaimed);
        EXPECT_TRUE(bodyReads(*s.backend, layout, BusyWriterRebuild::busyBlob(1)));
    }
}

namespace
{

/// Runs `before_write` before every write it serves, except the writes `before_write` issues itself.
class WriteHookBackend final : public CountingBackend
{
public:
    std::function<void(const String &)> before_write;

    std::expected<String, RawConflict> write(const String & key, const String & bytes, const std::optional<String> & expected_value,
                                             DB::Cas::TransportAccess & access) override
    {
        if (before_write && !inside_hook)
        {
            inside_hook = true;
            try
            {
                before_write(key);
            }
            catch (...)
            {
                inside_hook = false;
                throw;
            }
            inside_hook = false;
        }
        return CountingBackend::write(key, bytes, expected_value, access);
    }

private:
    static inline thread_local bool inside_hook = false;
};

/// A rebuild whose `Gc` the test stops through `stop`.
struct StoppableRebuild
{
    std::shared_ptr<WriteHookBackend> backend = std::make_shared<WriteHookBackend>();
    PoolPtr store;
    std::optional<Gc> gc;
    std::atomic<bool> stop{false};
    GcState adopted;

    explicit StoppableRebuild(bool with_parts)
    {
        store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
        if (with_parts)
            publishPartOfBlobs(store, kNs, "a", payloadsNamed("a", 4));
        gc.emplace(store, hexToU128("000000000000000000000000000000e1"));
        EXPECT_TRUE(gc->runRegularRound().acquired_lease);
        gc->setStopSignal([this] { return stop.load(); });
        adopted = stateOf(*backend, store->layout());
    }

    /// The rebuild ends on the stop with nothing adopted, and the next regular round of the same `Gc` commits.
    void expectNothingAdoptedAndTheNextRoundCommits()
    {
        const DB::Exception thrown = refusalOf([&] { (void)gc->runRebuildRound(/*force*/ true, {}, nullptr, {}); });
        backend->before_write = {};
        stop = false;
        EXPECT_EQ(thrown.code(), DB::ErrorCodes::ABORTED) << thrown.message();
        const GcState after = stateOf(*backend, store->layout());
        EXPECT_EQ(after.snap_generation, adopted.snap_generation);
        EXPECT_EQ(after.snap_attempt, adopted.snap_attempt);
        EXPECT_EQ(after.round, adopted.round);

        store->renewWatermarkOnce();
        const RoundReport next = gc->runRegularRound();
        EXPECT_TRUE(next.acquired_lease);
        EXPECT_EQ(stateOf(*backend, store->layout()).snap_generation, adopted.snap_generation + 1);
    }
};

}

/// A rebuild stopped during its last flush, its seal write or its statistics write adopts nothing: no request after the
/// stop commits a baseline. A pool with no table has no life to replay and no run to write, and the stop still ends it.
TEST(CASGCRebuildRound, StopDuringTheLastWritesAdoptsNothing)
{
    for (const bool with_parts : {true, false})
    {
        for (const String marker : {"/blob_target/", "/fold_seal", "/fold_stats"})
        {
            if (!with_parts && marker == "/blob_target/")
                continue;
            SCOPED_TRACE(fmt::format("{}, {}", with_parts ? "a table" : "no table", marker));
            StoppableRebuild s(with_parts);
            std::atomic<bool> stopped{false};
            s.backend->before_write = [&](const String & key)
            {
                if (key.find(marker) != String::npos && !stopped.exchange(true))
                    s.stop = true;
            };
            s.expectNothingAdoptedAndTheNextRoundCommits();
            EXPECT_TRUE(stopped) << "the rebuild wrote no " << marker;
        }
    }
}

namespace
{

/// A `ReadBuffer` over a stream opened by the backend that runs `on_block` after each refill. The open already loaded
/// the first block, so `on_block` sees the second and later ones.
class BlockHookStream final : public DB::ReadBuffer
{
public:
    BlockHookStream(std::unique_ptr<DB::ReadBuffer> in_, std::function<void()> on_block_)
        : DB::ReadBuffer(in_->position(), in_->available(), 0), in(std::move(in_)), on_block(std::move(on_block_))
    {
    }

private:
    bool nextImpl() override
    {
        in->position() = position();
        if (!in->next())
        {
            BufferBase::set(in->position(), 0, 0);
            return false;
        }
        BufferBase::set(in->position(), in->available(), 0);
        on_block();
        return true;
    }

    std::unique_ptr<DB::ReadBuffer> in;
    std::function<void()> on_block;
};

/// Serves at most `page_cap` keys per `LIST` page when it is set, and runs the hooks on the requesting thread: `after_list`
/// after each page, `after_read` after each `GET`, `after_stream_open` after a stream is opened, `after_stream_block`
/// after each later block of it and `before_write` before each write.
class ScanHookBackend final : public CountingBackend
{
public:
    std::atomic<size_t> page_cap{0};
    std::function<void(const String &)> before_write;
    std::function<void(const String &)> after_list;
    std::function<void(const String &)> after_read;
    std::function<void(const String &)> after_stream_open;
    std::function<void(const String &)> after_stream_block;

    RawListPage list(const String & prefix, const String & cursor, size_t limit, DB::Cas::TransportAccess & access) override
    {
        const size_t cap = page_cap.load();
        RawListPage page = CountingBackend::list(prefix, cursor, cap ? std::min(limit, cap) : limit, access);
        if (after_list)
            after_list(prefix);
        return page;
    }

    std::expected<String, RawConflict> write(const String & key, const String & bytes, const std::optional<String> & expected_value,
                                             DB::Cas::TransportAccess & access) override
    {
        if (before_write)
            before_write(key);
        return CountingBackend::write(key, bytes, expected_value, access);
    }

    std::optional<Raw> read(const String & key, DB::Cas::TransportAccess & access) override
    {
        std::optional<Raw> got = CountingBackend::read(key, access);
        if (after_read)
            after_read(key);
        return got;
    }

    std::unique_ptr<DB::ReadBuffer> stream(const String & key, DB::Cas::TransportAccess & access) override
    {
        std::unique_ptr<DB::ReadBuffer> opened = CountingBackend::stream(key, access);
        if (!opened)
            return opened;
        if (after_stream_open)
            after_stream_open(key);
        if (!after_stream_block)
            return opened;
        return std::make_unique<BlockHookStream>(std::move(opened), [this, key] { after_stream_block(key); });
    }
};

/// A pool of three tables with a part each, whose regular round adopted a baseline, and a `Gc` the test stops through
/// `stop`. `lose_state` removes `gc/state` after that round.
struct ScanRebuild
{
    std::shared_ptr<ScanHookBackend> backend = std::make_shared<ScanHookBackend>();
    PoolPtr store;
    std::optional<Gc> gc;
    std::atomic<bool> stop{false};
    std::optional<GcState> adopted;
    std::vector<RootNamespace> tables{RootNamespace{"test/scan_a@cas@"}, RootNamespace{"test/scan_b@cas@"},
                                      RootNamespace{"test/scan_c@cas@"}};

    explicit ScanRebuild(bool lose_state)
    {
        PoolConfig config{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0};
        config.gc_io_concurrency = 1;
        store = Pool::open(backend, config);
        for (const RootNamespace & ns : tables)
            publishPart(store, ns, "p", "the blob of " + ns.string());
        gc.emplace(store, hexToU128("000000000000000000000000000000e2"));
        EXPECT_TRUE(gc->runRegularRound().acquired_lease);
        gc->setStopSignal([this] { return stop.load(); });
        if (lose_state)
        {
            OperationForTest op(*backend);
            EXPECT_EQ((*op).removeCurrent(store->layout().gcStateKey(), Retry::standard()), Removal::Removed);
        }
        else
        {
            adopted = stateOf(*backend, store->layout());
        }
        backend->resetCounts();
    }

    /// Runs the rebuild round, expects it to end with `code`, and expects `gc/state` to be what it was before it.
    void expectEndedWithNothingAdopted(int code)
    {
        const DB::Exception ended = refusalOf([&] { (void)gc->runRebuildRound(/*force*/ true, {}, nullptr, {}); });
        EXPECT_EQ(ended.code(), code) << ended.message();
        EXPECT_EQ(gc->roundStopObserved(), code == DB::ErrorCodes::ABORTED);
        if (!adopted)
        {
            EXPECT_FALSE(bytesAt(*backend, store->layout().gcStateKey()).has_value());
            return;
        }
        const GcState after = stateOf(*backend, store->layout());
        EXPECT_EQ(after.snap_generation, adopted->snap_generation);
        EXPECT_EQ(after.snap_attempt, adopted->snap_attempt);
        EXPECT_EQ(after.round, adopted->round);
    }
};

String generationsTopOf(const Layout & layout)
{
    const String first = layout.gcGenPrefix(0);
    return first.substr(0, first.size() - 2);
}

}

/// The scheduler's stop after a page of a listing the rebuild walks ends the round before the next page: the `LIST` of the refs, the `LIST` that numbers the generation, and the search for the newest fold seal
/// of a pool whose `gc/state` is lost. That search is preceded by a one-key `LIST` of the same prefix that decides whether
/// the state is lost, so the hook fires on its second `LIST`: the first page of the search itself. Nothing is adopted.
TEST(CASGCRebuildRound, StopBetweenListingPagesEndsTheRound)
{
    const auto ref_prefix = [](const Layout & layout) { return layout.casRefsPrefix(); };
    const std::vector<std::tuple<String, bool, size_t, std::function<String(const Layout &)>>> listings = {
        {"refs", false, 1, ref_prefix},
        {"generations", false, 1, generationsTopOf},
        {"newest seal of a lost state", true, 2, generationsTopOf},
    };
    for (const auto & [name, lose_state, fire_on_list, prefix_of] : listings)
    {
        SCOPED_TRACE(name);
        ScanRebuild s(lose_state);
        const String prefix = prefix_of(s.store->layout());
        s.backend->page_cap = 1;
        std::atomic<size_t> listed_count{0};
        std::atomic<bool> fired{false};
        s.backend->after_list = [&](const String & listed)
        {
            if (listed != prefix || ++listed_count != fire_on_list)
                return;
            fired = true;
            s.stop = true;
        };
        s.expectEndedWithNothingAdopted(DB::ErrorCodes::ABORTED);
        s.backend->after_list = {};
        EXPECT_TRUE(fired) << "the rebuild did not list " << prefix << " " << fire_on_list << " times";
        EXPECT_EQ(s.backend->listCount(prefix), fire_on_list) << "the rebuild listed on after the page that stopped it";
    }
}

/// The scheduler's stop after the first page of a listing a regular round walks ends the round before the next page,
/// as `ABORTED` with the stop observed and nothing committed: the `LIST` of the mount slots and the `LIST` of the refs.
TEST(CASGCRegularRound, StopBetweenListingPagesEndsTheRound)
{
    const std::vector<std::pair<String, std::function<String(const Layout &)>>> listings = {
        {"mount slots", [](const Layout & layout) { return layout.serverRootsPrefix(); }},
        {"refs", [](const Layout & layout) { return layout.casRefsPrefix(); }},
    };
    for (const auto & [name, prefix_of] : listings)
    {
        SCOPED_TRACE(name);
        ScanRebuild s(/*lose_state*/ false);
        const String prefix = prefix_of(s.store->layout());
        {
            OperationForTest op(*s.backend);
            ASSERT_GE((*op).list(prefix, "", CasOperation::kCasListPageKeys, Retry::standard()).keys.size(), 2u)
                << "one-key pages need two keys to make a second page";
        }
        s.backend->resetCounts();
        s.backend->page_cap = 1;
        std::atomic<bool> fired{false};
        s.backend->after_list = [&](const String & listed)
        {
            if (listed == prefix)
            {
                fired = true;
                s.stop = true;
            }
        };
        const DB::Exception ended = refusalOf([&] { (void)s.gc->runRegularRound(); });
        s.backend->after_list = {};
        EXPECT_EQ(ended.code(), DB::ErrorCodes::ABORTED) << ended.message();
        EXPECT_TRUE(s.gc->roundStopObserved());
        EXPECT_TRUE(fired) << "the round did not list " << prefix;
        EXPECT_EQ(s.backend->listCount(prefix), 1u) << "the round listed on after the page that stopped it";
        const GcState after = stateOf(*s.backend, s.store->layout());
        EXPECT_EQ(after.round, s.adopted->round);
        EXPECT_EQ(after.snap_generation, s.adopted->snap_generation);
    }
}

/// A mount fenced on a page of the slot listing before the scheduler's stop keeps its `MountFence` row and its count in
/// `CASMountsFencedByGC`, and the round still ends as `ABORTED`.
TEST(CASGCRegularRound, StopAfterAFenceInTheSlotListingStillReportsTheFence)
{
    auto backend = std::make_shared<ScanHookBackend>();
    auto events = std::make_shared<SharedEventLog>();
    PoolPtr store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
    const Layout & layout = store->layout();
    store->setEventSink([events](const CasEvent & e) { events->push(e); });

    /// Claimed once and never renewed: a crashed server. It sorts before `test`, so its slot is not on the last page.
    const String stale = "stale-server";
    CasRequests renewer_requests = openRequestsForTest(backend);
    MountLeaseRenewer stale_renewer(renewer_requests, renewer_requests, layout, stale, DB::UInt128(0x2222),
        /*writer_epoch=*/1, /*last_unclean_epoch=*/0,
        std::chrono::milliseconds(100), [] { return 1000u; }, [] { return 0u; }, {},
        std::chrono::milliseconds(0), [] { return 0u; });
    stale_renewer.start();

    const uint64_t ttl_ms = static_cast<uint64_t>(store->poolConfig().mount_lease_ttl_ms.count());
    const uint64_t threshold_ms = ttl_ms + ttl_ms / 20 + static_cast<uint64_t>(store->poolConfig().mount_renew_period.count());
    uint64_t gc_mono = 0;
    Gc gc(store, hexToU128("000000000000000000000000000000e3"), {}, [&] { return gc_mono; });
    ASSERT_EQ(gc.runRegularRound().fence_outs, 0u);
    store->renewWatermarkOnce();
    gc_mono = threshold_ms;

    std::atomic<bool> stop{false};
    gc.setStopSignal([&] { return stop.load(); });
    backend->page_cap = 1;
    backend->before_write = [&](const String & key)
    {
        if (key == layout.mountKey(stale))
            stop = true;
    };
    backend->resetCounts();
    const size_t rows_before = events->snapshot().size();
    const auto fenced_before = ProfileEvents::global_counters[ProfileEvents::CASMountsFencedByGC];

    const DB::Exception ended = refusalOf([&] { (void)gc.runRegularRound(); });
    backend->before_write = {};
    EXPECT_EQ(ended.code(), DB::ErrorCodes::ABORTED) << ended.message();
    EXPECT_TRUE(gc.roundStopObserved());
    ASSERT_TRUE(stop.load()) << "the round did not fence " << stale;
    EXPECT_TRUE(decodeMountLease(bytesAt(*backend, layout.mountKey(stale)).value()).gc_fenced);

    size_t fence_rows = 0;
    const auto rows = events->snapshot();
    for (size_t i = rows_before; i < rows.size(); ++i)
        if (rows[i].event_type == CasLogEventType::MountFence)
        {
            ++fence_rows;
            EXPECT_EQ(rows[i].server_root_id, stale);
        }
    EXPECT_EQ(fence_rows, 1u);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASMountsFencedByGC] - fenced_before, 1u);
}

/// A mount fenced before a later slot fails to decode keeps its `MountFence` row, its count in `CASMountsFencedByGC` and
/// its place in `fence_outs`, and the round ends with the decode error.
TEST(CASGCRegularRound, FailureOnALaterSlotStillReportsTheFence)
{
    auto backend = std::make_shared<ScanHookBackend>();
    auto events = std::make_shared<SharedEventLog>();
    PoolPtr store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
    const Layout & layout = store->layout();
    store->setEventSink([events](const CasEvent & e) { events->push(e); });

    const String stale = "stale-server";
    CasRequests renewer_requests = openRequestsForTest(backend);
    MountLeaseRenewer stale_renewer(renewer_requests, renewer_requests, layout, stale, DB::UInt128(0x2222),
        /*writer_epoch=*/1, /*last_unclean_epoch=*/0,
        std::chrono::milliseconds(100), [] { return 1000u; }, [] { return 0u; }, {},
        std::chrono::milliseconds(0), [] { return 0u; });
    stale_renewer.start();

    const uint64_t ttl_ms = static_cast<uint64_t>(store->poolConfig().mount_lease_ttl_ms.count());
    const uint64_t threshold_ms = ttl_ms + ttl_ms / 20 + static_cast<uint64_t>(store->poolConfig().mount_renew_period.count());
    uint64_t gc_mono = 0;
    Gc gc(store, hexToU128("000000000000000000000000000000e4"), {}, [&] { return gc_mono; });
    ASSERT_EQ(gc.runRegularRound().fence_outs, 0u);
    store->renewWatermarkOnce();
    gc_mono = threshold_ms;

    /// It sorts after `stale-server`, so the walk fences that slot before it reaches this one.
    {
        OperationForTest op(*backend);
        ASSERT_TRUE(std::holds_alternative<Committed>((*op).create(layout.mountKey("zzz-damaged"), "not a mount body", Retry::once())));
    }
    const size_t rows_before = events->snapshot().size();
    const auto fenced_before = ProfileEvents::global_counters[ProfileEvents::CASMountsFencedByGC];

    RoundReport progress;
    const DB::Exception ended = refusalOf([&]
    {
        (void)gc.runRegularRound({}, /*allow_steal*/ true, UniversePolicy::kDefault, &progress);
    });
    EXPECT_EQ(ended.code(), DB::ErrorCodes::CORRUPTED_DATA) << ended.message();
    EXPECT_TRUE(decodeMountLease(bytesAt(*backend, layout.mountKey(stale)).value()).gc_fenced);
    EXPECT_EQ(progress.fence_outs, 1u);

    size_t fence_rows = 0;
    const auto rows = events->snapshot();
    for (size_t i = rows_before; i < rows.size(); ++i)
        if (rows[i].event_type == CasLogEventType::MountFence)
        {
            ++fence_rows;
            EXPECT_EQ(rows[i].server_root_id, stale);
        }
    EXPECT_EQ(fence_rows, 1u);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASMountsFencedByGC] - fenced_before, 1u);
}

/// The scheduler's stop after the first checkpoint the rebuild reads ends the round before the next one.
TEST(CASGCRebuildRound, StopDuringTheCheckpointReadsEndsTheRound)
{
    ScanRebuild s(/*lose_state*/ false);
    const Layout & layout = s.store->layout();
    std::set<String> checkpoints;
    for (const RootNamespace & ns : s.tables)
        checkpoints.insert(layout.refCkptKey(NamespaceLifeId::fromCatalogEntry(ns, catalogLifeIdForTest(*s.backend, layout, ns))));
    std::atomic<size_t> reads_after_stop{0};
    s.backend->after_read = [&](const String & key)
    {
        if (!checkpoints.contains(key))
            return;
        if (s.stop.exchange(true))
            ++reads_after_stop;
    };
    s.expectEndedWithNothingAdopted(DB::ErrorCodes::ABORTED);
    s.backend->after_read = {};
    EXPECT_TRUE(s.stop.load()) << "the rebuild read no checkpoint";
    EXPECT_EQ(reads_after_stop.load(), 0u) << "the rebuild read checkpoints after the stop";
}

/// The scheduler's stop while the rebuild merges a flush into the run of its previous flush ends the merge before it
/// reads the rest of that run, and the run of the merge is never written.
TEST(CASGCRebuildRound, StopDuringTheMergeOfAFlushEndsTheRound)
{
    constexpr uint64_t edge_budget = 1024;
    constexpr size_t block_bytes = 4096;
    auto backend = std::make_shared<ScanHookBackend>();
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0};
    config.gc_io_concurrency = 1;
    auto store = Pool::open(backend, config);
    const Layout & layout = store->layout();
    std::vector<ManifestEntry> entries;
    for (uint64_t blob = 1; blob <= 3 * edge_budget; ++blob)
        entries.push_back(blobEntryFor(fmt::format("f{}.bin", blob), numberedBlobHash(blob)));
    const ManifestRef manifest{.writer_epoch = 1, .build_sequence = 1, .manifest_ordinal = 1};
    writeManifestRaw(*backend, layout, kNs, manifest, entries);
    publishCommittedTransition(*backend, layout, kNs, "p", std::nullopt, manifest);
    Gc gc(store, hexToU128("000000000000000000000000000000e3"));
    ASSERT_TRUE(gc.runRegularRound().acquired_lease);
    const GcState adopted = stateOf(*backend, layout);

    std::atomic<bool> stop{false};
    std::mutex runs_mutex;
    std::vector<String> runs_written;
    String merged_run;
    std::atomic<size_t> blocks_after_stop{0};
    backend->setStreamChunkForTest(block_bytes);
    backend->after_stream_open = [&](const String & key)
    {
        if (key.find("/blob_target/") == String::npos)
            return;
        std::lock_guard lock(runs_mutex);
        merged_run = key;
        stop = true;
    };
    backend->after_stream_block = [&](const String & key)
    {
        if (key.find("/blob_target/") != String::npos)
            ++blocks_after_stop;
    };
    backend->resetCounts();
    backend->clearJournal();
    gc.setRebuildEdgeBudgetForTest(edge_budget);
    gc.setStopSignal([&] { return stop.load(); });
    const DB::Exception stopped = refusalOf([&] { (void)gc.runRebuildRound(/*force*/ true, {}, nullptr, {}); });
    backend->after_stream_open = {};
    backend->after_stream_block = {};

    EXPECT_EQ(stopped.code(), DB::ErrorCodes::ABORTED) << stopped.message();
    EXPECT_TRUE(gc.roundStopObserved());
    ASSERT_FALSE(merged_run.empty()) << "the rebuild merged no flush into an earlier one";
    for (const JournalEntry & entry : backend->journal())
        if (entry.verb == JournalVerb::Write && entry.keys.front().find("/blob_target/") != String::npos)
            runs_written.push_back(entry.keys.front());
    EXPECT_EQ(runs_written, std::vector<String>{merged_run}) << "the rebuild wrote a run after the stop";
    const size_t run_blocks = bytesAt(*backend, merged_run).value_or(String{}).size() / block_bytes;
    EXPECT_GT(run_blocks, 8u);
    EXPECT_LT(blocks_after_stop.load(), run_blocks / 2) << "the merge read on after the stop";
    const GcState after = stateOf(*backend, layout);
    EXPECT_EQ(after.snap_generation, adopted.snap_generation);
    EXPECT_EQ(after.snap_attempt, adopted.snap_attempt);
}

/// The scheduler's stop reaches the workers that read the manifests ahead of the rebuild: a worker whose read fails ends
/// at the stop instead of retrying through the request window, the round finishes as stopped with nothing adopted, and
/// no worker is still reading when it finishes. The request clock moves only when a request sleeps.
TEST(CASGCRebuildRound, StopEndsTheRetriesOfTheReadsSentAhead)
{
    constexpr size_t parts = 12;
    constexpr uint64_t far_below_the_window_ms = 10'000;
    auto backend = std::make_shared<ReadHookBackend>();
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0};
    config.gc_io_concurrency = 4;
    auto store = Pool::open(backend, config);
    const Layout & layout = store->layout();
    for (size_t i = 0; i < parts; ++i)
        publishPart(store, kNs, "p" + std::to_string(i), "the blob of part " + std::to_string(i));
    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    sched.start();
    requestedRound(sched, sink);
    const GcState adopted = stateOf(*backend, layout);
    const auto clock = VirtualRetryClock::installOn(store);

    const String manifest_prefix = layout.manifestNamespacePrefix(kNs);
    std::atomic<size_t> reads_in_flight{0};
    std::atomic<size_t> failed_reads{0};
    std::atomic<size_t> in_flight_at_finish{1};
    std::once_flag stopping;
    std::optional<std::thread> stopper;
    sink.on_row = [&](const Rec & r)
    {
        if (r.trigger == Rec::Trigger::Rebuild && r.event_type == Rec::EventType::RoundFinish)
            in_flight_at_finish = reads_in_flight.load();
    };
    backend->on_read = [&](const String & key)
    {
        if (!key.starts_with(manifest_prefix))
            return;
        ++reads_in_flight;
        SCOPE_EXIT({ --reads_in_flight; });
        std::call_once(stopping, [&]
        {
            stopper.emplace([&] { sched.stop("test"); });
            while (!sched.stopRequested())
                std::this_thread::yield();
        });
        ++failed_reads;
        throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "injected failure of a manifest read");
    };
    const uint64_t clock_before = clock->nowMs();
    sched.queueRebuild(/*force*/ true);
    ASSERT_TRUE(sink.waitForFinishes(1, Rec::Trigger::Rebuild));
    ASSERT_TRUE(stopper.has_value()) << "the rebuild read no manifest";
    stopper->join();
    backend->on_read = {};

    const Rec fin = finishOf(sink.lastAttemptOf(Rec::Trigger::Rebuild));
    EXPECT_EQ(fin.status, Rec::Status::Cancelled) << fin.error;
    EXPECT_FALSE(fin.gc_generation.has_value());
    EXPECT_LT(clock->nowMs() - clock_before, far_below_the_window_ms) << "a read kept retrying after the stop";
    EXPECT_LE(failed_reads.load(), parts) << "a failed read was sent again after the stop";
    EXPECT_EQ(in_flight_at_finish.load(), 0u) << "a read sent ahead was still in the backend when the round finished";
    const GcState after = stateOf(*backend, layout);
    EXPECT_EQ(after.snap_generation, adopted.snap_generation);
    EXPECT_EQ(after.snap_attempt, adopted.snap_attempt);
}

/// The scheduler's stop, requested while a request before the lease step fails, ends the round at the stop instead of
/// retrying through the request window. The request clock moves only when a request sleeps.
TEST(CASGCRebuildRound, StopEndsTheRetriesOfTheReadsBeforeTheLease)
{
    constexpr uint64_t far_below_the_window_ms = 10'000;
    auto backend = std::make_shared<ReadHookBackend>();
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0};
    auto store = Pool::open(backend, config);
    const Layout & layout = store->layout();
    publishPart(store, kNs, "a", "the blob of part a");
    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    sched.start();
    requestedRound(sched, sink);
    const GcState adopted = stateOf(*backend, layout);
    const auto clock = VirtualRetryClock::installOn(store);

    std::atomic<bool> round_started{false};
    std::atomic<size_t> failed_reads{0};
    std::once_flag stopping;
    std::optional<std::thread> stopper;
    sink.on_row = [&](const Rec & r)
    {
        if (r.trigger == Rec::Trigger::Rebuild && r.event_type == Rec::EventType::RoundStart)
            round_started = true;
    };
    const String state_key = layout.gcStateKey();
    backend->on_read = [&](const String & key)
    {
        if (key != state_key || !round_started)
            return;
        std::call_once(stopping, [&]
        {
            stopper.emplace([&] { sched.stop("test"); });
            while (!sched.stopRequested())
                std::this_thread::yield();
        });
        ++failed_reads;
        throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "injected failure of the read of gc/state");
    };
    const uint64_t clock_before = clock->nowMs();
    sched.queueRebuild(/*force*/ true);
    ASSERT_TRUE(sink.waitForFinishes(1, Rec::Trigger::Rebuild));
    ASSERT_TRUE(stopper.has_value()) << "the rebuild did not read gc/state";
    stopper->join();
    backend->on_read = {};

    const Rec fin = finishOf(sink.lastAttemptOf(Rec::Trigger::Rebuild));
    EXPECT_EQ(fin.status, Rec::Status::Cancelled) << fin.error;
    EXPECT_FALSE(fin.gc_generation.has_value());
    EXPECT_LT(clock->nowMs() - clock_before, far_below_the_window_ms) << "the read kept retrying after the stop";
    EXPECT_LE(failed_reads.load(), 2u) << "the failed read was sent again after the stop";
    const GcState after = stateOf(*backend, layout);
    EXPECT_EQ(after.snap_generation, adopted.snap_generation);
    EXPECT_EQ(after.snap_attempt, adopted.snap_attempt);
}

/// The lease write runs under no background owner, so a stop requested while it fails ends it with the store's transient
/// error rather than the stop's. The round is still recorded as stopped: its verdict is `Cancelled`, not `Failed`.
/// The request clock moves only when a request sleeps.
TEST(CASGCRebuildRound, TransientErrorAfterTheStopIsRecordedAsTheStop)
{
    auto backend = std::make_shared<WriteHookBackend>();
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test", .gc_fold_max_defer_rounds = 0};
    auto store = Pool::open(backend, config);
    const Layout & layout = store->layout();
    publishPart(store, kNs, "a", "the blob of part a");
    RowSink sink;
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    sched.start();
    requestedRound(sched, sink);
    const GcState adopted = stateOf(*backend, layout);
    const auto clock = VirtualRetryClock::installOn(store);

    std::atomic<bool> round_started{false};
    sink.on_row = [&](const Rec & r)
    {
        if (r.trigger == Rec::Trigger::Rebuild && r.event_type == Rec::EventType::RoundStart)
            round_started = true;
    };
    const String state_key = layout.gcStateKey();
    std::once_flag stopping;
    std::optional<std::thread> stopper;
    backend->before_write = [&](const String & key)
    {
        if (key != state_key || !round_started)
            return;
        std::call_once(stopping, [&]
        {
            stopper.emplace([&] { sched.stop("test"); });
            while (!sched.stopRequested())
                std::this_thread::yield();
        });
        throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "injected failure of the write of gc/state");
    };
    sched.queueRebuild(/*force*/ true);
    ASSERT_TRUE(sink.waitForFinishes(1, Rec::Trigger::Rebuild));
    ASSERT_TRUE(stopper.has_value()) << "the rebuild did not write gc/state";
    stopper->join();
    backend->before_write = {};

    const Rec fin = finishOf(sink.lastAttemptOf(Rec::Trigger::Rebuild));
    EXPECT_EQ(fin.status, Rec::Status::Cancelled) << fin.error;
    EXPECT_NE(fin.error_code, DB::ErrorCodes::ABORTED) << "a stop check ended the lease write: " << fin.error;
    EXPECT_FALSE(fin.gc_generation.has_value());
    const GcState after = stateOf(*backend, layout);
    EXPECT_EQ(after.snap_generation, adopted.snap_generation);
    EXPECT_EQ(after.snap_attempt, adopted.snap_attempt);
}

namespace
{

/// Any dropped-request line; the two below add the force mark and the reason.
constexpr std::string_view kDroppedLine = "CAS GC rebuild on disk 'ca': the queued request";
constexpr std::string_view kForcedDroppedLine = "the queued request (FORCE) is dropped: ";
constexpr std::string_view kUnforcedDroppedLine = "the queued request is dropped: ";

/// Waits for the loop's own exit to log the dropped request, so that a later `stop` cannot be the one that took it.
bool waitForDroppedLine(const ScopedLogCapture & capture)
{
    const auto deadline = std::chrono::steady_clock::now() + kWaitBound;
    while (capture.count(kDroppedLine) == 0)
    {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::yield();
    }
    return true;
}

/// Parks the loop's next tick before it takes a request, so a test queues one the loop cannot take.
struct ParkedTick
{
    Gate gate;
    std::atomic<bool> armed{true};

    void arm(CasGcScheduler & sched)
    {
        sched.setBeforeTickLockHookForTest([this]
        {
            if (armed.exchange(false))
                gate.hold();
        });
    }
};

}

/// A `start` that follows `requestStop` without a `stop` must not report the leadership of the previous run.
TEST(CASGCRebuildRequest, StartAfterStopSignalClearsLeadershipHint)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    RowSink sink;
    ParkedTick parked;
    SCOPE_EXIT({ parked.gate.release(); });
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    parked.arm(sched);
    sched.start();
    ASSERT_TRUE(sched.runOneRoundNow().acquired_lease);
    ASSERT_TRUE(sched.liveState().is_leader);

    sched.requestStop("test stop signal");
    sched.start();
    sched.requestRoundSoon();
    ASSERT_TRUE(parked.gate.waitReached()) << "the restarted loop must be parked before its first round";
    EXPECT_FALSE(sched.liveState().is_leader) << "the restarted scheduler has not acquired the lease yet";

    parked.gate.release();
    sched.stop("test");
}

/// STOP takes a request the loop has not taken, and says so once.
TEST(CASGCRebuildRequest, QueuedRequestDroppedByStopIsLoggedOnce)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    ScopedLogCapture capture("test::gc", "warning");
    RowSink sink;
    ParkedTick parked;
    SCOPE_EXIT({ parked.gate.release(); });
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    parked.arm(sched);
    sched.start();
    sched.requestRoundSoon();
    ASSERT_TRUE(parked.gate.waitReached());

    EXPECT_FALSE(sched.queueRebuild(/*force*/ true).joined);
    sched.requestStop("test stop signal");
    EXPECT_EQ(capture.count(String(kForcedDroppedLine) + "test stop signal"), 1u) << capture.captured();
    sched.requestStop("test stop signal");
    parked.gate.release();
    sched.stop("test");
    EXPECT_EQ(capture.count(kDroppedLine), 1u) << capture.captured();
    EXPECT_EQ(capture.prioritiesOf(kDroppedLine), std::vector<Poco::Message::Priority>{Poco::Message::PRIO_WARNING});
    EXPECT_EQ(RowSink::finishes(sink.snapshot(), Rec::Trigger::Rebuild), 0u) << "the dropped request ran";
}

/// A pool that turned terminal while a request waited: the loop's exit takes the request and logs it once.
TEST(CASGCRebuildRequest, QueuedRequestDroppedOnTerminalPoolIsLoggedOnce)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    ScopedLogCapture capture("test::gc", "warning");
    RowSink sink;
    ParkedTick parked;
    SCOPE_EXIT({ parked.gate.release(); });
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    parked.arm(sched);
    sched.start();
    sched.requestRoundSoon();
    ASSERT_TRUE(parked.gate.waitReached());

    sched.queueRebuild(/*force*/ true);
    store->setLifecycleForTest(PoolLifecycle::VanishedForgotten);
    parked.gate.release();
    ASSERT_TRUE(waitForDroppedLine(capture));
    sched.stop("test");
    EXPECT_EQ(capture.count(String(kForcedDroppedLine) + "the pool is terminal or being forgotten"), 1u) << capture.captured();
    EXPECT_EQ(capture.count(kDroppedLine), 1u) << capture.captured();
    EXPECT_EQ(RowSink::finishes(sink.snapshot(), Rec::Trigger::Rebuild), 0u) << "the dropped request ran";
}

/// The loop's exit on the pool's teardown takes the request too.
TEST(CASGCRebuildRequest, QueuedRequestDroppedOnTeardownIsLoggedOnce)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    ScopedLogCapture capture("test::gc", "warning");
    RowSink sink;
    ParkedTick parked;
    SCOPE_EXIT({ parked.gate.release(); });
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    parked.arm(sched);
    sched.start();
    sched.requestRoundSoon();
    ASSERT_TRUE(parked.gate.waitReached());

    sched.queueRebuild(/*force*/ true);
    store->beginTeardown();
    parked.gate.release();
    ASSERT_TRUE(waitForDroppedLine(capture));
    sched.stop("test");
    EXPECT_EQ(capture.count(String(kForcedDroppedLine) + "teardown"), 1u) << capture.captured();
    EXPECT_EQ(capture.count(kDroppedLine), 1u) << capture.captured();
    EXPECT_EQ(RowSink::finishes(sink.snapshot(), Rec::Trigger::Rebuild), 0u) << "the dropped request ran";
}

/// A published FORGET intent: the loop's own exit or the pool's `stop` takes the request, whichever is first. One line.
TEST(CASGCRebuildRequest, QueuedRequestDroppedByForgetIsLoggedOnce)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    ScopedLogCapture capture("test::gc", "warning");
    RowSink sink;
    ParkedTick parked;
    SCOPE_EXIT({ parked.gate.release(); });
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    parked.arm(sched);
    sched.start();
    sched.requestRoundSoon();
    ASSERT_TRUE(parked.gate.waitReached());

    sched.queueRebuild(/*force*/ true);
    store->publishVanishedIntentForTest();
    parked.gate.release();
    ASSERT_TRUE(waitForDroppedLine(capture));
    sched.stop("test");
    EXPECT_EQ(capture.count(kDroppedLine), 1u) << capture.captured();
    EXPECT_EQ(RowSink::finishes(sink.snapshot(), Rec::Trigger::Rebuild), 0u) << "the dropped request ran";
}

/// The FORGET callback's `stop` takes the request while the loop is parked before its tick, so the line names the
/// callback's reason, once.
TEST(CASGCRebuildRequest, QueuedRequestDroppedByTheForgetCallbackNamesItsReason)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    ScopedLogCapture capture("test::gc", "warning");
    RowSink sink;
    ParkedTick parked;
    SCOPE_EXIT({ parked.gate.release(); });
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    parked.arm(sched);
    sched.start();
    sched.requestRoundSoon();
    ASSERT_TRUE(parked.gate.waitReached());

    sched.queueRebuild(/*force*/ true);
    auto forgetting = std::async(std::launch::async, [&]
    {
        store->forgetDisk([&] { sched.stop("the pool is being forgotten"); }, "test forget");
    });
    /// `stop` joins the parked loop, so the gate opens only after the callback logged.
    const bool logged_while_parked = waitForDroppedLine(capture);
    parked.gate.release();
    EXPECT_NO_THROW(forgetting.get());
    EXPECT_TRUE(logged_while_parked);
    EXPECT_EQ(capture.count(String(kForcedDroppedLine) + "the pool is being forgotten"), 1u) << capture.captured();
    EXPECT_EQ(capture.count(kDroppedLine), 1u) << capture.captured();
}

/// A request queued without `FORCE` is logged without the mark.
TEST(CASGCRebuildRequest, DroppedUnforcedRequestHasNoForceMark)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    ASSERT_FALSE(bytesAt(*backend, store->layout().gcStateKey()).has_value()) << "an absent state admits a request without FORCE";
    ScopedLogCapture capture("test::gc", "warning");
    RowSink sink;
    ParkedTick parked;
    SCOPE_EXIT({ parked.gate.release(); });
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    parked.arm(sched);
    sched.start();
    sched.requestRoundSoon();
    ASSERT_TRUE(parked.gate.waitReached());

    EXPECT_FALSE(sched.queueRebuild(/*force*/ false).is_forced);
    sched.requestStop("test stop signal");
    parked.gate.release();
    sched.stop("test");
    EXPECT_EQ(capture.count(String(kUnforcedDroppedLine) + "test stop signal"), 1u) << capture.captured();
    EXPECT_EQ(capture.count(kDroppedLine), 1u) << capture.captured();
}

/// A second request joins the first, and its report carries the effective flag: the OR of the two.
TEST(CASGCRebuildRequest, SecondRequestReportsTheEffectiveForceFlag)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    ASSERT_FALSE(bytesAt(*backend, store->layout().gcStateKey()).has_value());
    RowSink sink;
    ParkedTick parked;
    SCOPE_EXIT({ parked.gate.release(); });
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    parked.arm(sched);
    sched.start();
    sched.requestRoundSoon();
    ASSERT_TRUE(parked.gate.waitReached());

    const RebuildRequestReport first = sched.queueRebuild(/*force*/ true);
    EXPECT_TRUE(first.is_forced);
    EXPECT_FALSE(first.joined);
    const RebuildRequestReport second = sched.queueRebuild(/*force*/ false);
    EXPECT_TRUE(second.is_forced) << "the stored request is forced";
    EXPECT_TRUE(second.joined);

    parked.gate.release();
    ASSERT_TRUE(sink.waitForFinishes(1, Rec::Trigger::Rebuild));
    sched.stop("test");
    EXPECT_EQ(RowSink::finishes(sink.snapshot(), Rec::Trigger::Rebuild), 1u) << "the joined requests run as one rebuild";
}

/// A forced request that joins an unforced one makes the queued request forced, and the rebuild runs with `FORCE`.
TEST(CASGCRebuildRequest, ForcedRequestJoiningAnUnforcedOneRunsForced)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    ASSERT_FALSE(bytesAt(*backend, store->layout().gcStateKey()).has_value()) << "an absent state admits a request without FORCE";
    RowSink sink;
    ParkedTick parked;
    SCOPE_EXIT({ parked.gate.release(); });
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    parked.arm(sched);
    sched.start();
    sched.requestRoundSoon();
    ASSERT_TRUE(parked.gate.waitReached());

    const RebuildRequestReport first = sched.queueRebuild(/*force*/ false);
    EXPECT_FALSE(first.is_forced);
    EXPECT_FALSE(first.joined);
    const RebuildRequestReport second = sched.queueRebuild(/*force*/ true);
    EXPECT_TRUE(second.is_forced);
    EXPECT_TRUE(second.joined);

    parked.gate.release();
    ASSERT_TRUE(sink.waitForFinishes(1, Rec::Trigger::Rebuild));
    sched.stop("test");
    const std::vector<Rec> attempt = sink.lastAttemptOf(Rec::Trigger::Rebuild);
    std::optional<UInt64> is_forced;
    for (const Rec & r : attempt)
        if (r.event_type == Rec::EventType::PhaseFinish && r.phase == gcPhaseName(GcPhase::ReplayOwners))
            if (const auto it = r.phase_metrics.find(GcKey::is_forced); it != r.phase_metrics.end())
                is_forced = it->second;
    EXPECT_EQ(is_forced, std::optional<UInt64>(1)) << "the rebuild ran without FORCE";
    EXPECT_EQ(RowSink::finishes(sink.snapshot(), Rec::Trigger::Rebuild), 1u) << "the joined requests run as one rebuild";
}

/// After the loop exited no request is admitted.
TEST(CASGCRebuildRequest, RequestAfterLoopExitIsRefused)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    RowSink sink;
    CasGcScheduler sched(store, std::chrono::seconds(1), "test::gc", "ca", sink.logger());
    sched.start();
    store->setLifecycleForTest(PoolLifecycle::VanishedForgotten);
    sched.requestRoundSoon();
    ASSERT_TRUE(sched.waitForTerminalSelfExitForTest(kWaitBound));

    const DB::Exception refusal = refusalOf([&] { sched.queueRebuild(/*force*/ true); });
    EXPECT_EQ(refusal.code(), DB::ErrorCodes::BAD_ARGUMENTS);
    sched.stop("test");
    EXPECT_EQ(RowSink::finishes(sink.snapshot(), Rec::Trigger::Rebuild), 0u);
}

/// The loop empties the slot when it takes the request, so a second request can wait while the first rebuild runs.
TEST(CASGCRebuildRequest, RequestQueuedWhileARebuildRuns)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    publishPart(store, kNs, "a", "the blob of part a");
    Gate gate;
    std::atomic<bool> hold_once{true};
    RowSink sink;
    sink.on_row = [&](const Rec & r)
    {
        if (isRebuildPhaseRow(r, GcPhase::AcquireLease) && hold_once.exchange(false))
            gate.hold();
    };
    CasGcScheduler sched(store, kRequestedRoundsOnly, "test::gc", "ca", sink.logger());
    SCOPE_EXIT({ gate.release(); });
    sched.start();
    sched.queueRebuild(/*force*/ true);
    ASSERT_TRUE(gate.waitReached());

    EXPECT_FALSE(sched.queueRebuild(/*force*/ true).joined) << "the loop took the first request";
    gate.release();
    ASSERT_TRUE(sink.waitForFinishes(2, Rec::Trigger::Rebuild));
    sched.stop("test");
    EXPECT_EQ(RowSink::finishes(sink.snapshot(), Rec::Trigger::Rebuild), 2u);
}
