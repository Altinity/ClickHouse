#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasOwner.h>

#include <Common/CurrentThread.h>
#include <Common/Exception.h>
#include <Common/LockMemoryExceptionInThread.h>
#include <Common/ThreadStatus.h>
#include <Interpreters/Context.h>
#include <Interpreters/ProcessList.h>

#include <algorithm>
#include <chrono>
#include <utility>

namespace DB::ErrorCodes
{
    extern const int CANNOT_SCHEDULE_TASK;
    extern const int LOGICAL_ERROR;
    extern const int TIMEOUT_EXCEEDED;
}

namespace DB::Cas
{

thread_local OwnerScope::State OwnerScope::current;

namespace
{

/// The exception `check` throws, or null.
template <typename Check>
std::exception_ptr exceptionOf(Check && check)
{
    try
    {
        check();
    }
    catch (...)
    {
        return std::current_exception();
    }
    return nullptr;
}

}

std::exception_ptr ownerStopRequested()
{
    const auto & owner = OwnerScope::current;
    if (owner.shared)
        return nullptr;
    return exceptionOf([&]
    {
        CurrentThread::checkIfNotCancelled();
        if (owner.background)
            owner.background();
    });
}

bool queryStopRequested()
{
    return !OwnerScope::current.shared && exceptionOf([] { CurrentThread::checkIfNotCancelled(); }) != nullptr;
}

void throwIfBackgroundStopped()
{
    const auto & owner = OwnerScope::current;
    if (!owner.owed && !owner.shared && owner.background)
        owner.background();
}

void throwIfQueryStopped()
{
    const auto & owner = OwnerScope::current;
    if (!owner.owed && !owner.shared)
        CurrentThread::checkIfNotCancelled();
}

std::function<void()> makeQueryInterruptCheck(std::shared_ptr<QueryStatus> query)
{
    if (!query)
        return [] {};
    return [status = std::move(query)]
    {
        /// Also throws the kill's verdict. `false` is the break overflow mode, which a scan has no partial result for.
        if (!status->checkTimeLimit())
            throw Exception(ErrorCodes::TIMEOUT_EXCEEDED,
                "Timeout exceeded: `max_execution_time` passed during a CAS scan, which has no partial result under "
                "`timeout_overflow_mode = 'break'`");
    };
}

bool insideOwed()
{
    return OwnerScope::current.owed;
}

std::exception_ptr backgroundStopRequested()
{
    const auto & owner = OwnerScope::current;
    if (owner.shared || !owner.background)
        return nullptr;
    return exceptionOf(owner.background);
}

namespace
{

/// The throwing check builds a new exception on each call for a query killed without a stored cause, so it runs only
/// after the kill flag that check reads is set.
bool isStoredCauseOfThisThreadsQuery(const std::exception_ptr & e)
{
    if (!e)
        return false;
    const ContextPtr query = CurrentThread::tryGetQueryContext();
    if (!query || !query->isCurrentQueryKilled())
        return false;
    return e == exceptionOf([] { CurrentThread::checkIfNotCancelled(); });
}

}

bool isQueryStoredCause(const std::exception_ptr & e)
{
    return !OwnerScope::current.shared && isStoredCauseOfThisThreadsQuery(e);
}

void addMessageUnlessQueryStoredCause(Exception & e, const std::string & message)
{
    if (!isStoredCauseOfThisThreadsQuery(std::current_exception()))
        e.addMessage(message);
}

void rethrowOwnCopy(const std::exception_ptr & e)
{
    if (!e)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "rethrowOwnCopy: no exception to rethrow");
    if (isStoredCauseOfThisThreadsQuery(e))
        std::rethrow_exception(e);
    try
    {
        std::rethrow_exception(e);
    }
    catch (const Poco::Exception & shared)
    {
        /// The copy allocates; a receiver at its memory limit must still get the shared failure.
        LockMemoryExceptionInThread lock_memory_tracker(VariableContext::Global);
        shared.rethrow();
    }
}

