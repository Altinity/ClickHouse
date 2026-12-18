#include <Storages/MergeTree/BackgroundOperationCancellation.h>

#include <Common/CurrentThread.h>
#include <Common/Exception.h>

namespace DB
{

namespace ErrorCodes
{
    extern const int ABORTED;
    extern const int CANNOT_SCHEDULE_TASK;
    extern const int LOGICAL_ERROR;
}

namespace
{

/// Copies share the latch and the counters of the blockers.
struct StopPoll
{
    std::shared_ptr<std::atomic_bool> stopped;
    std::vector<ActionBlocker> blockers;

    bool operator()() const
    {
        if (stopped->load(std::memory_order_relaxed))
            return true;
        for (const auto & blocker : blockers)
        {
            if (blocker.isCancelled())
            {
                stopped->store(true, std::memory_order_relaxed);
                return true;
            }
        }
        return false;
    }
};

}

void installCancellationPredicates(
    ThreadGroup & group,
    std::shared_ptr<std::atomic_bool> stopped,
    std::vector<ActionBlocker> blockers,
    std::string what)
{
    auto inherited = group.getSharedData();
    StopPoll poll{std::move(stopped), std::move(blockers)};

    group.setQueryCancellationPredicates(
        [inherited_is_canceled = std::move(inherited.query_is_canceled_predicate), poll]() -> bool
        {
            return (inherited_is_canceled && inherited_is_canceled()) || poll();
        },
        [inherited_throw = std::move(inherited.throw_if_query_canceled_predicate), poll, message = std::move(what)]()
        {
            if (inherited_throw)
                inherited_throw();
            if (poll())
                throw Exception(ErrorCodes::ABORTED, "{}", message);
        });
}

ThrowIfQueryCanceledPredicate getThrowingCancellationPredicate(const ThreadGroup & group)
{
    auto predicate = group.getSharedData().throw_if_query_canceled_predicate;
    if (!predicate)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "No cancellation predicate installed on the thread group");
    return predicate;
}

void checkAttachedTo(const ThreadGroupPtr & group)
{
    if (CurrentThread::getGroup() != group)
        throw Exception(ErrorCodes::CANNOT_SCHEDULE_TASK, "Cannot attach the thread to the thread group of the background operation");
}

}
