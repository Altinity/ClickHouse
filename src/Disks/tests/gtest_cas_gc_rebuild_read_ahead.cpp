#include <gtest/gtest.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRefCkptFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasRefCatalog.h>
#include <Disks/tests/cas_killable_query.h>
#include <Disks/tests/cas_sweep_test_support.h>
#include <Disks/tests/cas_test_helpers.h>

#include <Common/Exception.h>
#include <Common/SipHash.h>
#include <Common/ThreadStatus.h>
#include <Common/tests/gtest_global_context.h>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <base/getThreadId.h>
#include <base/scope_guard.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>

namespace DB::ErrorCodes
{
extern const int NETWORK_ERROR;
}

using namespace DB::Cas;
using namespace DB::Cas::tests;

namespace
{

const UInt128 kRebuildGc = hexToU128("00000000000000000000000000000041");
constexpr uint64_t kNowMs = 1'700'000'000'000;
constexpr uint64_t kMonoMs = 5'000'000;

/// Committed `p2`, `p3`, precommit `p4`, and `p1` dropped, so its manifest is unowned like the three never-owned ones.
const RootNamespace kAlpha{"00/alpha@cas@"};
/// Recovers from a checkpoint snapshot base.
const RootNamespace kBeta{"00/beta@cas@"};
/// A generation 3 checkpoint, the one writers publish: no frontier.
const RootNamespace kGamma{"00/gamma@cas@"};
/// A dropped table: the removal record ends its chain and the catalog row is `Removing`.
const RootNamespace kDelta{"00/delta@cas@"};

ManifestRef manifestRefOf(uint64_t build)
{
    return ManifestRef{.writer_epoch = 1, .build_sequence = build, .manifest_ordinal = 1};
}

String manifestKeyOf(const Layout & layout, const RootNamespace & ns, uint64_t build)
{
    return layout.manifestKey(ManifestId{ns, manifestRefOf(build)});
}

void writeManifest(Backend & backend, const Layout & layout, const RootNamespace & ns, uint64_t build,
                   std::initializer_list<uint64_t> blobs)
{
    std::vector<ManifestEntry> entries;
    for (const uint64_t blob : blobs)
        entries.push_back(blobEntryFor(fmt::format("f{}.bin", blob), numberedBlobHash(blob)));
    writeManifestRaw(backend, layout, ns, manifestRefOf(build), entries);
}

void replaceCheckpoint(Backend & backend, const Layout & layout, const RootNamespace & ns, const String & bytes)
{
    OperationForTest op(backend);
    const NamespaceLifeId life = *CasRefCatalog::lifeIfCataloged(*op, layout, ns);
    const auto current = (*op).read(layout.refCkptKey(life), Retry::once());
    ASSERT_TRUE(current.has_value());
    ASSERT_TRUE(std::holds_alternative<Committed>((*op).replace(layout.refCkptKey(life), bytes, current->etag, Retry::once())));
}

/// Four tables with chains of two to five records, owned manifests in both blob shards, unowned manifests, a
/// precommit and a dropped table. Every id is fixed, so two pools built by this function are byte-identical.
void seedFixture(Backend & backend, const Layout & layout)
{
    writeManifest(backend, layout, kAlpha, 11, {1, 2});
    writeManifest(backend, layout, kAlpha, 12, {3, 4});
    writeManifest(backend, layout, kAlpha, 13, {5, 6});
    writeManifest(backend, layout, kAlpha, 14, {7, 8});
    writeManifest(backend, layout, kAlpha, 21, {9});
    writeManifest(backend, layout, kAlpha, 22, {10});
    writeManifest(backend, layout, kAlpha, 23, {11});
    publishCommittedTransition(backend, layout, kAlpha, "p1", std::nullopt, manifestRefOf(11));
    publishCommittedTransition(backend, layout, kAlpha, "p2", std::nullopt, manifestRefOf(12));
    publishCommittedTransition(backend, layout, kAlpha, "p3", std::nullopt, manifestRefOf(13));
    dropRefTransition(backend, layout, kAlpha, "p1", manifestRefOf(11));
    addPrecommitTransition(backend, layout, kAlpha, DB::UInt128(0x14), "p4", std::nullopt, manifestRefOf(14));

    writeManifest(backend, layout, kBeta, 31, {12, 13});
    writeManifest(backend, layout, kBeta, 32, {14});
    writeManifest(backend, layout, kBeta, 33, {15, 16});
    publishCommittedTransition(backend, layout, kBeta, "b1", std::nullopt, manifestRefOf(31));
    const uint64_t base = publishCommittedTransition(backend, layout, kBeta, "b2", std::nullopt, manifestRefOf(32));
    const RefTxnId base_id{1, base};
    writeRefSnapshotRaw(backend, layout,
        minimalLiveSnapshot(kBeta.string(), base_id, {committedRow("b1", manifestRefOf(31)), committedRow("b2", manifestRefOf(32))}));
    replaceCheckpoint(backend, layout, kBeta, encodeRefCkptAtGeneration(RefCkpt{
        .life_epoch = 1, .committed_through = base_id, .checkpoint_snapshot_id = base_id, .last_epoch_seal = std::nullopt}, 1));
    publishCommittedTransition(backend, layout, kBeta, "b3", std::nullopt, manifestRefOf(33));

    writeManifest(backend, layout, kGamma, 41, {17});
    writeManifest(backend, layout, kGamma, 42, {18, 19});
    writeManifest(backend, layout, kGamma, 43, {20});
    publishCommittedTransition(backend, layout, kGamma, "g1", std::nullopt, manifestRefOf(41));
    publishCommittedTransition(backend, layout, kGamma, "g2", std::nullopt, manifestRefOf(42));
    publishCommittedTransition(backend, layout, kGamma, "g3", std::nullopt, manifestRefOf(43));
    replaceCheckpoint(backend, layout, kGamma, encodeRefCkptAtGeneration(RefCkpt{
        .life_epoch = 1, .committed_through = std::nullopt, .checkpoint_snapshot_id = std::nullopt, .last_epoch_seal = std::nullopt}, 3));

    writeManifest(backend, layout, kDelta, 51, {21});
    publishCommittedTransition(backend, layout, kDelta, "d1", std::nullopt, manifestRefOf(51));
    RefOp remove_namespace;
    remove_namespace.kind = RefOpKind::RemoveNamespace;
    const uint64_t removal = appendRefLogSeed(backend, layout, kDelta,
        {ownerTransitionOp(RefOwnerBinding{RefOwnerKind::Committed, "d1", manifestRefOf(51)}, std::nullopt), remove_namespace});
    publishRecoverableCkptForSemanticWrapper(backend, layout, kDelta, RefTxnId{1, removal});
    OperationForTest op(backend);
    CasRefCatalog::casUpdate(*op, layout, [](const RefCatalog & current)
    {
        RefCatalog next = current;
        for (CatalogEntry & entry : next.entries)
            if (entry.ns == kDelta)
            {
                entry.state = NsState::Removing;
                entry.removal_started_round = 1;
            }
        return next;
    });
}

template <typename BackendT>
PoolPtr openFixturePool(const std::shared_ptr<BackendT> & backend, uint64_t concurrency)
{
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_shards = 2,
                                                .gc_io_concurrency = concurrency});
    seedFixture(*backend, store->layout());
    return store;
}

