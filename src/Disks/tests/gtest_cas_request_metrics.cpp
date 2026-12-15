#include <gtest/gtest.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInstrumentedBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequestMetrics.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasLayout.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/tests/cas_test_helpers.h>
#include <IO/ReadBufferFromString.h>
#include <Common/DimensionalMetrics.h>
#include <Poco/Exception.h>

#include <map>
#include <set>
#include <tuple>
#include <typeinfo>
#include <utility>
#include <vector>

namespace DB::ErrorCodes
{
extern const int CAS_DELETE_MARKER;
extern const int QUERY_WAS_CANCELLED;
extern const int READONLY;
}

using namespace DB::Cas;
using DB::Cas::tests::openRequestsForTest;

namespace
{

constexpr CasObject kObjects[] = {CasObject::Blob, CasObject::Manifest, CasObject::Ref, CasObject::Intent,
                                  CasObject::ServerRoot, CasObject::GcState, CasObject::Other};
constexpr CasRequest kRequests[] = {CasRequest::Put, CasRequest::CompareAndSwap, CasRequest::Head, CasRequest::Get,
                                    CasRequest::Delete, CasRequest::DeleteBatch, CasRequest::List};
constexpr CasRequestOutcome kOutcomes[] = {CasRequestOutcome::Ok, CasRequestOutcome::Exists, CasRequestOutcome::Conflict,
                                           CasRequestOutcome::Miss, CasRequestOutcome::Error};

/// The (request, outcome) pairs a backend call can end with, by label value.
const std::set<std::pair<String, String>> kPossiblePairs = {
    {"put", "ok"}, {"put", "exists"}, {"put", "error"},
    {"compare_and_swap", "ok"}, {"compare_and_swap", "conflict"}, {"compare_and_swap", "error"},
    {"head", "ok"}, {"head", "miss"}, {"head", "error"},
    {"get", "ok"}, {"get", "miss"}, {"get", "error"},
    {"delete", "ok"}, {"delete", "miss"}, {"delete", "conflict"}, {"delete", "error"},
    {"delete_batch", "ok"}, {"delete_batch", "error"},
    {"list", "ok"}, {"list", "error"},
};

const std::set<String> kObjectLabels = {"blob", "manifest", "ref", "intent", "server_root", "gc_state", "other"};

std::vector<const DimensionalMetrics::MetricFamily *> requestFamilies()
{
    std::vector<const DimensionalMetrics::MetricFamily *> found;
    DimensionalMetrics::Factory::instance().forEachFamily([&](const DimensionalMetrics::MetricFamily & family)
    {
        if (family.getName() == "cas_requests_total")
            found.push_back(&family);
    });
    return found;
}

}

