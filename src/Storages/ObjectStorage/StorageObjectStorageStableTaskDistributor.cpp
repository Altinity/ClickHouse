#include <Storages/ObjectStorage/StorageObjectStorageStableTaskDistributor.h>
#include <Interpreters/ProcessList.h>
#include <Common/SipHash.h>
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
};

namespace
{

/// Nothing notifies `replica_seen_cv` on cancellation, so the wait is done in steps.
constexpr auto cancellation_check_interval = std::chrono::milliseconds(100);

size_t getTaskWeight(const ObjectInfoPtr & object_info)
{
    if (auto size = object_info->getFileSizeHint())
        return std::max<size_t>(1, *size);
    if (auto metadata = object_info->getObjectMetadata(); metadata && metadata->is_size_known && metadata->size_bytes)
        return metadata->size_bytes;
    return 1;
}

String getSchedulingIdentifier(const ObjectInfoPtr & object_info, bool send_over_whole_archive)
{
    if (send_over_whole_archive && object_info->isArchive())
        return object_info->getIdentifierForPath(object_info->getPathToArchive());

    return object_info->getIdentifier();
}

}

StorageObjectStorageStableTaskDistributor::StorageObjectStorageStableTaskDistributor(
    std::shared_ptr<IObjectIterator> iterator_,
    std::vector<std::string> && ids_of_nodes_,
    bool send_over_whole_archive_,
<<<<<<< HEAD
    std::chrono::milliseconds wait_for_owner_,
    QueryStatusPtr query_status_)
=======
    uint64_t lock_object_storage_task_distribution_ms_,
    bool iceberg_read_optimization_enabled_)
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
    : iterator(std::move(iterator_))
    , send_over_whole_archive(send_over_whole_archive_)
    , wait_for_owner(wait_for_owner_)
    , query_status(std::move(query_status_))
    , connection_to_files(ids_of_nodes_.size())
    , remaining_bytes(ids_of_nodes_.size(), 0)
    , ids_of_nodes(std::move(ids_of_nodes_))
<<<<<<< HEAD
    , replica_seen(ids_of_nodes.size(), false)
    , replica_finished(ids_of_nodes.size(), false)
=======
    , lock_object_storage_task_distribution_us(lock_object_storage_task_distribution_ms_ * 1000)
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
    , iterator_exhausted(false)
    , iceberg_read_optimization_enabled(iceberg_read_optimization_enabled_)
{
    Poco::Timestamp now;
    size_t nodes = ids_of_nodes.size();
    for (size_t i = 0; i < nodes; ++i)
    {
        replica_to_files_to_be_processed[i] = std::list<ObjectInfoPtr>{};
        last_node_activity[i] = now;
    }
}

ObjectInfoPtr StorageObjectStorageStableTaskDistributor::getNextTask(size_t number_of_current_replica, const std::atomic_bool * stop_waiting)
{
    LOG_TRACE(log, "Received request from replica {} looking for a file", number_of_current_replica);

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
<<<<<<< HEAD
    return getAnyUnprocessedFile(number_of_current_replica, stop_waiting);
=======
    if (!file)
        file = getAnyUnprocessedFile(number_of_current_replica);

    if (file)
    {
        std::lock_guard lock(mutex);
        auto processed_file_list_ptr = replica_to_files_to_be_processed.find(number_of_current_replica);
        if (processed_file_list_ptr == replica_to_files_to_be_processed.end())
        { // It is possible that replica was lost after check in the begining of the method
            auto file_identifier = getSchedulingIdentifier(file, send_over_whole_archive);
            auto file_replica_idx = getReplicaForFile(file_identifier);
            unprocessed_files.emplace(file_identifier, std::make_pair(file, file_replica_idx));
            connection_to_files[file_replica_idx].push_back(file);
        }
        else
            processed_file_list_ptr->second.push_back(file);
    }

    return file;
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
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

    if (!replica_seen[number_of_current_replica])
    {
        replica_seen[number_of_current_replica] = true;
        replica_seen_cv.notify_all();
    }

    auto next_file = takeQueuedFile(number_of_current_replica);
    if (next_file)
        LOG_TRACE(
            log,
            "Assigning pre-queued file {} to replica {}",
            getSchedulingIdentifier(next_file, send_over_whole_archive),
            number_of_current_replica
        );

    return next_file;
}

