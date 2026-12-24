#include <gtest/gtest.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasRefCatalogFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasRefCatalog.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasRefCkpt.h>
#include "cas_test_helpers.h"
#include <algorithm>
#include <functional>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>

/// Namespace files are keyed by an opaque LIFE, not by its name: `cas/ns/state/<life_id>/_files/<name>`
/// (Stage B Task 4b, directive design change 2). This file pins the three properties that re-key exists
/// to produce, and the one it must NOT produce.
///
/// THE HOLE IT CLOSES. Before the re-key, a namespace file lived at a name-keyed prefix shared by every
/// life of that name. A file the store's LIST omitted therefore survived namespace removal -- nothing
/// enumerated it, so nothing deleted it -- and then became VISIBLE to the next namespace created under
/// the same name, because that namespace read the same prefix. Deletion was load-bearing for
/// correctness, and deletion depends on enumeration, which is the one thing an object store is allowed
/// to be late about (`HintHoleBackendOn` is that lateness as an interface -- see its doc).
///
/// WHY THE KEY IS THE FIX AND THE DELETE IS NOT. After the re-key the old file is at a prefix the new
/// life cannot name. It is unreachable whether or not it was ever deleted, so a blind LIST costs
/// STORAGE and nothing else -- the directive's "LIST omission may only leak storage, never visibility,
/// rebirth or deletion safety". `ColdReaderUsesCatalogCutWhileOldFileSurvivesRemoval` asserts exactly
/// that split by leaving the old object physically present and byte-intact through the real lifecycle.
///
/// WHAT REBIRTH NO LONGER WAITS FOR. Catalog removal depends on folded terminal evidence for the old
/// opaque life, not on a physical-empty proof. `RebirthDoesNotWaitForFilesToBeEmpty` keeps old `_files`
/// bytes present while that evidence is adopted; their later reclamation belongs to the perpetual
/// janitor and is not a precondition for same-name reuse.

namespace DB::ErrorCodes
{
extern const int CORRUPTED_DATA;
extern const int NETWORK_ERROR;
}

using namespace DB::Cas;
using namespace DB::Cas::tests;

namespace
{

const String kNsString = "00/aa@cas@";
const String kFile = "format_version.txt";

const UInt128 kGcId = hexToU128("00000000000000000000000000000001");

/// Create a real catalog life and a replay-valid `Live` ref table through the production writer path.
void publishWithProductionBirth(const PoolPtr & store, const RootNamespace & ns, const String & ref)
{
    PartWriteInfo info;
    info.intended_namespace = ns;
    info.intended_ref = ns.string() + "/" + ref;
    auto build = store->beginPartWrite(info);
    const ManifestId id = build->stageManifest({});
    build->precommitAdd(ns, ref, id);
    build->promote(ns, ref, build->buildId(), id);
}

/// Runs `after_catalog_read` once, right after the `fire_on_read`-th read of `catalog_key` returns: the
/// window between a cold reader's last catalog GET and its runtime insertion, where no hook exists.
class CatalogReadRaceBackend : public CountingBackend
{
public:
    String catalog_key;
    size_t fire_on_read = 0;
    std::function<void()> after_catalog_read;

    std::optional<DB::Cas::Backend::Raw> read(const String & key, DB::Cas::TransportAccess & access) override
    {
        auto result = CountingBackend::read(key, access);
        if (after_catalog_read && key == catalog_key && --fire_on_read == 0)
        {
            auto once = std::move(after_catalog_read);
            after_catalog_read = nullptr;
            once();
        }
        return result;
    }
};

/// The cold admission must be refused by the retirement record itself, not by a later check.
void expectRefusedAsRetired(const std::exception_ptr & error)
{
    ASSERT_TRUE(error) << "the reader inserted a runtime for the retired life";
    try
    {
        std::rethrow_exception(error);
    }
    catch (const DB::Exception & e)
    {
        EXPECT_EQ(e.code(), DB::ErrorCodes::NETWORK_ERROR);
        EXPECT_NE(e.message().find("was retired while"), String::npos) << e.message();
    }
}

/// Parks the cold admission running on `parked_thread` right after its `park_on_read`-th read of
/// `catalog_key` returns, or at the first `parkHere` it reaches. `before_erase_sent` runs once, right
/// before the first conditional write of `catalog_key` that drops `erased_ns`: the window between the
/// drain's announcement and its erase. `on_erase_landed` runs once, right after the first conditional
/// write of `catalog_key` for which `erase_landed` holds returns: the window between the drain's catalog
/// erase and anything the drain does afterwards.
class ParkedAdmissionBackend : public CountingBackend
{
public:
    String catalog_key;
    std::atomic<std::thread::id> parked_thread{};
    size_t park_on_read = 0;
    std::function<bool()> erase_landed;
    std::function<void()> on_erase_landed;
    String erased_ns;
    std::function<void()> before_erase_sent;

    std::promise<void> parked;

    void releaseOnce()
    {
        std::call_once(release_once, [this] { release.set_value(); });
    }

    void parkHere()
    {
        std::thread::id self = std::this_thread::get_id();
        if (parked_thread.compare_exchange_strong(self, std::thread::id{}))
        {
            parked.set_value();
            released.wait();
        }
    }

    std::optional<DB::Cas::Backend::Raw> read(const String & key, DB::Cas::TransportAccess & access) override
    {
        auto result = CountingBackend::read(key, access);
        if (key == catalog_key && std::this_thread::get_id() == parked_thread && park_on_read && --park_on_read == 0)
        {
            parked.set_value();
            released.wait();
        }
        return result;
    }

    std::expected<String, DB::Cas::Backend::RawConflict> write(const String & key, const String & bytes,
                                                               const std::optional<String> & expected_value,
                                                               DB::Cas::TransportAccess & access) override
    {
        if (before_erase_sent && key == catalog_key && expected_value && dropsErasedNamespace(bytes))
        {
            auto once = std::move(before_erase_sent);
            before_erase_sent = nullptr;
            once();
        }
        auto result = CountingBackend::write(key, bytes, expected_value, access);
        if (on_erase_landed && key == catalog_key && expected_value && result && erase_landed())
        {
            auto once = std::move(on_erase_landed);
            on_erase_landed = nullptr;
            once();
        }
        return result;
    }

private:
    bool dropsErasedNamespace(const String & bytes) const
    {
        const RefCatalog next = decodeRefCatalog(bytes);
        return std::none_of(next.entries.begin(), next.entries.end(),
            [&](const CatalogEntry & entry) { return entry.ns.string() == erased_ns; });
    }

    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    std::once_flag release_once;
};

/// Runs `admission` on its own thread, which registers itself as the parked thread before its first
/// request. The destructor releases the park and joins, so a failing assertion in the test body
/// cannot leave a joinable thread behind.
class ParkedReader
{
public:
    ParkedReader(ParkedAdmissionBackend & backend_, std::function<void()> body)
        : backend(backend_)
        , thread([this, admission = std::move(body)]
          {
              backend.parked_thread = std::this_thread::get_id();
              try
              {
                  admission();
              }
              catch (...)
              {
                  error = std::current_exception();
              }
          })
    {
    }

    bool joinable() const { return thread.joinable(); }

    ~ParkedReader()
    {
        backend.releaseOnce();
        join();
    }

    void join()
    {
        if (thread.joinable())
            thread.join();
    }

    std::exception_ptr error;

private:
    ParkedAdmissionBackend & backend;
    std::thread thread;
};

}

