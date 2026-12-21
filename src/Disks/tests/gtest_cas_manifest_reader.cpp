#include <gtest/gtest.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasManifestReader.h>
#include "cas_test_helpers.h"

#include <Poco/Exception.h>

#include <utility>

namespace DB
{
namespace ErrorCodes
{
    extern const int CORRUPTED_DATA;
    extern const int FILE_DOESNT_EXIST;
    extern const int NETWORK_ERROR;
}
}

using namespace DB::Cas;

using DB::Cas::tests::CountingBackend;
using DB::Cas::tests::FakeClock;
using DB::Cas::tests::expectThrowsCode;

namespace
{

CasRequests makeRequests(BackendPtr backend, FakeClock & clock, Fence fence = Fence::open())
{
    return CasRequests(std::move(backend), std::move(fence), clock.nowFn(), clock.sleepFn(), nullptr, DB::Cas::kDefaultRequestWindowMs);
}

}

TEST(CASManifestReader, MissingManifestThrowsFileDoesntExist)
{
    FakeClock clock;
    auto backend = std::make_shared<CountingBackend>();
    Layout layout("pool");
    PoolMeta meta;
    CasEventSink sink;
    auto requests = makeRequests(backend, clock);
    CasManifestReader reader(requests, layout, meta, sink, /*manifest_decode_cache_bytes=*/0);

    const ManifestId id{RootNamespace("t"), ManifestRef{1, 1, 1}};

    /// A live ref naming a missing manifest body is INV-NO-DANGLE: never a substituted empty
    /// manifest, always the fail-closed exception -- and this must hold over the migrated
    /// `CasOperation`-based read exactly as it did over the raw backend call.
    expectThrowsCode(DB::ErrorCodes::FILE_DOESNT_EXIST, [&] { (void)reader.readManifest(id); });
    EXPECT_EQ(backend->getCount(layout.manifestKey(id)), 1u);
}

/// The row of a failed read is written best-effort: a sink that throws must not replace the failure the caller sees.
TEST(CASManifestReader, FailureSurvivesAThrowingSink)
{
    FakeClock clock;
    auto backend = std::make_shared<CountingBackend>();
    Layout layout("pool");
    PoolMeta meta;
    size_t deliveries = 0;
    CasEventSink sink([&](CasEvent)
    {
        ++deliveries;
        throw DB::Exception(DB::ErrorCodes::NETWORK_ERROR, "injected audit sink failure");
    });
    auto requests = makeRequests(backend, clock);
    CasManifestReader reader(requests, layout, meta, sink, /*manifest_decode_cache_bytes=*/0);

    const ManifestId absent{RootNamespace("t"), ManifestRef{1, 1, 1}};
    expectThrowsCode(DB::ErrorCodes::FILE_DOESNT_EXIST, [&] { (void)reader.readManifest(absent); });
    EXPECT_EQ(deliveries, 1u) << "positive control: the sink was reached";

    const ManifestId malformed{RootNamespace("t"), ManifestRef{1, 1, 2}};
    {
        DB::Cas::tests::OperationForTest op(*backend);
        ASSERT_TRUE(std::holds_alternative<Committed>((*op).create(layout.manifestKey(malformed), "not a manifest", Retry::once())));
    }
    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { (void)reader.readManifest(malformed); });
    EXPECT_EQ(deliveries, 2u) << "positive control: the sink was reached";
}

/// `attempts` counts the `GET`s of the read that failed, including the ones that timed out before the answer.
TEST(CASManifestReader, FailedReadRowCarriesAttempts)
{
    FakeClock clock;
    auto backend = std::make_shared<CountingBackend>();
    Layout layout("pool");
    PoolMeta meta;
    std::vector<CasEvent> rows;
    CasEventSink sink([&](CasEvent event) { rows.push_back(std::move(event)); });
    auto requests = makeRequests(backend, clock);
    CasManifestReader reader(requests, layout, meta, sink, /*manifest_decode_cache_bytes=*/0);

    const ManifestId absent{RootNamespace("t"), ManifestRef{1, 1, 1}};
    expectThrowsCode(DB::ErrorCodes::FILE_DOESNT_EXIST, [&] { (void)reader.readManifest(absent); });
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].event_type, CasLogEventType::ManifestRead);
    EXPECT_EQ(rows[0].attempts, std::optional<UInt64>(1));

    const ManifestId malformed{RootNamespace("t"), ManifestRef{1, 1, 2}};
    {
        DB::Cas::tests::OperationForTest op(*backend);
        ASSERT_TRUE(std::holds_alternative<Committed>((*op).create(layout.manifestKey(malformed), "not a manifest", Retry::once())));
    }
    backend->failNextReadWith(
        layout.manifestKey(malformed), std::make_exception_ptr(Poco::TimeoutException("the read timed out")));
    expectThrowsCode(DB::ErrorCodes::CORRUPTED_DATA, [&] { (void)reader.readManifest(malformed); });
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(rows[1].attempts, std::optional<UInt64>(2));
}
