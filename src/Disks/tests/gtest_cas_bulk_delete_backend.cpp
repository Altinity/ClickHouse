#include <gtest/gtest.h>

#include "config.h"

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInstrumentedBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasObjectStorageBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasThrottlingBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasLayout.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/ObjectStorages/StoredObject.h>
#include <Disks/tests/cas_test_helpers.h>
#include <Common/ProfileEvents.h>

/// `removeManyWriteOnce` deletes up to 1000 write-once keys in one request with no precondition:
/// an absent key is success, a present one is gone afterwards, and every backend honours the same
/// fault knobs the single-key delete has.

namespace ProfileEvents
{
    extern const Event CASBulkDeleteRequests;
    extern const Event CASManifestDelete;
    extern const Event CASRootDelete;
}

namespace DB::ErrorCodes
{
    extern const int CAS_DELETE_MARKER;
    extern const int NOT_IMPLEMENTED;
}

using namespace DB::Cas;
using DB::Cas::tests::expectThrowsCode;
using DB::Cas::tests::openRequestsForTest;

namespace
{

const Layout kLayout{"p"};
const RootNamespace kNs{"test/aa@cas@"};

ManifestId manifest(uint32_t ordinal)
{
    return ManifestId{kNs, ManifestRef{.writer_epoch = 1, .build_sequence = 1, .manifest_ordinal = ordinal}};
}

/// Three manifest keys with bodies and one that was never written.
struct Keys
{
    std::vector<WriteOnceKey> present;
    WriteOnceKey absent;
};

Keys seed(CasOperation & op)
{
    Keys keys{.present = {}, .absent = kLayout.writeOnceManifestKey(manifest(4))};
    for (uint32_t ordinal = 1; ordinal <= 3; ++ordinal)
    {
        const WriteOnceKey key = kLayout.writeOnceManifestKey(manifest(ordinal));
        EXPECT_TRUE(std::holds_alternative<Committed>(op.create(key.str(), "body-" + std::to_string(ordinal), Retry::once())));
        keys.present.push_back(key);
    }
    return keys;
}

}

TEST(CASBulkDeleteBackend, InMemoryDeletesPresentKeysAndTreatsAbsentAsSuccess)
{
    auto backend = std::make_shared<InMemoryBackend>();
    CasRequests requests = openRequestsForTest(backend);
    CasOperation op = requests.admit();
    Keys keys = seed(op);
    std::vector<WriteOnceKey> batch = keys.present;
    batch.push_back(keys.absent);

    op.removeManyWriteOnce(batch, Retry::once());

    for (const WriteOnceKey & key : batch)
        EXPECT_FALSE(op.head(key.str(), Retry::once()).has_value()) << key.str();
    EXPECT_EQ(backend->bulkRemoveCalls(), 1u);
}

TEST(CASBulkDeleteBackend, InMemoryHeldDeletesLandLater)
{
    auto backend = std::make_shared<InMemoryBackend>();
    CasRequests requests = openRequestsForTest(backend);
    CasOperation op = requests.admit();
    Keys keys = seed(op);

    backend->setHoldDeletes(true);
    op.removeManyWriteOnce(keys.present, Retry::once());
    for (const WriteOnceKey & key : keys.present)
        EXPECT_TRUE(op.head(key.str(), Retry::once()).has_value()) << "held, not landed: " << key.str();
    while (backend->pendingDeletes() > 0)
        backend->landPendingDelete(0);
    for (const WriteOnceKey & key : keys.present)
        EXPECT_FALSE(op.head(key.str(), Retry::once()).has_value()) << key.str();
}

TEST(CASBulkDeleteBackend, InMemoryArmedFailureFiresOnceAndTheHookRunsBeforeTheDeletes)
{
    auto backend = std::make_shared<InMemoryBackend>();
    CasRequests requests = openRequestsForTest(backend);
    CasOperation op = requests.admit();
    Keys keys = seed(op);

    size_t hook_runs = 0;
    backend->onBeforeBulkRemove([&] { ++hook_runs; });
    backend->failNextBulkRemoveWith(std::make_exception_ptr(Poco::TimeoutException("injected")));

    op.removeManyWriteOnce(keys.present, Retry::standard());   /// the engine reissues the chunk
    EXPECT_EQ(backend->bulkRemoveCalls(), 2u);
    EXPECT_EQ(hook_runs, 1u) << "the hook runs on the attempt that deletes, not on the refused one";
    for (const WriteOnceKey & key : keys.present)
        EXPECT_FALSE(op.head(key.str(), Retry::once()).has_value()) << key.str();
}