TEST(CASRequestMetrics, ClassifiesEveryKeyFamily)
{
    for (const String prefix : {"", "pool", "x/blobs/pool"})
    {
        SCOPED_TRACE("pool prefix '" + prefix + "'");
        const Layout layout(prefix);
        const BlobRef ref{BlobHashAlgo::CityHash128, BlobDigest::fromU128(UInt128(7))};
        const CanonicalIdentity identity{Dialect::ETag, "616263"};
        const RootNamespace ns{"srv1/tbl"};
        const NamespaceLifeId life = NamespaceLifeId::fromCatalogEntry(ns, UInt128(0x55));
        const ManifestId manifest{ns, ManifestRef{.writer_epoch = 1, .build_sequence = 2, .manifest_ordinal = 3}};
        const auto object = [&](const String & key) { return classifyCasObject(key, prefix); };

        EXPECT_EQ(object(layout.blobKey(ref)), CasObject::Blob);
        EXPECT_EQ(object(layout.blobMetaKey(ref)), CasObject::Blob);
        EXPECT_EQ(object(layout.blobsPrefix()), CasObject::Blob);

        EXPECT_EQ(object(layout.manifestKey(manifest)), CasObject::Manifest);
        EXPECT_EQ(object(layout.casManifestsPrefix()), CasObject::Manifest);
        EXPECT_EQ(object(layout.casManifestsServerPrefix("srv1")), CasObject::Manifest);

        EXPECT_EQ(object(layout.refLogKey(life, RefTxnId{1, 1})), CasObject::Ref);
        EXPECT_EQ(object(layout.refSnapshotKey(life, RefTxnId{1, 1})), CasObject::Ref);
        EXPECT_EQ(object(layout.namespaceStreamRootPrefix()), CasObject::Ref);
        EXPECT_EQ(object(layout.refCkptKey(life)), CasObject::Ref);
        EXPECT_EQ(object(layout.namespaceFileKey(life, "format_version.txt")), CasObject::Ref);
        EXPECT_EQ(object(layout.namespaceStateRootPrefix()), CasObject::Ref);
        EXPECT_EQ(object(layout.mountpointObjectKey("srv1/clickhouse_access_check")), CasObject::Ref);
        EXPECT_EQ(object(layout.rootsPrefix()), CasObject::Ref);

        EXPECT_EQ(object(layout.blobIntentKey(ref, identity)), CasObject::Intent);
        EXPECT_EQ(object(layout.blobIntentsPrefix()), CasObject::Intent);
        EXPECT_EQ(object(layout.blobIntentProbeKey("probe1")), CasObject::Intent);

        EXPECT_EQ(object(layout.ownerKey("srv1")), CasObject::ServerRoot);
        EXPECT_EQ(object(layout.epochKey("srv1")), CasObject::ServerRoot);
        EXPECT_EQ(object(layout.mountKey("srv1")), CasObject::ServerRoot);
        EXPECT_EQ(object(layout.serverRootsPrefix()), CasObject::ServerRoot);

        EXPECT_EQ(object(layout.gcStateKey()), CasObject::GcState);
        EXPECT_EQ(object(layout.gcHbKey()), CasObject::GcState);
        EXPECT_EQ(object(layout.gcMaintenanceStateKey()), CasObject::GcState);
        EXPECT_EQ(object(layout.foldSealKey(4, 5)), CasObject::GcState);
        EXPECT_EQ(object(layout.blobTargetRunKey(4, 5, 6, 7)), CasObject::GcState);
        EXPECT_EQ(object(layout.outcomesKey(4, 5, 6, 7)), CasObject::GcState);
        EXPECT_EQ(object(layout.gcGenPrefix(4)), CasObject::GcState);

        EXPECT_EQ(object(layout.refCatalogKey()), CasObject::Other);
        EXPECT_EQ(object(layout.poolMetaKey()), CasObject::Other);
        EXPECT_EQ(object(prefix + "/_probe/abc"), CasObject::Other);
        EXPECT_EQ(object(layout.stagingKey("srv1", 1, "leaf")), CasObject::Other);
        EXPECT_EQ(object(layout.namespaceRootPrefix()), CasObject::Ref);
        EXPECT_EQ(object(layout.namespaceRootPrefix() + "unknown/key"), CasObject::Ref);
        EXPECT_EQ(object("elsewhere/blobs/ab/abcdef"), CasObject::Other);
    }
}

/// The instrumented backend counts inside its own `catch` blocks; a count that threw would replace the store's answer.
static_assert(noexcept(countCasRequest(CasObject::Blob, CasRequest::Head, CasRequestOutcome::Miss)));

TEST(CASRequestMetrics, CountsACell)
{
    const double before = casRequestCount(CasObject::Blob, CasRequest::Head, CasRequestOutcome::Miss);
    std::vector<double> others_before;
    for (const CasObject object : kObjects)
        for (const CasRequest request : kRequests)
            for (const CasRequestOutcome outcome : kOutcomes)
                others_before.push_back(casRequestCount(object, request, outcome));

    countCasRequest(CasObject::Blob, CasRequest::Head, CasRequestOutcome::Miss);
    countCasRequest(CasObject::Blob, CasRequest::Head, CasRequestOutcome::Miss);

    EXPECT_EQ(casRequestCount(CasObject::Blob, CasRequest::Head, CasRequestOutcome::Miss) - before, 2);
    size_t i = 0;
    for (const CasObject object : kObjects)
        for (const CasRequest request : kRequests)
            for (const CasRequestOutcome outcome : kOutcomes)
            {
                const double delta = casRequestCount(object, request, outcome) - others_before[i++];
                const bool counted = object == CasObject::Blob && request == CasRequest::Head && outcome == CasRequestOutcome::Miss;
                EXPECT_EQ(delta, counted ? 2 : 0) << int(object) << " " << int(request) << " " << int(outcome);
            }
}