/// THE COUPLED HEADLINE. A real removal reaches a catalog-absent cut even when LIST permanently omits
/// an old-life file. A cold reader follows that catalog cut rather than the physical residue, while an
/// already-held exact life remains stale-or-NotFound and can never cross into the successor life.
TEST(CASNsFileIncarnation, ColdReaderUsesCatalogCutWhileOldFileSurvivesRemoval)
{
    auto backend = std::make_shared<HintHoleBackendOn<CountingBackend>>();
    PoolPtr store = openPoolForTest(backend, /*gc_fold_max_defer_rounds=*/0);
    const Layout & layout = store->layout();
    const RootNamespace ns{kNsString};
    const String old_bytes = "old-life\n";
    const String successor_bytes = "successor-life\n";

    publishWithProductionBirth(store, ns, "predecessor");
    const std::optional<NamespaceLifeId> old_life = store->namespaceFilesLifeIfReadable(ns);
    ASSERT_TRUE(old_life);
    store->putNamespaceFile(*old_life, kFile, old_bytes);
    const String old_key = layout.namespaceFileKey(*old_life, kFile);
    backend->hide(old_key);

    CasRequests catalog_requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation catalog_op = catalog_requests.admit();

    ASSERT_TRUE(catalog_op.head(old_key, Retry::standard()).has_value())
        << "the lie must be in LIST only -- the object is durable";
    ASSERT_TRUE(store->listNamespaceFiles(*old_life).empty())
        << "precondition: enumeration omits the file, so no cleanup pass can ever find it";
    const size_t holes_before_gc = backend->holesServed();

    store->dropNamespace(ns);
    ASSERT_TRUE(CasRefCatalog::lifeIfCataloged(catalog_op, layout, ns));

    Gc gc(store, kGcId);
    ASSERT_FALSE(runRegularRoundReclaiming(gc).deferred) << "N: the production terminal must fold";
    ASSERT_TRUE(CasRefCatalog::lifeIfCataloged(catalog_op, layout, ns))
        << "the terminal fold alone must not erase its catalog row";
    (void)runRegularRoundReclaiming(gc);
    ASSERT_FALSE(CasRefCatalog::lifeIfCataloged(catalog_op, layout, ns))
        << "N+1: the pre-fold drain must erase the exact completed Removing row";
    ASSERT_GT(backend->holesServed(), holes_before_gc)
        << "the GC janitor must observe the injected LIST hole after the explicit precondition LIST";

    const auto old_head = catalog_op.head(old_key, Retry::standard());
    ASSERT_TRUE(old_head.has_value()) << "logical removal must not depend on physical empty";
    const auto old_object = catalog_op.read(old_key, Retry::standard());
    ASSERT_TRUE(old_object);
    EXPECT_EQ(old_object->bytes, old_bytes);

    PoolPtr cold = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "cold-reader", .gc_fold_max_defer_rounds = 0});
    EXPECT_FALSE(cold->namespaceFilesLifeIfReadable(ns))
        << "a fresh reader follows the absent catalog row, not discoverable or exact-key old bytes";

    publishWithProductionBirth(store, ns, "successor");
    const std::optional<NamespaceLifeId> successor_life = cold->namespaceFilesLifeIfReadable(ns);
    ASSERT_TRUE(successor_life);
    ASSERT_NE(successor_life->incarnation, old_life->incarnation);
    cold->putNamespaceFile(*successor_life, kFile, successor_bytes);
    EXPECT_EQ(cold->getNamespaceFile(*successor_life, kFile), successor_bytes);

    const std::optional<String> retained_old = store->getNamespaceFile(*old_life, kFile);
    EXPECT_TRUE(!retained_old || *retained_old == old_bytes)
        << "an exact predecessor life may be stale or NotFound, but never aliases successor bytes";
    EXPECT_NE(retained_old, std::optional<String>{successor_bytes});

    for (const String & key : backend->touchedKeys())
        EXPECT_EQ(key.find("/_cleanup/"), String::npos) << key;
}

/// A cold reader sees the row `Live` in both catalog reads; removal and the GC drain retire that life
/// before the reader inserts its runtime. The reader must not publish a runtime for the retired life,
/// and the next writer must get a fresh life whose acknowledged file survives GC.
TEST(CASNsFileIncarnation, ColdReaderDoesNotRepublishALifeRetiredAfterItsCatalogRead)
{
    auto backend = std::make_shared<CatalogReadRaceBackend>();
    const RootNamespace ns{kNsString};
    std::optional<NamespaceLifeId> retired_life;
    {
        PoolPtr writer = openPoolForTest(backend, /*gc_fold_max_defer_rounds=*/0);
        publishWithProductionBirth(writer, ns, "predecessor");
        retired_life = writer->namespaceLife(ns);
    }

    /// A fresh pool holds no runtime for `ns`, so the reader below takes the cold path.
    PoolPtr store = openPoolForTest(backend, /*gc_fold_max_defer_rounds=*/0);
    const Layout & layout = store->layout();
    ASSERT_EQ(store->refTableRuntimeIdentityForTest(ns), 0u);

    CasRequests catalog_requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation catalog_op = catalog_requests.admit();
    Gc gc(store, kGcId);
    bool retired = false;
    backend->catalog_key = layout.refCatalogKey();
    backend->fire_on_read = 2;
    backend->after_catalog_read = [&]
    {
        store->dropNamespace(ns);
        (void)runRegularRoundReclaiming(gc);
        (void)runRegularRoundReclaiming(gc);
        retired = !CasRefCatalog::lifeIfCataloged(catalog_op, layout, ns).has_value();
    };

    try
    {
        (void)store->namespaceFilesLifeIfReadable(ns);
        FAIL() << "expected the cold reader to be refused";
    }
    catch (const DB::Exception & e)
    {
        EXPECT_EQ(e.code(), DB::ErrorCodes::NETWORK_ERROR);
        EXPECT_NE(e.message().find("was retired while"), String::npos) << e.message();
        EXPECT_EQ(e.message().find("write"), String::npos) << "a read is not a write: " << e.message();
    }
    ASSERT_TRUE(retired) << "the race must fire after the reader's second catalog read and drain the row";
    EXPECT_NE(store->refTableLifeForTest(ns), retired_life)
        << "a runtime for the retired life was published";

    const NamespaceLifeId writer_life = store->namespaceLife(ns);
    EXPECT_NE(writer_life, *retired_life);
    const String bytes = "fresh-life\n";
    store->putNamespaceFile(writer_life, kFile, bytes);
    (void)runRegularRoundReclaiming(gc);
    (void)runRegularRoundReclaiming(gc);
    EXPECT_EQ(store->getNamespaceFile(writer_life, kFile), std::optional<String>{bytes})
        << "an acknowledged namespace file was swept";
}

/// The cold MUTABLE admission (`namespaceLife`) has the same window between its one catalog read and
/// its runtime insertion.
TEST(CASNsFileIncarnation, ColdWriterDoesNotRepublishALifeRetiredAfterItsCatalogRead)
{
    auto backend = std::make_shared<CatalogReadRaceBackend>();
    const RootNamespace ns{kNsString};
    std::optional<NamespaceLifeId> retired_life;
    {
        PoolPtr writer = openPoolForTest(backend, /*gc_fold_max_defer_rounds=*/0);
        publishWithProductionBirth(writer, ns, "predecessor");
        retired_life = writer->namespaceLife(ns);
    }

    PoolPtr store = openPoolForTest(backend, /*gc_fold_max_defer_rounds=*/0);
    const Layout & layout = store->layout();
    ASSERT_EQ(store->refTableRuntimeIdentityForTest(ns), 0u);

    CasRequests catalog_requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation catalog_op = catalog_requests.admit();
    Gc gc(store, kGcId);
    bool retired = false;
    backend->catalog_key = layout.refCatalogKey();
    backend->fire_on_read = 1;
    backend->after_catalog_read = [&]
    {
        store->dropNamespace(ns);
        (void)runRegularRoundReclaiming(gc);
        (void)runRegularRoundReclaiming(gc);
        retired = !CasRefCatalog::lifeIfCataloged(catalog_op, layout, ns).has_value();
    };

    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { (void)store->namespaceLife(ns); });
    ASSERT_TRUE(retired) << "the race must fire after the writer's catalog read and drain the row";
    EXPECT_NE(store->refTableLifeForTest(ns), retired_life) << "a runtime for the retired life was published";
}

/// A cold reader parked between its second catalog read and its insertion while the drain erases the
/// row: the reader is released the moment the erase returns, before the drain does anything else. The
/// retirement must already be on record by then.
TEST(CASNsFileIncarnation, ColdReaderIsRefusedWhenReleasedRightAfterTheDrainErasesItsRow)
{
    auto backend = std::make_shared<ParkedAdmissionBackend>();
    const RootNamespace ns{kNsString};
    std::optional<NamespaceLifeId> retired_life;
    {
        PoolPtr writer = openPoolForTest(backend, /*gc_fold_max_defer_rounds=*/0);
        publishWithProductionBirth(writer, ns, "predecessor");
        retired_life = writer->namespaceLife(ns);
    }

    PoolPtr store = openPoolForTest(backend, /*gc_fold_max_defer_rounds=*/0);
    const Layout & layout = store->layout();
    ASSERT_EQ(store->refTableRuntimeIdentityForTest(ns), 0u);

    CasRequests catalog_requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation catalog_op = catalog_requests.admit();
    Gc gc(store, kGcId);

    std::unique_ptr<ParkedReader> reader;
    backend->catalog_key = layout.refCatalogKey();
    backend->park_on_read = 2;
    backend->erase_landed = [&] { return !CasRefCatalog::lifeIfCataloged(catalog_op, layout, ns).has_value(); };
    backend->on_erase_landed = [&]
    {
        backend->releaseOnce();
        reader->join();
    };
    auto parked = backend->parked.get_future();
    reader = std::make_unique<ParkedReader>(*backend, [&] { (void)store->namespaceFilesLifeIfReadable(ns); });
    ASSERT_EQ(parked.wait_for(std::chrono::seconds(60)), std::future_status::ready) << "the reader never reached its park";

    store->dropNamespace(ns);
    (void)runRegularRoundReclaiming(gc);
    (void)runRegularRoundReclaiming(gc);
    ASSERT_FALSE(reader->joinable()) << "the drain's erase must have released and joined the reader";
    reader->join();
    ASSERT_FALSE(CasRefCatalog::lifeIfCataloged(catalog_op, layout, ns));

    expectRefusedAsRetired(reader->error);
    EXPECT_NE(store->refTableLifeForTest(ns), retired_life) << "a runtime for the retired life was published";
}

