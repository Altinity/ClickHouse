#include <gtest/gtest.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedTransaction.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasInlineCandidateWriteBuffer.h>
#include <Disks/tests/cas_test_helpers.h>
#include <IO/ReadHelpers.h>
#include <IO/ReadSettings.h>
#include <IO/WriteBufferFromString.h>
#include <Common/CurrentThread.h>
#include <Common/Exception.h>
#include <Common/MemoryTracker.h>
#include <Common/ProfileEvents.h>
#include <Common/ThreadStatus.h>
#include <Disks/DiskObjectStorage/ObjectStorages/Local/LocalObjectStorage.h>

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <optional>

namespace ProfileEvents
{
    extern const Event CASInlineWriteMemoryBudgetSpills;
}

namespace DB::ErrorCodes
{
    extern const int CAS_OWNERSHIP_CONFLICT;
    extern const int CORRUPTED_DATA;
    extern const int INCORRECT_DATA;
}

/// A part or a nested scratch storage whose small files sum past the manifest's inline budget must
/// still commit: the budget bounds what rides inside the manifest, not what a part may contain.

namespace
{

constexpr size_t kib = 1024;
constexpr size_t mib = 1024 * kib;
constexpr size_t inline_file_threshold = mib;
constexpr size_t inline_total_budget = 16 * mib;

std::shared_ptr<DB::ContentAddressedMetadataStorage> openStorage(
    DB::ObjectStoragePtr objects = DB::Cas::tests::makeLocalObjectStorageForTest())
{
    auto settings = DB::Cas::tests::makeSettingsForTest(
        "test", std::filesystem::path(objects->getCommonKeyPrefix()) / "scratch");
    auto storage = std::make_shared<DB::ContentAddressedMetadataStorage>(
        objects, "pool", "srv1", "", nullptr, settings);
    storage->startup();
    return storage;
}

/// Incompressible and different for every `seed`, so no two files share a content hash.
std::string payload(size_t size, uint64_t seed)
{
    std::string bytes(size, '\0');
    uint64_t state = seed * 0x9E3779B97F4A7C15ULL + 0xD1B54A32D192ED03ULL;
    for (size_t i = 0; i < size; ++i)
    {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        bytes[i] = static_cast<char>(state >> 56);
    }
    return bytes;
}

void writeFileTx(DB::IMetadataTransaction & tx, const std::string & path, const std::string & bytes)
{
    auto & ca_tx = dynamic_cast<DB::ContentAddressedTransaction &>(tx);
    auto buf = ca_tx.writeFile(path, 65536, DB::WriteMode::Rewrite, {});
    buf->write(bytes.data(), bytes.size());
    buf->finalize();
}

/// Reads a committed part file the way a reader does: from the manifest when inline, else from its blob.
std::string readPartFile(const DB::ContentAddressedMetadataStorage & storage, const std::string & path)
{
    if (auto in_manifest = storage.tryGetInManifestBytes(path))
        return *in_manifest;
    const auto objects = storage.getStorageObjects(path);
    if (objects.size() != 1)
        throw std::runtime_error("expected one object for " + path);
    const DB::Cas::BlobLocation location{
        .key = objects[0].remote_path,
        .offset = storage.store()->poolMeta().blob_header_len,
        .length = objects[0].bytes_size};
    auto buf = storage.readBlobPayload(location, path, DB::ReadSettings{});
    std::string got;
    DB::readStringUntilEOF(got, *buf);
    return got;
}

void expectReadsBack(
    const DB::ContentAddressedMetadataStorage & storage, const std::string & part_dir,
    const std::map<std::string, std::string> & files)
{
    for (const auto & [name, bytes] : files)
    {
        const std::string got = readPartFile(storage, part_dir + "/" + name);
        EXPECT_EQ(got.size(), bytes.size()) << name;
        EXPECT_TRUE(got == bytes) << name << " does not read back byte-identical";
    }
}

std::string commitErrorOf(DB::IMetadataTransaction & tx)
{
    try
    {
        tx.commit(DB::NoCommitOptions{});
    }
    catch (const DB::Exception & e)
    {
        return std::to_string(e.code()) + ": " + e.message();
    }
    return {};
}

DB::Cas::PartManifest manifestOf(
    DB::ContentAddressedMetadataStorage & storage, const std::string & table_uuid, const std::string & ref)
{
    const auto resolved = storage.store()->resolveRef(storage.liveNamespace(table_uuid), ref);
    if (!resolved)
        throw std::runtime_error("ref " + ref + " does not resolve");
    return storage.store()->readManifest(resolved->manifest_id);
}

uint64_t inlineTotal(const DB::Cas::PartManifest & manifest)
{
    uint64_t total = 0;
    for (const auto & e : manifest.entries)
        if (e.placement == DB::Cas::EntryPlacement::Inline)
            total += e.inline_bytes.size();
    return total;
}

/// The files one text-index segment leaves in `text_index_tmp/`, named as `BuildTextIndexTransform` names them.
std::string segmentFile(size_t segment, const std::string & index, const std::string & substream)
{
    return "text_index_tmp/tmp_all_1_2_1_" + std::to_string(segment) + "_skp_idx_" + index + substream + ".idx";
}

}

/// A merge that rebuilds text indexes commits `<part>/text_index_tmp/` as its own manifest, before the
/// part's own files exist. Its segment files are each under the per-file threshold and are many.
TEST(CASInlineCapGaps, TextIndexScratchOverTheInlineBudgetCommits)
{
    auto storage = openStorage();
    const std::string part_dir = "e01/e01e01e0-0101-4101-8101-010101010101/tmp_merge_all_1_2_1";

    std::map<std::string, std::string> files;
    for (size_t segment = 0; segment < 20; ++segment)
        files[segmentFile(segment, "idx_s", ".dct")] = payload(900 * kib, segment);

    auto tx = storage->createTransaction();
    for (const auto & [name, bytes] : files)
        writeFileTx(*tx, part_dir + "/" + name, bytes);

    const std::string error = commitErrorOf(*tx);
    ASSERT_TRUE(error.empty()) << "20 files of 900 KiB did not commit: " << error;
    expectReadsBack(*storage, part_dir, files);
    EXPECT_LE(inlineTotal(manifestOf(*storage, "e01e01e0-0101-4101-8101-010101010101", "tmp_merge_all_1_2_1")),
              inline_total_budget);
}

/// The same with every stream of a segment: a small sparse index, a dictionary and postings per segment,
/// for two indexes. No single file is large; the sum is.
TEST(CASInlineCapGaps, TextIndexScratchWithAllSubstreamsCommits)
{
    auto storage = openStorage();
    const std::string part_dir = "e02/e02e02e0-0202-4202-8202-020202020202/tmp_merge_all_1_2_1";

    std::map<std::string, std::string> files;
    uint64_t seed = 1000;
    for (const char * index : {"idx_body", "idx_attrs"})
    {
        for (size_t segment = 0; segment < 40; ++segment)
        {
            files[segmentFile(segment, index, "")] = payload(4 * kib, ++seed);
            files[segmentFile(segment, index, ".dct")] = payload(200 * kib, ++seed);
            files[segmentFile(segment, index, ".pst")] = payload(60 * kib, ++seed);
        }
    }

    auto tx = storage->createTransaction();
    for (const auto & [name, bytes] : files)
        writeFileTx(*tx, part_dir + "/" + name, bytes);

    const std::string error = commitErrorOf(*tx);
    ASSERT_TRUE(error.empty()) << "240 segment files summing to about 20 MiB did not commit: " << error;
    expectReadsBack(*storage, part_dir, files);
}

