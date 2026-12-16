#pragma once
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasFoldStatsFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Gc/CasGcLiveState.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Tools/CasFsck.h>

#include <base/types.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace DB::Cas
{

/// One asynchronous metric of a CAS disk. `name` has no `_<disk>` suffix. A value that is unknown has no metric:
/// nothing here emits 0 for it. `description` is never null and lives for the whole process, as the asynchronous
/// metrics framework requires.
struct DiskMetric
{
    String name;
    double value = 0;
    const char * description = "";
};

/// The description of one pool statistic, by its `forEachPoolStatistic` name; empty for an unknown name.
const char * poolMetricDescription(std::string_view key);

/// `blobs_reachable` to `BlobsReachable`; the word `gc` becomes `GC`, as in the other `CASGC` names.
String pascalCase(std::string_view snake_case);

/// Calls `f(name, value)` for every count of the head, set or not, in wire order, under its name in `system.cas_gc`
/// and the pool metrics. Three names differ from the wire key: `blobs_condemned_bytes` is `blobs_condemned_stored_bytes`;
/// `oldest_candidate_condemn_round` is `blobs_condemned_oldest_age_rounds` and `oldest_removing_round` is
/// `namespaces_removing_oldest_age_rounds`, each an age in rounds at `head.round`.
void forEachPoolStatistic(
    const FoldStatsHead & head, const std::function<void(std::string_view, const std::optional<uint64_t> &)> & f);

/// The pool-wide metrics of the statistics head this server shows: `CASPool` plus the name in PascalCase of each count of
/// `forEachPoolStatistic` that is set, `CASPoolStatisticsGeneration` and `CASPoolStatisticsAgeSeconds`. No head, no
/// metrics.
std::vector<DiskMetric> poolStatisticsMetrics(const std::optional<FoldStatsHead> & head, uint64_t now_ms);

/// `CASGCLastSuccessfulRoundDurationSeconds`; none until this server led a round that ended `Ok` or `TooFewChanges`.
std::vector<DiskMetric> lastSuccessfulRoundDurationMetrics(const std::optional<uint64_t> & duration_microseconds);

/// `CASNamespacesWedged`.
std::vector<DiskMetric> namespacesWedgedMetrics(uint64_t namespaces_wedged);

/// `CASDiskIsLive` in every state; `CASDiskWritesPaused` only where `writes_paused` is set, which is in the `Live` and
/// `WritesPaused` states; `CASWriteAdmissionRemainingSeconds` only when the lease clock is known.
std::vector<DiskMetric> writeAdmissionMetrics(
    bool is_live, const std::optional<bool> & writes_paused, const std::optional<uint64_t> & remaining_milliseconds);

/// `CASGCIsStopped` and `CASGCRoundRunningSeconds` of one GC scheduler, the age of an attempt in flight read at `now`.
/// `CASGCStoppedSeconds` only while it is stopped and its stop time is known.
std::vector<DiskMetric> gcSchedulerMetrics(const GcLiveState & live, std::chrono::steady_clock::time_point now);

/// The numbers of the last `fsck` this server ran on a disk.
struct FsckMetricsSample
{
    /// The allowlisted fields of the `SYSTEM CAS FSCK` result that the scan measured, `status` as its `Enum8` number,
    /// by field name.
    std::vector<std::pair<String, double>> fields;
    uint64_t finished_at_ms = 0;
};

FsckMetricsSample makeFsckMetricsSample(const FsckReport & report, uint64_t finished_at_ms);

/// `CASFsck` plus the field in PascalCase for each field of the sample, and `CASFsckAgeSeconds`.
/// No sample, no metrics.
std::vector<DiskMetric> fsckMetrics(const std::optional<FsckMetricsSample> & sample, uint64_t now_ms);

}