/// The GC leader is another server: this pool never records the retirement. Its idle runtime for the
/// dead life is evicted, and a cold admission that read the row `Live` before that must still be
/// refused when it reaches its insertion.
TEST(CASNsFileIncarnation, ColdAdmissionIsRefusedWhenARemoteLeaderRetiredTheLifeAndTheRuntimeWasEvicted)
{
    auto backend = std::make_shared<ParkedAdmissionBackend>();
    const RootNamespace ns{kNsString};
    const RootNamespace other{"00/bb@cas@"};
    std::optional<NamespaceLifeId> retired_life;
    {
        PoolPtr writer = openPoolForTest(backend, /*gc_fold_max_defer_rounds=*/0);
        publishWithProductionBirth(writer, ns, "predecessor");
        retired_life = writer->namespaceLife(ns);
    }

    PoolConfig config{.pool_prefix = "p", .server_root_id = "owner"};
    config.gc_fold_max_defer_rounds = 0;
    config.ref_table_cache_bytes = 1;
    PoolPtr owner = Pool::open(backend, std::move(config));
    PoolPtr leader = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "leader", .gc_fold_max_defer_rounds = 0});
    ASSERT_EQ(owner->refTableRuntimeIdentityForTest(ns), 0u);

    backend->catalog_key = owner->layout().refCatalogKey();
    backend->park_on_read = 2;
    auto parked = backend->parked.get_future();
    ParkedReader reader(*backend, [&] { (void)owner->namespaceFilesLifeIfReadable(ns); });
    ASSERT_EQ(parked.wait_for(std::chrono::seconds(60)), std::future_status::ready) << "the reader never reached its park";

    /// The owner installs and drops the life; only the leader drains it.
    ASSERT_EQ(owner->namespaceLife(ns), *retired_life);
    owner->dropNamespace(ns);
    Gc gc(leader, kGcId);
    (void)runRegularRoundReclaiming(gc);
    (void)runRegularRoundReclaiming(gc);
    CasRequests catalog_requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation catalog_op = catalog_requests.admit();
    ASSERT_FALSE(CasRefCatalog::lifeIfCataloged(catalog_op, owner->layout(), ns)) << "the leader must drain the row";

    /// A 1-byte budget evicts the idle runtime when another table is touched.
    publishWithProductionBirth(owner, other, "x");
    ASSERT_EQ(owner->refTableRuntimeIdentityForTest(ns), 0u) << "the dead life's runtime must have been evicted";

    backend->releaseOnce();
    reader.join();
    expectRefusedAsRetired(reader.error);
    EXPECT_NE(owner->refTableLifeForTest(ns), retired_life) << "a runtime for the retired life was published";
    EXPECT_EQ(owner->refNameSlotCountForTest(), 1u) << "only the slot of the resident `other` remains";
}

/// A recovered runtime whose stream holds the terminal removal, with no local removal in progress (its
/// removal-admission flag is clear): `namespaceLife` must not hand that life to a writer, on the cold
/// call that recovers it or on the warm call that finds it resident.
TEST(CASNsFileIncarnation, NamespaceLifeRefusesARecoveredTerminalLife)
{
    auto backend = std::make_shared<CountingBackend>();
    PoolPtr store = openPoolForTest(backend, /*gc_fold_max_defer_rounds=*/0);
    const Layout & layout = store->layout();
    const RootNamespace ns{kNsString};
    {
        RefOp remove_op;
        remove_op.kind = RefOpKind::RemoveNamespace;
        appendRefLogSeed(*backend, layout, ns, {remove_op});
    }
    writeRecoverableCkptForRawFixture(*backend, layout, ns, RefCkpt{
        .life_epoch = 1,
        .committed_through = RefTxnId{1, 1},
        .checkpoint_snapshot_id = std::nullopt,
        .last_epoch_seal = std::nullopt,
    });
    CasRequests catalog_requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation catalog_op = catalog_requests.admit();
    const CasRefCatalog::Snapshot catalog = CasRefCatalog::read(catalog_op, layout);
    const auto row = std::find_if(catalog.catalog.entries.begin(), catalog.catalog.entries.end(),
        [&](const CatalogEntry & entry) { return entry.ns == ns; });
    ASSERT_NE(row, catalog.catalog.entries.end());
    ASSERT_EQ(row->state, NsState::Live) << "a Removing row would be refused for a different reason";
    const NamespaceLifeId terminal_life = NamespaceLifeId::fromCatalogEntry(row->ns, row->incarnation);

    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { (void)store->namespaceLife(ns); });
    ASSERT_EQ(store->refTableLifeForTest(ns), std::optional<NamespaceLifeId>{terminal_life})
        << "the cold call must have recovered the terminal runtime and left it resident";
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { (void)store->namespaceLife(ns); });
}

/// A presence probe on a `Removing` row leaves a resident terminal runtime with no local removal in
/// progress. Once a GC on another server erases the row, `namespaceLife` must detach that runtime and
/// birth a new life instead of refusing until the runtime is evicted.
TEST(CASNsFileIncarnation, NamespaceLifeDetachesAResidentRemovedLifeWhoseRowIsGone)
{
    auto backend = std::make_shared<CountingBackend>();
    const RootNamespace ns{kNsString};
    PoolPtr owner = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "owner", .gc_fold_max_defer_rounds = 0});
    PoolPtr leader = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "leader", .gc_fold_max_defer_rounds = 0});

    publishWithProductionBirth(leader, ns, "x");
    const NamespaceLifeId removed_life = leader->namespaceLife(ns);
    leader->dropNamespace(ns);
    ASSERT_EQ(owner->refTableRuntimeIdentityForTest(ns), 0u);

    EXPECT_FALSE(owner->namespaceStillLogicallyPresent(ns));
    ASSERT_EQ(owner->refTableLifeForTest(ns), std::optional<NamespaceLifeId>{removed_life})
        << "the probe must have left the removed life's runtime resident";
    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "is Removing in the catalog",
        [&] { (void)owner->namespaceLife(ns); });

    Gc gc(leader, kGcId);
    (void)runRegularRoundReclaiming(gc);
    (void)runRegularRoundReclaiming(gc);
    CasRequests catalog_requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation catalog_op = catalog_requests.admit();
    ASSERT_FALSE(CasRefCatalog::lifeIfCataloged(catalog_op, owner->layout(), ns)) << "the leader must drain the row";
    ASSERT_EQ(owner->refTableLifeForTest(ns), std::optional<NamespaceLifeId>{removed_life})
        << "a remote drain must not have detached the owner's runtime";

    const NamespaceLifeId reborn = owner->namespaceLife(ns);
    EXPECT_NE(reborn.incarnation, removed_life.incarnation);
    EXPECT_EQ(owner->refTableLifeForTest(ns), std::optional<NamespaceLifeId>{reborn});
}

