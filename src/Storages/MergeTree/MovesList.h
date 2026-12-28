#pragma once
#include <Storages/MergeTree/BackgroundProcessList.h>
#include <Interpreters/StorageID.h>
#include <Common/ActionBlocker.h>
#include <Common/Stopwatch.h>
#include <Common/CurrentMetrics.h>
#include <Poco/URI.h>
#include <atomic>
#include <memory>
#include <boost/noncopyable.hpp>

namespace CurrentMetrics
{
    extern const Metric Move;
}

namespace DB
{

struct MoveInfo
{
    std::string database;
    std::string table;
    std::string part_name;
    std::string target_disk_name;
    std::string target_disk_path;
    UInt64 part_size{};

    Float64 elapsed{};
    UInt64 thread_id{};
};

struct MovesListElement : private boost::noncopyable
{
    const StorageID table_id;
    const std::string part_name;
    const std::string target_disk_name;
    const std::string target_disk_path;
    const UInt64 part_size;

    Stopwatch watch;
    const UInt64 thread_id;

    /// Latch of the cancellation predicates of the move's thread group. Shared, because copies of the predicates
    /// outlive the entry's scope.
    std::shared_ptr<std::atomic_bool> is_cancelled = std::make_shared<std::atomic_bool>(false);

    MovesListElement(
        const StorageID & table_id_,
        const std::string & part_name_,
        const std::string & target_disk_name_,
        const std::string & target_disk_path_,
        UInt64 part_size_);

    MoveInfo getInfo() const;
};


/// List of currently processing moves
class MovesList final : public BackgroundProcessList<MovesListElement, MoveInfo>
{
private:
    using Parent = BackgroundProcessList<MovesListElement, MoveInfo>;

public:
    MovesList()
        : Parent(CurrentMetrics::Move)
    {}

    /// Cancel all current and future moves. Used on server shutdown.
    /// A move sees it through the predicates it installs on its thread group.
    void cancelAll();

    /// Every entry's predicate holds a copy. The blocker stays cancelled for good, so a move that registers after
    /// `cancelAll` is stopped too. A copy shares the counter with the list, also if taken before `cancelAll`.
    ActionBlocker getShutdownBlocker() const { return shutdown_blocker; }

private:
    ActionBlocker shutdown_blocker;
};

}
