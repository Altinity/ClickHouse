#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFoldSealFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasGcStateFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRefCkptFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasBlobInDegree.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Common/Exception.h>
#include "cas_test_helpers.h"

/// The GC baseline rebuild over a `gc/state` that does not decode or is absent on a pool with GC history: the round
/// runs without a lease and writes `gc/state` once, at its commit, conditional on the object it read. And the regular
/// round's refusal to create a fresh `gc/state` over GC history.

namespace DB::ErrorCodes
{
extern const int CORRUPTED_DATA;
extern const int UNKNOWN_FORMAT_VERSION;
}

using namespace DB::Cas;
using namespace DB::Cas::tests;

namespace
{

constexpr std::chrono::seconds kWaitBound{60};
const RootNamespace kNs{"test/lost_state@cas@"};
const String kGarbage = "not a gc/state";
const String kBootstrapRefusal = "gc/state is absent on a pool with GC history; run SYSTEM CAS GC REBUILD";
const UInt128 kFirst = hexToU128("000000000000000000000000000000c1");
const UInt128 kRebuilder = hexToU128("000000000000000000000000000000c2");
const UInt128 kOther = hexToU128("000000000000000000000000000000c3");

/// Runs `before_write` before every write it serves, except the writes `before_write` issues itself; it may throw to
/// cut the caller at that write. Records the page size of every `LIST` request.
class WriteHookBackend final : public CountingBackend
{
public:
    std::function<void(const String &)> before_write;

    DB::Cas::Backend::RawListPage list(const String & prefix, const String & cursor, size_t limit,
                                       DB::Cas::TransportAccess & access) override
    {
        {
            std::lock_guard lock(list_limits_mutex);
            list_limits.emplace_back(prefix, limit);
        }
        return CountingBackend::list(prefix, cursor, limit, access);
    }

    std::vector<std::pair<String, size_t>> listLimits()
    {
        std::lock_guard lock(list_limits_mutex);
        return list_limits;
    }

    void clearListLimits()
    {
        std::lock_guard lock(list_limits_mutex);
        list_limits.clear();
    }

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
    std::mutex list_limits_mutex;
    std::vector<std::pair<String, size_t>> list_limits;
};

/// Holds a thread at one point until the test releases it.
struct Gate
{
    std::mutex mutex;
    std::condition_variable cv;
    bool reached = false;
    bool released = false;
    bool finished = false;

    void hold()
    {
        std::unique_lock lock(mutex);
        reached = true;
        cv.notify_all();
        cv.wait_for(lock, kWaitBound, [&] { return released; });
    }

    /// False when the held thread finished without reaching the point.
    bool waitReached()
    {
        std::unique_lock lock(mutex);
        cv.wait_for(lock, kWaitBound, [&] { return reached || finished; });
        return reached;
    }