/// An ordinary part: index files are written first and the files a part load reads are written last, so a
/// rule that fills the budget in write order would push exactly the load-time files out of the manifest.
TEST(CASInlineCapGaps, PartOverTheInlineBudgetCommitsAndKeepsLoadTimeFilesInline)
{
    auto storage = openStorage();
    const std::string table = "e03/e03e03e0-0303-4303-8303-030303030303/";
    const std::string tmp_part = table + "tmp_insert_all_1_1_0";
    const std::string final_part = table + "all_1_1_0";

    std::vector<std::pair<std::string, std::string>> in_write_order;
    in_write_order.emplace_back("data.bin", payload(64 * kib, 1));
    for (size_t index = 0; index < 20; ++index)
        in_write_order.emplace_back("skp_idx_t" + std::to_string(index) + ".dct.idx", payload(900 * kib, 100 + index));
    const std::vector<std::string> load_time_files{"count.txt", "columns.txt", "serialization.json", "checksums.txt"};
    in_write_order.emplace_back("count.txt", "1000");
    in_write_order.emplace_back("columns.txt", payload(34 * kib, 2));
    in_write_order.emplace_back("serialization.json", payload(222 * kib, 3));
    in_write_order.emplace_back("checksums.txt", payload(150 * kib, 4));

    auto tx = storage->createTransaction();
    for (const auto & [name, bytes] : in_write_order)
        writeFileTx(*tx, tmp_part + "/" + name, bytes);
    tx->moveDirectory(tmp_part, final_part);

    const std::string error = commitErrorOf(*tx);
    ASSERT_TRUE(error.empty()) << "a part with 18 MiB of small index files did not commit: " << error;

    expectReadsBack(*storage, final_part, {in_write_order.begin(), in_write_order.end()});
    const auto manifest = manifestOf(*storage, "e03e03e0-0303-4303-8303-030303030303", "all_1_1_0");
    for (const auto & name : load_time_files)
    {
        const auto * entry = DB::Cas::findEntry(manifest.entries, name);
        ASSERT_TRUE(entry) << name;
        EXPECT_EQ(entry->placement, DB::Cas::EntryPlacement::Inline) << name << " must stay in the manifest";
    }
    EXPECT_LE(inlineTotal(manifest), inline_total_budget);
}

/// Rewriting an existing path and adding an empty file consume no additional inline bytes.
TEST(CASInlineCapGaps, InlineTotalExactlyAtTheBudgetCommits)
{
    auto storage = openStorage();
    const std::string part_dir = "e04/e04e04e0-0404-4404-8404-040404040404/tmp_merge_all_1_2_1";

    std::map<std::string, std::string> files;
    for (size_t segment = 0; segment < 16; ++segment)
        files[segmentFile(segment, "idx_s", ".dct")] = payload(inline_file_threshold, segment);

    auto tx = storage->createTransaction();
    for (const auto & [name, bytes] : files)
        writeFileTx(*tx, part_dir + "/" + name, bytes);

    writeFileTx(*tx, part_dir + "/" + files.begin()->first, files.begin()->second);
    files["text_index_tmp/empty.idx"] = "";
    writeFileTx(*tx, part_dir + "/text_index_tmp/empty.idx", "");

    const std::string error = commitErrorOf(*tx);
    ASSERT_TRUE(error.empty()) << "16 files of 1 MiB did not commit: " << error;
    const auto manifest = manifestOf(*storage, "e04e04e0-0404-4404-8404-040404040404", "tmp_merge_all_1_2_1");
    ASSERT_EQ(manifest.entries.size(), files.size());
    EXPECT_EQ(inlineTotal(manifest), inline_total_budget);
    for (const auto & entry : manifest.entries)
        EXPECT_EQ(entry.placement, DB::Cas::EntryPlacement::Inline) << entry.path;
    expectReadsBack(*storage, part_dir, files);
}

/// One byte more than the budget must not turn a committable write into a permanent failure.
TEST(CASInlineCapGaps, InlineTotalOneByteOverTheBudgetCommits)
{
    auto storage = openStorage();

    std::map<std::string, std::string> files;
    for (size_t segment = 0; segment < 16; ++segment)
        files[segmentFile(segment, "idx_s", ".dct")] = payload(inline_file_threshold, segment);
    files[segmentFile(16, "idx_s", "")] = "x";

    const std::string table_uuid = "e05e05e0-0505-4505-8505-050505050505";
    for (const bool reverse : {false, true})
    {
        const std::string ref = reverse ? "tmp_merge_all_3_4_1" : "tmp_merge_all_1_2_1";
        const std::string directory = "e05/" + table_uuid + "/" + ref;
        auto tx = storage->createTransaction();
        if (reverse)
        {
            for (auto it = files.rbegin(); it != files.rend(); ++it)
                writeFileTx(*tx, directory + "/" + it->first, it->second);
        }
        else
        {
            for (const auto & [name, bytes] : files)
                writeFileTx(*tx, directory + "/" + name, bytes);
        }
        ASSERT_NO_THROW(tx->commit(DB::NoCommitOptions{}));
        const auto manifest = manifestOf(*storage, table_uuid, ref);
        EXPECT_EQ(inlineTotal(manifest), 15 * mib + 1);
        for (const auto & entry : manifest.entries)
        {
            const auto placement = entry.path == files.begin()->first ? DB::Cas::EntryPlacement::Blob : DB::Cas::EntryPlacement::Inline;
            EXPECT_EQ(entry.placement, placement) << entry.path;
        }
        expectReadsBack(*storage, directory, files);
    }
}

/// A standalone rewrite of one small file of a committed part republishes the whole manifest, so the
/// files the part already holds inline count against the budget again.
TEST(CASInlineCapGaps, StandaloneWriteOntoPartAtTheBudgetCommits)
{
    auto storage = openStorage();
    const std::string table = "e06/e06e06e0-0606-4606-8606-060606060606/";
    const std::string tmp_part = table + "tmp_insert_all_1_1_0";
    const std::string final_part = table + "all_1_1_0";

    std::map<std::string, std::string> files;
    files["data.bin"] = payload(64 * kib, 1);
    for (size_t index = 0; index < 16; ++index)
        files["skp_idx_t" + std::to_string(index) + ".dct.idx"] = payload(inline_file_threshold, 100 + index);
    {
        auto tx = storage->createTransaction();
        for (const auto & [name, bytes] : files)
            writeFileTx(*tx, tmp_part + "/" + name, bytes);
        tx->moveDirectory(tmp_part, final_part);
        const std::string error = commitErrorOf(*tx);
        ASSERT_TRUE(error.empty()) << "the part at exactly the budget did not commit: " << error;
    }

    files["metadata_version.txt"] = "7";
    auto tx = storage->createTransaction();
    writeFileTx(*tx, final_part + "/metadata_version.txt", files["metadata_version.txt"]);
    const std::string error = commitErrorOf(*tx);
    ASSERT_TRUE(error.empty()) << "a 1-byte file could not be added to a committed part: " << error;
    expectReadsBack(*storage, final_part, files);
}

