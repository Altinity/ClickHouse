#include <gtest/gtest.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Disks/DiskObjectStorage/ObjectStorages/Local/LocalObjectStorage.h>
#include <Disks/tests/cas_test_helpers.h>
#include <Common/Exception.h>

#include <filesystem>
#include <memory>

/// `SYSTEM CAS GC REBUILD` on a content-addressed disk that cannot run GC is refused before any scheduler exists.

namespace DB::ErrorCodes
{
extern const int BAD_ARGUMENTS;
extern const int READONLY;
}

namespace DB::ContentAddressedSetting
{
extern const ContentAddressedSettingsBool gc_enabled;
}

using namespace DB;

TEST(CASGCRebuildCommand, ReadOnlyDiskRefuses)
{
    auto settings = Cas::tests::makeSettingsForTest("test", std::filesystem::temp_directory_path() / "ca_rebuild_refusal_ro_scratch");
    auto writable_os = Cas::tests::makeLocalObjectStorageForTest();
    const std::string root = writable_os->getCommonKeyPrefix();
    {
        auto writer = std::make_shared<ContentAddressedMetadataStorage>(writable_os, "pool", "srv1", "", nullptr, settings);
        writer->startup();
        writer->shutdown();
    }

    auto read_only_os = std::make_shared<LocalObjectStorage>(LocalObjectStorageSettings("test", root, /*read_only_=*/true));
    auto storage = std::make_shared<ContentAddressedMetadataStorage>(read_only_os, "pool", "srv1", "", nullptr, settings);
    storage->startup();

    for (const bool force : {false, true})
        Cas::tests::expectThrowsCodeWithMessage(ErrorCodes::READONLY, "Content-addressed disk is opened read-only: GC rebuild is rejected",
            [&] { storage->queueGcRebuild(force); });
    EXPECT_FALSE(storage->gcHealth().has_value()) << "a refused request created a scheduler";
}

TEST(CASGCRebuildCommand, DiskWithGcDisabledRefuses)
{
    auto settings = Cas::tests::makeSettingsForTest("test", std::filesystem::temp_directory_path() / "ca_rebuild_refusal_off_scratch");
    settings[ContentAddressedSetting::gc_enabled] = false;
    auto storage = std::make_shared<ContentAddressedMetadataStorage>(
        Cas::tests::makeLocalObjectStorageForTest(), "pool", "srv1", "", nullptr, settings);
    storage->startup();

    for (const bool force : {false, true})
        Cas::tests::expectThrowsCodeWithMessage(ErrorCodes::BAD_ARGUMENTS, "Garbage collection is not enabled on this content-addressed disk",
            [&] { storage->queueGcRebuild(force); });
    EXPECT_FALSE(storage->gcHealth().has_value()) << "a refused request created a scheduler";
}
