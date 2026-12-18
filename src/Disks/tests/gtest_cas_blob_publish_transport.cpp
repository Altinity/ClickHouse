#include <gtest/gtest.h>

#include "config.h"

#if USE_AWS_S3

#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasFence.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasObjectStorageBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasRequests.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasInMemoryBackend.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Formats/CasBlobEnvelopeFormat.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPartWriteTxn.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Pool/CasPool.h>
#include <Disks/tests/S3ObjectCreationTestStorage.h>
#include <Disks/tests/cas_test_helpers.h>
#include <IO/ReadBufferFromMemory.h>
#include <IO/ReadBufferFromString.h>
#include <IO/S3/tests/CountingS3Server.h>
#include <Common/CurrentThread.h>
#include <Common/MemoryTracker.h>
#include <Common/ProfileEvents.h>
#include <Common/ThreadStatus.h>
#include <Common/scope_guard_safe.h>
#include <Common/tests/gtest_global_context.h>

#include <algorithm>
#include <atomic>
#include <exception>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

/// Blob publication must put every object-creating request (`PutObject`, `CopyObject`,
/// `CompleteMultipartUpload`) on the wire at most once. These tests drive the backend's `publish`
/// against a counting S3 server whose client retries, as a disk's client does.

namespace ProfileEvents
{
extern const Event CASBlobPublishAttemptFailed;
}

namespace DB::ErrorCodes
{
extern const int S3_ERROR;
}

using CountingS3::CountingS3Server;
using CountingS3::Verb;
using S3ObjectCreationTestStorage::forceOnePartMultipart;
using S3ObjectCreationTestStorage::makeRetryingStorage;
using S3ObjectCreationTestStorage::thrownCode;

namespace
{

std::shared_ptr<DB::Cas::ObjectStorageBackend> nativeBackend(DB::ObjectStoragePtr storage)
{
    return std::make_shared<DB::Cas::ObjectStorageBackend>(
        std::move(storage), DB::Cas::ObjectStorageBackend::Mode::Native,
        /*single_attempt_control_plane_=*/true, /*attempt_timeout_ms_=*/5000, /*connect_timeout_cap_ms_=*/5000);
}

DB::Cas::BlobPublishRequest streamingPublication()
{
    return DB::Cas::BlobPublishRequest{
        .destination_key = "blob",
        .publication = DB::Cas::StreamingBlobPublication{
            .payload_size = 100,
            .fresh_envelope = "envelope",
            .open_payload = []
            {
                return std::make_unique<DB::ReadBufferFromOwnString>(std::string(100, 'p'));
            },
            .expected_ref = DB::Cas::tests::idOf(std::string(100, 'p'))}};
}

/// One engine attempt of the backend's blob publication, so every counted request comes from below it.
void publishOnce(const DB::ObjectStoragePtr & storage, const DB::Cas::BlobPublishRequest & request)
{
    DB::Cas::CasRequests requests(DB::Cas::BackendPtr(nativeBackend(storage)), DB::Cas::Fence::open(), {}, {}, nullptr, DB::Cas::kDefaultRequestWindowMs);
    auto op = requests.admit();
    op.publish(request, DB::Cas::Retry::once());
}

}

/// A lost `CompleteMultipartUpload` is not resent by the transport.
TEST(CASBlobPublishTransport, LostCompleteIsOneWireRequest)
{
    (void)getContext();
    CountingS3Server server(CountingS3::dropping(Verb::CompleteMultipartUpload));
    auto storage = makeRetryingStorage(server.getUrl(), forceOnePartMultipart);

    EXPECT_EQ(thrownCode([&] { publishOnce(storage, streamingPublication()); }), DB::ErrorCodes::S3_ERROR);
    EXPECT_EQ(server.count(Verb::CompleteMultipartUpload), 1u);
}

namespace
{

/// The control plane in memory, the blob bodies on a real `S3ObjectStorage`: the writer's blob `HEAD` and
/// its publication go through the S3 transport, so the publication loop sees the transport's failures.
class S3BlobBodiesBackend final : public DB::Cas::InMemoryBackend
{
public:
    using InMemoryBackend::head;

    explicit S3BlobBodiesBackend(std::shared_ptr<DB::Cas::ObjectStorageBackend> blob_bodies_) : blob_bodies(std::move(blob_bodies_)) {}

    std::optional<RawMeta> head(const String & key, DB::Cas::TransportAccess & access) override
    {
        if (key.contains("/blobs/") && !key.ends_with(".meta"))
            return blob_bodies->head(key, access);
        return InMemoryBackend::head(key, access);
    }