String verbName(const JournalEntry & entry)
{
    switch (entry.verb)
    {
        case JournalVerb::Read: return "GET";
        case JournalVerb::Head: return "HEAD";
        case JournalVerb::List: return "LIST";
        case JournalVerb::Write: return "PUT-" + entry.detail;
        case JournalVerb::Remove: return "DELETE";
        case JournalVerb::RemoveMany: return "DELETE-MANY";
        case JournalVerb::Publish: return "PUBLISH";
        case JournalVerb::Stream: return "STREAM";
        case JournalVerb::Mark: return "MARK";
    }
    return "?";
}

String reportFields(const RebuildReport & report)
{
    return fmt::format(
        "performed={} round={} generation={} namespaces={} gc_shards={} committed_refs={} live_precommits={} "
        "unowned_alive_manifests={} edges={} virgin_by_enumeration={} adopted_seal_generation={} refusal='{}'",
        report.performed, report.round, report.generation, report.namespaces, report.gc_shards, report.committed_refs,
        report.live_precommits, report.unowned_alive_manifests, report.edges, report.virgin_by_enumeration,
        report.adopted_seal_generation, report.refusal);
}

/// What one rebuild left behind: its report or exception, the final bytes of every key it wrote, and its requests.
struct RebuildRun
{
    String outcome;
    std::map<String, String> written;
    std::vector<String> requests;
};

String outcomeOf(const std::function<RebuildReport()> & rebuild)
{
    try
    {
        return reportFields(rebuild());
    }
    catch (...)
    {
        return fmt::format("code={} message='{}'", DB::getCurrentExceptionCode(), DB::getCurrentExceptionMessage(/*with_stacktrace*/ false, false, true, /*with_version*/ false));
    }
}