namespace
{

const std::string uuid = "e07e07e0-0707-4707-8707-070707070707";
const std::string table_dir = "e07/" + uuid + "/";

void writeFullBudget(DB::IMetadataTransaction & tx, const std::string & directory, const std::string & prefix = {})
{
    for (size_t i = 0; i < 16; ++i)
        writeFileTx(tx, directory + "/" + prefix + std::to_string(i) + ".idx", payload(mib, i));
}

void expectBlob(DB::ContentAddressedMetadataStorage & storage, const std::string & ref, const std::string & path, const std::string & bytes)
{
    const auto manifest = manifestOf(storage, uuid, ref);
    const auto * entry = DB::Cas::findEntry(manifest.entries, path);
    ASSERT_NE(entry, nullptr) << path;
    EXPECT_EQ(entry->placement, DB::Cas::EntryPlacement::Blob);
    EXPECT_EQ(entry->blob_size, bytes.size());
    EXPECT_EQ(entry->ref, DB::Cas::poolContentHash(storage.store()->writeAlgo(), bytes));
    EXPECT_TRUE(readPartFile(storage, table_dir + ref + "/" + path) == bytes);
}

}

TEST(CASInlineCapGaps, RepointCountsOnlyRetainedBasePaths)
{
    auto storage = openStorage();
    const std::string ref = "all_1_1_0";
    const std::string dir = table_dir + ref;
    auto tx = storage->createTransaction();
    writeFullBudget(*tx, dir);
    tx->commit(DB::NoCommitOptions{});

    tx = storage->createTransaction();
    tx->unlinkFile(dir + "/0.idx", false, true);
    writeFileTx(*tx, dir + "/1.idx", "short");
    writeFileTx(*tx, dir + "/extra.idx", payload(mib, 58));
    tx->commit(DB::NoCommitOptions{});

    const auto manifest = manifestOf(*storage, uuid, ref);
    EXPECT_EQ(inlineTotal(manifest), 15 * mib + 5);
    EXPECT_FALSE(storage->existsFile(dir + "/0.idx"));
    EXPECT_EQ(readPartFile(*storage, dir + "/1.idx"), "short");
    EXPECT_TRUE(readPartFile(*storage, dir + "/extra.idx") == payload(mib, 58));
}

TEST(CASInlineCapGaps, MoveStagedInlineFileIntoFreshPart)
{
    auto storage = openStorage();
    const std::string src = table_dir + "all_1_1_0/source.idx";
    const std::string dst_ref = "all_2_2_0";
    const std::string dst = table_dir + dst_ref + "/moved.idx";

    auto tx = storage->createTransaction();
    writeFileTx(*tx, src, "m");
    tx->moveFile(src, dst);
    tx->commit(DB::NoCommitOptions{});

    EXPECT_EQ(manifestOf(*storage, uuid, dst_ref).entries.size(), 1u);
    EXPECT_EQ(storage->tryGetInManifestBytes(dst), "m");
    EXPECT_FALSE(storage->existsFile(src));
}

TEST(CASInlineCapGaps, HardLinkCommittedInlineFileIntoFreshPart)
{
    auto storage = openStorage();
    const std::string src = table_dir + "all_1_1_0/source.idx";
    const std::string dst_ref = "all_2_2_0";
    const std::string dst = table_dir + dst_ref + "/linked.idx";
    auto tx = storage->createTransaction();
    writeFileTx(*tx, src, "x");
    tx->commit(DB::NoCommitOptions{});
    ASSERT_EQ(storage->tryGetInManifestBytes(src), "x");

    tx = storage->createTransaction();
    tx->createHardLink(src, dst);
    tx->commit(DB::NoCommitOptions{});

    EXPECT_EQ(manifestOf(*storage, uuid, dst_ref).entries.size(), 1u);
    EXPECT_EQ(storage->tryGetInManifestBytes(dst), "x");
    EXPECT_EQ(storage->tryGetInManifestBytes(src), "x");
}

TEST(CASInlineCapGaps, SpillsCommittedHardlinkWithoutChangingItsSource)
{
    auto storage = openStorage();
    const std::string src = table_dir + "all_1_1_0";
    const std::string dst_ref = "all_2_2_0";
    const std::string dst = table_dir + dst_ref;
    auto tx = storage->createTransaction();
    writeFileTx(*tx, src + "/link.idx", "x");
    writeFullBudget(*tx, dst);
    tx->commit(DB::NoCommitOptions{});

    tx = storage->createTransaction();
    tx->createHardLink(src + "/link.idx", dst + "/new.idx");
    tx->commit(DB::NoCommitOptions{});
    expectBlob(*storage, dst_ref, "new.idx", "x");
    EXPECT_EQ(storage->tryGetInManifestBytes(src + "/link.idx"), "x");
    EXPECT_TRUE(readPartFile(*storage, dst + "/15.idx") == payload(mib, 15));
}

TEST(CASInlineCapGaps, PartialMutationSpillsLargestBorrowedEntry)
{
    auto storage = openStorage();
    const std::string src = table_dir + "all_1_1_0";
    const std::string ref = "tmp_mut_all_1_1_0_2";
    const auto borrowed = payload(mib, 91);
    auto tx = storage->createTransaction();
    writeFileTx(*tx, src + "/source.idx", borrowed);
    tx->commit(DB::NoCommitOptions{});

    tx = storage->createTransaction();
    tx->createHardLink(src + "/source.idx", table_dir + ref + "/a.idx");
    writeFullBudget(*tx, table_dir + ref, "fresh");
    tx->commit(DB::NoCommitOptions{});
    expectBlob(*storage, ref, "a.idx", borrowed);
    EXPECT_TRUE(readPartFile(*storage, src + "/source.idx") == borrowed);
    for (size_t i = 0; i < 16; ++i)
        EXPECT_TRUE(readPartFile(*storage, table_dir + ref + "/fresh" + std::to_string(i) + ".idx") == payload(mib, i));
}

TEST(CASInlineCapGaps, MovingStagedInlineIntoNestedBasePreservesThatBase)
{
    auto storage = openStorage();
    const std::string ref = "tmp_merge_all_1_2_1";
    const std::string dst = table_dir + ref;
    const std::string src = table_dir + "all_3_3_0";
    auto tx = storage->createTransaction();
    writeFullBudget(*tx, dst, "text_index_tmp/");
    writeFileTx(*tx, src + "/keep.idx", "keep");
    tx->commit(DB::NoCommitOptions{});

    tx = storage->createTransaction();
    writeFileTx(*tx, src + "/transfer.idx", "m");
    tx->moveFile(src + "/transfer.idx", dst + "/new.idx");
    tx->commit(DB::NoCommitOptions{});
    expectBlob(*storage, ref, "new.idx", "m");
    EXPECT_TRUE(readPartFile(*storage, dst + "/text_index_tmp/0.idx") == payload(mib, 0));
    EXPECT_FALSE(storage->existsFile(src + "/transfer.idx"));
    EXPECT_EQ(readPartFile(*storage, src + "/keep.idx"), "keep");
}

