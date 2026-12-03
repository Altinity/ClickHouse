#include <gtest/gtest.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasServerRootFormats.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasOrphanManifestSweep.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/tests/cas_test_helpers.h>
#include "cas_sweep_test_support.h"
#include <Common/ThreadPool.h>
#include <Common/CurrentMetrics.h>
#include <Common/ProfileEvents.h>

#include <limits>

namespace CurrentMetrics
{
    extern const Metric LocalThread;
    extern const Metric LocalThreadActive;
    extern const Metric LocalThreadScheduled;
}

namespace ProfileEvents
{
    extern const Event CASGCReadAheadWasted;
    extern const Event CASGCReadAheadHit;
}

/// The orphan-manifest sweep's request shape per page. The floor a namespace's builds are judged
/// against is one mount body per server root, so a page reads it once per namespace, not once per
/// listed build; the tests below count the mount-key reads and pin the pure eligibility predicate.

using namespace DB::Cas;
using namespace DB::Cas::tests;

namespace
{

/// A three-segment namespace, the shape a real table gets (`<root>/store/<3hex>/<uuid>@cas@`), so the
/// floor lookup has three `/`-prefixes to try and two of them miss.
const RootNamespace kNs{"test/store/465/aa@cas@"};

ManifestRef build(uint64_t seq)
{
    return ManifestRef{.writer_epoch = 1, .build_sequence = seq, .manifest_ordinal = 1};
}

struct PageFixture
{
    std::shared_ptr<CountingBackend> backend = std::make_shared<CountingBackend>();
    PoolPtr store;
    uint64_t manifests = 0;

    explicit PageFixture(uint64_t manifests_, uint64_t min_active_build_sequence)
        : manifests(manifests_)
    {
        PoolConfig config;
        config.pool_prefix = "p";
        config.server_root_id = "test";
        config.manifest_sweep_list_budget_keys = 1000;
        config.manifest_sweep_delete_budget_keys = 100;
        config.gc_fold_max_defer_rounds = 0;
        store = Pool::open(backend, config);
        const Layout & layout = store->layout();
        casAdmitEntry(*backend, layout, kNs);
        /// One committed birth log at {1,1} and a checkpoint naming it. The namespace has no fold coverage,
        /// so the premise retains every eligible key before a protection view is built.
        /// The live ref's own manifest occupies build_sequence == manifests (it is itself one of the
        /// `manifests` listed objects, always active); the loop below fills the debris below it.
        publishAt(*backend, layout, kNs, RefTxnId{1, 1}, "live", /*build_sequence=*/manifests,
                  DB::UInt128(0x7001), /*birth=*/true);
        writeRecoverableCkptForRawFixture(*backend, layout, kNs, RefCkpt{
            .life_epoch = 1,
            .committed_through = RefTxnId{1, 1},
            .checkpoint_snapshot_id = std::nullopt,
            .last_epoch_seal = std::nullopt,
        });
        for (uint64_t seq = 1; seq < manifests; ++seq)
            writeManifestRaw(*backend, layout, kNs, build(seq), {blobEntryFor("a", DB::UInt128(0x100 + seq))});
        setWatermarkMinActive(*backend, layout, "test", /*writer_epoch=*/1, min_active_build_sequence);
        backend->resetCounts();
    }

    ManifestSweepResult page()
    {
        return planManifestCursorPage(*store, "", /*list_budget=*/1000, /*nomination_budget=*/100,
                                      /*catalog_recovery_authoritative=*/true, nullptr);
    }
};

struct RowlessPageFixture
{
    std::shared_ptr<SweepReadHookBackend> backend = std::make_shared<SweepReadHookBackend>();
    PoolPtr store = openPoolForTest(backend);

    RowlessPageFixture()
    {
        setWatermarkMinActive(*backend, store->layout(), "test", 1, 100);
    }

    String add(uint64_t sequence, const RootNamespace & ns = kNs, uint64_t epoch = 1)
    {
        const ManifestRef ref{.writer_epoch = epoch, .build_sequence = sequence, .manifest_ordinal = 1};
        const ManifestId id = writeManifestRaw(*backend, store->layout(), ns, ref, {blobEntryFor("f", DB::UInt128(sequence))});
        return store->layout().manifestKey(id);
    }

    void replaceCatalogOnSecondRead(String bytes)
    {
        OperationForTest op(*backend);
        const auto before = CasRefCatalog::read(*op, store->layout());
        ASSERT_TRUE(before.etag);
        backend->arm(store->layout().refCatalogKey(), 2, [this, catalog_bytes = std::move(bytes), token = *before.etag]
        {
            OperationForTest replacement(*backend);
            ASSERT_TRUE(std::holds_alternative<Committed>(
                (*replacement).replace(store->layout().refCatalogKey(), catalog_bytes, token, Retry::standard())));
        });
    }

    ManifestSweepResult page(uint64_t list_budget = 100, uint64_t nomination_budget = 100)
    {
        backend->resetCounts();
        return planManifestCursorPage(*store, "", list_budget, nomination_budget, true, nullptr);
    }
};

}