    void publish(const DB::Cas::BlobPublishRequest & request, DB::Cas::TransportAccess & access) override
    {
        blob_bodies->publish(request, access);
    }

private:
    std::shared_ptr<DB::Cas::ObjectStorageBackend> blob_bodies;
};

DB::Cas::PoolPtr openPool(const std::string & endpoint)
{
    auto backend = std::make_shared<S3BlobBodiesBackend>(nativeBackend(makeRetryingStorage(endpoint)));
    auto pool = DB::Cas::Pool::open(backend, DB::Cas::PoolConfig{.pool_prefix = "p", .server_root_id = "test"});
    /// The publication loop paces its attempts on the engine's clock; a virtual one skips the backoff.
    auto now = std::make_shared<std::atomic<uint64_t>>(0);
    pool->mountRequests().setNowFnForTest([now] { return now->load(); });
    pool->mountRequests().setSleepFnForTest([now](uint64_t ms) { now->fetch_add(ms + 1); });
    return pool;
}

/// Stages a one-blob part for `payload` and returns its build, ready for `putBlob`.
DB::Cas::PartWriteTxnPtr startBuild(const DB::Cas::PoolPtr & pool, const std::string & payload)
{
    const DB::Cas::RootNamespace ns{"srv/tbl"};
    DB::Cas::PartWriteInfo info;
    info.intended_ref = ns.string() + "/part";
    auto build = pool->beginPartWrite(info);

    DB::Cas::ManifestEntry entry;
    entry.path = "a.bin";
    entry.placement = DB::Cas::EntryPlacement::Blob;
    entry.ref = DB::Cas::tests::idOf(payload);
    entry.blob_size = payload.size();
    build->precommitAdd(ns, "part", build->stageManifest({entry}));
    return build;
}

std::string s3Path(const std::string & key)
{
    return "/test-bucket/" + key;
}

/// The requests of `verb` to `path`, in arrival order.
std::vector<CountingS3::Request> requestsTo(const CountingS3::ObjectStore & store, Verb verb, const std::string & path)
{
    std::vector<CountingS3::Request> matching;
    for (auto & request : store.journal())
        if (request.verb == verb && request.path == path)
            matching.push_back(std::move(request));
    return matching;
}

/// Whether a `HEAD` of `path` arrived between the first and the second creating request to it.
bool observedBetweenCreations(const CountingS3::ObjectStore & store, const std::string & path)
{
    int creations = 0;
    bool observed = false;
    for (const auto & request : store.journal())
    {
        if (request.path != path)
            continue;
        if (request.verb == Verb::PutObject || request.verb == Verb::CopyObject)
            ++creations;
        else if (request.verb == Verb::HeadObject && creations == 1)
            observed = true;
    }
    return observed;
}

/// The first request of `verb` reaches the store but is not applied, and its response is lost.
CountingS3::ObjectStore::FaultFn dropFirst(Verb verb)
{
    return [verb](const CountingS3::Request & request, Poco::Net::HTTPServerResponse &)
    {
        if (request.verb == verb && request.nth == 1)
            throw CountingS3::DropResponse();
        return false;
    };
}

CountingS3::ObjectStore::FaultFn dropFirstTwo(Verb verb)
{
    return [verb](const CountingS3::Request & request, Poco::Net::HTTPServerResponse &)
    {
        if (request.verb == verb && request.nth <= 2)
            throw CountingS3::DropResponse();
        return false;
    };
}

uint64_t failedPublicationAttempts()
{
    return ProfileEvents::global_counters[ProfileEvents::CASBlobPublishAttemptFailed];
}

}

