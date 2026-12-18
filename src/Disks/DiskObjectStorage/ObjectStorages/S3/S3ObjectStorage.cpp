#include <Disks/DiskObjectStorage/ObjectStorages/S3/S3ObjectStorage.h>
#include <Common/CurrentThread.h>
#include <Common/setThreadName.h>
#include <Common/VectorWithMemoryTracking.h>
#include <Common/ObjectStorageKey.h>

#if USE_AWS_S3

#include <IO/S3Common.h>
#include <Disks/DiskObjectStorage/ObjectStorages/ObjectStorageIteratorAsync.h>

#include <Common/ProxyConfigurationResolverProvider.h>
#include <Disks/IO/ReadBufferFromRemoteFSGather.h>
#include <Disks/IO/AsynchronousBoundedReadBuffer.h>
#include <Disks/IO/ThreadPoolRemoteFSReader.h>
#include <Disks/IO/getThreadPoolReader.h>
#include <IO/WriteBufferFromS3.h>
#include <IO/ReadBufferFromS3.h>
#include <IO/S3/getObjectInfo.h>
#include <IO/S3/Client.h>
#include <IO/S3/Requests.h>
#include <IO/S3/copyS3File.h>
#include <IO/S3/deleteFileFromS3.h>
#include <Interpreters/Context.h>
#include <Common/quoteString.h>
#include <Common/threadPoolCallbackRunner.h>
#include <Core/Settings.h>
#include <Common/BlobStorageLogWriter.h>
#include <IO/WriteBufferFromString.h>
#include <IO/copyData.h>

#include <Disks/DiskObjectStorage/ObjectStorages/S3/diskSettings.h>
#include <Disks/DiskObjectStorage/ObjectStorages/S3/measureDeleteRequest.h>

#include <Common/FailPoint.h>
#include <Common/ProfileEvents.h>
#include <Common/StringUtils.h>
#include <Common/logger_useful.h>
#include <Common/MultiVersion.h>
#include <Common/Macros.h>

#include <Common/ElapsedTimeProfileEventIncrement.h>

#include <algorithm>

#include <aws/core/client/CoreErrors.h>
#include <aws/s3/model/Tag.h>
#include <aws/s3/model/Tagging.h>

#include <base/defines.h>
#include <string_view>
#include <unordered_map>

namespace ProfileEvents
{
    extern const Event S3ListObjects;
    extern const Event S3ListObjectsMicroseconds;
    extern const Event DiskS3DeleteObjects;
    extern const Event DiskS3ConditionalDeleteObjects;
    extern const Event DiskS3ListObjects;
}

namespace CurrentMetrics
{
    extern const Metric ObjectStorageS3Threads;
    extern const Metric ObjectStorageS3ThreadsActive;
    extern const Metric ObjectStorageS3ThreadsScheduled;
}

namespace DB::FailPoints
{
    extern const char object_storage_force_refresh_callback_success[];
}


namespace DB
{
namespace Setting
{
    extern const SettingsBool s3_validate_request_settings;
}

namespace S3RequestSetting
{
    extern const S3RequestSettingsBool allow_native_copy;
    extern const S3RequestSettingsBool check_objects_after_upload;
    extern const S3RequestSettingsUInt64 list_object_keys_size;
    extern const S3RequestSettingsUInt64 objects_chunk_size_to_delete;
    extern const S3RequestSettingsUInt64 max_single_part_upload_size;
    extern const S3RequestSettingsUInt64 min_upload_part_size;
    extern const S3RequestSettingsUInt64 max_unexpected_write_error_retries;
    extern const S3RequestSettingsUInt64 max_single_operation_copy_size;
    extern const S3RequestSettingsUInt64 max_single_read_retries;
}


namespace S3AuthSetting
{
    extern const S3AuthSettingsString http_client;
    extern const S3AuthSettingsUInt64 gcs_max_conditional_put_bytes;
}


namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int CANNOT_READ_ALL_DATA;
    extern const int CORRUPTED_DATA;
    extern const int CAS_DELETE_MARKER;
    extern const int LOGICAL_ERROR;
    extern const int NOT_IMPLEMENTED;
    extern const int S3_ERROR;
}

namespace
{

/// `WriteBufferFromS3` and `copyS3File` reissue the identical request on `NO_SUCH_KEY` in their own
/// loops above the client, so neither a client retry profile nor single-attempt creation bounds them.
void applyWriteErrorRetryOverride(S3::S3RequestSettings & request_settings, const WriteSettings & write_settings)
{
    if (write_settings.object_storage_single_attempt_object_creation)
        request_settings[S3RequestSetting::max_unexpected_write_error_retries] = 1;
    else if (write_settings.s3_max_unexpected_write_error_retries_override)
        request_settings[S3RequestSetting::max_unexpected_write_error_retries]
            = write_settings.s3_max_unexpected_write_error_retries_override;
}

void requireNativeOnlyForSingleAttemptCreation(const WriteSettings & write_settings)
{
    if (write_settings.object_storage_single_attempt_object_creation
        && write_settings.object_storage_copy_mode != ObjectStorageCopyMode::NativeOnly)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "A copy with single-attempt object creation requires NativeOnly copy mode: the read-write "
            "fallback would write through the retrying client");
}

template <typename Result, typename Error>
void throwIfError(const Aws::Utils::Outcome<Result, Error> & response)
{
    if (!response.IsSuccess())
    {
        const auto & err = response.GetError();
        throw S3Exception(
            fmt::format("{} (Code: {}, S3 exception: '{}')",
                        err.GetMessage(), static_cast<size_t>(err.GetErrorType()), err.GetExceptionName()),
            err.GetErrorType());
    }
}

template <typename Result, typename Error, typename... Args>
void throwIfError(const Aws::Utils::Outcome<Result, Error> & response, fmt::format_string<Args...> context_fmt, Args &&... args)
{
    if (!response.IsSuccess())
    {
        const auto & err = response.GetError();
        throw S3Exception(
            fmt::format("{} (Code: {}, S3 exception: '{}'), {}",
                        err.GetMessage(), static_cast<size_t>(err.GetErrorType()), err.GetExceptionName(),
                        fmt::format(context_fmt, std::forward<Args>(args)...)),
            err.GetErrorType());
    }
}

template <typename Result, typename Error>
void logIfError(const Aws::Utils::Outcome<Result, Error> & response, std::function<String()> && msg)
{
    try
    {
        throwIfError(response);
    }
    catch (...)
    {
        tryLogCurrentException(__PRETTY_FUNCTION__, msg());
    }
}

/// Classifies a per-key error `Code` string from a `DeleteObjects` response body (data the SDK never
/// builds an `Aws::S3::S3Error` for, since the response as a whole was a success) the same way the SDK's
/// own `S3ErrorMarshaller::Marshall` classifies a whole-response error: `Aws::S3::S3ErrorMapper` first
/// (the S3-specific extension names -- `NoSuchKey`, `NoSuchBucket`, ...), falling back to
/// `Aws::Client::CoreErrorsMapper` for a name shared across every AWS service (`AccessDenied`,
/// `InternalError`, ...), which `S3ErrorMapper` alone does not recognize and would otherwise leave
/// classified as `UNKNOWN`. The two mappers' shared codes carry identical numeric values by construction
/// (see the "// From Core//" section of `Aws::S3::S3Errors`), so reinterpreting a `CoreErrors` result as
/// `S3Errors` is exactly what the SDK's own marshaller does.
Aws::S3::S3Errors classifyDeleteObjectsErrorCode(const String & code)
{
    if (const auto s3_specific = Aws::S3::S3ErrorMapper::GetErrorForName(code.c_str()).GetErrorType();
        s3_specific != Aws::Client::CoreErrors::UNKNOWN)
        return static_cast<Aws::S3::S3Errors>(s3_specific);
    return static_cast<Aws::S3::S3Errors>(Aws::Client::CoreErrorsMapper::GetErrorForName(code.c_str()).GetErrorType());
}

}

namespace
{

class S3IteratorAsync final : public IObjectStorageIteratorAsync
{
public:
    S3IteratorAsync(
        const std::string & bucket_,
        const std::string & path_prefix,
        std::shared_ptr<const S3::Client> client_,
        size_t max_list_size,
        bool with_tags_,
        const std::optional<std::string> & start_after_,
        size_t attempt_seed_ = 0,
        bool prefetch_next_batch_ = true)
        : IObjectStorageIteratorAsync(
            CurrentMetrics::ObjectStorageS3Threads,
            CurrentMetrics::ObjectStorageS3ThreadsActive,
            CurrentMetrics::ObjectStorageS3ThreadsScheduled,
            ThreadName::S3_LIST_POOL)
        , client(client_)
        , request(std::make_unique<S3::ListObjectsV2Request>())
        , with_tags(with_tags_)
        , start_after_set(start_after_.has_value() && !start_after_->empty())
        , description(fmt::format("Bucket: {}, Prefix: {}", bucket_, path_prefix))
        , attempt_seed(attempt_seed_)
    {
        prefetch_next_batch = prefetch_next_batch_;
        request->SetBucket(bucket_);
        request->SetPrefix(path_prefix);
        request->SetMaxKeys(static_cast<int>(max_list_size));
        if (start_after_set)
            request->SetStartAfter(*start_after_);
        if (attempt_seed != 0)
            S3::setClickHouseAttemptNumber(*request, attempt_seed);
    }