TEST(CASOrphanSweepRequests, RowlessPageRetainsBuildsAbovePublishedFloor)
{
    RowlessPageFixture f;
    const Layout & layout = f.store->layout();
    const std::vector<String> keys{f.add(5), f.add(6), f.add(8)};
    setWatermarkMinActive(*f.backend, layout, "test", 1, 5);

    const ManifestSweepResult result = f.page();

    EXPECT_TRUE(result.nominations.empty());
    EXPECT_EQ(result.skipped, 3u);
    EXPECT_EQ(result.floor_lookups, 1u);
    EXPECT_EQ(f.backend->getCount(layout.mountKey("test")), 1u);
    EXPECT_EQ(f.backend->getCount(layout.refCatalogKey()), 1u);
    for (const String & key : keys)
        EXPECT_EQ(f.backend->getCount(key), 0u);
}

TEST(CASOrphanSweepRequests, RowlessPageRespectsEpochAndRetiredFloor)
{
    struct Case
    {
        uint64_t epoch;
        uint64_t floor;
        size_t nominations;
    };
    for (const Case & c : {Case{1, 5, 1}, Case{3, 5, 0}, Case{2, std::numeric_limits<uint64_t>::max(), 1}})
    {
        SCOPED_TRACE(c.epoch);
        RowlessPageFixture f;
        const String key = f.add(5, kNs, c.epoch);
        setWatermarkMinActive(*f.backend, f.store->layout(), "test", 2, c.floor);

        const ManifestSweepResult result = f.page();

        EXPECT_EQ(result.nominations.size(), c.nominations);
        EXPECT_EQ(f.backend->getCount(key), c.nominations);
    }
}

TEST(CASOrphanSweepRequests, PostFloorCatalogFiltersOnlyChangedNamespaces)
{
    RowlessPageFixture f;
    const Layout & layout = f.store->layout();
    const String changed = f.add(1);
    const String stable = f.add(1, RootNamespace{"test/store/465/bb@cas@"});
    CatalogEntry entry;
    entry.ns = kNs;
    entry.state = NsState::Live;
    entry.incarnation = fixture::fixtureLife(kNs).incarnation;
    f.replaceCatalogOnSecondRead(encodeRefCatalog(RefCatalog{.entries = {entry}}));

    const ManifestSweepResult result = f.page();

    EXPECT_TRUE(f.backend->didFire());
    ASSERT_EQ(result.nominations.size(), 1u);
    EXPECT_EQ(result.nominations.front().key, stable);
    EXPECT_EQ(result.skipped, 1u);
    EXPECT_EQ(f.backend->getCount(changed), 0u);
    EXPECT_EQ(f.backend->getCount(stable), 1u);
    EXPECT_EQ(f.backend->getCount(layout.refCatalogKey()), 2u);
}

TEST(CASOrphanSweepRequests, PostFloorRetentionDoesNotRefillNominationBudget)
{
    RowlessPageFixture f;
    const Layout & layout = f.store->layout();
    const String first = f.add(1);
    const String second = f.add(2);
    ASSERT_LT(first, second);
    CatalogEntry entry;
    entry.ns = kNs;
    entry.state = NsState::Live;
    entry.incarnation = fixture::fixtureLife(kNs).incarnation;
    f.replaceCatalogOnSecondRead(encodeRefCatalog(RefCatalog{.entries = {entry}}));

    const ManifestSweepResult result = f.page(100, 1);

    EXPECT_TRUE(f.backend->didFire());
    EXPECT_TRUE(result.nominations.empty());
    EXPECT_EQ(result.next_cursor, first);
    EXPECT_FALSE(result.wrapped);
    EXPECT_EQ(f.backend->getCount(first), 0u);
    EXPECT_EQ(f.backend->getCount(second), 0u);
    EXPECT_EQ(f.backend->listCount(layout.casManifestsPrefix()), 1u);
}

TEST(CASOrphanSweepRequests, MalformedPostFloorCatalogFailsBeforeBodyReads)
{
    RowlessPageFixture f;
    const String key = f.add(1);
    f.replaceCatalogOnSecondRead("not a catalog");

    EXPECT_THROW(f.page(), DB::Exception);

    EXPECT_TRUE(f.backend->didFire());
    EXPECT_EQ(f.backend->getCount(key), 0u);
    EXPECT_EQ(f.backend->deleteCount(key), 0u);
}

TEST(CASOrphanSweepRequests, CandidatePageReadsCatalogTwice)
{
    RowlessPageFixture f;
    const Layout & layout = f.store->layout();
    const std::vector<String> keys{f.add(1), f.add(2), f.add(3)};

    const ManifestSweepResult result = f.page();

    EXPECT_EQ(result.nominations.size(), 3u);
    EXPECT_EQ(f.backend->getCount(layout.refCatalogKey()), 2u);
    EXPECT_EQ(result.floor_lookups, 1u);
    EXPECT_EQ(f.backend->getCount(layout.mountKey("test")), 1u);
    EXPECT_EQ(f.backend->listCount(layout.casManifestsPrefix()), 1u);
    for (const String & key : keys)
        EXPECT_EQ(f.backend->getCount(key), 1u);
}

TEST(CASOrphanSweepRequests, ListOnlyPageDoesNotReadPostFloorCatalog)
{
    RowlessPageFixture f;
    const Layout & layout = f.store->layout();
    const String first = f.add(1);
    const String second = f.add(2);

    const ManifestSweepResult result = f.page(1, 0);

    EXPECT_TRUE(result.nominations.empty());
    EXPECT_EQ(f.backend->getCount(layout.refCatalogKey()), 1u);
    EXPECT_EQ(result.floor_lookups, 0u);
    EXPECT_EQ(f.backend->getCount(first), 0u);
    EXPECT_EQ(f.backend->getCount(second), 0u);
    EXPECT_EQ(result.next_cursor, first);
    EXPECT_FALSE(result.wrapped);
}

