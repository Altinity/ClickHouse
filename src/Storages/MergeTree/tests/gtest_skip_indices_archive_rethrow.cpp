#include <gtest/gtest.h>

#include "config.h"

#if USE_AWS_S3

#include <Common/ErrorCodes.h>
#include <Common/ThreadStatus.h>
#include <Common/tests/gtest_global_context.h>
#include <Core/Defines.h>
#include <DataTypes/DataTypesNumber.h>
#include <Disks/DiskLocal.h>
#include <Disks/SingleDiskVolume.h>
#include <IO/Expect404ResponseScope.h>
#include <IO/ReadSettings.h>
#include <IO/S3Common.h>
#include <IO/WriteBufferFromFileBase.h>
#include <IO/WriteHelpers.h>
#include <IO/WriteSettings.h>
#include <Storages/MergeTree/DataPartStorageOnDiskFull.h>
#include <Storages/KeyDescription.h>
#include <Storages/MergeTree/DataPartStorageOnDiskPacked.h>
#include <Storages/MergeTree/MergeTreeDataPartBuilder.h>
#include <Storages/MergeTree/MergeTreeSettings.h>
#include <Storages/StorageMergeTree.h>
#include <Storages/StorageReplicatedMergeTree.h>
#include <Interpreters/Context.h>
#include <IO/SharedThreadPools.h>
#include <Parsers/ASTFunction.h>

#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unistd.h>

namespace DB::ErrorCodes
{
extern const int S3_ERROR;
}

namespace
{
using namespace DB;
namespace fs = std::filesystem;

/// Fails reads of one path with the exception `ReadBufferFromS3` throws for a 404: not recorded in `system.errors`
/// inside `Expect404ResponseScope`, recorded outside it, so a caller that loses its scope changes the counts.
/// The file stays on disk unless `remove_before_throw` is set, which models an archive removed by another replica.
class DiskFailingReads : public DiskLocal
{
public:
    DiskFailingReads(const String & name_, const String & path_) : DiskLocal(name_, path_) {}

    /// Reads of `path` fail from the `from_read`-th one on, counting from 1.
    void failReadsOf(const String & path, size_t from_read, bool remove_before_throw_ = false)
    {
        std::lock_guard lock(mutex);
        failing_path = path;
        failing_from_read = from_read;
        remove_before_throw = remove_before_throw_;
    }

    size_t readsOf(const String & path) const
    {
        std::lock_guard lock(mutex);
        auto it = reads.find(path);
        return it == reads.end() ? 0 : it->second;
    }

    /// Failed reads that ran outside `Expect404ResponseScope`.
    size_t failedReadsOutsideScope() const
    {
        std::lock_guard lock(mutex);
        return failed_reads_outside_scope;
    }

    void prepareRead(const String & path, const ReadSettings & settings, std::optional<size_t> read_hint, ReadPipeline & pipeline) const override
    {
        bool fail = false;
        bool remove = false;
        const bool is_404_expected = Expect404ResponseScope::is404Expected();
        {
            std::lock_guard lock(mutex);
            const size_t read_number = ++reads[path];
            fail = path == failing_path && read_number >= failing_from_read;
            remove = fail && remove_before_throw;
            if (fail && !is_404_expected)
                ++failed_reads_outside_scope;
        }
        if (remove)
            fs::remove(fs::path(getPath()) / path);
        /// Models the recording contract of a declared missing object, not its exception type.
        if (fail)
            throw S3::constructRecordedUnless(
                is_404_expected, [] { return S3Exception("The specified key does not exist.", Aws::S3::S3Errors::NO_SUCH_KEY); });
        DiskLocal::prepareRead(path, settings, read_hint, pipeline);
    }

private:
    mutable std::mutex mutex;
    mutable std::map<String, size_t> reads;
    String failing_path;
    size_t failing_from_read = 0;
    bool remove_before_throw = false;
    mutable size_t failed_reads_outside_scope = 0;
};

UInt64 s3ErrorCount()
{
    return static_cast<UInt64>(ErrorCodes::values[ErrorCodes::S3_ERROR].get().local.count);
}

struct FailingDiskFixture
{
    fs::path base_path;
    std::shared_ptr<DiskFailingReads> disk;
    VolumePtr volume;

    FailingDiskFixture()
    {
        const auto unique = std::to_string(::getpid()) + "_" + std::to_string(reinterpret_cast<uintptr_t>(this));
        base_path = fs::temp_directory_path() / ("skip_indices_archive_rethrow_" + unique);
        fs::create_directories(base_path / "part");
        disk = std::make_shared<DiskFailingReads>("test_disk_" + unique, base_path.string());
        volume = std::make_shared<SingleDiskVolume>("test_volume", disk);
    }