template <typename BackendT>
RebuildRun runRebuild(const std::shared_ptr<BackendT> & backend, const PoolPtr & store)
{
    backend->clearJournal();
    RebuildRun run;
    run.outcome = outcomeOf([&]
    {
        Gc gc(store, kRebuildGc, [] { return kNowMs; }, [] { return kMonoMs; });
        return gc.rebuildBaseline(/*force*/ false);
    });

    std::set<String> written_keys;
    for (const JournalEntry & entry : backend->journal())
    {
        for (const String & key : entry.keys)
            run.requests.push_back(verbName(entry) + " " + key);
        if (entry.verb == JournalVerb::Write)
            written_keys.insert(entry.keys.begin(), entry.keys.end());
    }
    std::sort(run.requests.begin(), run.requests.end());
    OperationForTest op(*backend);
    for (const String & key : written_keys)
    {
        const auto got = (*op).read(key, Retry::standard());
        run.written[key] = got ? getHexUIntLowercase(sipHash128(got->bytes.data(), got->bytes.size())) : "absent";
    }
    return run;
}

/// Runs a callback once, on the thread that sends it, before the first `GET` of its key is served. A callback that
/// throws fails that `GET`.
class KeyFaultBackend : public CountingBackend
{
public:
    void arm(const String & key, std::function<void()> callback)
    {
        std::lock_guard lock(mutex);
        hooks[key] = std::move(callback);
    }

    std::optional<DB::Cas::Backend::Raw> read(const String & key, DB::Cas::TransportAccess & access) override
    {
        std::function<void()> fire;
        {
            std::lock_guard lock(mutex);
            if (const auto it = hooks.find(key); it != hooks.end())
            {
                fire = std::move(it->second);
                hooks.erase(it);
            }
        }
        if (fire)
            fire();
        return CountingBackend::read(key, access);
    }

private:
    std::mutex mutex;
    std::map<String, std::function<void()>> hooks;
};

enum class Fault : uint8_t
{
    Absent,
    Undecodable,
    StoreError,
    /// The query is killed while the read fails, so its retry is vetoed and the read ends with that failure.
    KilledQuery,
};

String faultName(Fault fault)
{
    switch (fault)
    {
        case Fault::Absent: return "absent";
        case Fault::Undecodable: return "undecodable";
        case Fault::StoreError: return "store error";
        case Fault::KilledQuery: return "killed query";
    }
    return "?";
}

void injectStoreError(KeyFaultBackend & backend, const String & key)
{
    backend.arm(key, [key] { throw std::runtime_error("injected store error at " + key); });
}

/// Rebuilds the fixture pool with `fault` on the manifest `faulty` and a store error on the manifest `later`, which
/// a sequential rebuild reads after `faulty` if it reads it at all.
String rebuildWithFault(uint64_t concurrency, Fault fault, const String & faulty, const String & later)
{
    auto backend = std::make_shared<KeyFaultBackend>();
    const PoolPtr store = openFixturePool(backend, concurrency);
    switch (fault)
    {
        case Fault::Absent:
            deleteManifestBody(*backend, store->layout(), *store->layout().parseManifestKey(faulty));
            break;
        case Fault::Undecodable:
        {
            OperationForTest op(*backend);
            const auto current = (*op).read(faulty, Retry::once());
            EXPECT_TRUE(current.has_value()) << faulty;
            EXPECT_TRUE(std::holds_alternative<Committed>((*op).replace(faulty, "not a manifest", current->etag, Retry::once())));
            break;
        }
        case Fault::StoreError:
            injectStoreError(*backend, faulty);
            break;
        case Fault::KilledQuery:
            break;
    }
    injectStoreError(*backend, later);

    const auto rebuild = [&]
    {
        Gc gc(store, kRebuildGc, [] { return kNowMs; }, [] { return kMonoMs; });
        return gc.rebuildBaseline(/*force*/ false);
    };
    if (fault != Fault::KilledQuery)
        return outcomeOf(rebuild);

    String outcome;
    std::thread query_thread([&]
    {
        DB::ThreadStatus thread_status;
        CasKillableQuery query(getContext().context);
        backend->arm(faulty, [&query]
        {
            query.kill();
            throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "injected read failure under a killed query");
        });
        outcome = outcomeOf(rebuild);
    });
    query_thread.join();
    return outcome;
}

