#include <gtest/gtest.h>

#include <Columns/ColumnNullable.h>
#include <Core/Block.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGc.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Tools/CasDecommission.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Tools/CasFsck.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Tools/CasMigratePool.h>
#include <Interpreters/ContentAddressedCommandResult.h>
#include <DataTypes/DataTypeEnum.h>
#include <Interpreters/ContentAddressedGarbageCollectionLog.h>
#include <magic_enum.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

/// The SQL results of `SYSTEM CAS GC RUN`, `GC REBUILD`, `FSCK` and `DROP POOL MEMBER`: column names, order and types,
/// the verdict columns, and the lines the offline tools print from the same field tables.

using namespace DB;
using namespace DB::Cas;

namespace
{

template <typename Report>
std::vector<String> columnList(std::span<const ReportField<Report>> fields)
{
    std::vector<String> result;
    for (const auto & column : casReportColumns<Report>(fields))
        result.push_back(column.name + " " + column.type->getName());
    return result;
}

template <typename Report>
std::map<String, Field> rowOf(std::span<const ReportField<Report>> fields, const Report & report)
{
    const ColumnsDescription columns = casReportColumns<Report>(fields);
    Block block;
    for (const auto & column : columns)
        block.insert({column.type->createColumn(), column.type, column.name});
    MutableColumns cells = block.cloneEmptyColumns();
    appendCasReportRow<Report>(cells, "disk_a", fields, report);
    std::map<String, Field> row;
    size_t i = 0;
    for (const auto & column : columns)
        row[column.name] = (*cells[i++])[0];
    return row;
}

RoundReport ledRound()
{
    RoundReport report;
    report.acquired_lease = true;
    report.round = 7;
    report.round_attempt_id = "attempt-1";
    report.duration_microseconds = 1234;
    report.deleted = 3;
    report.absent = 1;
    report.replaced = 2;
    report.spared = 4;
    report.manifests_deleted = 5;
    report.condemned = 6;
    report.intent_confirmed = 8;
    report.bodies_deleted = 9;
    report.body_delete_failed = 10;
    report.fence_outs = 11;
    report.blobs_pending_delete = 1;
    report.pending_condemned = 12;
    return report;
}

}

TEST(CASCommandOutput, GcRunColumnsAreGolden)
{
    const std::vector<String> expected{
        "disk_name String",
        "gc_round_attempt_id String",
        "gc_round_number Nullable(UInt64)",
        "status Enum8('Ok' = 0, 'NotLeader' = 1, 'TooFewChanges' = 2, 'Failed' = 3, 'Cancelled' = 4)",
        "duration_microseconds UInt64",
        "blobs_condemned UInt64",
        "blobs_scheduled_for_deletion UInt64",
        "blobs_deleted UInt64",
        "blobs_already_absent UInt64",
        "blobs_replaced UInt64",
        "blobs_spared UInt64",
        "blob_delete_failures UInt64",
        "blob_deletes_answered UInt64",
        "manifests_deleted UInt64",
        "mounts_fenced UInt64",
        "anomalies UInt64",
        "blobs_pending_delete Nullable(UInt64)",
        "blobs_in_pipeline Nullable(UInt64)",
    };
    EXPECT_EQ(columnList<RoundReport>(roundReportFields()), expected);
}

/// The `status` column has the type of `system.cas_gc_log.status`, and each verdict's value names the same status there.
TEST(CASCommandOutput, GcRunStatusValuesAreTheValuesOfTheGcLog)
{
    const auto log_type = ContentAddressedGarbageCollectionLogElement::statusDataType();
    EXPECT_EQ(casReportColumns<RoundReport>(roundReportFields()).getPhysical("status").type->getName(), log_type->getName());
    const auto & log_enum = dynamic_cast<const DataTypeEnum8 &>(*log_type);

    RoundReport not_leader;
    RoundReport deferred = ledRound();
    deferred.deferred = true;
    const std::vector<std::pair<RoundReport, String>> verdicts{{ledRound(), "Ok"}, {not_leader, "NotLeader"}, {deferred, "TooFewChanges"}};
    for (const auto & [report, name] : verdicts)
    {
        const Int64 value = rowOf<RoundReport>(roundReportFields(), report).at("status").safeGet<Int64>();
        EXPECT_EQ(String(log_enum.getNameForValue(static_cast<Int8>(value))), name);
    }
}

TEST(CASCommandOutput, GcRunLeaderRowCarriesTheMeasuredGauges)
{
    const auto row = rowOf<RoundReport>(roundReportFields(), ledRound());
    EXPECT_EQ(row.at("disk_name").safeGet<String>(), "disk_a");
    EXPECT_EQ(row.at("status"), Field(static_cast<Int64>(GcRoundLogRecord::Status::Ok)));
    EXPECT_EQ(row.at("gc_round_attempt_id").safeGet<String>(), "attempt-1");
    EXPECT_EQ(row.at("gc_round_number").safeGet<UInt64>(), 7u);
    EXPECT_EQ(row.at("duration_microseconds").safeGet<UInt64>(), 1234u);
    EXPECT_EQ(row.at("blobs_deleted").safeGet<UInt64>(), 3u);
    EXPECT_EQ(row.at("blobs_already_absent").safeGet<UInt64>(), 1u);
    EXPECT_EQ(row.at("blobs_replaced").safeGet<UInt64>(), 2u);
    EXPECT_EQ(row.at("blobs_spared").safeGet<UInt64>(), 4u);
    EXPECT_EQ(row.at("manifests_deleted").safeGet<UInt64>(), 5u);
    EXPECT_EQ(row.at("blobs_condemned").safeGet<UInt64>(), 6u);
    EXPECT_EQ(row.at("blobs_scheduled_for_deletion").safeGet<UInt64>(), 8u);
    EXPECT_EQ(row.at("blob_deletes_answered").safeGet<UInt64>(), 9u);
    EXPECT_EQ(row.at("blob_delete_failures").safeGet<UInt64>(), 10u);
    EXPECT_EQ(row.at("mounts_fenced").safeGet<UInt64>(), 11u);
    EXPECT_EQ(row.at("blobs_pending_delete").safeGet<UInt64>(), 1u);
    EXPECT_EQ(row.at("blobs_in_pipeline").safeGet<UInt64>(), 12u);
}

