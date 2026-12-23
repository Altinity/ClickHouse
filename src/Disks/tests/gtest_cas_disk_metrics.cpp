#include <gtest/gtest.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/CasDiskMetrics.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedMetadataStorage.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/ContentAddressedSettings.h>
#include <Disks/tests/cas_test_helpers.h>
#include <base/scope_guard.h>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

namespace DB::ContentAddressedSetting
{
extern const ContentAddressedSettingsBool gc_enabled;
}

using namespace DB::Cas;

namespace
{

constexpr uint64_t kWrittenAtMs = 1'700'000'000'000;

/// A report of a scan that reached every phase.
FsckReport coveredFsckReport()
{
    FsckReport report;
    report.coverage = FsckCoverage{.namespaces_listed = true, .refs_walked = true, .reachable_checked = true, .blobs_listed = true,
        .gc_snapshot_read = true, .gc_snapshot_rows_read = true, .unreferenced_classified = true, .intents_listed = true, .manifests_listed = true,
        .legacy_markers_fixed = true, .creator_slots_read = true};
    report.stale_edge_measured = true;
    report.pending_without_intent_measured = true;
    return report;
}

FoldStatsHead fullHead()
{
    FoldStatsHead head;
    head.generation = 7;
    head.attempt = 3;
    head.round = 12;
    head.written_at_ms = kWrittenAtMs;
    head.namespaces_live = 5;
    head.namespaces_creating = 1;
    head.namespaces_removing = 2;
    head.namespaces_stuck_removing = 0;
    head.oldest_removing_round = 9;
    head.namespaces_held = 1;
    head.server_roots_live = 3;
    head.server_roots_fenced = 1;
    head.ref_log_objects = 40;
    head.blobs_condemned = 9;
    head.blobs_condemned_stored_bytes = 123456;
    head.oldest_candidate_condemn_round = 8;
    head.blobs_referenced = 100;
    head.blob_references = 250;
    head.blobs_referenced_payload_bytes = 4096;
    head.blob_references_payload_bytes = 9000;
    head.manifests_owned = 11;
    head.manifests_owned_stored_bytes = 2200;
    head.inline_files = 0;
    head.inline_payload_bytes = 0;
    return head;
}

std::map<String, double> byName(const std::vector<DiskMetric> & metrics)
{
    std::map<String, double> result;
    for (const DiskMetric & metric : metrics)
        EXPECT_TRUE(result.emplace(metric.name, metric.value).second) << "twice: " << metric.name;
    return result;
}

std::set<String> namesOf(const std::vector<DiskMetric> & metrics)
{
    std::set<String> names;
    for (const DiskMetric & metric : metrics)
        names.insert(metric.name);
    return names;
}

}

TEST(CASDiskMetrics, PascalCase)
{
    EXPECT_EQ(pascalCase("blobs_reachable"), "BlobsReachable");
    EXPECT_EQ(pascalCase("is_partial"), "IsPartial");
    EXPECT_EQ(pascalCase("blobs"), "Blobs");
    EXPECT_EQ(pascalCase(""), "");
    EXPECT_EQ(pascalCase("gc_runs_corrupted"), "GCRunsCorrupted");
    EXPECT_EQ(pascalCase("blobs_gc"), "BlobsGC");
    EXPECT_EQ(pascalCase("gcs"), "Gcs");
}