    ~S3IteratorAsync() override
    {
        /// Deactivate background threads before resetting the request to avoid data race.
        deactivate();
        request.reset();
        client.reset();
    }

private:
    /// Not read off `request`: the listing worker mutates and sometimes replaces it while this runs.
    std::string describeListing() const override { return description; }

    bool getBatchAndCheckNext(RelativePathsWithMetadata & batch) override
    {
        ProfileEvents::increment(ProfileEvents::S3ListObjects);
        ProfileEvents::increment(ProfileEvents::DiskS3ListObjects);

        Aws::S3::Model::ListObjectsV2Outcome outcome;

        {
            ProfileEventTimeIncrement<Microseconds> watch(ProfileEvents::S3ListObjectsMicroseconds);
            outcome = client->ListObjectsV2(*request);
        }

        /// Outcome failure will be handled on the caller side.
        if (outcome.IsSuccess())
        {
            const auto next_continuation_token = outcome.GetResult().GetNextContinuationToken();
            if (start_after_set)
            {
                /// StartAfter should only be sent on the first request. AWS SDK doesn't provide
                /// a way to clear "has been set" flag, so we rebuild request for pagination.
                auto paginated_request = std::make_unique<S3::ListObjectsV2Request>();
                paginated_request->SetBucket(request->GetBucket());
                paginated_request->SetPrefix(request->GetPrefix());
                paginated_request->SetMaxKeys(request->GetMaxKeys());
                paginated_request->SetContinuationToken(next_continuation_token);
                if (attempt_seed != 0)
                    S3::setClickHouseAttemptNumber(*paginated_request, attempt_seed);
                request = std::move(paginated_request);
                start_after_set = false;
            }
            else
            {
                request->SetContinuationToken(next_continuation_token);
            }

            auto objects = outcome.GetResult().GetContents();
            for (const auto & object : objects)
            {
                ObjectMetadata metadata{
                    .size_bytes = static_cast<uint64_t>(object.GetSize()),
                    .last_modified = Poco::Timestamp::fromEpochTime(object.GetLastModified().Seconds()),
                    .etag = object.GetETag(),
                    .tags = {},
                    .attributes = {},
                };
                if (with_tags)
                    metadata.tags = S3::getObjectTags(*client, request->GetBucket(), object.GetKey());
                batch.emplace_back(std::make_shared<RelativePathWithMetadata>(object.GetKey(), std::move(metadata)));
            }

            /// It returns false when all objects were returned
            return outcome.GetResult().GetIsTruncated();
        }

        throw S3Exception(outcome.GetError().GetErrorType(),
                          "Could not list objects in bucket {} with prefix {}, S3 exception: {}, message: {}",
                          quoteString(request->GetBucket()), quoteString(request->GetPrefix()),
                          backQuote(outcome.GetError().GetExceptionName()), quoteString(outcome.GetError().GetMessage()));
    }

    std::shared_ptr<const S3::Client> client;
    std::unique_ptr<S3::ListObjectsV2Request> request;
    const bool with_tags;
    bool start_after_set;
    const std::string description;
    const size_t attempt_seed;
};

}

template <typename Fn>
auto S3ObjectStorage::refreshAndRetryOnExpiredCredentials(Fn && fn) const
{
    try
    {
        return fn();
    }
    catch (const S3Exception & e)
    {
        if (!e.isAccessTokenExpiredError() || !credentials_refresh_callback)
            throw;
        auto new_client = credentials_refresh_callback();
        if (!new_client)
            throw;
        client.set(std::move(new_client));
        return fn();
    }
}

bool S3ObjectStorage::exists(const StoredObject & object) const
{
    auto settings_ptr = s3_settings.get();
    return S3::objectExists(*client.get(), uri.bucket, object.remote_path, {});
}

std::unique_ptr<ReadBufferFromFileBase> S3ObjectStorage::readObject( /// NOLINT
    const StoredObject & object,
    const ReadSettings & read_settings,
    std::optional<size_t>,
    bool use_external_buffer,
    bool restrict_seek) const
{
    auto settings_ptr = s3_settings.get();

    /// A query can override request settings (from its SETTINGS clause or profile). Apply them to a
    /// local copy so they affect only this read and don't stick around for later queries, same as writeObject.
    S3::S3RequestSettings request_settings = settings_ptr->request_settings;
    if (auto query_context = CurrentThread::tryGetQueryContext();
        query_context && !query_context->isBackgroundContext())
    {
        const auto & settings = query_context->getSettingsRef();
        request_settings.updateFromSettings(settings, /* if_changed */ true, settings[Setting::s3_validate_request_settings]);
    }

    BlobStorageLogWriterPtr blob_storage_log;
    if (read_settings.remote_fs_settings.enable_blob_storage_log)
    {
        blob_storage_log = BlobStorageLogWriter::create(disk_name);
        if (blob_storage_log)
            blob_storage_log->local_path = object.local_path;
    }

    const bool single_attempt = read_settings.object_storage_retry_profile == ObjectStorageRetryProfile::SingleAttempt;
    S3CredentialsRefreshCallback refresh_callback = credentials_refresh_callback;
    if (single_attempt)
    {
        request_settings[S3RequestSetting::max_single_read_retries] = 1;
        if (credentials_refresh_callback)
        {
            /// Captures the client SLOT and a copy of the caller's refresh callback, never this
            /// storage's `this`: the buffer this returns can outlive the storage, and a credential
            /// expiry firing afterwards would otherwise install a fresh client into a destroyed
            /// object. The copied callback can itself capture a shorter-lived object --
            /// `StorageS3Configuration::createObjectStorage`'s refresher captures the configuration
            /// it was built from -- so the caller must keep that object alive as long as the buffer.
            refresh_callback = [slot = client_slot, refresh = credentials_refresh_callback]()
                -> std::unique_ptr<const S3::Client>
            {
                auto new_client = refresh();
                if (new_client)
                    slot->set(std::move(new_client));
                /// The buffer will not reissue this read, so it has no use for a client; refreshing
                /// the disk's is what lets the caller's next request sign with the new credentials.
                return nullptr;
            };
        }
    }

    return std::make_unique<ReadBufferFromS3>(
        clientForRetryProfile(ObjectStorageControlRequest{
            .profile = read_settings.object_storage_retry_profile,
            .attempt_timeout_ms = read_settings.object_storage_attempt_timeout_ms,
            .connect_timeout_cap_ms = read_settings.object_storage_connect_timeout_cap_ms}),
        uri.bucket,
        object.remote_path,
        uri.version_id,
        request_settings,
        patchSettings(read_settings),
        use_external_buffer,
        /* offset */0,
        /* read_until_position */0,
        restrict_seek,
        /// `bytes_size` may be `StoredObject::UnknownSize` for an object whose size is not known
        /// (for example an HTTP source that omits `Content-Length`). It is a sentinel, not a real
        /// size, so it must map to `std::nullopt` (read to EOF) just like the legacy `0` value —
        /// otherwise `ReadBufferFromS3` treats it as a real size and issues ranged reads forever.
        (object.bytes_size && object.bytes_size != StoredObject::UnknownSize) ? std::optional<size_t>(object.bytes_size) : std::nullopt,
        refresh_callback,
        std::move(blob_storage_log),
        object.etag);
}

SmallObjectDataWithMetadata S3ObjectStorage::readSmallObjectAndGetObjectMetadata( /// NOLINT
    const StoredObject & object,
    const ReadSettings & read_settings,
    size_t max_size_bytes,
    std::optional<size_t> read_hint) const
{
    auto buffer = readObject(object, read_settings, read_hint);
    SmallObjectDataWithMetadata result;
    WriteBufferFromString out(result.data);
    copyDataMaxBytes(*buffer, out, max_size_bytes);
    out.finalize();

    auto * s3_buffer = dynamic_cast<ReadBufferFromS3 *>(buffer.get());
    if (s3_buffer->responseIdentityChanged())
        throw Exception(
            ErrorCodes::CANNOT_READ_ALL_DATA,
            "Object '{}' response identity changed between reissued GET requests; "
            "the bytes read are not from one incarnation",
            object.remote_path);

    result.metadata = s3_buffer->getObjectMetadataFromTheLastRequest();
    return result;
}