/// A runtime recovered from a `Live` row whose stream already holds the terminal stays open and resident.
/// Once a GC on another server erases the row, `namespaceLife` must detach it and birth a new life.
TEST(CASNsFileIncarnation, NamespaceLifeDetachesAnOpenTerminalLifeWhoseRowIsGone)
{
    auto backend = std::make_shared<CountingBackend>();
    PoolPtr store = openPoolForTest(backend, /*gc_fold_max_defer_rounds=*/0);
    const Layout & layout = store->layout();
    const RootNamespace ns{kNsString};
    {
        RefOp remove_op;
        remove_op.kind = RefOpKind::RemoveNamespace;
        appendRefLogSeed(*backend, layout, ns, {remove_op});
    }
    writeRecoverableCkptForRawFixture(*backend, layout, ns, RefCkpt{
        .life_epoch = 1,
        .committed_through = RefTxnId{1, 1},
        .checkpoint_snapshot_id = std::nullopt,
        .last_epoch_seal = std::nullopt,
    });
    CasRequests catalog_requests = DB::Cas::tests::openRequestsForTest(backend);
    const auto catalog_life = [&]
    {
        CasOperation op = catalog_requests.admit();
        return CasRefCatalog::lifeIfCataloged(op, layout, ns);
    };
    const std::optional<NamespaceLifeId> life = catalog_life();
    ASSERT_TRUE(life);

    expectThrowsCodeWithMessage(DB::ErrorCodes::NETWORK_ERROR, "already removed",
        [&] { (void)store->namespaceLife(ns); });
    ASSERT_EQ(store->refTableLifeForTest(ns), life) << "the cold call must leave the terminal runtime resident";

    {
        CasOperation op = catalog_requests.admit();
        CasRefCatalog::casUpdate(op, layout, [&](const RefCatalog & current)
        {
            RefCatalog next = current;
            for (CatalogEntry & entry : next.entries)
            {
                if (entry.ns == ns && entry.incarnation == life->incarnation)
                {
                    entry.state = NsState::Removing;
                    entry.removal_started_round = 0;
                }
            }
            return next;
        });
    }
    PoolPtr leader = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "leader", .gc_fold_max_defer_rounds = 0});
    Gc gc(leader, kGcId);
    (void)runRegularRoundReclaiming(gc);
    (void)runRegularRoundReclaiming(gc);
    ASSERT_FALSE(catalog_life()) << "the leader must drain the row";
    ASSERT_EQ(store->refTableLifeForTest(ns), life) << "a remote drain must not have detached the runtime";

    const NamespaceLifeId reborn = store->namespaceLife(ns);
    EXPECT_NE(reborn.incarnation, life->incarnation);
    EXPECT_EQ(store->refTableLifeForTest(ns), std::optional<NamespaceLifeId>{reborn});
}

namespace
{

/// Runs GC rounds until the janitor has swept the checkpoint of `life`; false if it never does.
bool runRoundsUntilCheckpointSwept(Gc & gc, CountingBackend & backend, const Layout & layout, const NamespaceLifeId & life)
{
    CasRequests requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation op = requests.admit();
    for (int round = 0; round < 6; ++round)
    {
        if (!op.head(layout.refCkptKey(life), Retry::standard()))
            return true;
        (void)runRegularRoundReclaiming(gc);
    }
    return !op.head(layout.refCkptKey(life), Retry::standard());
}

/// Every key under `life`'s stream and state prefixes.
std::set<String> lifeKeys(CountingBackend & backend, const Layout & layout, const NamespaceLifeId & life)
{
    CasRequests requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation op = requests.admit();
    std::set<String> keys;
    for (const String & prefix : {layout.namespaceStreamPrefix(life), layout.namespaceStatePrefix(life)})
    {
        String cursor;
        for (;;)
        {
            const ListPage page = op.list(prefix, cursor, 1000, Retry::standard());
            for (const ListedKey & listed : page.keys)
                keys.insert(listed.key);
            if (page.next_cursor.empty())
                break;
            cursor = page.next_cursor;
        }
    }
    return keys;
}

}

/// A presence probe admits the `Removing` row after the local drain announced it and before the erase,
/// so its admission sees no retirement. The drain must detach that runtime once its erase lands: its
/// recovery would otherwise find the swept checkpoint and fail on every later `namespaceLife`.
TEST(CASNsFileIncarnation, ProbeAdmittedBetweenTheAnnouncementAndTheEraseIsDetachedByTheDrain)
{
    auto backend = std::make_shared<ParkedAdmissionBackend>();
    const RootNamespace ns{kNsString};
    std::optional<NamespaceLifeId> removed_life;
    {
        PoolPtr writer = openPoolForTest(backend, /*gc_fold_max_defer_rounds=*/0);
        publishWithProductionBirth(writer, ns, "x");
        removed_life = writer->namespaceLife(ns);
        writer->dropNamespace(ns);
    }

    PoolConfig config{.pool_prefix = "p", .server_root_id = "store"};
    config.gc_fold_max_defer_rounds = 0;
    config.recovery_pre_first_request_hook_for_test = [backend_ptr = backend.get()] { backend_ptr->parkHere(); };
    PoolPtr store = Pool::open(backend, std::move(config));
    const Layout & layout = store->layout();
    Gc gc(store, kGcId);
    (void)runRegularRoundReclaiming(gc);
    CasRequests catalog_requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation catalog_op = catalog_requests.admit();
    ASSERT_TRUE(CasRefCatalog::lifeIfCataloged(catalog_op, layout, ns)) << "the terminal fold alone keeps the row";

    std::unique_ptr<ParkedReader> probe;
    bool probe_parked = false;
    backend->catalog_key = layout.refCatalogKey();
    backend->erased_ns = ns.string();
    backend->before_erase_sent = [&]
    {
        auto parked = backend->parked.get_future();
        probe = std::make_unique<ParkedReader>(*backend, [&] { (void)store->namespaceStillLogicallyPresent(ns); });
        probe_parked = parked.wait_for(std::chrono::seconds(60)) == std::future_status::ready;
    };
    ASSERT_TRUE(runRoundsUntilCheckpointSwept(gc, *backend, layout, *removed_life));
    ASSERT_TRUE(probe_parked) << "the probe never parked in its recovery between the announcement and the erase";
    ASSERT_FALSE(CasRefCatalog::lifeIfCataloged(catalog_op, layout, ns));
    EXPECT_NE(store->refTableLifeForTest(ns), removed_life)
        << "the drain must detach the runtime it published no record against";

    backend->releaseOnce();
    probe->join();
    const NamespaceLifeId reborn = store->namespaceLife(ns);
    EXPECT_NE(reborn.incarnation, removed_life->incarnation);
    EXPECT_EQ(store->refTableLifeForTest(ns), std::optional<NamespaceLifeId>{reborn});
}

/// The same parked probe when GC runs on another server: nothing is announced or invalidated here. Its
/// recovery finds the checkpoint swept and the row gone: the probe answers absent and detaches the runtime.
TEST(CASNsFileIncarnation, PresenceProbeAnswersAbsentAndDetachesALifeWhoseRowARemoteDrainErased)
{
    auto backend = std::make_shared<ParkedAdmissionBackend>();
    const RootNamespace ns{kNsString};
    PoolPtr leader = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "leader", .gc_fold_max_defer_rounds = 0});
    publishWithProductionBirth(leader, ns, "x");
    const NamespaceLifeId removed_life = leader->namespaceLife(ns);
    leader->dropNamespace(ns);

    PoolConfig config{.pool_prefix = "p", .server_root_id = "owner"};
    config.gc_fold_max_defer_rounds = 0;
    config.recovery_pre_first_request_hook_for_test = [backend_ptr = backend.get()] { backend_ptr->parkHere(); };
    PoolPtr owner = Pool::open(backend, std::move(config));
    ASSERT_EQ(owner->refTableRuntimeIdentityForTest(ns), 0u);

    auto parked = backend->parked.get_future();
    std::optional<bool> present;
    ParkedReader probe(*backend, [&] { present = owner->namespaceStillLogicallyPresent(ns); });
    ASSERT_EQ(parked.wait_for(std::chrono::seconds(60)), std::future_status::ready) << "the probe never reached its recovery";
    ASSERT_EQ(owner->refTableLifeForTest(ns), std::optional<NamespaceLifeId>{removed_life});

    Gc gc(leader, kGcId);
    ASSERT_TRUE(runRoundsUntilCheckpointSwept(gc, *backend, leader->layout(), removed_life));
    CasRequests catalog_requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation catalog_op = catalog_requests.admit();
    ASSERT_FALSE(CasRefCatalog::lifeIfCataloged(catalog_op, owner->layout(), ns)) << "the leader must drain the row";
    const std::set<String> keys_after_sweep = lifeKeys(*backend, owner->layout(), removed_life);

    backend->releaseOnce();
    probe.join();
    EXPECT_FALSE(probe.error) << "a probe over an erased life must not throw";
    EXPECT_EQ(present, std::optional<bool>{false});
    ASSERT_EQ(owner->refTableLifeForTest(ns), std::nullopt) << "the recovery detaches the removed life";
    EXPECT_EQ(lifeKeys(*backend, owner->layout(), removed_life), keys_after_sweep)
        << "the probe's recovery wrote into the erased life";

    const NamespaceLifeId reborn = owner->namespaceLife(ns);
    EXPECT_NE(reborn.incarnation, removed_life.incarnation);
    EXPECT_EQ(owner->refTableLifeForTest(ns), std::optional<NamespaceLifeId>{reborn});
}