    ~FailingDiskFixture()
    {
        std::error_code ec;
        fs::remove_all(base_path, ec);
    }
};

/// Probes the archive, expecting the not-counted read failure to propagate; returns the `S3_ERROR` delta.
UInt64 probeExpectingRethrow(const DataPartStorageOnDiskBase & storage)
{
    const auto before = s3ErrorCount();
    try
    {
        storage.hasSkipIndicesPackedArchive();
        ADD_FAILURE() << "the archive probe did not throw";
    }
    catch (const Exception & e)
    {
        EXPECT_EQ(e.code(), ErrorCodes::S3_ERROR);
        EXPECT_TRUE(e.message().contains("The specified key does not exist.")) << e.message();
    }
    EXPECT_FALSE(Expect404ResponseScope::is404Expected());
    return s3ErrorCount() - before;
}

/// Probes the archive after its read failed and the archive is gone; returns the `S3_ERROR` delta.
UInt64 probeExpectingMiss(const DataPartStorageOnDiskBase & storage)
{
    const auto before = s3ErrorCount();
    EXPECT_FALSE(storage.hasSkipIndicesPackedArchive());
    EXPECT_FALSE(Expect404ResponseScope::is404Expected());
    return s3ErrorCount() - before;
}

}

TEST(SkipIndicesArchiveRethrowFull, RethrownArchive404CountsOnce)
{
    FailingDiskFixture fx;
    const String archive_path = "part/skp_idx.packed";
    {
        auto out = fx.disk->writeFile(archive_path, DBMS_DEFAULT_BUFFER_SIZE, WriteMode::Rewrite, WriteSettings{});
        writeString("archive", *out);
        out->finalize();
    }
    fx.disk->failReadsOf(archive_path, /*from_read=*/1);

    auto storage = std::make_shared<DataPartStorageOnDiskFull>(fx.volume, /*root_path=*/"", "part");
    EXPECT_EQ(probeExpectingRethrow(*storage), 1u);
    EXPECT_EQ(fx.disk->readsOf(archive_path), 1u);
    EXPECT_EQ(fx.disk->failedReadsOutsideScope(), 0u);
}

TEST(SkipIndicesArchiveRethrowPacked, RethrownArchive404CountsOnce)
{
    FailingDiskFixture fx;
    {
        auto writer = std::make_shared<DataPartStorageOnDiskPacked>(fx.volume, /*root_path=*/"", "part", ReadSettings{}, false);
        writer->beginTransaction();
        auto out = writer->writeFile("skp_idx.packed", 4096, WriteMode::Rewrite, WriteSettings{});
        writeString("archive", *out);
        out->finalize();
        writer->commitTransaction();
    }

    /// The first read of `data.packed` loads the outer index; the second opens the inner archive and fails.
    const String data_path = "part/data.packed";
    const size_t reads_before = fx.disk->readsOf(data_path);
    fx.disk->failReadsOf(data_path, reads_before + 2);

    auto storage = std::make_shared<DataPartStorageOnDiskPacked>(fx.volume, /*root_path=*/"", "part", ReadSettings{}, true);
    EXPECT_EQ(fx.disk->readsOf(data_path), reads_before + 1);
    EXPECT_EQ(probeExpectingRethrow(*storage), 1u);
    EXPECT_EQ(fx.disk->readsOf(data_path), reads_before + 2);
    EXPECT_EQ(fx.disk->failedReadsOutsideScope(), 0u);
}

TEST(SkipIndicesArchiveRethrowFull, RemovedArchive404IsNotCounted)
{
    FailingDiskFixture fx;
    const String archive_path = "part/skp_idx.packed";
    {
        auto out = fx.disk->writeFile(archive_path, DBMS_DEFAULT_BUFFER_SIZE, WriteMode::Rewrite, WriteSettings{});
        writeString("archive", *out);
        out->finalize();
    }
    fx.disk->failReadsOf(archive_path, /*from_read=*/1, /*remove_before_throw_=*/true);

    auto storage = std::make_shared<DataPartStorageOnDiskFull>(fx.volume, /*root_path=*/"", "part");
    EXPECT_EQ(probeExpectingMiss(*storage), 0u);
    EXPECT_EQ(fx.disk->readsOf(archive_path), 1u);
    EXPECT_FALSE(fx.disk->existsFile(archive_path));
    EXPECT_EQ(fx.disk->failedReadsOutsideScope(), 0u);
}