std::unique_ptr<WriteBufferFromFileBase> S3ObjectStorage::writeObject( /// NOLINT
    const StoredObject & object,
    WriteMode mode, // S3 doesn't support append, only rewrite
    std::optional<ObjectAttributes> attributes,
    size_t buf_size,
    const WriteSettings & write_settings)
{
    WriteSettings disk_write_settings = IObjectStorage::patchSettings(write_settings);

    if (mode != WriteMode::Rewrite)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "S3 doesn't support append to files");

    S3::S3RequestSettings request_settings = s3_settings.get()->request_settings;
    /// NOTE: For background operations settings are not propagated from session or query. They are taken from
    /// default user's .xml config. It's obscure and unclear behavior. For them it's always better
    /// to rely on settings from disk.
    if (auto query_context = CurrentThread::tryGetQueryContext();
        query_context && !query_context->isBackgroundContext())
    {
        const auto & settings = query_context->getSettingsRef();
        request_settings.updateFromSettings(settings, /* if_changed */ true, settings[Setting::s3_validate_request_settings]);
    }

    if (write_settings.s3_check_objects_after_upload_override)
        request_settings[S3RequestSetting::check_objects_after_upload] = *write_settings.s3_check_objects_after_upload_override;

    if (write_settings.s3_force_single_part_upload)
    {
        /// A conditional write on a generation-token store must stay in ONE buffered part, so the
        /// single-PUT path remains available up to the configured ceiling.
        const UInt64 cap = s3_settings.get()->auth_settings[S3AuthSetting::gcs_max_conditional_put_bytes];
        request_settings[S3RequestSetting::max_single_part_upload_size] = cap;
        request_settings[S3RequestSetting::min_upload_part_size] = cap;
    }

    applyWriteErrorRetryOverride(request_settings, write_settings);

    ThreadPoolCallbackRunnerUnsafe<void> scheduler;
    if (write_settings.s3_allow_parallel_part_upload)
        scheduler = threadPoolCallbackRunnerUnsafe<void>(getThreadPoolWriter(), ThreadName::REMOTE_FS_WRITE_THREAD_POOL);

    auto blob_storage_log = BlobStorageLogWriter::create(disk_name);
    if (blob_storage_log)
        blob_storage_log->local_path = object.local_path;

    /// The SingleAttempt profile (e.g. CAS conditional writes, RFC cas-s3-timeout-retry-control) rides
    /// on WriteSettings instead of changing this disk's shared client — every other write keeps using
    /// client.get() and its normal retry policy unchanged.
    auto used_client = clientForRetryProfile(ObjectStorageControlRequest{
        .profile = write_settings.object_storage_retry_profile,
        .attempt_timeout_ms = write_settings.object_storage_attempt_timeout_ms,
        .connect_timeout_cap_ms = write_settings.object_storage_connect_timeout_cap_ms});

    return std::make_unique<WriteBufferFromS3>(
        used_client,
        uri.bucket,
        object.remote_path,
        write_settings.use_adaptive_write_buffer ? write_settings.adaptive_write_buffer_initial_size : buf_size,
        request_settings,
        std::move(blob_storage_log),
        attributes,
        std::move(scheduler),
        disk_write_settings,
        objectCreationClient(write_settings));
}


ObjectStorageIteratorPtr S3ObjectStorage::iterate(
    const std::string & path_prefix,
    size_t max_keys,
    bool with_tags,
    const std::optional<std::string> & start_after) const
{
    return iterate(path_prefix, max_keys, with_tags, start_after, ObjectStorageControlRequest{});
}

ObjectStorageIteratorPtr S3ObjectStorage::iterate(
    const std::string & path_prefix,
    size_t max_keys,
    bool with_tags,
    const std::optional<std::string> & start_after,
    const ObjectStorageControlRequest & request) const
{
    auto settings_ptr = s3_settings.get();
    if (!max_keys)
        max_keys = settings_ptr->request_settings[S3RequestSetting::list_object_keys_size];
    return std::make_shared<S3IteratorAsync>(
        uri.bucket, path_prefix, clientForRetryProfile(request), max_keys, with_tags, start_after, request.attempt_number,
        request.prefetch_next_page);
}

void S3ObjectStorage::listObjects(const std::string & path, RelativePathsWithMetadata & children, size_t max_keys) const
{
    auto settings_ptr = s3_settings.get();

    S3::ListObjectsV2Request request;
    request.SetBucket(uri.bucket);
    request.SetPrefix(path);
    if (max_keys)
        request.SetMaxKeys(static_cast<int>(max_keys));
    else
        request.SetMaxKeys(static_cast<int>(settings_ptr->request_settings[S3RequestSetting::list_object_keys_size]));

    Aws::S3::Model::ListObjectsV2Outcome outcome;
    do
    {
        ProfileEvents::increment(ProfileEvents::S3ListObjects);
        ProfileEvents::increment(ProfileEvents::DiskS3ListObjects);

        {
            ProfileEventTimeIncrement<Microseconds> watch(ProfileEvents::S3ListObjectsMicroseconds);
            outcome = client.get()->ListObjectsV2(request);
        }

        throwIfError(outcome, "while listing objects in bucket '{}' with prefix '{}' on disk '{}'", uri.bucket, path, disk_name);

        auto result = outcome.GetResult();
        auto objects = result.GetContents();

        /// A page can carry no objects while objects still remain: the scan may stop early
        /// inside a partition and report `IsTruncated` together with a continuation token.
        /// `IsTruncated` is the only thing that ends the listing - stopping on an empty page
        /// would silently drop every object after it.
        for (const auto & object : objects)
            children.emplace_back(std::make_shared<RelativePathWithMetadata>(
                object.GetKey(),
                ObjectMetadata{
                    .size_bytes = static_cast<uint64_t>(object.GetSize()),
                    .last_modified = Poco::Timestamp::fromEpochTime(object.GetLastModified().Seconds()),
                    .etag = object.GetETag(),
                    .tags = {},
                    .attributes = {},
                }));

        if (objects.empty() && outcome.GetResult().GetIsTruncated())
            LOG_INFO(
                LogFrequencyLimiter(log, 30),
                "Listing returned an empty page while reporting more to come. Bucket: {}, Prefix: {}, Disk: {}",
                uri.bucket, path, disk_name);

        if (max_keys)
        {
            ssize_t keys_left = static_cast<ssize_t>(max_keys) - children.size();
            if (keys_left <= 0)
                break;
            request.SetMaxKeys(static_cast<int>(keys_left));
        }

        request.SetContinuationToken(outcome.GetResult().GetNextContinuationToken());
    } while (outcome.GetResult().GetIsTruncated());
}

void S3ObjectStorage::removeObjectImpl(const StoredObject & object, bool if_exists)
{
    auto blob_storage_log = BlobStorageLogWriter::create(disk_name);

    deleteFileFromS3(client.get(), uri.bucket, object.remote_path, if_exists,
                      blob_storage_log, object.local_path, object.bytes_size,
                      ProfileEvents::DiskS3DeleteObjects);
}

void S3ObjectStorage::removeObjectsImpl(const StoredObjects & objects, bool if_exists)
{
    if (objects.empty())
        return;

    Strings keys = collectRemotePaths(objects);

    auto blob_storage_log = BlobStorageLogWriter::create(disk_name);
    Strings local_paths_for_blob_storage_log;
    VectorWithMemoryTracking<size_t> file_sizes_for_blob_storage_log;
    if (blob_storage_log)
    {
        local_paths_for_blob_storage_log.reserve(objects.size());
        file_sizes_for_blob_storage_log.reserve(objects.size());
        for (const auto & object : objects)
        {
            local_paths_for_blob_storage_log.push_back(object.local_path);
            file_sizes_for_blob_storage_log.push_back(object.bytes_size);
        }
    }

    auto settings_ptr = s3_settings.get();

    deleteFilesFromS3(client.get(), uri.bucket, keys, if_exists,
                      s3_capabilities, settings_ptr->request_settings[S3RequestSetting::objects_chunk_size_to_delete],
                      blob_storage_log, local_paths_for_blob_storage_log, file_sizes_for_blob_storage_log,
                      ProfileEvents::DiskS3DeleteObjects);
}

void S3ObjectStorage::removeObjectIfExists(const StoredObject & object)
{
    removeObjectImpl(object, true);
}

void S3ObjectStorage::removeObjectsIfExist(const StoredObjects & objects)
{
    removeObjectsImpl(objects, true);
}

ConditionalRemoveResult S3ObjectStorage::removeObjectIfTokenMatches(const StoredObject & object, const std::string & etag)
{
    return removeObjectIfTokenMatchesImpl(object, etag, client.get(), /*attempt_seed=*/0);
}

ConditionalRemoveResult S3ObjectStorage::removeObjectIfTokenMatches(
    const StoredObject & object, const std::string & etag, const ObjectStorageControlRequest & request)
{
    const auto remove = [&] { return removeObjectIfTokenMatchesImpl(object, etag, clientForRetryProfile(request), request.attempt_number); };
    return request.profile == ObjectStorageRetryProfile::SingleAttempt ? remove() : refreshAndRetryOnExpiredCredentials(remove);
}

namespace
{

struct ConditionalDeleteBatch
{
    std::vector<ConditionalRemoveObject> objects;
    const std::string_view bucket;
    BlobStorageLogWriterPtr log;

    void logObject(const StoredObject & object, UInt64 elapsed_per_key, Int32 code, const String & message) const
    {
        if (log)
            log->addEvent(BlobStorageLogElement::EventType::Delete, bucket, object.remote_path, object.local_path,
                             object.bytes_size, elapsed_per_key, code, message);
    }