/// A lost `PUT` is not resent by the transport: the writer observes the key again and publishes a new
/// envelope, so a late landing of the first one can never carry the second one's `incarnation_tag`.
TEST(CASBlobPublishTransport, LostPutIsRepublishedWithAFreshEnvelope)
{
    (void)getContext();
    CountingS3::ObjectStore store(dropFirst(Verb::PutObject));
    CountingS3Server server(store.responder());
    auto pool = openPool(server.getUrl());
    const std::string payload = "composition-payload";
    auto build = startBuild(pool, payload);
    const std::string path = s3Path(pool->layout().blobKey(DB::Cas::tests::idOf(payload)));
    const uint64_t failed_before = failedPublicationAttempts();

    DB::Cas::BlobSource source;
    source.size = payload.size();
    source.open = [payload] { return std::make_unique<DB::ReadBufferFromOwnString>(payload); };
    EXPECT_EQ(build->putBlob(DB::Cas::tests::idOf(payload), std::move(source)).size, payload.size());

    const auto puts = requestsTo(store, Verb::PutObject, path);
    ASSERT_EQ(puts.size(), 2u);
    EXPECT_TRUE(observedBetweenCreations(store, path)) << "the second publication must follow a new observation";
    const uint64_t object_size = pool->poolMeta().blob_header_len + payload.size();
    const auto first = DB::Cas::decodeEnvelopeHeader(puts[0].body, object_size, DB::Cas::ObjectKind::Blob);
    const auto second = DB::Cas::decodeEnvelopeHeader(puts[1].body, object_size, DB::Cas::ObjectKind::Blob);
    EXPECT_TRUE(first.incarnation_tag != second.incarnation_tag) << "the second publication resent the first envelope";
    EXPECT_EQ(store.get(path), puts[1].body);
    EXPECT_EQ(failedPublicationAttempts() - failed_before, 1u);
}

/// A single lost attempt is routine and the next one usually succeeds, so only a repeated failure is
/// worth a client-visible warning.
TEST(CASBlobPublishTransport, FirstFailedAttemptIsBelowWarning)
{
    (void)getContext();
    CountingS3::ObjectStore store(dropFirstTwo(Verb::PutObject));
    CountingS3Server server(store.responder());
    auto pool = openPool(server.getUrl());
    const std::string payload = "two-lost-puts-payload";
    auto build = startBuild(pool, payload);
    DB::Cas::tests::ScopedLogCapture capture("CasBlobPublishAttempt", "warning");

    DB::Cas::BlobSource source;
    source.size = payload.size();
    source.open = [payload] { return std::make_unique<DB::ReadBufferFromOwnString>(payload); };
    build->putBlob(DB::Cas::tests::idOf(payload), std::move(source));

    EXPECT_EQ(capture.count("failed, attempt 1 of"), 0u) << capture.captured();
    EXPECT_EQ(capture.count("failed, attempt 2 of"), 1u) << capture.captured();
}

/// A lost staged `CopyObject` is not resent: the staged copy is spent, so the retry streams.
TEST(CASBlobPublishTransport, LostStagedCopyIsRepublishedByStreaming)
{
    (void)getContext();
    CountingS3::ObjectStore store(dropFirst(Verb::CopyObject));
    CountingS3Server server(store.responder());
    auto pool = openPool(server.getUrl());
    const std::string payload = "staged-composition-payload";
    auto build = startBuild(pool, payload);
    const std::string path = s3Path(pool->layout().blobKey(DB::Cas::tests::idOf(payload)));
    const std::string staging_key = "p/staging/test/blob";
    const std::string staged_bytes = std::string(pool->poolMeta().blob_header_len, 'h') + payload;
    store.put(s3Path(staging_key), staged_bytes);

    DB::Cas::BlobSource source;
    source.size = payload.size();
    source.server_side_copy_from = staging_key;
    source.open = [payload] { return std::make_unique<DB::ReadBufferFromOwnString>(payload); };
    EXPECT_EQ(build->putBlob(DB::Cas::tests::idOf(payload), std::move(source)).size, payload.size());

    EXPECT_EQ(requestsTo(store, Verb::CopyObject, path).size(), 1u);
    EXPECT_EQ(requestsTo(store, Verb::PutObject, path).size(), 1u);
    EXPECT_TRUE(observedBetweenCreations(store, path)) << "the streamed publication must follow a new observation";
    const auto published = store.get(path);
    ASSERT_TRUE(published.has_value());
    EXPECT_NE(*published, staged_bytes);
    EXPECT_EQ(published->substr(pool->poolMeta().blob_header_len), payload);
}

