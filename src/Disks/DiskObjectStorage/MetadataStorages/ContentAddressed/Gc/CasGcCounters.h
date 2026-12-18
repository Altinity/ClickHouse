#pragma once
#include <Common/CurrentThread.h>
#include <Common/ProfileEvents.h>
#include <Common/ThreadStatus.h>
#include <base/types.h>
#include <map>

namespace DB::Cas
{

/// The counters a GC round attempt snapshots: its thread group's, which the round thread and every GC I/O
/// worker attached to that group add to. Without a group, the thread's own counters. `nullptr` on a thread
/// without a `ThreadStatus`, where `CurrentThread::getProfileEvents` would return the process-wide counters.
inline const ProfileEvents::Counters * gcAttemptCounters()
{
    if (!CurrentThread::isInitialized())
        return nullptr;
    if (const ThreadGroupPtr group = CurrentThread::getGroup())
        return &group->performance_counters;
    return &CurrentThread::getProfileEvents();
}

/// Non-zero differences `after - before`, keyed by event name.
inline std::map<String, UInt64> gcCountersDifference(
    const ProfileEvents::Counters::Snapshot & before, const ProfileEvents::Counters::Snapshot & after)
{
    std::map<String, UInt64> out;
    for (ProfileEvents::Event e = ProfileEvents::Event(0); e < ProfileEvents::Counters::num_counters; ++e)
    {
        const auto delta = after[e] - before[e];
        if (delta != 0)
            out.emplace(String(ProfileEvents::getName(e)), static_cast<UInt64>(delta));
    }
    return out;
}

}