/// A drained pool reports a 0 gauge, which is a measurement and not `NULL`.
TEST(CASCommandOutput, GcRunLeaderWithEmptyPipelineReportsZeroNotNull)
{
    RoundReport report;
    report.acquired_lease = true;
    const auto row = rowOf<RoundReport>(roundReportFields(), report);
    ASSERT_FALSE(row.at("blobs_pending_delete").isNull());
    EXPECT_EQ(row.at("blobs_pending_delete").safeGet<UInt64>(), 0u);
    ASSERT_FALSE(row.at("blobs_in_pipeline").isNull());
    EXPECT_EQ(row.at("blobs_in_pipeline").safeGet<UInt64>(), 0u);
}

/// A round that did not take the lease established no round number.
TEST(CASCommandOutput, GcRunNotLeaderRowHasNullRoundNumberAndGauges)
{
    RoundReport report;
    report.round_attempt_id = "attempt-2";
    report.blobs_pending_delete = 99;
    report.pending_condemned = 99;
    const auto row = rowOf<RoundReport>(roundReportFields(), report);
    EXPECT_EQ(row.at("status"), Field(static_cast<Int64>(GcRoundLogRecord::Status::NotLeader)));
    EXPECT_TRUE(row.at("gc_round_number").isNull());
    EXPECT_EQ(row.at("gc_round_attempt_id").safeGet<String>(), "attempt-2");
    EXPECT_TRUE(row.at("blobs_pending_delete").isNull());
    EXPECT_TRUE(row.at("blobs_in_pipeline").isNull());
}

TEST(CASCommandOutput, GcRunDeferredRowKeepsTheRoundNumberAndNullGauges)
{
    RoundReport report;
    report.acquired_lease = true;
    report.deferred = true;
    report.round = 5;
    const auto row = rowOf<RoundReport>(roundReportFields(), report);
    EXPECT_EQ(row.at("status"), Field(static_cast<Int64>(GcRoundLogRecord::Status::TooFewChanges)));
    EXPECT_EQ(row.at("gc_round_number").safeGet<UInt64>(), 5u);
    EXPECT_TRUE(row.at("blobs_pending_delete").isNull());
    EXPECT_TRUE(row.at("blobs_in_pipeline").isNull());
}

TEST(CASCommandOutput, GcRebuildColumnsAreGoldenAndHaveNoDeadColumns)
{
    const std::vector<String> expected{
        "disk_name String",
        "round_number UInt64",
        "gc_generation UInt64",
        "namespaces_read UInt64",
        "gc_shards UInt64",
        "refs_committed UInt64",
        "precommits_live UInt64",
        "manifests_unowned UInt64",
        "blob_references UInt64",
        "is_baseline_absent UInt8",
        "adopted_gc_generation UInt64",
        "is_forced UInt8",
    };
    EXPECT_EQ(columnList<RebuildReport>(rebuildReportFields()), expected);
}

TEST(CASCommandOutput, GcRebuildRowCarriesIsForced)
{
    RebuildReport report;
    report.performed = true;
    report.is_forced = true;
    report.round = 3;
    report.generation = 4;
    report.namespaces = 5;
    report.gc_shards = 6;
    report.committed_refs = 7;
    report.live_precommits = 8;
    report.unowned_alive_manifests = 9;
    report.edges = 10;
    report.virgin_by_enumeration = true;
    report.adopted_seal_generation = 2;
    const auto row = rowOf<RebuildReport>(rebuildReportFields(), report);
    EXPECT_EQ(row.at("round_number").safeGet<UInt64>(), 3u);
    EXPECT_EQ(row.at("gc_generation").safeGet<UInt64>(), 4u);
    EXPECT_EQ(row.at("namespaces_read").safeGet<UInt64>(), 5u);
    EXPECT_EQ(row.at("gc_shards").safeGet<UInt64>(), 6u);
    EXPECT_EQ(row.at("refs_committed").safeGet<UInt64>(), 7u);
    EXPECT_EQ(row.at("precommits_live").safeGet<UInt64>(), 8u);
    EXPECT_EQ(row.at("manifests_unowned").safeGet<UInt64>(), 9u);
    EXPECT_EQ(row.at("blob_references").safeGet<UInt64>(), 10u);
    EXPECT_EQ(row.at("is_baseline_absent").safeGet<UInt64>(), 1u);
    EXPECT_EQ(row.at("adopted_gc_generation").safeGet<UInt64>(), 2u);
    EXPECT_EQ(row.at("is_forced").safeGet<UInt64>(), 1u);

    report.is_forced = false;
    EXPECT_EQ(rowOf<RebuildReport>(rebuildReportFields(), report).at("is_forced").safeGet<UInt64>(), 0u);
}

