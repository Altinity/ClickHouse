#include <gtest/gtest.h>

#include "config.h"

#if USE_AWS_S3

#include <Disks/tests/S3ObjectCreationTestStorage.h>
#include <IO/ReadBufferFromString.h>
#include <IO/S3/copyS3File.h>
#include <IO/S3/tests/CountingS3Server.h>
#include <IO/S3Settings.h>
#include <Common/Exception.h>
#include <Common/tests/gtest_global_context.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace DB::ErrorCodes
{
extern const int S3_ERROR;
}

namespace DB::S3RequestSetting
{
extern const S3RequestSettingsUInt64 max_part_number;
extern const S3RequestSettingsUInt64 min_upload_part_size;
extern const S3RequestSettingsBool allow_multipart_copy;
}

using CountingS3::CountingS3Server;
using CountingS3::Verb;
using S3ObjectCreationTestStorage::makeRetryingStorage;
using S3ObjectCreationTestStorage::thrownCode;

namespace
{

constexpr size_t kMiB = 1024 * 1024;

std::string randomBytes(size_t size)
{
    std::mt19937_64 generator(size);
    std::string data(size, '\0');
    for (auto & byte : data)
        byte = static_cast<char>(generator());
    return data;
}

class MultipartStore
{
public:
    using Fault = std::function<bool(const CountingS3::Request &, Poco::Net::HTTPServerResponse &)>;

    explicit MultipartStore(Fault fault_ = {}) : fault(std::move(fault_)) {}

    CountingS3::Responder responder()
    {
        return [this](const CountingS3::Request & request, Poco::Net::HTTPServerResponse & response) { respond(request, response); };
    }

    void put(const std::string & path, std::string body)
    {
        std::lock_guard lock(mutex);
        objects[path] = std::move(body);
    }

    std::optional<std::string> get(const std::string & path) const
    {
        std::lock_guard lock(mutex);
        if (auto it = objects.find(path); it != objects.end())
            return it->second;
        return std::nullopt;
    }

    size_t openUploads() const
    {
        std::lock_guard lock(mutex);
        return uploads.size();
    }

    size_t aborted() const { return aborted_uploads.load(); }

    std::vector<std::string> copyRanges() const
    {
        std::lock_guard lock(mutex);
        return ranges;
    }

    std::vector<size_t> partSizes() const
    {
        std::lock_guard lock(mutex);
        return sizes;
    }

private:
    static std::string queryParameter(const CountingS3::Request & request, const std::string & name)
    {
        for (const auto & [key, value] : request.query)
            if (key == name)
                return value;
        return {};
    }

    static std::string header(const CountingS3::Request & request, const std::string & name)
    {
        for (const auto & [key, value] : request.headers)
        {
            std::string lowered = key;
            std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char c) { return std::tolower(c); });
            if (lowered == name)
                return value;
        }
        return {};
    }

    void respond(const CountingS3::Request & request, Poco::Net::HTTPServerResponse & response)
    {
        if (fault && fault(request, response))
            return;

        switch (request.verb)
        {
            case Verb::PutObject:
                put(request.path, request.body);
                break;
            case Verb::CreateMultipartUpload:
            {
                std::lock_guard lock(mutex);
                const auto id = "upload-" + std::to_string(++next_upload);
                uploads[id] = {};
                CountingS3::sendXml(
                    response,
                    Poco::Net::HTTPResponse::HTTP_OK,
                    "<?xml version=\"1.0\" encoding=\"UTF-8\"?><InitiateMultipartUploadResult><Bucket>test-bucket</Bucket>"
                    "<Key>key</Key><UploadId>" + id + "</UploadId></InitiateMultipartUploadResult>");
                return;
            }
            case Verb::UploadPart:
            {
                std::lock_guard lock(mutex);
                uploads[queryParameter(request, "uploadId")][std::stoi(queryParameter(request, "partNumber"))] = request.body;
                sizes.push_back(request.body.size());
                break;
            }
            case Verb::UploadPartCopy:
            {
                std::string source = header(request, "x-amz-copy-source");
                if (!source.empty() && source.front() == '/')
                    source.erase(0, 1);
                const auto range = header(request, "x-amz-copy-source-range");
                size_t begin = 0;
                size_t end = 0;
                if (sscanf(range.c_str(), "bytes=%zu-%zu", &begin, &end) != 2)
                    return CountingS3::sendError(response, Poco::Net::HTTPResponse::HTTP_BAD_REQUEST, "InvalidArgument");

                std::lock_guard lock(mutex);
                auto it = objects.find("/" + source);
                if (it == objects.end() || end >= it->second.size())
                    return CountingS3::sendError(response, Poco::Net::HTTPResponse::HTTP_BAD_REQUEST, "InvalidRequest");
                ranges.push_back(range);
                auto part = it->second.substr(begin, end - begin + 1);
                sizes.push_back(part.size());
                uploads[queryParameter(request, "uploadId")][std::stoi(queryParameter(request, "partNumber"))] = std::move(part);
                break;
            }
            case Verb::CompleteMultipartUpload:
            {
                std::lock_guard lock(mutex);
                auto upload = uploads.find(queryParameter(request, "uploadId"));
                if (upload == uploads.end())
                    return CountingS3::sendError(response, Poco::Net::HTTPResponse::HTTP_NOT_FOUND, "NoSuchUpload");
                std::string assembled;
                for (const auto & [number, body] : upload->second)
                    assembled += body;
                objects[request.path] = std::move(assembled);
                uploads.erase(upload);
                break;
            }
            case Verb::AbortMultipartUpload:
            {
                std::lock_guard lock(mutex);
                uploads.erase(queryParameter(request, "uploadId"));
                ++aborted_uploads;
                break;
            }
            default:
                break;
        }
        CountingS3::answerOk(request.verb, response);
    }

    Fault fault;
    mutable std::mutex mutex;
    std::map<std::string, std::string> objects;
    std::map<std::string, std::map<int, std::string>> uploads;
    std::vector<std::string> ranges;
    std::vector<size_t> sizes;
    std::atomic<size_t> aborted_uploads = 0;
    size_t next_upload = 0;
};

