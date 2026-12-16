#pragma once

#include <Common/SystemLogBase.h>
#include <Interpreters/Context_fwd.h>
#include <base/defines.h>

#include <memory>
#include <mutex>

namespace DB
{

/// The process-wide queue of one CAS system log, shared by the sinks of every CAS disk and by the log object.
/// A disk mounts before `Context::initializeSystemLogs`, so a server creates the queue at mount and the log
/// drains it once it starts.
template <typename Element>
class CasSystemLogQueue
{
public:
    using Queue = SystemLogQueue<Element>;

    /// `section_` must be a literal: the config section of the log.
    explicit CasSystemLogQueue(const char * section_) noexcept
        : section(section_)
    {
    }

    /// The queue, created with `settings` if none exists. An existing queue keeps its construction settings;
    /// a warning names each key where `settings` differ.
    std::shared_ptr<Queue> getOrCreate(const SystemLogQueueSettings & settings);

    /// The queue, or null if none was created. Never creates.
    std::shared_ptr<Queue> tryGet() const;

    /// Creates the queue only in a server whose config has the log's section. A failed read logs one error
    /// and creates nothing.
    void createEarly(const Context & context);

private:
    const char * const section;
    mutable std::mutex mutex;
    std::shared_ptr<Queue> queue TSA_GUARDED_BY(mutex);
    SystemLogQueueSettings queue_settings TSA_GUARDED_BY(mutex);
};

}