namespace
{

/// The peak of what `fn` allocates, run on a thread of its own so nothing else is charged to the same tracker.
Int64 peakAllocatedBytes(const std::function<void()> & fn)
{
    Int64 peak = 0;
    std::exception_ptr error;
    std::thread measured([&]
    {
        DB::ThreadStatus thread_status;
        auto & thread_tracker = DB::CurrentThread::get().memory_tracker;
        MemoryTracker scope_tracker(&total_memory_tracker, VariableContext::Process, /*log_peak_memory_usage_in_destructor_=*/false);
        MemoryTracker * prev_parent = thread_tracker.getParent();
        const Int64 prev_untracked_limit = DB::CurrentThread::get().untracked_memory_limit;
        DB::CurrentThread::flushUntrackedMemory();
        SCOPE_EXIT_SAFE({
            DB::CurrentThread::flushUntrackedMemory();
            DB::CurrentThread::get().untracked_memory_limit = prev_untracked_limit;
            thread_tracker.setParent(prev_parent);
        });
        /// Smaller allocations would otherwise be batched below the default 4 MiB and never reach the tracker.
        DB::CurrentThread::get().untracked_memory_limit = 1;
        thread_tracker.setParent(&scope_tracker);
        try
        {
            fn();
        }
        catch (...)
        {
            error = std::current_exception();
        }
        DB::CurrentThread::flushUntrackedMemory();
        peak = scope_tracker.getPeak();
    });
    measured.join();
    if (error)
        std::rethrow_exception(error);
    return peak;
}

/// A publication of `envelope` + `payload` whose reader allocates nothing: the payload is read in place.
DB::Cas::BlobPublishRequest inPlacePublication(const std::string & key, const std::string & envelope,
                                              const std::shared_ptr<const std::string> & payload)
{
    return DB::Cas::BlobPublishRequest{
        .destination_key = key,
        .publication = DB::Cas::StreamingBlobPublication{
            .payload_size = payload->size(),
            .fresh_envelope = envelope,
            .open_payload = [payload] { return std::make_unique<DB::ReadBufferFromMemory>(payload->data(), payload->size()); },
            .expected_ref = DB::Cas::tests::idOf(*payload)}};
}

}

/// The S3 write buffer is sized to a small body. If the body filled it exactly, the buffer would double right before
/// the upload.
TEST(CASBlobPublishTransport, SmallBlobPublicationPeaksAtItsBodySize)
{
    (void)getContext();
    CountingS3::ObjectStore store;
    CountingS3Server server(store.responder());
    auto storage = makeRetryingStorage(server.getUrl());
    const std::string envelope = "envelope";
    /// The request, its headers and the HTTP exchange; smaller than any body measured here.
    constexpr Int64 overhead_allowance = 64 * 1024;

    /// The first publication builds the transport's clients and connection; only later ones are measured.
    publishOnce(storage, inPlacePublication("warm-up", envelope, std::make_shared<const std::string>(100, 'w')));

    for (const size_t body_size : {size_t{100} * 1024, size_t{900} * 1024})
    {
        SCOPED_TRACE(fmt::format("body_size={}", body_size));
        const std::string key = fmt::format("blob-{}", body_size);
        const auto payload = std::make_shared<const std::string>(body_size - envelope.size(), 'p');
        ASSERT_EQ(DB::Cas::blob_publication_detail::blobWriteBufferSize(body_size), body_size + 1)
            << "positive control: the write buffer is sized to the body, not to the default";

        const Int64 peak = peakAllocatedBytes([&] { publishOnce(storage, inPlacePublication(key, envelope, payload)); });

        EXPECT_LE(peak, static_cast<Int64>(body_size) + overhead_allowance);
        EXPECT_GE(peak, static_cast<Int64>(body_size)) << "positive control: the body's buffer was measured";
        EXPECT_EQ(store.get(s3Path(key)), envelope + *payload);
    }
}

namespace DB::ErrorCodes
{
extern const int CORRUPTED_DATA;
}

namespace
{

DB::Cas::BlobSource adoptingSource(const std::string & payload, const std::string & source_key)
{
    DB::Cas::BlobSource source;
    source.size = payload.size();
    source.adopt_from = source_key;
    return source;
}

}

TEST(CASBlobPublishTransport, RangedCopyPublishesTheSourceBehindAFreshEnvelope)
{
    (void)getContext();
    CountingS3::ObjectStore store;
    CountingS3Server server(store.responder());
    auto pool = openPool(server.getUrl());
    const std::string payload = "adopted-payload-bytes";
    auto build = startBuild(pool, payload);
    const std::string source_key = "plain/disk/object";
    store.put(s3Path(source_key), payload);
    const std::string path = s3Path(pool->layout().blobKey(DB::Cas::tests::idOf(payload)));

    EXPECT_EQ(build->putBlob(DB::Cas::tests::idOf(payload), adoptingSource(payload, source_key)).size, payload.size());

    const auto published = store.get(path);
    ASSERT_TRUE(published.has_value());
    const size_t header_len = pool->poolMeta().blob_header_len;
    ASSERT_EQ(published->size(), header_len + payload.size());
    EXPECT_EQ(published->substr(header_len), payload);
    EXPECT_EQ(requestsTo(store, Verb::PutObject, path).size(), 1u);
    EXPECT_EQ(requestsTo(store, Verb::CopyObject, path).size(), 0u);
}