/// The drain announces between the probe's catalog read of a `Removing` row and its runtime
/// insertion. The probe must answer present, its safe direction, rather than throw to `existsDirectory`.
TEST(CASNsFileIncarnation, PresenceProbeAnswersPresentWhenTheDrainAnnouncesDuringItsAdmission)
{
    auto backend = std::make_shared<CountingBackend>();
    const RootNamespace ns{kNsString};
    std::optional<NamespaceLifeId> removed_life;
    {
        PoolPtr writer = openPoolForTest(backend, /*gc_fold_max_defer_rounds=*/0);
        publishWithProductionBirth(writer, ns, "x");
        removed_life = writer->namespaceLife(ns);
        writer->dropNamespace(ns);
    }

    PoolPtr store = openPoolForTest(backend, /*gc_fold_max_defer_rounds=*/0);
    bool announced = false;
    store->setNamespacePresenceProbeAfterFirstReadHookForTest([&]
    {
        store->invalidateRemovedCatalogLife(*removed_life);
        announced = true;
    });

    EXPECT_TRUE(store->namespaceStillLogicallyPresent(ns));
    store->setNamespacePresenceProbeAfterFirstReadHookForTest({});
    ASSERT_TRUE(announced);
    EXPECT_EQ(store->refTableLifeForTest(ns), std::nullopt) << "the refused probe must publish no runtime";
    EXPECT_EQ(store->refNameSlotCountForTest(), 0u) << "and must release its admission";
}

/// A cold writer reads the row `Live`; another server drops the namespace, drains the row and sweeps
/// the life before the writer inserts its runtime. Nothing recorded the retirement here, so the writer
/// publishes a runtime for the swept life. Its write must not land there. The checkpoint is gone here.
TEST(CASNsFileIncarnation, ColdWriterCannotWriteIntoALifeFullySweptByARemoteLeader)
{
    auto backend = std::make_shared<ParkedAdmissionBackend>();
    const RootNamespace ns{kNsString};
    PoolPtr leader = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "leader", .gc_fold_max_defer_rounds = 0});
    publishWithProductionBirth(leader, ns, "x");
    const NamespaceLifeId swept_life = leader->namespaceLife(ns);

    PoolPtr owner = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "owner", .gc_fold_max_defer_rounds = 0});
    ASSERT_EQ(owner->refTableRuntimeIdentityForTest(ns), 0u);
    backend->catalog_key = owner->layout().refCatalogKey();
    backend->park_on_read = 1;
    auto parked = backend->parked.get_future();
    std::optional<NamespaceLifeId> written_life;
    ParkedReader writer(*backend, [&]
    {
        const NamespaceLifeId life = owner->namespaceLife(ns);
        owner->putNamespaceFile(life, kFile, "written\n");
        written_life = life;
    });
    ASSERT_EQ(parked.wait_for(std::chrono::seconds(60)), std::future_status::ready) << "the writer never reached its park";

    leader->dropNamespace(ns);
    Gc gc(leader, kGcId);
    ASSERT_TRUE(runRoundsUntilCheckpointSwept(gc, *backend, leader->layout(), swept_life));
    const std::set<String> keys_after_sweep = lifeKeys(*backend, owner->layout(), swept_life);

    backend->releaseOnce();
    writer.join();
    EXPECT_EQ(written_life, std::nullopt) << "a write was acknowledged into the swept life";
    ASSERT_TRUE(writer.error) << "the writer must be refused";
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { std::rethrow_exception(writer.error); });
    EXPECT_EQ(owner->refTableLifeForTest(ns), std::nullopt) << "the recovery detaches the swept life";
    EXPECT_EQ(lifeKeys(*backend, owner->layout(), swept_life), keys_after_sweep)
        << "an object was written into the swept life";
    CasRequests requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation op = requests.admit();
    EXPECT_FALSE(op.head(owner->layout().namespaceFileKey(swept_life, kFile), Retry::standard()));

    const NamespaceLifeId reborn = owner->namespaceLife(ns);
    EXPECT_NE(reborn.incarnation, swept_life.incarnation);
}

namespace
{

/// Refuses every delete of `kept_key`: a sweep that leaks one object.
class LeakingSweepBackend : public ParkedAdmissionBackend
{
public:
    String kept_key;

    DB::Cas::Backend::RawRemoval remove(const String & key, const String & expected_value,
                                        DB::Cas::TransportAccess & access) override
    {
        /// Not a `Poco::Exception`, so the request engine does not retry it.
        if (!kept_key.empty() && key == kept_key)
            throw std::runtime_error("injected delete failure of " + key);
        return ParkedAdmissionBackend::remove(key, expected_value, access);
    }
};

/// A cold admission on one server is parked after its `park_on_read`-th catalog read, which saw the row
/// `Live`. Another server drops the namespace, drains the row and sweeps the life except its checkpoint, so
/// the recovery of the admission walks an empty stream instead of failing on a missing checkpoint.
struct PartlySweptLife
{
    std::shared_ptr<LeakingSweepBackend> backend = std::make_shared<LeakingSweepBackend>();
    const RootNamespace ns{kNsString};
    PoolPtr leader;
    PoolPtr owner;
    std::optional<NamespaceLifeId> life;
    std::exception_ptr error;

    void run(size_t park_on_read, const std::function<void(Pool &)> & admission)
    {
        leader = Pool::open(backend,
            PoolConfig{.pool_prefix = "p", .server_root_id = "leader", .gc_fold_max_defer_rounds = 0});
        publishWithProductionBirth(leader, ns, "x");
        life = leader->namespaceLife(ns);
        const String ckpt_key = leader->layout().refCkptKey(*life);

        owner = Pool::open(backend,
            PoolConfig{.pool_prefix = "p", .server_root_id = "owner", .gc_fold_max_defer_rounds = 0});
        ASSERT_EQ(owner->refTableRuntimeIdentityForTest(ns), 0u);
        backend->catalog_key = owner->layout().refCatalogKey();
        backend->park_on_read = park_on_read;
        auto parked = backend->parked.get_future();
        ParkedReader parked_admission(*backend, [&] { admission(*owner); });
        ASSERT_EQ(parked.wait_for(std::chrono::seconds(60)), std::future_status::ready)
            << "the admission never reached its park";

        leader->dropNamespace(ns);
        backend->kept_key = ckpt_key;
        Gc gc(leader, kGcId);
        const std::set<String> only_checkpoint{ckpt_key};
        for (int round = 0; round < 6 && lifeKeys(*backend, leader->layout(), *life) != only_checkpoint; ++round)
            (void)runRegularRoundReclaiming(gc);
        ASSERT_EQ(lifeKeys(*backend, leader->layout(), *life), only_checkpoint)
            << "the sweep must delete the stream and leak the checkpoint";
        CasRequests requests = DB::Cas::tests::openRequestsForTest(backend);
        CasOperation op = requests.admit();
        ASSERT_FALSE(CasRefCatalog::lifeIfCataloged(op, leader->layout(), ns)) << "the leader must drain the row";
        const std::optional<CkptSample> ckpt = readCkpt(op, leader->layout(), *life);
        ASSERT_TRUE(ckpt);
        ASSERT_FALSE(ckpt->ckpt.checkpoint_snapshot_id) << "a checkpoint with a base fails the recovery instead";

        backend->releaseOnce();
        parked_admission.join();
        error = parked_admission.error;

        EXPECT_EQ(owner->refTableLifeForTest(ns), std::nullopt) << "the recovery detaches the swept life";
        EXPECT_EQ(lifeKeys(*backend, leader->layout(), *life), only_checkpoint)
            << "an object was written into the swept life";

        const NamespaceLifeId reborn = owner->namespaceLife(ns);
        EXPECT_NE(reborn.incarnation, life->incarnation);
        backend->kept_key.clear();
        EXPECT_TRUE(runRoundsUntilCheckpointSwept(gc, *backend, leader->layout(), *life));
    }
};

}

TEST(CASNsFileIncarnation, ColdWriterCannotWriteIntoALifePartlySweptByARemoteLeader)
{
    PartlySweptLife swept;
    std::optional<NamespaceLifeId> written_life;
    swept.run(/*park_on_read=*/1, [&](Pool & owner)
    {
        const NamespaceLifeId life = owner.namespaceLife(swept.ns);
        owner.putNamespaceFile(life, kFile, "written\n");
        written_life = life;
    });
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(written_life, std::nullopt) << "a write was acknowledged into the swept life";
    ASSERT_TRUE(swept.error) << "the writer must be refused";
    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&] { std::rethrow_exception(swept.error); });
}