TEST(CASRequestMetrics, FamilyIsACounterWithThreeLabels)
{
    initCasRequestMetrics();
    initCasRequestMetrics();
    const auto families = requestFamilies();
    ASSERT_EQ(families.size(), 1u);
    EXPECT_EQ(families.front()->getTypeString(), "counter");
    EXPECT_EQ(families.front()->getLabels(), (DimensionalMetrics::Labels{"object", "request", "outcome"}));
    EXPECT_FALSE(families.front()->getDocumentation().empty());
}

TEST(CASRequestMetrics, CreatesOnlyCellsThatCanOccur)
{
    countCasRequest(CasObject::Blob, CasRequest::Put, CasRequestOutcome::Exists);
    const auto families = requestFamilies();
    ASSERT_EQ(families.size(), 1u);

    std::set<std::tuple<String, String, String>> expected;
    for (const String & object : kObjectLabels)
        for (const auto & [request, outcome] : kPossiblePairs)
            expected.emplace(object, request, outcome);

    bool found_counted = false;
    families.front()->forEachMetric([&](const DimensionalMetrics::LabelValues & labels, const DimensionalMetrics::Metric &)
    {
        ASSERT_EQ(labels.size(), 3u);
        const std::tuple<String, String, String> cell{labels[0], labels[1], labels[2]};
        EXPECT_TRUE(expected.contains(cell)) << labels[0] << " " << labels[1] << " " << labels[2];
        found_counted |= cell == std::tuple<String, String, String>{"blob", "put", "exists"};
    });
    EXPECT_TRUE(found_counted);
}

/// No other test of the binary counts this cell, and the family is process-wide.
TEST(CASRequestMetrics, CellAppearsAtFirstCount)
{
    const auto has_cell = []
    {
        const auto families = requestFamilies();
        EXPECT_EQ(families.size(), 1u);
        bool found = false;
        families.front()->forEachMetric([&](const DimensionalMetrics::LabelValues & labels, const DimensionalMetrics::Metric &)
        {
            found |= labels == DimensionalMetrics::LabelValues{"server_root", "delete_batch", "error"};
        });
        return found;
    };

    initCasRequestMetrics();
    /// A repeat in one process finds the cell the first run created.
    if (has_cell())
        GTEST_SKIP() << "the cell was created by an earlier run in this process";
    EXPECT_FALSE(has_cell());
    EXPECT_EQ(casRequestCount(CasObject::ServerRoot, CasRequest::DeleteBatch, CasRequestOutcome::Error), 0);
    EXPECT_FALSE(has_cell()) << "reading a cell must not create it";

    countCasRequest(CasObject::ServerRoot, CasRequest::DeleteBatch, CasRequestOutcome::Error);
    EXPECT_TRUE(has_cell());
    EXPECT_EQ(casRequestCount(CasObject::ServerRoot, CasRequest::DeleteBatch, CasRequestOutcome::Error), 1);
}

namespace
{

using Cell = std::tuple<CasObject, CasRequest, CasRequestOutcome>;

/// Every cell of the family, read at construction; `delta` answers the change since.
class Snapshot
{
public:
    Snapshot()
    {
        for (const CasObject object : kObjects)
            for (const CasRequest request : kRequests)
                for (const CasRequestOutcome outcome : kOutcomes)
                    cells[{object, request, outcome}] = casRequestCount(object, request, outcome);
    }

    double delta(CasObject object, CasRequest request, CasRequestOutcome outcome) const
    {
        return casRequestCount(object, request, outcome) - cells.at({object, request, outcome});
    }

    /// The change of every outcome of `request` on `object`, summed.
    double requestDelta(CasObject object, CasRequest request) const
    {
        double sum = 0;
        for (const CasRequestOutcome outcome : kOutcomes)
            sum += delta(object, request, outcome);
        return sum;
    }

