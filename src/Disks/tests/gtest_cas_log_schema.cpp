#include <gtest/gtest.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasEvent.h>
#include "cas_enum_column_check.h"
#include "cas_log_triples.h"
#include <Interpreters/ContentAddressedLog.h>
#include <Columns/IColumn.h>
#include <Core/Field.h>
#include <DataTypes/DataTypeArray.h>
#include <base/EnumReflection.h>
#include <fmt/format.h>
#include <set>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

using namespace DB::Cas;
using DB::Cas::tests::casLogTriples;
using DB::Cas::tests::isKnownCasLogTriple;

namespace
{

template <typename E>
std::vector<std::string_view> namesOf()
{
    std::vector<std::string_view> result;
    for (const auto & [value, name] : magic_enum::enum_entries<E>())
        result.push_back(name);
    return result;
}

/// `event_type` and `reason` store these names; a rename changes rows already on disk.
const std::vector<std::string_view> golden_event_types = {
    "BuildStart", "BlobIntentObserve", "BlobReuse", "BlobWrite", "ManifestWrite", "PrecommitAdd", "RefPublish",
    "RefRepoint", "RefMove", "RefDrop", "BuildAbort", "PrecommitRemove", "ManifestRead", "ManifestActivate",
    "ManifestRelease", "BlobCondemn", "BlobDeleteSchedule", "BlobSpare", "BlobDelete", "BlobIntentAdopt",
    "BlobIntentDelete", "BlobHeaderValidate", "ManifestDelete", "NamespaceFoldHold", "PrecommitSkip", "MountFence",
    "GCStateRebuild", "MountClaim", "MountLeaseRenew", "MountRemount", "MountRelease", "ForeignInterferenceDetect",
    "PoolMemberRemoveStart", "NamespaceRemove", "PoolMemberRemove",
};

const std::vector<std::string_view> golden_reasons = {
    "None", "AttemptRetried", "BlobReferencedAgain", "BlobReferencedByManifest", "BodyAbsentOrReplaced",
    "CheckpointInvalid", "DelayDisabled", "ErrorPermanent", "FenceLost", "ForgetInProgress", "HeldManifestMissing",
    "HolderEpochDiffers", "HolderEpochNewer", "HolderEpochSame", "HolderFenced", "HolderForeign", "HolderMaybeAlive",
    "HolderObservedDead", "HolderRetired", "HolderShutDown", "IntentPresent", "LeaseDeadlineExceeded",
    "ManifestIdMismatch", "ManifestInvalid", "ManifestMissing", "ManifestNamespaceMismatch", "MemberRejoined",
    "NamespaceRemoved", "ObjectAbsent", "OutcomeReadBack", "OutcomeUnresolved", "OwnerChanged", "OwnerRetired",
    "PoolIdentityLost", "PoolReplaced", "PoolStateUnknown", "PoolUnreachable", "PoolVanished",
    "PrecommitManifestPending", "RefLogGap", "RefLogInvalid", "RefLogSealUnconsumed", "RefLogWitnessLost",
    "ReleasedManifestMissing", "RequestDeadlineExceeded", "RetirementUnverified", "ServerStopping", "SlotAbsent",
    "SlotFenced", "SlotOwnedBySelf", "SlotStateUncertain", "VersionUnrecognized", "WriterDead", "WriterSuperseded",
    "GcLeaseHeld", "GcStateHealthy", "GcStateInvalid",
};

using T = CasLogEventType;
using S = CasEventStatus;
using R = CasReasonCode;


}

TEST(CASLogSchema, EventTypeNamesAreStable)
{
    EXPECT_EQ(namesOf<CasLogEventType>(), golden_event_types);
}

TEST(CASLogSchema, StatusNamesAndNumbersAreStable)
{
    std::vector<std::pair<std::string_view, int>> actual;
    for (const auto & [value, name] : magic_enum::enum_entries<CasEventStatus>())
        actual.emplace_back(name, static_cast<int>(value));
    const std::vector<std::pair<std::string_view, int>> expected
        = {{"Ok", 1}, {"Skipped", 2}, {"Conflict", 3}, {"Deferred", 4}, {"Failed", 5}};
    EXPECT_EQ(actual, expected);
}