TEST(CASNsFileIncarnation, ColdReaderAnswersAbsentForALifePartlySweptByARemoteLeader)
{
    PartlySweptLife swept;
    std::optional<NamespaceLifeId> read_life;
    bool answered = false;
    /// A cold reader reads the catalog twice before it inserts its runtime.
    swept.run(/*park_on_read=*/2, [&](Pool & owner)
    {
        read_life = owner.namespaceFilesLifeIfReadable(swept.ns);
        answered = true;
    });
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_FALSE(swept.error) << "a reader of a removed life must not throw";
    EXPECT_TRUE(answered);
    EXPECT_EQ(read_life, std::nullopt);
}

/// The owner's runtime becomes terminal through a presence probe of the `Removing` row, so its
/// removal-admission flag stays clear. A remote leader drains the row and the runtime is evicted:
/// the eviction must record the retirement from the applied removal alone.
TEST(CASNsFileIncarnation, EvictingARuntimeWhoseRemovalWasAppliedRecordsTheRetirement)
{
    auto backend = std::make_shared<ParkedAdmissionBackend>();
    const RootNamespace ns{kNsString};
    const RootNamespace other{"00/bb@cas@"};
    PoolPtr leader = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "leader", .gc_fold_max_defer_rounds = 0});
    publishWithProductionBirth(leader, ns, "predecessor");
    const NamespaceLifeId retired_life = leader->namespaceLife(ns);

    PoolConfig config{.pool_prefix = "p", .server_root_id = "owner"};
    config.gc_fold_max_defer_rounds = 0;
    config.ref_table_cache_bytes = 1;
    PoolPtr owner = Pool::open(backend, std::move(config));
    backend->catalog_key = owner->layout().refCatalogKey();
    backend->park_on_read = 2;
    auto parked = backend->parked.get_future();
    ParkedReader reader(*backend, [&] { (void)owner->namespaceFilesLifeIfReadable(ns); });
    ASSERT_EQ(parked.wait_for(std::chrono::seconds(60)), std::future_status::ready) << "the reader never reached its park";

    leader->dropNamespace(ns);
    EXPECT_FALSE(owner->namespaceStillLogicallyPresent(ns));
    ASSERT_EQ(owner->refTableLifeForTest(ns), std::optional<NamespaceLifeId>{retired_life})
        << "the probe must have left the terminal runtime resident";
    Gc gc(leader, kGcId);
    (void)runRegularRoundReclaiming(gc);
    (void)runRegularRoundReclaiming(gc);
    CasRequests catalog_requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation catalog_op = catalog_requests.admit();
    ASSERT_FALSE(CasRefCatalog::lifeIfCataloged(catalog_op, owner->layout(), ns)) << "the leader must drain the row";
    const uint64_t retirements_before = owner->refNameRetirementsForTest(ns);

    publishWithProductionBirth(owner, other, "x");
    ASSERT_EQ(owner->refTableRuntimeIdentityForTest(ns), 0u) << "the terminal runtime must have been evicted";
    EXPECT_EQ(owner->refNameRetirementsForTest(ns), retirements_before + 1);

    backend->releaseOnce();
    reader.join();
    expectRefusedAsRetired(reader.error);
    EXPECT_NE(owner->refTableLifeForTest(ns), std::optional<NamespaceLifeId>{retired_life})
        << "a runtime for the retired life was published";
}

/// Two cold admissions of one name share its slot: the first release must keep the slot, and with it
/// the retirement record the second admission is checked against.
TEST(CASNsFileIncarnation, TwoColdAdmissionsOfOneNameShareTheSlotUntilTheLastRelease)
{
    auto backend = std::make_shared<CountingBackend>();
    const RootNamespace ns{kNsString};
    const NamespaceLifeId life = NamespaceLifeId::fromCatalogEntry(ns, UInt128{1});
    PoolPtr cold = openPoolForTest(backend, /*gc_fold_max_defer_rounds=*/0);

    std::optional<CasRefLedger::ColdAdmission> first = cold->beginColdAdmissionForTest(ns);
    std::optional<CasRefLedger::ColdAdmission> second = cold->beginColdAdmissionForTest(ns);
    ASSERT_EQ(cold->refNameSlotCountForTest(), 1u);

    first.reset();
    EXPECT_EQ(cold->refNameSlotCountForTest(), 1u) << "the second admission must keep the slot";
    cold->invalidateRemovedCatalogLife(life);
    EXPECT_EQ(cold->refNameRetirementsForTest(ns), 1u) << "a retirement must still be recorded for the second admission";

    second.reset();
    EXPECT_EQ(cold->refNameSlotCountForTest(), 0u) << "the last release must free the slot";
}

/// A delayed retirement callback for a predecessor arrives while a successor is resident. It must
/// still advance the name's record without detaching the successor.
TEST(CASNsFileIncarnation, RetirementWithASuccessorResidentIsRecorded)
{
    auto backend = std::make_shared<CountingBackend>();
    PoolConfig config{.pool_prefix = "p", .server_root_id = "test"};
    config.gc_fold_max_defer_rounds = 0;
    config.ref_table_cache_bytes = 1;
    PoolPtr store = Pool::open(backend, std::move(config));
    const RootNamespace ns{kNsString};
    const RootNamespace other{"00/bb@cas@"};

    publishWithProductionBirth(store, ns, "predecessor");
    const NamespaceLifeId predecessor = store->namespaceLife(ns);
    store->dropNamespace(ns);
    Gc gc(store, kGcId);
    (void)runRegularRoundReclaiming(gc);
    (void)runRegularRoundReclaiming(gc);

    publishWithProductionBirth(store, ns, "successor");
    const NamespaceLifeId successor = store->namespaceLife(ns);
    ASSERT_NE(successor, predecessor);
    const uint64_t successor_runtime = store->refTableRuntimeIdentityForTest(ns);
    ASSERT_NE(successor_runtime, 0u);
    const uint64_t retirements_before = store->refNameRetirementsForTest(ns);

    store->invalidateRemovedCatalogLife(predecessor);

    EXPECT_EQ(store->refNameRetirementsForTest(ns), retirements_before + 1)
        << "a predecessor's retirement must be recorded even with a successor resident";
    EXPECT_EQ(store->refTableRuntimeIdentityForTest(ns), successor_runtime)
        << "and must not detach the successor";
    EXPECT_EQ(store->namespaceLife(ns), successor);

    /// A 1-byte budget evicts the idle successor when another table is touched.
    publishWithProductionBirth(store, other, "x");
    ASSERT_EQ(store->refTableRuntimeIdentityForTest(ns), 0u) << "the successor must have been evicted";
    EXPECT_EQ(store->refNameSlotCountForTest(), 1u) << "with no admission in flight only the slot of `other` remains";
}