    /// The change of every cell of `object`, summed.
    double objectDelta(CasObject object) const
    {
        double sum = 0;
        for (const CasRequest request : kRequests)
            for (const CasRequestOutcome outcome : kOutcomes)
                sum += delta(object, request, outcome);
        return sum;
    }

private:
    std::map<Cell, double> cells;
};

const Layout kLayout{"p"};
const BlobRef kRef{BlobHashAlgo::CityHash128, BlobDigest::fromU128(UInt128(7))};

/// An instrumented in-memory backend with an admitted operation.
struct Instrumented
{
    std::shared_ptr<InMemoryBackend> inner = std::make_shared<InMemoryBackend>();
    std::shared_ptr<InstrumentedBackend> backend = std::make_shared<InstrumentedBackend>(inner, kLayout.poolPrefix());
    CasRequests requests = openRequestsForTest(backend);
    CasOperation op = requests.admit();
};

/// Wraps the decorator and records the exception each `head` saw leave it, so a test can compare it with the one the
/// inner backend threw.
class RecordingOuterBackend final : public Backend
{
public:
    explicit RecordingOuterBackend(BackendPtr inner_) : inner(std::move(inner_)) {}

    std::optional<RawMeta> head(const String & key, TransportAccess & access) override
    {
        try
        {
            return inner->head(key, access);
        }
        catch (const Poco::Exception & e)
        {
            seen.push_back({&typeid(e), e.code(), e.message()});
            throw;
        }
    }

    std::optional<Raw> read(const String & key, TransportAccess & access) override { return inner->read(key, access); }
    RawListPage list(const String & prefix, const String & cursor, size_t limit, TransportAccess & access) override
    {
        return inner->list(prefix, cursor, limit, access);
    }
    RawRemoval remove(const String & key, const String & expected_value, TransportAccess & access) override
    {
        return inner->remove(key, expected_value, access);
    }
    std::expected<String, RawConflict> write(const String & key, const String & bytes,
                                             const std::optional<String> & expected_value, TransportAccess & access) override
    {
        return inner->write(key, bytes, expected_value, access);
    }
    std::unique_ptr<DB::ReadBuffer> stream(const String & key, TransportAccess & access) override { return inner->stream(key, access); }
    void publish(const BlobPublishRequest & request, TransportAccess & access) override { inner->publish(request, access); }
    void removeManyWriteOnce(const std::vector<WriteOnceKey> & keys, TransportAccess & access) override
    {
        inner->removeManyWriteOnce(keys, access);
    }
    Dialect dialect() const override { return inner->dialect(); }
    bool supportsListTokens() const override { return inner->supportsListTokens(); }

    struct Seen
    {
        const std::type_info * type;
        int code;
        String message;
    };
    std::vector<Seen> seen;

private:
    BackendPtr inner;
};

/// `head` of a blob key through the decorator, with the inner backend armed to throw `error`.
void expectThrownHeadPassesUnchanged(const Poco::Exception & error, std::exception_ptr armed)
{
    auto inner = std::make_shared<InMemoryBackend>();
    auto outer = std::make_shared<RecordingOuterBackend>(std::make_shared<InstrumentedBackend>(inner, kLayout.poolPrefix()));
    CasRequests requests = openRequestsForTest(outer);
    CasOperation op = requests.admit();
    const String key = kLayout.blobKey(kRef);
    inner->failNextHeadWith(key, std::move(armed));

    const Snapshot before;
    EXPECT_ANY_THROW(op.head(key, Retry::once()));

    ASSERT_EQ(outer->seen.size(), 1u);
    EXPECT_EQ(*outer->seen.front().type, typeid(error));
    EXPECT_EQ(outer->seen.front().code, error.code());
    EXPECT_EQ(outer->seen.front().message, error.message());
    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::Head, CasRequestOutcome::Error), 1);
    EXPECT_EQ(before.objectDelta(CasObject::Blob), 1);
}

BlobPublishRequest publication(String destination_key, String payload)
{
    return BlobPublishRequest{
        .destination_key = std::move(destination_key),
        .publication = StreamingBlobPublication{
            .payload_size = payload.size(),
            .fresh_envelope = "fresh",
            .open_payload = [payload] { return std::make_unique<DB::ReadBufferFromOwnString>(payload); },
            .expected_ref = DB::Cas::tests::idOf(payload)}};
}

}