    void logFailure(UInt64 elapsed_per_key, Int32 code, const String & message) const
    {
        if (log)
            for (const auto & object : objects)
                logObject(object.object, elapsed_per_key, code, message);
    }
};

struct ConditionalDeleteResponseEntry
{
    const S3::Model::DeletedObject * deleted = nullptr;
    const S3::Model::Error * error = nullptr;
    /// Set by any `Deleted` entry of the key, a repeated one included.
    bool delete_marker = false;
};

using ConditionalDeleteResponseEntriesByKey = std::unordered_map<std::string_view, ConditionalDeleteResponseEntry>;

S3::DeleteObjectsRequest makeConditionalDeleteRequest(
    const ConditionalDeleteBatch & batch, const size_t attempt_number, ConditionalDeleteResponseEntriesByKey & response_entries_by_key)
{
    std::vector<S3::Model::ObjectIdentifier> identifiers;
    identifiers.reserve(batch.objects.size());
    response_entries_by_key.reserve(batch.objects.size());

    for (const auto & object : batch.objects)
    {
        const auto & key = object.object.remote_path;
        if (!response_entries_by_key.try_emplace(key).second)
            throw Exception(ErrorCodes::LOGICAL_ERROR, "Duplicate key {} in conditional DeleteObjects request", key);
        auto & identifier = identifiers.emplace_back();
        identifier.SetKey(key);
        identifier.SetETag(object.expected_token);
    }

    S3::Model::Delete payload;
    payload.SetObjects(std::move(identifiers));
    payload.SetQuiet(false);

    S3::DeleteObjectsRequest request;
    request.SetBucket(batch.bucket);
    request.SetDelete(std::move(payload));
    /// One call to the SDK can sign and send the request more than once.
    request.SetRequestSignedHandler([](const Aws::Http::HttpRequest &)
    {
        ProfileEvents::increment(ProfileEvents::DiskS3ConditionalDeleteObjects);
    });

    if (attempt_number != 0)
        S3::setClickHouseAttemptNumber(request, attempt_number);
    return request;
}

std::pair<S3::Model::DeleteObjectsResult, UInt64> sendConditionalDeleteRequest(
    const S3::Client & client, S3::DeleteObjectsRequest & request, const ConditionalDeleteBatch & batch, const String & storage_name)
{
    ProfileEvents::increment(ProfileEvents::DiskS3DeleteObjects);

    auto [outcome, elapsed_per_key] = S3::measureDeleteRequest(
        batch.objects.size(), [&] { return client.DeleteObjects(request); },
        [&](UInt64 elapsed, Int32 code, const String & message) { batch.logFailure(elapsed, code, message); });
    if (outcome.IsSuccess())
        return {outcome.GetResultWithOwnership(), elapsed_per_key};

    const auto & error = outcome.GetError();

    if (error.GetExceptionName() == "NotImplemented")
        throw Exception(ErrorCodes::NOT_IMPLEMENTED, "{} does not support conditional DeleteObjects", storage_name);
    throw S3Exception(
        PreformattedMessage::create("{} while conditionally removing objects from S3", error.GetMessage()),
        error.GetErrorType(), error.GetExceptionName());
}

/// The answers that settle a conditional delete of one key, shared by `DeleteObject` and the keys of `DeleteObjects`.
/// Only an authoritative answer about this key can settle the GC entry. A missing bucket can be transient.
std::optional<ConditionalRemoveOutcome> conditionalRemoveOutcomeOf(Aws::S3::S3Errors type, std::string_view name)
{
    if (name == "PreconditionFailed")
        return ConditionalRemoveOutcome::TokenMismatch;
    if (type == Aws::S3::S3Errors::NO_SUCH_KEY || name == "NoSuchKey")
        return ConditionalRemoveOutcome::NotFound;
    return std::nullopt;
}

ConditionalBatchRemoveResult conditionalDeleteResultFromError(const S3::Model::Error & error, Aws::S3::S3Errors code)
{
    if (const auto outcome = conditionalRemoveOutcomeOf(code, error.GetCode()))
        return ConditionalRemoveResult{*outcome, false};

    return std::unexpected(std::make_exception_ptr(S3Exception(
        PreformattedMessage::create("{} while conditionally removing object {} from S3", error.GetMessage(), error.GetKey()),
        code, error.GetCode())));
}

std::vector<ConditionalBatchRemoveResult> parseConditionalDeleteResponse(
    const S3::Model::DeleteObjectsResult & reply, ConditionalDeleteResponseEntriesByKey response_entries_by_key,
    const ConditionalDeleteBatch & batch, const UInt64 elapsed_per_key)
{
    size_t repeated_entries = 0;
    size_t entries_for_keys_not_requested = 0;
    const auto entry_for = [&](const String & key) -> ConditionalDeleteResponseEntry *
    {
        const auto it = response_entries_by_key.find(key);
        if (it == response_entries_by_key.end())
        {
            ++entries_for_keys_not_requested;
            return nullptr;
        }
        return &it->second;
    };
    /// Returns the entry only for the first answer of its key; later ones are counted as repeated.
    const auto first_answer_of = [&](ConditionalDeleteResponseEntry * entry) -> ConditionalDeleteResponseEntry *
    {
        if (!entry)
            return nullptr;
        if (entry->deleted || entry->error)
        {
            ++repeated_entries;
            return nullptr;
        }
        return entry;
    };

    const S3::Model::DeletedObject * marker_on_key_not_requested = nullptr;
    const S3::Model::DeletedObject * marker_on_requested_key = nullptr;
    for (const auto & deleted : reply.GetDeleted())
    {
        auto * entry = entry_for(deleted.GetKey());
        if (entry)
        {
            entry->delete_marker |= deleted.GetDeleteMarker();
            if (deleted.GetDeleteMarker() && !marker_on_requested_key)
                marker_on_requested_key = &deleted;
        }
        else if (deleted.GetDeleteMarker() && !marker_on_key_not_requested)
        {
            marker_on_key_not_requested = &deleted;
        }
        if (auto * first = first_answer_of(entry))
            first->deleted = &deleted;
    }
    for (const auto & error : reply.GetErrors())
        if (auto * first = first_answer_of(entry_for(error.GetKey())))
            first->error = &error;

    const size_t keys_without_answer = std::ranges::count_if(
        response_entries_by_key, [](const auto & item) { return !item.second.deleted && !item.second.error; });
    const bool malformed_reply = repeated_entries || entries_for_keys_not_requested || keys_without_answer;
    const auto build_answers = [&]
    {
        std::exception_ptr malformed_error;
        /// A malformed reply that reports a delete marker is not thrown: the marker must reach the caller,
        /// and a resend would be answered as absent for the marked key.
        if (malformed_reply)
        {
            /// A cut or garbled reply is a failed request, not corrupt stored data.
            Exception malformed(ErrorCodes::S3_ERROR,
                "S3 conditional DeleteObjects response does not name every requested key exactly once: {} keys requested, "
                "{} Deleted entries, {} Errors entries, {} keys without an answer, {} repeated entries, "
                "{} entries for keys not requested",
                response_entries_by_key.size(), reply.GetDeleted().size(), reply.GetErrors().size(), keys_without_answer,
                repeated_entries, entries_for_keys_not_requested);
            if (!marker_on_requested_key && !marker_on_key_not_requested)
            {
                batch.logFailure(elapsed_per_key, static_cast<Int32>(Aws::S3::S3Errors::UNKNOWN), malformed.message());
                throw malformed;
            }
            malformed_error = std::make_exception_ptr(malformed);
        }

        /// Emit per-key events only after the entire reply has passed validation.
        std::vector<ConditionalBatchRemoveResult> results;
        results.reserve(response_entries_by_key.size());

        for (const auto & object : batch.objects)
        {
            const auto & entry = response_entries_by_key.at(object.object.remote_path);
            if (entry.deleted)
            {
                batch.logObject(object.object, elapsed_per_key, 0, "");
                results.emplace_back(ConditionalRemoveResult{ConditionalRemoveOutcome::Removed, entry.delete_marker});
            }
            else if (!entry.error)
            {
                batch.logObject(object.object, elapsed_per_key, static_cast<Int32>(Aws::S3::S3Errors::UNKNOWN), "no answer for this key");
                results.emplace_back(std::unexpected(malformed_error));
            }
            else
            {
                chassert(entry.error);
                const auto code = classifyDeleteObjectsErrorCode(entry.error->GetCode());
                batch.logObject(object.object, elapsed_per_key, static_cast<Int32>(code), entry.error->GetMessage());
                results.emplace_back(conditionalDeleteResultFromError(*entry.error, code));
            }
        }
        return results;
    };
    const S3::Model::DeletedObject * const first_marker
        = marker_on_key_not_requested ? marker_on_key_not_requested : marker_on_requested_key;
    if (!first_marker)
        return build_answers();

    /// A marker proves a versioned bucket whatever key it names, so it must stop the caller rather than be resent.
    const Exception marker(ErrorCodes::CAS_DELETE_MARKER,
        "Conditional DeleteObjects reply reports a delete marker for '{}'{}. "
        "The store creates delete markers when bucket versioning is enabled or suspended.",
        first_marker->GetKey(), marker_on_key_not_requested ? ", a key the request did not name" : "");
    std::vector<ConditionalBatchRemoveResult> answers;
    try
    {
        answers = build_answers();
    }
    catch (...)
    {
        /// The marker outranks a failure to build the answers, so it goes without them.
        throw ConditionalBatchDeleteMarker(marker, {});
    }
    /// A marker on a requested key travels in its answer.
    if (!marker_on_key_not_requested)
        return answers;
    throw ConditionalBatchDeleteMarker(marker, std::move(answers));
}

}