/// The non-minting reader assignment site accepts exactly a catalog `Live` row. `Creating`,
/// `Removing`, and absence neither install a runtime life nor mutate durable catalog/stream state.
TEST(CASNsFileIncarnation, FreshReaderAssignsOnlyLiveCatalogLifeWithoutMutation)
{
    auto backend = std::make_shared<CountingBackend>();
    PoolPtr store = openPoolForTest(backend);
    const Layout & layout = store->layout();
    const RootNamespace creating{"00/creating@cas@"};
    const RootNamespace live{"00/live@cas@"};
    const RootNamespace removing{"00/removing@cas@"};
    const RootNamespace absent{"00/absent@cas@"};
    CasRequests catalog_requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation catalog_op = catalog_requests.admit();

    CasRefCatalog::casAdmitEntry(catalog_op, layout, 1, CatalogEntry{
        .ns = creating,
        .state = NsState::Creating,
        .incarnation = UInt128{31},
        .creator = CreatorFence{.server_root_id = "foreign", .writer_epoch = 7, .fence_generation = 1}});
    CasRefCatalog::casAdmitEntry(catalog_op, layout, 1, CatalogEntry{
        .ns = live, .state = NsState::Live, .incarnation = UInt128{32}});
    CasRefCatalog::casAdmitEntry(catalog_op, layout, 1, CatalogEntry{
        .ns = removing, .state = NsState::Live, .incarnation = UInt128{33}});
    CasRefCatalog::casUpdate(catalog_op, layout, [&](const RefCatalog & current)
    {
        RefCatalog next = current;
        const auto it = std::find_if(next.entries.begin(), next.entries.end(), [&](const CatalogEntry & entry)
        {
            return entry.ns == removing;
        });
        chassert(it != next.entries.end());
        it->state = NsState::Removing;
        it->removal_started_round = 1;
        return next;
    });

    /// Only a `Live` catalog row is readable. Give that exact life the empty checkpoint authority
    /// that production creation publishes; the other rows deliberately remain raw lifecycle states.
    writeRecoverableCkptForRawFixture(*backend, layout, live, RefCkpt{
        .life_epoch = 1,
        .committed_through = std::nullopt,
        .checkpoint_snapshot_id = std::nullopt,
        .last_epoch_seal = std::nullopt,
    });

    backend->resetCounts();
    EXPECT_FALSE(store->namespaceFilesLifeIfReadable(creating));
    EXPECT_FALSE(store->namespaceFilesLifeIfReadable(removing));
    EXPECT_FALSE(store->namespaceFilesLifeIfReadable(absent));
    const std::optional<NamespaceLifeId> readable = store->namespaceFilesLifeIfReadable(live);
    ASSERT_TRUE(readable);
    EXPECT_EQ(readable->incarnation, UInt128{32});

    EXPECT_FALSE(store->refTableLifeForTest(creating));
    EXPECT_FALSE(store->refTableLifeForTest(removing));
    EXPECT_FALSE(store->refTableLifeForTest(absent));
    ASSERT_TRUE(store->refTableLifeForTest(live));
    EXPECT_EQ(store->refTableLifeForTest(live)->incarnation, UInt128{32});
    EXPECT_EQ(backend->putTotal(), 0u);
    EXPECT_EQ(backend->putOverwriteTotal(), 0u);
}

/// A real GC fold records terminal evidence for the previous life while its namespace-file debris
/// remains physically present. Lifecycle completion is therefore independent of `_files` enumeration;
/// the perpetual janitor may reclaim the bytes later without participating in the removal proof.
TEST(CASNsFileIncarnation, RebirthDoesNotWaitForFilesToBeEmpty)
{
    auto backend = std::make_shared<CountingBackend>();
    PoolPtr store = openPoolForTest(backend, /*gc_fold_max_defer_rounds*/ 0);
    const Layout & layout = store->layout();
    const RootNamespace ns{kNsString};

    /// A removed namespace (a bare `remove_namespace` transaction -- no committed refs, so no
    /// owner-removal edge confounds this with an unconditional delete path) whose only surviving
    /// physical objects are namespace files: one flat, one nested in the dedup-log shape.
    {
        RefOp remove_op;
        remove_op.kind = RefOpKind::RemoveNamespace;
        appendRefLogSeed(*backend, layout, ns, {remove_op});
    }
    CasRequests catalog_requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation catalog_op = catalog_requests.admit();
    const NamespaceLifeId life = CasRefCatalog::lifeIfCataloged(catalog_op, layout, ns).value();
    writeRecoverableCkptForRawFixture(*backend, layout, ns, RefCkpt{
        .life_epoch = 1,
        .committed_through = RefTxnId{1, 1},
        .checkpoint_snapshot_id = std::nullopt,
        .last_epoch_seal = std::nullopt,
    });
    const String debris_key = layout.namespaceFileKey(life, kFile);
    catalog_op.create(debris_key, "1\n", Retry::once());
    catalog_op.create(layout.namespaceFileKey(life, "deduplication_logs/deduplication_log_1.txt"), "records", Retry::once());

    Gc gc(store, kGcId);
    gc.runRegularRound();

    /// Folding the terminal records positive evidence on the same life row even though files remain.
    const GcState state = decodeGcState(catalog_op.read(layout.gcStateKey(), Retry::standard())->bytes);
    ASSERT_GT(state.snap_generation, 0u);
    const CasFoldSeal seal = decodeFoldSeal(
        catalog_op.read(layout.foldSealKey(state.snap_generation, state.snap_attempt), Retry::standard())->bytes);
    const auto row_it = seal.ref_lives.find(life.incarnation);
    ASSERT_NE(row_it, seal.ref_lives.end());
    ASSERT_TRUE(row_it->second.cleanup_evidence.has_value());
    EXPECT_EQ(row_it->second.cleanup_evidence->remove_txn_id, (RefTxnId{1, 1}));
    EXPECT_TRUE(catalog_op.head(debris_key, Retry::standard()).has_value())
        << "cleanup evidence does not gate on physical deletion";
}

/// A retirement record is needed only while a cold admission of its name is in flight: a server that
/// creates and drops tables must not keep one per name it ever retired.
TEST(CASNsFileIncarnation, RetirementRecordsDoNotAccumulateAcrossCreateDropCycles)
{
    auto backend = std::make_shared<CountingBackend>();
    PoolPtr store = openPoolForTest(backend, /*gc_fold_max_defer_rounds=*/0);
    CasRequests catalog_requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation catalog_op = catalog_requests.admit();
    Gc gc(store, kGcId);

    for (size_t i = 0; i < 8; ++i)
    {
        const RootNamespace ns{"00/cycle" + std::to_string(i) + "@cas@"};
        publishWithProductionBirth(store, ns, "x");
        store->dropNamespace(ns);
        (void)runRegularRoundReclaiming(gc);
        (void)runRegularRoundReclaiming(gc);
        ASSERT_FALSE(CasRefCatalog::lifeIfCataloged(catalog_op, store->layout(), ns)) << ns.string();
    }

    EXPECT_EQ(store->refNameSlotCountForTest(), 0u);
}

/// A GC leader drains lives of names it never admitted; with no admission of them in flight, it keeps
/// no record of those retirements.
TEST(CASNsFileIncarnation, RemoteLeaderRetirementsLeaveNoRecordWithoutAnAdmission)
{
    auto backend = std::make_shared<CountingBackend>();
    const RootNamespace ns{kNsString};
    PoolPtr writer = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "writer", .gc_fold_max_defer_rounds = 0});
    PoolPtr leader = Pool::open(backend,
        PoolConfig{.pool_prefix = "p", .server_root_id = "leader", .gc_fold_max_defer_rounds = 0});

    publishWithProductionBirth(writer, ns, "x");
    writer->dropNamespace(ns);
    Gc gc(leader, kGcId);
    (void)runRegularRoundReclaiming(gc);
    (void)runRegularRoundReclaiming(gc);
    CasRequests catalog_requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation catalog_op = catalog_requests.admit();
    ASSERT_FALSE(CasRefCatalog::lifeIfCataloged(catalog_op, leader->layout(), ns)) << "the leader must drain the row";

    EXPECT_EQ(leader->refNameSlotCountForTest(), 0u);
}

