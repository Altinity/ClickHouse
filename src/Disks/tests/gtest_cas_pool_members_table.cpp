#include <gtest/gtest.h>

#include <Columns/ColumnConst.h>
#include <Columns/ColumnString.h>
#include <DataTypes/DataTypeString.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasServerRootFormats.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasServerRoot.h>
#include <Disks/DiskObjectStorage/ObjectStorages/Local/LocalObjectStorage.h>
#include <Disks/tests/cas_enum_column_check.h>
#include <Disks/tests/cas_test_helpers.h>
#include <Functions/FunctionFactory.h>
#include <Common/tests/gtest_global_register.h>
#include <Interpreters/ActionsDAG.h>
#include <Interpreters/Context.h>
#include <Storages/System/StorageSystemCasPoolMembers.h>
#include <Storages/VirtualColumnUtils.h>
#include <Common/Exception.h>
#include <base/scope_guard.h>
#include <Common/tests/gtest_global_context.h>

#include <atomic>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "config.h"

#if USE_AWS_S3
#include <IO/S3Common.h>
#include <aws/s3/S3Errors.h>
#endif

using namespace DB;
using DB::Cas::MountSlotState;

namespace
{

const std::string kSrid = "test";

/// A local object storage that counts the listings made through it and fails them on request.
class ListingObjectStorage : public LocalObjectStorage
{
public:
    using LocalObjectStorage::LocalObjectStorage;

    void listObjects(const std::string & path, RelativePathsWithMetadata & children, size_t max_keys) const override
    {
        ++listings;
#if USE_AWS_S3
        /// A refusal is a definitive answer; a transport error would be retried until the request window ends.
        if (fail_listings)
            throw S3Exception("injected listing refusal", Aws::S3::S3Errors::ACCESS_DENIED, "AccessDenied");
#endif
        LocalObjectStorage::listObjects(path, children, max_keys);
    }

    mutable std::atomic<uint64_t> listings{0};
    std::atomic<bool> fail_listings{false};
};

std::shared_ptr<ContentAddressedMetadataStorage> makeStorage(const ObjectStoragePtr & object_storage, const String & server_root_id)
{
    static std::atomic<uint64_t> counter{0};
    const auto scratch = std::filesystem::temp_directory_path()
        / ("cas_pool_members_table_scratch_" + std::to_string(::getpid()) + "_" + std::to_string(counter.fetch_add(1)));
    auto settings = Cas::tests::makeSettingsForTest(server_root_id, scratch);
    return Cas::tests::ownedByDirectory(
        std::make_shared<ContentAddressedMetadataStorage>(object_storage, "pool", "srv1", "", nullptr, settings), scratch);
}

struct Disk
{
    std::shared_ptr<ListingObjectStorage> object_storage;
    std::shared_ptr<ContentAddressedMetadataStorage> storage;
};

/// A started disk over its own pool, with a counting object storage.
Disk openDisk(const String & server_root_id = kSrid)
{
    static std::atomic<uint64_t> counter{0};
    const auto root = std::filesystem::temp_directory_path()
        / ("cas_pool_members_table_" + std::to_string(::getpid()) + "_" + std::to_string(counter.fetch_add(1)));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);

    LocalObjectStorageSettings settings("test", root.string(), /*read_only_=*/false);
    auto counting = Cas::tests::ownedByDirectory(std::make_shared<ListingObjectStorage>(std::move(settings)), root);
    auto storage = makeStorage(counting, server_root_id);
    storage->startup();
    return {counting, storage};
}

/// A lease body for a slot of another server.
Cas::MountLease leaseBody(uint64_t seq, uint64_t expires_at_ms)
{
    Cas::MountLease lease;
    lease.server_uuid = UInt128{7};
    lease.writer_epoch = 5;
    lease.write_attempt_id = UInt128{1};
    lease.hostname = "peer-host";
    lease.pid = 4242;
    lease.started_at_ms = expires_at_ms - 10'000;
    lease.seq = seq;
    lease.expires_at_ms = expires_at_ms;
    lease.min_active_build_sequence = 42;
    return lease;
}

