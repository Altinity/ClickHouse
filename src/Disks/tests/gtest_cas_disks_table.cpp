#include <gtest/gtest.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/ObjectStorages/Local/LocalObjectStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>
#include <Disks/tests/cas_killable_query.h>
#include <Disks/tests/cas_enum_column_check.h>
#include <Disks/tests/cas_test_helpers.h>
#include <Storages/System/StorageSystemCasDisks.h>
#include <base/defines.h>
#include <base/scope_guard.h>
#include <Common/Exception.h>

#include <Common/ProfileEvents.h>
#include <Common/tests/gtest_global_context.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <map>
#include <set>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "config.h"
#if USE_AWS_S3
#include <IO/S3Common.h>
#include <aws/s3/S3Errors.h>
#endif

namespace ProfileEvents
{
extern const Event CASFsckRunsFailed;
extern const Event OverflowThrow;
}

namespace DB::ErrorCodes
{
extern const int CORRUPTED_DATA;
extern const int LOGICAL_ERROR;
extern const int NOT_IMPLEMENTED;
extern const int QUERY_WAS_CANCELLED;
extern const int TIMEOUT_EXCEEDED;
}

namespace DB::ContentAddressedSetting
{
extern const ContentAddressedSettingsString staging_backend;
extern const ContentAddressedSettingsUInt64 gc_shards;
}

using namespace DB;
using DB::Cas::PoolLifecycle;

namespace
{

const std::string kSrid = "test";

std::shared_ptr<ContentAddressedMetadataStorage> makeStorage(const ObjectStoragePtr & object_storage, bool staging_s3 = false)
{
    static std::atomic<uint64_t> counter{0};
    const auto scratch = std::filesystem::temp_directory_path()
        / ("cas_disks_table_scratch_" + std::to_string(::getpid()) + "_" + std::to_string(counter.fetch_add(1)));
    auto settings = Cas::tests::makeSettingsForTest(kSrid, scratch);
    if (staging_s3)
    {
        settings[ContentAddressedSetting::staging_backend] = "s3";
        settings.validate();
    }
    return Cas::tests::ownedByDirectory(
        std::make_shared<ContentAddressedMetadataStorage>(object_storage, "pool", "srv1", "", nullptr, settings), scratch);
}

std::shared_ptr<ContentAddressedMetadataStorage> openStorage(bool start = true)
{
    auto storage = makeStorage(Cas::tests::makeLocalObjectStorageForTest());
    if (start)
        storage->startup();
    return storage;
}

/// A local object storage whose listings fail on request, as a store that refuses mid-scan.
class ListingRefusingObjectStorage : public LocalObjectStorage
{
public:
    using LocalObjectStorage::LocalObjectStorage;

    void listObjects(const std::string & path, RelativePathsWithMetadata & children, size_t max_keys) const override
    {
#if USE_AWS_S3
        if (on_listing)
            on_listing();
        /// A refusal is a definitive answer; a transport error would be retried until the request window ends.
        if (refuse_listings)
            throw S3Exception("injected listing refusal", Aws::S3::S3Errors::ACCESS_DENIED, "AccessDenied");
#endif
        LocalObjectStorage::listObjects(path, children, max_keys);
    }

    std::atomic<bool> refuse_listings{false};
    /// Runs before every listing; may throw to stand in for a store attempt that fails with a chosen code.
    std::function<void()> on_listing;
};

/// The row `system.cas_disks` writes for a snapshot, by column name.
std::map<String, Field> tableRow(const CasDiskSnapshot & snapshot)
{
    const ColumnsDescription description = StorageSystemCasDisks::getColumnsDescription();
    MutableColumns columns;
    for (const auto & column : description)
        columns.push_back(column.type->createColumn());
    StorageSystemCasDisks::appendRow(columns, "ca", snapshot);

    std::map<String, Field> row;
    size_t i = 0;
    for (const auto & column : description)
    {
        EXPECT_EQ(columns[i]->size(), 1u) << column.name;
        row[column.name] = (*columns[i])[0];
        ++i;
    }
    return row;
}

struct ReadOnlyMount
{
    ObjectStoragePtr writable_storage;
    std::shared_ptr<ContentAddressedMetadataStorage> storage;
};

/// A read-only mount over a pool that a writable mount bootstrapped and left.
ReadOnlyMount openReadOnlyOverBootstrappedBacking()
{
    auto writable_storage = Cas::tests::makeLocalObjectStorageForTest();
    const std::string root = writable_storage->getCommonKeyPrefix();
    {
        auto writer = makeStorage(writable_storage);
        writer->startup();
        writer->shutdown();
    }
    LocalObjectStorageSettings read_only_settings("test", root, /*read_only_=*/true);
    auto storage = makeStorage(std::make_shared<LocalObjectStorage>(std::move(read_only_settings)));
    storage->startup();
    return {std::move(writable_storage), std::move(storage)};
}

/// A fixed boot clock and a no-op retry sleep: the lease arithmetic of the tests below is exact.
struct PoolFixture
{
    std::shared_ptr<Cas::InMemoryBackend> backend = std::make_shared<Cas::InMemoryBackend>();
    Cas::PoolPtr store;
    String mount_key;
    static constexpr uint64_t boot_ms = 100;

    explicit PoolFixture(const String & prefix)
    {
        backend->setAttemptTimeoutMs(10);
        store = Cas::Pool::open(backend, Cas::PoolConfig{
            .pool_prefix = prefix,
            .server_root_id = kSrid,
            .mount_lease_ttl_ms = std::chrono::milliseconds(1000),
            .cas_request_budget = Cas::CasRequestBudget{.attempt_timeout_ms = 10, .lease_safety_margin_ms = 20, .connect_timeout_cap_ms = std::nullopt},
            .boot_ms_fn = [] { return boot_ms; },
            .retry_sleep_fn = [](uint64_t) {},
        });
        mount_key = store->layout().mountKey(kSrid);
    }

    /// Room one write and the safety margin need before the deadline.
    uint64_t closingMs() const
    {
        return 2 * store->poolConfig().cas_request_budget.attemptEnvelopeMs() + store->poolConfig().cas_request_budget.lease_safety_margin_ms;
    }
};

}

TEST(CASDisksTable, ColumnsAndEnumNumbersAreFixed)
{
    const std::vector<std::pair<String, String>> expected = {
        {"disk_name", "LowCardinality(String)"},
        {"pool_id", "String"},
        {"server_root_id", "LowCardinality(String)"},
        {"state",
            "Enum8('Live' = 0, 'WritesPaused' = 1, 'IdentityLost' = 2, 'PoolReplaced' = 3, 'PoolForgotten' = 4, "
            "'Constructing' = 5, 'Shutdown' = 6)"},
        {"state_detail", "String"},
        {"non_live_start_time", "Nullable(DateTime)"},
        {"is_read_only", "UInt8"},
        {"writer_epoch", "Nullable(UInt64)"},
        {"write_admission_remaining_milliseconds", "Nullable(UInt64)"},
        {"lease_renewal_state", "LowCardinality(String)"},
        {"is_lease_renewal_in_progress", "UInt8"},
        {"lease_renewal_attempts", "UInt64"},
        {"last_lease_renewal_error", "String"},
        {"namespaces_wedged", "UInt64"},
    };

    std::vector<std::pair<String, String>> actual;
    for (const auto & column : StorageSystemCasDisks::getColumnsDescription())
        actual.emplace_back(column.name, column.type->getName());
    EXPECT_EQ(actual, expected);
}

