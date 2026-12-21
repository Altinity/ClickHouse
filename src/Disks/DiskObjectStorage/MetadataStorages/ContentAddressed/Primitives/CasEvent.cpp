#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasEvent.h>
#include <Common/Exception.h>
#include <Common/LockMemoryExceptionInThread.h>
#include <Common/MemoryTracker.h>
#include <Common/logger_useful.h>

namespace DB::Cas
{

void logDroppedEvent() noexcept
{
    /// `getLogger` allocates on first use and `LockMemoryExceptionInThread` does not stop `std::bad_alloc`.
    try
    {
        LockMemoryExceptionInThread lock_memory_tracker(VariableContext::Global);
        tryLogCurrentException(getLogger("CasEventSink"), "CAS audit row dropped");
    }
    catch (...) // NOLINT(bugprone-empty-catch)
    {
    }
}

}