    void finish()
    {
        {
            std::lock_guard lock(mutex);
            finished = true;
        }
        cv.notify_all();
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

/// The test pool's own prefix, and one that itself contains the `/attempt/` segment of the GC keys.
const std::vector<String> kPoolPrefixes{"p", "team/attempt/blue"};

PoolPtr openPoolAt(const std::shared_ptr<WriteHookBackend> & backend, const String & pool_prefix)
{
    return Pool::open(backend, PoolConfig{.pool_prefix = pool_prefix, .server_root_id = "test", .gc_fold_max_defer_rounds = 0});
}

ManifestId publishPart(const PoolPtr & store, const String & ref_name, const std::vector<String> & payloads)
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
    info.intended_ref = kNs.string() + "/" + ref_name;
    auto build = store->beginPartWrite(info);
    const ManifestId id = build->stageManifest(entries);
    build->precommitAdd(kNs, ref_name, id);
    for (const String & payload : payloads)
        build->putBlob(idOf(payload), BlobSource::fromString(payload));
    build->promote(kNs, ref_name, build->buildId(), id);
    return id;
}

std::vector<String> payloadsNamed(const String & prefix, size_t count)
{
    std::vector<String> payloads;
    for (size_t i = 0; i < count; ++i)
        payloads.push_back(prefix + " " + std::to_string(i));
    return payloads;
}

std::optional<Object> readAt(Backend & backend, const String & key)
{
    OperationForTest op(backend);
    return (*op).read(key, Retry::standard());
}

std::optional<String> bytesAt(Backend & backend, const String & key)
{
    if (const auto got = readAt(backend, key))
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

void removeKey(Backend & backend, const String & key)
{
    OperationForTest op(backend);
    ASSERT_EQ((*op).removeCurrent(key, Retry::standard()), Removal::Removed);
}

bool bodyReads(Backend & backend, const Layout & layout, const String & payload)
{
    const auto got = bytesAt(backend, layout.blobKey(idOf(payload)));
    return got.has_value() && got->ends_with(payload);
}

/// A source edge of the GC baseline: the blob's key and the edge's source.
using EdgeRow = std::pair<String, UInt128>;

/// The edges a part published by `publishPart` adds: one per payload, from its manifest `id`.
std::vector<EdgeRow> edgesOfPart(const Layout & layout, const ManifestId & id, const std::vector<String> & payloads)
{
    std::vector<EdgeRow> rows;
    for (size_t i = 0; i < payloads.size(); ++i)
        rows.emplace_back(layout.blobKey(idOf(payloads[i])), sourceEdgeId(id, "f" + std::to_string(i) + ".bin"));
    return rows;
}

/// Every source edge of the adopted baseline, sorted; an edge listed twice stays twice.
std::vector<EdgeRow> adoptedEdgeRows(Backend & backend, const Layout & layout)
{
    const GcState state = decodeGcState(*bytesAt(backend, layout.gcStateKey()));
    const CasFoldSeal seal = decodeFoldSeal(*bytesAt(backend, layout.foldSealKey(state.snap_generation, state.snap_attempt)));
    OperationForTest op(backend);
    std::vector<EdgeRow> rows;
    for (const RunRef & run : seal.blob_target_runs)
    {
        auto reader = openSourceEdgeRun(*op, run.key);
        SourceEdgeRecord rec;
        while (reader.next(rec))
            if (rec.marker == RunMarker::Edge)
                rows.emplace_back(layout.blobKey(rec.ref), rec.source_id);
    }
    std::sort(rows.begin(), rows.end());
    return rows;
}

std::vector<EdgeRow> sortedRows(std::vector<EdgeRow> rows)
{
    std::sort(rows.begin(), rows.end());
    return rows;
}

String generationsTop(const Layout & layout)
{
    const String first = layout.gcGenPrefix(0);
    return first.substr(0, first.size() - 2);
}

std::vector<String> keysUnder(Backend & backend, const String & prefix)
{
    OperationForTest op(backend);
    std::vector<String> keys;
    (*op).forEachListedKey(prefix, [&](const ListedKey & k) { keys.push_back(k.key); return true; }, Retry::standard());
    return keys;
}

/// The highest generation any key under `gc/gen/` names.
uint64_t highestListedGeneration(Backend & backend, const Layout & layout)
{
    const String top = generationsTop(layout);
    uint64_t highest = 0;
    for (const String & key : keysUnder(backend, top))
        highest = std::max<uint64_t>(highest, std::stoull(key.substr(top.size(), key.find('/', top.size()) - top.size())));
    return highest;
}

bool anySealIn(Backend & backend, const Layout & layout, uint64_t generation)
{
    for (const String & key : keysUnder(backend, layout.gcGenPrefix(generation)))
        if (key.ends_with("/fold_seal"))
            return true;
    return false;
}

struct Thrown
{
    int code = 0;
    String message;
};

template <typename F>
Thrown thrownBy(F && f)
{
    try
    {
        f();
    }
    catch (const DB::Exception & e)
    {
        return {e.code(), e.message()};
    }
    catch (const std::exception & e)
    {
        return {-1, e.what()};
    }
    return {};
}

/// The write hook cut every write from the `n`-th one under `gc/gen/` on, as a stop of the round there does.
void cutAtGenerationWrite(WriteHookBackend & backend, const Layout & layout, size_t n, std::shared_ptr<std::atomic<size_t>> seen)
{
    const String top = generationsTop(layout);
    backend.before_write = [top, n, seen](const String & key)
    {
        if (key.starts_with(top) && ++*seen >= n)
            throw std::runtime_error("the round stops here");
    };
}

}

/// A rebuild over a `gc/state` that does not decode replaces it with one conditional write on the token of
/// the one read of it, and the installed state is an ordinary one: a regular round of another `Gc` takes the lease over
/// and commits.
TEST(CASGCRebuildLostState, GarbageStateIsReplacedOnItsToken)
{
    auto backend = std::make_shared<WriteHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPart(store, "a", {"the blob of part a"});
    Gc first(store, kFirst);
    ASSERT_TRUE(first.runRegularRound().acquired_lease);
    const GcState adopted = stateOf(*backend, layout);
    overwrite(*backend, layout.gcStateKey(), kGarbage);
    EXPECT_EQ(thrownBy([&] { first.runRegularRound(); }).code, DB::ErrorCodes::CORRUPTED_DATA);

    Gc rebuilder(store, kRebuilder);
    backend->clearJournal();
    std::optional<ScopedLogCapture> capture;
    capture.emplace("CasGc", "warning");
    const RebuildReport rep = rebuilder.runRebuildRound(/*force*/ false, {}, nullptr, {});
    const size_t decode_errors_logged = capture->count(thrownBy([] { (void)decodeGcState(kGarbage); }).message);
    const size_t state_keys_logged = capture->count("'" + layout.gcStateKey() + "' does not decode");
    capture.reset();
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_EQ(rep.state_decode_error, thrownBy([] { (void)decodeGcState(kGarbage); }).message);
    EXPECT_EQ(decode_errors_logged, 1u) << "a rebuild that succeeds logs why the state it replaced did not decode";
    EXPECT_EQ(state_keys_logged, 1u);
    std::vector<std::pair<JournalVerb, String>> state_requests;
    for (const JournalEntry & entry : backend->journal())
        if (entry.verb != JournalVerb::Mark && entry.keys == std::vector<String>{layout.gcStateKey()})
            state_requests.emplace_back(entry.verb, entry.detail);
    EXPECT_EQ(state_requests, (std::vector<std::pair<JournalVerb, String>>{{JournalVerb::Read, ""}, {JournalVerb::Write, "replace"}}));
    const GcState rebuilt = stateOf(*backend, layout);
    EXPECT_EQ(rebuilt.lease.owner, kRebuilder);
    EXPECT_EQ(rebuilt.snap_attempt, rebuilt.lease.seq);
    EXPECT_GT(rebuilt.snap_generation, adopted.snap_generation);
    EXPECT_GT(rebuilt.round, adopted.round);
    EXPECT_EQ(rep.adopted_seal_generation, adopted.snap_generation) << "the holds come from the newest seal";

    publishPart(store, "b", {"the blob of part b"});
    Gc other(store, kOther);
    EXPECT_FALSE(other.runRegularRound().acquired_lease);
    ASSERT_TRUE(other.runRegularRound().acquired_lease);
    const GcState after = stateOf(*backend, layout);
    EXPECT_EQ(after.lease.owner, kOther);
    EXPECT_EQ(after.snap_generation, rebuilt.snap_generation + 1);
    EXPECT_TRUE(bodyReads(*backend, layout, "the blob of part a"));
    EXPECT_TRUE(bodyReads(*backend, layout, "the blob of part b"));
}

/// The commit is conditional on the object the round read: garbage written over it during the round makes the commit
/// install nothing.
TEST(CASGCRebuildLostState, GarbageReplacedDuringTheRunInstallsNothing)
{
    auto backend = std::make_shared<WriteHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPart(store, "a", {"the blob of part a"});
    Gc first(store, kFirst);
    ASSERT_TRUE(first.runRegularRound().acquired_lease);
    overwrite(*backend, layout.gcStateKey(), kGarbage);

    const String other_garbage = "other garbage";
    const String top = generationsTop(layout);
    std::atomic<bool> replaced{false};
    backend->before_write = [&](const String & key)
    {
        if (key.starts_with(top) && !replaced.exchange(true))
            overwrite(*backend, layout.gcStateKey(), other_garbage);
    };
    Gc rebuilder(store, kRebuilder);
    std::optional<RebuildReport> rep;
    const Thrown thrown = thrownBy([&] { rep = rebuilder.runRebuildRound(/*force*/ true, {}, nullptr, {}); });
    backend->before_write = {};
    ASSERT_EQ(thrown.code, 0) << thrown.message;
    ASSERT_TRUE(replaced);
    EXPECT_FALSE(rep->performed);
    EXPECT_NE(rep->refusal.find("competing writer"), String::npos) << rep->refusal;
    EXPECT_EQ(bytesAt(*backend, layout.gcStateKey()), other_garbage);
}

/// Two rebuilds in a row over garbage whose commit is refused. Without a lease both count attempts from 1, so the second
/// must take a generation above the objects the first one left. A part published between them makes their runs differ.
TEST(CASGCRebuildLostState, TwoRefusedRunsInARowUseDifferentGenerations)
{
    auto backend = std::make_shared<WriteHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPart(store, "a", {"the blob of part a"});
    Gc first(store, kFirst);
    ASSERT_TRUE(first.runRegularRound().acquired_lease);
    overwrite(*backend, layout.gcStateKey(), kGarbage);

    /// The round writes a lost `gc/state` only at its commit; the same garbage under a new token refuses it.
    backend->before_write = [&](const String & key)
    {
        if (key == layout.gcStateKey())
            overwrite(*backend, key, kGarbage);
    };
    Gc rebuilder(store, kRebuilder);
    uint64_t highest = highestListedGeneration(*backend, layout);
    for (const size_t run : {1UL, 2UL})
    {
        SCOPED_TRACE(run);
        std::optional<RebuildReport> rep;
        const Thrown thrown = thrownBy([&] { rep = rebuilder.runRebuildRound(/*force*/ false, {}, nullptr, {}); });
        ASSERT_EQ(thrown.code, 0) << thrown.message;
        EXPECT_FALSE(rep->performed);
        EXPECT_NE(rep->refusal.find("changed under the rebuild"), String::npos) << rep->refusal;
        const uint64_t left = highestListedGeneration(*backend, layout);
        EXPECT_GT(left, highest) << "the refused rebuild left no object of its own generation";
        EXPECT_TRUE(anySealIn(*backend, layout, left));
        highest = left;
        publishPart(store, "after_" + std::to_string(run), {"the blob after run " + std::to_string(run)});
    }

    backend->before_write = {};
    const RebuildReport rep = rebuilder.runRebuildRound(/*force*/ false, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_GT(rep.generation, highest);
    EXPECT_EQ(stateOf(*backend, layout).snap_generation, rep.generation);
}

/// Two rebuilds over the same garbage install at most one baseline. Both list `gc/gen/` before either
/// writes, so they write the same keys. With nothing written between them the second writer of each key finds its own
/// bytes and loses at the commit; with a part published between them it meets divergent bytes and fails.
TEST(CASGCRebuildLostState, TwoRunsOverGarbageInstallOneBaseline)
{
    for (const bool writer_between : {false, true})
    {
        SCOPED_TRACE(writer_between ? "a part published between the two runs" : "nothing written between the two runs");
        auto backend = std::make_shared<WriteHookBackend>();
        auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
        const Layout & layout = store->layout();
        publishPart(store, "a", {"the blob of part a"});
        Gc first(store, kFirst);
        ASSERT_TRUE(first.runRegularRound().acquired_lease);
        overwrite(*backend, layout.gcStateKey(), kGarbage);

        const String top = generationsTop(layout);
        Gate gate;
        std::atomic<bool> held{false};
        std::thread::id holder;
        backend->before_write = [&](const String & key)
        {
            if (key.starts_with(top) && std::this_thread::get_id() == holder && !held.exchange(true))
                gate.hold();
        };

        Gc slow(store, kRebuilder);
        std::optional<RebuildReport> slow_rep;
        Thrown slow_thrown;
        std::mutex holder_mutex;
        std::unique_lock holder_lock(holder_mutex);
        std::thread slow_thread([&]
        {
            {
                std::lock_guard lock(holder_mutex);
            }
            slow_thrown = thrownBy([&] { slow_rep = slow.runRebuildRound(/*force*/ false, {}, nullptr, {}); });
            gate.finish();
        });
        holder = slow_thread.get_id();
        holder_lock.unlock();
        const bool reached = gate.waitReached();
        std::optional<RebuildReport> fast_rep;
        Thrown fast_thrown;
        Gc fast(store, kOther);
        if (reached)
        {
            if (writer_between)
                publishPart(store, "b", {"the blob of part b"});
            fast_thrown = thrownBy([&] { fast_rep = fast.runRebuildRound(/*force*/ false, {}, nullptr, {}); });
        }
        gate.release();
        slow_thread.join();
        backend->before_write = {};
        ASSERT_TRUE(reached) << "the first run did not reach its first write under gc/gen/: " << slow_thrown.message;
        ASSERT_EQ(fast_thrown.code, 0) << fast_thrown.message;

        ASSERT_TRUE(fast_rep->performed) << fast_rep->refusal;
        if (writer_between)
        {
            EXPECT_EQ(slow_thrown.code, DB::ErrorCodes::CORRUPTED_DATA) << slow_thrown.message;
            EXPECT_NE(slow_thrown.message.find("divergent"), String::npos) << slow_thrown.message;
        }
        else
        {
            ASSERT_EQ(slow_thrown.code, 0) << slow_thrown.message;
            EXPECT_FALSE(slow_rep->performed);
            EXPECT_NE(slow_rep->refusal.find("competing writer"), String::npos) << slow_rep->refusal;
        }
        const GcState installed = stateOf(*backend, layout);
        EXPECT_EQ(installed.lease.owner, kOther);
        EXPECT_EQ(installed.snap_generation, fast_rep->generation);
        EXPECT_EQ(installed.round, fast_rep->round);

        store->renewWatermarkOnce();
        ASSERT_TRUE(fast.runRegularRound().acquired_lease);
        EXPECT_EQ(stateOf(*backend, layout).snap_generation, fast_rep->generation + 1);
        EXPECT_TRUE(bodyReads(*backend, layout, "the blob of part a"));
        if (writer_between)
            EXPECT_TRUE(bodyReads(*backend, layout, "the blob of part b"));
    }
}

/// A rebuild over garbage that stops after its first flush leaves the garbage in place, and regular
/// rounds keep failing closed on it.
TEST(CASGCRebuildLostState, StoppedRunOverGarbageLeavesTheGarbage)
{
    auto backend = std::make_shared<WriteHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPart(store, "a", payloadsNamed("a", 8));
    Gc first(store, kFirst);
    ASSERT_TRUE(first.runRegularRound().acquired_lease);
    overwrite(*backend, layout.gcStateKey(), kGarbage);
    const uint64_t listed_before = highestListedGeneration(*backend, layout);

    auto seen = std::make_shared<std::atomic<size_t>>(0);
    cutAtGenerationWrite(*backend, layout, 2, seen);
    Gc rebuilder(store, kRebuilder);
    rebuilder.setRebuildEdgeBudgetForTest(1);
    const Thrown thrown = thrownBy([&] { (void)rebuilder.runRebuildRound(/*force*/ false, {}, nullptr, {}); });
    backend->before_write = {};
    EXPECT_NE(thrown.code, 0);
    ASSERT_GE(seen->load(), 2u) << "the round did not reach its second write under gc/gen/: " << thrown.message;

    EXPECT_EQ(bytesAt(*backend, layout.gcStateKey()), kGarbage);
    EXPECT_GT(highestListedGeneration(*backend, layout), listed_before);
    EXPECT_FALSE(anySealIn(*backend, layout, highestListedGeneration(*backend, layout)));
    EXPECT_EQ(thrownBy([&] { rebuilder.runRegularRound(); }).code, DB::ErrorCodes::CORRUPTED_DATA);
    Gc other(store, kOther);
    EXPECT_EQ(thrownBy([&] { other.runRegularRound(); }).code, DB::ErrorCodes::CORRUPTED_DATA);
    EXPECT_EQ(bytesAt(*backend, layout.gcStateKey()), kGarbage);
}

/// A rebuild over an absent or undecodable `gc/state` that stopped after its first flush and before its seal leaves runs
/// of a generation without a seal. The next rebuild reads them as debris: with no older seal the pool never sealed,
/// otherwise the holds come from the older seal. It installs a baseline, and a regular round commits after it.
TEST(CASGCRebuildLostState, RunStoppedBeforeItsSealIsRebuiltAgain)
{
    for (const bool older_seal : {false, true})
    {
        for (const bool garbage : {false, true})
        {
            SCOPED_TRACE(fmt::format("{}, {}", older_seal ? "an older seal" : "no seal", garbage ? "undecodable" : "absent"));
            auto backend = std::make_shared<WriteHookBackend>();
            auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
            const Layout & layout = store->layout();
            publishPart(store, "a", payloadsNamed("a", 8));
            Gc first(store, kFirst);
            if (older_seal)
            {
                ASSERT_TRUE(first.runRegularRound().acquired_lease);
            }
            else
            {
                /// A first round stopped before its seal: it created `gc/state` and wrote runs.
                backend->before_write = [](const String & key)
                {
                    if (key.ends_with("/fold_seal"))
                        throw std::runtime_error("the first round stops before its seal");
                };
                EXPECT_NE(thrownBy([&] { first.runRegularRound(); }).code, 0);
                backend->before_write = {};
                ASSERT_GE(highestListedGeneration(*backend, layout), 1u);
                ASSERT_FALSE(anySealIn(*backend, layout, highestListedGeneration(*backend, layout)));
            }
            const uint64_t sealed_generation = older_seal ? stateOf(*backend, layout).snap_generation : 0;
            if (garbage)
                overwrite(*backend, layout.gcStateKey(), kGarbage);
            else
                removeKey(*backend, layout.gcStateKey());
            const std::optional<String> lost = bytesAt(*backend, layout.gcStateKey());

            auto seen = std::make_shared<std::atomic<size_t>>(0);
            cutAtGenerationWrite(*backend, layout, 2, seen);
            Gc stopped(store, kRebuilder);
            stopped.setRebuildEdgeBudgetForTest(1);
            const Thrown cut = thrownBy([&] { (void)stopped.runRebuildRound(/*force*/ false, {}, nullptr, {}); });
            backend->before_write = {};
            ASSERT_GE(seen->load(), 2u) << "the round did not reach its second write under gc/gen/: " << cut.message;
            EXPECT_EQ(bytesAt(*backend, layout.gcStateKey()), lost);
            const uint64_t debris_generation = highestListedGeneration(*backend, layout);
            EXPECT_FALSE(anySealIn(*backend, layout, debris_generation));

            Gc regular(store, kOther);
            const Thrown refused = thrownBy([&] { regular.runRegularRound(); });
            EXPECT_EQ(refused.code, DB::ErrorCodes::CORRUPTED_DATA) << refused.message;
            if (!garbage)
                EXPECT_NE(refused.message.find(kBootstrapRefusal), String::npos) << refused.message;
            EXPECT_EQ(bytesAt(*backend, layout.gcStateKey()), lost);

            Gc again(store, kRebuilder);
            const RebuildReport rep = again.runRebuildRound(/*force*/ false, {}, nullptr, {});
            ASSERT_TRUE(rep.performed) << rep.refusal;
            EXPECT_GT(rep.generation, debris_generation);
            EXPECT_EQ(rep.adopted_seal_generation, sealed_generation);
            EXPECT_EQ(rep.virgin_by_enumeration, !older_seal);
            const GcState rebuilt = stateOf(*backend, layout);
            EXPECT_EQ(rebuilt.snap_generation, rep.generation);
            EXPECT_EQ(rebuilt.lease.owner, kRebuilder);

            publishPart(store, "b", {"the blob of part b"});
            store->renewWatermarkOnce();
            ASSERT_TRUE(again.runRegularRound().acquired_lease);
            EXPECT_EQ(stateOf(*backend, layout).snap_generation, rep.generation + 1);
            for (const String & payload : payloadsNamed("a", 8))
                EXPECT_TRUE(bodyReads(*backend, layout, payload)) << payload;
            EXPECT_TRUE(bodyReads(*backend, layout, "the blob of part b"));
        }
    }
}

/// A first rebuild on a pool with no GC history creates a generation-0 `gc/state` and stops after its first flush,
/// before its seal. A `FORCE` rebuild reads the unsealed generation as debris, as a regular round folds over it, and
/// installs a baseline.
TEST(CASGCRebuildLostState, InterruptedFirstRebuildIsRebuiltWithForce)
{
    auto backend = std::make_shared<WriteHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPart(store, "a", payloadsNamed("a", 8));

    auto seen = std::make_shared<std::atomic<size_t>>(0);
    cutAtGenerationWrite(*backend, layout, 2, seen);
    Gc stopped(store, kRebuilder);
    stopped.setRebuildEdgeBudgetForTest(1);
    const Thrown cut = thrownBy([&] { (void)stopped.runRebuildRound(/*force*/ false, {}, nullptr, {}); });
    backend->before_write = {};
    ASSERT_GE(seen->load(), 2u) << "the round did not reach its second write under gc/gen/: " << cut.message;
    ASSERT_EQ(stateOf(*backend, layout).snap_generation, 0u);
    const uint64_t debris_generation = highestListedGeneration(*backend, layout);
    ASSERT_GE(debris_generation, 1u);
    ASSERT_FALSE(anySealIn(*backend, layout, debris_generation));

    Gc again(store, kRebuilder);
    std::optional<RebuildReport> rep;
    const Thrown thrown = thrownBy([&] { rep = again.runRebuildRound(/*force*/ true, {}, nullptr, {}); });
    ASSERT_EQ(thrown.code, 0) << thrown.message;
    ASSERT_TRUE(rep->performed) << rep->refusal;
    EXPECT_GT(rep->generation, debris_generation);
    EXPECT_EQ(stateOf(*backend, layout).snap_generation, rep->generation);

    publishPart(store, "b", {"the blob of part b"});
    store->renewWatermarkOnce();
    ASSERT_TRUE(again.runRegularRound().acquired_lease);
    EXPECT_EQ(stateOf(*backend, layout).snap_generation, rep->generation + 1);
    for (const String & payload : payloadsNamed("a", 8))
        EXPECT_TRUE(bodyReads(*backend, layout, payload)) << payload;
    EXPECT_TRUE(bodyReads(*backend, layout, "the blob of part b"));
}

/// A `Gc` whose first round created `gc/state` and failed before its first write under `gc/gen/` remembers that lease.
/// When the state is then lost, its regular rounds refuse the vanished state, and its rebuild, with or without `FORCE`,
/// runs without a lease and creates the state at its commit.
TEST(CASGCRebuildLostState, StateLostBeforeAnyGenerationIsRebuiltByTheServerThatObservedIt)
{
    for (const bool force : {false, true})
    {
        SCOPED_TRACE(force ? "FORCE" : "no FORCE");
        auto backend = std::make_shared<WriteHookBackend>();
        auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
        const Layout & layout = store->layout();
        publishPart(store, "a", payloadsNamed("a", 4));

        Gc first(store, kFirst);
        auto seen = std::make_shared<std::atomic<size_t>>(0);
        cutAtGenerationWrite(*backend, layout, 1, seen);
        EXPECT_NE(thrownBy([&] { first.runRegularRound(); }).code, 0);
        backend->before_write = {};
        ASSERT_TRUE(bytesAt(*backend, layout.gcStateKey()).has_value()) << "the first round created the lease";
        ASSERT_TRUE(keysUnder(*backend, generationsTop(layout)).empty());
        removeKey(*backend, layout.gcStateKey());
        EXPECT_EQ(thrownBy([&] { first.runRegularRound(); }).code, DB::ErrorCodes::CORRUPTED_DATA);

        std::optional<RebuildReport> rep;
        const Thrown thrown = thrownBy([&] { rep = first.runRebuildRound(force, {}, nullptr, {}); });
        ASSERT_EQ(thrown.code, 0) << thrown.message;
        ASSERT_TRUE(rep->performed) << rep->refusal;
        const GcState rebuilt = stateOf(*backend, layout);
        EXPECT_EQ(rebuilt.snap_generation, rep->generation);
        EXPECT_EQ(rebuilt.lease.owner, kFirst);

        store->renewWatermarkOnce();
        ASSERT_TRUE(first.runRegularRound().acquired_lease);
        EXPECT_EQ(stateOf(*backend, layout).snap_generation, rep->generation + 1);
        for (const String & payload : payloadsNamed("a", 4))
            EXPECT_TRUE(bodyReads(*backend, layout, payload)) << payload;
    }
}

/// The holds of the newest of two seals, each with its own hold above the cursor, ride through a rebuild over garbage,
/// and the next regular round keeps the life held, below the planted position. Also under a pool prefix that itself
/// contains `/attempt/`.
TEST(CASGCRebuildLostState, HoldOfTheNewestSealSurvivesARebuildOverGarbage)
{
    for (const String & pool_prefix : kPoolPrefixes)
    {
        SCOPED_TRACE("pool prefix " + pool_prefix);
        auto backend = std::make_shared<WriteHookBackend>();
        auto store = openPoolAt(backend, pool_prefix);
        const Layout & layout = store->layout();
        publishPart(store, "a", {"the blob of part a"});
        Gc first(store, kFirst);
        ASSERT_TRUE(first.runRegularRound().acquired_lease);
        const GcState older = stateOf(*backend, layout);
        publishPart(store, "b", {"the blob of part b"});
        ASSERT_TRUE(first.runRegularRound().acquired_lease);
        const GcState newer = stateOf(*backend, layout);
        ASSERT_GT(newer.snap_generation, older.snap_generation);
        const UInt128 life = catalogLifeIdForTest(*backend, layout, kNs);

        const auto plant = [&](const GcState & at, HoldReason reason, uint64_t distance, uint32_t retries)
        {
            const std::optional<String> bytes = bytesAt(*backend, layout.foldSealKey(at.snap_generation, at.snap_attempt));
            EXPECT_TRUE(bytes.has_value()) << "the seal of generation " << at.snap_generation << " is gone";
            const RefTxnId cursor = decodeFoldSeal(bytes.value_or(String{})).ref_lives.at(life).coverage.last_folded_ref_id;
            const RefHold hold{.reason = reason, .offending_position = RefTxnId{cursor.writer_epoch, cursor.ref_sequence + distance},
                               .retry_count = retries, .next_retry_round = 1000000};
            seedFoldCursorForTest(*backend, layout, kNs, cursor, hold, at.snap_generation, at.snap_attempt);
            return hold;
        };
        const RefHold of_older = plant(older, HoldReason::GapBelowWitness, 1000, 3);
        const RefHold of_newer = plant(newer, HoldReason::BodyUndecodable, 2000, 5);
        ASSERT_NE(of_older, of_newer);
        overwrite(*backend, layout.gcStateKey(), kGarbage);

        Gc rebuilder(store, kRebuilder);
        RoundReport progress;
        const RebuildReport rep = rebuilder.runRebuildRound(/*force*/ false, {}, &progress, {});
        ASSERT_TRUE(rep.performed) << rep.refusal;
        EXPECT_EQ(rep.adopted_seal_generation, newer.snap_generation);
        EXPECT_EQ(progress.namespaces_held, 1u) << "the round's own report counts the carried hold";
        ASSERT_TRUE(rebuilder.poolStatistics().head().has_value());
        EXPECT_EQ(rebuilder.poolStatistics().head()->namespaces_held, std::optional<uint64_t>(1));
        const auto row_of_adopted = [&]
        {
            const GcState st = stateOf(*backend, layout);
            return decodeFoldSeal(*bytesAt(*backend, layout.foldSealKey(st.snap_generation, st.snap_attempt))).ref_lives.at(life).coverage;
        };
        const RefCoverage carried = row_of_adopted();
        EXPECT_EQ(carried.classification, CoverageClass::Clamped);
        ASSERT_TRUE(carried.hold.has_value());
        EXPECT_EQ(*carried.hold, of_newer);

        store->renewWatermarkOnce();
        ASSERT_TRUE(rebuilder.runRegularRound().acquired_lease);
        const RefCoverage next = row_of_adopted();
        EXPECT_EQ(next.classification, CoverageClass::Clamped);
        EXPECT_TRUE(next.hold.has_value());
        EXPECT_LT(next.last_folded_ref_id, of_newer.offending_position);
        EXPECT_TRUE(bodyReads(*backend, layout, "the blob of part a"));
        EXPECT_TRUE(bodyReads(*backend, layout, "the blob of part b"));
    }
}

/// An undecodable newest seal refuses a rebuild over garbage, whatever the pool prefix: its holds cannot be read.
TEST(CASGCRebuildLostState, UndecodableNewestSealRefusesTheRebuild)
{
    for (const String & pool_prefix : kPoolPrefixes)
    {
        SCOPED_TRACE("pool prefix " + pool_prefix);
        auto backend = std::make_shared<WriteHookBackend>();
        auto store = openPoolAt(backend, pool_prefix);
        const Layout & layout = store->layout();
        publishPart(store, "a", {"the blob of part a"});
        Gc first(store, kFirst);
        ASSERT_TRUE(first.runRegularRound().acquired_lease);
        const GcState sealed = stateOf(*backend, layout);
        overwrite(*backend, layout.foldSealKey(sealed.snap_generation, sealed.snap_attempt), "not a fold seal");
        overwrite(*backend, layout.gcStateKey(), kGarbage);

        Gc rebuilder(store, kRebuilder);
        const Thrown refused = thrownBy([&] { (void)rebuilder.runRebuildRound(/*force*/ false, {}, nullptr, {}); });
        EXPECT_EQ(refused.code, DB::ErrorCodes::CORRUPTED_DATA) << refused.message;
        EXPECT_NE(refused.message.find("UNDECODABLE"), String::npos) << refused.message;
        EXPECT_EQ(bytesAt(*backend, layout.gcStateKey()), kGarbage);
    }
}

/// A key named like a seal of a listed generation but not of the shape GC writes refuses a rebuild over garbage
/// instead of being skipped as debris.
TEST(CASGCRebuildLostState, SealNamedKeyOfAnotherShapeRefusesTheRebuild)
{
    auto backend = std::make_shared<WriteHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPart(store, "a", {"the blob of part a"});
    Gc first(store, kFirst);
    ASSERT_TRUE(first.runRegularRound().acquired_lease);
    const GcState sealed = stateOf(*backend, layout);
    const String odd_key = layout.gcGenPrefix(sealed.snap_generation) + "attempt/0" + std::to_string(sealed.snap_attempt + 1) + "/fold_seal";
    {
        OperationForTest op(*backend);
        ASSERT_TRUE(std::holds_alternative<Committed>((*op).create(odd_key, "a seal of another shape", Retry::standard())));
    }
    overwrite(*backend, layout.gcStateKey(), kGarbage);

    Gc rebuilder(store, kRebuilder);
    const Thrown refused = thrownBy([&] { (void)rebuilder.runRebuildRound(/*force*/ false, {}, nullptr, {}); });
    EXPECT_EQ(refused.code, DB::ErrorCodes::CORRUPTED_DATA) << refused.message;
    EXPECT_NE(refused.message.find(odd_key), String::npos) << refused.message;
    EXPECT_EQ(bytesAt(*backend, layout.gcStateKey()), kGarbage);
}

/// A hold at or below the position of the writer's snapshot is resolved by the rebuild: the snapshot is the owner state
/// after that position, so the rebuilt baseline counts the effect of the held record. The rebuilt row carries no hold,
/// and the next regular round commits with none.
TEST(CASGCRebuildLostState, HoldAtOrBelowTheSnapshotIsResolvedByTheRebuild)
{
    for (const uint64_t below_snapshot : {0, 1})
    {
        SCOPED_TRACE(fmt::format("the hold {} below the snapshot", below_snapshot));
        auto backend = std::make_shared<WriteHookBackend>();
        auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
        const Layout & layout = store->layout();
        const ManifestId a = publishPart(store, "a", {"the blob of part a"});
        const ManifestId b = publishPart(store, "b", {"the blob of part b"});
        std::vector<EdgeRow> owned = edgesOfPart(layout, a, {"the blob of part a"});
        for (const EdgeRow & row : edgesOfPart(layout, b, {"the blob of part b"}))
            owned.push_back(row);
        owned = sortedRows(std::move(owned));
        Gc first(store, kFirst);
        ASSERT_TRUE(first.runRegularRound().acquired_lease);
        ASSERT_TRUE(store->tryPublishSnapshotAndAdvanceCheckpointOnce(kNs));
        const UInt128 life = catalogLifeIdForTest(*backend, layout, kNs);
        const NamespaceLifeId life_id = NamespaceLifeId::fromCatalogEntry(kNs, life);
        const std::optional<RefTxnId> snapshot = decodeRefCkpt(*bytesAt(*backend, layout.refCkptKey(life_id))).checkpoint_snapshot_id;
        ASSERT_TRUE(snapshot.has_value());
        ASSERT_GT(snapshot->ref_sequence, below_snapshot + 1);

        const GcState adopted = stateOf(*backend, layout);
        const RefTxnId held{snapshot->writer_epoch, snapshot->ref_sequence - below_snapshot};
        const RefHold planted{.reason = HoldReason::GapBelowWitness, .offending_position = held, .retry_count = 3,
                              .next_retry_round = 1000000};
        seedFoldCursorForTest(*backend, layout, kNs, RefTxnId{held.writer_epoch, held.ref_sequence - 1}, planted,
                              adopted.snap_generation, adopted.snap_attempt);

        const RebuildReport rep = first.runRebuildRound(/*force*/ true, {}, nullptr, {});
        ASSERT_TRUE(rep.performed) << rep.refusal;
        const auto row_of_adopted = [&]
        {
            const GcState st = stateOf(*backend, layout);
            return decodeFoldSeal(*bytesAt(*backend, layout.foldSealKey(st.snap_generation, st.snap_attempt))).ref_lives.at(life).coverage;
        };
        const RefCoverage rebuilt = row_of_adopted();
        EXPECT_GE(rebuilt.last_folded_ref_id, *snapshot);
        EXPECT_FALSE(rebuilt.hold.has_value());
        EXPECT_EQ(rebuilt.classification, CoverageClass::Folded);
        EXPECT_EQ(adoptedEdgeRows(*backend, layout), owned);

        store->renewWatermarkOnce();
        ASSERT_TRUE(first.runRegularRound().acquired_lease);
        EXPECT_FALSE(row_of_adopted().hold.has_value());
        EXPECT_EQ(adoptedEdgeRows(*backend, layout), owned);
        EXPECT_TRUE(bodyReads(*backend, layout, "the blob of part a"));
        EXPECT_TRUE(bodyReads(*backend, layout, "the blob of part b"));
    }
}

/// A hold for a missing manifest at or below the writer's snapshot is not resolved while the manifest stays unreadable:
/// the part that names it is still committed, so the rebuild refuses and installs nothing, and the held baseline stays.
/// Once the manifest reads again, the rebuild counts the part and clears the hold.
TEST(CASGCRebuildLostState, MissingManifestHoldBelowTheSnapshotRefusesUntilTheManifestReads)
{
    auto backend = std::make_shared<WriteHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const ManifestId a = publishPart(store, "a", {"the blob of part a"});
    Gc first(store, kFirst);
    ASSERT_TRUE(first.runRegularRound().acquired_lease);
    /// The watermark is not renewed, so the round cannot prove the build of `b` retired and holds at its missing manifest.
    const ManifestId b = publishPart(store, "b", {"the blob of part b"});
    const String manifest_bytes = *bytesAt(*backend, layout.manifestKey(b));
    deleteManifestBody(*backend, layout, b);
    ASSERT_TRUE(first.runRegularRound().acquired_lease);

    const UInt128 life = catalogLifeIdForTest(*backend, layout, kNs);
    const auto row_of_adopted = [&]
    {
        const GcState st = stateOf(*backend, layout);
        return decodeFoldSeal(*bytesAt(*backend, layout.foldSealKey(st.snap_generation, st.snap_attempt))).ref_lives.at(life).coverage;
    };
    const RefCoverage held = row_of_adopted();
    ASSERT_TRUE(held.hold.has_value());
    ASSERT_EQ(held.hold->reason, HoldReason::ManifestBodyMissing);
    ASSERT_TRUE(store->tryPublishSnapshotAndAdvanceCheckpointOnce(kNs));
    const std::optional<RefTxnId> snapshot
        = decodeRefCkpt(*bytesAt(*backend, layout.refCkptKey(NamespaceLifeId::fromCatalogEntry(kNs, life)))).checkpoint_snapshot_id;
    ASSERT_TRUE(snapshot.has_value());
    ASSERT_GE(*snapshot, held.hold->offending_position);
    const GcState adopted = stateOf(*backend, layout);

    const RebuildReport refused = first.runRebuildRound(/*force*/ true, {}, nullptr, {});
    EXPECT_FALSE(refused.performed);
    EXPECT_NE(refused.refusal.find("committed ref '" + kNs.string() + "/b' names a missing or invalid part manifest"), String::npos)
        << refused.refusal;
    const GcState after = stateOf(*backend, layout);
    EXPECT_EQ(after.snap_generation, adopted.snap_generation);
    EXPECT_EQ(after.snap_attempt, adopted.snap_attempt);
    EXPECT_EQ(row_of_adopted(), held);

    {
        OperationForTest op(*backend);
        ASSERT_TRUE(std::holds_alternative<Committed>((*op).create(layout.manifestKey(b), manifest_bytes, Retry::standard())));
    }
    const RebuildReport rebuilt = first.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rebuilt.performed) << rebuilt.refusal;
    EXPECT_FALSE(row_of_adopted().hold.has_value());
    std::vector<EdgeRow> owned = edgesOfPart(layout, a, {"the blob of part a"});
    for (const EdgeRow & row : edgesOfPart(layout, b, {"the blob of part b"}))
        owned.push_back(row);
    EXPECT_EQ(adoptedEdgeRows(*backend, layout), sortedRows(std::move(owned)));
}

/// A server of an older revision creates a generation-0 `gc/state` over the absent one while this build recovers it: the
/// recovery's commit meets that object and installs nothing. A `FORCE` rebuild by the holder of that state's lease then
/// installs a baseline that counts every part, above every listed generation. It carries the earlier baseline's hold
/// from the newest fold seal, the one the refused recovery wrote, and regular rounds keep every blob.
TEST(CASGCRebuildLostState, OlderServerBootstrapDuringRecoveryIsRebuiltWithForce)
{
    auto backend = std::make_shared<WriteHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const ManifestId a = publishPart(store, "a", payloadsNamed("a", 4));
    const ManifestId b = publishPart(store, "b", payloadsNamed("b", 4));
    std::vector<EdgeRow> owned = edgesOfPart(layout, a, payloadsNamed("a", 4));
    for (const EdgeRow & row : edgesOfPart(layout, b, payloadsNamed("b", 4)))
        owned.push_back(row);
    owned = sortedRows(std::move(owned));
    Gc first(store, kFirst);
    ASSERT_TRUE(first.runRegularRound().acquired_lease);
    const GcState sealed = stateOf(*backend, layout);
    const UInt128 life = catalogLifeIdForTest(*backend, layout, kNs);
    const auto row_in = [&](uint64_t generation, uint64_t attempt)
    {
        return decodeFoldSeal(*bytesAt(*backend, layout.foldSealKey(generation, attempt))).ref_lives.at(life).coverage;
    };
    const RefTxnId cursor = row_in(sealed.snap_generation, sealed.snap_attempt).last_folded_ref_id;
    const RefHold planted{.reason = HoldReason::GapBelowWitness,
                          .offending_position = RefTxnId{cursor.writer_epoch, cursor.ref_sequence + 1000},
                          .retry_count = 3, .next_retry_round = 1000000};
    seedFoldCursorForTest(*backend, layout, kNs, cursor, planted, sealed.snap_generation, sealed.snap_attempt);
    removeKey(*backend, layout.gcStateKey());

    GcState bootstrap;
    bootstrap.lease = GcLease{kOther, 1};
    bootstrap.gc_shards = store->poolConfig().gc_shards;
    const String top = generationsTop(layout);
    std::atomic<bool> bootstrapped{false};
    backend->before_write = [&](const String & key)
    {
        if (!key.starts_with(top) || bootstrapped.exchange(true))
            return;
        OperationForTest op(*backend);
        ASSERT_TRUE(std::holds_alternative<Committed>((*op).create(layout.gcStateKey(), encodeGcState(bootstrap), Retry::standard())));
    };
    Gc recovering(store, kRebuilder);
    const RebuildReport lost = recovering.runRebuildRound(/*force*/ false, {}, nullptr, {});
    backend->before_write = {};
    ASSERT_TRUE(bootstrapped);
    EXPECT_FALSE(lost.performed);
    EXPECT_NE(lost.refusal.find("competing writer"), String::npos) << lost.refusal;
    const GcState installed = stateOf(*backend, layout);
    EXPECT_EQ(installed.snap_generation, 0u);
    EXPECT_EQ(installed.lease.owner, kOther);
    const uint64_t listed = highestListedGeneration(*backend, layout);

    Gc upgraded(store, kOther);
    const RebuildReport rep = upgraded.runRebuildRound(/*force*/ true, {}, nullptr, {});
    ASSERT_TRUE(rep.performed) << rep.refusal;
    EXPECT_EQ(rep.committed_refs, 2u);
    EXPECT_GT(rep.generation, listed);
    EXPECT_GT(rep.adopted_seal_generation, sealed.snap_generation) << "the holds come from the seal the refused recovery wrote";
    const GcState rebuilt = stateOf(*backend, layout);
    EXPECT_EQ(rebuilt.snap_generation, rep.generation);
    EXPECT_EQ(adoptedEdgeRows(*backend, layout), owned);
    const RefCoverage carried = row_in(rebuilt.snap_generation, rebuilt.snap_attempt);
    EXPECT_EQ(carried.classification, CoverageClass::Clamped);
    EXPECT_EQ(carried.hold, std::optional<RefHold>(planted));

    for (int round = 0; round < 3; ++round)
    {
        store->renewWatermarkOnce();
        ASSERT_TRUE(upgraded.runRegularRound().acquired_lease);
    }
    EXPECT_EQ(stateOf(*backend, layout).snap_generation, rep.generation + 3);
    for (const String & payload : payloadsNamed("a", 4))
        EXPECT_TRUE(bodyReads(*backend, layout, payload)) << payload;
    for (const String & payload : payloadsNamed("b", 4))
        EXPECT_TRUE(bodyReads(*backend, layout, payload)) << payload;
}

/// A `gc/state` of a newer format is never replaced: the rebuild refuses it and leaves its bytes and `gc/gen/` alone.
TEST(CASGCRebuildLostState, NewerStateFormatIsNeverReplaced)
{
    auto backend = std::make_shared<WriteHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPart(store, "a", {"the blob of part a"});
    Gc first(store, kFirst);
    ASSERT_TRUE(first.runRegularRound().acquired_lease);
    GcState newer = stateOf(*backend, layout);
    newer.header_generation = G_BUILD + 1;
    overwrite(*backend, layout.gcStateKey(), encodeGcState(newer));
    const String stored = *bytesAt(*backend, layout.gcStateKey());
    const std::vector<String> generations = keysUnder(*backend, generationsTop(layout));

    for (const bool force : {false, true})
    {
        Gc rebuilder(store, kRebuilder);
        EXPECT_EQ(thrownBy([&] { (void)rebuilder.runRebuildRound(force, {}, nullptr, {}); }).code, DB::ErrorCodes::UNKNOWN_FORMAT_VERSION);
    }
    EXPECT_EQ(bytesAt(*backend, layout.gcStateKey()), stored);
    EXPECT_EQ(keysUnder(*backend, generationsTop(layout)), generations);
}

/// A regular round does not create `gc/state` over GC history. It writes nothing, and one `LIST` request of
/// `gc/gen/` for one key is its only extra request.
TEST(CASGCBootstrap, AbsentStateOnAPoolWithGenerationsRefuses)
{
    auto backend = std::make_shared<WriteHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPart(store, "a", {"the blob of part a"});
    Gc first(store, kFirst);
    ASSERT_TRUE(first.runRegularRound().acquired_lease);
    removeKey(*backend, layout.gcStateKey());
    const std::vector<String> generations = keysUnder(*backend, generationsTop(layout));

    backend->resetCounts();
    backend->clearJournal();
    backend->clearListLimits();
    Gc fresh(store, kOther);
    const Thrown refused = thrownBy([&] { fresh.runRegularRound(); });
    EXPECT_EQ(refused.code, DB::ErrorCodes::CORRUPTED_DATA) << refused.message;
    EXPECT_NE(refused.message.find(kBootstrapRefusal), String::npos) << refused.message;
    EXPECT_EQ(backend->writeTotal(), 0u);
    EXPECT_EQ(backend->listCount(generationsTop(layout)), 1u);
    std::vector<size_t> generation_list_limits;
    for (const auto & [prefix, limit] : backend->listLimits())
        if (prefix == generationsTop(layout))
            generation_list_limits.push_back(limit);
    EXPECT_EQ(generation_list_limits, std::vector<size_t>{1});
    EXPECT_FALSE(bytesAt(*backend, layout.gcStateKey()).has_value());
    EXPECT_EQ(keysUnder(*backend, generationsTop(layout)), generations);
}

/// The check costs one `LIST` page of `gc/gen/` on the round that creates `gc/state`, and none on a round over an
/// existing one.
TEST(CASGCBootstrap, OnlyTheRoundThatCreatesTheStateListsGenerations)
{
    auto backend = std::make_shared<WriteHookBackend>();
    auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    publishPart(store, "a", {"the blob of part a"});
    Gc gc(store, kFirst);
    backend->resetCounts();
    ASSERT_TRUE(gc.runRegularRound().acquired_lease);
    EXPECT_EQ(backend->listCount(generationsTop(layout)), 1u);

    for (int round = 0; round < 2; ++round)
    {
        publishPart(store, "b" + std::to_string(round), {"the blob of part b" + std::to_string(round)});
        backend->resetCounts();
        ASSERT_TRUE(gc.runRegularRound().acquired_lease);
        EXPECT_EQ(backend->listCount(generationsTop(layout)), 0u) << "round " << round;
    }
}

/// A first round creates `gc/state` before it writes under `gc/gen/`, so a first round cut at any of its writes leaves
/// a pool on which the next round is not refused and commits: by a new instance of the same identity, and by another
/// identity, which takes the lease over once it sees it frozen.
TEST(CASGCBootstrap, InterruptedFirstRoundIsNotRefused)
{
    for (const UInt128 next_identity : {kFirst, kOther})
    {
        size_t interruptions = 0;
        for (size_t cut_at = 1;; ++cut_at)
        {
            SCOPED_TRACE(fmt::format("cut at write {}, {} identity", cut_at, next_identity == kFirst ? "the same" : "another"));
            auto backend = std::make_shared<WriteHookBackend>();
            auto store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
            const Layout & layout = store->layout();
            publishPart(store, "a", payloadsNamed("a", 4));

            auto writes = std::make_shared<std::atomic<size_t>>(0);
            backend->before_write = [writes, cut_at](const String &)
            {
                if (++*writes == cut_at)
                    throw std::runtime_error("the first round stops here");
            };
            {
                Gc interrupted(store, kFirst);
                const Thrown thrown = thrownBy([&] { interrupted.runRegularRound(); });
                backend->before_write = {};
                if (writes->load() < cut_at)
                {
                    ASSERT_EQ(thrown.code, 0) << thrown.message;
                    break;
                }
                ++interruptions;
            }

            Gc restarted(store, next_identity);
            const Thrown next = thrownBy([&]
            {
                bool acquired = restarted.runRegularRound().acquired_lease;
                /// Another identity takes a lease it saw frozen across two of its rounds; a round that created no
                /// `gc/state` left no lease, and its first round takes it.
                if (!acquired && next_identity != kFirst)
                    acquired = restarted.runRegularRound().acquired_lease;
                EXPECT_TRUE(acquired);
            });
            ASSERT_EQ(next.code, 0) << next.message;
            EXPECT_EQ(stateOf(*backend, layout).lease.owner, next_identity);
            EXPECT_GE(stateOf(*backend, layout).snap_generation, 1u);
            for (const String & payload : payloadsNamed("a", 4))
                EXPECT_TRUE(bodyReads(*backend, layout, payload)) << payload;
        }
        EXPECT_GE(interruptions, 4u) << "the first round wrote fewer objects than expected";
    }
}