struct Fixture
{
    explicit Fixture(MultipartStore::Fault fault = {}, const std::function<void(DB::S3Settings &)> & adjust = {})
        : store(std::move(fault)), server(store.responder()), storage(makeRetryingStorage(server.getUrl(), adjust))
    {
    }

    void copy(
        const std::string & source,
        const std::string & prefix,
        const std::function<void()> & stop_check = {},
        const std::string & dest_key = "dest")
    {
        store.put("/test-bucket/source", source);
        DB::copyS3FileWithPrefix(
            storage->getS3StorageClient(),
            "test-bucket",
            "source",
            source.size(),
            prefix,
            dest_key,
            storage->getS3Settings().request_settings,
            /*blob_storage_log=*/nullptr,
            /*schedule=*/{},
            [&source] { return std::make_unique<DB::ReadBufferFromOwnString>(source); },
            storage->getSingleAttemptClient(0),
            stop_check);
    }

    MultipartStore store;
    CountingS3Server server;
    std::shared_ptr<DB::S3ObjectStorage> storage;
};

std::string headerOf(size_t size)
{
    return std::string(size, '\xAB');
}

}

TEST(CopyS3FileWithPrefix, TinySourceIsOnePutWithPrefix)
{
    (void)getContext();
    Fixture fixture;
    const auto source = randomBytes(1000);
    fixture.copy(source, headerOf(256));

    EXPECT_EQ(fixture.store.get("/test-bucket/dest"), headerOf(256) + source);
    EXPECT_EQ(fixture.server.count(Verb::CreateMultipartUpload), 0u);
    EXPECT_EQ(fixture.server.count(Verb::UploadPartCopy), 0u);
}

TEST(CopyS3FileWithPrefix, EmptySourceIsPrefixOnly)
{
    (void)getContext();
    Fixture fixture;
    fixture.copy("", headerOf(256));
    EXPECT_EQ(fixture.store.get("/test-bucket/dest"), headerOf(256));
}

TEST(CopyS3FileWithPrefix, SourceAtFiveMiBBoundaryIsOnePut)
{
    (void)getContext();
    Fixture fixture;
    const auto source = randomBytes(5 * kMiB);
    fixture.copy(source, headerOf(256));

    EXPECT_EQ(fixture.store.get("/test-bucket/dest"), headerOf(256) + source);
    EXPECT_EQ(fixture.server.count(Verb::PutObject), 1u);
    EXPECT_EQ(fixture.server.count(Verb::CreateMultipartUpload), 0u);
}

TEST(CopyS3FileWithPrefix, JustAboveFiveMiBUsesHeadPartAndOneTinyCopy)
{
    (void)getContext();
    Fixture fixture;
    const auto source = randomBytes(5 * kMiB + 1);
    fixture.copy(source, headerOf(256));

    EXPECT_EQ(fixture.store.get("/test-bucket/dest"), headerOf(256) + source);
    EXPECT_EQ(fixture.server.count(Verb::UploadPart), 1u);
    EXPECT_EQ(fixture.server.count(Verb::UploadPartCopy), 1u);
    EXPECT_EQ(fixture.server.count(Verb::CompleteMultipartUpload), 1u);

    const auto sizes = fixture.store.partSizes();
    ASSERT_EQ(sizes.size(), 2u);
    EXPECT_EQ(sizes[0], 5 * kMiB) << "the first part carries the prefix and is exactly the S3 minimum";
    EXPECT_EQ(sizes[1], 257u);
    EXPECT_EQ(fixture.store.copyRanges(), std::vector<std::string>{"bytes=" + std::to_string(5 * kMiB - 256) + "-" + std::to_string(5 * kMiB)});
}