/// Releases a `GET` of a watched key only once two of them are inside the backend together, or after a bounded wait,
/// so a sequential reader is slowed down but never stuck.
class OverlapWitnessBackend : public CountingBackend
{
public:
    explicit OverlapWitnessBackend(std::function<bool(const String &)> watched_) : watched(std::move(watched_)) {}

    size_t peakInFlight() const
    {
        std::lock_guard lock(mutex);
        return peak;
    }

    std::optional<DB::Cas::Backend::Raw> read(const String & key, DB::Cas::TransportAccess & access) override
    {
        if (!watched(key))
            return CountingBackend::read(key, access);
        {
            std::unique_lock lock(mutex);
            ++in_flight;
            peak = std::max(peak, in_flight);
            if (in_flight >= 2)
                gate.notify_all();
            else
                gate.wait_for(lock, std::chrono::milliseconds(250), [&] { return peak >= 2; });
        }
        std::optional<DB::Cas::Backend::Raw> raw = CountingBackend::read(key, access);
        std::lock_guard lock(mutex);
        --in_flight;
        return raw;
    }

private:
    const std::function<bool(const String &)> watched;
    mutable std::mutex mutex;
    std::condition_variable gate;
    size_t in_flight = 0;
    size_t peak = 0;
};

/// Holds the `GET`s of `GetHookBackend`, counts the ones inside the backend, and fails the `GET` of one key after it
/// is served.
class HeldFaultBackend : public GetHookBackend
{
public:
    void failAfterServing(const String & key)
    {
        std::lock_guard lock(mutex);
        failing = key;
    }

    size_t inFlight() const { return in_flight.load(); }

    std::optional<DB::Cas::Backend::Raw> read(const String & key, DB::Cas::TransportAccess & access) override
    {
        ++in_flight;
        SCOPE_EXIT({ --in_flight; });
        std::optional<DB::Cas::Backend::Raw> got = GetHookBackend::read(key, access);
        {
            std::lock_guard lock(mutex);
            if (key != failing)
                return got;
        }
        throw std::runtime_error("injected store error at " + key);
    }

private:
    std::mutex mutex;
    String failing;
    std::atomic<size_t> in_flight{0};
};

void corruptManifest(Backend & backend, const String & key)
{
    OperationForTest op(backend);
    const auto current = (*op).read(key, Retry::once());
    ASSERT_TRUE(current.has_value()) << key;
    ASSERT_TRUE(std::holds_alternative<Committed>((*op).replace(key, "not a manifest", current->etag, Retry::once())));
}

bool threadSleeps(uint64_t tid)
{
    std::ifstream stat(fmt::format("/proc/self/task/{}/stat", tid));
    std::string line;
    if (!std::getline(stat, line))
        return false;
    const size_t name_end = line.rfind(')');
    return name_end != std::string::npos && name_end + 2 < line.size() && line[name_end + 2] == 'S';
}

/// The literal a golden below is compared with, printed so a deliberate format change can replace it.
String asLiteral(const std::vector<String> & lines)
{
    String out;
    for (const String & line : lines)
        out += fmt::format("        \"{}\",\n", line);
    return out;
}

String asLiteral(const std::map<String, String> & written)
{
    String out;
    for (const auto & [key, hash] : written)
        out += fmt::format("        {{\"{}\", \"{}\"}},\n", key, hash);
    return out;
}

}