std::vector<ConditionalBatchRemoveResult> S3ObjectStorage::removeObjectsIfTokensMatch(
    std::vector<ConditionalRemoveObject> && objects, const ObjectStorageControlRequest & request)
{
    if (objects.empty())
        return {};
    if (objects.size() == 1)
    {
        /// Allocated before the request, so a delete marker in the answer cannot be lost to an allocation failure.
        std::vector<ConditionalBatchRemoveResult> results;
        results.reserve(1);
        results.emplace_back(removeObjectIfTokenMatches(objects.front().object, objects.front().expected_token, request));
        return results;
    }

    const ConditionalDeleteBatch batch{std::move(objects), uri.bucket, BlobStorageLogWriter::create(disk_name)};
    ConditionalDeleteResponseEntriesByKey response_entries_by_key;
    auto s3_request = makeConditionalDeleteRequest(batch, request.attempt_number, response_entries_by_key);

    /// A resent multi-key conditional delete may already have run on the store, so a slow but healthy first attempt
    /// must not hit the short first-attempt connect and send timeouts of the adaptive profile.
    const auto send = [&]
    {
        const auto used_client = request.profile == ObjectStorageRetryProfile::SingleAttempt
            ? getSingleAttemptClient(request.attempt_timeout_ms, request.connect_timeout_cap_ms, /*disable_adaptive_timeouts=*/true)
            : client.get();
        return sendConditionalDeleteRequest(*used_client, s3_request, batch, getName());
    };
    const auto [reply, elapsed_per_key] = request.profile == ObjectStorageRetryProfile::SingleAttempt ? send() : refreshAndRetryOnExpiredCredentials(send);

    return parseConditionalDeleteResponse(reply, std::move(response_entries_by_key), batch, elapsed_per_key);
}

ConditionalRemoveResult S3ObjectStorage::removeObjectIfTokenMatchesImpl(
    const StoredObject & object, const std::string & etag, const std::shared_ptr<const S3::Client> & used_client,
    size_t attempt_seed)
{
    S3::DeleteObjectRequest request;
    request.SetBucket(uri.bucket);
    request.SetKey(object.remote_path);
    request.SetIfMatch(etag);
    /// This is a content-addressed exact-token DELETE: mark it eligible for the typed NativeConditional
    /// mode, so a GCS-native client can send the generation token this etag actually encodes.
    request.setNativeConditional();
    /// Both are outcomes this function returns: a 412 as `TokenMismatch`, a missing key as `NotFound`.
    request.setExpectedAnswers({.missing_key = true, .precondition_failed = true});
    if (attempt_seed != 0)
        S3::setClickHouseAttemptNumber(request, attempt_seed);

    ProfileEvents::increment(ProfileEvents::DiskS3DeleteObjects);

    const auto log_object = [&](UInt64 elapsed, Int32 code, const String & message)
    {
        if (auto blob_storage_log = BlobStorageLogWriter::create(disk_name))
            blob_storage_log->addEvent(BlobStorageLogElement::EventType::Delete, uri.bucket, object.remote_path,
                                       object.local_path, object.bytes_size, elapsed, code, message);
    };
    const auto [outcome, elapsed] = S3::measureDeleteRequest(1, [&] { return used_client->DeleteObject(request); }, log_object);

    if (outcome.IsSuccess())
    {
        const ConditionalRemoveResult result{ConditionalRemoveOutcome::Removed, outcome.GetResult().GetDeleteMarker()};
        try
        {
            log_object(elapsed, 0, "");
        }
        catch (...)
        {
            /// A delete marker outranks a failure to log the delete.
            if (!result.created_delete_marker)
                throw;
        }
        return result;
    }

    const auto & err = outcome.GetError();

    /// The token did not match the current incarnation: the conditional delete is rejected with a 412
    /// (see `S3::isPreconditionFailedError` for the one policy). Callers treat 'mismatch' and 'gone'
    /// alike (re-validate); a genuine absence is disambiguated downstream by a HEAD re-check.
    if (S3::isPreconditionFailedError(err))
        return {ConditionalRemoveOutcome::TokenMismatch, false};
    if (const auto settled = conditionalRemoveOutcomeOf(err.GetErrorType(), err.GetExceptionName()))
        return {*settled, false};

    throw S3Exception(
        PreformattedMessage::create("{} while conditionally removing object {} from S3", err.GetMessage(), object.remote_path),
        err.GetErrorType(), err.GetExceptionName());
}

void S3ObjectStorage::removeObjectsIfExistUnderProfile(const StoredObjects & objects, const ObjectStorageControlRequest & request)
{
    refreshAndRetryOnExpiredCredentials([&]
    {
        removeObjectsIfExistImpl(objects, clientForRetryProfile(request), request.attempt_number);
        return 0;
    });
}

void S3ObjectStorage::removeObjectsIfExistImpl(
    const StoredObjects & objects, const std::shared_ptr<const S3::Client> & used_client, size_t attempt_seed)
{
    if (objects.empty())
        return;

    /// A batch of exactly one object is a plain `DeleteObject`, never `DeleteObjects` -- the same rule
    /// `deleteFilesFromS3` applies to a single key. This is what makes the CAS-side per-key fallback
    /// work on a backend with no `DeleteObjects` at all (GCS): that backend rejects the verb itself, not
    /// a key count, so a "batch" of one object sent as `DeleteObjects` would fail there too.
    if (objects.size() == 1)
    {
        const StoredObject & object = objects.front();
        deleteFileFromS3(used_client, uri.bucket, object.remote_path, /*if_exists=*/ true,
                         BlobStorageLogWriter::create(disk_name), object.local_path, object.bytes_size,
                         ProfileEvents::DiskS3DeleteObjects, attempt_seed);
        return;
    }

    /// GCS has no `DeleteObjects`: a capability the config declared false, or that an earlier batch
    /// attempt on this same storage already learned false, must not be retried here. This storage never
    /// loops over `objects` itself to work around it -- a CAS caller admits one request per physical
    /// delete (see `ObjectStorageBackend::removeManyWriteOnce` and its own caller in CasGc.cpp), which an
    /// internal loop over more than one object, running under a SINGLE admission, cannot be. Report the
    /// absence of the capability instead, and let that caller decide how to retry.
    if (auto support_batch_delete = s3_capabilities.isBatchDeleteSupported();
        support_batch_delete.has_value() && !support_batch_delete.value())
        throw Exception(ErrorCodes::NOT_IMPLEMENTED, "{} does not support DeleteObjects", getName());

    std::vector<Aws::S3::Model::ObjectIdentifier> identifiers; // STYLE_CHECK_ALLOW_STD_CONTAINERS
    identifiers.reserve(objects.size());
    for (const auto & object : objects)
    {
        Aws::S3::Model::ObjectIdentifier identifier;
        identifier.SetKey(object.remote_path);
        identifiers.push_back(std::move(identifier));
    }
    Aws::S3::Model::Delete to_delete;
    to_delete.SetObjects(std::move(identifiers));
    /// Quiet: only failed keys come back. A key that is gone or was never there is not a failure here
    /// (`NoSuchKey` below), and the caller has no use for the per-key successes.
    to_delete.SetQuiet(true);

    S3::DeleteObjectsRequest request;
    request.SetBucket(uri.bucket);
    request.SetDelete(std::move(to_delete));
    if (attempt_seed != 0)
        S3::setClickHouseAttemptNumber(request, attempt_seed);

    ProfileEvents::increment(ProfileEvents::DiskS3DeleteObjects);
    const auto log_objects = [&](UInt64 elapsed, Int32 code, const String & message)
    {
        if (auto blob_storage_log = BlobStorageLogWriter::create(disk_name))
            for (const auto & object : objects)
                blob_storage_log->addEvent(BlobStorageLogElement::EventType::Delete, uri.bucket, object.remote_path,
                                           object.local_path, object.bytes_size, elapsed, code, message);
    };
    const auto [outcome, elapsed_per_key] = S3::measureDeleteRequest(
        objects.size(), [&] { return used_client->DeleteObjects(request); }, log_objects);

    if (!outcome.IsSuccess())
    {
        const auto & err = outcome.GetError();
        /// Same classification `deleteFilesFromS3` uses to detect a backend that rejects `DeleteObjects`
        /// itself (as opposed to a request that reached S3 and failed for an ordinary reason).
        if ((err.GetExceptionName() == "InvalidRequest") || (err.GetExceptionName() == "InvalidArgument")
            || (err.GetExceptionName() == "NotImplemented"))
        {
            LOG_TRACE(log, "DeleteObjects is not supported: {} (Code: {}). The caller must delete one object at a time.",
                      err.GetMessage(), static_cast<size_t>(err.GetErrorType()));
            s3_capabilities.setIsBatchDeleteSupported(false);
            throw Exception(ErrorCodes::NOT_IMPLEMENTED, "{} does not support DeleteObjects", getName());
        }

        throw S3Exception(
            PreformattedMessage::create("{} (Code: {}) while removing {} objects from S3 in one request",
                err.GetMessage(), static_cast<size_t>(err.GetErrorType()), objects.size()),
            err.GetErrorType(), err.GetExceptionName());
    }

    log_objects(elapsed_per_key, 0, "");
    String failed_keys;
    std::optional<Aws::S3::S3Errors> first_error_type;
    String first_error_name;
    for (const auto & err : outcome.GetResult().GetErrors())
    {
        const auto error_type = classifyDeleteObjectsErrorCode(err.GetCode());
        if (S3::isNotFoundError(error_type))
            continue;
        if (!failed_keys.empty())
            failed_keys += ", ";
        failed_keys += err.GetKey() + " (" + err.GetCode() + ": " + err.GetMessage() + ")";
        if (!first_error_type)
        {
            first_error_type = error_type;
            first_error_name = err.GetCode();
        }
    }
    if (first_error_type)
        throw S3Exception(
            PreformattedMessage::create("batch removal left objects behind: [{}]", failed_keys), *first_error_type, first_error_name);
}