void rethrowIfStoppedOwnersFailure()
{
    if (auto stop = backgroundStopRequested())
        std::rethrow_exception(std::move(stop));
    if (queryStopRequested())
        throw;
}

void throwUnlessInThreadGroup(const ThreadGroupPtr & expected, std::string_view worker)
{
    if (expected && CurrentThread::getGroup() != expected)
        throw Exception(ErrorCodes::CANNOT_SCHEDULE_TASK,
            "{} could not join its thread group, so it sends nothing", worker);
}

bool sleepUnlessQueryStops(uint64_t ms, const std::function<void(uint64_t)> & sleep)
{
    if (insideOwed() || !CurrentThread::getGroup())
    {
        sleep(ms);
        return true;
    }
    constexpr auto slice_ms = static_cast<uint64_t>(kOwnerStopSlice.count());
    uint64_t left = ms;
    do
    {
        if (queryStopRequested())
            return false;
        const uint64_t slice = std::min(left, slice_ms);
        sleep(slice);
        left -= slice;
    } while (left > 0);
    return !queryStopRequested();
}

void waitStoppable(std::condition_variable & cv, std::unique_lock<std::mutex> & lock, const std::function<bool()> & ready)
{
    /// Only a background owner is polled; without one in effect a notification is the only way out.
    if (!OwnerScope::effectiveCheck())
    {
        cv.wait(lock, ready);
        return;
    }
    while (true)
    {
        /// The predicate is leaf-locked by contract (`OwnerScope::background`); unlocking keeps the caller's mutex
        /// free while it builds its exception.
        lock.unlock();
        std::exception_ptr verdict = backgroundStopRequested();
        lock.lock();
        if (verdict)
            std::rethrow_exception(std::move(verdict));
        if (ready())
            return;
        cv.wait_for(lock, kOwnerStopSlice);
    }
}

OwnerScope::OwnerScope(State next)
    : saved(std::exchange(current, std::move(next)))
{
}

OwnerScope::OwnerScope(OwnerScope && other) noexcept
    : saved(std::move(other.saved))
    , active(std::exchange(other.active, false))
{
}

OwnerScope::~OwnerScope()
{
    if (active)
        current = std::move(saved);
}

OwnerScope OwnerScope::background(std::function<void()> throw_if_stopped)
{
    if (current.background)
        throw_if_stopped = [outer = current.background, inner = std::move(throw_if_stopped)]
        {
            outer();
            inner();
        };
    return OwnerScope(State{current.owed, current.shared, std::move(throw_if_stopped)});
}

OwnerScope OwnerScope::owed()
{
    return OwnerScope(State{true, current.shared, current.background});
}

OwnerScope OwnerScope::shared()
{
    return OwnerScope(State{current.owed, true, current.background});
}

std::function<void()> OwnerScope::effectiveCheck()
{
    if (current.owed || current.shared)
        return {};
    return current.background;
}

namespace
{

thread_local std::function<void()> upload_stop;

}

std::function<void()> uploadStopCheck()
{
    const auto & owner = OwnerScope::current;
    /// The returned callable invokes the group's predicate directly, bypassing the blocker check of
    /// `throwIfQueryCanceled`, and runs on pool threads that do not see this thread's blocker. So the blocker is
    /// honoured here, when the stop is captured.
    if (owner.owed || owner.shared || ThreadStatus::QueryCancellationBlocker::isActive())
        return {};
    ThreadGroupPtr thread_group = CurrentThread::getGroup();
    if (!thread_group)
        return {};
    auto predicate = thread_group->getSharedData().throw_if_query_canceled_predicate;
    if (!predicate)
        return {};
    return [keep_group = std::move(thread_group), stop = std::move(predicate)] { stop(); };
}

UploadStopScope::UploadStopScope(std::function<void()> stop)
    : saved(std::exchange(upload_stop, std::move(stop)))
{
}

UploadStopScope::~UploadStopScope()
{
    upload_stop = std::move(saved);
}

const std::function<void()> & UploadStopScope::current()
{
    return upload_stop;
}

}