TEST(CASLogSchema, ReasonNamesAreStable)
{
    EXPECT_EQ(namesOf<CasReasonCode>(), golden_reasons);
}

TEST(CASLogSchema, EveryTripleIsListedOnce)
{
    std::set<std::tuple<T, S, R>> seen;
    for (const auto & [type, status, reason] : casLogTriples())
        EXPECT_TRUE(seen.emplace(type, status, reason).second) << "duplicate triple " << magic_enum::enum_name(type);
}

TEST(CASLogSchema, EveryEventTypeIsListed)
{
    std::set<T> types;
    for (const auto & [type, status, reason] : casLogTriples())
        types.insert(type);
    EXPECT_EQ(types.size(), magic_enum::enum_count<CasLogEventType>());
}

TEST(CASLogSchema, EveryReasonIsListed)
{
    std::set<R> reasons;
    for (const auto & [type, status, reason] : casLogTriples())
        reasons.insert(reason);
    EXPECT_EQ(reasons.size(), magic_enum::enum_count<CasReasonCode>());
}

TEST(CASLogSchema, UnproducedTripleIsUnknown)
{
    EXPECT_FALSE(isKnownCasLogTriple(T::BuildStart, S::Failed, R::None));
    EXPECT_FALSE(isKnownCasLogTriple(T::MountClaim, S::Ok, R::None));
}

TEST(CASLogSchema, NewEventHasNoMeasures)
{
    const CasEvent event;
    EXPECT_EQ(event.status, CasEventStatus::Ok);
    EXPECT_EQ(event.reason, CasReasonCode::None);
    EXPECT_FALSE(event.payload_bytes.has_value());
    EXPECT_FALSE(event.stored_bytes.has_value());
    EXPECT_FALSE(event.duration_microseconds.has_value());
    EXPECT_FALSE(event.attempts.has_value());
    EXPECT_FALSE(event.head_attempts.has_value());
    EXPECT_FALSE(event.is_head_first_attempt_timed_out.has_value());
    EXPECT_EQ(event.files_count, 0u);
    EXPECT_TRUE(event.files.empty());
}

namespace
{

using DB::ContentAddressedLogElement;

const std::vector<std::pair<std::string_view, std::string_view>> golden_columns = {
    {"hostname", "LowCardinality(String)"},
    {"event_date", "Date"},
    {"event_time", "DateTime"},
    {"event_time_microseconds", "DateTime64(6)"},
    {"query_id", "String"},
    {"thread_id", "UInt64"},
    {"thread_name", "String"},
    {"event_type", "LowCardinality(String)"},
    {"status", "Enum8('Ok' = 1, 'Skipped' = 2, 'Conflict' = 3, 'Deferred' = 4, 'Failed' = 5)"},
    {"reason", "LowCardinality(String)"},
    {"error_code", "Int32"},
    {"error", "String"},
    {"disk_name", "LowCardinality(String)"},
    {"server_root_id", "LowCardinality(String)"},
    {"namespace", "LowCardinality(String)"},
    {"namespace_life_id", "String"},
    {"ref_name", "String"},
    {"manifest_id", "String"},
    {"build_id", "String"},
    {"ref_log_id", "String"},
    {"blob_hash", "String"},
    {"object_key", "String"},
    {"object_version", "String"},
    {"writer_epoch", "UInt64"},
    {"old_ref_name", "String"},
    {"old_manifest_id", "String"},
    {"old_object_version", "String"},
    {"old_writer_epoch", "UInt64"},
    {"gc_round_number", "UInt64"},
    {"gc_round_attempt_id", "String"},
    {"gc_condemn_round_number", "UInt64"},
    {"remount_number", "UInt64"},
    {"lease_renewal_number", "UInt64"},
    {"lease_write_id", "String"},
    {"payload_bytes", "Nullable(UInt64)"},
    {"stored_bytes", "Nullable(UInt64)"},
    {"duration_microseconds", "Nullable(UInt64)"},
    {"attempts", "Nullable(UInt64)"},
    {"head_attempts", "Nullable(UInt64)"},
    {"is_head_first_attempt_timed_out", "Nullable(UInt8)"},
    {"transport", "LowCardinality(String)"},
    {"files_count", "UInt64"},
    {"is_files_truncated", "UInt8"},
    {"files.name", "Array(String)"},
    {"files.storage", "Array(Enum8('inline' = 1, 'blob' = 2))"},
    {"files.payload_bytes", "Array(UInt64)"},
    {"files.blob_hash", "Array(String)"},
};

/// One appended row, by column name.
class Row
{
public:
    explicit Row(const ContentAddressedLogElement & element)
        : description(ContentAddressedLogElement::getColumnsDescription())
    {
        for (const auto & column : description)
            columns.push_back(column.type->createColumn());
        element.appendToBlock(columns);
    }

