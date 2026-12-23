#include <Storages/ObjectStorage/StorageObjectStorageStableTaskDistributor.h>
#include <Common/SipHash.h>
#include <Common/maskSensitiveQueryParameters.h>
#include <consistent_hashing.h>
#include <optional>

namespace ProfileEvents
{
    extern const Event ObjectStorageClusterSentToMatchedReplica;
    extern const Event ObjectStorageClusterSentToNonMatchedReplica;
};

namespace DB
{

namespace ErrorCodes
{
    extern const int LOGICAL_ERROR;
    extern const int CANNOT_READ_ALL_DATA;
    extern const int NOT_IMPLEMENTED;
};

namespace
{

String getSchedulingIdentifier(const ObjectInfoPtr & object_info, bool send_over_whole_archive)
{
    if (send_over_whole_archive && object_info->isArchive())
        return object_info->getIdentifierForPath(object_info->getPathToArchive());

    if (auto metadata_path = object_info->getPathInDataLakeMetadata())
    {
        /// The coordinator may not be a replica, and replicas need not share its filesystem, so local files cannot be dispatched.
        if (auto local_path = object_info->getExternalLocalPath())
            throw Exception(
                ErrorCodes::NOT_IMPLEMENTED,
                "Iceberg metadata references the file '{}' on the local filesystem, outside of the table location. "
                "Such a file cannot be read by a cluster function, which distributes the work across replicas that "
                "do not share this filesystem. Read the table without the `*Cluster` function instead",
                *local_path);

        return object_info->getIdentifierForPath(*metadata_path);
    }

    return object_info->getIdentifier();
}

}

StorageObjectStorageStableTaskDistributor::StorageObjectStorageStableTaskDistributor(
    std::shared_ptr<IObjectIterator> iterator_,
    std::vector<std::string> && ids_of_nodes_,
    bool send_over_whole_archive_,
    uint64_t lock_object_storage_task_distribution_ms_)
    : iterator(std::move(iterator_))
    , send_over_whole_archive(send_over_whole_archive_)
    , connection_to_files(ids_of_nodes_.size())
    , ids_of_nodes(std::move(ids_of_nodes_))
    , lock_object_storage_task_distribution_us(lock_object_storage_task_distribution_ms_ * 1000)
    , iterator_exhausted(false)
{
    Poco::Timestamp now;
    size_t nodes = ids_of_nodes.size();
    for (size_t i = 0; i < nodes; ++i)
    {
        replica_to_files_to_be_processed[i] = std::list<ObjectInfoPtr>{};
        last_node_activity[i] = now;
    }
}

DistributedReadTask StorageObjectStorageStableTaskDistributor::getNextTask(size_t number_of_current_replica, bool worker_supports_task_retry)
{
    LOG_TRACE(log, "Received request from replica {} looking for a file", number_of_current_replica);

    /// One peer that cannot be asked to wait makes the lock useless: that peer would take another
    /// node's file immediately. Run the rest of the query as if the setting were 0.
    if (!worker_supports_task_retry && !task_retry_disabled.exchange(true, std::memory_order_relaxed))
    {
        LOG_INFO(
            log,
            "Replica {} does not support task retry, ignoring `lock_object_storage_task_distribution_ms` for this query",
            number_of_current_replica);
    }
    const bool allow_task_retry = worker_supports_task_retry && !task_retry_disabled.load(std::memory_order_relaxed);

    saveLastNodeActivity(number_of_current_replica);

    {
        std::lock_guard lock(mutex);
        auto processed_file_list_ptr = replica_to_files_to_be_processed.find(number_of_current_replica);
        if (processed_file_list_ptr == replica_to_files_to_be_processed.end())
            throw Exception(
                ErrorCodes::LOGICAL_ERROR,
                "Replica number {} was marked as lost, can't set task for it anymore",
                number_of_current_replica
            );
    }

    // 1. Check pre-queued files first
    auto file = getPreQueuedFile(number_of_current_replica);
    // 2. Try to find a matching file from the iterator
    if (!file)
        file = getMatchingFileFromIterator(number_of_current_replica);
    // 3. Process unprocessed files if iterator is exhausted
    if (!file)
    {
        auto pending = getAnyUnprocessedFile(number_of_current_replica, allow_task_retry);
        if (pending.retry_after_us)
            return pending;
        file = std::move(pending.object);
    }

    if (file)
    {
        std::lock_guard lock(mutex);
        auto processed_file_list_ptr = replica_to_files_to_be_processed.find(number_of_current_replica);
        if (processed_file_list_ptr == replica_to_files_to_be_processed.end())
        { // It is possible that replica was lost after check in the begining of the method
            queueUnreadFileLocked(file, number_of_current_replica);
        }
        else
        {
            processed_file_list_ptr->second.push_back(file);
            ++tasks_taken_since_claim[number_of_current_replica];
        }
    }

    return DistributedReadTask{.object = std::move(file), .retry_after_us = std::nullopt};
}

size_t StorageObjectStorageStableTaskDistributor::getReplicaForFile(const String & file_path)
{
    size_t nodes_count = ids_of_nodes.size();

    /// Trivial case
    if (nodes_count < 2)
        return 0;

    /// Rendezvous hashing
    auto replica = replica_to_files_to_be_processed.begin();
    if (replica == replica_to_files_to_be_processed.end())
        throw Exception(
            ErrorCodes::LOGICAL_ERROR,
            "No active replicas, can't find best replica for file {}",
            file_path
        );

    size_t best_id = replica->first;
    UInt64 best_weight = sipHash64(ids_of_nodes[best_id] + file_path);
    ++replica;
    while (replica != replica_to_files_to_be_processed.end())
    {
        size_t id = replica->first;
        UInt64 weight = sipHash64(ids_of_nodes[id] + file_path);
        if (weight > best_weight)
        {
            best_weight = weight;
            best_id = id;
        }
        ++replica;
    }
    return best_id;
}

ObjectInfoPtr StorageObjectStorageStableTaskDistributor::getPreQueuedFile(size_t number_of_current_replica)
{
    std::lock_guard lock(mutex);

    if (connection_to_files.size() <= number_of_current_replica)
        throw Exception(
            ErrorCodes::LOGICAL_ERROR,
            "Replica number {} is out of range. Expected range: [0, {})",
            number_of_current_replica,
            connection_to_files.size()
        );

    auto & files = connection_to_files[number_of_current_replica];

    while (!files.empty())
    {
        auto next_file = files.back();
        files.pop_back();

        auto file_identifier = getSchedulingIdentifier(next_file, send_over_whole_archive);
        auto it = unprocessed_files.find(file_identifier);
        if (it == unprocessed_files.end())
            continue;

        unprocessed_files.erase(it);

        LOG_TRACE(
            log,
            "Assigning pre-queued file {} to replica {}",
            maskCredentialsInURI(file_identifier),
            number_of_current_replica
        );

        ProfileEvents::increment(ProfileEvents::ObjectStorageClusterSentToMatchedReplica);
        return next_file;
    }

    return {};
}

ObjectInfoPtr StorageObjectStorageStableTaskDistributor::getMatchingFileFromIterator(size_t number_of_current_replica)
{
    {
        std::lock_guard lock(mutex);
        if (iterator_exhausted)
            return {};
    }

    while (true)
    {
        ObjectInfoPtr object_info;

        {
            std::lock_guard lock(mutex);
            object_info = iterator->next(0);

            if (!object_info)
            {
                LOG_TEST(log, "Iterator is exhausted");
                iterator_exhausted = true;
                break;
            }
        }

        String file_identifier;
        if (send_over_whole_archive && object_info->isArchive())
        {
            file_identifier = getSchedulingIdentifier(object_info, send_over_whole_archive);
            LOG_TEST(log, "Will send over the whole archive {} to replicas. "
                     "This will be suboptimal, consider turning on "
                     "cluster_function_process_archive_on_multiple_nodes setting", maskCredentialsInURI(file_identifier));
        }
        else
        {
            file_identifier = getSchedulingIdentifier(object_info, send_over_whole_archive);
        }

        size_t file_replica_idx;

        {
            std::lock_guard lock(mutex);
            /// Last-replica loss can empty the map while this walk still holds a file.
            /// Keep that file unread-visible instead of hashing with no replica left.
            if (replica_to_files_to_be_processed.empty())
            {
                queueUnreadFileLocked(object_info, number_of_current_replica);
                return {};
            }
            file_replica_idx = getReplicaForFile(file_identifier);
        }

        if (file_replica_idx == number_of_current_replica)
        {
            LOG_TRACE(
                log, "Found file {} for replica {}",
                maskCredentialsInURI(file_identifier), number_of_current_replica
            );

            ProfileEvents::increment(ProfileEvents::ObjectStorageClusterSentToMatchedReplica);
            return object_info;
        }
        LOG_TEST(
            log,
            "Found file {} for replica {} (number of current replica: {})",
            maskCredentialsInURI(file_identifier),
            file_replica_idx,
            number_of_current_replica
        );

        // Queue file for its assigned replica
        {
            std::lock_guard lock(mutex);
            unprocessed_files.emplace(file_identifier, std::make_pair(object_info, file_replica_idx));
            connection_to_files[file_replica_idx].push_back(object_info);
        }
    }

    return {};
}

DistributedReadTask StorageObjectStorageStableTaskDistributor::getAnyUnprocessedFile(size_t number_of_current_replica, bool allow_task_retry)
{
    /// Limit time of node activity to keep task in queue
    Poco::Timestamp activity_limit;
    Poco::Timestamp oldest_activity;
    if (lock_object_storage_task_distribution_us > 0)
        activity_limit -= lock_object_storage_task_distribution_us;

    std::lock_guard lock(mutex);

    if (!unprocessed_files.empty())
    {
        auto it = unprocessed_files.begin();

        while (it != unprocessed_files.end())
        {
            auto number_of_matched_replica = it->second.second;
            auto last_activity = last_node_activity.find(number_of_matched_replica);
            if (lock_object_storage_task_distribution_us <= 0 // file deferring is turned off
                || !allow_task_retry // this request must not wait: peer is old, or the query already saw one
                || it->second.second == number_of_current_replica // file is matching with current replica
                || last_activity == last_node_activity.end() // msut never be happen, last_activity is filled for each replica on start
                || activity_limit > last_activity->second) // matched replica did not ask for a new files for a while
            {
                auto next_file = it->second.first;
                unprocessed_files.erase(it);

                auto file_path = getSchedulingIdentifier(next_file, send_over_whole_archive);
                LOG_TRACE(
                    log,
                    "Iterator exhausted. Assigning unprocessed file {} to replica {} from matched replica {}",
                    file_path,
                    number_of_current_replica,
                    number_of_matched_replica
                );

                ProfileEvents::increment(ProfileEvents::ObjectStorageClusterSentToNonMatchedReplica);
                return DistributedReadTask{.object = std::move(next_file), .retry_after_us = std::nullopt};
            }

            oldest_activity = std::min(oldest_activity, last_activity->second);
            ++it;
        }

        LOG_TRACE(
            log,
            "No unprocessed file for replica {}, need to retry after {} us",
            number_of_current_replica,
            oldest_activity - activity_limit
        );

        /// All unprocessed files owned by alive replicas with recently activity.
        /// The worker waits `(oldest_activity - activity_limit)` microseconds, then asks again.
        auto retry_after_us = oldest_activity - activity_limit;
        if (retry_after_us < 0)
            retry_after_us = 0;
        return DistributedReadTask{.object = nullptr, .retry_after_us = static_cast<UInt64>(retry_after_us)};
    }

    return {};
}

void StorageObjectStorageStableTaskDistributor::saveLastNodeActivity(size_t number_of_current_replica)
{
    Poco::Timestamp now;
    std::lock_guard lock(mutex);
    last_node_activity[number_of_current_replica] = now;
}

void StorageObjectStorageStableTaskDistributor::setExpectedReplicas(size_t replica_count)
{
    std::lock_guard lock(mutex);
    expected_replicas = replica_count;
    running_replicas.clear();
    finished_replicas.clear();
    retry_exhausted_replicas.clear();
    retry_attempt_replicas.clear();
    tasks_taken_since_claim.clear();
    retry_requested = false;
    retry_taken = false;
    for (size_t replica = 0; replica < replica_count; ++replica)
        running_replicas.insert(replica);
}

bool StorageObjectStorageStableTaskDistributor::replicaDone(size_t number_of_current_replica, bool lost)
{
    std::lock_guard lock(mutex);
    replicaDoneLocked(number_of_current_replica, lost);
    return takeRetryOwnershipLocked();
}

bool StorageObjectStorageStableTaskDistributor::takeRetryOwnershipLocked()
{
    if (!retry_requested || retry_taken)
        return false;

    retry_taken = true;
    return true;
}

std::optional<size_t> StorageObjectStorageStableTaskDistributor::claimRetryReplica()
{
    std::lock_guard lock(mutex);
    if (!retry_requested)
        return std::nullopt;

    for (const auto & [replica, _] : replica_to_files_to_be_processed)
    {
        if (!finished_replicas.contains(replica) || retry_exhausted_replicas.contains(replica))
            continue;

        finished_replicas.erase(replica);
        running_replicas.insert(replica);
        retry_attempt_replicas.insert(replica);
        tasks_taken_since_claim[replica] = 0;
        /// The previous subquery already returned these files. A later loss of the retry
        /// subquery must reschedule only the files that subquery takes.
        replica_to_files_to_be_processed[replica].clear();
        retry_requested = false;
        retry_taken = false;
        LOG_INFO(log, "Retrying unread files on replica {}", replica);
        return replica;
    }

    retry_requested = false;
    retry_taken = false;
    throwIfUnreadFilesRemainLocked();
    return std::nullopt;
}

bool StorageObjectStorageStableTaskDistributor::abandonRetryReplica(size_t number_of_current_replica)
{
    std::lock_guard lock(mutex);
    running_replicas.erase(number_of_current_replica);
    finished_replicas.insert(number_of_current_replica);
    retry_attempt_replicas.erase(number_of_current_replica);
    retry_exhausted_replicas.insert(number_of_current_replica);
    decideRetryLocked();
    return retry_requested;
}

void StorageObjectStorageStableTaskDistributor::replicaDoneLocked(size_t number_of_current_replica, bool lost)
{
    running_replicas.erase(number_of_current_replica);
    finished_replicas.erase(number_of_current_replica);
    const bool retry_attempt = retry_attempt_replicas.erase(number_of_current_replica) > 0;
    if (lost)
        retry_exhausted_replicas.insert(number_of_current_replica);
    else
    {
        finished_replicas.insert(number_of_current_replica);
        /// Keep the replica in the map so it can be reused, but drop files it already returned.
        /// `rescheduleTasksFromReplica` returns every file still stored for that replica.
        if (auto files = replica_to_files_to_be_processed.find(number_of_current_replica);
            files != replica_to_files_to_be_processed.end())
            files->second.clear();
    }

    if (!lost && retry_attempt && running_replicas.empty())
    {
        queueRemainingIteratorFilesLocked();
        /// A retry that took no file cannot make progress on the unread files.
        /// An original subquery that received no file is still a retry candidate:
        /// the unread files may have appeared only after another replica was lost.
        if (tasks_taken_since_claim[number_of_current_replica] == 0 && !unprocessed_files.empty())
            retry_exhausted_replicas.insert(number_of_current_replica);
    }
    decideRetryLocked();
}

void StorageObjectStorageStableTaskDistributor::decideRetryLocked()
{
    retry_requested = false;
    if (expected_replicas == 0 || !running_replicas.empty())
        return;

    queueRemainingIteratorFilesLocked();
    if (unprocessed_files.empty())
        return;

    if (hasRetryCandidateLocked())
    {
        retry_requested = true;
        return;
    }

    throwIfUnreadFilesRemainLocked();
}

void StorageObjectStorageStableTaskDistributor::queueRemainingIteratorFilesLocked()
{
    if (iterator_exhausted)
        return;

    while (true)
    {
        ObjectInfoPtr object_info = iterator->next(0);
        if (!object_info)
        {
            iterator_exhausted = true;
            break;
        }

        /// After the last replica is lost the map is empty, so leftover iterator
        /// files stay only in `unprocessed_files` for the unread-file check.
        queueUnreadFileLocked(object_info, 0);
    }
}

void StorageObjectStorageStableTaskDistributor::queueUnreadFileLocked(const ObjectInfoPtr & file, size_t fallback_replica)
{
    auto file_identifier = getSchedulingIdentifier(file, send_over_whole_archive);
    /// Hashing needs a remaining replica. With none left, keep the file only in
    /// `unprocessed_files` so `throwIfUnreadFilesRemainLocked` can fail the query.
    size_t file_replica_idx = fallback_replica;
    if (!replica_to_files_to_be_processed.empty())
    {
        file_replica_idx = getReplicaForFile(file_identifier);
        connection_to_files[file_replica_idx].push_back(file);
    }
    unprocessed_files.emplace(file_identifier, std::make_pair(file, file_replica_idx));
}

bool StorageObjectStorageStableTaskDistributor::hasRetryCandidateLocked() const
{
    for (const auto & [replica, _] : replica_to_files_to_be_processed)
    {
        if (finished_replicas.contains(replica) && !retry_exhausted_replicas.contains(replica))
            return true;
    }
    return false;
}

void StorageObjectStorageStableTaskDistributor::throwIfUnreadFilesRemainLocked()
{
    queueRemainingIteratorFilesLocked();
    if (!unprocessed_files.empty())
        throw Exception(
            ErrorCodes::CANNOT_READ_ALL_DATA,
            "Cannot read all data: every connected replica finished while some files were still unread");
}

void StorageObjectStorageStableTaskDistributor::rescheduleTasksFromReplica(size_t number_of_current_replica)
{
    LOG_INFO(log, "Replica {} is marked as lost, tasks are returned to queue", number_of_current_replica);
    std::lock_guard lock(mutex);

    auto processed_file_list_ptr = replica_to_files_to_be_processed.find(number_of_current_replica);
    if (processed_file_list_ptr == replica_to_files_to_be_processed.end())
        throw Exception(
            ErrorCodes::LOGICAL_ERROR,
            "Replica number {} was marked as lost already",
            number_of_current_replica
        );

    /// Return the files even when this is the last remaining replica. A retry send
    /// can fail after the other replica was already removed, and those files must
    /// stay unread-visible so the query fails with the unread-file error.
    auto files = std::move(processed_file_list_ptr->second);
    replica_to_files_to_be_processed.erase(number_of_current_replica);
    for (const auto & file : files)
        queueUnreadFileLocked(file, number_of_current_replica);
}

}