TEST(CASInlineCapGaps, ScratchExtensionAndReplacementHaveSeparateBudgets)
{
    auto storage = openStorage();
    const std::string ref = "tmp_merge_all_1_2_1";
    const std::string dir = table_dir + ref;
    auto tx = storage->createTransaction();
    writeFullBudget(*tx, dir, "text_index_tmp/");
    writeFileTx(*tx, dir + "/text_index_tmp/small", "s");
    tx->commit(DB::NoCommitOptions{});
    expectBlob(*storage, ref, "text_index_tmp/0.idx", payload(mib, 0));

    tx = storage->createTransaction();
    writeFileTx(*tx, dir + "/text_index_tmp/later", "later");
    tx->commit(DB::NoCommitOptions{});
    EXPECT_TRUE(storage->existsFile(dir + "/text_index_tmp/0.idx"));

    tx = storage->createTransaction();
    writeFullBudget(*tx, dir);
    writeFileTx(*tx, dir + "/small", "f");
    tx->commit(DB::NoCommitOptions{});
    expectBlob(*storage, ref, "0.idx", payload(mib, 0));
    EXPECT_EQ(inlineTotal(manifestOf(*storage, uuid, ref)), 15 * mib + 1);
    EXPECT_FALSE(storage->existsFile(dir + "/text_index_tmp/later"));
    EXPECT_FALSE(storage->existsFile(dir + "/text_index_tmp/0.idx"));
}

TEST(CASInlineCapGaps, UploadReadersShareBytesAndOwnIndependentPositions)
{
    std::unique_ptr<DB::ReadBuffer> first;
    std::unique_ptr<DB::ReadBuffer> second;
    {
        auto source = DB::Cas::BlobSource::fromString("abcdef");
        auto copy = source;
        first = source.open();
        second = copy.open();
    }
    EXPECT_EQ(first->position(), second->position());
    char prefix[2];
    first->readStrict(prefix, sizeof(prefix));
    std::string tail, full;
    DB::readStringUntilEOF(tail, *first);
    DB::readStringUntilEOF(full, *second);
    EXPECT_EQ(tail, "cdef");
    EXPECT_EQ(full, "abcdef");
}

namespace
{

/// The emulated backend writes a blob into a unique temporary object under the pool's `_tmp/` before renaming it.
class FailBlobWriteStorage : public DB::LocalObjectStorage
{
public:
    using DB::LocalObjectStorage::LocalObjectStorage;
    std::string fail_key;
    std::atomic<size_t> failures{0};

    std::unique_ptr<DB::WriteBufferFromFileBase> writeObject(
        const DB::StoredObject & object, DB::WriteMode mode, std::optional<DB::ObjectAttributes> attributes,
        size_t buffer_size, const DB::WriteSettings & settings) override
    {
        if (!fail_key.empty()
            && object.remote_path.find("/_tmp/" + fail_key.substr(fail_key.rfind('/') + 1) + ".publish-") != std::string::npos)
        {
            ++failures;
            throw DB::Exception(DB::ErrorCodes::INCORRECT_DATA, "Fault while publishing the selected spill");
        }
        return LocalObjectStorage::writeObject(object, mode, std::move(attributes), buffer_size, settings);
    }
};

enum class Publication
{
    NewRef,
    Repoint,
    ReplaceScratch,
};

void checkSpillFailure(Publication mode)
{
    const auto directory_owner = DB::Cas::tests::makeLocalObjectStorageForTest();
    const auto root = directory_owner->getCommonKeyPrefix();
    auto objects = std::make_shared<FailBlobWriteStorage>(DB::LocalObjectStorageSettings("fault", root, false));
    auto storage = openStorage(objects);
    const auto ns = storage->liveNamespace(uuid);
    const std::string ref = "tmp_merge_all_1_2_1";
    const std::string dst = table_dir + ref;
    const std::string input = table_dir + "all_1_1_0";
    const bool repoint = mode == Publication::Repoint;
    {
        auto tx = storage->createTransaction();
        writeFileTx(*tx, input + "/source.idx", "input");
        if (repoint)
            writeFullBudget(*tx, dst);
        else if (mode == Publication::ReplaceScratch)
            writeFileTx(*tx, dst + "/text_index_tmp/segment", "scratch");
        tx->commit(DB::NoCommitOptions{});
    }
    const auto base = storage->store()->resolveRef(ns, ref);
    const auto bytes = repoint ? std::string("fresh") : payload(mib, 0);
    objects->fail_key = storage->store()->layout().blobKey(DB::Cas::poolContentHash(storage->store()->writeAlgo(), bytes));
    auto publish = [&]
    {
        auto tx = storage->createTransaction();
        if (!repoint)
            writeFullBudget(*tx, dst);
        writeFileTx(*tx, dst + "/extra.idx", "fresh");
        tx->commit(DB::NoCommitOptions{});
    };

    EXPECT_THROW(publish(), DB::Exception);
    ASSERT_GT(objects->failures.load(), 0);
    EXPECT_TRUE(storage->store()->livePrecommitsForTest(ns).empty());
    const auto after = storage->store()->resolveRef(ns, ref);
    if (repoint)
    {
        ASSERT_TRUE(after && base);
        EXPECT_EQ(after->manifest_id, base->manifest_id);
        EXPECT_TRUE(readPartFile(*storage, dst + "/0.idx") == payload(mib, 0));
    }
    else
        EXPECT_FALSE(after);
    EXPECT_EQ(readPartFile(*storage, input + "/source.idx"), "input");

    objects->fail_key.clear();
    if (mode == Publication::ReplaceScratch)
    {
        auto tx = storage->createTransaction();
        writeFileTx(*tx, dst + "/text_index_tmp/segment", "rebuilt scratch");
        tx->commit(DB::NoCommitOptions{});
    }
    ASSERT_NO_THROW(publish());
    expectBlob(*storage, ref, repoint ? "extra.idx" : "0.idx", bytes);
}
}

TEST(CASInlineCapGaps, FailedSpillDoesNotPublishNewRef)
{
    checkSpillFailure(Publication::NewRef);
}

TEST(CASInlineCapGaps, FailedSpillPreservesRepointBase)
{
    checkSpillFailure(Publication::Repoint);
}

TEST(CASInlineCapGaps, FailedScratchReplacementCanRebuildFromInput)
{
    checkSpillFailure(Publication::ReplaceScratch);
}

TEST(CASInlineCapGaps, RepointRefusesBaseChangedAfterSpillUpload)
{
    auto storage = openStorage();
    const std::string ref = "all_1_1_0";
    const std::string dir = table_dir + ref;
    auto tx = storage->createTransaction();
    writeFullBudget(*tx, dir);
    tx->commit(DB::NoCommitOptions{});

    tx = storage->createTransaction();
    writeFileTx(*tx, dir + "/spill.idx", "x");
    bool uploaded = false;
    bool interposed = false;
    bool rival_committed = false;
    /// The next manifest PUT after the blob PUT stages the combined manifest on the writer
    /// thread, after fan-out has joined and before promotion checks the expected base.
    storage->store()->setEventSink([&](const DB::Cas::CasEvent & event)
    {
        if (event.event_type == DB::Cas::CasLogEventType::BlobWrite)
            uploaded = true;
        if (event.event_type == DB::Cas::CasLogEventType::ManifestWrite && uploaded && !interposed)
        {
            interposed = true;
            auto rival = storage->createTransaction();
            writeFileTx(*rival, dir + "/0.idx", "winner");
            rival->commit(DB::NoCommitOptions{});
            rival_committed = true;
        }
    });
    DB::Cas::tests::expectThrowsCode(
        DB::ErrorCodes::CAS_OWNERSHIP_CONFLICT, [&] { tx->commit(DB::NoCommitOptions{}); });
    storage->store()->setEventSink(nullptr);
    ASSERT_TRUE(rival_committed);
    tx.reset();
    EXPECT_EQ(readPartFile(*storage, dir + "/0.idx"), "winner");
    EXPECT_FALSE(storage->existsFile(dir + "/spill.idx"));
    EXPECT_TRUE(storage->store()->livePrecommitsForTest(storage->liveNamespace(uuid)).empty());
}