TEST(CASBlobPublishTransport, RangedCopyOfAPresentBlobCopiesNothing)
{
    (void)getContext();
    CountingS3::ObjectStore store;
    CountingS3Server server(store.responder());
    auto pool = openPool(server.getUrl());
    const std::string payload = "already-present-payload";
    const std::string path = s3Path(pool->layout().blobKey(DB::Cas::tests::idOf(payload)));
    {
        auto first = startBuild(pool, payload);
        DB::Cas::BlobSource streamed;
        streamed.size = payload.size();
        streamed.open = [payload] { return std::make_unique<DB::ReadBufferFromOwnString>(payload); };
        first->putBlob(DB::Cas::tests::idOf(payload), std::move(streamed));
    }
    ASSERT_EQ(requestsTo(store, Verb::PutObject, path).size(), 1u);

    const std::string source_key = "plain/disk/object";
    store.put(s3Path(source_key), payload);
    auto second = startBuild(pool, payload);
    second->putBlob(DB::Cas::tests::idOf(payload), adoptingSource(payload, source_key));

    EXPECT_EQ(requestsTo(store, Verb::PutObject, path).size(), 1u);
    EXPECT_EQ(requestsTo(store, Verb::GetObject, s3Path(source_key)).size(), 0u) << "the source must not be read";
}

TEST(CASBlobPublishTransport, LostRangedCopyFailsInsteadOfStreamingTheSource)
{
    (void)getContext();
    CountingS3::ObjectStore store(dropFirst(Verb::PutObject));
    CountingS3Server server(store.responder());
    auto pool = openPool(server.getUrl());
    const std::string payload = "lost-ranged-copy-payload";
    auto build = startBuild(pool, payload);
    const std::string source_key = "plain/disk/object";
    store.put(s3Path(source_key), payload);
    const std::string path = s3Path(pool->layout().blobKey(DB::Cas::tests::idOf(payload)));

    EXPECT_NE(thrownCode([&] { build->putBlob(DB::Cas::tests::idOf(payload), adoptingSource(payload, source_key)); }), 0);
    EXPECT_EQ(requestsTo(store, Verb::PutObject, path).size(), 1u);
    EXPECT_FALSE(store.get(path).has_value());
}

TEST(CASBlobPublishTransport, RangedCopyOfASourceOfTheWrongSizeIsRefused)
{
    (void)getContext();
    CountingS3::ObjectStore store;
    CountingS3Server server(store.responder());
    auto pool = openPool(server.getUrl());
    const std::string payload = "declared-payload";
    auto build = startBuild(pool, payload);
    const std::string source_key = "plain/disk/object";
    store.put(s3Path(source_key), payload + "-longer");
    const std::string path = s3Path(pool->layout().blobKey(DB::Cas::tests::idOf(payload)));

    EXPECT_EQ(
        thrownCode([&] { build->putBlob(DB::Cas::tests::idOf(payload), adoptingSource(payload, source_key)); }),
        DB::ErrorCodes::CORRUPTED_DATA);
    EXPECT_EQ(requestsTo(store, Verb::PutObject, path).size(), 0u);
}

TEST(CASBlobPublishTransport, InMemoryRangedCopyIsEnvelopePlusSource)
{
    auto backend = std::make_shared<DB::Cas::InMemoryBackend>();
    DB::Cas::tests::OperationForTest op(backend);
    (*op).create("source", "source-bytes", DB::Cas::Retry::once());

    (*op).publish(
        DB::Cas::BlobPublishRequest{"blob", DB::Cas::RangedCopyBlobPublication{"source", 12, "envelope", {}}},
        DB::Cas::Retry::once());
    const auto published = (*op).read("blob", DB::Cas::Retry::once());
    ASSERT_TRUE(published.has_value());
    EXPECT_EQ(published->bytes, "envelopesource-bytes");

    EXPECT_EQ(
        thrownCode(
            [&]
            {
                (*op).publish(
                    DB::Cas::BlobPublishRequest{"other", DB::Cas::RangedCopyBlobPublication{"source", 13, "envelope", {}}},
                    DB::Cas::Retry::once());
            }),
        DB::ErrorCodes::CORRUPTED_DATA);
    EXPECT_FALSE((*op).read("other", DB::Cas::Retry::once()).has_value());
}

#endif
