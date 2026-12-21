#include "config.h"
#if USE_AVRO

#include <cstddef>
#include <memory>
#include <Formats/FormatFilterInfo.h>
#include <Formats/FormatParserSharedResources.h>
#include <Processors/Formats/Impl/ParquetV3BlockInputFormat.h>
#include <Poco/JSON/Array.h>
#include <Poco/JSON/Object.h>
#include <Poco/JSON/Stringifier.h>
#include <Common/Exception.h>

#include <Core/NamesAndTypes.h>
#include <Core/Settings.h>
#include <Databases/DataLake/Common.h>
#include <Databases/DataLake/ICatalog.h>
#include <Disks/DiskObjectStorage/ObjectStorages/StoredObject.h>
#include <Formats/FormatFactory.h>
#include <IO/ReadBufferFromFileBase.h>
#include <IO/ReadBufferFromString.h>
#include <IO/ReadHelpers.h>
#include <Interpreters/Context.h>

#include <IO/CompressedReadBufferWrapper.h>
#include <IO/Progress.h>
#include <Interpreters/ExpressionActions.h>
#include <Storages/ObjectStorage/DataLakes/Common/Common.h>
#include <Storages/ObjectStorage/DataLakes/DataLakeStorageSettings.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergMetadataFilesCache.h>
#include <Storages/ObjectStorage/StorageObjectStorageSource.h>
#include <Storages/VirtualColumnUtils.h>

#include <Storages/ColumnsDescription.h>
#include <Storages/ObjectStorage/DataLakes/Common/AvroForIcebergDeserializer.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Constant.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergIterator.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergMetadata.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/ManifestFile.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/ManifestFilesPruning.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/PositionDeleteTransform.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Snapshot.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/IcebergDeletionVector.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/Utils.h>
#include <Storages/ObjectStorage/Utils.h>
#include <Storages/ObjectStorage/DataLakes/Iceberg/ExternalPathResolver.h>

#include <Storages/ObjectStorage/DataLakes/Iceberg/StatelessMetadataFileGetter.h>

#include <Common/ProfileEvents.h>
#include <Common/SharedLockGuard.h>
#include <Common/UniqueLock.h>
#include <Common/logger_useful.h>

#include <Interpreters/IcebergMetadataLog.h>
#include <base/wide_integer_to_string.h>
#include <Common/ElapsedTimeProfileEventIncrement.h>

namespace ProfileEvents
{
extern const Event IcebergIteratorInitializationMicroseconds;
extern const Event IcebergMetadataReadWaitTimeMicroseconds;
extern const Event IcebergMetadataReturnedObjectInfos;
extern const Event IcebergMinMaxNonPrunedDeleteFiles;
extern const Event IcebergMinMaxPrunedDeleteFiles;
extern const Event IcebergPartitionPrunedFiles;
extern const Event IcebergPartitionPrunedManifestFiles;
};