TEST(CASBulkDeleteBackend, InstrumentedCountsOneRequestAndOneDeletePerKeyClass)
{
    auto inner = std::make_shared<InMemoryBackend>();
    auto backend = std::make_shared<InstrumentedBackend>(inner, kLayout.poolPrefix());
    CasRequests requests = openRequestsForTest(backend);
    CasOperation op = requests.admit();
    Keys keys = seed(op);
    const NamespaceLifeId life = NamespaceLifeId::fromCatalogEntry(kNs, DB::UInt128(0x55));
    const WriteOnceKey log = kLayout.writeOnceRefLogKey(life, RefTxnId{1, 1});
    ASSERT_TRUE(std::holds_alternative<Committed>(op.create(log.str(), "log", Retry::once())));

    const auto requests_before = ProfileEvents::global_counters[ProfileEvents::CASBulkDeleteRequests];
    const auto manifest_before = ProfileEvents::global_counters[ProfileEvents::CASManifestDelete];
    const auto root_before = ProfileEvents::global_counters[ProfileEvents::CASRootDelete];

    std::vector<WriteOnceKey> batch = keys.present;
    batch.push_back(log);
    op.removeManyWriteOnce(batch, Retry::once());

    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASBulkDeleteRequests] - requests_before, 1u);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASManifestDelete] - manifest_before, 3u);
    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASRootDelete] - root_before, 1u);
}

TEST(CASConditionalBatchDeleteBackend, InstrumentedBackendForwardsMultiKeyConditionalRemove)
{
    auto inner = std::make_shared<InMemoryBackend>();
    inner->pinConditionalBatchDeleteSupport(true);
    auto backend = std::make_shared<InstrumentedBackend>(inner, kLayout.poolPrefix());
    CasRequests requests = openRequestsForTest(backend);
    CasOperation op = requests.admit();
    const String first_key = "p/conditional/instrumented/first";
    const String second_key = "p/conditional/instrumented/second";
    const Etag first_token = std::get<Committed>(op.create(first_key, "v1", Retry::once())).etag;
    const Etag second_token = std::get<Committed>(op.create(second_key, "v1", Retry::once())).etag;

    EXPECT_EQ(backend->conditionalBatchDeleteKeyLimit(), kBulkDeleteMaxKeys);
    const std::vector<Removal> results = op.removeManyByConditional(
        {{first_key, first_token}, {second_key, second_token}}, Retry::once());

    EXPECT_EQ(results, (std::vector<Removal>{Removal::Removed, Removal::Removed}));
    EXPECT_FALSE(op.head(first_key, Retry::once()).has_value());
    EXPECT_FALSE(op.head(second_key, Retry::once()).has_value());
}

/// A reply that deletes the requested keys and reports a delete marker on another key still counts those deletes.
TEST(CASConditionalBatchDeleteBackend, InstrumentedBackendCountsTheDeletesOfAReplyWithAMarkerOnAnotherKey)
{
    class MarkerOnOtherKeyBackend final : public InMemoryBackend
    {
    public:
        std::vector<RawBatchRemoveResult> removeManyIfTokensMatch(
            const std::vector<RawConditionalRemove> & removals, TransportAccess & access) override
        {
            std::vector<RawBatchRemoveResult> answers = InMemoryBackend::removeManyIfTokensMatch(removals, access);
            throw DeleteMarkerOnOtherKey(
                DB::Exception(DB::ErrorCodes::CAS_DELETE_MARKER, "injected delete marker on 'foreign'"), std::move(answers));
        }
    };
    auto inner = std::make_shared<MarkerOnOtherKeyBackend>();
    inner->pinConditionalBatchDeleteSupport(true);
    auto backend = std::make_shared<InstrumentedBackend>(inner, kLayout.poolPrefix());
    CasRequests requests = openRequestsForTest(backend);
    CasOperation op = requests.admit();
    const Keys keys = seed(op);
    std::vector<ConditionalRemove> removals;
    for (const WriteOnceKey & key : keys.present)
    {
        const auto meta = op.head(key.str(), Retry::once());
        ASSERT_TRUE(meta.has_value());
        removals.push_back({key.str(), meta->etag});
    }
    const auto manifest_before = ProfileEvents::global_counters[ProfileEvents::CASManifestDelete];

    expectThrowsCode(DB::ErrorCodes::CAS_DELETE_MARKER, [&] { op.removeManyByConditional(removals, Retry::once()); });

    EXPECT_EQ(ProfileEvents::global_counters[ProfileEvents::CASManifestDelete] - manifest_before, keys.present.size());
    for (const WriteOnceKey & key : keys.present)
        EXPECT_FALSE(op.head(key.str(), Retry::once()).has_value()) << key.str();
}

#if USE_AWS_S3
TEST(CASBulkDeleteBackend, ThrottlingBackendForwardsStorageLimit)
{
    auto inner = std::make_shared<DB::Cas::tests::BatchCapabilityBackend>();
    inner->setStorageLimit(250);
    ThrottlingBackend backend(inner, ThrottlingBackend::Mode::FirstPerKey, 1, 429);
    EXPECT_EQ(backend.bulkDeleteKeyLimit(), 250u);
}