TEST(CASOrphanSweepRequests, UnrelatedCatalogChangeDoesNotRetainStableOrphan)
{
    RowlessPageFixture f;
    const Layout & layout = f.store->layout();
    const String key = f.add(1);
    seedFoldCursorForTest(*f.backend, layout, kNs, RefTxnId{2, 1});
    /// A fold cursor names a record GC read; without a snapshot above it, that record is still there.
    fixture::writeRefLogRaw(*f.backend, layout, RefLogTxn{kNs.string(), RefTxnId{2, 1}, {}, std::nullopt});
    writeRecoverableCkptForRawFixture(*f.backend, layout, kNs, RefCkpt{
        .life_epoch = 1, .committed_through = std::nullopt,
        .checkpoint_snapshot_id = std::nullopt, .last_epoch_seal = std::nullopt});
    casAdmitEntry(*f.backend, layout, RootNamespace{"test/zz-unrelated@cas@"});
    OperationForTest op(*f.backend);
    RefCatalog next = CasRefCatalog::read(*op, layout).catalog;
    ASSERT_EQ(next.entries.size(), 2u);
    next.entries.back().state = NsState::Removing;
    next.entries.back().removal_started_round = 1;
    f.replaceCatalogOnSecondRead(encodeRefCatalog(next));

    const ManifestSweepResult result = f.page();

    EXPECT_TRUE(f.backend->didFire());
    ASSERT_EQ(result.nominations.size(), 1u);
    EXPECT_EQ(result.nominations.front().key, key);
    EXPECT_EQ(f.backend->getCount(layout.refCatalogKey()), 2u);
    EXPECT_EQ(f.backend->getCount(key), 1u);
}

TEST(CASOrphanSweepRequests, FloorIsReadOncePerNamespacePerPage)
{
    PageFixture f(/*manifests=*/50, /*min_active=*/25);
    const Layout & layout = f.store->layout();
    const ManifestSweepResult result = f.page();

    EXPECT_EQ(result.listed, 50u);
    EXPECT_EQ(result.floor_lookups, 1u);
    EXPECT_EQ(result.floor_reads, 3u);
    EXPECT_EQ(f.backend->getCount(layout.mountKey("test/store/465")), 1u);
    EXPECT_EQ(f.backend->getCount(layout.mountKey("test/store")), 1u);
    EXPECT_EQ(f.backend->getCount(layout.mountKey("test")), 1u);
    /// Builds 1..24 are retired under the floor and reach the premise, which retains them for lack of
    /// coverage before any protection view is built; builds 25..50 are active and never get that far.
    EXPECT_EQ(result.retained_before_view, 24u);
    EXPECT_EQ(result.retained_no_coverage, 0u);
    EXPECT_TRUE(result.nominations.empty());
}

TEST(CASOrphanSweepRequests, AbsentFloorRetainsEverythingWithOneLookup)
{
    PageFixture f(/*manifests=*/10, /*min_active=*/100);
    const Layout & layout = f.store->layout();
    {
        OperationForTest op(*f.backend);
        const auto h = (*op).head(layout.mountKey("test"), Retry::once());
        ASSERT_TRUE(h.has_value());
        ASSERT_EQ((*op).remove(layout.mountKey("test"), h->etag, Retry::once()), Removal::Removed);
    }
    f.backend->resetCounts();
    const ManifestSweepResult result = f.page();

    EXPECT_EQ(result.floor_lookups, 1u);
    EXPECT_EQ(result.floor_reads, 3u);
    EXPECT_EQ(result.listed, 10u);
    EXPECT_EQ(result.skipped, 10u);
    EXPECT_EQ(result.retained_no_coverage, 0u) << "an absent floor admits nothing, so no key reaches the premise";
    EXPECT_EQ(result.retained_before_view, 0u) << "an absent floor admits nothing, so no key reaches the premise";
}

TEST(CASOrphanSweepRequests, RetainedKeysCostNoBodyRead)
{
    PageFixture f(/*manifests=*/50, /*min_active=*/25);
    const Layout & layout = f.store->layout();
    const ManifestSweepResult result = f.page();
    EXPECT_EQ(result.retained_before_view, 24u);
    for (uint64_t seq = 1; seq <= 50; ++seq)
        EXPECT_EQ(f.backend->getCount(layout.manifestKey(ManifestId{kNs, build(seq)})), 0u) << seq;
}

TEST(CASOrphanSweepRequests, BuildPrefixEligibleUnderFloorIsTheFourComparisons)
{
    BuildFloor floor;
    floor.writer_epoch = 3;
    floor.min_active_build_sequence = 10;
    EXPECT_TRUE(buildPrefixEligibleUnderFloor(floor, BuildPrefix{.writer_epoch = 2, .build_sequence = 999}));
    EXPECT_FALSE(buildPrefixEligibleUnderFloor(floor, BuildPrefix{.writer_epoch = 4, .build_sequence = 1}));
    EXPECT_TRUE(buildPrefixEligibleUnderFloor(floor, BuildPrefix{.writer_epoch = 3, .build_sequence = 9}));
    EXPECT_FALSE(buildPrefixEligibleUnderFloor(floor, BuildPrefix{.writer_epoch = 3, .build_sequence = 10}));
    floor.min_active_build_sequence = std::numeric_limits<uint64_t>::max();
    EXPECT_TRUE(buildPrefixEligibleUnderFloor(floor, BuildPrefix{.writer_epoch = 3, .build_sequence = 10}));
    EXPECT_FALSE(buildPrefixEligibleUnderFloor(std::nullopt, BuildPrefix{.writer_epoch = 1, .build_sequence = 1}));
}