TEST(CASDiskMetrics, PoolStatisticsOfAFullHead)
{
    const auto metrics = byName(poolStatisticsMetrics(fullHead(), kWrittenAtMs + 90'500));
    const std::map<String, double> expected = {
        {"CASPoolNamespacesLive", 5},
        {"CASPoolNamespacesCreating", 1},
        {"CASPoolNamespacesRemoving", 2},
        {"CASPoolNamespacesStuckRemoving", 0},
        {"CASPoolNamespacesRemovingOldestAgeRounds", 3},
        {"CASPoolNamespacesHeld", 1},
        {"CASPoolServerRootsLive", 3},
        {"CASPoolServerRootsFenced", 1},
        {"CASPoolRefLogObjects", 40},
        {"CASPoolBlobsCondemned", 9},
        {"CASPoolBlobsCondemnedStoredBytes", 123456},
        {"CASPoolBlobsCondemnedOldestAgeRounds", 4},
        {"CASPoolBlobsReferenced", 100},
        {"CASPoolBlobReferences", 250},
        {"CASPoolBlobsReferencedPayloadBytes", 4096},
        {"CASPoolBlobReferencesPayloadBytes", 9000},
        {"CASPoolManifestsOwned", 11},
        {"CASPoolManifestsOwnedStoredBytes", 2200},
        {"CASPoolInlineFiles", 0},
        {"CASPoolInlinePayloadBytes", 0},
        {"CASPoolStatisticsGeneration", 7},
        {"CASPoolStatisticsAgeSeconds", 90},
    };
    EXPECT_EQ(metrics, expected);
}

TEST(CASDiskMetrics, NoHeadNoMetrics)
{
    EXPECT_TRUE(poolStatisticsMetrics(std::nullopt, kWrittenAtMs).empty());
}

/// An unset count yields no metric; the other metrics of the head are not affected.
TEST(CASDiskMetrics, UnknownCountsHaveNoMetric)
{
    FoldStatsHead head;
    head.generation = 2;
    head.round = 5;
    head.written_at_ms = kWrittenAtMs;
    head.namespaces_live = 0;

    const auto names = namesOf(poolStatisticsMetrics(head, kWrittenAtMs));
    EXPECT_EQ(names, (std::set<String>{"CASPoolNamespacesLive", "CASPoolStatisticsGeneration", "CASPoolStatisticsAgeSeconds"}));
}

TEST(CASDiskMetrics, NoCandidateRowMeansNoOldestAge)
{
    FoldStatsHead head = fullHead();
    head.oldest_candidate_condemn_round.reset();
    const auto names = namesOf(poolStatisticsMetrics(head, kWrittenAtMs));
    EXPECT_FALSE(names.contains("CASPoolBlobsCondemnedOldestAgeRounds"));
    EXPECT_TRUE(names.contains("CASPoolBlobsCondemned"));
}

TEST(CASDiskMetrics, NoRemovingNamespaceMeansNoOldestRemovingAge)
{
    FoldStatsHead head = fullHead();
    head.oldest_removing_round.reset();
    const auto names = namesOf(poolStatisticsMetrics(head, kWrittenAtMs));
    EXPECT_FALSE(names.contains("CASPoolNamespacesRemovingOldestAgeRounds"));
    EXPECT_TRUE(names.contains("CASPoolNamespacesRemoving"));
}

/// A stamp above the statistics round happens when the rounds restart after a rebuild without `gc/state`; such an entry
/// shows age 0, as for the condemned blobs.
TEST(CASDiskMetrics, OldestRemovingAgeIsNeverNegative)
{
    FoldStatsHead head = fullHead();
    head.oldest_removing_round = head.round + 1;
    EXPECT_EQ(byName(poolStatisticsMetrics(head, kWrittenAtMs)).at("CASPoolNamespacesRemovingOldestAgeRounds"), 0);
}

TEST(CASDiskMetrics, AgeIsNeverNegative)
{
    const auto metrics = byName(poolStatisticsMetrics(fullHead(), kWrittenAtMs - 5000));
    EXPECT_EQ(metrics.at("CASPoolStatisticsAgeSeconds"), 0);
}

TEST(CASDiskMetrics, EveryMetricHasADescription)
{
    const FsckReport report = coveredFsckReport();
    for (const auto & metrics : {
             poolStatisticsMetrics(fullHead(), kWrittenAtMs),
             fsckMetrics(makeFsckMetricsSample(report, kWrittenAtMs), kWrittenAtMs),
             lastSuccessfulRoundDurationMetrics(1),
             namespacesWedgedMetrics(0)})
    {
        EXPECT_FALSE(metrics.empty());
        for (const DiskMetric & metric : metrics)
        {
            ASSERT_NE(metric.description, nullptr) << metric.name;
            EXPECT_FALSE(std::string_view(metric.description).empty()) << metric.name;
        }
    }
}

TEST(CASDiskMetrics, LastSuccessfulRoundDuration)
{
    EXPECT_TRUE(lastSuccessfulRoundDurationMetrics(std::nullopt).empty());
    const auto metrics = byName(lastSuccessfulRoundDurationMetrics(2'500'000));
    EXPECT_EQ(metrics, (std::map<String, double>{{"CASGCLastSuccessfulRoundDurationSeconds", 2.5}}));
    EXPECT_EQ(byName(lastSuccessfulRoundDurationMetrics(0)).at("CASGCLastSuccessfulRoundDurationSeconds"), 0);
}

/// Only the allowlisted fields become metrics; the rest of the result stays in SQL.
TEST(CASDiskMetrics, FsckMetricsAreTheAllowlist)
{
    FsckReport report = coveredFsckReport();
    report.reachable = 11;
    report.blobs_missing = 2;
    report.manifests_missing = 3;
    report.chain_broken = 4;
    report.corrupted_runs = 1;
    report.unaccounted = 5;
    report.blobs_unreferenced = 6;
    report.blobs_listed_stored_bytes = 700;
    report.distinct_blobs = 9;

    const auto metrics = byName(fsckMetrics(makeFsckMetricsSample(report, kWrittenAtMs), kWrittenAtMs + 61'000));
    EXPECT_EQ(metrics, (std::map<String, double>{
        {"CASFsckAgeSeconds", 61},
        {"CASFsckStatus", 5},
        {"CASFsckIsPartial", 0},
        {"CASFsckBlobsMissing", 2},
        {"CASFsckManifestsMissingOrMismatched", 3},
        {"CASFsckNamespacesChainBroken", 4},
        {"CASFsckGCRunsCorrupted", 1},
        {"CASFsckBlobsListedStoredBytes", 700},
    })) << "a broken chain hides the backlog, so its gauges have no value";

    report.chain_broken = 0;
    const auto with_backlog = byName(fsckMetrics(makeFsckMetricsSample(report, kWrittenAtMs), kWrittenAtMs + 61'000));
    EXPECT_EQ(with_backlog.at("CASFsckBlobsUnaccounted"), 5);
    EXPECT_EQ(with_backlog.at("CASFsckBlobsUnreferenced"), 6);
}

/// A field the scan did not measure is `NULL` in SQL and has no metric here, not 0: a scan scoped to namespaces runs
/// neither the stale-edge cross-check nor the classification of the unreferenced blobs.
TEST(CASDiskMetrics, FieldsThatWereNotMeasuredHaveNoMetric)
{
    FsckReport report;
    report.coverage.refs_walked = true;
    report.coverage.reachable_checked = true;
    const auto names = namesOf(fsckMetrics(makeFsckMetricsSample(report, kWrittenAtMs), kWrittenAtMs));
    EXPECT_FALSE(names.contains("CASFsckBlobsUnreferenced"));
    EXPECT_FALSE(names.contains("CASFsckBlobsListedStoredBytes"));
    EXPECT_TRUE(names.contains("CASFsckBlobsMissing"));
}

/// `status` is a number, and the description lists every number with its name.
TEST(CASDiskMetrics, FsckStatusIsItsNumber)
{
    FsckReport clean;
    const auto clean_metrics = byName(fsckMetrics(makeFsckMetricsSample(clean, kWrittenAtMs), kWrittenAtMs));
    EXPECT_EQ(clean_metrics.at("CASFsckStatus"), 1);

    FsckReport missing;
    missing.blobs_missing = 1;
    const auto missing_metrics = byName(fsckMetrics(makeFsckMetricsSample(missing, kWrittenAtMs), kWrittenAtMs));
    EXPECT_EQ(missing_metrics.at("CASFsckStatus"), 5);

    FsckReport partial;
    partial.partial = true;
    const auto partial_metrics = byName(fsckMetrics(makeFsckMetricsSample(partial, kWrittenAtMs), kWrittenAtMs));
    EXPECT_EQ(partial_metrics.at("CASFsckIsPartial"), 1);

    for (const DiskMetric & metric : fsckMetrics(makeFsckMetricsSample(clean, kWrittenAtMs), kWrittenAtMs))
    {
        if (metric.name == "CASFsckStatus")
        {
            EXPECT_NE(String(metric.description).find("`Ok` = 1"), String::npos) << metric.description;
            EXPECT_NE(String(metric.description).find("`Failed` = 5"), String::npos) << metric.description;
        }
    }
}

TEST(CASDiskMetrics, NoFsckSampleNoMetrics)
{
    EXPECT_TRUE(fsckMetrics(std::nullopt, kWrittenAtMs).empty());
}

namespace
{

constexpr std::string_view kMetricsPage = "docs/en/antalya/metrics_and_events.md";

/// The page text. The test runs from the build directory or the repository root, so it looks for the page in the
/// current directory and its parents.
String metricsPage()
{
    namespace fs = std::filesystem;
    fs::path dir = fs::current_path();
    while (!fs::exists(dir / kMetricsPage) && dir.has_parent_path() && dir != dir.parent_path())
        dir = dir.parent_path();
    std::ifstream file(dir / kMetricsPage);
    EXPECT_TRUE(file.is_open()) << kMetricsPage << " is not reachable from " << fs::current_path();
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

}

/// Every metric these producers can emit has a table row in the asynchronous metrics section of the metrics page. The section
/// also lists metrics other code emits, so a row is checked in the other direction only when it names a pool statistic or
/// an `fsck` figure, the two families whose producers are all listed here. It does not check what a row says.
TEST(CASDiskMetricsDocs, EveryMetricHasARowInTheAsynchronousMetricsSection)
{
    const FsckReport report = coveredFsckReport();
    std::set<String> emitted = namesOf(poolStatisticsMetrics(fullHead(), kWrittenAtMs));
    emitted.merge(namesOf(lastSuccessfulRoundDurationMetrics(1)));
    emitted.merge(namesOf(namespacesWedgedMetrics(0)));
    emitted.merge(namesOf(fsckMetrics(makeFsckMetricsSample(report, kWrittenAtMs), kWrittenAtMs)));
    emitted.merge(namesOf(writeAdmissionMetrics(true, false, 1000)));
    GcLiveState stopped;
    stopped.state = GcLiveState::State::Stopped;
    stopped.stopped_since = std::chrono::steady_clock::now();
    emitted.merge(namesOf(gcSchedulerMetrics(stopped, std::chrono::steady_clock::now())));

    std::set<String> documented;
    std::stringstream lines(metricsPage());
    String line;
    bool in_section = false;
    while (std::getline(lines, line))
    {
        if (line.starts_with("#"))
            in_section = line.contains("{#cas-async-metrics}");
        if (!in_section || !line.starts_with("| `CAS"))
            continue;
        const size_t cell_end = line.find(" | ");
        const String first_cell = line.substr(2, cell_end == String::npos ? String::npos : cell_end - 2);
        size_t from = 0;
        while ((from = first_cell.find("`CAS", from)) != String::npos)
        {
            const size_t end = first_cell.find('`', from + 1);
            documented.insert(first_cell.substr(from + 1, end - from - 1));
            from = end + 1;
        }
    }

    EXPECT_FALSE(documented.empty());
    for (const String & name : emitted)
        EXPECT_TRUE(documented.contains(name)) << name << " has no row in the asynchronous metrics section";
    for (const String & name : documented)
        if (name.starts_with("CASPool") || name.starts_with("CASFsck"))
            EXPECT_TRUE(emitted.contains(name)) << name << " is in the asynchronous metrics section and no producer emits it";
}

TEST(CASDiskMetrics, GcRoundRunningSecondsIsZeroWithoutARoundAndTheAgeOfTheAttemptWithOne)
{
    const auto now = std::chrono::steady_clock::now();
    GcLiveState idle;
    idle.state = GcLiveState::State::Idle;
    const auto find = [&](const GcLiveState & live) -> std::optional<double>
    {
        for (const auto & metric : gcSchedulerMetrics(live, now))
            if (metric.name == "CASGCRoundRunningSeconds")
                return metric.value;
        return std::nullopt;
    };
    EXPECT_EQ(find(idle), 0.0);

    GcLiveState running;
    running.state = GcLiveState::State::Running;
    running.attempt_in_flight = true;
    running.round_start = now - std::chrono::seconds(90);
    EXPECT_EQ(find(running), 90.0);
}

TEST(CASDiskMetrics, GcStoppedSecondsIsTheAgeOfTheStopAndAbsentWhileNotStopped)
{
    const auto now = std::chrono::steady_clock::now();
    const auto find = [&](const GcLiveState & live) -> std::optional<double>
    {
        for (const auto & metric : gcSchedulerMetrics(live, now))
            if (metric.name == "CASGCStoppedSeconds")
                return metric.value;
        return std::nullopt;
    };

    GcLiveState idle;
    idle.state = GcLiveState::State::Idle;
    EXPECT_FALSE(find(idle).has_value());

    GcLiveState stopped;
    stopped.state = GcLiveState::State::Stopped;
    EXPECT_FALSE(find(stopped).has_value()) << "a stopped scheduler with an unknown stop time has no sample";
    stopped.stopped_since = now - std::chrono::seconds(42);
    EXPECT_EQ(find(stopped), 42.0);

    stopped.state = GcLiveState::State::Follower;
    EXPECT_FALSE(find(stopped).has_value()) << "not stopped, no sample";
}

namespace
{

/// The limiter of the warning is process-wide and keyed by the disk, so every disk gets a name of its own.
std::shared_ptr<DB::ContentAddressedMetadataStorage> openDiskWithGc(bool gc_enabled)
{
    static std::atomic<uint64_t> counter{0};
    const String disk_name = "gc_warning_" + std::to_string(counter.fetch_add(1));
    const auto scratch = std::filesystem::temp_directory_path() / ("cas_" + disk_name + "_" + std::to_string(::getpid()));
    auto settings = tests::makeSettingsForTest("test", scratch);
    settings[DB::ContentAddressedSetting::gc_enabled] = gc_enabled;
    settings.validate();
    return tests::ownedByDirectory(
        std::make_shared<DB::ContentAddressedMetadataStorage>(
            tests::makeLocalObjectStorageForTest(), "pool", "srv1", disk_name, nullptr, settings),
        scratch);
}

String gcWarningLogger(const DB::ContentAddressedMetadataStorage & storage)
{
    return "CasGcNotRunning(" + storage.diskName() + ")";
}

}

TEST(CASDiskGcWarning, DisabledGcIsWarnedAboutOncePerInterval)
{
    const auto storage = openDiskWithGc(/*gc_enabled=*/false);
    tests::ScopedLogCapture log(gcWarningLogger(*storage), "warning");
    (void)storage->stateMetrics(std::nullopt);
    EXPECT_EQ(log.captured(), "") << "no pool is mounted yet";

    storage->startup();
    SCOPE_EXIT({ storage->shutdown(); });
    (void)storage->stateMetrics(std::nullopt);
    (void)storage->stateMetrics(std::nullopt);
    EXPECT_EQ(log.count("is disabled on this server"), 1u) << log.captured();
    EXPECT_EQ(log.count("'" + storage->diskName() + "'"), 1u) << log.captured();
}

TEST(CASDiskGcWarning, OnlyAStoppedSchedulerIsWarnedAbout)
{
    const auto storage = openDiskWithGc(/*gc_enabled=*/true);
    storage->startup();
    SCOPE_EXIT({ storage->shutdown(); });
    tests::ScopedLogCapture log(gcWarningLogger(*storage), "warning");
    storage->gcStart();
    (void)storage->stateMetrics(std::nullopt);
    EXPECT_EQ(log.captured(), "") << "GC runs";

    storage->gcStop();
    (void)storage->stateMetrics(std::nullopt);
    (void)storage->stateMetrics(std::nullopt);
    EXPECT_EQ(log.count("is stopped on this server"), 1u) << log.captured();
}

/// `SYSTEM CAS GC START` is refused while the pool is not live, so the advice waits for the recovery.
TEST(CASDiskGcWarning, APoolThatIsNotLiveIsWarnedAboutOnlyAfterItRecovers)
{
    const auto storage = openDiskWithGc(/*gc_enabled=*/true);
    storage->startup();
    SCOPE_EXIT({ storage->shutdown(); });
    tests::ScopedLogCapture log(gcWarningLogger(*storage), "warning");
    storage->gcStart();
    storage->gcStop();

    const auto pool = storage->store();
    pool->setLifecycleForTest(PoolLifecycle::TransientNotLive);
    (void)storage->stateMetrics(std::nullopt);
    EXPECT_EQ(log.captured(), "");

    pool->setLifecycleForTest(PoolLifecycle::Live);
    (void)storage->stateMetrics(std::nullopt);
    EXPECT_EQ(log.count("is stopped on this server"), 1u) << "the skipped warning used up the limit: " << log.captured();
}
