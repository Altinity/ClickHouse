#include <optional>
#include <atomic>
#include <thread>

#include <gtest/gtest.h>

#include <base/defines.h>
#include <Common/ActionBlocker.h>
#include <Common/CurrentThread.h>
#include <Common/Exception.h>
#include <Common/FailPoint.h>
#include <Common/ThreadGroupSwitcher.h>
#include <Common/ThreadStatus.h>
#include <Common/setThreadName.h>
#include <Common/tests/gtest_global_context.h>
#include <Interpreters/Context.h>
#include <Storages/MergeTree/BackgroundOperationCancellation.h>
#include <Storages/MergeTree/MovesList.h>
#include <Interpreters/StorageID.h>

namespace DB
{

namespace ErrorCodes
{
    extern const int ABORTED;
    extern const int CANNOT_SCHEDULE_TASK;
    extern const int LOGICAL_ERROR;
}

namespace FailPoints
{
    extern const char thread_group_switcher_post_attach_failure[];
}

namespace
{

/// Runs `body` on a thread with its own `ThreadStatus`, as the groups read it on creation.
template <typename F>
void runOnThread(F && body)
{
    std::thread t([&]
    {
        ThreadStatus ts;
        body(getContext().context);
    });
    t.join();
}

int errorCodeOf(const std::function<void()> & f)
{
    try
    {
        f();
    }
    catch (const Exception & e)
    {
        return e.code();
    }
    return 0;
}

}

TEST(BackgroundOperationCancellation, ParentThrowingPredicateFiresFirst)
{
    runOnThread([](ContextPtr context)
    {
        auto parent = ThreadGroup::createWithoutQueryContext(context);
        parent->setQueryCancellationPredicates(
            [] { return false; },
            [] { throw Exception(ErrorCodes::CANNOT_SCHEDULE_TASK, "parent"); });

        auto child = ThreadGroup::createForBackgroundOperation(context, parent);
        auto stopped = std::make_shared<std::atomic_bool>(true);
        installCancellationPredicates(*child, stopped, {}, "child");

        /// Both are stopped; the parent's message must win.
        try
        {
            getThrowingCancellationPredicate(*child)();
            FAIL() << "expected an exception";
        }
        catch (const Exception & e)
        {
            EXPECT_EQ(e.code(), ErrorCodes::CANNOT_SCHEDULE_TASK);
            EXPECT_NE(e.message().find("parent"), std::string::npos);
        }
    });
}

TEST(BackgroundOperationCancellation, BooleanFormInheritsAndPolls)
{
    runOnThread([](ContextPtr context)
    {
        auto parent_stopped = std::make_shared<std::atomic_bool>(false);
        auto parent = ThreadGroup::createWithoutQueryContext(context);
        parent->setQueryCancellationPredicates([parent_stopped] { return parent_stopped->load(); }, [] {});

        auto child = ThreadGroup::createForBackgroundOperation(context, parent);
        auto stopped = std::make_shared<std::atomic_bool>(false);
        installCancellationPredicates(*child, stopped, {}, "stopped");

        auto is_canceled = child->getSharedData().query_is_canceled_predicate;
        EXPECT_FALSE(is_canceled());
        parent_stopped->store(true);
        EXPECT_TRUE(is_canceled());
        parent_stopped->store(false);
        stopped->store(true);
        EXPECT_TRUE(is_canceled());
    });
}

TEST(BackgroundOperationCancellation, ThrowingFormSeesBlockerWithoutBooleanForm)
{
    runOnThread([](ContextPtr context)
    {
        ActionBlocker blocker;
        auto group = ThreadGroup::createForBackgroundOperation(context, nullptr);
        installCancellationPredicates(*group, std::make_shared<std::atomic_bool>(false), {blocker}, "stopped by blocker");

        auto throwing = getThrowingCancellationPredicate(*group);
        EXPECT_EQ(errorCodeOf(throwing), 0);

        blocker.cancelForever();
        EXPECT_EQ(errorCodeOf(throwing), ErrorCodes::ABORTED);
    });
}

TEST(BackgroundOperationCancellation, BlockerSeenCancelledLatches)
{
    runOnThread([](ContextPtr context)
    {
        ActionBlocker blocker;
        auto stopped = std::make_shared<std::atomic_bool>(false);
        auto group = ThreadGroup::createForBackgroundOperation(context, nullptr);
        installCancellationPredicates(*group, stopped, {blocker}, "stopped");

        std::optional<ActionLock> lock = blocker.cancel();
        auto is_canceled = group->getSharedData().query_is_canceled_predicate;
        EXPECT_TRUE(is_canceled());
        EXPECT_TRUE(stopped->load());

        lock.reset();
        EXPECT_FALSE(blocker.isCancelled());
        EXPECT_TRUE(is_canceled());
        EXPECT_EQ(errorCodeOf(getThrowingCancellationPredicate(*group)), ErrorCodes::ABORTED);
    });
}

TEST(BackgroundOperationCancellation, PredicateOutlivesItsListEntry)
{
    runOnThread([](ContextPtr context)
    {
        ThrowIfQueryCanceledPredicate throwing;
        QueryIsCanceledPredicate is_canceled;
        {
            MovesList list;
            auto entry = std::make_unique<MovesListElement>(StorageID("db", "t"), "part", "disk", "/path", 1);
            auto group = ThreadGroup::createForBackgroundOperation(context, nullptr);
            installCancellationPredicates(*group, entry->is_cancelled, {list.getShutdownBlocker()}, "stopped");
            throwing = getThrowingCancellationPredicate(*group);
            is_canceled = group->getSharedData().query_is_canceled_predicate;
            entry->is_cancelled->store(true);
        }
        /// The entry, its group and the list are gone.
        EXPECT_TRUE(is_canceled());
        EXPECT_EQ(errorCodeOf(throwing), ErrorCodes::ABORTED);
    });
}

TEST(BackgroundOperationCancellation, ExceptionUnderSwitcherLeavesOriginalGroup)
{
    runOnThread([](ContextPtr context)
    {
        auto original = std::make_shared<ThreadGroup>(context, 0);
        setThreadName(ThreadName::TCP_HANDLER);
        CurrentThread::attachToGroupIfDetached(original);
        auto * original_status = current_thread;

        auto group = ThreadGroup::createForBackgroundOperation(context, nullptr);
        installCancellationPredicates(*group, std::make_shared<std::atomic_bool>(true), {}, "stopped");

        try
        {
            ThreadGroupSwitcher switcher(group, ThreadName::MERGE_MUTATE, /*allow_existing_group*/ true);
            checkAttachedTo(group);
            EXPECT_EQ(CurrentThread::getGroup(), group);
            throw Exception(ErrorCodes::ABORTED, "from under the switcher");
        }
        catch (const Exception & e)
        {
            EXPECT_EQ(e.code(), ErrorCodes::ABORTED);
        }

        EXPECT_EQ(current_thread, original_status);
        EXPECT_EQ(CurrentThread::getGroup(), original);
        EXPECT_EQ(getThreadName(), ThreadName::TCP_HANDLER);
        CurrentThread::detachFromGroupIfNotDetached();
    });
}

TEST(BackgroundOperationCancellation, CheckAttachedToThrowsWhenAttachFailed)
{
    runOnThread([](ContextPtr context)
    {
        auto original = std::make_shared<ThreadGroup>(context, 0);
        setThreadName(ThreadName::TCP_HANDLER);
        CurrentThread::attachToGroupIfDetached(original);

        auto group = ThreadGroup::createForBackgroundOperation(context, nullptr);

        FailPointInjection::enableFailPoint(FailPoints::thread_group_switcher_post_attach_failure);
        {
            ThreadGroupSwitcher switcher(group, ThreadName::MERGE_MUTATE, /*allow_existing_group*/ true);
            EXPECT_EQ(errorCodeOf([&] { checkAttachedTo(group); }), ErrorCodes::CANNOT_SCHEDULE_TASK);
            EXPECT_EQ(CurrentThread::getGroup(), original);
        }
        FailPointInjection::disableFailPoint(FailPoints::thread_group_switcher_post_attach_failure);

        EXPECT_EQ(CurrentThread::getGroup(), original);
        CurrentThread::detachFromGroupIfNotDetached();
    });
}

TEST(BackgroundOperationCancellation, ChildOfContextlessRootHasNoQueryContext)
{
    runOnThread([](ContextPtr context)
    {
        auto root = ThreadGroup::createWithoutQueryContext(context);
        auto child = ThreadGroup::createForBackgroundOperation(context, root);
        EXPECT_FALSE(root->with_query_context);
        EXPECT_FALSE(child->with_query_context);
    });
}

/// A group nobody installed predicates on is a call site that forgot to; `LOGICAL_ERROR` aborts in debug and
/// sanitizer builds.
#ifndef DEBUG_OR_SANITIZER_BUILD
TEST(BackgroundOperationCancellation, ThrowingPredicateWithoutInstallThrowsLogicalError)
{
    runOnThread([](ContextPtr context)
    {
        auto group = ThreadGroup::createForBackgroundOperation(context, nullptr);
        EXPECT_EQ(errorCodeOf([&] { getThrowingCancellationPredicate(*group); }), ErrorCodes::LOGICAL_ERROR);
    });
}
#else
TEST(BackgroundOperationCancellationDeathTest, ThrowingPredicateWithoutInstallAborts)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    EXPECT_DEATH(
        {
            runOnThread([](ContextPtr context)
            {
                auto group = ThreadGroup::createForBackgroundOperation(context, nullptr);
                getThrowingCancellationPredicate(*group);
            });
        },
        "No cancellation predicate installed");
}
#endif

TEST(BackgroundOperationCancellation, MovesListCancelAllCoversEarlierAndLaterBlockers)
{
    MovesList list;
    auto before = list.getShutdownBlocker();
    EXPECT_FALSE(before.isCancelled());

    list.cancelAll();

    auto after = list.getShutdownBlocker();
    EXPECT_TRUE(before.isCancelled());
    EXPECT_TRUE(after.isCancelled());
}

}