TEST(CASCommandOutput, DropPoolMemberColumnsAreGolden)
{
    const std::vector<String> expected{
        "disk_name String",
        "server_root_id String",
        "status Enum8('Ok' = 0, 'RetirementUnverified' = 1)",
        "warnings Array(String)",
        "namespaces_removed UInt64",
        "namespaces_already_removed UInt64",
        "namespaces_pending_gc UInt64",
        "refs_removed UInt64",
        "precommits_removed UInt64",
        "manifests_deleted UInt64",
        "staging_objects_deleted UInt64",
        "mount_objects_deleted UInt64",
    };
    EXPECT_EQ(columnList<DecommissionReport>(decommissionReportFields()), expected);
}

namespace
{

DecommissionReport decommissionReport(bool retired)
{
    DecommissionReport report;
    report.srid = "victim";
    report.namespaces_removed = 2;
    report.namespaces_already_removed = 1;
    report.namespaces_pending_gc = 3;
    report.committed_refs_removed = 4;
    report.precommits_removed = 5;
    report.manifest_debris_removed = 6;
    report.staging_objects_removed = 7;
    report.mountpoint_objects_removed = 8;
    report.member_retired = retired;
    if (!retired)
        report.warnings = {"first warning", "second warning"};
    return report;
}

}

TEST(CASCommandOutput, DropPoolMemberVerifiedRetirementIsOk)
{
    const auto row = rowOf<DecommissionReport>(decommissionReportFields(), decommissionReport(true));
    EXPECT_EQ(row.at("status"), Field(Int64(DropPoolMemberStatus::Ok)));
    EXPECT_EQ(row.at("server_root_id").safeGet<String>(), "victim");
    EXPECT_EQ(row.at("namespaces_removed").safeGet<UInt64>(), 2u);
    EXPECT_EQ(row.at("namespaces_already_removed").safeGet<UInt64>(), 1u);
    EXPECT_EQ(row.at("namespaces_pending_gc").safeGet<UInt64>(), 3u);
    EXPECT_EQ(row.at("refs_removed").safeGet<UInt64>(), 4u);
    EXPECT_EQ(row.at("precommits_removed").safeGet<UInt64>(), 5u);
    EXPECT_EQ(row.at("manifests_deleted").safeGet<UInt64>(), 6u);
    EXPECT_EQ(row.at("staging_objects_deleted").safeGet<UInt64>(), 7u);
    EXPECT_EQ(row.at("mount_objects_deleted").safeGet<UInt64>(), 8u);
    EXPECT_TRUE(row.at("warnings").safeGet<Array>().empty());
}

TEST(CASCommandOutput, DropPoolMemberUnverifiedRetirementFailsWithItsCountsPresent)
{
    const auto row = rowOf<DecommissionReport>(decommissionReportFields(), decommissionReport(false));
    EXPECT_EQ(row.at("status"), Field(Int64(DropPoolMemberStatus::RetirementUnverified)));
    EXPECT_EQ(row.at("namespaces_removed").safeGet<UInt64>(), 2u);
    EXPECT_EQ(row.at("manifests_deleted").safeGet<UInt64>(), 6u);
    const Array & warnings = row.at("warnings").safeGet<Array>();
    ASSERT_EQ(warnings.size(), 2u);
    EXPECT_EQ(warnings[0].safeGet<String>(), "first warning");
    EXPECT_EQ(warnings[1].safeGet<String>(), "second warning");
}

/// The offline tools print `reportKeyValues`: the SQL column names after `disk_name`, in the same order.
TEST(CASCommandOutput, OfflineLinesUseTheSqlNamesInTheSqlOrder)
{
    const auto sql_names = [](const auto & columns)
    {
        std::vector<String> names;
        for (const auto & column : columns)
            if (column.name != "disk_name")
                names.push_back(column.name);
        return names;
    };

    {
        const auto pairs = reportKeyValues<RebuildReport>(rebuildReportFields(), RebuildReport{});
        std::vector<String> names;
        for (const auto & [name, value] : pairs)
            names.push_back(name);
        EXPECT_EQ(names, sql_names(casReportColumns<RebuildReport>(rebuildReportFields())));
    }
    {
        const auto pairs = reportKeyValues<DecommissionReport>(decommissionReportFields(), decommissionReport(true));
        std::vector<String> names;
        for (const auto & [name, value] : pairs)
            names.push_back(name);
        std::vector<String> without_warnings = sql_names(casReportColumns<DecommissionReport>(decommissionReportFields()));
        std::erase(without_warnings, "warnings");
        EXPECT_EQ(names, without_warnings) << "a retired member has no warning to print";
    }
}

TEST(CASCommandOutput, OfflineDropMemberLineRendersVerdictWordsAndOneLinePerWarning)
{
    const auto pairs = reportKeyValues<DecommissionReport>(decommissionReportFields(), decommissionReport(false));
    std::map<String, std::vector<String>> by_name;
    for (const auto & [name, value] : pairs)
        by_name[name].push_back(value);
    EXPECT_EQ(by_name.at("status"), std::vector<String>{"RetirementUnverified"});
    EXPECT_EQ(by_name.at("server_root_id"), std::vector<String>{"victim"});
    EXPECT_EQ(by_name.at("warnings"), (std::vector<String>{"first warning", "second warning"}));
}