ObjectInfoPtr StorageObjectStorageStableTaskDistributor::takeQueuedFile(size_t replica)
{
    auto & files = connection_to_files[replica];

    while (!files.empty())
    {
        auto next_file = files.back();
        files.pop_back();

        auto it = unprocessed_files.find(getSchedulingIdentifier(next_file, send_over_whole_archive));
        if (it == unprocessed_files.end())
            continue;

        remaining_bytes[replica] -= getTaskWeight(it->second);
        unprocessed_files.erase(it);
<<<<<<< HEAD
=======

        LOG_TRACE(
            log,
            "Assigning pre-queued file {} to replica {}",
            file_identifier,
            number_of_current_replica
        );

        ProfileEvents::increment(ProfileEvents::ObjectStorageClusterSentToMatchedReplica);
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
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
        ObjectInfoPtr object_info = iterator->next(0);

        if (!object_info)
        {
            std::lock_guard lock(mutex);
            LOG_TEST(log, "Iterator is exhausted");
            iterator_exhausted = true;
            break;
        }

        String file_identifier;
        String placement_identifier;
        if (send_over_whole_archive && object_info->isArchive())
        {
            file_identifier = getSchedulingIdentifier(object_info, send_over_whole_archive);
            placement_identifier = file_identifier;
            LOG_TEST(log, "Will send over the whole archive {} to replicas. "
                     "This will be suboptimal, consider turning on "
                     "cluster_function_process_archive_on_multiple_nodes setting", file_identifier);

            std::lock_guard lock(mutex);
            if (!scheduled_archives.insert(file_identifier).second)
                continue;
        }
        else
        {
            file_identifier = object_info->getIdentifier();
            placement_identifier = object_info->getIdentifier(/*include_file_bucket_info=*/ false);
        }

<<<<<<< HEAD
        size_t file_replica_idx = getReplicaForFile(placement_identifier);
=======
        if (iceberg_read_optimization_enabled)
        {
            auto file_meta_info = object_info->relative_path_with_metadata.getFileMetaInfo();
            if (file_meta_info.has_value())
            {
                auto file_path = send_over_whole_archive ? object_info->getPathOrPathToArchiveIfArchive() : object_info->getPath();
                object_info->relative_path_with_metadata.command.setFilePath(file_path);
                object_info->relative_path_with_metadata.command.setFileMetaInfo(file_meta_info.value());
            }
        }

        size_t file_replica_idx;

        {
            std::lock_guard lock(mutex);
            file_replica_idx = getReplicaForFile(file_identifier);
        }

>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
        if (file_replica_idx == number_of_current_replica)
        {
            LOG_TRACE(
                log, "Found file {} for replica {}",
                file_identifier, number_of_current_replica
            );

            ProfileEvents::increment(ProfileEvents::ObjectStorageClusterSentToMatchedReplica);
            return object_info;
        }
        LOG_TEST(
            log,
            "Found file {} for replica {} (number of current replica: {})",
            file_identifier,
            file_replica_idx,
            number_of_current_replica
        );

        // Queue file for its assigned replica
        {
            std::lock_guard lock(mutex);
<<<<<<< HEAD
            if (unprocessed_files.emplace(file_identifier, object_info).second)
                remaining_bytes[file_replica_idx] += getTaskWeight(object_info);
=======
            unprocessed_files.emplace(file_identifier, std::make_pair(object_info, file_replica_idx));
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
            connection_to_files[file_replica_idx].push_back(object_info);
        }
    }

    return {};
}

ObjectInfoPtr StorageObjectStorageStableTaskDistributor::getAnyUnprocessedFile(size_t number_of_current_replica, const std::atomic_bool * stop_waiting)
{
<<<<<<< HEAD
    std::unique_lock lock(mutex);
=======
    /// Limit time of node activity to keep task in queue
    Poco::Timestamp activity_limit;
    Poco::Timestamp oldest_activity;
    if (lock_object_storage_task_distribution_us > 0)
        activity_limit -= lock_object_storage_task_distribution_us;

    std::lock_guard lock(mutex);
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)

    if (!stealing_allowed_since)
    {
<<<<<<< HEAD
        /// Saturates instead of overflowing: the deadline is never earlier than requested.
        const auto now = std::chrono::steady_clock::now();
        if (wait_for_owner < std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::time_point::max() - now))
            stealing_allowed_since = now + wait_for_owner;
        else
            stealing_allowed_since = std::chrono::steady_clock::time_point::max();