TEST(CASRequestMetrics, PutCreateThenExists)
{
    Instrumented f;
    const String key = kLayout.blobKey(kRef);
    const Snapshot before;
    ASSERT_TRUE(std::holds_alternative<Committed>(f.op.create(key, "payload", Retry::once())));
    ASSERT_TRUE(std::holds_alternative<Conflict>(f.op.create(key, "payload", Retry::once())));

    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::Put, CasRequestOutcome::Ok), 1);
    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::Put, CasRequestOutcome::Exists), 1);
    EXPECT_EQ(before.requestDelta(CasObject::Blob, CasRequest::Put), 2);
    EXPECT_EQ(before.requestDelta(CasObject::Blob, CasRequest::CompareAndSwap), 0);
}

TEST(CASRequestMetrics, CompareAndSwapOkAndConflict)
{
    Instrumented f;
    const String key = kLayout.gcStateKey();
    const WriteResult created = f.op.create(key, "g1", Retry::once());
    ASSERT_TRUE(std::holds_alternative<Committed>(created));
    const Etag first = std::get<Committed>(created).etag;

    const Snapshot before;
    ASSERT_TRUE(std::holds_alternative<Committed>(f.op.replace(key, "g2", first, Retry::once())));
    ASSERT_TRUE(std::holds_alternative<Conflict>(f.op.replace(key, "g3", first, Retry::once())));

    EXPECT_EQ(before.delta(CasObject::GcState, CasRequest::CompareAndSwap, CasRequestOutcome::Ok), 1);
    EXPECT_EQ(before.delta(CasObject::GcState, CasRequest::CompareAndSwap, CasRequestOutcome::Conflict), 1);
    EXPECT_EQ(before.delta(CasObject::GcState, CasRequest::Put, CasRequestOutcome::Ok), 0);
    EXPECT_EQ(before.requestDelta(CasObject::GcState, CasRequest::CompareAndSwap), 2);
    EXPECT_EQ(before.objectDelta(CasObject::Blob), 0);
}

TEST(CASRequestMetrics, HeadHitAndMiss)
{
    Instrumented f;
    const String key = kLayout.blobKey(kRef);
    ASSERT_TRUE(std::holds_alternative<Committed>(f.op.create(key, "payload", Retry::once())));

    const Snapshot before;
    EXPECT_TRUE(f.op.head(key, Retry::once()).has_value());
    EXPECT_FALSE(f.op.head(kLayout.blobKey(BlobRef{BlobHashAlgo::CityHash128, BlobDigest::fromU128(UInt128(8))}),
                           Retry::once()).has_value());

    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::Head, CasRequestOutcome::Ok), 1);
    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::Head, CasRequestOutcome::Miss), 1);
    EXPECT_EQ(before.objectDelta(CasObject::Blob), 2);
}

TEST(CASRequestMetrics, GetHitMissAndStream)
{
    Instrumented f;
    const CanonicalIdentity identity{Dialect::ETag, "616263"};
    const String key = kLayout.blobIntentKey(kRef, identity);
    ASSERT_TRUE(std::holds_alternative<Committed>(f.op.create(key, "x", Retry::once())));

    const Snapshot before;
    EXPECT_TRUE(f.op.read(key, Retry::once()).has_value());
    EXPECT_NE(f.op.stream(key, Retry::once()), nullptr);
    EXPECT_FALSE(f.op.read(kLayout.blobIntentKey(kRef, CanonicalIdentity{Dialect::ETag, "646566"}), Retry::once()).has_value());

    EXPECT_EQ(before.delta(CasObject::Intent, CasRequest::Get, CasRequestOutcome::Ok), 2);
    EXPECT_EQ(before.delta(CasObject::Intent, CasRequest::Get, CasRequestOutcome::Miss), 1);
    EXPECT_EQ(before.objectDelta(CasObject::Intent), 3);
}

TEST(CASRequestMetrics, StreamOfAbsentKeyIsAMiss)
{
    Instrumented f;
    const Snapshot before;
    EXPECT_EQ(f.op.stream(kLayout.foldSealKey(1, 1), Retry::once()), nullptr);
    EXPECT_EQ(before.delta(CasObject::GcState, CasRequest::Get, CasRequestOutcome::Miss), 1);
    EXPECT_EQ(before.delta(CasObject::GcState, CasRequest::Get, CasRequestOutcome::Ok), 0);
}