namespace
{

const std::vector<String> kFsckSqlColumns{
    "disk_name String",
    "status Enum8('Ok' = 1, 'Skipped' = 2, 'Conflict' = 3, 'Deferred' = 4, 'Failed' = 5)",
    "first_failure_reason LowCardinality(String)",
    "is_partial UInt8",
    "blobs_missing Nullable(UInt64)",
    "manifests_missing_or_mismatched Nullable(UInt64)",
    "namespaces_chain_broken Nullable(UInt64)",
    "gc_runs_corrupted Nullable(UInt64)",
    "keys_unparsable Nullable(UInt64)",
    "intents_malformed Nullable(UInt64)",
    "checks_failed UInt64",
    "blobs_pending_without_intent Nullable(UInt64)",
    "blobs_with_stale_references Nullable(UInt64)",
    "namespaces_unchecked Nullable(UInt64)",
    "ref_records_walked Nullable(UInt64)",
    "intents_listed Nullable(UInt64)",
    "intents_stored_bytes Nullable(UInt64)",
    "blobs_listed_stored_bytes Nullable(UInt64)",
    "blobs_reachable Nullable(UInt64)",
    "blobs_reachable_stored_bytes Nullable(UInt64)",
    "blobs_referenced Nullable(UInt64)",
    "blob_references Nullable(UInt64)",
    "blob_references_payload_bytes Nullable(UInt64)",
    "blobs_unreferenced Nullable(UInt64)",
    "blobs_unreferenced_scheduled_for_deletion Nullable(UInt64)",
    "blobs_awaiting_fold Nullable(UInt64)",
    "blobs_unaccounted Nullable(UInt64)",
    "manifests_unreferenced Nullable(UInt64)",
    "legacy_markers Nullable(UInt64)",
    "namespace_objects_pending_cleanup Nullable(UInt64)",
    "namespace_objects_pending_cleanup_stored_bytes Nullable(UInt64)",
    "namespace_lives_pending_cleanup Nullable(UInt64)",
};

/// The summary line lists every field of the table, the SQL columns among them in the same order.
const std::vector<String> kFsckSummaryKeys{
    "status", "first_failure_reason", "is_partial", "blobs_missing", "manifests_missing_or_mismatched",
    "namespaces_chain_broken", "gc_runs_corrupted", "keys_unparsable", "intents_malformed", "checks_failed",
    "blobs_pending_without_intent", "blobs_with_stale_references", "blobs_with_stale_references_superseded",
    "namespaces_unchecked", "ref_records_walked", "intents_listed", "intents_stored_bytes", "intents_current",
    "intents_replaced", "intents_body_gone", "is_intents_verified", "blobs_listed_stored_bytes", "blobs_reachable",
    "blobs_reachable_stored_bytes", "blobs_referenced", "blob_references", "blob_references_payload_bytes",
    "blobs_unreferenced", "blobs_unreferenced_scheduled_for_deletion", "blobs_pending_intent_absent",
    "blobs_pending_token_rejected", "blobs_standing_present", "blobs_awaiting_fold", "blobs_unaccounted",
    "manifests_unreferenced", "legacy_markers", "legacy_markers_deleted", "legacy_markers_changed",
    "namespace_objects_pending_cleanup", "namespace_objects_pending_cleanup_stored_bytes",
    "namespace_lives_pending_cleanup", "namespaces_creating_stalled", "namespaces_creating_unproven",
};

String statusOf(const std::map<String, Field> & row)
{
    const Int64 number = row.at("status").safeGet<Int64>();
    for (const ReportEnumLabel & label : reportEnumLabels<CasEventStatus>())
        if (label.number == number)
            return String(label.label);
    return "?";
}

String reasonOf(const std::map<String, Field> & row)
{
    return row.at("first_failure_reason").safeGet<String>();
}

std::map<String, Field> fsckRow(const FsckReport & report)
{
    return rowOf<FsckReport>(fsckSqlFields(), report);
}

/// A report of a scan that reached every phase.
FsckReport coveredReport()
{
    FsckReport report;
    report.coverage = FsckCoverage{.namespaces_listed = true, .refs_walked = true, .reachable_checked = true, .blobs_listed = true,
        .gc_snapshot_read = true, .gc_snapshot_rows_read = true, .unreferenced_classified = true, .intents_listed = true, .manifests_listed = true,
        .legacy_markers_fixed = true};
    report.stale_edge_measured = true;
    report.intents_verified = true;
    return report;
}

}

TEST(CASFsckOutput, SqlColumnsAreGolden)
{
    EXPECT_EQ(columnList<FsckReport>(fsckSqlFields()), kFsckSqlColumns);
}

TEST(CASFsckOutput, FailureReasonsAreGolden)
{
    const std::vector<String> expected{"None", "BlobMissing", "ManifestMissingOrMismatched", "ChainBroken", "GCRunCorrupted",
        "KeyUnparsable", "IntentMalformed", "CheckFailed", "PendingWithoutIntent", "StaleReferences", "ScanPartial"};
    std::vector<String> actual;
    for (const ReportEnumLabel & label : reportEnumLabels<FsckReason>())
        actual.emplace_back(label.label);
    EXPECT_EQ(actual, expected);
}