TEST(CASDisksTable, EveryStateEnumeratorIsAValueOfItsColumn)
{
    const ColumnsDescription columns = StorageSystemCasDisks::getColumnsDescription();
    DB::Cas::tests::expectEnum8CoversEnumerators<CasDiskState>(columns.get("state").type);
}

TEST(CASDisksTable, RowCarriesTheNumbersAndNullsOfItsSnapshot)
{
    CasDiskSnapshot snapshot;
    snapshot.pool_id = "pool-1";
    snapshot.server_root_id = "root-1";
    snapshot.state = CasDiskState::PoolForgotten;
    snapshot.state_detail = "gone";
    snapshot.non_live_start_time = 1700000000;
    snapshot.is_read_only = true;
    snapshot.writer_epoch = 77;
    snapshot.write_admission_remaining_milliseconds = 0;
    snapshot.lease_renewal_state = Cas::RenewalDriverState::Parked;
    snapshot.is_lease_renewal_in_progress = true;
    snapshot.lease_renewal_attempts = 3;
    snapshot.last_lease_renewal_error = "PUT k: transport Timeout";
    snapshot.namespaces_wedged = 2;

    const auto row = tableRow(snapshot);
    EXPECT_EQ(row.at("disk_name"), Field("ca"));
    EXPECT_EQ(row.at("pool_id"), Field("pool-1"));
    EXPECT_EQ(row.at("server_root_id"), Field("root-1"));
    EXPECT_EQ(row.at("state"), Field(static_cast<Int8>(CasDiskState::PoolForgotten)));
    EXPECT_EQ(row.at("state_detail"), Field("gone"));
    EXPECT_EQ(row.at("non_live_start_time"), Field(UInt64{1700000000}));
    EXPECT_EQ(row.at("is_read_only"), Field(UInt64{1}));
    EXPECT_EQ(row.at("writer_epoch"), Field(UInt64{77}));
    EXPECT_EQ(row.at("write_admission_remaining_milliseconds"), Field(UInt64{0})) << "0 is a value, not NULL";
    EXPECT_EQ(row.at("lease_renewal_state"), Field("Parked"));
    EXPECT_EQ(row.at("is_lease_renewal_in_progress"), Field(UInt64{1}));
    EXPECT_EQ(row.at("lease_renewal_attempts"), Field(UInt64{3}));
    EXPECT_EQ(row.at("last_lease_renewal_error"), Field("PUT k: transport Timeout"));
    EXPECT_EQ(row.at("namespaces_wedged"), Field(UInt64{2}));

    const auto empty_row = tableRow(CasDiskSnapshot{});
    EXPECT_TRUE(empty_row.at("non_live_start_time").isNull());
    EXPECT_TRUE(empty_row.at("writer_epoch").isNull());
    EXPECT_TRUE(empty_row.at("write_admission_remaining_milliseconds").isNull());
    EXPECT_EQ(empty_row.at("lease_renewal_state"), Field("Dormant"));
    EXPECT_EQ(empty_row.at("state"), Field(static_cast<Int8>(CasDiskState::Constructing)));
}

TEST(CASDisksTable, DiskThatNeverMountedHasARow)
{
    const auto storage = openStorage(/*start=*/false);

    const CasDiskSnapshot snapshot = storage->diskSnapshot();
    EXPECT_EQ(snapshot.state, CasDiskState::Constructing);
    EXPECT_TRUE(snapshot.pool_id.empty());
    EXPECT_EQ(snapshot.server_root_id, kSrid);
    EXPECT_FALSE(snapshot.non_live_start_time.has_value());
    EXPECT_FALSE(snapshot.writer_epoch.has_value());
    EXPECT_FALSE(snapshot.write_admission_remaining_milliseconds.has_value());
    EXPECT_EQ(snapshot.lease_renewal_state, Cas::RenewalDriverState::Dormant);
    EXPECT_EQ(snapshot.namespaces_wedged, 0u);
    EXPECT_EQ(tableRow(snapshot).at("state"), Field(static_cast<Int8>(CasDiskState::Constructing)));
}

TEST(CASDisksTable, DiskWhoseStartupFailedHasARowAndNoException)
{
    /// Explicit S3 staging needs a native same-store copy, which the local object storage lacks.
    const auto storage = makeStorage(Cas::tests::makeLocalObjectStorageForTest(), /*staging_s3=*/true);
    Cas::tests::expectThrowsCode(ErrorCodes::NOT_IMPLEMENTED, [&] { storage->startup(); });

    CasDiskSnapshot snapshot;
    ASSERT_NO_THROW(snapshot = storage->diskSnapshot());
    EXPECT_EQ(snapshot.state, CasDiskState::Constructing);
    EXPECT_TRUE(snapshot.pool_id.empty());
    EXPECT_EQ(snapshot.server_root_id, kSrid);
}

TEST(CASDisksTable, LiveDiskShowsItsWriterAndItsAdmissionBudget)
{
    const auto storage = openStorage();
    SCOPE_EXIT({ storage->shutdown(); });

    const CasDiskSnapshot snapshot = storage->diskSnapshot();
    EXPECT_EQ(snapshot.state, CasDiskState::Live);
    EXPECT_TRUE(snapshot.state_detail.empty());
    EXPECT_FALSE(snapshot.non_live_start_time.has_value()) << "a live disk has no non-live start";
    EXPECT_FALSE(snapshot.is_read_only);
    ASSERT_TRUE(snapshot.writer_epoch.has_value());
    EXPECT_NE(*snapshot.writer_epoch, 0u);
    ASSERT_TRUE(snapshot.write_admission_remaining_milliseconds.has_value());
    EXPECT_GT(*snapshot.write_admission_remaining_milliseconds, 0u);
    EXPECT_FALSE(snapshot.is_lease_renewal_in_progress);
    EXPECT_EQ(snapshot.pool_id, storage->getPoolUUID());
    EXPECT_FALSE(snapshot.pool_id.empty());
}