TEST(CASRequestMetrics, ConditionalDeleteAnswers)
{
    Instrumented f;
    const String key = kLayout.gcHbKey();
    const Etag first = std::get<Committed>(f.op.create(key, "hb1", Retry::once())).etag;
    const Etag second = std::get<Committed>(f.op.replace(key, "hb2", first, Retry::once())).etag;

    const Snapshot before;
    EXPECT_EQ(f.op.remove(key, first, Retry::once()), Removal::Mismatch);
    EXPECT_EQ(f.op.remove(key, second, Retry::once()), Removal::Removed);
    EXPECT_EQ(f.op.remove(key, second, Retry::once()), Removal::Gone);

    EXPECT_EQ(before.delta(CasObject::GcState, CasRequest::Delete, CasRequestOutcome::Conflict), 1);
    EXPECT_EQ(before.delta(CasObject::GcState, CasRequest::Delete, CasRequestOutcome::Ok), 1);
    EXPECT_EQ(before.delta(CasObject::GcState, CasRequest::Delete, CasRequestOutcome::Miss), 1);
}

TEST(CASRequestMetrics, DeleteMarkerIsOk)
{
    Instrumented f;
    const String key = kLayout.gcHbKey();
    const Etag etag = std::get<Committed>(f.op.create(key, "hb", Retry::once())).etag;
    f.inner->setSimulateDeleteMarkers(true);

    const Snapshot before;
    EXPECT_EQ(DB::Cas::tests::exceptionCodeOf([&] { f.op.remove(key, etag, Retry::once()); }), DB::ErrorCodes::CAS_DELETE_MARKER);
    EXPECT_EQ(before.delta(CasObject::GcState, CasRequest::Delete, CasRequestOutcome::Ok), 1);
    EXPECT_EQ(before.delta(CasObject::GcState, CasRequest::Delete, CasRequestOutcome::Error), 0);
}

TEST(CASRequestMetrics, BatchDeleteOneKindAndMixed)
{
    Instrumented f;
    const RootNamespace ns{"test/aa@cas@"};
    std::vector<WriteOnceKey> manifests;
    for (uint32_t ordinal = 1; ordinal <= 3; ++ordinal)
    {
        manifests.push_back(kLayout.writeOnceManifestKey(ManifestId{ns, ManifestRef{.writer_epoch = 1, .build_sequence = 1, .manifest_ordinal = ordinal}}));
        ASSERT_TRUE(std::holds_alternative<Committed>(f.op.create(manifests.back().str(), "m", Retry::once())));
    }
    const NamespaceLifeId life = NamespaceLifeId::fromCatalogEntry(ns, UInt128(0x55));
    std::vector<WriteOnceKey> mixed = manifests;
    mixed.push_back(kLayout.writeOnceRefLogKey(life, RefTxnId{1, 1}));

    const Snapshot before;
    f.op.removeManyWriteOnce(manifests, Retry::once());
    EXPECT_EQ(before.delta(CasObject::Manifest, CasRequest::DeleteBatch, CasRequestOutcome::Ok), 1);
    EXPECT_EQ(before.delta(CasObject::Other, CasRequest::DeleteBatch, CasRequestOutcome::Ok), 0);

    f.op.removeManyWriteOnce(mixed, Retry::once());
    EXPECT_EQ(before.delta(CasObject::Manifest, CasRequest::DeleteBatch, CasRequestOutcome::Ok), 1);
    EXPECT_EQ(before.delta(CasObject::Ref, CasRequest::DeleteBatch, CasRequestOutcome::Ok), 0);
    EXPECT_EQ(before.delta(CasObject::Other, CasRequest::DeleteBatch, CasRequestOutcome::Ok), 1);
}

TEST(CASRequestMetrics, ConditionalBatchDeleteIsOneRequest)
{
    Instrumented f;
    f.inner->pinConditionalBatchDeleteSupport(true);
    const String first_key = kLayout.blobKey(kRef);
    const Etag first_token = std::get<Committed>(f.op.create(first_key, "payload", Retry::once())).etag;
    const String second_key = kLayout.blobKey(BlobRef{BlobHashAlgo::CityHash128, BlobDigest::fromU128(UInt128(8))});
    const Etag second_token = std::get<Committed>(f.op.create(second_key, "payload", Retry::once())).etag;

    const Snapshot before;
    f.op.removeManyByConditional({{first_key, first_token}, {second_key, second_token}}, Retry::once());
    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::DeleteBatch, CasRequestOutcome::Ok), 1);
    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::DeleteBatch, CasRequestOutcome::Error), 0);
    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::Delete, CasRequestOutcome::Ok), 0);
}