TEST(CASFsckOutput, CleanPoolIsOkWithNoReason)
{
    const auto row = fsckRow(FsckReport{});
    EXPECT_EQ(statusOf(row), "Ok");
    EXPECT_EQ(reasonOf(row), "") << "empty on success";
    EXPECT_EQ(row.at("is_partial").safeGet<UInt64>(), 0u);
}

/// Each hard finding alone fails the report under its own reason; the table below is the contract, the loop only
/// makes sure no finding of `kFsckHardFindings` is missing from it.
TEST(CASFsckOutput, EachHardFindingAloneFailsWithItsOwnReason)
{
    const std::map<String, String> reason_of{
        {"blobs_missing", "BlobMissing"},
        {"manifests_missing_or_mismatched", "ManifestMissingOrMismatched"},
        {"namespaces_chain_broken", "ChainBroken"},
        {"gc_runs_corrupted", "GCRunCorrupted"},
        {"keys_unparsable", "KeyUnparsable"},
        {"intents_malformed", "IntentMalformed"},
        {"checks_failed", "CheckFailed"},
        {"blobs_pending_without_intent", "PendingWithoutIntent"},
        {"blobs_with_stale_references", "StaleReferences"},
    };
    EXPECT_EQ(reason_of.size(), kFsckHardFindings.size());
    for (const FsckHardFinding & finding : kFsckHardFindings)
    {
        SCOPED_TRACE(finding.name);
        ASSERT_TRUE(reason_of.contains(String(finding.name)));
        FsckReport report = coveredReport();
        report.*(finding.value) = 3;
        EXPECT_FALSE(report.clean());
        const auto row = fsckRow(report);
        EXPECT_EQ(statusOf(row), "Failed");
        EXPECT_EQ(reasonOf(row), reason_of.at(String(finding.name)));
        EXPECT_EQ(row.at(String(finding.name)).safeGet<UInt64>(), 3u) << "the finding's own column carries its count";
    }
}

/// The offline tool throws on the first of these in this order, so the SQL reason is the same one.
TEST(CASFsckOutput, TwoFindingsAtOnceReportTheFirstInTheFixedOrderAndKeepEveryCounter)
{
    FsckReport report = coveredReport();
    report.reachable = 11;
    report.pending_without_intent = 2;
    report.chain_broken = 4;
    report.intent_unread = 5;
    const auto row = fsckRow(report);
    EXPECT_EQ(statusOf(row), "Failed");
    EXPECT_EQ(reasonOf(row), "ChainBroken");
    EXPECT_EQ(row.at("namespaces_chain_broken").safeGet<UInt64>(), 4u);
    EXPECT_EQ(row.at("checks_failed").safeGet<UInt64>(), 5u);
    EXPECT_EQ(row.at("blobs_pending_without_intent").safeGet<UInt64>(), 2u);
    EXPECT_EQ(row.at("blobs_reachable").safeGet<UInt64>(), 11u);

    FsckReport later;
    later.corrupted_runs = 1;
    later.lifeless_keys = 1;
    later.intent_malformed = 1;
    EXPECT_EQ(reasonOf(fsckRow(later)), "GCRunCorrupted") << "corrupted_runs precedes lifeless_keys, which precedes the intents";
    later.chain_broken = 1;
    EXPECT_EQ(reasonOf(fsckRow(later)), "ChainBroken");
    later.manifests_missing = 1;
    EXPECT_EQ(reasonOf(fsckRow(later)), "ManifestMissingOrMismatched");
    later.blobs_missing = 1;
    EXPECT_EQ(reasonOf(fsckRow(later)), "BlobMissing");
}

TEST(CASFsckOutput, PartialScanFailsAfterEveryFindingAndSetsTheFlag)
{
    FsckReport report;
    report.partial = true;
    EXPECT_FALSE(report.clean());
    auto row = fsckRow(report);
    EXPECT_EQ(statusOf(row), "Failed");
    EXPECT_EQ(reasonOf(row), "ScanPartial");
    EXPECT_EQ(row.at("is_partial").safeGet<UInt64>(), 1u);

    report.intent_malformed = 1;
    row = fsckRow(report);
    EXPECT_EQ(reasonOf(row), "IntentMalformed") << "a finding already throws in the offline tool before the partial verdict";
    EXPECT_EQ(row.at("is_partial").safeGet<UInt64>(), 1u);
}

/// A namespace the walk could not prove either way is a scan that did not cover the pool: partial and not clean.
TEST(CASFsckOutput, UncheckedNamespaceMakesTheScanPartial)
{
    FsckReport report;
    report.unchecked = 1;
    EXPECT_FALSE(report.clean());
    auto row = fsckRow(report);
    EXPECT_EQ(statusOf(row), "Failed");
    EXPECT_EQ(reasonOf(row), "ScanPartial");
    EXPECT_EQ(row.at("is_partial").safeGet<UInt64>(), 1u);

    report.chain_broken = 1;
    row = fsckRow(report);
    EXPECT_EQ(reasonOf(row), "ChainBroken") << "a hard finding precedes the coverage verdict";
    EXPECT_EQ(row.at("is_partial").safeGet<UInt64>(), 1u);
}

