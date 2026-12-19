#include <gtest/gtest.h>

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/CasDiskMetrics.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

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

TEST(CASDiskMetrics, EveryMetricHasADescription)
{
    const FsckReport report = coveredFsckReport();
    for (const auto & metrics : {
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

constexpr std::string_view kMonitoringPage = "docs/en/antalya/cas/operations/monitoring.md";

/// The page text. The test runs from the build directory or the repository root, so it looks for the page in the
/// current directory and its parents.
String monitoringPage()
{
    namespace fs = std::filesystem;
    fs::path dir = fs::current_path();
    while (!fs::exists(dir / kMonitoringPage) && dir.has_parent_path() && dir != dir.parent_path())
        dir = dir.parent_path();
    std::ifstream file(dir / kMonitoringPage);
    EXPECT_TRUE(file.is_open()) << kMonitoringPage << " is not reachable from " << fs::current_path();
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

}

/// Every metric these producers can emit has a table row in the disk metrics section of the monitoring page, and a row names a
/// metric only if some producer emits it. It does not check what a row says.
TEST(CASDiskMetricsDocs, EveryMetricHasARowInTheDiskMetricsSection)
{
    const FsckReport report = coveredFsckReport();
    std::set<String> emitted = namesOf(lastSuccessfulRoundDurationMetrics(1));
    emitted.merge(namesOf(namespacesWedgedMetrics(0)));
    emitted.merge(namesOf(fsckMetrics(makeFsckMetricsSample(report, kWrittenAtMs), kWrittenAtMs)));

    std::set<String> documented;
    std::stringstream lines(monitoringPage());
    String line;
    bool in_section = false;
    while (std::getline(lines, line))
    {
        if (line.starts_with("## "))
            in_section = line.contains("{#disk-metrics}");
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
        EXPECT_TRUE(documented.contains(name)) << name << " has no row in the disk metrics section";
    for (const String & name : documented)
        EXPECT_TRUE(emitted.contains(name)) << name << " is in the disk metrics section and no producer emits it";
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