TEST(SkipIndicesArchiveRethrowPacked, RemovedArchive404IsNotCounted)
{
    FailingDiskFixture fx;
    {
        auto writer = std::make_shared<DataPartStorageOnDiskPacked>(fx.volume, /*root_path=*/"", "part", ReadSettings{}, false);
        writer->beginTransaction();
        auto out = writer->writeFile("skp_idx.packed", 4096, WriteMode::Rewrite, WriteSettings{});
        writeString("archive", *out);
        out->finalize();
        writer->commitTransaction();
    }

    const String data_path = "part/data.packed";
    const size_t reads_before = fx.disk->readsOf(data_path);
    fx.disk->failReadsOf(data_path, reads_before + 2, /*remove_before_throw_=*/true);

    auto storage = std::make_shared<DataPartStorageOnDiskPacked>(fx.volume, /*root_path=*/"", "part", ReadSettings{}, true);
    EXPECT_EQ(fx.disk->readsOf(data_path), reads_before + 1);
    EXPECT_EQ(probeExpectingMiss(*storage), 0u);
    EXPECT_EQ(fx.disk->readsOf(data_path), reads_before + 2);
    EXPECT_FALSE(fx.disk->existsFile(data_path));
    EXPECT_EQ(fx.disk->failedReadsOutsideScope(), 0u);
}

TEST(DetachedPartChecksumsProbe, Declared404OfChecksumsIsRecordedAndPartIgnored)
{
    MainThreadStatus::getInstance();
    getActivePartsLoadingThreadPool().initializeWithDefaultSettingsIfNotInitialized();
    getOutdatedPartsLoadingThreadPool().initializeWithDefaultSettingsIfNotInitialized();
    getUnexpectedPartsLoadingThreadPool().initializeWithDefaultSettingsIfNotInitialized();
    getPartsCleaningThreadPool().initializeWithDefaultSettingsIfNotInitialized();
    FailingDiskFixture fx;
    const auto context = Context::createCopy(getContext().context);

    StorageInMemoryMetadata metadata;
    ColumnsDescription columns;
    columns.add(ColumnDescription("a", std::make_shared<DataTypeUInt64>()));
    metadata.setColumns(columns);
    auto order_by_ast = makeASTFunction("tuple");
    metadata.sorting_key = KeyDescription::getKeyFromAST(order_by_ast, metadata.columns, {}, context);
    metadata.primary_key = KeyDescription::getKeyFromAST(order_by_ast, metadata.columns, {}, context);
    metadata.primary_key.definition_ast = nullptr;
    metadata.partition_key = KeyDescription::getKeyFromAST(nullptr, metadata.columns, {}, context);
    auto table = std::make_shared<StorageMergeTree>(
        StorageID("test_db", "detached_checksums_probe"),
        "store/detached_checksums_probe/",
        metadata,
        LoadingStrictnessLevel::ATTACH,
        context,
        /*date_column_name=*/"",
        MergeTreeData::MergingParams{},
        std::make_unique<MergeTreeSettings>(context->getMergeTreeSettings()));

    const String checksums_path = "part/checksums.txt";
    {
        auto out = fx.disk->writeFile(checksums_path, DBMS_DEFAULT_BUFFER_SIZE, WriteMode::Rewrite, WriteSettings{});
        writeString("checksums", *out);
        out->finalize();
    }
    fx.disk->failReadsOf(checksums_path, /*from_read=*/1);

    auto part = MergeTreeDataPartBuilder(*table, "all_1_1_0", fx.volume, /*root_path=*/"", "part", ReadSettings{}, PartDirIntent::OpenExisting)
                    .withPartType(MergeTreeDataPartType::Wide)
                    .withPartStorageType(MergeTreeDataPartStorageType::Full)
                    .build();

    const auto before = s3ErrorCount();
    EXPECT_FALSE(StorageReplicatedMergeTree::tryLoadDetachedPartChecksums(*part, "all_1_1_0", getLogger("DetachedPartChecksumsProbe")));
    EXPECT_EQ(fx.disk->readsOf(checksums_path), 1u);
    EXPECT_EQ(s3ErrorCount() - before, 1u);
    EXPECT_EQ(fx.disk->failedReadsOutsideScope(), 0u);
    EXPECT_FALSE(Expect404ResponseScope::is404Expected());

    table->flushAndShutdown();
}

#endif