TEST(CASBulkDeleteBackend, ThrottlingRefusesTheChunkOnceAndTheEngineReissuesIt)
{
    auto inner = std::make_shared<InMemoryBackend>();
    auto backend = std::make_shared<ThrottlingBackend>(inner, ThrottlingBackend::Mode::FirstPerKey, 1, 429);
    CasRequests requests = openRequestsForTest(backend);
    CasOperation op = requests.admit();
    /// Seeded under `Retry::standard()`: the FirstPerKey refusal on each key's own create is an
    /// AMBIGUOUS attempt the engine must reissue to land at all, which only a reissuable policy grants.
    std::vector<WriteOnceKey> present;
    for (uint32_t ordinal = 1; ordinal <= 3; ++ordinal)
    {
        const WriteOnceKey key = kLayout.writeOnceManifestKey(manifest(ordinal));
        ASSERT_TRUE(std::holds_alternative<Committed>(op.create(key.str(), "body-" + std::to_string(ordinal), Retry::standard())));
        present.push_back(key);
    }
    /// the FirstPerKey refusal is spent on these keys' writes above; the bulk delete's own request
    /// each key names is the SECOND request naming it and passes unrefused.
    op.removeManyWriteOnce(present, Retry::standard());
    for (const WriteOnceKey & key : present)
        EXPECT_FALSE(op.head(key.str(), Retry::once()).has_value()) << key.str();
    EXPECT_GE(backend->refusals(present.front().str()), 1u);
}
#endif

#if USE_AWS_S3
TEST(CASBulkDeleteBackend, EmulatedModeDeletesUnderTheEmulationLockAndForgetsTheTokens)
{
    auto storage = DB::Cas::tests::makeLocalObjectStorageForTest();
    auto backend = std::make_shared<ObjectStorageBackend>(storage, ObjectStorageBackend::Mode::EmulatedSingleProcess);
    CasRequests requests = openRequestsForTest(backend);
    CasOperation op = requests.admit();
    Keys keys = seed(op);
    std::vector<WriteOnceKey> batch = keys.present;
    batch.push_back(keys.absent);

    op.removeManyWriteOnce(batch, Retry::once());

    for (const WriteOnceKey & key : batch)
        EXPECT_FALSE(op.head(key.str(), Retry::once()).has_value()) << key.str();
    /// A recreate at a deleted key must mint a fresh incarnation, which is what the token bookkeeping
    /// after a delete exists for.
    EXPECT_TRUE(std::holds_alternative<Committed>(op.create(keys.present.front().str(), "again", Retry::once())));
}

TEST(CASBulkDeleteBackend, LocalObjectStorageRefusesTheProfileOverload)
{
    auto storage = DB::Cas::tests::makeLocalObjectStorageForTest();
    DB::StoredObjects objects{DB::StoredObject("p/anything")};
    expectThrowsCode(DB::ErrorCodes::NOT_IMPLEMENTED, [&]
    {
        storage->removeObjectsIfExistUnderProfile(objects, DB::ObjectStorageControlRequest{
            .profile = DB::ObjectStorageRetryProfile::SingleAttempt, .attempt_timeout_ms = 1000});
    });
}
#endif

TEST(CASBulkDeleteBackend, InMemoryStorageLimitDefaultsToTheCasMaximum)
{
    InMemoryBackend backend;
    EXPECT_EQ(backend.bulkDeleteKeyLimit(), kBulkDeleteMaxKeys);
}

TEST(CASBulkDeleteBackend, PoolWrappedBackendForwardsStorageLimit)
{
    auto backend = std::make_shared<DB::Cas::tests::BatchCapabilityBackend>();
    backend->setStorageLimit(250);
    auto store = DB::Cas::tests::openPoolForTest(backend, /*gc_fold_max_defer_rounds=*/ 0);
    ASSERT_NE(dynamic_cast<InstrumentedBackend *>(store->poolBackendPtr().get()), nullptr)
        << "the pool must wrap its backend, or this test proves nothing about the decorator";
    EXPECT_EQ(store->poolBackendPtr()->bulkDeleteKeyLimit(), 250u);
    Gc gc(store, DB::UInt128{1});
    EXPECT_EQ(gc.bulkDeleteChunkKeys(), 250u);
}

TEST(CASBulkDeleteBackend, GcChunkIsTheSmallerOfSettingAndStorageLimit)
{
    auto backend = std::make_shared<DB::Cas::tests::BatchCapabilityBackend>();
    backend->setStorageLimit(700);
    auto store = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "test", .gc_bulk_delete_chunk_keys = 300});
    EXPECT_EQ(Gc(store, DB::UInt128{1}).bulkDeleteChunkKeys(), 300u);
    backend->setBatchDeleteSupported(false);
    EXPECT_EQ(Gc(store, DB::UInt128{1}).bulkDeleteChunkKeys(), 1u);
}

TEST(CASBulkDeleteBackend, ZeroStorageLimitClampsGcChunkToOneKey)
{
    auto backend = std::make_shared<DB::Cas::tests::BatchCapabilityBackend>();
    backend->setStorageLimit(0);
    auto store = DB::Cas::tests::openPoolForTest(backend, 0);
    EXPECT_EQ(Gc(store, DB::UInt128{1}).bulkDeleteChunkKeys(), 1u);
}
