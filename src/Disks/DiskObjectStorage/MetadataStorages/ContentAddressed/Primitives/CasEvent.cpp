#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Primitives/CasEvent.h>
#include <Common/Exception.h>
#include <Common/LockMemoryExceptionInThread.h>
#include <Common/MemoryTracker.h>
#include <Common/logger_useful.h>

namespace DB::Cas
{

void logDroppedEvent() noexcept
{
    LockMemoryExceptionInThread lock_memory_tracker(VariableContext::Global);
    tryLogCurrentException(getLogger("CasEventSink"), "CAS audit row dropped");
}

}
