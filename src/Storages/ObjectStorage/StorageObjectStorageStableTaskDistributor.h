#pragma once

#include <Client/Connection.h>
#include <Common/Logger.h>
#include <Common/UnorderedSetWithMemoryTracking.h>
#include <Interpreters/Cluster.h>
#include <Storages/ObjectStorage/StorageObjectStorageSource.h>
#include <Storages/ObjectStorageQueue/ObjectStorageQueueSource.h>

#include <Poco/Timestamp.h>

#include <unordered_set>
#include <unordered_map>
#include <list>
#include <vector>
#include <atomic>
#include <mutex>
#include <chrono>
#include <optional>
#include <condition_variable>
#include <memory>

namespace DB
{

class QueryStatus;
using QueryStatusPtr = std::shared_ptr<QueryStatus>;

class StorageObjectStorageStableTaskDistributor
{
public:
    StorageObjectStorageStableTaskDistributor(
        std::shared_ptr<IObjectIterator> iterator_,
        std::vector<std::string> && ids_of_nodes_,
        bool send_over_whole_archive_,
<<<<<<< HEAD
        std::chrono::milliseconds wait_for_owner_ = std::chrono::milliseconds(0),
        QueryStatusPtr query_status_ = nullptr);
=======
        uint64_t lock_object_storage_task_distribution_ms_,
        bool iceberg_read_optimization_enabled_);
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)

    ObjectInfoPtr getNextTask(size_t number_of_current_replica, const std::atomic_bool * stop_waiting = nullptr);

    /// Insert objects back to unprocessed files
    void rescheduleTasksFromReplica(size_t number_of_current_replica);

private:
    size_t getReplicaForFile(const String & file_path);
    ObjectInfoPtr getPreQueuedFile(size_t number_of_current_replica);
    ObjectInfoPtr getMatchingFileFromIterator(size_t number_of_current_replica);
    ObjectInfoPtr getAnyUnprocessedFile(size_t number_of_current_replica, const std::atomic_bool * stop_waiting);
    ObjectInfoPtr takeQueuedFile(size_t replica);

    void saveLastNodeActivity(size_t number_of_current_replica);

    const std::shared_ptr<IObjectIterator> iterator;
    const bool send_over_whole_archive;

    const std::chrono::milliseconds wait_for_owner;
    const QueryStatusPtr query_status;

    std::vector<std::vector<ObjectInfoPtr>> connection_to_files;
<<<<<<< HEAD
    std::unordered_map<std::string, ObjectInfoPtr> unprocessed_files;
    /// Archives already handed out or queued when archives are sent as a whole.
    UnorderedSetWithMemoryTracking<String> scheduled_archives;
    std::vector<size_t> remaining_bytes;
=======
    std::unordered_map<std::string, std::pair<ObjectInfoPtr, size_t>> unprocessed_files;
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)

    std::vector<std::string> ids_of_nodes;
    std::vector<bool> replica_seen;
    /// Replicas that have received an empty task: they will not ask again.
    std::vector<bool> replica_finished;
    std::optional<std::chrono::steady_clock::time_point> stealing_allowed_since;

    std::unordered_map<size_t, Poco::Timestamp> last_node_activity;
    Poco::Timestamp::TimeDiff lock_object_storage_task_distribution_us;
    std::unordered_map<size_t, std::list<ObjectInfoPtr>> replica_to_files_to_be_processed;

    std::mutex mutex;
    std::condition_variable replica_seen_cv;
    bool iterator_exhausted = false;
    bool iceberg_read_optimization_enabled = false;

    LoggerPtr log = getLogger("StorageClusterTaskDistributor");
};

}