/// The rebuild of the fixture pool, pinned: the bytes of every object it writes, its report and the multiset of its
/// requests. Read-ahead changes when requests are sent, never which ones or what is written.
TEST(CASGCRebuildReadAhead, PinnedObjectsReportAndRequests)
{
    const std::map<String, String> golden_written = {
        {"p/gc/gen/1/attempt/1/blob_target/0/0", "1cec8aa746412b4656ea64a00443dedc"},
        {"p/gc/gen/1/attempt/1/blob_target/1/0", "37b9353c69740241b1971bfff6595c8c"},
        {"p/gc/gen/1/attempt/1/fold_seal", "3c60f52d6e3e57ac814bb96c5af9a963"},
        {"p/gc/state", "2d52ac61e8e54942b27519b1252bf471"},
    };
    const String golden_report
        = "performed=true round=1 generation=1 namespaces=4 gc_shards=2 committed_refs=8 live_precommits=1 unowned_alive_manifests=5 edges=21 virgin_by_enumeration=true adopted_seal_generation=0 refusal=''";
    const std::vector<String> golden_requests = {
        "GET p/cas/manifests/00/alpha@cas@/0000000000000001-000000000000000b/000001.zst",
        "GET p/cas/manifests/00/alpha@cas@/0000000000000001-000000000000000c/000001.zst",
        "GET p/cas/manifests/00/alpha@cas@/0000000000000001-000000000000000d/000001.zst",
        "GET p/cas/manifests/00/alpha@cas@/0000000000000001-000000000000000e/000001.zst",
        "GET p/cas/manifests/00/alpha@cas@/0000000000000001-0000000000000015/000001.zst",
        "GET p/cas/manifests/00/alpha@cas@/0000000000000001-0000000000000016/000001.zst",
        "GET p/cas/manifests/00/alpha@cas@/0000000000000001-0000000000000017/000001.zst",
        "GET p/cas/manifests/00/beta@cas@/0000000000000001-000000000000001f/000001.zst",
        "GET p/cas/manifests/00/beta@cas@/0000000000000001-0000000000000020/000001.zst",
        "GET p/cas/manifests/00/beta@cas@/0000000000000001-0000000000000021/000001.zst",
        "GET p/cas/manifests/00/delta@cas@/0000000000000001-0000000000000033/000001.zst",
        "GET p/cas/manifests/00/gamma@cas@/0000000000000001-0000000000000029/000001.zst",
        "GET p/cas/manifests/00/gamma@cas@/0000000000000001-000000000000002a/000001.zst",
        "GET p/cas/manifests/00/gamma@cas@/0000000000000001-000000000000002b/000001.zst",
        "GET p/cas/ns/state/58c09b46d75ca5746a29a5c0ee8bcae5/_ckpt",
        "GET p/cas/ns/state/58c09b46d75ca5746a29a5c0ee8bcae5/_ckpt",
        "GET p/cas/ns/state/7cc956a60032605cd4e942f85fe2de83/_ckpt",
        "GET p/cas/ns/state/7cc956a60032605cd4e942f85fe2de83/_ckpt",
        "GET p/cas/ns/state/99990c2f4a82e9aa53acfb58d69cd73a/_ckpt",
        "GET p/cas/ns/state/99990c2f4a82e9aa53acfb58d69cd73a/_ckpt",
        "GET p/cas/ns/state/ed15662705ab7d68c3baf2b7bb8a0899/_ckpt",
        "GET p/cas/ns/state/ed15662705ab7d68c3baf2b7bb8a0899/_ckpt",
        "GET p/cas/ns/stream/58c09b46d75ca5746a29a5c0ee8bcae5/_log/0000000000000001-0000000000000001.zst",
        "GET p/cas/ns/stream/58c09b46d75ca5746a29a5c0ee8bcae5/_log/0000000000000001-0000000000000002.zst",
        "GET p/cas/ns/stream/58c09b46d75ca5746a29a5c0ee8bcae5/_log/0000000000000001-0000000000000003.zst",
        "GET p/cas/ns/stream/58c09b46d75ca5746a29a5c0ee8bcae5/_log/0000000000000001-0000000000000004.zst",
        "GET p/cas/ns/stream/58c09b46d75ca5746a29a5c0ee8bcae5/_log/0000000000000001-0000000000000005.zst",
        "GET p/cas/ns/stream/58c09b46d75ca5746a29a5c0ee8bcae5/_log/0000000000000001-0000000000000006.zst",
        "GET p/cas/ns/stream/7cc956a60032605cd4e942f85fe2de83/_log/0000000000000001-0000000000000001.zst",
        "GET p/cas/ns/stream/7cc956a60032605cd4e942f85fe2de83/_log/0000000000000001-0000000000000002.zst",
        "GET p/cas/ns/stream/7cc956a60032605cd4e942f85fe2de83/_log/0000000000000001-0000000000000003.zst",
        "GET p/cas/ns/stream/7cc956a60032605cd4e942f85fe2de83/_log/0000000000000001-0000000000000004.zst",
        "GET p/cas/ns/stream/99990c2f4a82e9aa53acfb58d69cd73a/_log/0000000000000001-0000000000000002.zst",
        "GET p/cas/ns/stream/99990c2f4a82e9aa53acfb58d69cd73a/_log/0000000000000001-0000000000000003.zst",
        "GET p/cas/ns/stream/99990c2f4a82e9aa53acfb58d69cd73a/_log/0000000000000001-0000000000000004.zst",
        "GET p/cas/ns/stream/99990c2f4a82e9aa53acfb58d69cd73a/_snap/0000000000000001-0000000000000002.zst",
        "GET p/cas/ns/stream/ed15662705ab7d68c3baf2b7bb8a0899/_log/0000000000000001-0000000000000001.zst",
        "GET p/cas/ns/stream/ed15662705ab7d68c3baf2b7bb8a0899/_log/0000000000000001-0000000000000002.zst",
        "GET p/cas/ref_catalog",
        "GET p/gc/server-roots/00/mount",
        "GET p/gc/server-roots/00/mount",
        "GET p/gc/server-roots/00/mount",
        "GET p/gc/server-roots/00/mount",
        "GET p/gc/server-roots/00/mount",
        "GET p/gc/server-roots/test/mount",
        "GET p/gc/state",
        "GET p/gc/state",
        "LIST p/cas/manifests/00/alpha@cas@/",
        "LIST p/cas/manifests/00/beta@cas@/",
        "LIST p/cas/manifests/00/delta@cas@/",
        "LIST p/cas/manifests/00/gamma@cas@/",
        "LIST p/cas/ns/stream/",
        "LIST p/gc/gen/",
        "LIST p/gc/gen/",
        "LIST p/gc/gen/1/",
        "LIST p/gc/gen/1/",
        "LIST p/gc/gen/2/",
        "LIST p/gc/server-roots/",
        "PUT-create p/gc/gen/1/attempt/1/blob_target/0/0",
        "PUT-create p/gc/gen/1/attempt/1/blob_target/1/0",
        "PUT-create p/gc/gen/1/attempt/1/fold_seal",
        "PUT-create p/gc/state",
        "PUT-replace p/gc/state",
    };

    for (const uint64_t concurrency : {1, 8})
    {
        SCOPED_TRACE(concurrency);
        auto backend = std::make_shared<CountingBackend>();
        const PoolPtr store = openFixturePool(backend, concurrency);
        const RebuildRun run = runRebuild(backend, store);
        EXPECT_EQ(run.outcome, golden_report);
        EXPECT_EQ(run.written, golden_written) << asLiteral(run.written);
        EXPECT_EQ(run.requests, golden_requests) << asLiteral(run.requests);
    }
}