namespace
{

/// A conditional batch backend whose answer is scripted: it throws what `failure` holds, or answers normally.
class ScriptedBatchBackend final : public InMemoryBackend
{
public:
    std::exception_ptr failure;

    std::vector<RawBatchRemoveResult> removeManyIfTokensMatch(
        const std::vector<RawConditionalRemove> & removals, TransportAccess & access) override
    {
        if (failure)
            std::rethrow_exception(failure);
        return InMemoryBackend::removeManyIfTokensMatch(removals, access);
    }
};

struct ScriptedBatchFixture
{
    std::shared_ptr<ScriptedBatchBackend> inner = std::make_shared<ScriptedBatchBackend>();
    std::shared_ptr<InstrumentedBackend> backend = std::make_shared<InstrumentedBackend>(inner, kLayout.poolPrefix());
    CasRequests requests = openRequestsForTest(backend);
    CasOperation op = requests.admit();
    String first_key = kLayout.blobKey(kRef);
    String second_key = kLayout.blobKey(BlobRef{BlobHashAlgo::CityHash128, BlobDigest::fromU128(UInt128(8))});
    /// `Etag` has no default state: each token is minted by the create it belongs to.
    Etag first_token = std::get<Committed>(op.create(first_key, "payload", Retry::once())).etag;
    Etag second_token = std::get<Committed>(op.create(second_key, "payload", Retry::once())).etag;

    ScriptedBatchFixture()
    {
        inner->pinConditionalBatchDeleteSupport(true);
    }
};

}

TEST(CASRequestMetrics, ConditionalBatchDeleteCountsOneOkWhateverEachKeyAnswered)
{
    ScriptedBatchFixture f;
    /// The first key changes after its token was read, so the batch answers it as a mismatch.
    ASSERT_TRUE(std::holds_alternative<Committed>(f.op.replace(f.first_key, "changed", f.first_token, Retry::once())));

    const Snapshot before;
    f.op.removeManyByConditional({{f.first_key, f.first_token}, {f.second_key, f.second_token}}, Retry::once());
    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::DeleteBatch, CasRequestOutcome::Ok), 1);
    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::DeleteBatch, CasRequestOutcome::Error), 0);
    EXPECT_EQ(before.requestDelta(CasObject::Blob, CasRequest::DeleteBatch), 1);
}

TEST(CASRequestMetrics, ConditionalBatchDeleteThatThrowsCountsOneError)
{
    ScriptedBatchFixture f;
    f.inner->failure = std::make_exception_ptr(Poco::TimeoutException("injected batch delete timeout"));

    const Snapshot before;
    bool threw = false;
    try
    {
        f.op.removeManyByConditional({{f.first_key, f.first_token}, {f.second_key, f.second_token}}, Retry::once());
    }
    catch (...)
    {
        threw = true;
    }
    EXPECT_TRUE(threw);
    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::DeleteBatch, CasRequestOutcome::Error), 1);
    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::DeleteBatch, CasRequestOutcome::Ok), 0);
    EXPECT_EQ(before.requestDelta(CasObject::Blob, CasRequest::DeleteBatch), 1);
}

TEST(CASRequestMetrics, ConditionalBatchDeleteMarkerCountsOneOk)
{
    ScriptedBatchFixture f;
    f.inner->failure = std::make_exception_ptr(
        Backend::BatchDeleteMarker(DB::Exception(DB::ErrorCodes::CAS_DELETE_MARKER, "injected delete marker"), {}));

    const Snapshot before;
    DB::Cas::tests::expectThrowsCode(DB::ErrorCodes::CAS_DELETE_MARKER, [&]
    {
        f.op.removeManyByConditional({{f.first_key, f.first_token}, {f.second_key, f.second_token}}, Retry::once());
    });
    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::DeleteBatch, CasRequestOutcome::Ok), 1);
    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::DeleteBatch, CasRequestOutcome::Error), 0);
    EXPECT_EQ(before.requestDelta(CasObject::Blob, CasRequest::DeleteBatch), 1);
}