void createSlot(const Disk & disk, const String & srid, const Cas::MountLease & lease)
{
    const auto pool = disk.storage->store();
    Cas::tests::OperationForTest op(*pool->poolBackendPtr());
    const auto result = (*op).create(pool->layout().mountKey(srid), Cas::encodeMountLease(lease), Cas::Retry::standard());
    ASSERT_TRUE(std::holds_alternative<Cas::Committed>(result)) << "slot " << srid << " was not created";
}

uint64_t nowMs()
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

using TableRow = std::map<String, Field>;

std::vector<TableRow> readRows(const std::function<void(MutableColumns &)> & fill)
{
    const ColumnsDescription description = StorageSystemCasPoolMembers::getColumnsDescription();
    MutableColumns columns;
    for (const auto & column : description)
        columns.push_back(column.type->createColumn());
    fill(columns);

    std::vector<TableRow> rows(columns.at(0)->size());
    size_t i = 0;
    for (const auto & column : description)
    {
        EXPECT_EQ(columns[i]->size(), rows.size()) << column.name;
        for (size_t r = 0; r < rows.size(); ++r)
            rows[r][column.name] = (*columns[i])[r];
        ++i;
    }
    return rows;
}

std::map<String, TableRow> bySlot(const std::vector<TableRow> & rows)
{
    std::map<String, TableRow> out;
    for (const TableRow & row : rows)
        out[row.at("server_root_id").safeGet<String>()] = row;
    return out;
}

/// `disk_name = <name>`, as the planner hands it to `fillData`.
const ActionsDAG::Node & equalsDiskName(ActionsDAG & dag, const String & name)
{
    tryRegisterFunctions();
    /// The type the planner gives the column: the table's declared one.
    const auto & input = dag.addInput("disk_name", StorageSystemCasPoolMembers::getColumnsDescription().get("disk_name").type);
    MutableColumnPtr value = ColumnString::create();
    value->insert(name);
    const auto & constant = dag.addColumn(ColumnConst::create(std::move(value), 1), std::make_shared<DataTypeString>(), "name");
    auto equals = FunctionFactory::instance().get("equals", getContext().context);
    return dag.addFunction(equals, {&input, &constant}, {});
}

}

TEST(CASPoolMembersTable, EveryStateEnumeratorIsAValueOfTheStateColumn)
{
    DB::Cas::tests::expectEnum8CoversEnumerators<MountSlotState>(StorageSystemCasPoolMembers::getColumnsDescription().get("state").type);
}

TEST(CASPoolMembersTable, ColumnsAndEnumNumbersAreFixed)
{
    const std::vector<std::pair<String, String>> expected = {
        {"disk_name", "LowCardinality(String)"},
        {"pool_id", "String"},
        {"server_root_id", "LowCardinality(String)"},
        {"is_local", "UInt8"},
        {"state", "Enum8('Live' = 1, 'Expired' = 2, 'Terminated' = 3, 'Fenced' = 4, 'Retired' = 5, 'Corrupt' = 6)"},
        {"hostname", "LowCardinality(String)"},
        {"process_id", "UInt64"},
        {"server_uuid", "UUID"},
        {"writer_epoch", "UInt64"},
        {"lease_renewal_number", "UInt64"},
        {"lease_renewal_time", "DateTime64(3)"},
        {"lease_expiration_time", "DateTime64(3)"},
        {"build_sequence_watermark", "Nullable(UInt64)"},
        {"is_fenced", "UInt8"},
        {"is_retirement_verified", "UInt8"},
    };

    std::vector<std::pair<String, String>> actual;
    for (const auto & column : StorageSystemCasPoolMembers::getColumnsDescription())
        actual.emplace_back(column.name, column.type->getName());
    EXPECT_EQ(actual, expected);
}