size_t S3ObjectStorage::batchDeleteKeyLimit() const
{
    if (const auto supported = s3_capabilities.isBatchDeleteSupported(); supported.has_value() && !*supported)
        return 1;
    return configuredBatchDeleteKeyLimit();
}

size_t S3ObjectStorage::configuredBatchDeleteKeyLimit() const
{
    return std::max<size_t>(1, s3_settings.get()->request_settings[S3RequestSetting::objects_chunk_size_to_delete]);
}

bool S3ObjectStorage::conditionalOpsUseGenerationTokens() const
{
    return client.get()->supportsGcsNativeConditionalRequests();
}

bool S3ObjectStorage::supportsCopyMode(ObjectStorageCopyMode mode) const
{
    return mode == ObjectStorageCopyMode::Default
        || (mode == ObjectStorageCopyMode::NativeOnly
            && s3_settings.get()->request_settings[S3RequestSetting::allow_native_copy]);
}

void S3ObjectStorage::pinConditionalOpsGenerationDialect(bool expect_generation_tokens)
{
    pinned_generation_dialect.store(expect_generation_tokens ? 1 : 0);
}

std::optional<bool> S3ObjectStorage::isBucketVersioningEnabled(const ObjectStorageControlRequest & control_request) const
{
    S3::GetBucketVersioningRequest request;
    request.SetBucket(uri.bucket);

    /// Nothing reissues this probe, so its one attempt must not run under the adaptive first-attempt
    /// timeouts, which would turn a slow answer into "unknown".
    const auto used_client = control_request.profile == ObjectStorageRetryProfile::SingleAttempt
        ? getSingleAttemptClient(
              control_request.attempt_timeout_ms,
              control_request.connect_timeout_cap_ms,
              /*disable_adaptive_timeouts=*/true)
        : client.get();
    auto outcome = used_client->GetBucketVersioning(request);
    if (!outcome.IsSuccess())
    {
        /// The caller only learns "unknown"; the reason is what the operator needs to act on.
        LOG_WARNING(log, "GetBucketVersioning for bucket `{}` failed: {} ({})",
            uri.bucket, outcome.GetError().GetMessage(), outcome.GetError().GetExceptionName());
        return std::nullopt;
    }

    return outcome.GetResult().GetStatus() == Aws::S3::Model::BucketVersioningStatus::Enabled;
}

static void putObjectsTagOnS3(
    const std::shared_ptr<const S3::Client> & s3_client,
    const String & bucket,
    const Strings & object_keys,
    const String & tag_key,
    const String & tag_value
)
{
    auto log = getLogger("putObjectsTagOnS3");

    for (const String & object_key : object_keys)
    {
        S3::GetObjectTaggingRequest get_request;
        get_request.SetBucket(bucket);
        get_request.SetKey(object_key);

        auto get_outcome = s3_client->GetObjectTagging(get_request);
        if (!get_outcome.IsSuccess())
        {
            const auto & err = get_outcome.GetError();
            throw S3Exception(err.GetErrorType(), "{} (Code: {}) while getting tagging of S3 object path {}",
                              err.GetMessage(), static_cast<size_t>(err.GetErrorType()), object_key);
        }
        const auto & get_result = get_outcome.GetResult();
        const Aws::Vector<Aws::S3::Model::Tag> & existing_tag_set = get_result.GetTagSet();
        const bool present = (
            std::find_if(
                existing_tag_set.begin(),
                existing_tag_set.end(),
                [&] (const Aws::S3::Model::Tag& tag)
                {
                    return tag.GetKey() == tag_key && tag.GetValue() == tag_value;
                })
            != existing_tag_set.end());
        if (present)
        {
            LOG_TRACE(log, "S3 object path {} skipped as it already had the tag {}={}", object_key, tag_key, tag_value);
            continue;
        }
        Aws::Vector<Aws::S3::Model::Tag> tag_set = existing_tag_set;
        tag_set.push_back(Aws::S3::Model::Tag()
            .WithKey(tag_key)
            .WithValue(tag_value));

        S3::PutObjectTaggingRequest put_request;
        put_request.SetBucket(bucket);
        put_request.SetKey(object_key);
        put_request.SetTagging(Aws::S3::Model::Tagging().WithTagSet(tag_set));

        auto put_outcome = s3_client->PutObjectTagging(put_request);

        if (put_outcome.IsSuccess())
        {
            LOG_TRACE(log, "Tags of S3 object {} updated", object_key);
        }
        else
        {
            const auto & err = put_outcome.GetError();
            throw S3Exception(err.GetErrorType(), "{} (Code: {}) while putting tagging on S3 object {}",
                              err.GetMessage(), static_cast<size_t>(err.GetErrorType()), object_key);
        }
    }

}

void S3ObjectStorage::tagObjects(const StoredObjects & objects, const std::string & tag_key, const std::string & tag_value)
{
    Strings keys = collectRemotePaths(objects);
    putObjectsTagOnS3(client.get(), uri.bucket, keys, tag_key, tag_value);
}

std::optional<ObjectMetadata> S3ObjectStorage::tryGetObjectMetadata(const std::string & path, bool with_tags) const
{
    return tryGetObjectMetadataImpl(path, with_tags, ObjectStorageRequestMode::Default, client.get());
}

std::optional<ObjectMetadata> S3ObjectStorage::tryGetObjectMetadataWithNativeToken(const std::string & path, bool with_tags) const
{
    return tryGetObjectMetadataImpl(path, with_tags, ObjectStorageRequestMode::NativeConditional, client.get());
}

std::optional<ObjectMetadata> S3ObjectStorage::tryGetObjectMetadataWithNativeToken(
    const std::string & path, bool with_tags, const ObjectStorageControlRequest & request) const
{
    return refreshAndRetryOnExpiredCredentials(
        [&]
        {
            return tryGetObjectMetadataImpl(
                path,
                with_tags,
                ObjectStorageRequestMode::NativeConditional,
                clientForRetryProfile(request),
                request.attempt_number);
        });
}

std::optional<ObjectMetadata> S3ObjectStorage::tryGetObjectMetadataImpl(
    const std::string & path,
    bool with_tags,
    ObjectStorageRequestMode request_mode,
    const std::shared_ptr<const S3::Client> & used_client,
    size_t attempt_seed) const
{
    auto settings_ptr = s3_settings.get();
    auto object_info = S3::getObjectInfoIfExists(
        *used_client, uri.bucket, path, {}, /* with_metadata= */ true, with_tags, request_mode, attempt_seed);

    if (object_info.size == 0 && object_info.last_modification_time == 0 && object_info.metadata.empty())
        return {};

    ObjectMetadata result;
    result.size_bytes = object_info.size;
    result.is_size_known = object_info.is_size_known;
    result.last_modified = Poco::Timestamp::fromEpochTime(object_info.last_modification_time);
    result.etag = object_info.etag;
    result.tags = object_info.tags;
    result.attributes = object_info.metadata;

    return result;
}

ObjectMetadata S3ObjectStorage::getObjectMetadata(const std::string & path, bool with_tags) const
{
    auto settings_ptr = s3_settings.get();
    S3::ObjectInfo object_info;
    try
    {
        object_info = S3::getObjectInfo(*client.get(), uri.bucket, path, /*version_id=*/ {}, /*with_metadata=*/ true, /*with_tags=*/ with_tags);
    }
    catch (DB::Exception & e)
    {
        bool updated = false;
        if (credentials_refresh_callback)
        {
            auto new_client = credentials_refresh_callback();
            if (new_client)
            {
                client.set(std::move(new_client));
                object_info = S3::getObjectInfo(*client.get(), uri.bucket, path, /*version_id=*/ {}, /*with_metadata=*/ true, /*with_tags=*/ with_tags);
                updated = true;
            }
        }
        if (!updated)
        {
            e.addMessage("while reading '{}' in bucket '{}' on disk '{}'", path, uri.bucket, disk_name);
            throw;
        }
    }

    ObjectMetadata result;
    result.size_bytes = object_info.size;
    result.is_size_known = object_info.is_size_known;
    result.last_modified = Poco::Timestamp::fromEpochTime(object_info.last_modification_time);
    result.etag = object_info.etag;
    result.tags = std::move(object_info.tags);
    result.attributes = object_info.metadata;

    return result;
}