/// A fault on a manifest read in the middle of a site, with a store error on a read the sequential rebuild would
/// issue after it, ends the rebuild exactly as the sequential rebuild ends it: the refusal or exception of the first
/// fault in read order, never one of a read sent ahead. The outcomes were recorded with the sequential rebuild.
TEST(CASGCRebuildReadAhead, AFaultedReadEndsTheRebuildAsInReadOrder)
{
    const PoolPtr layout_pool = Pool::open(std::make_shared<InMemoryBackend>(), PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    const Layout & layout = layout_pool->layout();
    struct Site
    {
        String name;
        String faulty;
        String later;
    };
    const std::vector<Site> sites = {
        {"committed", manifestKeyOf(layout, kAlpha, 13), manifestKeyOf(layout, kAlpha, 14)},
        {"precommit", manifestKeyOf(layout, kAlpha, 14), manifestKeyOf(layout, kAlpha, 21)},
        {"unowned", manifestKeyOf(layout, kAlpha, 22), manifestKeyOf(layout, kAlpha, 23)},
    };
    const std::map<String, String> golden = {
        {"committed absent", R"(performed=false round=0 generation=0 namespaces=0 gc_shards=2 committed_refs=1 live_precommits=0 unowned_alive_manifests=0 edges=0 virgin_by_enumeration=true adopted_seal_generation=0 refusal='committed ref '00/alpha@cas@/p3' names a missing or invalid part manifest — that is DATA LOSS the rebuild must not bless; run fsck forensics first')"},
        {"committed killed query", R"(code=210 message='Code: 210. DB::Exception: injected read failure under a killed query. (NETWORK_ERROR)')"},
        {"committed store error", R"(code=1001 message='std::exception. Code: 1001, type: std::runtime_error, e.what() = injected store error at p/cas/manifests/00/alpha@cas@/0000000000000001-000000000000000d/000001.zst')"},
        {"committed undecodable", R"(code=246 message='Code: 246. DB::Exception: CAS cas_part_manifest: truncated object (line without terminator). (CORRUPTED_DATA)')"},
        {"precommit absent", R"(performed=false round=0 generation=0 namespaces=0 gc_shards=2 committed_refs=2 live_precommits=0 unowned_alive_manifests=0 edges=0 virgin_by_enumeration=true adopted_seal_generation=0 refusal='live precommit '00/alpha@cas@/p4' names part manifest p/cas/manifests/00/alpha@cas@/0000000000000001-000000000000000e/000001.zst, which cannot be read, so the blobs it references cannot be counted. Its writer is still uploading the manifest or stopped before it did; retry after the writer finishes, or after its server mounts the table again and its stale-precommit sweep removes the precommit')"},
        {"precommit killed query", R"(code=210 message='Code: 210. DB::Exception: injected read failure under a killed query. (NETWORK_ERROR)')"},
        {"precommit store error", R"(code=1001 message='std::exception. Code: 1001, type: std::runtime_error, e.what() = injected store error at p/cas/manifests/00/alpha@cas@/0000000000000001-000000000000000e/000001.zst')"},
        {"precommit undecodable", R"(code=246 message='Code: 246. DB::Exception: CAS cas_part_manifest: truncated object (line without terminator). (CORRUPTED_DATA)')"},
        {"unowned absent", R"(code=1001 message='std::exception. Code: 1001, type: std::runtime_error, e.what() = injected store error at p/cas/manifests/00/alpha@cas@/0000000000000001-0000000000000017/000001.zst')"},
        {"unowned killed query", R"(code=210 message='Code: 210. DB::Exception: injected read failure under a killed query. (NETWORK_ERROR)')"},
        {"unowned store error", R"(code=1001 message='std::exception. Code: 1001, type: std::runtime_error, e.what() = injected store error at p/cas/manifests/00/alpha@cas@/0000000000000001-0000000000000016/000001.zst')"},
        {"unowned undecodable", R"(code=246 message='Code: 246. DB::Exception: CAS cas_part_manifest: truncated object (line without terminator). (CORRUPTED_DATA)')"},
    };

    std::map<String, String> recorded;
    for (const Site & site : sites)
        for (const Fault fault : {Fault::Absent, Fault::Undecodable, Fault::StoreError, Fault::KilledQuery})
        {
            const String name = site.name + " " + faultName(fault);
            SCOPED_TRACE(name);
            const String sequential = rebuildWithFault(1, fault, site.faulty, site.later);
            const String read_ahead = rebuildWithFault(8, fault, site.faulty, site.later);
            EXPECT_EQ(read_ahead, sequential);
            recorded[name] = sequential;
        }
    String literal;
    for (const auto & [name, outcome] : recorded)
        literal += fmt::format("        {{\"{}\", R\"({})\"}},\n", name, outcome);
    EXPECT_EQ(recorded, golden) << literal;
}

/// The owned manifests of one table, and the unowned manifests of one listing page, are read concurrently.
TEST(CASGCRebuildReadAhead, ManifestReadsOverlap)
{
    const PoolPtr layout_pool = Pool::open(std::make_shared<InMemoryBackend>(), PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    const Layout & layout = layout_pool->layout();
    const std::set<String> owned = {manifestKeyOf(layout, kGamma, 41), manifestKeyOf(layout, kGamma, 42),
                                    manifestKeyOf(layout, kGamma, 43)};
    const std::set<String> unowned = {manifestKeyOf(layout, kAlpha, 21), manifestKeyOf(layout, kAlpha, 22),
                                      manifestKeyOf(layout, kAlpha, 23)};
    for (const auto * watched : {&owned, &unowned})
    {
        SCOPED_TRACE(watched == &owned ? "owned" : "unowned");
        auto backend = std::make_shared<OverlapWitnessBackend>([watched](const String & key) { return watched->contains(key); });
        const PoolPtr store = openFixturePool(backend, /*concurrency*/ 8);
        const RebuildRun run = runRebuild(backend, store);
        EXPECT_NE(run.outcome.find("performed=true"), String::npos) << run.outcome;
        EXPECT_GT(backend->peakInFlight(), 1u) << "no two of these manifest reads were ever in the backend together";
    }
}

/// The outcome follows read order, not completion order: the read after the faulty one fails first and is dropped.
TEST(CASGCRebuildReadAhead, AFaultCompletedEarlierOnALaterReadIsDropped)
{
    auto backend = std::make_shared<HeldFaultBackend>();
    const PoolPtr store = openFixturePool(backend, /*concurrency*/ 8);
    const Layout & layout = store->layout();
    const String faulty = manifestKeyOf(layout, kAlpha, 13);
    const String later = manifestKeyOf(layout, kAlpha, 14);
    corruptManifest(*backend, faulty);
    backend->failAfterServing(later);
    backend->holdGet([faulty](const String & key) { return key == faulty; });
    backend->watchGet([later](const String & key) { return key == later; });

    String outcome;
    std::thread rebuild([&] { outcome = runRebuild(backend, store).outcome; });
    SCOPE_EXIT({
        backend->releaseHeldGet();
        if (rebuild.joinable())
            rebuild.join();
    });
    backend->waitForWatchedGet();
    backend->releaseHeldGet();
    rebuild.join();
    EXPECT_EQ(outcome, "code=246 message='Code: 246. DB::Exception: CAS cas_part_manifest: truncated object (line without terminator). (CORRUPTED_DATA)'");
}

/// A rebuild that throws while a read sent ahead is still in the backend returns only after that read ends.
TEST(CASGCRebuildReadAhead, AThrowWaitsForTheReadsSentAhead)
{
    auto backend = std::make_shared<HeldFaultBackend>();
    const PoolPtr store = openFixturePool(backend, /*concurrency*/ 8);
    const Layout & layout = store->layout();
    const String faulty = manifestKeyOf(layout, kAlpha, 13);
    const String later = manifestKeyOf(layout, kAlpha, 14);
    corruptManifest(*backend, faulty);
    backend->holdGet([later](const String & key) { return key == later; });

    std::atomic<uint64_t> rebuild_tid{0};
    std::atomic<bool> returned{false};
    String outcome;
    size_t in_flight_at_return = 0;
    std::thread rebuild([&]
    {
        rebuild_tid = getThreadId();
        outcome = outcomeOf([&]
        {
            Gc gc(store, kRebuildGc, [] { return kNowMs; }, [] { return kMonoMs; });
            return gc.rebuildBaseline(/*force*/ false);
        });
        in_flight_at_return = backend->inFlight();
        returned = true;
    });
    SCOPE_EXIT({
        backend->releaseHeldGet();
        if (rebuild.joinable())
            rebuild.join();
    });
    backend->waitForHeldGet();
    /// The rebuild thread either returns, which is the defect, or sleeps: waiting for the held read, or for a
    /// result it has not taken yet.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline && !returned && !threadSleeps(rebuild_tid))
        std::this_thread::yield();
    EXPECT_FALSE(returned.load()) << "the rebuild returned while a read it sent was held";
    backend->releaseHeldGet();
    rebuild.join();
    EXPECT_EQ(outcome, "code=246 message='Code: 246. DB::Exception: CAS cas_part_manifest: truncated object (line without terminator). (CORRUPTED_DATA)'");
    EXPECT_EQ(in_flight_at_return, 0u);
}

/// Choosing an unowned manifest reads the mount lease of its server root. A store error on that read ends the
/// rebuild after the bodies listed before it are folded, so an undecodable body listed earlier still wins. The
/// outcomes were recorded with the sequential rebuild.
TEST(CASGCRebuildReadAhead, AFaultWhileChoosingAnUnownedManifestKeepsReadOrder)
{
    const auto rebuild = [](uint64_t concurrency, bool corrupt_earlier_body)
    {
        auto backend = std::make_shared<SweepReadHookBackend>();
        const PoolPtr store = openFixturePool(backend, concurrency);
        const Layout & layout = store->layout();
        if (corrupt_earlier_body)
            corruptManifest(*backend, manifestKeyOf(layout, kAlpha, 22));
        /// The fourth read of the lease is the choice of the last unowned manifest of `kAlpha`.
        const String lease_key = layout.mountKey("00");
        backend->arm(lease_key, 4, [lease_key] { throw std::runtime_error("injected store error at " + lease_key); });
        String outcome = runRebuild(backend, store).outcome;
        if (!corrupt_earlier_body)
            EXPECT_TRUE(backend->didFire());
        return outcome;
    };
    const std::map<bool, String> golden = {
        {false, R"(code=1001 message='std::exception. Code: 1001, type: std::runtime_error, e.what() = injected store error at p/gc/server-roots/00/mount')"},
        {true, R"(code=246 message='Code: 246. DB::Exception: CAS cas_part_manifest: truncated object (line without terminator). (CORRUPTED_DATA)')"},
    };
    std::map<bool, String> recorded;
    for (const bool corrupt_earlier_body : {false, true})
    {
        SCOPED_TRACE(corrupt_earlier_body);
        const String sequential = rebuild(1, corrupt_earlier_body);
        EXPECT_EQ(rebuild(8, corrupt_earlier_body), sequential);
        recorded[corrupt_earlier_body] = sequential;
    }
    String literal;
    for (const auto & [corrupt, outcome] : recorded)
        literal += fmt::format("        {{{}, R\"({})\"}},\n", corrupt, outcome);
    EXPECT_EQ(recorded, golden) << literal;
}