/// The record of a retirement lives exactly as long as the cold admission that may still publish the
/// retired life.
TEST(CASNsFileIncarnation, ColdAdmissionInFlightKeepsTheRecordAndReleasesIt)
{
    auto backend = std::make_shared<ParkedAdmissionBackend>();
    const RootNamespace ns{kNsString};
    std::optional<NamespaceLifeId> retired_life;
    {
        PoolPtr writer = openPoolForTest(backend, /*gc_fold_max_defer_rounds=*/0);
        publishWithProductionBirth(writer, ns, "predecessor");
        retired_life = writer->namespaceLife(ns);
    }

    PoolPtr store = openPoolForTest(backend, /*gc_fold_max_defer_rounds=*/0);
    const Layout & layout = store->layout();
    ASSERT_EQ(store->refNameSlotCountForTest(), 0u);
    CasRequests catalog_requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation catalog_op = catalog_requests.admit();
    Gc gc(store, kGcId);

    backend->catalog_key = layout.refCatalogKey();
    backend->park_on_read = 2;
    auto parked = backend->parked.get_future();
    ParkedReader reader(*backend, [&] { (void)store->namespaceFilesLifeIfReadable(ns); });
    ASSERT_EQ(parked.wait_for(std::chrono::seconds(60)), std::future_status::ready) << "the reader never reached its park";

    store->dropNamespace(ns);
    (void)runRegularRoundReclaiming(gc);
    (void)runRegularRoundReclaiming(gc);
    ASSERT_FALSE(CasRefCatalog::lifeIfCataloged(catalog_op, layout, ns)) << "the drain must erase the row";
    EXPECT_EQ(store->refNameSlotCountForTest(), 1u) << "the parked admission must keep its name's record";
    EXPECT_GE(store->refNameRetirementsForTest(ns), 1u);

    backend->releaseOnce();
    reader.join();
    expectRefusedAsRetired(reader.error);
    EXPECT_NE(store->refTableLifeForTest(ns), retired_life) << "a runtime for the retired life was published";
    EXPECT_EQ(store->refNameSlotCountForTest(), 0u) << "the refused admission must release the record";

    /// A remount clears the slots while an admission is parked. Its release must leave alone the slot
    /// that a later admission of the same name creates.
    auto remount_backend = std::make_shared<ParkedAdmissionBackend>();
    {
        PoolPtr writer = openPoolForTest(remount_backend, /*gc_fold_max_defer_rounds=*/0);
        publishWithProductionBirth(writer, ns, "live");
    }
    PoolPtr remounted = openPoolForTest(remount_backend, /*gc_fold_max_defer_rounds=*/0);
    remount_backend->catalog_key = remounted->layout().refCatalogKey();
    remount_backend->park_on_read = 2;
    auto remount_parked = remount_backend->parked.get_future();
    ParkedReader older(*remount_backend, [&] { (void)remounted->namespaceFilesLifeIfReadable(ns); });
    ASSERT_EQ(remount_parked.wait_for(std::chrono::seconds(60)), std::future_status::ready)
        << "the reader never reached its park";
    ASSERT_EQ(remounted->refNameSlotCountForTest(), 1u);

    remounted->quiesceRefTablesForRemountForTest();
    ASSERT_EQ(remounted->refNameSlotCountForTest(), 0u);
    std::optional<CasRefLedger::ColdAdmission> newer = remounted->beginColdAdmissionForTest(ns);
    ASSERT_EQ(remounted->refNameSlotCountForTest(), 1u);

    remount_backend->releaseOnce();
    older.join();
    ASSERT_TRUE(older.error) << "an admission from before the remount must be refused";
    try
    {
        std::rethrow_exception(older.error);
    }
    catch (const DB::Exception & e)
    {
        EXPECT_EQ(e.code(), DB::ErrorCodes::NETWORK_ERROR);
        EXPECT_NE(e.message().find("no longer admitted"), String::npos) << e.message();
    }
    EXPECT_EQ(remounted->refNameSlotCountForTest(), 1u)
        << "the older admission must not release the slot of an admission captured after the remount";

    newer.reset();
    EXPECT_EQ(remounted->refNameSlotCountForTest(), 0u);
}

/// Every way a cold admission ends without publishing a runtime gives back what it took.
TEST(CASNsFileIncarnation, AbortedColdAdmissionsReleaseTheirInFlightCount)
{
    auto backend = std::make_shared<CountingBackend>();
    const RootNamespace live{"00/live@cas@"};
    const RootNamespace removing{"00/removing@cas@"};
    const RootNamespace absent{"00/absent@cas@"};
    std::optional<NamespaceLifeId> live_life;
    {
        PoolPtr writer = openPoolForTest(backend);
        publishWithProductionBirth(writer, live, "x");
        live_life = writer->namespaceLife(live);
    }

    PoolPtr store = openPoolForTest(backend);
    CasRequests catalog_requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation catalog_op = catalog_requests.admit();
    CasRefCatalog::casAdmitEntry(catalog_op, store->layout(), 1, CatalogEntry{
        .ns = removing, .state = NsState::Live, .incarnation = UInt128{33}});
    CasRefCatalog::casUpdate(catalog_op, store->layout(), [&](const RefCatalog & current)
    {
        RefCatalog next = current;
        const auto it = std::find_if(next.entries.begin(), next.entries.end(), [&](const CatalogEntry & entry)
        {
            return entry.ns == removing;
        });
        chassert(it != next.entries.end());
        it->state = NsState::Removing;
        it->removal_started_round = 1;
        return next;
    });
    ASSERT_EQ(store->refNameSlotCountForTest(), 0u);

    EXPECT_FALSE(store->namespaceFilesLifeIfReadable(absent));
    EXPECT_EQ(store->refNameSlotCountForTest(), 0u) << "reader on an absent row";

    EXPECT_FALSE(store->namespaceFilesLifeIfReadable(removing));
    EXPECT_EQ(store->refNameSlotCountForTest(), 0u) << "reader on a Removing row";

    EXPECT_FALSE(store->namespaceStillLogicallyPresent(absent));
    EXPECT_EQ(store->refNameSlotCountForTest(), 0u) << "presence probe on an absent row";

    (void)store->dropNamespace(absent);
    EXPECT_EQ(store->refNameSlotCountForTest(), 0u) << "drop of a missing row";

    expectThrowsCode(DB::ErrorCodes::NETWORK_ERROR, [&]
    {
        (void)store->dropNamespace(NamespaceLifeId::fromCatalogEntry(live, live_life->incarnation + 1));
    });
    EXPECT_EQ(store->refNameSlotCountForTest(), 0u) << "drop with an expected incarnation mismatch";

    store->setReadableCatalogAfterObservationHookForTest([] { throw std::runtime_error("injected catalog read failure"); });
    EXPECT_THROW((void)store->namespaceFilesLifeIfReadable(live), std::runtime_error);
    store->setReadableCatalogAfterObservationHookForTest(nullptr);
    EXPECT_EQ(store->refNameSlotCountForTest(), 0u) << "admission that throws after its catalog read";

    EXPECT_EQ(store->namespaceLife(live), *live_life);
    ASSERT_EQ(store->refNameSlotCountForTest(), 1u);
    publishWithProductionBirth(store, live, "y");
    EXPECT_EQ(store->refNameSlotCountForTest(), 1u) << "writer whose runtime is resident";
    /// The resident runtime keeps the slot; only its detach shows whether the writer released its count.
    store->dropNamespace(live);
    Gc gc(store, kGcId);
    (void)runRegularRoundReclaiming(gc);
    (void)runRegularRoundReclaiming(gc);
    ASSERT_FALSE(CasRefCatalog::lifeIfCataloged(catalog_op, store->layout(), live)) << "the drain must erase the row";
    EXPECT_EQ(store->refNameSlotCountForTest(), 0u) << "writer whose runtime is resident, after its detach";
}

/// An admission of predecessor `L1` read its row before the drain; successor `L2` is then published
/// and evicted, leaving no runtime for the name. The released admission must still be refused.
TEST(CASNsFileIncarnation, ColdAdmissionOfAPredecessorIsRefusedAfterItsSuccessorIsEvicted)
{
    auto backend = std::make_shared<ParkedAdmissionBackend>();
    const RootNamespace ns{kNsString};
    const RootNamespace other{"00/bb@cas@"};
    std::optional<NamespaceLifeId> predecessor;
    {
        PoolPtr writer = openPoolForTest(backend, /*gc_fold_max_defer_rounds=*/0);
        publishWithProductionBirth(writer, ns, "predecessor");
        predecessor = writer->namespaceLife(ns);
    }

    PoolConfig config{.pool_prefix = "p", .server_root_id = "owner"};
    config.gc_fold_max_defer_rounds = 0;
    config.ref_table_cache_bytes = 1;
    PoolPtr store = Pool::open(backend, std::move(config));
    const Layout & layout = store->layout();
    CasRequests catalog_requests = DB::Cas::tests::openRequestsForTest(backend);
    CasOperation catalog_op = catalog_requests.admit();

    backend->catalog_key = layout.refCatalogKey();
    backend->park_on_read = 2;
    auto parked = backend->parked.get_future();
    ParkedReader reader(*backend, [&] { (void)store->namespaceFilesLifeIfReadable(ns); });
    ASSERT_EQ(parked.wait_for(std::chrono::seconds(60)), std::future_status::ready) << "the reader never reached its park";

    store->dropNamespace(ns);
    Gc gc(store, kGcId);
    (void)runRegularRoundReclaiming(gc);
    (void)runRegularRoundReclaiming(gc);
    ASSERT_FALSE(CasRefCatalog::lifeIfCataloged(catalog_op, layout, ns)) << "the drain must erase the row";

    publishWithProductionBirth(store, ns, "successor");
    ASSERT_NE(store->namespaceLife(ns), *predecessor);
    /// A 1-byte budget evicts the idle successor when another table is touched.
    publishWithProductionBirth(store, other, "x");
    ASSERT_EQ(store->refTableRuntimeIdentityForTest(ns), 0u) << "the successor must have been evicted";

    backend->releaseOnce();
    reader.join();
    expectRefusedAsRetired(reader.error);
    EXPECT_NE(store->refTableLifeForTest(ns), predecessor) << "a runtime for the predecessor was published";
    EXPECT_EQ(store->refNameSlotCountForTest(), 1u) << "only the slot of the resident `other` remains";
}