    DB::Field operator[](std::string_view name) const
    {
        size_t i = 0;
        for (const auto & column : description)
        {
            if (column.name == name)
            {
                EXPECT_EQ(columns[i]->size(), 1u) << name;
                return (*columns[i])[0];
            }
            ++i;
        }
        ADD_FAILURE() << "no column " << name;
        return {};
    }

private:
    DB::ColumnsDescription description;
    DB::MutableColumns columns;
};

ContentAddressedLogElement elementOf(CasEvent event, size_t cap = 10000)
{
    return ContentAddressedLogElement::fromEvent(std::move(event), "local", cap);
}

DB::Field u64(UInt64 value)
{
    return DB::Field(value);
}

CasLogFile blobFile(String name, UInt64 payload_bytes, String hash)
{
    return CasLogFile{.name = std::move(name), .storage = CasLogFileStorage::Blob, .payload_bytes = payload_bytes, .blob_hash = std::move(hash)};
}

}

TEST(CASLogSchema, ColumnsMatchTheSchemaInOrder)
{
    std::vector<std::pair<String, String>> actual;
    for (const auto & column : ContentAddressedLogElement::getColumnsDescription())
        actual.emplace_back(column.name, column.type->getName());
    ASSERT_EQ(actual.size(), golden_columns.size());
    for (size_t i = 0; i < golden_columns.size(); ++i)
    {
        EXPECT_EQ(actual[i].first, golden_columns[i].first) << "column " << i;
        EXPECT_EQ(actual[i].second, golden_columns[i].second) << golden_columns[i].first;
    }
}