namespace
{

/// Deletes the mount key the first time it is read, so the page decides with a floor whose object is
/// gone by the time it decides. Retirement is permanent, so the decisions must be the ones the floor
/// admitted when read, and no active build may be nominated.
class MountVanishesBackend final : public CountingBackend
{
public:
    using CountingBackend::read;
    std::optional<Raw> read(const String & key, TransportAccess & access) override
    {
        auto got = CountingBackend::read(key, access);
        if (got && key == mount_key && !fired)
        {
            fired = true;
            static_cast<void>(InMemoryBackend::remove(key, got->value, access));
        }
        return got;
    }
    String mount_key;
    bool fired = false;
};

}

TEST(CASOrphanSweepRequests, MountVanishingMidPageKeepsTheDecisionsOfTheFloorAsRead)
{
    auto backend = std::make_shared<MountVanishesBackend>();
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test",
                                                .manifest_sweep_list_budget_keys = 1000,
                                                .manifest_sweep_delete_budget_keys = 100,
                                                .gc_fold_max_defer_rounds = 0});
    const Layout & layout = store->layout();
    casAdmitEntry(*backend, layout, kNs);
    publishAt(*backend, layout, kNs, RefTxnId{1, 1}, "live", /*build_sequence=*/51, DB::UInt128(0x7001), /*birth=*/true);
    writeRecoverableCkptForRawFixture(*backend, layout, kNs, RefCkpt{
        .life_epoch = 1, .committed_through = RefTxnId{1, 1},
        .checkpoint_snapshot_id = std::nullopt, .last_epoch_seal = std::nullopt});
    for (uint64_t seq = 1; seq <= 50; ++seq)
        writeManifestRaw(*backend, layout, kNs, build(seq), {blobEntryFor("a", DB::UInt128(0x100 + seq))});
    setWatermarkMinActive(*backend, layout, "test", 1, /*min_active=*/25);
    backend->mount_key = layout.mountKey("test");

    const ManifestSweepResult result = planManifestCursorPage(*store, "", 1000, 100, true, nullptr);
    EXPECT_TRUE(backend->fired);
    EXPECT_EQ(result.floor_lookups, 1u);
    EXPECT_EQ(result.retained_before_view, 24u) << "the 24 retired builds were decided under the floor as read";
    EXPECT_TRUE(result.nominations.empty());
    OperationForTest op(*backend);
    EXPECT_FALSE((*op).head(layout.mountKey("test"), Retry::once()).has_value());
}

namespace
{

ThreadPool makeReadPool(size_t threads)
{
    return ThreadPool{CurrentMetrics::LocalThread, CurrentMetrics::LocalThreadActive,
                      CurrentMetrics::LocalThreadScheduled, threads, threads, /*queue_size*/ 0};
}

/// Every GET the page issued, by key, in whichever thread it ran.
std::map<String, uint64_t> getsOf(CountingBackend & backend)
{
    std::map<String, uint64_t> gets;
    for (const String & key : backend.touchedKeys())
        if (const uint64_t n = backend.getCount(key); n != 0)
            gets[key] = n;
    return gets;
}

struct PageOutcome
{
    uint64_t listed, skipped, deleted, undecodable, retained_no_coverage, retained_hold,
        retained_unconsumed_seal, retained_tail_removal, retained_work_budget, floor_lookups, floor_reads;
    bool wrapped;
    String next_cursor;
    bool operator==(const PageOutcome &) const = default;
};

PageOutcome outcomeOf(const ManifestSweepResult & r)
{
    return {r.listed, r.skipped, r.deleted, r.undecodable, r.retained_no_coverage, r.retained_hold,
            r.retained_unconsumed_seal, r.retained_tail_removal, r.retained_work_budget,
            r.floor_lookups, r.floor_reads, r.wrapped, r.next_cursor};
}

bool sameNomination(const ManifestSweepResult::Nomination & a, const ManifestSweepResult::Nomination & b)
{
    if (!(a.id == b.id) || a.key != b.key || a.token.dialect != b.token.dialect || a.token.value != b.token.value)
        return false;
    if (a.source_retirements.size() != b.source_retirements.size())
        return false;
    for (size_t i = 0; i < a.source_retirements.size(); ++i)
        if (!(a.source_retirements[i].ref == b.source_retirements[i].ref)
            || !(a.source_retirements[i].source_id == b.source_retirements[i].source_id))
            return false;
    return true;
}

/// Both runs decide candidates from the SAME listed order and append nominations in that same order,
/// whichever reader fetched their bytes, so an index-wise comparison is exact -- no sort needed.
bool sameNominations(const std::vector<ManifestSweepResult::Nomination> & a,
                     const std::vector<ManifestSweepResult::Nomination> & b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (!sameNomination(a[i], b[i]))
            return false;
    return true;
}

/// A fixture whose sweep has REAL candidates and a committed-tail walk long enough to hint ahead,
/// entirely WITHOUT crossing an epoch: this life is born directly at epoch 2 (`{2,1}`, no
/// `prev_epoch_seal` needed -- genesis, not a chain link), and `kDebrisManifests` unowned raw
/// manifests sit at prefix epoch 1 -- a legacy build-prefix number, never part of this life's own ref
/// stream, but eligible under the floor (an old epoch is always eligible) and covered by the folded
/// cursor sitting in epoch 2 (rule 1) all the same, so they become genuine nominations. `kEpochTwoLogs`
/// ordinary committed grants after the birth give the committed-tail walk (and the recovery walk, which
/// starts at this same genesis) a range comfortably longer than one read-ahead window, all inside the
/// ONE epoch neither walk ever leaves -- unlike the epoch-crossing fixture below, whose hints legitimately
/// overshoot a seal and so cannot be expected to read the identical key set at every concurrency, this
/// fixture's GET set is invariant to concurrency, which is what the comparison after it needs.
constexpr uint64_t kDebrisManifests = 6;
constexpr uint64_t kEpochTwoLogs = 80;

struct CandidateFixture
{
    std::shared_ptr<CountingBackend> backend = std::make_shared<CountingBackend>();
    PoolPtr store;