namespace
{

void checkInlineCandidateWritePeak(size_t num_files, size_t chunks_per_file, Int64 limit)
{
#if defined(SANITIZER)
    UNUSED(num_files, chunks_per_file, limit);
    GTEST_SKIP() << "operator new is not charged to the memory tracker under sanitizers";
#else
    auto storage = openStorage();
    auto tx = storage->createTransaction();
    auto & ca_tx = dynamic_cast<DB::ContentAddressedTransaction &>(*tx);
    const std::string directory = table_dir + "all_1_1_0/";
    const Int64 peak = std::async(std::launch::async, [&]
    {
        MemoryTracker tracker(&total_memory_tracker, VariableContext::Process, /*log_peak_memory_usage_in_destructor_=*/false);
        DB::ThreadStatus thread_status;
        thread_status.memory_tracker.setParent(&tracker);
        thread_status.untracked_memory_limit = 0;

        const std::string chunk(mib, 'x');
        std::vector<std::unique_ptr<DB::WriteBufferFromFileBase>> writers;
        for (size_t i = 0; i < num_files; ++i)
            writers.push_back(ca_tx.writeFile(directory + std::to_string(i) + ".dct.idx", mib, DB::WriteMode::Rewrite, {}));
        for (size_t i = 0; i < chunks_per_file; ++i)
            for (auto & writer : writers)
                writer->write(chunk.data(), chunk.size());
        for (auto & writer : writers)
            writer->finalize();
        return tracker.getPeak();
    }).get();
    ::testing::Test::RecordProperty("peak_bytes", std::to_string(peak));
    EXPECT_LE(peak, limit);
#endif
}

}

TEST(CASInlineCandidateMemory, ALargeInlineCandidateIsNotHeldWholeInMemory)
{
    checkInlineCandidateWritePeak(1, 64, 8 * mib);
}

TEST(CASInlineCandidateMemory, TwoLargeInlineCandidatesOpenAtOnceStayBounded)
{
    checkInlineCandidateWritePeak(2, 32, 12 * mib);
}

TEST(CASInlineCandidateMemory, BytesPastTheThresholdReachScratchBeforeFinalize)
{
    auto storage = openStorage();
    auto tx = storage->createTransaction();
    auto & ca_tx = dynamic_cast<DB::ContentAddressedTransaction &>(*tx);
    const std::string path = table_dir + "all_1_1_0/skip.dct.idx";
    auto writer = ca_tx.writeFile(path, 64 * kib, DB::WriteMode::Rewrite, {});
    const auto bytes = payload(2 * mib, 13);
    writer->write(bytes.data(), bytes.size());
    writer->sync();
    const auto & scratch = storage->scratchPath();
    size_t staged_bytes = 0;
    if (std::filesystem::exists(scratch))
        for (const auto & entry : std::filesystem::directory_iterator(scratch))
            if (entry.is_regular_file())
                staged_bytes += entry.file_size();
    EXPECT_EQ(staged_bytes, bytes.size());

    writer->cancel();
    EXPECT_TRUE(!std::filesystem::exists(scratch) || std::filesystem::is_empty(scratch));
    EXPECT_FALSE(tx->tryGetInFlightFileSize(path).has_value());
}

TEST(CASInlineCandidateMemory, ThresholdPreservesPlacementAndPayload)
{
    auto storage = openStorage();
    const std::string ref = "all_1_1_0";
    const std::string dir = table_dir + ref + "/";
    const auto at_limit = payload(mib, 5);
    const auto over_limit = at_limit + 'Z';
    auto tx = storage->createTransaction();
    writeFileTx(*tx, dir + "at.idx", at_limit);
    writeFileTx(*tx, dir + "over.idx", over_limit);
    tx->commit(DB::NoCommitOptions{});

    EXPECT_TRUE(storage->tryGetInManifestBytes(dir + "at.idx") == at_limit);
    expectBlob(*storage, ref, "over.idx", over_limit);
}

TEST(CASInlineCandidateMemory, FinalizeCompactsWhenBothUnusedCapacityThresholdsAreMet)
{
    using namespace DB;
    auto check_reservation = [](size_t file_size, size_t expected_before_finalize, size_t expected_after_finalize)
    {
        SCOPED_TRACE(file_size);
        auto budget = std::make_shared<Cas::InlineWriteMemoryBudget>(2 * mib);
        Cas::InlineCandidatePayloadPtr retained;
        Cas::InlineCandidateWriteBuffer writer(
            "dict.dct.idx", 2 * kib, mib, budget,
            [] { return std::make_unique<WriteBufferFromOwnString>(); },
            [&](Cas::InlineCandidatePayloadPtr bytes) { retained = std::move(bytes); });

        const auto bytes = payload(file_size, 1);
        writer.write(bytes.data(), bytes.size());
        ASSERT_EQ(budget->reservedBytes(), expected_before_finalize);
        writer.finalize();

        ASSERT_NE(retained, nullptr);
        EXPECT_EQ(budget->reservedBytes(), expected_after_finalize);
        EXPECT_TRUE(retained->view() == bytes);
    };

    /// Both buffers are more than 25% unused. Only the second can return a full KiB.
    check_reservation(kib + 1, 2 * kib, 2 * kib);
    check_reservation(kib, 2 * kib, kib);

    /// Both buffers can return at least 1 KiB. Only the second reaches 25% unused capacity.
    check_reservation(6 * kib + 1, 8 * kib, 8 * kib);
    check_reservation(6 * kib, 8 * kib, 6 * kib);

    check_reservation(4095, 4096, 4096);
    check_reservation(600 * kib, mib, 600 * kib);
}

TEST(CASInlineCandidateMemory, LastAvailableByteCanBeReservedAndReused)
{
    using namespace DB;
    auto budget = std::make_shared<Cas::InlineWriteMemoryBudget>(1);
    Cas::InlineCandidatePayloadPtr retained;
    size_t spills = 0;
    auto write_one_byte = [&](char byte)
    {
        Cas::InlineCandidateWriteBuffer writer(
            "count.txt",
            64 * kib,
            mib,
            budget,
            [&]
            {
                ++spills;
                return std::make_unique<WriteBufferFromOwnString>();
            },
            [&](Cas::InlineCandidatePayloadPtr bytes) { retained = std::move(bytes); });
        writer.write(byte);
        writer.finalize();
    };

    write_one_byte('1');
    ASSERT_NE(retained, nullptr);
    EXPECT_EQ(retained->view(), "1");
    EXPECT_EQ(budget->reservedBytes(), 1);
    EXPECT_EQ(spills, 0);

    write_one_byte('2');
    EXPECT_EQ(retained->view(), "1");
    EXPECT_EQ(budget->reservedBytes(), 1);
    EXPECT_EQ(spills, 1);

    retained.reset();
    EXPECT_EQ(budget->reservedBytes(), 0);
    write_one_byte('3');
    ASSERT_NE(retained, nullptr);
    EXPECT_EQ(retained->view(), "3");
    EXPECT_EQ(budget->reservedBytes(), 1);
    EXPECT_EQ(spills, 1);
}