TEST(CASLogSchema, TypedEventLandsColumnByColumn)
{
    CasEvent event;
    event.event_type = CasLogEventType::ManifestWrite;
    event.status = CasEventStatus::Failed;
    event.reason = CasReasonCode::ManifestInvalid;
    event.error_code = 117;
    event.error = "boom";
    event.server_root_id = "victim";
    event.namespace_ = "srv/store/abc";
    event.namespace_life_id = "fedcba9876543210fedcba9876543210";
    event.ref_name = "all_1_1_1";
    event.manifest_id = "7:3:1";
    event.build_id = "0123456789abcdef0123456789abcdef";
    event.ref_log_id = "0000000000000007-0000000000000003";
    event.blob_hash = "sha256:aa";
    event.object_key = "p/blobs/aa";
    event.object_version = "etag:v2";
    event.writer_epoch = 7;
    event.old_ref_name = "all_1_1_0";
    event.old_manifest_id = "7:2:1";
    event.old_object_version = "etag:v1";
    event.old_writer_epoch = 6;
    event.gc_round_number = 11;
    event.gc_round_attempt_id = "attempt";
    event.gc_condemn_round_number = 9;
    event.remount_number = 3;
    event.lease_renewal_number = 12;
    event.lease_write_id = "w1";
    event.payload_bytes = 100;
    event.stored_bytes = 140;
    event.duration_microseconds = 5000;
    event.attempts = 2;
    event.head_attempts = 3;
    event.is_head_first_attempt_timed_out = true;
    event.transport = "streaming";
    event.files_count = 3;
    event.files = {
        blobFile("data.bin", 60, "sha256:aa"),
        blobFile("data.cmrk", 30, "sha256:bb"),
        CasLogFile{.name = "columns.txt", .storage = CasLogFileStorage::Inline, .payload_bytes = 10, .blob_hash = ""}};

    const Row row(elementOf(std::move(event)));
    EXPECT_EQ(row["event_type"], DB::Field("ManifestWrite"));
    EXPECT_EQ(row["status"], DB::Field(Int64(static_cast<int>(CasEventStatus::Failed))));
    EXPECT_EQ(row["reason"], DB::Field("ManifestInvalid"));
    EXPECT_EQ(row["error_code"], DB::Field(Int64(117)));
    EXPECT_EQ(row["error"], DB::Field("boom"));
    EXPECT_EQ(row["server_root_id"], DB::Field("victim"));
    EXPECT_EQ(row["namespace"], DB::Field("srv/store/abc"));
    EXPECT_EQ(row["namespace_life_id"], DB::Field("fedcba9876543210fedcba9876543210"));
    EXPECT_EQ(row["ref_name"], DB::Field("all_1_1_1"));
    EXPECT_EQ(row["manifest_id"], DB::Field("7:3:1"));
    EXPECT_EQ(row["build_id"], DB::Field("0123456789abcdef0123456789abcdef"));
    EXPECT_EQ(row["ref_log_id"], DB::Field("0000000000000007-0000000000000003"));
    EXPECT_EQ(row["blob_hash"], DB::Field("sha256:aa"));
    EXPECT_EQ(row["object_key"], DB::Field("p/blobs/aa"));
    EXPECT_EQ(row["object_version"], DB::Field("etag:v2"));
    EXPECT_EQ(row["writer_epoch"], u64(7));
    EXPECT_EQ(row["old_ref_name"], DB::Field("all_1_1_0"));
    EXPECT_EQ(row["old_manifest_id"], DB::Field("7:2:1"));
    EXPECT_EQ(row["old_object_version"], DB::Field("etag:v1"));
    EXPECT_EQ(row["old_writer_epoch"], u64(6));
    EXPECT_EQ(row["gc_round_number"], u64(11));
    EXPECT_EQ(row["gc_round_attempt_id"], DB::Field("attempt"));
    EXPECT_EQ(row["gc_condemn_round_number"], u64(9));
    EXPECT_EQ(row["remount_number"], u64(3));
    EXPECT_EQ(row["lease_renewal_number"], u64(12));
    EXPECT_EQ(row["lease_write_id"], DB::Field("w1"));
    EXPECT_EQ(row["payload_bytes"], u64(100));
    EXPECT_EQ(row["stored_bytes"], u64(140));
    EXPECT_EQ(row["duration_microseconds"], u64(5000));
    EXPECT_EQ(row["attempts"], u64(2));
    EXPECT_EQ(row["head_attempts"], u64(3));
    EXPECT_EQ(row["is_head_first_attempt_timed_out"], u64(1));
    EXPECT_EQ(row["transport"], DB::Field("streaming"));
    EXPECT_EQ(row["files_count"], u64(3));
    EXPECT_EQ(row["is_files_truncated"], u64(0));
    EXPECT_EQ(row["files.name"], DB::Field(DB::Array{DB::Field("data.bin"), DB::Field("data.cmrk"), DB::Field("columns.txt")}));
    EXPECT_EQ(row["files.storage"], DB::Field(DB::Array{DB::Field(Int64(2)), DB::Field(Int64(2)), DB::Field(Int64(1))}));
    EXPECT_EQ(row["files.payload_bytes"], DB::Field(DB::Array{u64(60), u64(30), u64(10)}));
    EXPECT_EQ(row["files.blob_hash"], DB::Field(DB::Array{DB::Field("sha256:aa"), DB::Field("sha256:bb"), DB::Field("")}));
}

TEST(CASLogSchema, HeadFlagFalseIsZeroNotNull)
{
    CasEvent event;
    event.event_type = CasLogEventType::BlobWrite;
    event.head_attempts = 1;
    event.is_head_first_attempt_timed_out = false;
    const Row row(elementOf(std::move(event)));
    EXPECT_EQ(row["head_attempts"], u64(1));
    EXPECT_EQ(row["is_head_first_attempt_timed_out"], u64(0));
}