    CandidateFixture()
    {
        PoolConfig config;
        config.pool_prefix = "p";
        config.server_root_id = "test";
        config.manifest_sweep_list_budget_keys = 1000;
        config.manifest_sweep_delete_budget_keys = 100;
        config.gc_fold_max_defer_rounds = 0;
        store = Pool::open(backend, config);
        const Layout & layout = store->layout();
        casAdmitEntry(*backend, layout, kNs);

        for (uint64_t seq = 1; seq <= kDebrisManifests; ++seq)
            writeManifestRaw(*backend, layout, kNs, build(seq), {blobEntryFor("a", DB::UInt128(0x100 + seq))});
        publishAt(*backend, layout, kNs, RefTxnId{2, 1}, "live", /*build_sequence=*/2000,
                  DB::UInt128(0x7001), /*birth=*/true);
        for (uint64_t seq = 2; seq <= kEpochTwoLogs; ++seq)
            publishAt(*backend, layout, kNs, RefTxnId{2, seq}, "epoch2-" + std::to_string(seq),
                      2000 + seq, DB::UInt128(0x9000 + seq), /*birth=*/false);
        writeRecoverableCkptForRawFixture(*backend, layout, kNs, RefCkpt{
            .life_epoch = 2, .committed_through = RefTxnId{2, kEpochTwoLogs},
            .checkpoint_snapshot_id = std::nullopt, .last_epoch_seal = std::nullopt});
        seedFoldCursorForTest(*backend, layout, kNs, RefTxnId{2, 1});
        setWatermarkMinActive(*backend, layout, "test", /*writer_epoch=*/2, /*min_active=*/1);
        backend->resetCounts();
    }
};

}

/// The read-ahead reader must issue the same GETs against the same keys as the inline reader, decide
/// the same way, and nominate the exact same candidates; only when the bytes arrive moves. The fixture
/// gives the page real candidates and a committed-tail walk spanning more than one window, so the
/// comparison actually exercises the read-ahead instead of vacuously agreeing over nothing.
TEST(CASOrphanSweepRequests, PageIsIdenticalInlineAndWithReadAhead)
{
    CandidateFixture inline_f;
    const ManifestSweepResult inline_r = planManifestCursorPage(*inline_f.store, "", 1000, 100, true, nullptr);
    const auto inline_gets = getsOf(*inline_f.backend);
    ASSERT_EQ(inline_r.nominations.size(), kDebrisManifests)
        << "the fixture must actually produce candidates, or this test proves nothing";

    CandidateFixture ahead_f;
    ThreadPool pool = makeReadPool(4);
    const uint64_t hits_before = ProfileEvents::global_counters[ProfileEvents::CASGCReadAheadHit];
    const ManifestSweepResult ahead_r = planManifestCursorPage(
        *ahead_f.store, "", 1000, 100, true, nullptr, &pool, /*read_concurrency=*/16);
    const uint64_t hits = ProfileEvents::global_counters[ProfileEvents::CASGCReadAheadHit] - hits_before;
    const auto ahead_gets = getsOf(*ahead_f.backend);

    EXPECT_GT(hits, 0u) << "the fixture's committed-tail walk and candidates must actually hit the "
                            "read-ahead, or this oracle could never catch a hinting regression";
    EXPECT_EQ(outcomeOf(inline_r), outcomeOf(ahead_r));
    EXPECT_TRUE(sameNominations(inline_r.nominations, ahead_r.nominations));
    EXPECT_EQ(inline_gets, ahead_gets);
}