=======
        auto it = unprocessed_files.begin();

        while (it != unprocessed_files.end())
        {
            auto number_of_matched_replica = it->second.second;
            auto last_activity = last_node_activity.find(number_of_matched_replica);
            if (lock_object_storage_task_distribution_us <= 0 // file deferring is turned off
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
                return next_file;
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

        /// All unprocessed files owned by alive replicas with recenlty activity
        /// Need to retry after (oldest_activity - activity_limit) microseconds
        RelativePathWithMetadata::CommandInTaskResponse response;
        response.setRetryAfterUs(oldest_activity - activity_limit);
        return std::make_shared<ObjectInfo>(response.toString());
>>>>>>> 40e33702cf4a (Merge pull request #2399 from Altinity/feature/antalya-26.8/auto-grp-pr-2141)
    }

    /// Every file is assigned to a replica by rendezvous hashing, so that the same file is read by the same replica
    /// in every query, and is read from its cache. Taking a file of another replica breaks this, so it is done only
    /// when needed. A replica that has asked for tasks keeps asking until it receives an empty task, so its files
    /// will be processed anyway. If they were given to any replica that asks, they would go to random replicas,
    /// depending on the timing of the requests, and the caches would be different in every query. That's why the
    /// files of such a replica are taken only to balance the work, when it has much more of it left than the others.
    /// If such a replica fails in the middle of the query, the result is incomplete anyway, because the files
    /// that it was reading are lost.
    ///
    /// Note that the requests are served synchronously by the threads of the initiator, so waiting here for
    /// a replica that has already asked for tasks could block the threads that serve the requests of this replica.
    ///
    /// The loop exits in one of three ways:
    /// - returns a file: of the current replica if it has any; otherwise of the replica with the most remaining bytes
    ///   among the replicas whose files can be taken:
    ///   - replicas that have received an empty task and will not ask again (their files could have been queued
    ///     by other threads that took them from the iterator before it was exhausted);
    ///   - replicas that haven't asked for tasks yet, once `wait_for_owner` has passed;
    ///   - replicas that have asked for tasks and have more than twice the average remaining bytes of the other replicas;
    /// - returns nothing when no unprocessed files are left, or when the files that are left will be processed
    ///   by their replicas.
    /// - throws when the query is cancelled or exceeds `max_execution_time`; returns nothing with
    ///   `timeout_overflow_mode = 'break'`, or when `stop_waiting` is set.
    /// Otherwise, when there are files of replicas that haven't asked for tasks yet, it waits until a new replica
    /// asks for tasks or until `wait_for_owner` passes, and then checks again.
    while (!unprocessed_files.empty())
    {
        if (auto next_file = takeQueuedFile(number_of_current_replica))
        {
            LOG_TRACE(
                log,
                "Iterator exhausted. Assigning unprocessed file {} to its replica {}",
                getSchedulingIdentifier(next_file, send_over_whole_archive),
                number_of_current_replica);

            return next_file;
        }

        const bool deadline_passed = std::chrono::steady_clock::now() >= *stealing_allowed_since;

        UInt128 total_remaining_bytes = 0;
        for (size_t bytes : remaining_bytes)
            total_remaining_bytes += bytes;

        std::optional<size_t> owner;
        bool should_wait = false;
        for (size_t replica = 0; replica < remaining_bytes.size(); ++replica)
        {
            if (!remaining_bytes[replica])
                continue;

            bool can_take = false;
            if (replica_finished[replica])
            {
                can_take = true;
            }
            else if (!replica_seen[replica])
            {
                can_take = deadline_passed;
                should_wait = should_wait || !deadline_passed;
            }
            else
            {
                /// More than twice the average of the other replicas. There are at least two replicas here,
                /// because the current replica doesn't have queued files.
                UInt128 bytes = remaining_bytes[replica];
                can_take = bytes * (remaining_bytes.size() - 1) > (total_remaining_bytes - bytes) * 2;
            }

            if (can_take && (!owner || remaining_bytes[replica] > remaining_bytes[*owner]))
                owner = replica;
        }

        if (owner)
        {
            auto next_file = takeQueuedFile(*owner);
            if (!next_file)
                throw Exception(ErrorCodes::LOGICAL_ERROR, "Replica {} has {} bytes left but no queued files", *owner, remaining_bytes[*owner]);

            LOG_TRACE(
                log,
                "Iterator exhausted. Assigning unprocessed file {} of replica {} to replica {}",
                getSchedulingIdentifier(next_file, send_over_whole_archive),
                *owner,
                number_of_current_replica);

            return next_file;
        }

        if (!should_wait)
            break;

        if ((query_status && !query_status->checkTimeLimit()) || (stop_waiting && *stop_waiting))
            break;

        replica_seen_cv.wait_until(lock, std::min(*stealing_allowed_since, std::chrono::steady_clock::now() + cancellation_check_interval));
    }

    LOG_TRACE(log, "No more tasks for replica {}", number_of_current_replica);
    replica_finished[number_of_current_replica] = true;
    return {};
}

void StorageObjectStorageStableTaskDistributor::saveLastNodeActivity(size_t number_of_current_replica)
{
    Poco::Timestamp now;
    std::lock_guard lock(mutex);
    last_node_activity[number_of_current_replica] = now;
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

    if (replica_to_files_to_be_processed.size() < 2)
        throw Exception(
            ErrorCodes::CANNOT_READ_ALL_DATA,
            "All replicas were marked as lost"
        );

    auto files = std::move(processed_file_list_ptr->second);
    replica_to_files_to_be_processed.erase(number_of_current_replica);
    for (const auto & file : files)
    {
        auto file_identifier = getSchedulingIdentifier(file, send_over_whole_archive);
        auto file_replica_idx = getReplicaForFile(file_identifier);
        unprocessed_files.emplace(file_identifier, std::make_pair(file, file_replica_idx));
        connection_to_files[file_replica_idx].push_back(file);
    }
}

}