TEST(CASInlineCandidateMemory, PublishedInlineHardlinkPreservesNestedFilesAtAnyBudget)
{
    const std::string dictionary = "skp_idx_msg.dct.idx";
    const std::string segment = segmentFile(0, "msg", ".dct");
    const std::string source = table_dir + "all_1_1_0/" + dictionary;
    const std::string destination = table_dir + "tmp_mut_all_1_1_0_2/";
    const auto bytes = payload(600 * kib, 71);

    for (const bool fill_budget : {false, true})
    {
        SCOPED_TRACE(fill_budget);
        auto storage = openStorage();
        auto setup = storage->createTransaction();
        writeFileTx(*setup, source, bytes);
        writeFileTx(*setup, destination + segment, "original segment");
        setup->commit(DB::NoCommitOptions{});
        ASSERT_TRUE(storage->tryGetInManifestBytes(source) == bytes);

        auto tx = storage->createTransaction();
        auto & ca_tx = dynamic_cast<DB::ContentAddressedTransaction &>(*tx);
        std::vector<std::unique_ptr<DB::WriteBufferFromFileBase>> pressure;
        if (fill_budget)
        {
            const std::string block(mib, 'x');
            size_t reserved = 0;
            while (reserved < inline_total_budget)
            {
                /// Leave room for the old and new allocations while this writer grows.
                const size_t remaining = inline_total_budget - reserved;
                const size_t size = std::min(mib, std::max<size_t>(remaining / 2, 1));
                auto writer = ca_tx.writeFile(
                    table_dir + "all_2_2_0/" + std::to_string(pressure.size()) + ".idx", size, DB::WriteMode::Rewrite, {});
                writer->write(block.data(), size);
                writer->sync();
                pressure.emplace_back(std::move(writer));
                const size_t now = ca_tx.inlineCandidateReservedBytesForTest();
                ASSERT_GT(now, reserved);
                ASSERT_LE(now, inline_total_budget);
                reserved = now;
            }
        }
        ASSERT_EQ(ca_tx.inlineCandidateReservedBytesForTest(), fill_budget ? inline_total_budget : 0);

        const auto link = destination + dictionary;
        tx->createHardLink(source, link);
        auto reader = ca_tx.tryReadFileInFlight(link, {}, {});
        ASSERT_NE(reader, nullptr);
        std::string result;
        DB::readStringUntilEOF(result, *reader);
        EXPECT_TRUE(result == bytes);
        reader.reset();

        for (auto & writer : pressure)
            writer->cancel();
        tx->commit(DB::NoCommitOptions{});
        EXPECT_TRUE(storage->tryGetInManifestBytes(link) == bytes);
        EXPECT_TRUE(readPartFile(*storage, source) == bytes);
        EXPECT_EQ(readPartFile(*storage, destination + segment), "original segment");
    }
}

TEST(CASInlineCandidateMemory, OpenAndFinalizedWritersShareOneBudgetAcrossParts)
{
    auto storage = openStorage();
    auto tx = storage->createTransaction();
    auto & ca_tx = dynamic_cast<DB::ContentAddressedTransaction &>(*tx);
    const auto first = table_dir + "all_1_1_0/";
    const auto second = table_dir + "all_2_2_0/";
    const std::string bytes = payload(600 * kib, 27);
    for (size_t i = 0; i < 12; ++i)
        writeFileTx(*tx, first + std::to_string(i) + ".idx", bytes);
    const auto retained = ca_tx.inlineCandidateReservedBytesForTest();
    EXPECT_GE(retained, 12 * bytes.size());
    EXPECT_LE(retained, inline_total_budget);

    std::vector<std::unique_ptr<DB::WriteBufferFromFileBase>> writers;
    for (size_t i = 0; i < 20; ++i)
    {
        auto writer = ca_tx.writeFile(second + std::to_string(i) + ".idx", 64 * kib, DB::WriteMode::Rewrite, {});
        writer->write(bytes.data(), bytes.size());
        writer->sync();
        EXPECT_LE(ca_tx.inlineCandidateReservedBytesForTest(), inline_total_budget);
        writers.push_back(std::move(writer));
    }

    /// All files are smaller than the per-file threshold. Scratch here must be caused by transaction pressure.
    ASSERT_TRUE(std::filesystem::is_directory(storage->scratchPath()));
    EXPECT_FALSE(std::filesystem::is_empty(storage->scratchPath()));
    for (auto & writer : writers)
        writer->cancel();
    EXPECT_EQ(ca_tx.inlineCandidateReservedBytesForTest(), retained);
    EXPECT_TRUE(std::filesystem::is_empty(storage->scratchPath()));
}

TEST(CASInlineCandidateMemory, ManifestPlacementIsIndependentOfLocalSpillOrder)
{
    constexpr size_t file_count = 64;
    constexpr size_t file_size = 600 * kib;
    constexpr size_t inline_count = inline_total_budget / file_size;
    constexpr size_t blob_count = file_count - inline_count;
    const auto filename = [](size_t i) { return fmt::format("skp_idx_msg_{:02}.dct.idx", i); };

    std::array<std::array<bool, file_count>, 2> in_memory{};
    for (size_t pass = 0; pass < in_memory.size(); ++pass)
    {
        SCOPED_TRACE(pass);
        auto storage = openStorage();
        const std::string ref = "all_1_1_0";
        const std::string dir = table_dir + ref + "/";
        auto tx = storage->createTransaction();
        auto & ca_tx = dynamic_cast<DB::ContentAddressedTransaction &>(*tx);
        const auto & events = DB::CurrentThread::getProfileEvents();
        const auto spills_before = events[ProfileEvents::CASInlineWriteMemoryBudgetSpills];
        size_t reserved = 0;
        for (size_t n = 0; n < file_count; ++n)
        {
            const size_t i = pass == 0 ? n : file_count - 1 - n;
            writeFileTx(*tx, dir + filename(i), payload(file_size, i));
            const size_t after = ca_tx.inlineCandidateReservedBytesForTest();
            ASSERT_LE(after, inline_total_budget);
            ASSERT_GE(after, reserved);
            in_memory[pass][i] = after > reserved;
            reserved = after;
        }

        const auto disk_files = std::ranges::count(in_memory[pass], false);
        ASSERT_TRUE(std::filesystem::is_directory(storage->scratchPath()));
        EXPECT_EQ(std::ranges::distance(std::filesystem::directory_iterator(storage->scratchPath())), disk_files);
        EXPECT_EQ(events[ProfileEvents::CASInlineWriteMemoryBudgetSpills] - spills_before, static_cast<size_t>(disk_files));
        tx->commit(DB::NoCommitOptions{});

        const auto manifest = manifestOf(*storage, uuid, ref);
        ASSERT_EQ(manifest.entries.size(), file_count);
        EXPECT_EQ(inlineTotal(manifest), inline_count * file_size);
        for (size_t i = 0; i < file_count; ++i)
        {
            const auto name = filename(i);
            const auto * entry = DB::Cas::findEntry(manifest.entries, name);
            ASSERT_NE(entry, nullptr) << name;
            /// Equal sizes make the relative path the tie-breaker. The first names must become blobs in both runs.
            EXPECT_EQ(entry->placement, i < blob_count ? DB::Cas::EntryPlacement::Blob : DB::Cas::EntryPlacement::Inline) << name;
            EXPECT_TRUE(readPartFile(*storage, dir + name) == payload(file_size, i)) << name;
        }
        const std::string order = pass == 0 ? "forward_" : "reverse_";
        ::testing::Test::RecordProperty(order + "reserved_before_commit", std::to_string(reserved));
        ::testing::Test::RecordProperty(order + "local_files", std::to_string(disk_files));
    }

    /// Both final placements include a file that changed its staging source when written in reverse order.
    const auto & [forward, reverse] = in_memory;
    EXPECT_FALSE(std::equal(forward.begin(), forward.begin() + blob_count, reverse.begin()));
    EXPECT_FALSE(std::equal(forward.begin() + blob_count, forward.end(), reverse.begin() + blob_count));
}

