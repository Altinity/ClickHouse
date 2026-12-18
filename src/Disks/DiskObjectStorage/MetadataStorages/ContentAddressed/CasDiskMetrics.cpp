#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/CasDiskMetrics.h>

namespace DB::Cas
{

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

}