TEST(CASPoolMembersTable, RowOfEachSlotState)
{
    const std::vector<std::pair<MountSlotState, int64_t>> states = {
        {MountSlotState::Live, 1},
        {MountSlotState::Expired, 2},
        {MountSlotState::Terminated, 3},
        {MountSlotState::Fenced, 4},
        {MountSlotState::Retired, 5},
        {MountSlotState::Corrupt, 6},
    };
    for (const auto & [state, number] : states)
    {
        Cas::MountInfo slot;
        slot.srid = "peer";
        slot.lease = leaseBody(/*seq=*/9, /*expires_at_ms=*/1'700'000'060'000);
        slot.state = state;
        slot.retirement_verified = state == MountSlotState::Retired;

        const auto rows = readRows([&](MutableColumns & columns)
        {
            StorageSystemCasPoolMembers::appendRow(columns, "ca", "pool-1", "test", slot);
        });
        ASSERT_EQ(rows.size(), 1u);
        EXPECT_EQ(rows[0].at("state"), Field(number)) << static_cast<int>(state);
        EXPECT_EQ(rows[0].at("is_retirement_verified"), Field(UInt64{state == MountSlotState::Retired})) << static_cast<int>(state);
    }
}

TEST(CASPoolMembersTable, RowCarriesTheLeaseBodyAndNamesThePool)
{
    Cas::MountInfo slot;
    slot.srid = "peer";
    slot.lease = leaseBody(/*seq=*/9, /*expires_at_ms=*/1'700'000'060'000);
    slot.lease.gc_fenced = true;
    slot.state = MountSlotState::Fenced;

    const auto rows = readRows([&](MutableColumns & columns)
    {
        StorageSystemCasPoolMembers::appendRow(columns, "ca", "pool-1", "test", slot);
    });
    ASSERT_EQ(rows.size(), 1u);
    const TableRow & row = rows[0];
    EXPECT_EQ(row.at("disk_name"), Field("ca"));
    EXPECT_EQ(row.at("pool_id"), Field("pool-1"));
    EXPECT_EQ(row.at("server_root_id"), Field("peer"));
    EXPECT_EQ(row.at("is_local"), Field(UInt64{0}));
    EXPECT_EQ(row.at("hostname"), Field("peer-host"));
    EXPECT_EQ(row.at("process_id"), Field(UInt64{4242}));
    EXPECT_EQ(row.at("writer_epoch"), Field(UInt64{5}));
    EXPECT_EQ(row.at("lease_renewal_number"), Field(UInt64{9}));
    EXPECT_EQ(row.at("lease_renewal_time").safeGet<DecimalField<DateTime64>>().getValue().value, 1'700'000'050'000);
    EXPECT_EQ(row.at("lease_expiration_time").safeGet<DecimalField<DateTime64>>().getValue().value, 1'700'000'060'000);
    EXPECT_EQ(row.at("build_sequence_watermark"), Field(UInt64{42}));
    EXPECT_EQ(row.at("is_fenced"), Field(UInt64{1}));
}

TEST(CASPoolMembersTable, FarewellHasNoBuildSequenceWatermark)
{
    Cas::MountInfo farewell;
    farewell.srid = "gone";
    farewell.lease = leaseBody(3, 1'700'000'060'000);
    farewell.lease.min_active_build_sequence = std::numeric_limits<uint64_t>::max();
    farewell.state = MountSlotState::Terminated;

    Cas::MountInfo corrupt;
    corrupt.srid = "bad";
    corrupt.state = MountSlotState::Corrupt;

    const auto rows = readRows([&](MutableColumns & columns)
    {
        StorageSystemCasPoolMembers::appendRow(columns, "ca", "pool-1", "test", farewell);
        StorageSystemCasPoolMembers::appendRow(columns, "ca", "pool-1", "test", corrupt);
    });
    const auto slots = bySlot(rows);
    EXPECT_TRUE(slots.at("gone").at("build_sequence_watermark").isNull());
    EXPECT_EQ(slots.at("bad").at("build_sequence_watermark"), Field(UInt64{0})) << "a corrupt slot has zeros in its lease columns";
    EXPECT_EQ(slots.at("bad").at("writer_epoch"), Field(UInt64{0}));
}