namespace
{

std::vector<std::unique_ptr<DB::WriteBufferFromFileBase>> openWritersToForceLocalSpill(
    DB::ContentAddressedTransaction & tx, const std::string & bytes)
{
    const auto directory = table_dir + "all_1_1_0/";
    std::vector<std::unique_ptr<DB::WriteBufferFromFileBase>> writers;
    /// Hold other candidates open to force at least one local spill under the same transaction.
    for (size_t i = 0; i < 32; ++i)
    {
        auto writer = tx.writeFile(directory + std::to_string(i) + ".idx", 64 * kib, DB::WriteMode::Rewrite, {});
        writer->write(bytes.data(), bytes.size());
        writers.push_back(std::move(writer));
    }
    return writers;
}

}

TEST(CASInlineCandidateMemory, InFlightInlineCandidatesExposePathAndSizeInMemoryAndOnDisk)
{
    auto storage = openStorage();
    auto tx = storage->createTransaction();
    auto & ca_tx = dynamic_cast<DB::ContentAddressedTransaction &>(*tx);
    const auto dir = table_dir + "all_2_2_0/";
    const auto spilled_path = dir + "spilled.idx";
    const auto memory_path = dir + "memory.idx";
    const auto bytes = payload(600 * kib, 42);

    auto writers = openWritersToForceLocalSpill(ca_tx, bytes);
    writeFileTx(*tx, spilled_path, bytes);
    for (auto & writer : writers)
        writer->cancel();
    ASSERT_EQ(ca_tx.inlineCandidateReservedBytesForTest(), 0);
    ASSERT_EQ(std::ranges::distance(std::filesystem::directory_iterator(storage->scratchPath())), 1);

    writeFileTx(*tx, memory_path, bytes);
    ASSERT_GE(ca_tx.inlineCandidateReservedBytesForTest(), bytes.size());

    for (const auto & path : {spilled_path, memory_path})
    {
        SCOPED_TRACE(path);
        const auto objects = tx->tryGetInFlightStorageObjects(path);
        ASSERT_TRUE(objects.has_value());
        ASSERT_EQ(objects->size(), 1u);
        EXPECT_TRUE(objects->front().remote_path.empty());
        EXPECT_EQ(objects->front().local_path, path);
        EXPECT_EQ(objects->front().bytes_size, bytes.size());
    }
}

TEST(CASInlineCandidateMemory, LocalSpillCanStillBecomeInlineAndReadersRetainTheirSource)
{
    auto storage = openStorage();
    auto tx = storage->createTransaction();
    auto & ca_tx = dynamic_cast<DB::ContentAddressedTransaction &>(*tx);
    const auto second = table_dir + "all_2_2_0/";
    const auto bytes = payload(600 * kib, 42);
    auto writers = openWritersToForceLocalSpill(ca_tx, bytes);

    const auto path = second + "dict.dct.idx";
    ASSERT_TRUE(std::filesystem::is_directory(storage->scratchPath()));
    const auto before = std::distance(std::filesystem::directory_iterator(storage->scratchPath()), std::filesystem::directory_iterator{});
    auto probe = ca_tx.writeFile(path, 64 * kib, DB::WriteMode::Rewrite, {});
    probe->write(bytes.data(), bytes.size());
    probe->finalize();
    const auto after = std::distance(std::filesystem::directory_iterator(storage->scratchPath()), std::filesystem::directory_iterator{});
    ASSERT_EQ(after, before + 1);

    auto reader = ca_tx.tryReadFileInFlight(path, {}, {});
    ASSERT_NE(reader, nullptr);
    for (auto & writer : writers)
        writer->cancel();
    tx->commit(DB::NoCommitOptions{});
    tx.reset();
    EXPECT_TRUE(storage->tryGetInManifestBytes(path) == bytes);
    std::string result;
    DB::readStringUntilEOF(result, *reader);
    EXPECT_TRUE(result == bytes);
    reader.reset();
    EXPECT_TRUE(std::filesystem::is_empty(storage->scratchPath()));
}

TEST(CASInlineCandidateMemory, CorruptedLocalDictionaryDoesNotPublishPart)
{
    auto storage = openStorage();
    auto tx = storage->createTransaction();
    auto & ca_tx = dynamic_cast<DB::ContentAddressedTransaction &>(*tx);
    const std::string ref = "all_2_2_0";
    const auto ns = storage->liveNamespace(uuid);
    ASSERT_FALSE(storage->store()->resolveRef(ns, ref));

    const std::string bytes(600 * kib, 'd');
    auto writers = openWritersToForceLocalSpill(ca_tx, bytes);
    writeFileTx(*tx, table_dir + ref + "/dict.dct.idx", bytes);
    for (auto & writer : writers)
        writer->cancel();

    /// Only the finalized dictionary remains in scratch after cancelling the other writers.
    const auto & scratch = storage->scratchPath();
    ASSERT_TRUE(std::filesystem::is_directory(scratch));
    ASSERT_EQ(std::ranges::distance(std::filesystem::directory_iterator(scratch)), 1);
    const auto staged_dictionary = std::filesystem::directory_iterator(scratch)->path();
    ASSERT_EQ(std::filesystem::file_size(staged_dictionary), bytes.size());

    std::fstream file(staged_dictionary, std::ios::binary | std::ios::in | std::ios::out);
    ASSERT_EQ(file.get(), 'd');
    file.seekp(0);
    file.put('D');
    file.close();
    ASSERT_TRUE(file.good());
    ASSERT_EQ(std::filesystem::file_size(staged_dictionary), bytes.size());

    DB::Cas::tests::expectThrowsCodeWithMessage(
        DB::ErrorCodes::CORRUPTED_DATA, "dict.dct.idx", [&] { tx->commit(DB::NoCommitOptions{}); });
    EXPECT_FALSE(storage->store()->resolveRef(ns, ref));
}