TEST(CASRequestMetrics, ListPage)
{
    Instrumented f;
    ASSERT_TRUE(std::holds_alternative<Committed>(f.op.create(kLayout.blobKey(kRef), "payload", Retry::once())));
    const Snapshot before;
    EXPECT_EQ(f.op.list(kLayout.blobsPrefix(), "", 10, Retry::once()).keys.size(), 1u);
    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::List, CasRequestOutcome::Ok), 1);
}

TEST(CASRequestMetrics, PublishCountsAsPut)
{
    Instrumented f;
    const Snapshot before;
    f.op.publish(publication(kLayout.blobKey(kRef), "payload"), Retry::once());
    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::Put, CasRequestOutcome::Ok), 1);
    EXPECT_EQ(before.objectDelta(CasObject::Blob), 1);
}

TEST(CASRequestMetrics, RefusedWriteIsAnError)
{
    Instrumented f;
    const String key = kLayout.blobKey(kRef);
    f.inner->failNextWriteWith(key, std::make_exception_ptr(DB::Exception(DB::ErrorCodes::READONLY, "read-only store")));

    const Snapshot before;
    EXPECT_TRUE(std::holds_alternative<Refused>(f.op.create(key, "payload", Retry::once())));
    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::Put, CasRequestOutcome::Error), 1);
    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::Put, CasRequestOutcome::Ok), 0);
    EXPECT_EQ(before.objectDelta(CasObject::Blob), 1);
}

TEST(CASRequestMetrics, ThrownHeadReachesTheCallerUnchanged)
{
    const Poco::TimeoutException error("injected head timeout");
    expectThrownHeadPassesUnchanged(error, std::make_exception_ptr(error));
}

TEST(CASRequestMetrics, CancelledCallIsAnError)
{
    const DB::Exception error(DB::ErrorCodes::QUERY_WAS_CANCELLED, "injected cancellation");
    expectThrownHeadPassesUnchanged(error, std::make_exception_ptr(error));
}

TEST(CASRequestMetrics, FailedAttemptThenSuccess)
{
    Instrumented f;
    const String key = kLayout.blobKey(kRef);
    f.inner->failNextWriteWith(key, std::make_exception_ptr(Poco::TimeoutException("injected put timeout")));

    const Snapshot before;
    EXPECT_TRUE(std::holds_alternative<Committed>(f.op.create(key, "payload", Retry::standard())));
    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::Put, CasRequestOutcome::Error), 1);
    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::Put, CasRequestOutcome::Ok), 1);
    EXPECT_EQ(before.requestDelta(CasObject::Blob, CasRequest::Put), 2);
}

/// An admin tool opens a second handle on the pool's own backend; the requests it sends must be counted once.
TEST(CASRequestMetrics, ReopeningThePoolBackendDoesNotWrapItAgain)
{
    auto backend = std::make_shared<InMemoryBackend>();
    auto first = Pool::open(backend, PoolConfig{.pool_prefix = "p", .server_root_id = "first"});
    const BackendPtr counted = first->poolBackendPtr();
    auto second = Pool::open(counted, PoolConfig{.pool_prefix = "p", .server_root_id = "second"});
    EXPECT_EQ(second->poolBackendPtr().get(), counted.get());
}

TEST(CASRequestMetrics, TwoPoolsShareOneFamily)
{
    auto first_backend = std::make_shared<InMemoryBackend>();
    auto second_backend = std::make_shared<InMemoryBackend>();
    auto first = Pool::open(first_backend, PoolConfig{.pool_prefix = "p1", .server_root_id = "test"});
    auto second = Pool::open(second_backend, PoolConfig{.pool_prefix = "p2", .server_root_id = "test"});
    ASSERT_EQ(requestFamilies().size(), 1u);

    const Snapshot before;
    CasOperation first_op = first->mountRequests().admit();
    CasOperation second_op = second->mountRequests().admit();
    EXPECT_FALSE(first_op.head(first->layout().blobKey(kRef), Retry::once()).has_value());
    EXPECT_FALSE(second_op.head(second->layout().blobKey(kRef), Retry::once()).has_value());

    EXPECT_EQ(before.delta(CasObject::Blob, CasRequest::Head, CasRequestOutcome::Miss), 2);
    EXPECT_EQ(before.objectDelta(CasObject::Blob), 2);
    EXPECT_EQ(requestFamilies().size(), 1u);
}