TEST(CopyS3FileWithPrefix, LargeSourceIsRangedCopiesOfNormalPartSize)
{
    (void)getContext();
    Fixture fixture(
        {},
        [](DB::S3Settings & settings)
        { settings.request_settings[DB::S3RequestSetting::min_upload_part_size] = 5 * kMiB; });
    const auto source = randomBytes(20 * kMiB + 12345);
    fixture.copy(source, headerOf(256));

    EXPECT_EQ(fixture.store.get("/test-bucket/dest"), headerOf(256) + source);
    EXPECT_EQ(fixture.server.count(Verb::UploadPart), 1u);
    EXPECT_EQ(fixture.server.count(Verb::UploadPartCopy), 4u);

    const auto ranges = fixture.store.copyRanges();
    ASSERT_EQ(ranges.size(), 4u);
    EXPECT_EQ(ranges.front(), "bytes=" + std::to_string(5 * kMiB - 256) + "-" + std::to_string(10 * kMiB - 257));
    EXPECT_EQ(ranges.back(), "bytes=" + std::to_string(20 * kMiB - 256) + "-" + std::to_string(20 * kMiB + 12344));
}

TEST(CopyS3FileWithPrefix, PartSizeScalesUnderPartNumberCap)
{
    (void)getContext();
    Fixture fixture(
        {},
        [](DB::S3Settings & settings)
        {
            settings.request_settings[DB::S3RequestSetting::min_upload_part_size] = 1 * kMiB;
            settings.request_settings[DB::S3RequestSetting::max_part_number] = 4;
        });
    const auto source = randomBytes(30 * kMiB);
    fixture.copy(source, headerOf(256));

    EXPECT_EQ(fixture.store.get("/test-bucket/dest"), headerOf(256) + source);
    EXPECT_EQ(fixture.server.count(Verb::UploadPart), 1u);
    EXPECT_EQ(fixture.server.count(Verb::UploadPartCopy), 3u) << "one part is reserved for the prefixed head";
}

TEST(CopyS3FileWithPrefix, FailedCopyAbortsUploadAndLeavesNoObject)
{
    (void)getContext();
    Fixture fixture(
        [](const CountingS3::Request & request, Poco::Net::HTTPServerResponse & response)
        {
            if (request.verb != Verb::UploadPartCopy)
                return false;
            CountingS3::sendError(response, Poco::Net::HTTPResponse::HTTP_BAD_REQUEST, "InvalidRequest");
            return true;
        });
    const auto source = randomBytes(12 * kMiB);

    EXPECT_EQ(thrownCode([&] { fixture.copy(source, headerOf(256)); }), DB::ErrorCodes::S3_ERROR);
    EXPECT_EQ(fixture.store.aborted(), 1u);
    EXPECT_EQ(fixture.store.openUploads(), 0u);
    EXPECT_FALSE(fixture.store.get("/test-bucket/dest").has_value());
    EXPECT_EQ(fixture.server.count(Verb::CompleteMultipartUpload), 0u);
}

TEST(CopyS3FileWithPrefix, CreationRequestsAreSentOnceOnADroppedResponse)
{
    (void)getContext();
    Fixture fixture(
        [](const CountingS3::Request & request, Poco::Net::HTTPServerResponse &)
        {
            if (request.verb == Verb::UploadPartCopy)
                throw CountingS3::DropResponse();
            return false;
        });
    const auto source = randomBytes(12 * kMiB);

    EXPECT_NE(thrownCode([&] { fixture.copy(source, headerOf(256)); }), 0);
    EXPECT_EQ(fixture.server.count(Verb::UploadPartCopy), 1u) << "a single-attempt client must not resend";
    EXPECT_EQ(fixture.store.aborted(), 1u);
}

TEST(CopyS3FileWithPrefix, StopCheckCancelsBetweenPartsAndAborts)
{
    (void)getContext();
    Fixture fixture(
        {},
        [](DB::S3Settings & settings)
        { settings.request_settings[DB::S3RequestSetting::min_upload_part_size] = 5 * kMiB; });
    const auto source = randomBytes(30 * kMiB);

    std::atomic<size_t> calls = 0;
    const auto stop_check = [&]
    {
        if (++calls == 3)
            throw DB::Exception(DB::ErrorCodes::S3_ERROR, "stop requested");
    };

    EXPECT_EQ(thrownCode([&] { fixture.copy(source, headerOf(256), stop_check); }), DB::ErrorCodes::S3_ERROR);
    EXPECT_EQ(fixture.server.count(Verb::UploadPartCopy), 1u);
    EXPECT_EQ(fixture.store.aborted(), 1u);
    EXPECT_FALSE(fixture.store.get("/test-bucket/dest").has_value());
}

TEST(CopyS3FileWithPrefix, MultipartCopyDisabledFailsInsteadOfStreaming)
{
    (void)getContext();
    Fixture fixture(
        {},
        [](DB::S3Settings & settings) { settings.request_settings[DB::S3RequestSetting::allow_multipart_copy] = false; });
    const auto source = randomBytes(8 * kMiB);

    EXPECT_NE(thrownCode([&] { fixture.copy(source, headerOf(256)); }), 0);
    EXPECT_EQ(fixture.server.count(Verb::CreateMultipartUpload), 0u);
    EXPECT_EQ(fixture.server.count(Verb::PutObject), 0u);
}

#endif