TEST(CASInlineCandidateMemory, InlinePlacementReleasesOnlyTheMaterializedPath)
{
    auto storage = openStorage();
    const std::string src_ref = "all_1_1_0";
    const std::string dst_ref = "all_2_2_0";
    const auto src = table_dir + src_ref + "/";
    const auto dst = table_dir + dst_ref;
    {
        auto setup = storage->createTransaction();
        writeFullBudget(*setup, dst);
        setup->commit(DB::NoCommitOptions{});
    }

    auto tx = storage->createTransaction();
    auto & ca_tx = dynamic_cast<DB::ContentAddressedTransaction &>(*tx);
    const auto reader_bytes = payload(600 * kib, 41);
    writeFileTx(*tx, src + "reader.idx", reader_bytes);
    const size_t reader_reservation = ca_tx.inlineCandidateReservedBytesForTest();
    ASSERT_GE(reader_reservation, reader_bytes.size());
    auto reader = ca_tx.tryReadFileInFlight(src + "reader.idx", {}, {});
    ASSERT_NE(reader, nullptr);

    const auto linked_bytes = payload(600 * kib, 42);
    writeFileTx(*tx, src + "source.idx", linked_bytes);
    tx->createHardLink(src + "source.idx", dst + "/link.idx");
    const size_t shared_reservations = ca_tx.inlineCandidateReservedBytesForTest();
    ASSERT_GE(shared_reservations, reader_reservation + linked_bytes.size());
    const auto unshared_bytes = payload(600 * kib, 43);
    writeFileTx(*tx, src + "unshared.idx", unshared_bytes);
    ASSERT_GT(ca_tx.inlineCandidateReservedBytesForTest(), shared_reservations);

    /// The source part publishes first. Only the open reader and the destination hardlink still need their sources.
    std::optional<size_t> reserved_after_source_publish;
    storage->setAfterPromoteHookForTest(
        {storage->liveNamespace(uuid), src_ref}, [&] { reserved_after_source_publish = ca_tx.inlineCandidateReservedBytesForTest(); });
    tx->commit(DB::NoCommitOptions{});
    EXPECT_EQ(reserved_after_source_publish, shared_reservations);
    EXPECT_TRUE(storage->tryGetInManifestBytes(src + "unshared.idx") == unshared_bytes);
    EXPECT_TRUE(storage->tryGetInManifestBytes(src + "source.idx") == linked_bytes);
    expectBlob(*storage, dst_ref, "link.idx", linked_bytes);
    EXPECT_EQ(ca_tx.inlineCandidateReservedBytesForTest(), reader_reservation);

    std::string result;
    DB::readStringUntilEOF(result, *reader);
    EXPECT_TRUE(result == reader_bytes);
    reader.reset();
    EXPECT_EQ(ca_tx.inlineCandidateReservedBytesForTest(), 0);
}

TEST(CASInlineCandidateMemory, HardlinkSharesOneReservationUntilTheLastOwnerReleasesIt)
{
    auto storage = openStorage();
    auto tx = storage->createTransaction();
    auto & ca_tx = dynamic_cast<DB::ContentAddressedTransaction &>(*tx);
    const auto dir = table_dir + "all_1_1_0/";
    const auto bytes = payload(600 * kib, 17);
    writeFileTx(*tx, dir + "source.idx", bytes);
    const size_t retained = ca_tx.inlineCandidateReservedBytesForTest();
    ASSERT_GE(retained, bytes.size());
    tx->createHardLink(dir + "source.idx", dir + "link.idx");
    EXPECT_EQ(ca_tx.inlineCandidateReservedBytesForTest(), retained);
    auto reader = ca_tx.tryReadFileInFlight(dir + "link.idx", {}, {});
    ASSERT_NE(reader, nullptr);
    tx->unlinkFile(dir + "source.idx", false, true);
    tx->unlinkFile(dir + "link.idx", false, true);
    EXPECT_EQ(ca_tx.inlineCandidateReservedBytesForTest(), retained);
    std::string result;
    DB::readStringUntilEOF(result, *reader);
    EXPECT_TRUE(result == bytes);
    reader.reset();
    EXPECT_EQ(ca_tx.inlineCandidateReservedBytesForTest(), 0);
}

TEST(CASInlineCandidateMemory, FailedRegistrationReturnsTheMemoryReservation)
{
    auto storage = openStorage();
    auto tx = storage->createTransaction();
    auto & ca_tx = dynamic_cast<DB::ContentAddressedTransaction &>(*tx);
    const auto path = table_dir + "all_1_1_0/dict.dct.idx";
    ca_tx.failNextFileRegistrationForTest();
    EXPECT_THROW(writeFileTx(*tx, path, payload(600 * kib, 51)), DB::Exception);
    EXPECT_EQ(ca_tx.inlineCandidateReservedBytesForTest(), 0);
    EXPECT_FALSE(ca_tx.tryGetInFlightFileSize(path).has_value());
    writeFileTx(*tx, path, "retry");
    tx->commit(DB::NoCommitOptions{});
    EXPECT_EQ(readPartFile(*storage, path), "retry");
}

/// A failed finalize removes the local file of its writer. A later write of the same content must upload its
/// own file, and the failed path must not reach the manifest.
TEST(CASInlineCandidateMemory, SpilledFileAfterAFailedRegistrationUploadsFromItsOwnSource)
{
    auto storage = openStorage();
    auto tx = storage->createTransaction();
    auto & ca_tx = dynamic_cast<DB::ContentAddressedTransaction &>(*tx);
    const std::string ref = "all_1_1_0";
    const auto bytes = payload(2 * mib, 52);

    ca_tx.failNextFileRegistrationForTest();
    EXPECT_THROW(writeFileTx(*tx, table_dir + ref + "/failed.idx", bytes), DB::Exception);
    EXPECT_FALSE(ca_tx.tryGetInFlightFileSize(table_dir + ref + "/failed.idx").has_value());
    ASSERT_TRUE(std::filesystem::is_directory(storage->scratchPath()));
    EXPECT_TRUE(std::filesystem::is_empty(storage->scratchPath())) << "the failed write left its file";

    writeFileTx(*tx, table_dir + ref + "/written.idx", bytes);
    EXPECT_EQ(std::ranges::distance(std::filesystem::directory_iterator(storage->scratchPath())), 1);
    EXPECT_EQ(commitErrorOf(*tx), "");
    expectBlob(*storage, ref, "written.idx", bytes);
    EXPECT_EQ(DB::Cas::findEntry(manifestOf(*storage, uuid, ref).entries, "failed.idx"), nullptr);
}

TEST(CASInlineCandidateMemory, FailedLocalSpillReleasesAnOpenWritersReservation)
{
    using namespace DB;
    auto budget = std::make_shared<Cas::InlineWriteMemoryBudget>(4 * kib);
    Cas::InlineCandidateWriteBuffer writer(
        "pressure.idx", 64 * kib, mib, budget,
        []() -> std::unique_ptr<WriteBuffer> { throw std::runtime_error("injected local staging failure"); },
        [](Cas::InlineCandidatePayloadPtr) { FAIL() << "failed write was finalized"; });

    const std::string block(3 * kib, 'a');
    writer.write(block.data(), block.size());
    const auto allocated = budget->reservedBytes();
    writer.next();
    EXPECT_EQ(budget->reservedBytes(), allocated);
    EXPECT_GE(allocated, block.size());
    EXPECT_THROW(writer.write(block.data(), block.size()), std::runtime_error);
    EXPECT_TRUE(writer.isCanceled());
    EXPECT_EQ(budget->reservedBytes(), 0);
}