/// A committed tail that spans two epochs: the walk hints ids past the seal in the old epoch, which
/// do not exist, discards them at the crossing (at most one window), and hints the new epoch's ids.
TEST(CASOrphanSweepRequests, EpochCrossingDiscardsAtMostOneWindowAndTheNewEpochIsHinted)
{
    auto backend = std::make_shared<CountingBackend>();
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test",
                                                .manifest_sweep_list_budget_keys = 1000,
                                                .manifest_sweep_delete_budget_keys = 100,
                                                .gc_fold_max_defer_rounds = 0});
    const Layout & layout = store->layout();
    casAdmitEntry(*backend, layout, kNs);
    /// Epoch 1: birth at {1,1}, six ordinary logs {1,2..7}, seal at {1,8}. Epoch 2: {2,1..40}.
    publishAt(*backend, layout, kNs, RefTxnId{1, 1}, "t1", /*build_sequence=*/100, DB::UInt128(0x7001), /*birth=*/true);
    for (uint64_t seq = 2; seq <= 7; ++seq)
        publishAt(*backend, layout, kNs, RefTxnId{1, seq}, "t" + std::to_string(seq), 100 + seq, DB::UInt128(0x7000 + seq), /*birth=*/false);
    writeSealAt(*backend, layout, kNs, RefTxnId{1, 8});
    publishAt(*backend, layout, kNs, RefTxnId{2, 1}, "u1", 200, DB::UInt128(0x8001), /*birth=*/false, /*prev_epoch_seal=*/RefTxnId{1, 8});
    for (uint64_t seq = 2; seq <= 40; ++seq)
        publishAt(*backend, layout, kNs, RefTxnId{2, seq}, "u" + std::to_string(seq), 200 + seq, DB::UInt128(0x8000 + seq), /*birth=*/false);
    writeRecoverableCkptForRawFixture(*backend, layout, kNs, RefCkpt{
        .life_epoch = 1, .committed_through = RefTxnId{2, 40},
        .checkpoint_snapshot_id = std::nullopt, .last_epoch_seal = RefTxnId{1, 8}});
    writeManifestRaw(*backend, layout, kNs, build(1), {blobEntryFor("a", DB::UInt128(0x100))});
    /// A fold cursor in epoch 2 lets the epoch-1 builds pass the `UnconsumedSeal` check, so the page builds the view.
    seedFoldCursorForTest(*backend, layout, kNs, RefTxnId{2, 1});
    setWatermarkMinActive(*backend, layout, "test", 2, /*min_active=*/1000);
    backend->resetCounts();

    const uint64_t wasted_before = ProfileEvents::global_counters[ProfileEvents::CASGCReadAheadWasted];
    const uint64_t hits_before = ProfileEvents::global_counters[ProfileEvents::CASGCReadAheadHit];
    ThreadPool pool = makeReadPool(4);
    const ManifestSweepResult result = planManifestCursorPage(*store, "", 1000, 100, true, nullptr, &pool, 16);
    const uint64_t wasted = ProfileEvents::global_counters[ProfileEvents::CASGCReadAheadWasted] - wasted_before;
    const uint64_t hits = ProfileEvents::global_counters[ProfileEvents::CASGCReadAheadHit] - hits_before;

    /// `publishAt` writes a manifest as a side effect of every call above, so the page's LIST sees
    /// every one of those (47) plus the one raw manifest -- the fixture is about the hint/discard
    /// mechanics of the ref-log walks a namespace's first candidate triggers, not about the listing.
    EXPECT_EQ(result.listed, 48u);
    /// Only the recovery walk, from {1,1}, crosses the epoch; the committed-tail walk starts at the
    /// cursor in epoch 2. So at most one window is discarded.
    EXPECT_LE(wasted, 64u) << "at most one window at concurrency 16";
    EXPECT_GE(hits, 30u) << "the new epoch's logs were hinted and taken";
    /// Every epoch-2 key is read twice: by the recovery walk, and by the committed-tail walk or, for
    /// {2,1}, by the resolution of the cursor that sits on it.
    for (uint64_t seq = 1; seq <= 40; ++seq)
        EXPECT_EQ(backend->getCount(layout.refLogKey(NamespaceLifeId::fromCatalogEntry(kNs, catalogLifeIdForTest(*backend, layout, kNs)), RefTxnId{2, seq})), 2u) << seq;
}

/// A quiet generation 3 namespace has no frontier, so neither walk of the page knows where its chain
/// ends. Each hints only a few keys past the record it reads instead of a whole window.
TEST(CASOrphanSweepRequests, GenerationThreeTailWalksHintAFewKeysPastTheEnd)
{
    constexpr uint64_t kHintDepth = 4;
    constexpr uint64_t kTail = 3;
    auto backend = std::make_shared<CountingBackend>();
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test",
                                                .manifest_sweep_list_budget_keys = 1000,
                                                .manifest_sweep_delete_budget_keys = 100,
                                                .gc_fold_max_defer_rounds = 0});
    const Layout & layout = store->layout();
    casAdmitEntry(*backend, layout, kNs);
    for (uint64_t seq = 1; seq <= kDebrisManifests; ++seq)
        writeManifestRaw(*backend, layout, kNs, build(seq), {blobEntryFor("a", DB::UInt128(0x100 + seq))});
    publishAt(*backend, layout, kNs, RefTxnId{2, 1}, "live", /*build_sequence=*/2000, DB::UInt128(0x7001), /*birth=*/true);
    for (uint64_t seq = 2; seq <= kTail; ++seq)
        publishAt(*backend, layout, kNs, RefTxnId{2, seq}, "t" + std::to_string(seq), 2000 + seq,
                  DB::UInt128(0x9000 + seq), /*birth=*/false);
    NamespaceLifeId life = fixture::fixtureLife(kNs);
    {
        OperationForTest op(*backend);
        life = *CasRefCatalog::lifeIfCataloged(*op, layout, kNs);
        ASSERT_TRUE(std::holds_alternative<Committed>((*op).create(layout.refCkptKey(life),
            encodeRefCkptAtGeneration(refCkptOf(2), G_REF_CHAIN), Retry::once())));
    }
    seedFoldCursorForTest(*backend, layout, kNs, RefTxnId{2, 1});
    setWatermarkMinActive(*backend, layout, "test", /*writer_epoch=*/2, /*min_active=*/1);
    backend->resetCounts();

    ThreadPool pool = makeReadPool(4);
    const uint64_t wasted_before = ProfileEvents::global_counters[ProfileEvents::CASGCReadAheadWasted];
    const ManifestSweepResult result = planManifestCursorPage(*store, "", 1000, 100, true, nullptr, &pool, 16);
    const uint64_t wasted = ProfileEvents::global_counters[ProfileEvents::CASGCReadAheadWasted] - wasted_before;
    ASSERT_EQ(result.nominations.size(), kDebrisManifests)
        << "the page must walk the chain for real candidates, or this measures nothing";

    uint64_t past_end = 0;
    for (uint64_t seq = kTail + 1; seq <= kTail + 128; ++seq)
        past_end += backend->getCount(layout.refLogKey(life, RefTxnId{2, seq}));
    /// The page walks this chain twice: the read-only recovery, then the walk above the cursor. Each
    /// reads the end key once and wastes at most the hint depth.
    RecordProperty("absent_gets_past_end", std::to_string(past_end));
    RecordProperty("read_ahead_wasted", std::to_string(wasted));
    EXPECT_LE(past_end, 2 * (1 + kHintDepth)) << "absent GETs past the end " << past_end;
    EXPECT_LE(wasted, 2 * kHintDepth) << "CASGCReadAheadWasted " << wasted;
}