TEST(CASLogSchema, EveryFileStorageEnumeratorIsAValueOfTheFilesStorageColumn)
{
    const auto type = ContentAddressedLogElement::getColumnsDescription().get("files.storage").type;
    DB::Cas::tests::expectEnum8CoversEnumerators<CasLogFileStorage>(
        dynamic_cast<const DB::DataTypeArray &>(*type).getNestedType(), /*lower_case=*/true);
}

TEST(CASLogSchema, TypedEventWithNothingSetWritesTheMissingValues)
{
    CasEvent event;
    event.event_type = CasLogEventType::RefDrop;
    const Row row(elementOf(std::move(event)));
    for (const auto * name : {"payload_bytes", "stored_bytes", "duration_microseconds", "attempts",
                              "head_attempts", "is_head_first_attempt_timed_out"})
        EXPECT_TRUE(row[name].isNull()) << name;
    for (const auto * name : {"reason", "error", "namespace", "namespace_life_id", "ref_name", "manifest_id", "build_id",
                              "ref_log_id", "blob_hash", "object_key", "object_version", "old_ref_name", "old_manifest_id",
                              "old_object_version", "gc_round_attempt_id", "lease_write_id", "transport"})
        EXPECT_EQ(row[name], DB::Field("")) << name;
    for (const auto * name : {"writer_epoch", "old_writer_epoch", "gc_round_number", "gc_condemn_round_number",
                              "remount_number", "lease_renewal_number", "files_count", "is_files_truncated"})
        EXPECT_EQ(row[name], u64(0)) << name;
    EXPECT_EQ(row["error_code"], DB::Field(Int64(0)));
    for (const auto * name : {"files.name", "files.storage", "files.payload_bytes", "files.blob_hash"})
        EXPECT_EQ(row[name], DB::Field(DB::Array{})) << name;
}

TEST(CASLogSchema, ServerRootDefaultsToTheServerThatMadeTheRow)
{
    CasEvent event;
    event.event_type = CasLogEventType::RefDrop;
    const Row row(elementOf(std::move(event)));
    EXPECT_EQ(row["server_root_id"], DB::Field("local"));
}

TEST(CASLogSchema, FileListIsCutAtTheCap)
{
    CasEvent event;
    event.event_type = CasLogEventType::ManifestWrite;
    event.files_count = 5;
    event.payload_bytes = 15;
    for (UInt64 i = 1; i <= 5; ++i)
        event.files.push_back(blobFile(fmt::format("f{}", i), i, fmt::format("h{}", i)));
    const Row row(elementOf(std::move(event), 3));
    EXPECT_EQ(row["files.name"], DB::Field(DB::Array{DB::Field("f1"), DB::Field("f2"), DB::Field("f3")}));
    EXPECT_EQ(row["files.blob_hash"], DB::Field(DB::Array{DB::Field("h1"), DB::Field("h2"), DB::Field("h3")}));
    EXPECT_EQ(row["files.payload_bytes"], DB::Field(DB::Array{u64(1), u64(2), u64(3)}));
    EXPECT_EQ(row["is_files_truncated"], u64(1));
    EXPECT_EQ(row["files_count"], u64(5));
    EXPECT_EQ(row["payload_bytes"], u64(15));
}

TEST(CASLogSchema, FileListAtTheCapIsNotCut)
{
    CasEvent event;
    event.event_type = CasLogEventType::ManifestWrite;
    for (UInt64 i = 1; i <= 3; ++i)
        event.files.push_back(blobFile(fmt::format("f{}", i), i, fmt::format("h{}", i)));
    const Row row(elementOf(std::move(event), 3));
    EXPECT_EQ(row["files.name"], DB::Field(DB::Array{DB::Field("f1"), DB::Field("f2"), DB::Field("f3")}));
    EXPECT_EQ(row["is_files_truncated"], u64(0));
}
