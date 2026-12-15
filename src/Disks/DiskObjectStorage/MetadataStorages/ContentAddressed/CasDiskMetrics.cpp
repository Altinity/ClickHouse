#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/CasDiskMetrics.h>

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <map>

namespace DB::Cas
{

namespace
{

/// One description per metric field of the `SYSTEM CAS FSCK` result, kept for the life of the process.
const char * fsckFieldDescription(std::string_view field)
{
    static const std::map<std::string_view, String> descriptions = []
    {
        static constexpr std::array<std::pair<std::string_view, const char *>, 9> texts{{
            {"status", "Result of the last `SYSTEM CAS FSCK` that this server ran on the disk: `Ok` when no hard finding is nonzero and the scan covered every namespace, else `Failed`; no other label occurs. Stale references are checked only by `cas-fsck --detail`, never by this statement."},
            {"is_partial", "1 if the last `SYSTEM CAS FSCK` that this server ran on the disk did not cover the pool: it left namespaces unchecked."},
            {"blobs_missing", "Hard finding of the last `SYSTEM CAS FSCK`: blobs that a live ref names and the pool does not hold, after a recheck by `HEAD`."},
            {"manifests_missing_or_mismatched", "Hard finding of the last `SYSTEM CAS FSCK`: committed refs whose manifest body is absent or is not that ref's own."},
            {"namespaces_chain_broken", "Hard finding of the last `SYSTEM CAS FSCK`: namespaces whose ref-log chain has a proven hole."},
            {"gc_runs_corrupted", "Hard finding of the last `SYSTEM CAS FSCK`: GC source-edge runs and fold seals that a GC round refuses as corrupt."},
            {"blobs_unaccounted", "Blobs outside the GC view in the last `SYSTEM CAS FSCK`."},
            {"blobs_unreferenced", "Present blobs that no ref names in the last `SYSTEM CAS FSCK`. Includes blobs that normal GC rounds are about to delete."},
            {"blobs_listed_stored_bytes", "Stored bytes of the blob bodies that the last `SYSTEM CAS FSCK` found, by listing or by `HEAD`. Includes unreferenced bodies."},
        }};
        std::map<std::string_view, String> result;
        for (const auto & [name, text] : texts)
        {
            String description = text;
            for (const ReportField<FsckReport> & entry : fsckSqlFields())
            {
                if (entry.name != name || entry.kind != ReportKind::Enum)
                    continue;
                description += " Its `Enum8` number:";
                for (size_t i = 0; i < entry.labels.size(); ++i)
                    description += fmt::format("{} `{}` = {}", i == 0 ? "" : ",", entry.labels[i].label, entry.labels[i].number);
                description += ".";
            }
            result.emplace(name, std::move(description));
        }
        return result;
    }();
    const auto it = descriptions.find(field);
    return it == descriptions.end() ? "" : it->second.c_str();
}

/// The fields of the `SYSTEM CAS FSCK` result that are also metrics. The rest stays in SQL.
constexpr std::array<std::string_view, 9> kFsckMetricFields{
    "status", "is_partial", "blobs_missing", "manifests_missing_or_mismatched", "namespaces_chain_broken", "gc_runs_corrupted",
    "blobs_unaccounted", "blobs_unreferenced", "blobs_listed_stored_bytes"};

double secondsBetween(uint64_t earlier_ms, uint64_t later_ms)
{
    return later_ms > earlier_ms ? static_cast<double>((later_ms - earlier_ms) / 1000) : 0;
}

}

String pascalCase(std::string_view snake_case)
{
    String result;
    size_t word_start = 0;
    while (word_start <= snake_case.size())
    {
        const size_t word_end = std::min(snake_case.find('_', word_start), snake_case.size());
        const std::string_view word = snake_case.substr(word_start, word_end - word_start);
        if (word == "gc")
            result += "GC";
        else if (!word.empty())
        {
            result += static_cast<char>(std::toupper(static_cast<unsigned char>(word.front())));
            result += word.substr(1);
        }
        word_start = word_end + 1;
    }
    return result;
}

std::vector<DiskMetric> lastSuccessfulRoundDurationMetrics(const std::optional<uint64_t> & duration_microseconds)
{
    if (!duration_microseconds)
        return {};
    return {{"CASGCLastSuccessfulRoundDurationSeconds", static_cast<double>(*duration_microseconds) / 1e6,
        "Duration in seconds of the last GC round this server led that ended `Ok` or `TooFewChanges`. Absent until there is one."}};
}

std::vector<DiskMetric> namespacesWedgedMetrics(uint64_t namespaces_wedged)
{
    return {{"CASNamespacesWedged", static_cast<double>(namespaces_wedged),
        "Namespaces of the disk whose ref appends are stopped until an uncertain write resolves."}};
}

std::vector<DiskMetric> writeAdmissionMetrics(
    bool is_live, const std::optional<bool> & writes_paused, const std::optional<uint64_t> & remaining_milliseconds)
{
    std::vector<DiskMetric> metrics;
    metrics.push_back({"CASDiskIsLive", is_live ? 1.0 : 0.0,
        "1 while the disk is `Live`. A read-only disk is `Live` and reads 1. "
        "0 in every other state: writes paused, pool identity lost, startup, shutdown, a forget in progress; "
        "`state` in `system.cas_disks` names it. Healthy value: 1."});
    if (writes_paused)
        metrics.push_back({"CASDiskWritesPaused", *writes_paused ? 1.0 : 0.0,
            "1 while this server refuses writes of the disk because its mount lease has too little time left or was lost, or its mount fence is lost, as during a forget. "
            "Reads of table refs are refused from about one attempt envelope plus `cas_lease_safety_margin_ms` before the lease ends "
            "(earlier for a read that is retrying) and after a loss. Clears when a renewal or remount succeeds. During a forget it stays 1 until the forget completes, then the metric disappears. Present in the `Live` and `WritesPaused` states and "
            "absent in every other state, so 0 alone is not health: alert on `CASDiskIsLive` 0."});
    if (remaining_milliseconds)
        metrics.push_back({"CASWriteAdmissionRemainingSeconds", static_cast<double>(*remaining_milliseconds) / 1e3,
            "Seconds of mount lease left before this server stops admitting writes to the disk. Healthy: well above 0 and "
            "recovering after each renewal. Absent when the lease clock is unknown, the disk is read-only, or it holds no mounted pool."});
    return metrics;
}

std::vector<DiskMetric> gcSchedulerMetrics(const GcLiveState & live, std::chrono::steady_clock::time_point now)
{
    const double running_seconds = live.attempt_in_flight && now > live.round_start
        ? std::chrono::duration<double>(now - live.round_start).count()
        : 0.0;
    std::vector<DiskMetric> metrics{
        {"CASGCIsStopped", live.state == GcLiveState::State::Stopped ? 1.0 : 0.0,
            "1 if GC of the disk is stopped on this server (`SYSTEM CAS GC STOP`) or its scheduler loop exited, else 0. "
            "A stopped server has `CASGCIsLeader` 0 like a follower, unless `SYSTEM CAS GC RUN` took the lease. Healthy value: 0."},
        {"CASGCRoundRunningSeconds", running_seconds,
            "Seconds the GC round attempt in flight on this server has been running, 0 when none runs. "
            "Healthy: below the longest round duration you normally see in `CASGCLastSuccessfulRoundDurationSeconds`."},
    };
    if (live.state == GcLiveState::State::Stopped && live.stopped_since && now >= *live.stopped_since)
        metrics.push_back({"CASGCStoppedSeconds", std::chrono::duration<double>(now - *live.stopped_since).count(),
            "Seconds since GC of the disk stopped on this server. Absent while it is not stopped. "
            "`gc_stopped_since` in `system.cas_gc` has the wall-clock time."});
    return metrics;
}

FsckMetricsSample makeFsckMetricsSample(const FsckReport & report, uint64_t finished_at_ms)
{
    FsckMetricsSample sample;
    sample.finished_at_ms = finished_at_ms;
    for (const ReportField<FsckReport> & field : fsckSqlFields())
    {
        if (std::find(kFsckMetricFields.begin(), kFsckMetricFields.end(), field.name) == kFsckMetricFields.end())
            continue;
        const ReportCell cell = field.value(report);
        if (const auto * value = std::get_if<uint64_t>(&cell))
            sample.fields.emplace_back(String(field.name), static_cast<double>(*value));
        else if (const auto * number = std::get_if<ReportEnumValue>(&cell))
            sample.fields.emplace_back(String(field.name), static_cast<double>(number->number));
    }
    return sample;
}

std::vector<DiskMetric> fsckMetrics(const std::optional<FsckMetricsSample> & sample, uint64_t now_ms)
{
    std::vector<DiskMetric> metrics;
    if (!sample)
        return metrics;

    for (const auto & [field, value] : sample->fields)
        metrics.push_back({"CASFsck" + pascalCase(field), value, fsckFieldDescription(field)});
    metrics.push_back({"CASFsckAgeSeconds", secondsBetween(sample->finished_at_ms, now_ms),
        "Seconds since the last `SYSTEM CAS FSCK` that this server ran on the disk finished."});
    return metrics;
}

}