/// The same namespace through whole GC rounds at a window of 16: the fold reads the first absent key
/// once per round and hints only listed keys; the sweep's two walks waste at most the hint depth each.
TEST(CASOrphanSweepRequests, GcRoundsOverAQuietGenerationThreeNamespaceWasteFewReads)
{
    constexpr uint64_t kHintDepth = 4;
    constexpr uint64_t kTail = 3;
    auto backend = std::make_shared<CountingBackend>();
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test",
                                                .manifest_sweep_list_budget_keys = 1000,
                                                .manifest_sweep_delete_budget_keys = 100,
                                                .gc_fold_max_defer_rounds = 0, .gc_io_concurrency = 16});
    const Layout & layout = store->layout();
    casAdmitEntry(*backend, layout, kNs);
    for (uint64_t seq = 1; seq <= kDebrisManifests; ++seq)
        writeManifestRaw(*backend, layout, kNs, build(seq), {blobEntryFor("a", DB::UInt128(0x100 + seq))});
    publishAt(*backend, layout, kNs, RefTxnId{2, 1}, "live", /*build_sequence=*/2000, DB::UInt128(0x7001), /*birth=*/true);
    for (uint64_t seq = 2; seq <= kTail; ++seq)
        publishAt(*backend, layout, kNs, RefTxnId{2, seq}, "t" + std::to_string(seq), 2000 + seq,
                  DB::UInt128(0x9000 + seq), /*birth=*/false);
    NamespaceLifeId life = fixture::fixtureLife(kNs);
    {
        OperationForTest op(*backend);
        life = *CasRefCatalog::lifeIfCataloged(*op, layout, kNs);
        ASSERT_TRUE(std::holds_alternative<Committed>((*op).create(layout.refCkptKey(life),
            encodeRefCkptAtGeneration(refCkptOf(2), G_REF_CHAIN), Retry::once())));
    }
    setWatermarkMinActive(*backend, layout, "test", /*writer_epoch=*/2, /*min_active=*/1);
    backend->resetCounts();

    constexpr uint64_t kRounds = 2;
    const uint64_t wasted_before = ProfileEvents::global_counters[ProfileEvents::CASGCReadAheadWasted];
    {
        /// The first round seals the cursor into epoch 2; the sweep of the second, due again because the
        /// clock moved past the interval, is the one whose epoch-1 debris passes the `UnconsumedSeal` check and walks.
        uint64_t now_ms = 1000;
        Gc gc(store, hexToU128("00000000000000000000000000000001"), [&] { return now_ms; });
        for (uint64_t round = 0; round < kRounds; ++round)
        {
            ASSERT_TRUE(gc.runRegularRound({}, /*allow_steal*/true, UniversePolicy::kDefault).acquired_lease);
            now_ms += store->poolConfig().orphan_manifest_sweep_interval_sec * 1000;
        }
    }
    const uint64_t wasted = ProfileEvents::global_counters[ProfileEvents::CASGCReadAheadWasted] - wasted_before;
    /// The fold reads the head once; any further read of it is a sweep walk.
    ASSERT_GT(backend->getCount(layout.refLogKey(life, RefTxnId{2, 1})), 1u)
        << "the sweep must walk the chain, or this measures only the fold";

    uint64_t past_end = 0;
    for (uint64_t seq = kTail + 1; seq <= kTail + 128; ++seq)
        past_end += backend->getCount(layout.refLogKey(life, RefTxnId{2, seq}));
    RecordProperty("absent_gets_past_end", std::to_string(past_end));
    RecordProperty("read_ahead_wasted", std::to_string(wasted));
    /// Per round: one absent read by the fold, and at most two sweep walks of one end key plus the hint depth.
    EXPECT_LE(past_end, kRounds * (1 + 2 * (1 + kHintDepth))) << "absent GETs past the end " << past_end;
    EXPECT_LE(wasted, kRounds * 2 * kHintDepth) << "CASGCReadAheadWasted " << wasted;
}