TEST(CASDisksTable, DiskWithTooLittleLeaseLeftIsWritesPausedUntilRenewed)
{
    const auto storage = openStorage();
    SCOPE_EXIT({ storage->shutdown(); });
    const auto pool = storage->store();

    pool->setMountDeadline(pool->bootMsNow() + 3'000);
    const CasDiskSnapshot paused = storage->diskSnapshot();
    EXPECT_TRUE(pool->mayMutate()) << "the deadline has not passed";
    EXPECT_EQ(paused.state, CasDiskState::WritesPaused);
    EXPECT_EQ(tableRow(paused).at("state"), Field(static_cast<Int8>(CasDiskState::WritesPaused)));
    EXPECT_EQ(tableRow(paused).at("state_detail"),
        Field("the remaining mount lease is too short for a write; writes resume when a renewal restores it"));
    EXPECT_TRUE(paused.non_live_start_time.has_value());
    EXPECT_EQ(paused.write_admission_remaining_milliseconds, std::optional<uint64_t>(0));
    EXPECT_TRUE(paused.writer_epoch.has_value());

    pool->setMountDeadline(pool->bootMsNow() + 60'000);
    const CasDiskSnapshot renewed = storage->diskSnapshot();
    EXPECT_EQ(renewed.state, CasDiskState::Live);
    EXPECT_EQ(tableRow(renewed).at("state"), Field(static_cast<Int8>(CasDiskState::Live)));
    EXPECT_TRUE(renewed.state_detail.empty());
    EXPECT_FALSE(renewed.non_live_start_time.has_value());
}

TEST(CASDisksTable, LostLeaseIsWritesPaused)
{
    const auto storage = openStorage();
    SCOPE_EXIT({ storage->shutdown(); });
    const auto pool = storage->store();

    pool->setLifecycleForTest(PoolLifecycle::TransientNotLive);
    const CasDiskSnapshot snapshot = storage->diskSnapshot();
    EXPECT_EQ(snapshot.state, CasDiskState::WritesPaused);
    EXPECT_EQ(tableRow(snapshot).at("state"), Field(static_cast<Int8>(CasDiskState::WritesPaused)));
    EXPECT_EQ(tableRow(snapshot).at("state_detail"),
        Field("the mount lease was lost and the server is remounting; writes resume when the remount succeeds"));
    EXPECT_TRUE(snapshot.non_live_start_time.has_value());

    pool->setLifecycleForTest(PoolLifecycle::Live);
    EXPECT_TRUE(storage->diskSnapshot().state_detail.empty());
}

TEST(CASDisksTable, IdentityLostDiskHasItsCauseAndNoAdmissionBudget)
{
    const auto storage = openStorage();
    const auto pool = storage->store();

    pool->setLifecycleForTest(PoolLifecycle::IdentityLost);
    const CasDiskSnapshot snapshot = storage->diskSnapshot();
    EXPECT_EQ(snapshot.state, CasDiskState::IdentityLost);
    EXPECT_EQ(tableRow(snapshot).at("state"), Field(static_cast<Int8>(CasDiskState::IdentityLost)));
    EXPECT_NE(snapshot.state_detail.find("identity lost"), std::string::npos) << snapshot.state_detail;
    EXPECT_TRUE(snapshot.non_live_start_time.has_value());
    EXPECT_FALSE(snapshot.write_admission_remaining_milliseconds.has_value()) << "no write is admitted in a terminal state";
    EXPECT_TRUE(snapshot.writer_epoch.has_value()) << "the incarnation still has its epoch";
    EXPECT_EQ(snapshot.pool_id, storage->getPoolUUID());
}

TEST(CASDisksTable, DiskOfAReplacedPoolIsPoolReplacedWithItsCause)
{
    const auto storage = openStorage();
    const auto pool = storage->store();

    pool->setLifecycleForTest(PoolLifecycle::VanishedReplaced);
    const CasDiskSnapshot snapshot = storage->diskSnapshot();
    EXPECT_EQ(snapshot.state, CasDiskState::PoolReplaced);
    EXPECT_EQ(tableRow(snapshot).at("state"), Field(static_cast<Int8>(CasDiskState::PoolReplaced)));
    EXPECT_NE(snapshot.state_detail.find("replaced by a foreign pool"), std::string::npos) << snapshot.state_detail;
    EXPECT_TRUE(snapshot.non_live_start_time.has_value());
    EXPECT_FALSE(snapshot.write_admission_remaining_milliseconds.has_value());
}

TEST(CASDisksTable, ForgottenDiskIsPoolForgottenWithTheDecommissionText)
{
    const auto storage = openStorage();
    const String pool_id = storage->getPoolUUID();

    storage->forgetDisk();

    const CasDiskSnapshot snapshot = storage->diskSnapshot();
    EXPECT_EQ(snapshot.state, CasDiskState::PoolForgotten);
    EXPECT_EQ(tableRow(snapshot).at("state"), Field(static_cast<Int8>(CasDiskState::PoolForgotten)));
    EXPECT_NE(snapshot.state_detail.find("SYSTEM CAS FORGET at "), std::string::npos) << snapshot.state_detail;
    EXPECT_TRUE(snapshot.non_live_start_time.has_value());
    EXPECT_EQ(snapshot.pool_id, pool_id);
}

TEST(CASDisksTable, ShutdownDiskKeepsItsPoolId)
{
    const auto storage = openStorage();
    const String pool_id = storage->getPoolUUID();

    storage->shutdown();

    const CasDiskSnapshot snapshot = storage->diskSnapshot();
    EXPECT_EQ(snapshot.state, CasDiskState::Shutdown);
    EXPECT_EQ(tableRow(snapshot).at("state"), Field(static_cast<Int8>(CasDiskState::Shutdown)));
    EXPECT_EQ(snapshot.pool_id, pool_id);
    EXPECT_FALSE(snapshot.non_live_start_time.has_value());
    EXPECT_FALSE(snapshot.writer_epoch.has_value());
}

TEST(CASDisksTable, ReadOnlyOpenHasNoWriterEpochAndNoAdmissionBudget)
{
    const auto mount = openReadOnlyOverBootstrappedBacking();
    SCOPE_EXIT({ mount.storage->shutdown(); });

    const CasDiskSnapshot snapshot = mount.storage->diskSnapshot();
    EXPECT_EQ(snapshot.state, CasDiskState::Live) << "Live alone does not say writes are possible";
    EXPECT_TRUE(snapshot.is_read_only);
    EXPECT_FALSE(snapshot.writer_epoch.has_value());
    EXPECT_FALSE(snapshot.write_admission_remaining_milliseconds.has_value());
    EXPECT_EQ(snapshot.lease_renewal_state, Cas::RenewalDriverState::Dormant);

    const auto row = tableRow(snapshot);
    EXPECT_EQ(row.at("is_read_only"), Field(UInt64{1}));
    EXPECT_TRUE(row.at("writer_epoch").isNull());
}

TEST(CASDisksTable, WriteAdmissionRemainingIsTheRoomLeftForOneWrite)
{
    PoolFixture f("disks-admission");
    const uint64_t closing = f.closingMs();

    const auto remainingAt = [&](uint64_t deadline)
    {
        f.store->setMountDeadline(deadline);
        const Cas::Pool::LocalState local = f.store->localState();
        return std::make_pair(local.write_admission_remaining_ms, local.lifecycle.writes_paused);
    };

    EXPECT_EQ(remainingAt(PoolFixture::boot_ms + closing + 700), std::make_pair(std::optional<uint64_t>(700), false));
    EXPECT_EQ(remainingAt(PoolFixture::boot_ms + closing + 1), std::make_pair(std::optional<uint64_t>(1), false));
    EXPECT_EQ(remainingAt(PoolFixture::boot_ms + closing), std::make_pair(std::optional<uint64_t>(0), true))
        << "the budget reads 0 exactly when the pool reports its writes paused";
    EXPECT_EQ(remainingAt(PoolFixture::boot_ms + 1), std::make_pair(std::optional<uint64_t>(0), true));
    EXPECT_EQ(remainingAt(PoolFixture::boot_ms), std::make_pair(std::optional<uint64_t>(0), true)) << "a passed deadline";
}

TEST(CASDisksTable, LocalStateSendsNoStoreRequest)
{
    auto backend = std::make_shared<Cas::tests::CountingBackend>();
    auto store = Cas::tests::openPoolForTest(backend);

    const uint64_t head = backend->headTotal();
    const uint64_t get = backend->getTotal();
    const uint64_t put = backend->putTotal();
    const uint64_t get_stream = backend->getStreamTotal();
    const uint64_t list = backend->listTotal();

    const auto assertNoIo = [&](const char * where)
    {
        EXPECT_EQ(backend->headTotal(), head) << where;
        EXPECT_EQ(backend->getTotal(), get) << where;
        EXPECT_EQ(backend->putTotal(), put) << where;
        EXPECT_EQ(backend->getStreamTotal(), get_stream) << where;
        EXPECT_EQ(backend->listTotal(), list) << where;
    };

    (void)store->localState();
    assertNoIo("a live pool");
    store->setLifecycleForTest(PoolLifecycle::VanishedReplaced);
    (void)store->localState();
    assertNoIo("a vanished pool");
}

TEST(CASDisksTable, LocalStateIsServedWhileARenewalIsHeldInARequest)
{
    PoolFixture f("disks-held-renewal");
    Cas::tests::ManualBarrier in_request;
    Cas::Pool * pool = f.store.get();
    f.backend->onBeforeWrite(f.mount_key, [&in_request] { in_request.arriveAndWait(); });

    std::exception_ptr renewal_error;
    std::thread renewer([&]
    {
        try
        {
            pool->renewWatermarkOnce();
        }
        catch (...)
        {
            renewal_error = std::current_exception();
        }
    });
    /// Declared before the guard that releases the renewal: on a failed assertion the guard runs first, and the
    /// future's destructor waits for the snapshot the renewal may still be holding up.
    std::future<Cas::Pool::LocalState> snapshot_call;
    SCOPE_EXIT(
    {
        in_request.release();
        if (renewer.joinable())
            renewer.join();
        f.backend->onBeforeWrite(f.mount_key, {});
    });
    in_request.waitUntilArrived();

    snapshot_call = std::async(std::launch::async, [pool] { return pool->localState(); });
    ASSERT_EQ(snapshot_call.wait_for(std::chrono::seconds(10)), std::future_status::ready)
        << "the snapshot waits for the renewal's request";
    const Cas::Pool::LocalState local = snapshot_call.get();

    EXPECT_TRUE(local.renewal_progress.in_progress);
    EXPECT_EQ(local.renewal_driver_state, Cas::RenewalDriverState::DirectCall);
    EXPECT_EQ(local.lifecycle.lifecycle, PoolLifecycle::Live);
    EXPECT_TRUE(local.writer_epoch.has_value());
    EXPECT_TRUE(local.write_admission_remaining_ms.has_value());

    in_request.release();
    renewer.join();
    EXPECT_FALSE(renewal_error) << "the held renewal must still complete once released";
    const Cas::Pool::LocalState after = pool->localState();
    EXPECT_FALSE(after.renewal_progress.in_progress);
    EXPECT_EQ(after.renewal_driver_state, Cas::RenewalDriverState::Dormant);
}

/// An invalid lifecycle value is a bug of the caller of `setLifecycleForTest`, not a state to show. A
/// `LOGICAL_ERROR` aborts under `DEBUG_OR_SANITIZER_BUILD`, so the sanitizer arm is a death test.
#ifndef DEBUG_OR_SANITIZER_BUILD
TEST(CASDisksTable, InvalidLifecycleValueIsAnException)
{
    const auto storage = openStorage();
    const auto pool = storage->store();

    pool->setLifecycleForTest(static_cast<PoolLifecycle>(99));
    Cas::tests::expectThrowsCode(ErrorCodes::LOGICAL_ERROR, [&] { (void)storage->diskSnapshot(); });

    pool->setLifecycleForTest(PoolLifecycle::Live);
}
#else
/// The storage is built in the child: a `DiskObjectStorage`-like object left in the parent would keep global pools alive.
TEST(CASDisksTableDeathTest, InvalidLifecycleValueAborts)
{
    CAS_EXPECT_DEATH(
        {
            const auto storage = openStorage();
            storage->store()->setLifecycleForTest(static_cast<PoolLifecycle>(99));
            (void)storage->diskSnapshot();
            std::_Exit(0);
        },
        "");
}
#endif

namespace
{

bool hasStatisticsMetric(const ContentAddressedMetadataStorage & storage, const String & name)
{
    const auto metrics = storage.statisticsMetrics(storage.diskSnapshot());
    return std::any_of(metrics.begin(), metrics.end(), [&](const Cas::DiskMetric & metric) { return metric.name == name; });
}

}

/// The wedged count is read from the pool, so a mounted disk shows it before any GC round or scan.
TEST(CASDiskStatisticsMetrics, OnlyTheWedgedCountIsKnownOnAFreshDisk)
{
    const auto storage = openStorage();
    const auto metrics = storage->statisticsMetrics(storage->diskSnapshot());
    ASSERT_EQ(metrics.size(), 1u);
    EXPECT_EQ(metrics.front().name, "CASNamespacesWedged");
    EXPECT_EQ(metrics.front().value, 0);
}

/// Both metric sets read the snapshot they are given, not one of their own.
TEST(CASDiskStatisticsMetrics, BothMetricSetsReadTheSnapshotTheyAreGiven)
{
    const auto storage = openStorage();
    CasDiskSnapshot snapshot = storage->diskSnapshot();
    ASSERT_EQ(snapshot.namespaces_wedged, 0u);
    ASSERT_EQ(snapshot.state, CasDiskState::Live);
    snapshot.namespaces_wedged = 3;
    snapshot.state = CasDiskState::WritesPaused;

    const auto statistics = storage->statisticsMetrics(snapshot);
    const auto wedged = std::find_if(statistics.begin(), statistics.end(), [](const Cas::DiskMetric & metric) { return metric.name == "CASNamespacesWedged"; });
    ASSERT_NE(wedged, statistics.end());
    EXPECT_EQ(wedged->value, 3);

    const auto state = storage->stateMetrics(snapshot);
    const auto is_live = std::find_if(state.begin(), state.end(), [](const Cas::DiskMetric & metric) { return metric.name == "CASDiskIsLive"; });
    ASSERT_NE(is_live, state.end());
    EXPECT_EQ(is_live->value, 0);
}

TEST(CASDiskStatisticsMetrics, FsckMetricsAppearAfterTheFirstScanAndSurviveAFailedOne)
{
    const auto storage = openStorage();
    EXPECT_FALSE(hasStatisticsMetric(*storage, "CASFsckStatus"));

    storage->runFsckNow(/*detail=*/false);
    EXPECT_TRUE(hasStatisticsMetric(*storage, "CASFsckStatus"));
    EXPECT_TRUE(hasStatisticsMetric(*storage, "CASFsckBlobsMissing"));
    EXPECT_TRUE(hasStatisticsMetric(*storage, "CASFsckAgeSeconds"));

    storage->store()->setLifecycleForTest(PoolLifecycle::TransientNotLive);
    EXPECT_ANY_THROW(storage->runFsckNow(/*detail=*/false));
    EXPECT_TRUE(hasStatisticsMetric(*storage, "CASFsckStatus")) << "a refused scan must keep the previous report";
    storage->store()->setLifecycleForTest(PoolLifecycle::Live);
}

/// A scan that throws mid-way is counted once, rethrown, and leaves the previous report in place.
/// A scan refused before it starts is not a failed run.
TEST(CASDiskStatisticsMetrics, FailedFsckRunIsCountedAndKeepsThePreviousReport)
{
#if USE_AWS_S3
    static std::atomic<uint64_t> counter{0};
    const auto root = std::filesystem::temp_directory_path()
        / ("cas_disks_table_fsck_" + std::to_string(::getpid()) + "_" + std::to_string(counter.fetch_add(1)));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    LocalObjectStorageSettings object_settings("test", root.string(), /*read_only_=*/false);
    auto refusing = Cas::tests::ownedByDirectory(std::make_shared<ListingRefusingObjectStorage>(std::move(object_settings)), root);
    const auto storage = makeStorage(refusing);
    storage->startup();

    const auto failed = [] { return ProfileEvents::global_counters[ProfileEvents::CASFsckRunsFailed]; };

    storage->runFsckNow(/*detail=*/false);
    const auto previous = storage->statisticsMetrics(storage->diskSnapshot());
    const uint64_t before = failed();

    refusing->refuse_listings = true;
    EXPECT_ANY_THROW(storage->runFsckNow(/*detail=*/false));
    refusing->refuse_listings = false;
    EXPECT_EQ(failed() - before, 1u);

    const auto after = storage->statisticsMetrics(storage->diskSnapshot());
    ASSERT_EQ(after.size(), previous.size());
    for (size_t i = 0; i < previous.size(); ++i)
    {
        EXPECT_EQ(after[i].name, previous[i].name);
        if (previous[i].name != "CASFsckAgeSeconds")
            EXPECT_EQ(after[i].value, previous[i].value) << previous[i].name;
    }

    storage->store()->setLifecycleForTest(PoolLifecycle::TransientNotLive);
    EXPECT_ANY_THROW(storage->runFsckNow(/*detail=*/false));
    storage->store()->setLifecycleForTest(PoolLifecycle::Live);
    EXPECT_EQ(failed() - before, 1u) << "a refused scan is not a failed run";
#else
    GTEST_SKIP() << "needs S3Exception";
#endif
}

/// An operator stopping a scan is not a failed scan: the profile event stays, the previous report stays, and the
/// exception reaches the caller. The same codes from a store failure are still counted.
TEST(CASDiskStatisticsMetrics, InterruptedFsckRunIsNotCountedAndKeepsThePreviousReport)
{
#if USE_AWS_S3
    static std::atomic<uint64_t> counter{0};
    const auto root = std::filesystem::temp_directory_path()
        / ("cas_disks_table_fsck_interrupt_" + std::to_string(::getpid()) + "_" + std::to_string(counter.fetch_add(1)));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    LocalObjectStorageSettings object_settings("test", root.string(), /*read_only_=*/false);
    auto refusing = Cas::tests::ownedByDirectory(std::make_shared<ListingRefusingObjectStorage>(std::move(object_settings)), root);
    const auto storage = makeStorage(refusing);
    storage->startup();

    const auto failed = [] { return ProfileEvents::global_counters[ProfileEvents::CASFsckRunsFailed]; };

    storage->runFsckNow(/*detail=*/false);
    const auto previous = storage->statisticsMetrics(storage->diskSnapshot());
    const uint64_t before = failed();

    for (const int code : {ErrorCodes::QUERY_WAS_CANCELLED, ErrorCodes::TIMEOUT_EXCEEDED})
    {
        SCOPED_TRACE(code);
        uint64_t calls = 0;
        try
        {
            storage->runFsckNow(/*detail=*/false, [&]
            {
                /// The first call is the one right after the lifecycle lock; the scan's own checks follow.
                if (++calls == 1)
                    return;
                throw Exception(code, "interrupted");
            });
            ADD_FAILURE() << "the interrupted scan returned a report";
        }
        catch (const Exception & e)
        {
            EXPECT_EQ(e.code(), code);
        }
        EXPECT_EQ(calls, 2u) << "a check that threw is the stop: the query is not asked again";
        EXPECT_EQ(failed() - before, 0u) << "an interrupted scan is not a failed run";
    }

    const auto after = storage->statisticsMetrics(storage->diskSnapshot());
    ASSERT_EQ(after.size(), previous.size());
    for (size_t i = 0; i < previous.size(); ++i)
        if (previous[i].name != "CASFsckAgeSeconds")
            EXPECT_EQ(after[i].value, previous[i].value) << previous[i].name;

    refusing->refuse_listings = true;
    EXPECT_ANY_THROW(storage->runFsckNow(/*detail=*/false, [] {}));
    refusing->refuse_listings = false;
    EXPECT_EQ(failed() - before, 1u) << "a store failure is a failed run even when a check is installed";
#else
    GTEST_SKIP() << "needs S3Exception";
#endif
}

/// A kill that reaches a failed store attempt is a stop, not a failed run, and the caller gets the kill, not the store
/// error. The scan's own checks never threw: the query is asked once, after the failure.
TEST(CASDiskStatisticsMetrics, AKillThatMeetsAFailedStoreAttemptIsReportedAsTheKill)
{
#if USE_AWS_S3
    static std::atomic<uint64_t> counter{0};
    const auto root = std::filesystem::temp_directory_path()
        / ("cas_disks_table_fsck_judged_" + std::to_string(::getpid()) + "_" + std::to_string(counter.fetch_add(1)));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);
    LocalObjectStorageSettings object_settings("test", root.string(), /*read_only_=*/false);
    auto refusing = Cas::tests::ownedByDirectory(std::make_shared<ListingRefusingObjectStorage>(std::move(object_settings)), root);
    const auto storage = makeStorage(refusing);
    storage->startup();

    const auto failed = [] { return ProfileEvents::global_counters[ProfileEvents::CASFsckRunsFailed]; };
    const uint64_t before = failed();
    std::atomic<bool> killed{false};
    refusing->on_listing = [&] { killed = true; };
    refusing->refuse_listings = true;
    try
    {
        storage->runFsckNow(/*detail=*/false, [&]
        {
            if (killed)
                throw Exception(ErrorCodes::QUERY_WAS_CANCELLED, "killed");
        });
        ADD_FAILURE() << "the scan returned a report";
    }
    catch (const Exception & e)
    {
        EXPECT_EQ(e.code(), ErrorCodes::QUERY_WAS_CANCELLED) << e.message();
    }
    refusing->refuse_listings = false;
    refusing->on_listing = {};
    EXPECT_EQ(failed() - before, 0u) << "a kill that reaches a failed store attempt is not a failed run";
#else
    GTEST_SKIP() << "needs S3Exception";
#endif
}

/// Whatever the check throws is the stop: a stored cause with another code is no failed run, and it is the exception
/// the caller gets.
TEST(CASDiskStatisticsMetrics, AStoredCauseOfAKillIsAStopWhateverItsCode)
{
    const auto storage = openStorage();
    const auto failed = [] { return ProfileEvents::global_counters[ProfileEvents::CASFsckRunsFailed]; };
    const uint64_t before = failed();
    uint64_t calls = 0;

    try
    {
        storage->runFsckNow(/*detail=*/false, [&]
        {
            if (++calls > 1)
                throw Exception(ErrorCodes::CORRUPTED_DATA, "the query's stored cause");
        });
        ADD_FAILURE() << "the scan returned a report";
    }
    catch (const Exception & e)
    {
        EXPECT_EQ(e.code(), ErrorCodes::CORRUPTED_DATA) << e.message();
    }
    EXPECT_EQ(failed() - before, 0u);
}

/// The query's time limit is evaluated once for a stop: the overflow counter rises by one, not by one per question.
TEST(CASDiskStatisticsMetrics, ATimeLimitStopCountsOneOverflowThrow)
{
    const auto storage = openStorage();
    const auto overflows = [] { return ProfileEvents::global_counters[ProfileEvents::OverflowThrow]; };
    Cas::tests::onThread(true, [&]
    {
        Cas::tests::CasKillableQuery query(getContext().context, /*max_execution_time_seconds=*/0.000001);
        const std::function<void()> query_check = Cas::makeQueryInterruptCheck(query.status);
        uint64_t calls = 0;
        const uint64_t before = overflows();
        try
        {
            storage->runFsckNow(/*detail=*/false, [&]
            {
                if (++calls > 1)
                    query_check();
            });
            ADD_FAILURE() << "the scan returned a report";
        }
        catch (const Exception & e)
        {
            EXPECT_EQ(e.code(), ErrorCodes::TIMEOUT_EXCEEDED) << e.message();
        }
        EXPECT_EQ(overflows() - before, 1u);
    });
}

/// The first check runs right after the lifecycle lock, before the disk is asked whether it can be scanned: a killed
/// query waiting for the lock does nothing once it has it.
TEST(CASDiskStatisticsMetrics, AStoppedQueryStopsRightAfterTheLifecycleLock)
{
    const auto storage = openStorage();
    storage->store()->setLifecycleForTest(PoolLifecycle::TransientNotLive);
    try
    {
        storage->runFsckNow(/*detail=*/false, [] { throw Exception(ErrorCodes::QUERY_WAS_CANCELLED, "killed"); });
        ADD_FAILURE() << "the scan returned a report";
    }
    catch (const Exception & e)
    {
        EXPECT_EQ(e.code(), ErrorCodes::QUERY_WAS_CANCELLED) << "not the refusal of a disk that is not live: " << e.message();
    }
    storage->store()->setLifecycleForTest(PoolLifecycle::Live);
}

/// The stop that the last check throws is the one the caller gets: no report is published, the query is not asked
/// again and the run is not counted as failed.
TEST(CASDiskStatisticsMetrics, AStopThrownByTheFinalCheckIsNotAskedAgainOrCounted)
{
    uint64_t calls = 0;
    openStorage()->runFsckNow(/*detail=*/false, [&] { ++calls; });
    ASSERT_GT(calls, 2u);
    const uint64_t checks_in_a_scan = calls;
    const auto storage = openStorage();
    const auto failed = [] { return ProfileEvents::global_counters[ProfileEvents::CASFsckRunsFailed]; };
    const uint64_t before = failed();

    calls = 0;
    try
    {
        storage->runFsckNow(/*detail=*/false, [&]
        {
            if (++calls == checks_in_a_scan)
                throw Exception(ErrorCodes::QUERY_WAS_CANCELLED, "killed at the end");
        });
        ADD_FAILURE() << "the scan returned a report although its last check threw";
    }
    catch (const Exception & e)
    {
        EXPECT_EQ(e.code(), ErrorCodes::QUERY_WAS_CANCELLED) << e.message();
    }
    EXPECT_EQ(calls, checks_in_a_scan);
    EXPECT_EQ(failed() - before, 0u);
    EXPECT_FALSE(hasStatisticsMetric(*storage, "CASFsckStatus")) << "an interrupted scan publishes nothing";
}

namespace
{

void expectPoolMetricsPresent(const ContentAddressedMetadataStorage & storage)
{
    EXPECT_TRUE(hasStatisticsMetric(storage, "CASPoolStatisticsGeneration"));
    EXPECT_TRUE(hasStatisticsMetric(storage, "CASFsckStatus"));
    EXPECT_TRUE(hasStatisticsMetric(storage, "CASNamespacesWedged")) << "the wedged count is not part of the scan's report";
}

void expectNoMetrics(const ContentAddressedMetadataStorage & storage)
{
    EXPECT_FALSE(hasStatisticsMetric(storage, "CASPoolStatisticsGeneration"));
    EXPECT_FALSE(hasStatisticsMetric(storage, "CASFsckStatus"));
    EXPECT_TRUE(storage.statisticsMetrics(storage.diskSnapshot()).empty());
}

/// A round folds only a pool with a ref to count, so the pool gets one.
void publishOneRef(ContentAddressedMetadataStorage & storage, uint64_t blob_seed = 1)
{
    const auto pool = storage.store();
    const Cas::Layout & layout = pool->layout();
    const UInt128 blob = static_cast<UInt128>(blob_seed) + 100;
    const Cas::ManifestRef manifest{.writer_epoch = 1, .build_sequence = blob_seed, .manifest_ordinal = 1};
    const Cas::RootNamespace ns{blob_seed == 1 ? "00/aa@cas@" : "00/bb@cas@"};
    Cas::tests::writeBlobBody(*pool->poolBackendPtr(), layout, blob);
    Cas::tests::writeManifestRaw(*pool->poolBackendPtr(), layout, ns, manifest, {Cas::tests::blobEntryFor("a", blob)});
    Cas::tests::publishCommittedTransition(*pool->poolBackendPtr(), layout, ns, "t" + std::to_string(blob_seed), std::nullopt, manifest);
}

void produceStatisticsAndFsck(ContentAddressedMetadataStorage & storage)
{
    storage.runGarbageCollectionRoundNow();
    storage.runFsckNow(/*detail=*/false);
    expectPoolMetricsPresent(storage);
}

}

TEST(CASDiskStatisticsMetrics, ForgetDropsStatisticsAndTheFsckReport)
{
    const auto storage = openStorage();
    publishOneRef(*storage);
    produceStatisticsAndFsck(*storage);
    storage->forgetDisk();
    expectNoMetrics(*storage);
}

/// The sample is dropped by the forget itself, not only by the next read of the metrics: a pool whose identity returns
/// finds no report of the old scan.
TEST(CASDiskStatisticsMetrics, ForgetClearsTheStoredFsckSample)
{
    const auto storage = openStorage();
    publishOneRef(*storage);
    produceStatisticsAndFsck(*storage);
    const auto pool = storage->store();
    storage->forgetDisk();
    pool->setLifecycleForTest(PoolLifecycle::Live);
    EXPECT_FALSE(hasStatisticsMetric(*storage, "CASFsckStatus"));
}

TEST(CASDiskStatisticsMetrics, ShutdownDropsStatisticsAndTheFsckReport)
{
    const auto storage = openStorage();
    publishOneRef(*storage);
    produceStatisticsAndFsck(*storage);
    storage->shutdown();
    expectNoMetrics(*storage);
}

TEST(CASDiskStatisticsMetrics, TerminalLifecycleDropsStatisticsAndTheFsckReport)
{
    for (const auto lifecycle : {PoolLifecycle::IdentityLost, PoolLifecycle::VanishedReplaced, PoolLifecycle::VanishedForgotten})
    {
        const auto storage = openStorage();
        publishOneRef(*storage);
        produceStatisticsAndFsck(*storage);
        const auto pool = storage->store();
        pool->setLifecycleForTest(lifecycle);
        expectNoMetrics(*storage);
        pool->setLifecycleForTest(PoolLifecycle::Live);
    }
}

TEST(CASDiskStatisticsMetrics, TransientLifecycleKeepsStatisticsAndTheFsckReport)
{
    const auto storage = openStorage();
    publishOneRef(*storage);
    produceStatisticsAndFsck(*storage);
    storage->store()->setLifecycleForTest(PoolLifecycle::TransientNotLive);
    expectPoolMetricsPresent(*storage);
    storage->store()->setLifecycleForTest(PoolLifecycle::Live);
}

/// A new leader waits out the lease observation window of the old one before it folds, so the head of a remounted
/// pool comes back only through that normal path (`CASGCPoolStatistics.LeaderChangeAndRestartContinueFromTheAdoptedObject`).
TEST(CASDiskStatisticsMetrics, RemountedPoolStartsWithoutTheOldStatisticsAndScansAgain)
{
    auto object_storage = Cas::tests::makeLocalObjectStorageForTest();
    {
        const auto first = makeStorage(object_storage);
        first->startup();
        publishOneRef(*first);
        produceStatisticsAndFsck(*first);
        first->shutdown();
        expectNoMetrics(*first);
    }
    const auto second = makeStorage(object_storage);
    second->startup();
    const auto metrics = second->statisticsMetrics(second->diskSnapshot());
    ASSERT_EQ(metrics.size(), 1u);
    EXPECT_EQ(metrics.front().name, "CASNamespacesWedged");
    second->runFsckNow(/*detail=*/false);
    EXPECT_TRUE(hasStatisticsMetric(*second, "CASFsckStatus"));
}

namespace
{

std::optional<double> stateMetricValue(const ContentAddressedMetadataStorage & storage, const String & name)
{
    for (const auto & metric : storage.stateMetrics(storage.diskSnapshot()))
        if (metric.name == name)
            return metric.value;
    return std::nullopt;
}

}

TEST(CASDiskStateMetrics, IsLiveReadsZeroInEveryStateThatRefusesWrites)
{
    const auto storage = openStorage();
    EXPECT_EQ(stateMetricValue(*storage, "CASDiskIsLive"), 1.0);
    EXPECT_EQ(stateMetricValue(*storage, "CASDiskWritesPaused"), 0.0);

    const auto pool = storage->store();
    pool->setLifecycleForTest(PoolLifecycle::TransientNotLive);
    EXPECT_EQ(stateMetricValue(*storage, "CASDiskIsLive"), 0.0);
    EXPECT_EQ(stateMetricValue(*storage, "CASDiskWritesPaused"), 1.0);

    /// `statisticsMetrics` is empty once the identity is lost; the state metrics must not be, and a zero
    /// `CASDiskWritesPaused` there would read as healthy.
    for (const auto lifecycle : {PoolLifecycle::IdentityLost, PoolLifecycle::VanishedReplaced, PoolLifecycle::VanishedForgotten})
    {
        pool->setLifecycleForTest(lifecycle);
        EXPECT_TRUE(storage->statisticsMetrics(storage->diskSnapshot()).empty());
        EXPECT_EQ(stateMetricValue(*storage, "CASDiskIsLive"), 0.0);
        EXPECT_FALSE(stateMetricValue(*storage, "CASDiskWritesPaused").has_value());
    }
    pool->setLifecycleForTest(PoolLifecycle::Live);

    storage->shutdown();
    EXPECT_EQ(stateMetricValue(*storage, "CASDiskIsLive"), 0.0);
    EXPECT_FALSE(stateMetricValue(*storage, "CASDiskWritesPaused").has_value());
}

TEST(CASDiskStateMetrics, IsLiveReadsZeroBeforeStartupAndWithALostFence)
{
    const auto unstarted = openStorage(/*start=*/false);
    EXPECT_EQ(stateMetricValue(*unstarted, "CASDiskIsLive"), 0.0);
    EXPECT_FALSE(stateMetricValue(*unstarted, "CASDiskWritesPaused").has_value());

    /// A forget keeps the pool `Live` with a lost fence until it vanishes.
    const auto storage = openStorage();
    const auto pool = storage->store();
    pool->tripMountLost();
    pool->setLifecycleForTest(PoolLifecycle::Live);
    EXPECT_EQ(stateMetricValue(*storage, "CASDiskIsLive"), 0.0);
    EXPECT_EQ(stateMetricValue(*storage, "CASDiskWritesPaused"), 1.0);
}

TEST(CASDiskStateMetrics, AdmissionRemainingIsInSeconds)
{
    const auto metrics = Cas::writeAdmissionMetrics(/*is_live=*/true, /*writes_paused=*/false, /*remaining_milliseconds=*/2500);
    const auto found = std::find_if(metrics.begin(), metrics.end(), [](const auto & m) { return m.name == "CASWriteAdmissionRemainingSeconds"; });
    ASSERT_NE(found, metrics.end());
    EXPECT_EQ(found->value, 2.5);
    const auto unknown = Cas::writeAdmissionMetrics(true, false, std::nullopt);
    EXPECT_TRUE(std::none_of(unknown.begin(), unknown.end(), [](const auto & m) { return m.name == "CASWriteAdmissionRemainingSeconds"; }));
}

TEST(CASDiskStateMetrics, AdmissionRemainingOfAMountedDiskIsItsSnapshotInSeconds)
{
    const auto storage = openStorage();
    const auto before = storage->diskSnapshot();
    const auto remaining = stateMetricValue(*storage, "CASWriteAdmissionRemainingSeconds");
    const auto after = storage->diskSnapshot();
    ASSERT_TRUE(before.write_admission_remaining_milliseconds.has_value());
    ASSERT_TRUE(after.write_admission_remaining_milliseconds.has_value());
    ASSERT_TRUE(remaining.has_value());
    /// The lease only runs down between the two snapshots, so the metric lies between them, whatever the scheduling delay.
    EXPECT_LE(*remaining * 1000.0, static_cast<double>(*before.write_admission_remaining_milliseconds) + 1.0);
    EXPECT_GE(*remaining * 1000.0, static_cast<double>(*after.write_admission_remaining_milliseconds) - 1.0);
}

TEST(CASDiskStateMetrics, GcStoppedSecondsAppearsWithAStopAndKeepsTheFirstStopTime)
{
    const auto storage = openStorage();
    EXPECT_FALSE(stateMetricValue(*storage, "CASGCStoppedSeconds").has_value()) << "no scheduler, no GC metric";

    storage->gcStart();
    SCOPE_EXIT({ storage->shutdown(); });
    EXPECT_FALSE(stateMetricValue(*storage, "CASGCStoppedSeconds").has_value());

    storage->gcStop();
    const auto first = stateMetricValue(*storage, "CASGCStoppedSeconds");
    ASSERT_TRUE(first.has_value());
    EXPECT_GE(*first, 0.0);

    storage->gcStop();
    const auto second = stateMetricValue(*storage, "CASGCStoppedSeconds");
    ASSERT_TRUE(second.has_value());
    EXPECT_GE(*second, *first) << "a second stop must not move the start of the stop";

    storage->gcStart();
    EXPECT_FALSE(stateMetricValue(*storage, "CASGCStoppedSeconds").has_value());
}

/// A stopped scheduler is told apart from a follower: both have `CASGCIsLeader` 0.
TEST(CASDiskStateMetrics, GcIsStoppedSeparatesAStoppedSchedulerFromAFollower)
{
    const auto storage = openStorage();
    EXPECT_FALSE(stateMetricValue(*storage, "CASGCIsStopped").has_value()) << "no scheduler, no GC metric";

    storage->gcStart();
    SCOPE_EXIT({ storage->shutdown(); });
    EXPECT_EQ(stateMetricValue(*storage, "CASGCIsStopped"), 0.0);

    storage->gcStop();
    EXPECT_EQ(stateMetricValue(*storage, "CASGCIsStopped"), 1.0);

    storage->gcStart();
    EXPECT_EQ(stateMetricValue(*storage, "CASGCIsStopped"), 0.0);
}

/// Without a disk snapshot only the metrics read from it are left out: the GC scheduler and `fsck` metrics stay.
TEST(CASDiskStateMetrics, AMissingSnapshotDropsOnlyTheMetricsThatReadIt)
{
    const auto storage = openStorage();
    storage->gcStart();
    SCOPE_EXIT({ storage->shutdown(); });
    storage->runFsckNow(/*detail=*/false);
    const auto names = [](const std::vector<Cas::DiskMetric> & metrics)
    {
        std::set<String> out;
        for (const auto & metric : metrics)
            out.insert(metric.name);
        return out;
    };

    const std::set<String> state = names(storage->stateMetrics(std::nullopt));
    EXPECT_TRUE(state.contains("CASGCIsStopped"));
    EXPECT_FALSE(state.contains("CASDiskIsLive"));
    const std::set<String> statistics = names(storage->statisticsMetrics(std::nullopt));
    EXPECT_TRUE(statistics.contains("CASFsckStatus"));
    EXPECT_FALSE(statistics.contains("CASNamespacesWedged"));

    const std::set<String> with_snapshot = names(storage->stateMetrics(storage->diskSnapshot()));
    EXPECT_TRUE(with_snapshot.contains("CASDiskIsLive")) << "positive control";
}

/// The disk tells the pool whether `cas_gc_shards` is set in its configuration: a count left at its default is not
/// warned about on a pool created with more shards.
TEST(CASDiskGcShards, OnlyAnExplicitCountThatDiffersFromThePoolIsWarnedAbout)
{
    const auto object_storage = Cas::tests::makeLocalObjectStorageForTest();
    const auto warnings_on_open = [&](std::optional<uint64_t> shards)
    {
        static std::atomic<uint64_t> counter{0};
        const auto scratch = std::filesystem::temp_directory_path()
            / ("cas_disk_gc_shards_scratch_" + std::to_string(::getpid()) + "_" + std::to_string(counter.fetch_add(1)));
        auto settings = Cas::tests::makeSettingsForTest(kSrid, scratch);
        if (shards)
            settings[ContentAddressedSetting::gc_shards] = *shards;
        Cas::tests::ScopedLogCapture capture("CasPool", "warning");
        const auto storage = Cas::tests::ownedByDirectory(
            std::make_shared<ContentAddressedMetadataStorage>(object_storage, "pool", "srv1", "", nullptr, settings), scratch);
        storage->startup();
        storage->shutdown();
        return capture.count("cas_gc_shards");
    };

    EXPECT_EQ(warnings_on_open(4), 0u) << "the open that creates the pool";
    EXPECT_EQ(warnings_on_open(std::nullopt), 0u) << "the default count of a disk that does not set it";
    EXPECT_EQ(warnings_on_open(4), 0u) << "an explicit count equal to the stored one";
    EXPECT_EQ(warnings_on_open(2), 1u) << "an explicit count that differs";
}
