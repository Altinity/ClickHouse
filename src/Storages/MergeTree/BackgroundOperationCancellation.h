#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include <Common/ActionBlocker.h>
#include <Common/ThreadStatus.h>

namespace DB
{

/// Makes `group` report a stop when `stopped` is set or any of `blockers` is cancelled, in addition to whatever the
/// group already reports (a nested group inherits the predicates of its parent). The Boolean predicate returns true
/// when the inherited predicate does or when `stopped` is set or a blocker is cancelled; the
/// throwing one calls the inherited throwing predicate first and then throws `ABORTED` with `what`.
///
/// Must be called before any thread attaches to the group. A poll that sees a cancelled blocker sets `stopped`, so the
/// stop outlives the blocker being released; a blocker that is cancelled and released between two polls is not seen.
/// The predicates own everything this function adds (the latch, the blockers, the message). The inherited ones
/// borrow their ancestor: a parent group, or the list entry of a merge, which no group owns. A copy of a predicate
/// is valid while the operation that installed the inherited predicates is alive. Holding the group is necessary
/// but not sufficient.
void installCancellationPredicates(
    ThreadGroup & group,
    std::shared_ptr<std::atomic_bool> stopped,
    std::vector<ActionBlocker> blockers,
    std::string what);

/// An owned copy of the throwing predicate of `group`, for checks made after the thread has left the group.
/// The copy is valid only while `group` is alive and the operation that installed its inherited predicates is
/// (see `installCancellationPredicates`).
/// Never empty: throws `LOGICAL_ERROR` if no predicate was installed, which means a call site forgot
/// `installCancellationPredicates`.
ThrowIfQueryCanceledPredicate getThrowingCancellationPredicate(const ThreadGroup & group);

/// Throws `CANNOT_SCHEDULE_TASK` unless the current thread is attached to `group`. `ThreadGroupSwitcher` only logs
/// a failed attach, and an operation that goes on outside its group could not be stopped.
void checkAttachedTo(const ThreadGroupPtr & group);

}