/// `NULL` is "not measured": a scan without `detail` never runs the stale-edge cross-check. A finding is shown whether or
/// not the check ran to its end.
TEST(CASFsckOutput, StaleEdgeIsNullWhereTheScanDidNotMeasureIt)
{
    FsckReport report;
    report.stale_edge = 0;
    EXPECT_TRUE(fsckRow(report).at("blobs_with_stale_references").isNull());
    report.stale_edge = 2;
    EXPECT_EQ(fsckRow(report).at("blobs_with_stale_references").safeGet<UInt64>(), 2u);
    report.stale_edge = 0;
    report.stale_edge_measured = true;
    EXPECT_EQ(fsckRow(report).at("blobs_with_stale_references").safeGet<UInt64>(), 0u);
}

/// A report no phase filled in claims no measurement: every count a phase measures is `NULL`.
TEST(CASFsckOutput, AReportOfNoPhaseMeasuresNothing)
{
    const auto row = fsckRow(FsckReport{});
    for (const char * name : {"blobs_reachable", "blobs_missing", "manifests_missing_or_mismatched", "blobs_unreferenced", "manifests_unreferenced",
                              "gc_runs_corrupted", "namespaces_chain_broken", "intents_listed", "legacy_markers",
                              "namespaces_unchecked", "ref_records_walked", "blobs_listed_stored_bytes", "blob_references"})
        EXPECT_TRUE(row.at(name).isNull()) << name;
    EXPECT_TRUE(row.at("keys_unparsable").isNull()) << "no listing ran";
    EXPECT_EQ(row.at("checks_failed").safeGet<UInt64>(), 0u) << "counted wherever a read fails";
}

TEST(CASFsckOutput, SummaryLineAndSqlRowUseOneNamePerFactInOneOrder)
{
    std::vector<String> summary;
    for (const auto & [name, value] : reportKeyValues<FsckReport>(fsckReportFields(), coveredReport()))
        summary.push_back(name);
    EXPECT_EQ(summary, kFsckSummaryKeys);

    std::vector<String> sql;
    for (const auto & column : casReportColumns<FsckReport>(fsckSqlFields()))
        if (column.name != "disk_name")
            sql.push_back(column.name);
    size_t at = 0;
    for (const String & name : sql)
    {
        while (at < summary.size() && summary[at] != name)
            ++at;
        ASSERT_LT(at, summary.size()) << name << " is missing from the summary line or out of its order";
    }
    EXPECT_EQ(std::set<String>(summary.begin(), summary.end()).size(), summary.size()) << "a name appears twice on the line";
}

TEST(CASFsckOutput, SummaryLineOfAnUnmeasuredCleanReportIsGolden)
{
    EXPECT_EQ(formatFsckSummary(FsckReport{}),
        "status=Ok first_failure_reason= is_partial=0 checks_failed=0 is_intents_verified=0 "
        "namespaces_creating_stalled=0 namespaces_creating_unproven=0");
}

TEST(CASFsckOutput, SummaryLineOfAFullyMeasuredCleanReportIsGolden)
{
    EXPECT_EQ(formatFsckSummary(coveredReport()),
        "status=Ok first_failure_reason= is_partial=0 blobs_missing=0 manifests_missing_or_mismatched=0 "
        "namespaces_chain_broken=0 gc_runs_corrupted=0 keys_unparsable=0 intents_malformed=0 checks_failed=0 "
        "blobs_pending_without_intent=0 blobs_with_stale_references=0 blobs_with_stale_references_superseded=0 "
        "namespaces_unchecked=0 ref_records_walked=0 intents_listed=0 intents_stored_bytes=0 intents_current=0 "
        "intents_replaced=0 intents_body_gone=0 is_intents_verified=1 blobs_listed_stored_bytes=0 "
        "blobs_reachable=0 blobs_reachable_stored_bytes=0 blobs_referenced=0 blob_references=0 "
        "blob_references_payload_bytes=0 blobs_unreferenced=0 blobs_unreferenced_scheduled_for_deletion=0 "
        "blobs_pending_intent_absent=0 blobs_pending_token_rejected=0 blobs_standing_present=0 "
        "blobs_awaiting_fold=0 blobs_unaccounted=0 manifests_unreferenced=0 legacy_markers=0 "
        "legacy_markers_deleted=0 legacy_markers_changed=0 namespace_objects_pending_cleanup=0 "
        "namespace_objects_pending_cleanup_stored_bytes=0 namespace_lives_pending_cleanup=0 "
        "namespaces_creating_stalled=0 namespaces_creating_unproven=0");
}

namespace
{

Gc::PreviewEntry previewEntry(String key, uint64_t size, Gc::PreviewBlobState state)
{
    Gc::PreviewEntry entry;
    entry.key = std::move(key);
    entry.size = size;
    entry.state = state;
    return entry;
}

Gc::DeletePreview previewWithARefusedShard()
{
    Gc::DeletePreview preview;
    preview.snapshot = Gc::SnapshotVerdict::Adopted;
    preview.deletes = {
        previewEntry("blobs/aa", 40, Gc::PreviewBlobState::Unreachable),
        previewEntry("blob-intents/bb", 24, Gc::PreviewBlobState::Standing),
        previewEntry("blobs/cc", 50, Gc::PreviewBlobState::Pending),
        previewEntry("blobs/dd", 60, Gc::PreviewBlobState::Candidate),
    };
    preview.shard_deletes = {{0, 3}, {1, std::nullopt}, {2, 1}};
    preview.refused_shards = {"CAS GC shard 1 (run key): a row is out of order"};
    return preview;
}

String textOf(const Gc::DeletePreview & preview)
{
    std::ostringstream out;
    preview.writeTo(out);
    return out.str();
}

}