void S3ObjectStorage::copyObjectToAnotherObjectStorage( // NOLINT
    const StoredObject & object_from,
    const StoredObject & object_to,
    const ReadSettings & read_settings,
    const WriteSettings & write_settings,
    IObjectStorage & object_storage_to,
    std::optional<ObjectAttributes> object_to_attributes)
{
    /// A non-S3 destination is rejected here under the flag: `NativeOnly` throws `NOT_IMPLEMENTED` below.
    requireNativeOnlyForSingleAttemptCreation(write_settings);

    /// Shortcut for S3
    if (auto * dest_s3 = dynamic_cast<S3ObjectStorage * >(&object_storage_to); dest_s3 != nullptr)
    {
        auto current_client = dest_s3->client.get();
        auto settings_ptr = s3_settings.get();
        auto size = S3::getObjectSize(*client.get(), uri.bucket, object_from.remote_path, {});
        S3::S3RequestSettings request_settings = settings_ptr->request_settings;
        applyWriteErrorRetryOverride(request_settings, write_settings);
        auto scheduler = threadPoolCallbackRunnerUnsafe<void>(getThreadPoolWriter(), ThreadName::S3_COPY_POOL);
        const auto read_settings_to_use = patchSettings(read_settings);

        try
        {
            copyS3File(
                /*src_s3_client=*/current_client,
                /*src_bucket=*/uri.bucket,
                /*src_key=*/object_from.remote_path,
                /*src_size=*/size,
                /*dest_s3_client=*/current_client,
                /*dest_bucket=*/dest_s3->uri.bucket,
                /*dest_key=*/object_to.remote_path,
                request_settings,
                read_settings_to_use,
                BlobStorageLogWriter::create(disk_name),
                scheduler,
                [&, this]{ return readObject(object_from, read_settings_to_use);},
                object_to_attributes,
                write_settings.object_storage_copy_mode,
                dest_s3->objectCreationClient(write_settings));
            return;
        }
        catch (S3Exception & exc)
        {
            /// Default mode may fall through to a buffered copy after an authentication/permissions error;
            /// NativeOnly must preserve the native-copy failure.
            if (write_settings.object_storage_copy_mode == ObjectStorageCopyMode::NativeOnly
                || exc.getS3ErrorCode() != Aws::S3::S3Errors::ACCESS_DENIED)
                throw;
            else
            {
                bool updated = false;
                if (credentials_refresh_callback)
                {
                    auto new_client = credentials_refresh_callback();
                    if (new_client)
                    {
                        updated = true;
                        client.set(std::move(new_client));
                    }
                }
                if (!updated)
                    throw;
            }
            LOG_WARNING(getLogger("S3ObjectStorage"),
                "S3-server-side copy object from the disk {} to the disk {} can not be performed: {}\n",
                getName(), dest_s3->getName(), exc.what());
        }
    }

    if (write_settings.object_storage_copy_mode == ObjectStorageCopyMode::NativeOnly)
        throw Exception(
            ErrorCodes::NOT_IMPLEMENTED,
            "Native-only object copy requires both object storages to use the native S3 copy path");

    IObjectStorage::copyObjectToAnotherObjectStorage(object_from, object_to, read_settings, write_settings, object_storage_to, object_to_attributes);
}

void S3ObjectStorage::copyObject( // NOLINT
    const StoredObject & object_from,
    const StoredObject & object_to,
    const ReadSettings & read_settings,
    const WriteSettings & write_settings,
    std::optional<ObjectAttributes> object_to_attributes)
{
    if (!supportsCopyMode(write_settings.object_storage_copy_mode))
        throw Exception(
            ErrorCodes::NOT_IMPLEMENTED,
            "Native-only object copy requires the native S3 copy path, which is disabled "
            "(allow_native_copy=false) for object storage {}",
            getName());

    requireNativeOnlyForSingleAttemptCreation(write_settings);

    auto current_client = client.get();
    auto settings_ptr = s3_settings.get();
    auto size = S3::getObjectSize(*current_client, uri.bucket, object_from.remote_path, {});

    S3::S3RequestSettings request_settings = settings_ptr->request_settings;
    applyWriteErrorRetryOverride(request_settings, write_settings);
    auto scheduler = threadPoolCallbackRunnerUnsafe<void>(getThreadPoolWriter(), ThreadName::S3_COPY_POOL);
    const auto read_settings_to_use = patchSettings(read_settings);

    copyS3File(
        /*src_s3_client=*/current_client,
        /*src_bucket=*/uri.bucket,
        /*src_key=*/object_from.remote_path,
        /*src_size=*/size,
        /*dest_s3_client=*/current_client,
        /*dest_bucket=*/uri.bucket,
        /*dest_key=*/object_to.remote_path,
        request_settings,
        read_settings_to_use,
        BlobStorageLogWriter::create(disk_name),
        scheduler,
        [&, this]{ return readObject(object_from, read_settings_to_use);},
        object_to_attributes,
        write_settings.object_storage_copy_mode,
        objectCreationClient(write_settings));
}

void S3ObjectStorage::copyObjectWithPrefix( // NOLINT
    const StoredObject & object_from,
    const StoredObject & object_to,
    const String & prefix,
    const ReadSettings & read_settings,
    const WriteSettings & write_settings,
    const std::function<void()> & stop_check)
{
    if (write_settings.object_storage_copy_mode != ObjectStorageCopyMode::NativeOnly || !supportsCopyMode(ObjectStorageCopyMode::NativeOnly))
        throw Exception(
            ErrorCodes::NOT_IMPLEMENTED,
            "copyObjectWithPrefix requires the native-only S3 copy path for object storage {}",
            getName());

    requireNativeOnlyForSingleAttemptCreation(write_settings);

    const auto creation_client = objectCreationClient(write_settings);
    if (!creation_client)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "copyObjectWithPrefix requires single-attempt object creation");

    auto current_client = client.get();
    auto settings_ptr = s3_settings.get();
    const auto size = S3::getObjectSize(*current_client, uri.bucket, object_from.remote_path, {});
    if (object_from.bytes_size != StoredObject::UnknownSize && object_from.bytes_size != size)
        throw Exception(
            ErrorCodes::CORRUPTED_DATA,
            "Object {} has {} bytes but {} were expected",
            object_from.remote_path,
            size,
            object_from.bytes_size);

    S3::S3RequestSettings request_settings = settings_ptr->request_settings;
    applyWriteErrorRetryOverride(request_settings, write_settings);
    auto scheduler = threadPoolCallbackRunnerUnsafe<void>(getThreadPoolWriter(), ThreadName::S3_COPY_POOL);
    const auto read_settings_to_use = patchSettings(read_settings);

    copyS3FileWithPrefix(
        current_client,
        uri.bucket,
        object_from.remote_path,
        size,
        prefix,
        object_to.remote_path,
        request_settings,
        BlobStorageLogWriter::create(disk_name),
        scheduler,
        [&, this] { return readObject(object_from, read_settings_to_use); },
        creation_client,
        stop_check);
}

void S3ObjectStorage::shutdown()
{
    /// This call stops any next retry attempts for ongoing S3 requests.
    /// If S3 request is failed and the method below is executed S3 client immediately returns the last failed S3 request outcome.
    /// If S3 is healthy nothing wrong will be happened and S3 requests will be processed in a regular way without errors.
    /// This should significantly speed up shutdown process if S3 is unhealthy.
    const_cast<S3::Client &>(*client.get()).DisableRequestProcessing();

    /// The SDK checks this flag only after an attempt has failed, right before deciding whether to
    /// retry -- it neither blocks a request's initial dispatch nor interrupts one already in flight.
    /// Every cached clone below runs `SingleAttemptRetryStrategy` (max_retries=0), so its retry strategy
    /// never asks for a reissue; the one reissue the SDK makes on its own regardless of the strategy --
    /// an `AWS_GLOBAL` client re-signing for the region a 301/307/400/403 reply names -- is what the
    /// disabled flag stops on a clone, since that check runs before the region redirect is considered.
    /// What actually blocks a NEW request on the CAS engine's open plane (GC, FSCK, the probe) after
    /// shutdown began is admission, refused at `Pool::teardownBegun()` (`CasPool.cpp`), which
    /// `CasOperation::readLoop` (`CasRequests.h`) checks before every attempt, including the first.
    /// The mount and farewell planes stay admitting through this window, since teardown's own drain
    /// and farewell I/O run on them.
    std::lock_guard lock(single_attempt_client_mutex);
    single_attempt_clients_disabled = true;
    for (const auto & [_, clone] : single_attempt_clients)
        const_cast<S3::Client &>(*clone).DisableRequestProcessing();
}

void S3ObjectStorage::startup()
{
    /// Need to be enabled if it was disabled during shutdown() call.
    const_cast<S3::Client &>(*client.get()).EnableRequestProcessing();

    std::lock_guard lock(single_attempt_client_mutex);
    single_attempt_clients_disabled = false;
    for (const auto & [_, clone] : single_attempt_clients)
        const_cast<S3::Client &>(*clone).EnableRequestProcessing();
}

