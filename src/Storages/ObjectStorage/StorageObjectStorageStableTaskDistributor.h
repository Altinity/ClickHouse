#pragma once

#include <Client/Connection.h>
#include <Common/Logger.h>
#include <base/defines.h>
#include <Interpreters/Cluster.h>
#include <Storages/ObjectStorage/StorageObjectStorageSource.h>
#include <Storages/ObjectStorageQueue/ObjectStorageQueueSource.h>

#include <Poco/Timestamp.h>

#include <unordered_set>
#include <unordered_map>
#include <list>
#include <vector>
#include <mutex>
#include <memory>
#include <optional>
#include <atomic>

namespace DB
{

struct DistributedReadTask
{
    ObjectInfoPtr object;
    /// Microseconds the worker should wait before asking again.
    /// Set only when `object` is empty and the worker understands Antalya protocol version 3.
    std::optional<UInt64> retry_after_us;
};

class StorageObjectStorageStableTaskDistributor
{
public:
    StorageObjectStorageStableTaskDistributor(
        std::shared_ptr<IObjectIterator> iterator_,
        std::vector<std::string> && ids_of_nodes_,
        bool send_over_whole_archive_,
        uint64_t lock_object_storage_task_distribution_ms_);

    /// `worker_supports_task_retry` is false for a peer that did not negotiate Antalya protocol version 3.
    /// The first such peer disables `lock_object_storage_task_distribution_ms` for the rest of the query:
    /// every replica is then given a file immediately, with no `retry_after_us`.
    DistributedReadTask getNextTask(size_t number_of_current_replica, bool worker_supports_task_retry = true);

    /// Insert objects back to unprocessed files
    void rescheduleTasksFromReplica(size_t number_of_current_replica);

    void setExpectedReplicas(size_t replica_count);
    bool replicaDone(size_t number_of_current_replica, bool lost);
    std::optional<size_t> claimRetryReplica();
    bool abandonRetryReplica(size_t number_of_current_replica);

private:
    void replicaDoneLocked(size_t number_of_current_replica, bool lost) TSA_REQUIRES(mutex);
    bool takeRetryOwnershipLocked() TSA_REQUIRES(mutex);
    void decideRetryLocked() TSA_REQUIRES(mutex);
    void queueRemainingIteratorFilesLocked() TSA_REQUIRES(mutex);
    void queueUnreadFileLocked(const ObjectInfoPtr & file, size_t fallback_replica) TSA_REQUIRES(mutex);
    bool hasRetryCandidateLocked() const TSA_REQUIRES(mutex);
    void throwIfUnreadFilesRemainLocked() TSA_REQUIRES(mutex);
    size_t getReplicaForFile(const String & file_path);
    ObjectInfoPtr getPreQueuedFile(size_t number_of_current_replica);
    ObjectInfoPtr getMatchingFileFromIterator(size_t number_of_current_replica);
    DistributedReadTask getAnyUnprocessedFile(size_t number_of_current_replica, bool allow_task_retry);

    void saveLastNodeActivity(size_t number_of_current_replica);

    const std::shared_ptr<IObjectIterator> iterator;
    const bool send_over_whole_archive;

    std::vector<std::vector<ObjectInfoPtr>> connection_to_files;
    std::unordered_map<std::string, std::pair<ObjectInfoPtr, size_t>> unprocessed_files;

    std::vector<std::string> ids_of_nodes;

    std::unordered_map<size_t, Poco::Timestamp> last_node_activity;
    Poco::Timestamp::TimeDiff lock_object_storage_task_distribution_us;
    std::unordered_map<size_t, std::list<ObjectInfoPtr>> replica_to_files_to_be_processed;

    mutable std::mutex mutex;
    bool iterator_exhausted = false;
    size_t expected_replicas = 0;
    std::unordered_set<size_t> running_replicas;
    std::unordered_set<size_t> finished_replicas;
    std::unordered_set<size_t> retry_exhausted_replicas;
    /// Replicas claimed for an unread-file retry. A zero task count exhausts only these replicas.
    std::unordered_set<size_t> retry_attempt_replicas;
    std::unordered_map<size_t, size_t> tasks_taken_since_claim;
    bool retry_requested = false;
    /// Only one reader may start the retry for a given `retry_requested` decision.
    bool retry_taken = false;
    /// Set when any worker in this query cannot carry `retry_after_us`. Further tasks skip the lock.
    std::atomic<bool> task_retry_disabled{false};

    LoggerPtr log = getLogger("StorageClusterTaskDistributor");
};

}