TEST(CASPoolMembersTable, IsLocalMarksOnlyTheSlotOfThisServerAndPoolIdIsThePools)
{
    const Disk disk = openDisk();
    SCOPE_EXIT({ disk.storage->shutdown(); });
    createSlot(disk, "peer", leaseBody(1, nowMs() + 600'000));

    const auto rows = readRows([&](MutableColumns & columns)
    {
        StorageSystemCasPoolMembers::appendDiskRows(columns, "ca", *disk.storage, nowMs());
    });
    ASSERT_EQ(rows.size(), 2u);
    const auto slots = bySlot(rows);
    EXPECT_EQ(slots.at(kSrid).at("is_local"), Field(UInt64{1}));
    EXPECT_EQ(slots.at("peer").at("is_local"), Field(UInt64{0}));
    EXPECT_EQ(slots.at("peer").at("state"), Field(int64_t{1}));
    for (const auto & [srid, row] : slots)
        EXPECT_EQ(row.at("pool_id"), Field(disk.storage->getPoolUUID())) << srid;
}

TEST(CASPoolMembersTable, ExpiredSlotIsListedWithoutBeingFenced)
{
    const Disk disk = openDisk();
    SCOPE_EXIT({ disk.storage->shutdown(); });
    createSlot(disk, "stale", leaseBody(1, /*expires_at_ms=*/nowMs() - 3'600'000));

    for (int round = 0; round < 2; ++round)
    {
        const auto slots = bySlot(readRows([&](MutableColumns & columns)
        {
            StorageSystemCasPoolMembers::appendDiskRows(columns, "ca", *disk.storage, nowMs());
        }));
        EXPECT_EQ(slots.at("stale").at("state"), Field(int64_t{2})) << "round " << round;
        EXPECT_EQ(slots.at("stale").at("is_fenced"), Field(UInt64{0})) << "a read must not fence";
    }
}

TEST(CASPoolMembersTable, DiskThatIsNotMountedContributesNoRow)
{
    const auto count = [](ContentAddressedMetadataStorage & storage)
    {
        return readRows([&](MutableColumns & columns)
        {
            StorageSystemCasPoolMembers::appendDiskRows(columns, "ca", storage, nowMs());
        }).size();
    };

    auto never_started = makeStorage(Cas::tests::makeLocalObjectStorageForTest(), kSrid);
    EXPECT_EQ(count(*never_started), 0u) << "never mounted";

    const Disk shut_down = openDisk();
    shut_down.storage->shutdown();
    EXPECT_EQ(count(*shut_down.storage), 0u) << "shut down";

    const Disk forgotten = openDisk();
    forgotten.storage->forgetDisk();
    EXPECT_EQ(count(*forgotten.storage), 0u) << "vanished";
}

TEST(CASPoolMembersTable, SlotThatDisappearsBetweenListAndGetIsSkipped)
{
    /// LIST names a mount key that a GET then does not find.
    class GhostBackend : public Cas::InMemoryBackend
    {
    public:
        explicit GhostBackend(String ghost_key_) : ghost_key(std::move(ghost_key_)) {}

        RawListPage list(const String & prefix, const String & cursor, size_t limit, Cas::TransportAccess & access) override
        {
            RawListPage page = InMemoryBackend::list(prefix, cursor, limit, access);
            if (ghost_key.starts_with(prefix))
                page.keys.push_back(RawListedKey{ghost_key, 1, std::nullopt});
            return page;
        }

        String ghost_key;
    };

    const Cas::Layout layout("pool");
    auto backend = std::make_shared<GhostBackend>(layout.mountKey("ghost"));
    auto requests = Cas::tests::openRequestsForTest(backend);
    auto op = requests.admit();
    ASSERT_EQ(Cas::claimMount(op, layout, "real", UInt128{1}, /*our_epoch=*/1, /*now_ms=*/1'000'000, /*ttl_ms=*/10'000).kind,
        Cas::MountClaimResult::Claimed);

    const auto mounts = Cas::listMounts(op, layout, 1'000'000, 5'000);
    ASSERT_EQ(mounts.size(), 1u);
    EXPECT_EQ(mounts[0].srid, "real");
}

/// The planner keeps a `disk_name` filter for the table only when the filter's input has the sample block's type.
TEST(CASPoolMembersTable, DiskNameFilterIsRecognisedByThePlanner)
{
    ActionsDAG dag;
    dag.getOutputs().push_back(&equalsDiskName(dag, "a"));
    const Block sample = StorageSystemCasPoolMembers::filterSampleBlock();
    const auto split = VirtualColumnUtils::splitFilterDagForAllowedInputs(dag.getOutputs().front(), &sample, getContext().context);
    EXPECT_TRUE(split.has_value());
}

TEST(CASPoolMembersTable, FilterListsOnlyTheDisksItKeeps)
{
    const Disk a = openDisk();
    const Disk b = openDisk();
    const Disk c = openDisk();
    SCOPE_EXIT({ a.storage->shutdown(); b.storage->shutdown(); c.storage->shutdown(); });
    const std::map<String, ContentAddressedMetadataStorage *> disks = {{"a", a.storage.get()}, {"b", b.storage.get()}, {"c", c.storage.get()}};
    const auto listingsOf = [](const Disk & disk) { return disk.object_storage->listings.load(); };

    const auto read = [&](const ActionsDAG::Node * predicate)
    {
        return readRows([&](MutableColumns & columns)
        {
            StorageSystemCasPoolMembers::fillFromDisks(columns, disks, predicate, getContext().context);
        });
    };

    const uint64_t a0 = listingsOf(a);
    const uint64_t b0 = listingsOf(b);
    const uint64_t c0 = listingsOf(c);

    {
        ActionsDAG dag;
        dag.getOutputs().push_back(&equalsDiskName(dag, "a"));
        const auto rows = read(dag.getOutputs().front());
        ASSERT_EQ(rows.size(), 1u);
        EXPECT_EQ(rows[0].at("disk_name"), Field("a"));
        EXPECT_GT(listingsOf(a), a0);
        EXPECT_EQ(listingsOf(b), b0) << "a disk the filter drops is not listed";
        EXPECT_EQ(listingsOf(c), c0) << "a disk the filter drops is not listed";
    }
    {
        ActionsDAG dag;
        tryRegisterFunctions();
        const auto & either = dag.addFunction(
            FunctionFactory::instance().get("or", getContext().context),
            {&equalsDiskName(dag, "a"), &equalsDiskName(dag, "b")}, {});
        dag.getOutputs().push_back(&either);
        const uint64_t a1 = listingsOf(a);
        const uint64_t b1 = listingsOf(b);
        const auto rows = read(dag.getOutputs().front());
        EXPECT_EQ(rows.size(), 2u);
        EXPECT_GT(listingsOf(a), a1);
        EXPECT_GT(listingsOf(b), b1);
        EXPECT_EQ(listingsOf(c), c0);
    }
    {
        ActionsDAG dag;
        dag.getOutputs().push_back(&equalsDiskName(dag, "nothing"));
        EXPECT_TRUE(read(dag.getOutputs().front()).empty());
        EXPECT_EQ(listingsOf(c), c0);
    }
    {
        const uint64_t a2 = listingsOf(a);
        EXPECT_EQ(read(nullptr).size(), 3u) << "without a filter every disk is listed";
        EXPECT_GT(listingsOf(a), a2);
        EXPECT_GT(listingsOf(c), c0);
    }
}

#if USE_AWS_S3
TEST(CASPoolMembersTable, UnreachablePoolFailsTheUnfilteredReadAndNotTheFilteredOne)
{
    const Disk a = openDisk();
    const Disk b = openDisk();
    SCOPE_EXIT({ a.storage->shutdown(); b.storage->shutdown(); });
    const std::map<String, ContentAddressedMetadataStorage *> disks = {{"a", a.storage.get()}, {"b", b.storage.get()}};
    b.object_storage->fail_listings = true;
    SCOPE_EXIT({ b.object_storage->fail_listings = false; });

    const auto read = [&](const ActionsDAG::Node * predicate)
    {
        return readRows([&](MutableColumns & columns)
        {
            StorageSystemCasPoolMembers::fillFromDisks(columns, disks, predicate, getContext().context);
        });
    };

    ActionsDAG dag;
    dag.getOutputs().push_back(&equalsDiskName(dag, "a"));
    EXPECT_EQ(read(dag.getOutputs().front()).size(), 1u) << "the unreachable pool of `b` must not fail a read of `a`";

    try
    {
        (void)read(nullptr);
        FAIL() << "the unfiltered read must fail";
    }
    catch (const Exception & e)
    {
        EXPECT_NE(e.message().find("'b'"), std::string::npos) << e.message();
        EXPECT_NE(e.message().find("injected listing refusal"), std::string::npos) << "the store's error is kept: " << e.message();
    }
}
#endif