namespace
{

/// A catalogued namespace whose fold cursor sits in epoch 2, the epoch every listed manifest below is
/// from: three committed parts and `kDebrisManifests` unowned bodies, all under the floor.
struct CurrentEpochFixture
{
    std::shared_ptr<CountingBackend> backend = std::make_shared<CountingBackend>();
    PoolPtr store;
    NamespaceLifeId life = fixture::fixtureLife(kNs);

    CurrentEpochFixture()
    {
        PoolConfig config;
        config.pool_prefix = "p";
        config.server_root_id = "test";
        config.manifest_sweep_list_budget_keys = 1000;
        config.manifest_sweep_delete_budget_keys = 100;
        config.gc_fold_max_defer_rounds = 0;
        store = Pool::open(backend, config);
        const Layout & layout = store->layout();
        casAdmitEntry(*backend, layout, kNs);
        publishAt(*backend, layout, kNs, RefTxnId{2, 1}, "live1", /*build_sequence=*/101, DB::UInt128(0x7001), /*birth=*/true);
        publishAt(*backend, layout, kNs, RefTxnId{2, 2}, "live2", 102, DB::UInt128(0x7002));
        publishAt(*backend, layout, kNs, RefTxnId{2, 3}, "live3", 103, DB::UInt128(0x7003));
        for (uint64_t seq = 1; seq <= kDebrisManifests; ++seq)
            writeManifestRaw(*backend, layout, kNs, ManifestRef{.writer_epoch = 2, .build_sequence = seq, .manifest_ordinal = 1},
                             {blobEntryFor("a", DB::UInt128(0x100 + seq))});
        writeRecoverableCkptForRawFixture(*backend, layout, kNs, RefCkpt{
            .life_epoch = 2, .committed_through = RefTxnId{2, 3},
            .checkpoint_snapshot_id = std::nullopt, .last_epoch_seal = std::nullopt});
        seedFoldCursorForTest(*backend, layout, kNs, RefTxnId{2, 1});
        setWatermarkMinActive(*backend, layout, "test", /*writer_epoch=*/2, /*min_active=*/1000);
        life = NamespaceLifeId::fromCatalogEntry(kNs, catalogLifeIdForTest(*backend, layout, kNs));
    }

    ManifestSweepResult page(GcRoundWorkBudget & budget)
    {
        backend->resetCounts();
        return planManifestCursorPage(*store, "", /*list_budget=*/1000, /*nomination_budget=*/100,
                                      /*catalog_recovery_authoritative=*/true, &budget);
    }

    uint64_t streamGets() const
    {
        const String prefix = store->layout().namespaceStreamPrefix(life);
        uint64_t gets = 0;
        for (const String & key : backend->touchedKeys())
            if (key.starts_with(prefix))
                gets += backend->getCount(key);
        return gets;
    }

    uint64_t ckptGets() const { return backend->getCount(store->layout().refCkptKey(life)); }
};

}

/// The `UnconsumedSeal` check refuses every build of the cursor's own epoch, owned or not, so a page whose keys are all
/// of that epoch must not pay for the namespace's protection view.
TEST(CASOrphanSweepRequests, CurrentEpochPageBuildsNoProtectionView)
{
    CurrentEpochFixture f;
    GcRoundWorkBudget budget;
    const ManifestSweepResult result = f.page(budget);

    constexpr uint64_t kListed = 3 + kDebrisManifests;
    EXPECT_EQ(result.listed, kListed);
    EXPECT_EQ(result.retained_before_view, kListed);
    EXPECT_EQ(result.skipped, kListed);
    EXPECT_TRUE(result.nominations.empty());
    EXPECT_EQ(result.retained_unconsumed_seal, 0u) << "ownership is unknown, so no key counts as retained debris";
    EXPECT_EQ(result.topRetainReason().second, 0u);
    EXPECT_EQ(f.ckptGets(), 0u);
    EXPECT_EQ(f.streamGets(), 0u) << "no ref log or snapshot may be read";
    EXPECT_EQ(budget.sweep_namespaces_used, 0u);
    EXPECT_EQ(budget.sweep_recovery_ops_used, 0u);
}

/// One build below the cursor's epoch passes the `UnconsumedSeal` check, so the view is built once and the page decides
/// every later key of the namespace with it.
TEST(CASOrphanSweepRequests, OlderEpochKeyBuildsTheViewOnce)
{
    CurrentEpochFixture f;
    const String old_key = f.store->layout().manifestKey(
        writeManifestRaw(*f.backend, f.store->layout(), kNs, build(1), {blobEntryFor("a", DB::UInt128(0x99))}));
    GcRoundWorkBudget budget;
    const ManifestSweepResult result = f.page(budget);

    EXPECT_EQ(result.listed, 4 + kDebrisManifests);
    ASSERT_EQ(result.nominations.size(), 1u);
    EXPECT_EQ(result.nominations[0].key, old_key);
    EXPECT_EQ(result.retained_before_view, 0u) << "the older-epoch key sorts first and builds the view";
    EXPECT_EQ(result.retained_unconsumed_seal, kDebrisManifests) << "unowned bodies of the cursor's epoch";
    EXPECT_EQ(result.skipped, 3 + kDebrisManifests);
    EXPECT_EQ(budget.sweep_namespaces_used, 1u);
    EXPECT_GE(f.ckptGets(), 1u);
    EXPECT_GT(f.streamGets(), 0u);
}