namespace DB
{

namespace ErrorCodes
{
extern const int LOGICAL_ERROR;
extern const int ICEBERG_SPECIFICATION_VIOLATION;
}
namespace Setting
{
extern const SettingsBool use_iceberg_partition_pruning;
extern const SettingsBool use_iceberg_manifest_list_partition_pruning;
};

using namespace Iceberg;

namespace
{

/// decode path agrees on whether pruning applies.
std::shared_ptr<const ActionsDAG> makeManifestFilterDag(const ActionsDAG * filter_dag, const ContextPtr & context)
{
    if (!filter_dag)
        return nullptr;
    if (!context)
    {
        throw DB::Exception(
            DB::ErrorCodes::LOGICAL_ERROR,
            "Context is required with non-empty filter_dag to implement "
            "partition pruning for Iceberg table");
    }
    if (!context->getSettingsRef()[Setting::use_iceberg_partition_pruning].value)
        return nullptr;
    return std::make_shared<ActionsDAG>(filter_dag->clone());
}

}

std::span<const ProcessedManifestFileEntryPtr> defineDeletesSpan(
    ProcessedManifestFileEntryPtr data_object_,
    const std::vector<ProcessedManifestFileEntryPtr> & deletes_objects,
    bool is_equality_delete,
    LoggerPtr logger)
{
    if (deletes_objects.empty())
    {
        return {};
    }
    /// Objects in deletes_objects are sorted by common_partition_specification, partition_key_value and added_sequence_number.
    /// It is done to have an invariant that position deletes objects which corresponds
    /// to the data object form a subsegment in a deletes_objects vector.
    /// We need to take all position deletes objects which has the same partition schema and value and has added_sequence_number
    /// greater than or equal to the data object added_sequence_number (https://iceberg.apache.org/spec/#scan-planning)
    /// ManifestFileEntry has comparator by default which helps to do that.
    auto beg_it = is_equality_delete ?
        std::upper_bound(deletes_objects.begin(), deletes_objects.end(), data_object_)
        : std::lower_bound(deletes_objects.begin(), deletes_objects.end(), data_object_);
    auto end_it = std::upper_bound(
        deletes_objects.begin(),
        deletes_objects.end(),
        data_object_,
        [](const ProcessedManifestFileEntryPtr & lhs, const ProcessedManifestFileEntryPtr & rhs)
        {
            return std::tie(*lhs->common_partition_specification, lhs->parsed_entry->partition_key_value)
                < std::tie(*rhs->common_partition_specification, rhs->parsed_entry->partition_key_value);
        });
    if (beg_it - deletes_objects.begin() > end_it - deletes_objects.begin())
    {
        throw DB::Exception(
            DB::ErrorCodes::LOGICAL_ERROR,
            "{} deletes objects are not sorted by common_partition_specification and partition_key_value, "
            "beginning: {}, end: {}, position_deletes_objects size: {}",
            is_equality_delete ? "Equality" : "Position",
            beg_it - deletes_objects.begin(),
            end_it - deletes_objects.begin(),
            deletes_objects.size());
    }
    if (beg_it != end_it)
    {
        auto previous_it = std::prev(end_it);
        chassert(*beg_it);
        chassert(*previous_it);
        LOG_DEBUG(
            logger,
            "Preliminary check got {} {} delete elements for data file {}, taken data file object info: {}, first taken delete object info is "
            "{}, last taken "
            "delete object info is {}",
            std::distance(beg_it, end_it),
            is_equality_delete ? "equality" : "position",
            data_object_->parsed_entry->file_path_key,
            data_object_->dumpDeletesMatchingInfo(),
            (*beg_it)->dumpDeletesMatchingInfo(),
            (*previous_it)->dumpDeletesMatchingInfo());
    }
    else
    {
        LOG_DEBUG(
            logger,
            "No {} delete elements for data file {}, taken data file object info: {}",
            is_equality_delete ? "equality" : "position",
            data_object_->parsed_entry->file_path_key,
            data_object_->dumpDeletesMatchingInfo());
    }
    return {beg_it, end_it};
}

IcebergIterator::IcebergIterator(
    ObjectStoragePtr object_storage_,
    ContextPtr local_context_,
    const ActionsDAG * filter_dag_,
    IDataLakeMetadata::FileProgressCallback callback_,
    Iceberg::TableStateSnapshotPtr table_snapshot_,
    Iceberg::IcebergDataSnapshotPtr data_snapshot_,
    PersistentTableComponents persistent_components_,
    std::shared_ptr<ExternalStorageCache> external_storages_)
    : logger(getLogger("IcebergIterator"))
    , object_storage(std::move(object_storage_))
    , local_context(local_context_)
    , table_state_snapshot(table_snapshot_)
    , data_snapshot(data_snapshot_)
    , persistent_components(persistent_components_)
    , manifest_filter_dag(makeManifestFilterDag(filter_dag_, local_context_))
    , callback(std::move(callback_))
    , table_schema_id(table_snapshot_->schema_id)
    , external_storages(external_storages_)
{
    chassert(local_context);

    if (data_snapshot && data_snapshot->name_mapping && data_snapshot->name_mapping_schema_id == table_schema_id)
        name_mapping_statistics_filter = std::make_shared<const Iceberg::NameMappingStatisticsFilter>(
            *persistent_components.schema_processor, table_schema_id, data_snapshot->name_mapping);

    /// Every manifest entry is logged when the trace is requested, so the manifests cannot be skipped then.
    const bool per_entry_trace_requested
        = getIcebergMetadataLogLevel(local_context) >= DB::IcebergMetadataLogLevel::ManifestFileEntry;
    const bool manifest_list_pruning_enabled = manifest_filter_dag && data_snapshot && table_state_snapshot
        && data_snapshot->partition_specs && !per_entry_trace_requested
        && local_context->getSettingsRef()[Setting::use_iceberg_partition_pruning]
        && local_context->getSettingsRef()[Setting::use_iceberg_manifest_list_partition_pruning];

    /// The filter sets are shared with the reader of this table, which prepares them on its own
    /// thread, so they must be ready before any manifest is pruned.
    if (data_snapshot && manifest_filter_dag)
        VirtualColumnUtils::buildOrderedSetsForDAG(*manifest_filter_dag, local_context);

    /// The key conditions of the pruner are built over the filter DAG, so they need its ordered sets
    /// to be ready.
    std::unique_ptr<Iceberg::ManifestListPruner> manifest_list_pruner;
    if (manifest_list_pruning_enabled)
        manifest_list_pruner = std::make_unique<Iceberg::ManifestListPruner>(
            *persistent_components.schema_processor,
            table_state_snapshot->schema_id,
            data_snapshot->schema_id_on_snapshot_commit,
            data_snapshot->partition_specs,
            manifest_filter_dag.get(),
            local_context);

    ManifestFileCacheKeys delete_manifest_keys;
    ManifestFileCacheKeys data_manifest_keys;
    if (data_snapshot)
    {
        for (const auto & manifest_list_entry : data_snapshot->manifest_list_entries)
        {
            if (manifest_list_entry.content_type == Iceberg::ManifestFileContentType::DELETE)
            {
                delete_manifest_keys.push_back(manifest_list_entry);
                continue;
            }
            if (manifest_list_pruner
                && manifest_list_pruner->canBePruned(manifest_list_entry.partition_spec_id, manifest_list_entry.partition_summaries))
            {
                ProfileEvents::increment(ProfileEvents::IcebergPartitionPrunedManifestFiles);
                /// The data files of a skipped manifest are skipped by partition pruning just as the ones
                /// rejected entry by entry, so they are counted the same way; without this the counter
                /// silently drops to zero exactly when pruning got better.
                ProfileEvents::increment(ProfileEvents::IcebergPartitionPrunedFiles, manifest_list_entry.live_files_count);
                continue;
            }
            data_manifest_keys.push_back(manifest_list_entry);
        }
    }

    delete_manifests_left = delete_manifest_keys.size();
    ManifestFileCacheKeys manifest_keys = std::move(delete_manifest_keys);
    manifest_keys.insert(
        manifest_keys.end(), std::make_move_iterator(data_manifest_keys.begin()), std::make_move_iterator(data_manifest_keys.end()));
    manifests = std::make_unique<Iceberg::ManifestFilesPrefetcher>(
        object_storage, persistent_components, local_context, logger, std::move(manifest_keys), external_storages);
}

void IcebergIterator::ensureDeletesReady()
{
    /// Threads arriving before the deletes are ready share the delete manifests; the last one to finish sorts.
    UniqueLock lock(deletes_mutex);
    while (!deletes_ready)
    {
        /// Stored rather than rethrown from a fresh parse, so that every `next` thread sees one error.
        if (deletes_exception)
            std::rethrow_exception(copyMutableException(deletes_exception));

        if (delete_manifests_left == 0)
        {
            if (delete_manifests_in_progress != 0)
            {
                delete_manifest_parsed.wait(lock.getUnderlyingLock());
                continue;
            }

            ProfileEventTimeIncrement<Microseconds> watch(ProfileEvents::IcebergIteratorInitializationMicroseconds);
            /// Sort objects by common_partition_specification, partition_key_value and added_sequence_number.
            /// This is needed to efficiently match delete and data manifests in defineDeletesSpan().
            LOG_DEBUG(
                logger,
                "Taken {} deletion vector files, {} parquet position delete files and {} equality delete files in iceberg iterator",
                deletion_vector_files.size(),
                parquet_position_deletes_files.size(),
                equality_deletes_files.size());
            std::sort(equality_deletes_files.begin(), equality_deletes_files.end());
            std::sort(deletion_vector_files.begin(), deletion_vector_files.end());
            std::sort(parquet_position_deletes_files.begin(), parquet_position_deletes_files.end());
            parquet_position_deletes_by_data_file = Iceberg::groupPositionDeletesByDataFile(parquet_position_deletes_files);
            deletes_ready = true;
            delete_manifest_parsed.notify_all();
            break;
        }

        Iceberg::ManifestFilesPrefetcher::FetchPtr fetch;
        try
        {
            /// Lock order: `deletes_mutex`, then `data_files_mutex`.
            std::lock_guard data_lock(data_files_mutex);
            fetch = manifests->take();
        }
        catch (...)
        {
            deletes_exception = std::current_exception();
            delete_manifest_parsed.notify_all();
            throw;
        }

        if (!fetch)
        {
            /// Every slot is held by a delete manifest another thread is parsing.
            if (delete_manifests_in_progress == 0)
            {
                deletes_exception = std::make_exception_ptr(Exception(
                    ErrorCodes::LOGICAL_ERROR, "No read-ahead slot is free while no Iceberg delete manifest is being parsed"));
                delete_manifest_parsed.notify_all();
                continue;
            }
            delete_manifest_parsed.wait(lock.getUnderlyingLock());
            continue;
        }
        chassert(fetch->key().content_type == Iceberg::ManifestFileContentType::DELETE);
        --delete_manifests_left;
        ++delete_manifests_in_progress;
        lock.unlock();

        std::vector<Iceberg::ProcessedManifestFileEntryPtr> delete_files;
        std::exception_ptr error;
        try
        {
            ProfileEventTimeIncrement<Microseconds> watch(ProfileEvents::IcebergIteratorInitializationMicroseconds);
            auto manifest_file_iterator = createManifestIterator(fetch->key(), fetch->get());
            fetch.reset();
            while (auto entry = manifest_file_iterator->next())
                delete_files.push_back(std::move(entry));
        }
        catch (...)
        {
            error = std::current_exception();
        }
        fetch.reset();

        lock.lock();
        --delete_manifests_in_progress;
        if (!error)
        {
            try
            {
                for (auto & delete_file : delete_files)
                {
                    if (delete_file->parsed_entry->equality_ids.has_value())
                        equality_deletes_files.emplace_back(std::move(delete_file));
                    else if (delete_file->parsed_entry->isDeletionVector())
                        deletion_vector_files.emplace_back(std::move(delete_file));
                    else
                        parquet_position_deletes_files.emplace_back(std::move(delete_file));
                }
            }
            catch (...)
            {
                error = std::current_exception();
            }
        }
        if (error && !deletes_exception)
            deletes_exception = error;
        delete_manifest_parsed.notify_all();
    }
}

Iceberg::ManifestIteratorPtr IcebergIterator::createManifestIterator(
    const ManifestFileCacheKey & manifest_list_entry, const Iceberg::ManifestFileCacheableInfo & manifest_file) const
{
    return Iceberg::ManifestFileIterator::create(
        manifest_file.getDeserializer(),
        manifest_list_entry.manifest_file_path,
        persistent_components.path_resolver,
        *persistent_components.schema_processor,
        manifest_list_entry.added_sequence_number,
        manifest_list_entry.added_snapshot_id,
        manifest_list_entry.first_row_id,
        local_context,
        manifest_filter_dag,
        table_state_snapshot->schema_id,
        name_mapping_statistics_filter);
}

Iceberg::ProcessedManifestFileEntryPtr IcebergIterator::nextDataFileEntry()
{
    /// The threads calling `next` share the data manifests: each one continues an idle partially read
    /// manifest, or else parses the next one, so with one thread the files come in the manifests' order.
    UniqueLock lock(data_files_mutex);
    while (true)
    {
        if (data_files_exception)
            std::rethrow_exception(copyMutableException(data_files_exception));

        Iceberg::ManifestIteratorPtr manifest;
        Iceberg::ManifestFilesPrefetcher::FetchPtr fetch;
        if (!idle_data_manifests.empty())
        {
            manifest = std::move(idle_data_manifests.back());
            idle_data_manifests.pop_back();
        }
        else
        {
            try
            {
                fetch = manifests->take();
            }
            catch (...)
            {
                data_files_exception = std::current_exception();
                data_manifest_released.notify_all();
                throw;
            }

            if (!fetch)
            {
                if (data_manifests_in_use == 0)
                    return nullptr;
                data_manifest_released.wait(lock.getUnderlyingLock());
                continue;
            }
        }

        ++data_manifests_in_use;
        lock.unlock();

        Iceberg::ProcessedManifestFileEntryPtr entry;
        std::exception_ptr error;
        try
        {
            if (fetch)
            {
                manifest = createManifestIterator(fetch->key(), fetch->get());
                fetch.reset();
            }
            entry = manifest->next();
        }
        catch (...)
        {
            error = std::current_exception();
        }
        fetch.reset();
        if (!entry)
            manifest.reset();

        lock.lock();
        --data_manifests_in_use;
        if (!error && entry)
        {
            try
            {
                idle_data_manifests.push_back(std::move(manifest));
            }
            catch (...)
            {
                error = std::current_exception();
            }
        }
        if (error && !data_files_exception)
            data_files_exception = error;
        data_manifest_released.notify_all();

        if (!error && entry)
            return entry;
    }
}

ObjectInfoPtr IcebergIterator::next(size_t)
{
    ProfileEventTimeIncrement<Microseconds> watch(ProfileEvents::IcebergMetadataReadWaitTimeMicroseconds);
    ensureDeletesReady();
    if (auto manifest_file_entry = nextDataFileEntry())
    {
        const auto & raw_metadata_path = manifest_file_entry->parsed_entry->file_path_key.serialize();
        auto [storage_to_use, resolved_key] = resolveObjectStorageForPath(
            persistent_components.table_location, raw_metadata_path,
            object_storage, *external_storages, local_context,
            persistent_components.path_resolver);

        IcebergDataObjectInfoPtr object_info = std::make_shared<IcebergDataObjectInfo>(
            manifest_file_entry,
            raw_metadata_path,
            table_state_snapshot->schema_id,
            Iceberg::getIdentityPartitionColumnValues(*manifest_file_entry, *persistent_components.schema_processor),
            storage_to_use,
            resolved_key);

        object_info->info.requires_external_storage = (storage_to_use != object_storage);
        /// A data file is listed only from a snapshot.
        chassert(data_snapshot);
        /// A read of an older schema (time travel) resolves the columns of a file without field ids by their names in the
        /// schema the file was written with, then evolves them by field ids like any other file.
        object_info->name_mapping
            = data_snapshot->name_mapping_schema_id == table_schema_id ? data_snapshot->name_mapping : nullptr;

        const auto & data_file_path = object_info->info.data_object_file_path_key;
        bool has_deletion_vector = false;

        for (const auto & deletion_vector :
             defineDeletesSpan(manifest_file_entry, deletion_vector_files, /* is_equality_delete */ false, logger))
        {
            const auto & referenced_data_file = deletion_vector->parsed_entry->lower_reference_data_file_path;
            if (!referenced_data_file.has_value() || referenced_data_file.value() != data_file_path)
                continue;

            if (has_deletion_vector)
            {
                throw Exception(
                    ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION,
                    "Multiple deletion vectors match data file '{}'",
                    data_file_path);
            }

            Iceberg::requireParquetDataFileForRowDeletes(object_info->info.file_format, "Deletion vectors");

            if (!object_info->info.record_count.has_value())
            {
                throw Exception(
                    ErrorCodes::ICEBERG_SPECIFICATION_VIOLATION,
                    "Data file '{}' is missing record_count required to validate deletion vector positions",
                    data_file_path);
            }

            const auto & parsed_entry = deletion_vector->parsed_entry;

            /// For icebergCluster, next() runs on the initiator's task-distribution path: DV
            /// I/O / CRC / roaring materialization happen here, then excluded_rows is sent on
            /// the wire per task. Workers apply the bitmap and do not re-read the deletion-vector
            /// object (Puffin or Delta `.bin`).
            auto [deletion_vector_storage, deletion_vector_key] = resolveObjectStorageForPath(
                persistent_components.table_location, parsed_entry->file_path_key.serialize(),
                object_storage, *external_storages, local_context,
                persistent_components.path_resolver);

            auto excluded_rows = Iceberg::loadDeletionVector(
                deletion_vector_storage,
                deletion_vector_key,
                parsed_entry->content_offset.value(),
                parsed_entry->content_size_in_bytes.value(),
                data_file_path,
                referenced_data_file,
                parsed_entry->record_count,
                *object_info->info.record_count,
                local_context,
                logger);

            object_info->data_lake_metadata.emplace();
            if (excluded_rows)
                object_info->data_lake_metadata->excluded_rows = std::move(excluded_rows);
            has_deletion_vector = true;
            LOG_DEBUG(
                logger,
                "Attached deletion vector from file `{}` to data file `{}`",
                parsed_entry->file_path_key,
                data_file_path);
        }

        if (!has_deletion_vector)
        {
            const size_t suitable_position_deletes
                = defineDeletesSpan(manifest_file_entry, parquet_position_deletes_files, /* is_equality_delete */ false, logger).size();
            size_t applied_position_deletes = 0;
            auto apply_position_delete = [&](const Iceberg::ProcessedManifestFileEntryPtr & position_delete)
            {
                const auto & lower = position_delete->parsed_entry->lower_reference_data_file_path;
                const auto & upper = position_delete->parsed_entry->upper_reference_data_file_path;
                LOG_TEST(
                    logger,
                    "Processing position delete file `{}` for data file `{}` with reference data file bounds: "
                    "(lower bound: `{}`, upper bound: `{}`)",
                    position_delete->parsed_entry->file_path_key,
                    data_file_path,
                    lower.has_value() ? lower->serialize() : "[no lower bound]",
                    upper.has_value() ? upper->serialize() : "[no upper bound]");
                object_info->addPositionDeleteObject(position_delete, position_delete->parsed_entry->file_path_key.serialize());
                ++applied_position_deletes;
            };
            if (suitable_position_deletes != 0)
            {
                /// Both bounds are this data file path, so no bounds check is needed.
                if (auto it = parquet_position_deletes_by_data_file.single_data_file.find(data_file_path);
                    it != parquet_position_deletes_by_data_file.single_data_file.end())
                {
                    for (const auto & position_delete :
                         defineDeletesSpan(manifest_file_entry, it->second, /* is_equality_delete */ false, logger))
                        apply_position_delete(position_delete);
                }
                for (const auto & position_delete :
                     defineDeletesSpan(manifest_file_entry, parquet_position_deletes_by_data_file.other, /* is_equality_delete */ false, logger))
                {
                    const auto & lower = position_delete->parsed_entry->lower_reference_data_file_path;
                    const auto & upper = position_delete->parsed_entry->upper_reference_data_file_path;
                    bool can_contain_data_file_deletes
                        = (!lower.has_value() || *lower <= data_file_path)
                        && (!upper.has_value() || *upper >= data_file_path);
                    /// Skip position deletes that do not match the data file path.
                    if (!can_contain_data_file_deletes)
                    {
                        LOG_TEST(
                            logger,
                            "Skipping position delete file `{}` for data file `{}` because position delete has out of bounds reference data file "
                            "bounds: "
                            "(lower bound: `{}`, upper bound: `{}`)",
                            position_delete->parsed_entry->file_path_key,
                            data_file_path,
                            lower.has_value() ? lower->serialize() : "[no lower bound]",
                            upper.has_value() ? upper->serialize() : "[no upper bound]");
                        continue;
                    }
                    apply_position_delete(position_delete);
                }
                /// Includes the delete files of other data files, which the lookup never visits.
                ProfileEvents::increment(ProfileEvents::IcebergMinMaxPrunedDeleteFiles, suitable_position_deletes - applied_position_deletes);
                ProfileEvents::increment(ProfileEvents::IcebergMinMaxNonPrunedDeleteFiles, applied_position_deletes);
            }
        }

        if (!object_info->info.position_deletes_objects.empty())
        {
            LOG_DEBUG(
                logger,
                "Finally got {} position delete elements for data file {}",
                object_info->info.position_deletes_objects.size(),
                object_info->info.data_object_file_path_key);
        }

        for (const auto & equality_delete :
             defineDeletesSpan(manifest_file_entry, equality_deletes_files, /* is_equality_delete */ true, logger))
        {
            object_info->addEqualityDeleteObject(
                equality_delete, equality_delete->parsed_entry->file_path_key.serialize());
        }

        if (!object_info->info.equality_deletes_objects.empty())
        {
            LOG_DEBUG(
                logger,
                "Finally got {} equality delete elements for data file {}",
                object_info->info.equality_deletes_objects.size(),
                object_info->info.data_object_file_path_key);
        }

        /// A Parquet file of a table with a name mapping is read with the current schema (`IcebergMetadata::getReadSchemaId`).
        /// Its statistics are keyed by the field ids of the schema it was written with. When the name mapping gives a name
        /// of that schema to another field (a column dropped and added again), they do not tell which columns of the current
        /// schema a file without field ids has, so the read optimization must not take a column without statistics for
        /// absent and read it as NULL.
        const bool statistics_describe_current_columns = manifest_file_entry->resolved_schema_id == table_schema_id
            || Poco::toLower(manifest_file_entry->parsed_entry->file_format) != "parquet" || !name_mapping_statistics_filter
            || name_mapping_statistics_filter->getUnreliableFields(manifest_file_entry->resolved_schema_id)->empty();
        if (statistics_describe_current_columns)
            object_info->relative_path_with_metadata.setFileMetaInfo(std::make_shared<DataFileMetaInfo>(
                                        *persistent_components.schema_processor,
                                        table_schema_id, /// current schema id to use current column names
                                        manifest_file_entry->resolved_schema_id, /// file's schema id to interpret value_bounds bytes
                                        manifest_file_entry->parsed_entry->columns_infos,
                                        manifest_file_entry->parsed_entry->value_bounds,
                                        data_file_path.serialize()));

        /// Only distributed tasks need compatibility checks, which parse every delete-file URI.
        if (tasks_go_to_other_replicas && !object_info->info.requires_external_storage)
        {
            auto needs_absolute_path_protocol = [&](const String & file_path)
            {
                return requiresAbsolutePathForCluster(
                    persistent_components.table_location, file_path, object_storage, *external_storages, local_context,
                    persistent_components.path_resolver);
            };
            auto any_needs_protocol = [&](const auto & delete_objects)
            {
                for (const auto & del : delete_objects)
                    if (needs_absolute_path_protocol(del.file_path))
                        return true;
                return false;
            };

            /// Data paths already travel as resolved keys at every protocol version; only delete paths need this check.
            object_info->info.requires_external_storage =
                any_needs_protocol(object_info->info.position_deletes_objects)
                || any_needs_protocol(object_info->info.equality_deletes_objects);
        }

        ProfileEvents::increment(ProfileEvents::IcebergMetadataReturnedObjectInfos);

        if (callback)
            callback(FileProgress(0, size_t(manifest_file_entry->parsed_entry->file_size_in_bytes)));

        return object_info;
    }

    return nullptr;
}

size_t IcebergIterator::estimatedKeysCount()
{
    return std::numeric_limits<size_t>::max();
}

IcebergIterator::~IcebergIterator() = default;
}

#endif