TEST(CASDryRunOutput, FieldListsAreGolden)
{
    EXPECT_EQ(columnList<Gc::PreviewHeader>(Gc::previewHeaderFields()),
        (std::vector<String>{"disk_name String", "blobs_previewed UInt64", "is_snapshot_adopted UInt8"}));
    EXPECT_EQ(columnList<Gc::PreviewShardLine>(Gc::previewShardFields()),
        (std::vector<String>{"disk_name String", "gc_shard UInt64", "blobs_previewed Nullable(UInt64)",
            "status Enum8('Ok' = 1, 'Skipped' = 2, 'Conflict' = 3, 'Deferred' = 4, 'Failed' = 5)",
            "reason_code LowCardinality(String)", "detail String"}));
    EXPECT_EQ(columnList<Gc::PreviewEntry>(Gc::previewRowFields()),
        (std::vector<String>{"disk_name String", "blob_state Enum8('Unreachable' = 1, 'Standing' = 2, 'Pending' = 3, 'Candidate' = 4)",
            "object_key String", "stored_bytes UInt64"}));
}

/// A refused shard is a `Failed` line with its text in `detail` and no count; the other shards keep theirs.
TEST(CASDryRunOutput, RefusedShardLineCarriesStatusReasonCodeAndDetail)
{
    EXPECT_EQ(textOf(previewWithARefusedShard()),
        "blobs_previewed=4\n"
        "is_snapshot_adopted=1\n"
        "gc_shard=0 blobs_previewed=3 status=Ok reason_code=None\n"
        "gc_shard=1 status=Failed reason_code=GCRunCorrupted detail=CAS GC shard 1 (run key): a row is out of order\n"
        "gc_shard=2 blobs_previewed=1 status=Ok reason_code=None\n"
        "Unreachable\tblobs/aa\t40\n"
        "Standing\tblob-intents/bb\t24\n"
        "Pending\tblobs/cc\t50\n"
        "Candidate\tblobs/dd\t60\n");
}

TEST(CASDryRunOutput, PreviewWithoutABaselineHasTwoHeaderLinesAndNoShardLine)
{
    EXPECT_EQ(textOf(Gc::DeletePreview{}), "blobs_previewed=0\nis_snapshot_adopted=0\n");
}

TEST(CASMigrateOutput, FieldsAreGoldenAndLineCarriesIsMigratedAndIsCompleted)
{
    const std::vector<String> expected{"disk_name String",
        "status Enum8('Ok' = 1, 'Skipped' = 2, 'Conflict' = 3, 'Deferred' = 4, 'Failed' = 5)",
        "reason_code LowCardinality(String)",
        "min_reader_generation UInt64", "probes_run UInt64", "slots_read UInt64", "blobs_condemned_read UInt64",
        "legacy_markers_read UInt64", "blobs_listed UInt64", "intents_confirmed UInt64",
        "control_objects_written UInt64", "slots_reread UInt64", "is_min_reader_generation_raised UInt8",
        "legacy_markers_deleted UInt64", "legacy_markers_changed UInt64", "legacy_markers_absent UInt64",
        "is_migrated UInt8", "is_completed UInt8"};
    EXPECT_EQ(columnList<MigratePoolReport>(migratePoolReportFields()), expected);

    MigratePoolReport report;
    report.migrated = true;
    EXPECT_NE(formatMigratePoolSummary(report).find(" is_migrated=1 is_completed=0"), String::npos) << formatMigratePoolSummary(report);
    EXPECT_TRUE(formatMigratePoolSummary(report).starts_with("status=Ok reason_code=MarkersKept ")) << formatMigratePoolSummary(report);
    report.completed = true;
    EXPECT_NE(formatMigratePoolSummary(report).find(" is_migrated=1 is_completed=1"), String::npos) << formatMigratePoolSummary(report);
    EXPECT_TRUE(formatMigratePoolSummary(report).starts_with("status=Ok reason_code=None ")) << formatMigratePoolSummary(report);
    report = MigratePoolReport{};
    report.dry_run = true;
    EXPECT_TRUE(formatMigratePoolSummary(report).starts_with("status=Skipped reason_code=DryRun ")) << formatMigratePoolSummary(report);
}

