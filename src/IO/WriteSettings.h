#pragma once

#include <Common/IThrottler.h>
#include <Common/Scheduler/ResourceLink.h>
#include <Core/Types.h>
#if ENABLE_DISTRIBUTED_CACHE
#include <IO/DistributedCacheSettings.h>
#endif
#include <IO/ObjectStorageRequestMode.h>
#include <IO/ObjectStorageRequestProfile.h>

#include <optional>

namespace DB
{

/// Per-copy transport requirement, resolved by the object storage that executes the copy.
/// `NativeOnly` requires a provider-native same-store copy and forbids a client-side fallback.
enum class ObjectStorageCopyMode : uint8_t
{
    Default,
    NativeOnly,
};

/// Settings to be passed to IDisk::writeFile()
struct WriteSettings
{
    /// Bandwidth throttler to use during writing
    ThrottlerPtr remote_throttler;
    ThrottlerPtr local_throttler;

    IOSchedulingSettings io_scheduling;

    /// Filesystem cache settings
    bool enable_filesystem_cache_on_write_operations = false;
    bool enable_filesystem_cache_log = false;
    bool throw_on_error_from_cache = false;
    size_t filesystem_cache_reserve_space_wait_lock_timeout_milliseconds = 1000;

    bool s3_allow_parallel_part_upload = true;
    /// Overrides S3RequestSetting::check_objects_after_upload for this write (nullopt = no
    /// override). A writer whose key can legitimately be replaced by a concurrent conditional PUT
    /// between this upload and the check's HEAD sets `false`: otherwise the size comparison
    /// false-positives ("it's a bug in S3") under normal contention. Integrity for such a key comes
    /// from the conditional PUT outcome and token, not a recheck.
    std::optional<bool> s3_check_objects_after_upload_override;
    bool azure_allow_parallel_part_upload = true;

    bool use_adaptive_write_buffer = false;
    size_t adaptive_write_buffer_initial_size = 16 * 1024;

    bool write_through_distributed_cache = false;
#if ENABLE_DISTRIBUTED_CACHE
    DistributedCacheSettings distributed_cache_settings;
#endif

    bool is_initial_access_check = false;

    /// A requested compare-and-swap. Honoured only by S3-like object storages; a storage that cannot
    /// express the condition must refuse the write, never perform it unconditionally.
    std::string object_storage_write_if_none_match;
    std::string object_storage_write_if_match;

    /// The caller handles a failed condition of this write. `WriteBufferFromS3` still throws, but:
    /// - a 412 to this write skips `S3WriteRequestsErrors` and `DiskS3WriteRequestsErrors` by status, method and header alone;
    /// - `system.errors` (`S3_ERROR`) and `WriteBufferFromS3RequestsErrors` are skipped only when the body names
    ///   `PreconditionFailed`, or for a 404 `NoSuchKey` to an `If-Match` write.
    /// So a 412 with an unparsable body skips the request counters and counts in the other two. Every other answer counts
    /// everywhere, including a `NoSuchKey` to an `If-None-Match` write and any answer to a write without this flag.
    bool object_storage_write_condition_failure_is_expected = false;

    /// Store a file of at most this many bytes inline in its metadata instead of uploading a blob.
    /// 0 disables. Honored only by metadata storages that support inline data.
    size_t inline_file_max_bytes = 0;

    /// A conditional write on a generation-token store (GCS) must never take the multipart path:
    /// GCS enforces no preconditions on CompleteMultipartUpload (measured 2026-07-03). The size
    /// ceiling for this write comes from the object storage's own `gcs_max_conditional_put_bytes`.
    bool s3_force_single_part_upload = false;

    /// Overrides S3RequestSetting::max_unexpected_write_error_retries (default 4) for this write.
    /// WriteBufferFromS3::makeSinglepartUpload/completeMultipartUpload run their OWN retry loop above
    /// the S3 client that reissues the identical request (WITH its If-None-Match/If-Match condition)
    /// on a NO_SUCH_KEY response — a second retry-affecting layer a client-level profile override does
    /// not reach. A conditional write that must not retry at that layer either sets this to 1 for
    /// exactly one attempt. 0 = no override.
    size_t s3_max_unexpected_write_error_retries_override = 0;

    /// Never resend the object-creating request (`PutObject`, `CopyObject`, `CompleteMultipartUpload`) after an
    /// ambiguous outcome: it runs with adaptive timeouts off, and the `NO_SUCH_KEY` loops make one request.
    /// Resends after a definite refusal and part retries stay. A copy must use `ObjectStorageCopyMode::NativeOnly`.
    /// Honoured by `S3ObjectStorage` only.
    bool object_storage_single_attempt_object_creation = false;

    /// Selects the retry profile the object storage should execute this write under; see
    /// ObjectStorageRetryProfile.
    ObjectStorageRetryProfile object_storage_retry_profile = ObjectStorageRetryProfile::Default;

    /// Request timeout (send/receive inactivity bound) for the single-attempt client selected by
    /// `object_storage_retry_profile == SingleAttempt`. 0 = the storage's configured timeout.
    uint64_t object_storage_attempt_timeout_ms = 0;

    /// The cap the single-attempt client's clone puts on one TCP connect and again on one TLS
    /// handshake, frozen by the mount at open; see `CasRequestBudget::attemptEnvelopeMs`. 0 = no cap.
    uint64_t object_storage_connect_timeout_cap_ms = 0;

    /// The caller's own attempt number for the request built from these settings, 1-based; 0 leaves the
    /// buffer's own numbering. A caller reissuing this write passes its count so the HTTP client sees
    /// attempt ≥ 2.
    size_t object_storage_attempt_number = 0;

    /// Selects the transport requirement for an object storage copy; see `ObjectStorageCopyMode`.
    ObjectStorageCopyMode object_storage_copy_mode = ObjectStorageCopyMode::Default;

    /// Selects the object storage request mode this write should carry; see ObjectStorageRequestMode.
    ObjectStorageRequestMode object_storage_request_mode = ObjectStorageRequestMode::Default;

    bool operator==(const WriteSettings & other) const = default;
};

WriteSettings getWriteSettings();

WriteSettings getWriteSettingsForMetadata();
}