void S3ObjectStorage::applyNewSettings(
    const Poco::Util::AbstractConfiguration & config,
    const std::string & config_prefix,
    ContextPtr context,
    const ApplyNewSettingsOptions & options)
{
    std::unique_ptr<S3Settings> settings_from_config = std::make_unique<S3Settings>();

    settings_from_config->loadFromConfigForObjectStorage(
        config, config_prefix, context->getSettingsRef(), uri.uri.getScheme(), context->getSettingsRef()[Setting::s3_validate_request_settings]);

    auto modified_settings = std::make_unique<S3Settings>(*s3_settings.get());

    /// Static configurations keep their resolved authentication settings when a session change rebuilds the client.
    auto apply_endpoint_settings = [&]
    {
        if (auto endpoint_settings = context->getStorageS3Settings().getSettings(uri.uri.toString(), context->getUserName()))
        {
            if (options.allow_client_change)
                modified_settings->auth_settings.updateIfChanged(endpoint_settings->auth_settings);
            modified_settings->request_settings.updateIfChanged(endpoint_settings->request_settings);
        }
    };

    auto apply_config_settings = [&]
    {
        if (options.allow_client_change)
            modified_settings->auth_settings.updateIfChanged(settings_from_config->auth_settings);
        modified_settings->request_settings.updateIfChanged(settings_from_config->request_settings);
    };

    /// When a setting is given both in the general config and for a specific endpoint, the more specific
    /// one should win. For a disk the config is the disk's own section (more specific than an endpoint
    /// block), so apply it last. For S3/S3Queue tables the config is the general <s3> section (less
    /// specific than an endpoint block), so apply the endpoint last instead. Whichever is applied last wins.
    if (for_disk_s3)
    {
        apply_endpoint_settings();
        apply_config_settings();
    }
    else
    {
        apply_config_settings();
        apply_endpoint_settings();
    }

    modified_settings->request_settings.proxy_resolver = DB::ProxyConfigurationResolverProvider::getFromOldSettingsFormat(
        ProxyConfiguration::protocolFromString(uri.uri.getScheme()), config_prefix, config);

    /// A caller that derived persistent state from the conditional-ops dialect pinned it (see
    /// `IObjectStorage::pinConditionalOpsGenerationDialect`). Refuse before the client is replaced, so a
    /// rejected reload leaves the working client and its dialect in place.
    ///
    /// This is the only point where the question can be answered: `modified_settings` above is the merge
    /// of the current settings, any endpoint-level block and the disk's own section, and `http_client`
    /// may be set by any of them. Checking a single config section instead would miss an endpoint-level
    /// flip entirely, and would refuse a reload that changes nothing whenever the effective value comes
    /// from somewhere other than that section.
    if (const int8_t pinned = pinned_generation_dialect.load(); pinned >= 0)
    {
        const bool would_be_generation
            = S3::httpClientImpliesGcsGenerationDialect(modified_settings->auth_settings[S3AuthSetting::http_client]);
        if (would_be_generation != (pinned == 1))
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "Object storage {} cannot change its conditional-operation dialect on reload: it is in "
                "use by a mount that has already recorded {} incarnation tokens, and the new settings "
                "resolve `http_client` to '{}', which would mint {} ones. Persisted tokens would no "
                "longer be comparable. Keep the previous `http_client`, or recreate the mount.",
                getName(),
                pinned == 1 ? "generation" : "ETag",
                modified_settings->auth_settings[S3AuthSetting::http_client].value,
                would_be_generation ? "generation" : "ETag");
    }

    /// The effective credentials of a non-disk S3 storage depend on the accessing session's restriction mode
    /// (`s3_allow_server_credentials_in_user_queries`), not only on the stored settings. Rebuild the client when
    /// that mode differs from the one the current client was built under, so an opt-in session cannot leave a
    /// credentialed client in the shared slot for a later restricted session to reuse (and a restricted session
    /// keeps using an anonymous client). Server disks (`for_disk_s3`) are never restricted, so their mode is
    /// constant and this adds no rebuilds.
    const bool restricts_now = !for_disk_s3 && context->shouldRestrictUserQueryS3Credentials();
    const bool restriction_mode_changed = client_restricts_server_credentials != restricts_now;

    auto current_settings = s3_settings.get();
    /// A change in the accessing session's restriction mode forces a client rebuild even for an otherwise static
    /// configuration: the restriction is a per-session security property, not a stored setting. Without this, a
    /// table whose client was built credentialed by an opt-in session (or at create) would keep serving those
    /// server credentials to later restricted sessions. The rebuild under the restricted context fails closed
    /// (getClient throws ACCESS_DENIED), which read() propagates instead of falling back to the cached client.
    if ((options.allow_client_change
            && (current_settings->auth_settings.hasUpdates(modified_settings->auth_settings) || for_disk_s3))
        || restriction_mode_changed
        || options.force_client_rebuild)
    {
        auto new_client = getClient(uri, *modified_settings, context, for_disk_s3, disk_name);
        client.set(std::move(new_client));
        client_restricts_server_credentials = restricts_now;
    }
    s3_settings.set(std::move(modified_settings));
}

ObjectStorageKeyGeneratorPtr S3ObjectStorage::createKeyGenerator() const
{
    if (!key_generator)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Key generator is not set");

    return key_generator;
}

std::shared_ptr<const S3::Client> S3ObjectStorage::getS3StorageClient()
{
    return client.get();
}

std::shared_ptr<const S3::Client> S3ObjectStorage::tryGetS3StorageClient()
{
    return client.get();
}

std::shared_ptr<const S3::Client> S3ObjectStorage::getSingleAttemptClient(
    uint64_t request_timeout_ms, uint64_t connect_timeout_cap_ms, bool disable_adaptive_timeouts) const
{
    auto base = client.get();
    std::lock_guard lock(single_attempt_client_mutex);
    if (single_attempt_client_base != base)
    {
        single_attempt_clients.clear();
        single_attempt_client_base = base;
    }

    const auto cache_key = std::make_tuple(request_timeout_ms, connect_timeout_cap_ms, disable_adaptive_timeouts);
    if (auto it = single_attempt_clients.find(cache_key); it != single_attempt_clients.end())
        return it->second;

    auto cfg = base->getClientConfiguration();
    cfg.retry_strategy.max_retries = 0;
    cfg.retryStrategy = std::make_shared<S3::SingleAttemptRetryStrategy>();

    /// A server can reject an If-Match/If-None-Match request before accepting its body; waiting for
    /// the 100-continue response avoids uploading a large body that cannot commit. Respect the
    /// disk's configured expect_continue_min_bytes; if unset, use the established 1 MiB floor.
    static constexpr uint64_t fallback_expect_continue_min_bytes = 1024 * 1024;
    if (cfg.expect_continue_min_bytes == 0)
        cfg.expect_continue_min_bytes = fallback_expect_continue_min_bytes;

    if (request_timeout_ms != 0)
        cfg.requestTimeoutMs = static_cast<long>(request_timeout_ms);
    if (disable_adaptive_timeouts)
        cfg.s3_use_adaptive_timeouts = false;

    /// One TCP/TLS connect may not cost more than the cap the mount froze at open: the engine reserves
    /// attempt + 2 × cap per envelope, and a reloaded base client with a wider connect timeout must not
    /// widen what a reissue can spend.
    if (connect_timeout_cap_ms != 0)
        cfg.connectTimeoutMs = cfg.connectTimeoutMs <= 0 ? static_cast<long>(connect_timeout_cap_ms)
                                                         : std::min<long>(cfg.connectTimeoutMs, static_cast<long>(connect_timeout_cap_ms));

    const auto & clone = single_attempt_clients.emplace(cache_key, base->cloneWithConfigurationOverride(cfg)).first->second;

    /// A fresh clone starts with request processing enabled regardless of the main client's state, so
    /// one built after shutdown() must be disabled to match it (see the comment on shutdown() for what
    /// that flag does and does not do).
    if (single_attempt_clients_disabled)
        const_cast<S3::Client &>(*clone).DisableRequestProcessing();

    return clone;
}

bool S3ObjectStorage::hasSingleAttemptClientForTest(
    uint64_t request_timeout_ms, uint64_t connect_timeout_cap_ms, bool disable_adaptive_timeouts) const
{
    std::lock_guard lock(single_attempt_client_mutex);
    return single_attempt_clients.contains(std::make_tuple(request_timeout_ms, connect_timeout_cap_ms, disable_adaptive_timeouts));
}

std::shared_ptr<const S3::Client> S3ObjectStorage::clientForRetryProfile(const ObjectStorageControlRequest & request) const
{
    /// getSingleAttemptClient is only invoked when actually selected, so an ordinary request never
    /// pays for building or locking the clone.
    /// The clone keeps the disk's adaptive timeouts: the caller reissues these requests itself and numbers
    /// its reissues, and the HTTP client gives attempt 2 onwards the configured timeouts.
    if (request.profile == ObjectStorageRetryProfile::SingleAttempt)
        return getSingleAttemptClient(request.attempt_timeout_ms, request.connect_timeout_cap_ms);
    return client.get();
}

std::shared_ptr<const S3::Client> S3ObjectStorage::objectCreationClient(const WriteSettings & write_settings) const
{
    if (!write_settings.object_storage_single_attempt_object_creation)
        return nullptr;
    /// The creating request has no second attempt, so it must not run under the first-attempt timeouts.
    return getSingleAttemptClient(
        write_settings.object_storage_attempt_timeout_ms, write_settings.object_storage_connect_timeout_cap_ms,
        /*disable_adaptive_timeouts=*/true);
}

bool S3ObjectStorage::tryRefreshCredentialsViaCallback()
{
    fiu_do_on(FailPoints::object_storage_force_refresh_callback_success, { return true; });

    if (!credentials_refresh_callback)
        return false;
    auto new_client = credentials_refresh_callback();
    if (!new_client)
        return false;
    client.set(std::move(new_client));
    return true;
}
}

#endif