namespace
{

constexpr std::string_view kDocsPage = "docs/en/antalya/cas/operations/debugging.md";
constexpr std::string_view kSqlOnlyTag = "SQL result only.";
constexpr std::string_view kToolOnlyTag = "Tool line only.";

struct DocRow
{
    String type;
    String meaning;
};

/// The rows of the table under the header with `anchor`, by name. The test runs from the build directory or the
/// repository root, so it looks for the page in the current directory and its parents.
std::map<String, DocRow> docTable(const String & anchor)
{
    namespace fs = std::filesystem;
    fs::path dir = fs::current_path();
    while (!fs::exists(dir / kDocsPage) && dir.has_parent_path() && dir != dir.parent_path())
        dir = dir.parent_path();
    std::ifstream page(dir / kDocsPage);
    EXPECT_TRUE(page.is_open()) << kDocsPage << " is not reachable from " << fs::current_path();

    std::map<String, DocRow> rows;
    String line;
    bool in_section = false;
    size_t table_line = 0;
    while (std::getline(page, line))
    {
        if (line.starts_with("#"))
        {
            in_section = line.find("{#" + anchor + "}") != String::npos;
            table_line = 0;
            continue;
        }
        if (!in_section || !line.starts_with("|"))
            continue;
        if (++table_line <= 2)
            continue;
        std::vector<String> cells;
        std::stringstream split(line);
        String cell;
        while (std::getline(split, cell, '|'))
        {
            const size_t first = cell.find_first_not_of(' ');
            const size_t last = cell.find_last_not_of(' ');
            cells.push_back(first == String::npos ? String{} : cell.substr(first, last - first + 1));
        }
        EXPECT_GE(cells.size(), 4u) << anchor << ": " << line;
        if (cells.size() < 4)
            continue;
        String name = cells[1];
        if (name.size() > 2 && name.front() == '`' && name.back() == '`')
            name = name.substr(1, name.size() - 2);
        String type = cells[2];
        if (type.size() > 2 && type.front() == '`' && type.back() == '`')
            type = type.substr(1, type.size() - 2);
        rows[name] = {type, cells[3]};
    }
    return rows;
}

struct ExpectedDocRow
{
    String name;
    String type;
    std::vector<String> labels;
    std::string_view tag;
};

String docType(const DataTypePtr & type)
{
    const String name = type->getName();
    return name.starts_with("Enum8") ? "Enum8" : name;
}

/// `has_offline_twin` commands print the SQL names as a line too: `disk_name` is the SQL-only column, and a field
/// outside `sql_fields` (all of `fields` when it is empty) is on the line only. A command with one surface has no tags.
template <typename Report>
std::vector<ExpectedDocRow> expectedRows(std::span<const ReportField<Report>> fields, std::span<const ReportField<Report>> sql_fields,
    bool has_disk_name, bool has_offline_twin)
{
    std::vector<ExpectedDocRow> rows;
    if (has_disk_name)
        rows.push_back({"disk_name", "String", {}, has_offline_twin ? kSqlOnlyTag : std::string_view{}});
    for (const ReportField<Report> & field : fields)
    {
        ExpectedDocRow row{String(field.name), docType(casReportDataType(field.kind, field.labels)), {}, {}};
        for (const ReportEnumLabel & label : field.labels)
            row.labels.push_back(String(label.label));
        if (has_offline_twin && !sql_fields.empty()
            && std::none_of(sql_fields.begin(), sql_fields.end(), [&](const ReportField<Report> & sql) { return sql.name == field.name; }))
            row.tag = kToolOnlyTag;
        rows.push_back(std::move(row));
    }
    return rows;
}

/// Compares a docs table with the field table it documents: the same names, the type of each, the `SQL result only.`
/// and `Tool line only.` tags, and every label of an enum named in the meaning. It does not check what a meaning says.
void expectDocsMatch(const String & anchor, const std::vector<ExpectedDocRow> & expected)
{
    const std::map<String, DocRow> documented = docTable(anchor);
    std::set<String> names;
    for (const ExpectedDocRow & row : expected)
    {
        names.insert(row.name);
        const auto it = documented.find(row.name);
        if (it == documented.end())
        {
            ADD_FAILURE() << anchor << ": `" << row.name << "` has no docs row";
            continue;
        }
        EXPECT_EQ(it->second.type, row.type) << anchor << ": " << row.name;
        EXPECT_FALSE(it->second.meaning.empty()) << anchor << ": " << row.name;
        EXPECT_EQ(it->second.meaning.starts_with(kSqlOnlyTag), row.tag == kSqlOnlyTag) << anchor << ": " << row.name;
        EXPECT_EQ(it->second.meaning.starts_with(kToolOnlyTag), row.tag == kToolOnlyTag) << anchor << ": " << row.name;
        for (const String & label : row.labels)
            EXPECT_NE(it->second.meaning.find("`" + label + "`"), String::npos) << anchor << ": " << row.name << " does not name " << label;
    }
    for (const auto & [name, row] : documented)
        EXPECT_TRUE(names.contains(name)) << anchor << ": the docs name `" << name << "`, which no field has";
}

}

TEST(CASCommandOutputDocs, EveryCommandTableMatchesItsFieldTable)
{
    expectDocsMatch("output-gc-run", expectedRows<RoundReport>(roundReportFields(), {}, true, false));
    expectDocsMatch("output-gc-rebuild", expectedRows<RebuildReport>(rebuildReportFields(), {}, true, true));
    expectDocsMatch("output-fsck", expectedRows<FsckReport>(fsckReportFields(), fsckSqlFields(), true, true));
    expectDocsMatch("output-drop-pool-member", expectedRows<DecommissionReport>(decommissionReportFields(), {}, true, true));
    expectDocsMatch("output-gc-dryrun-header", expectedRows<Gc::PreviewHeader>(Gc::previewHeaderFields(), {}, false, false));
    expectDocsMatch("output-gc-dryrun-shard", expectedRows<Gc::PreviewShardLine>(Gc::previewShardFields(), {}, false, false));
    expectDocsMatch("output-gc-dryrun-row", expectedRows<Gc::PreviewEntry>(Gc::previewRowFields(), {}, false, false));
    expectDocsMatch("output-migrate-pool", expectedRows<MigratePoolReport>(migratePoolReportFields(), {}, false, false));
}
