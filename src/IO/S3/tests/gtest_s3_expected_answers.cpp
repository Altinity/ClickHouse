#include <gtest/gtest.h>

#include "config.h"

#if USE_AWS_S3

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <istream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <Poco/Exception.h>
#include <Poco/NullStream.h>
#include <Poco/StreamChannel.h>
#include <Poco/StreamCopier.h>
#include <Poco/Timespan.h>
#include <Poco/Net/HTTPRequestHandler.h>
#include <Poco/Net/HTTPRequestHandlerFactory.h>
#include <Poco/Net/HTTPServerConnection.h>
#include <Poco/Net/HTTPServerParams.h>
#include <Poco/Net/HTTPServerRequest.h>
#include <Poco/Net/HTTPServerResponse.h>
#include <Poco/Net/ServerSocket.h>
#include <Poco/Net/SocketAddress.h>
#include <Poco/Net/StreamSocket.h>

#include <aws/core/auth/AWSCredentialsProvider.h>
#include <aws/core/http/HttpClientFactory.h>
#include <aws/core/utils/stream/ResponseStream.h>

#include <Common/ErrorCodes.h>
#include <Common/HTTPConnectionPool.h>
#include <Common/ProfileEvents.h>
#include <Common/CurrentMetrics.h>
#include <Common/RemoteHostFilter.h>
#include <Common/ThreadPool.h>
#include <Common/setThreadName.h>
#include <Common/threadPoolCallbackRunner.h>
#include <Common/tests/gtest_global_context.h>
#include <Disks/DiskObjectStorage/MetadataStorages/ContentAddressed/Backend/CasObjectStorageBackend.h>
#include <Disks/DiskObjectStorage/ObjectStorages/S3/S3ObjectStorage.h>
#include <Disks/tests/cas_test_helpers.h>
#include <IO/Expect404ResponseScope.h>
#include <IO/ReadBufferFromS3.h>
#include <IO/ReadHelpers.h>
#include <IO/ReadSettings.h>
#include <IO/S3/Client.h>
#include <IO/S3/Credentials.h>
#include <IO/S3/PocoHTTPClient.h>
#include <IO/S3/Requests.h>
#include <IO/S3/getObjectInfo.h>
#include <IO/S3Common.h>
#include <IO/S3RequestSettings.h>
#include <IO/WriteBufferFromS3.h>
#include <IO/WriteSettings.h>
#include <Core/Defines.h>

namespace CurrentMetrics
{
    extern const Metric LocalThread;
    extern const Metric LocalThreadActive;
    extern const Metric LocalThreadScheduled;
}

namespace CurrentMetrics
{
    extern const Metric DiskS3NoSuchKeyErrors;
}

namespace ProfileEvents
{
    extern const Event S3ReadRequestsErrors;
    extern const Event S3ReadRequestsThrottling;
    extern const Event S3WriteRequestsErrors;
    extern const Event S3WriteRequestsThrottling;
    extern const Event DiskS3ReadRequestsErrors;
    extern const Event DiskS3WriteRequestsErrors;
    extern const Event ReadBufferFromS3RequestsErrors;
    extern const Event WriteBufferFromS3RequestsErrors;
}

namespace DB::ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int S3_ERROR;
    extern const int S3_OBJECT_CHANGED_DURING_READ;
}

namespace DB::S3RequestSetting
{
    extern const S3RequestSettingsUInt64 max_single_part_upload_size;
    extern const S3RequestSettingsUInt64 max_single_read_retries;
    extern const S3RequestSettingsUInt64 max_unexpected_write_error_retries;
}

namespace
{

struct ScriptedAnswer
{
    int status;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
    /// Promise one byte more than `body` and hold the connection until `releaseStalls`, so the client times out
    /// while it reads the answer.
    bool stall_body = false;
    /// Runs on the server thread when the request that gets this answer arrives, before the answer is sent.
    std::function<void()> on_request = nullptr;
};

/// Answers non-HEAD requests from a fixed script, in order. HEAD requests get the statuses of `head_statuses` in order,
/// then 404, so a probe for an object (upstream's idempotency-id check after a `PreconditionFailed`) finds nothing.
/// One thread accepts and serves connections one at a time; keep-alive is off, so each carries one request.
class ExpectedAnswersScriptServer
{
    struct State
    {
        mutable std::mutex mutex;
        std::vector<ScriptedAnswer> script;
        size_t next = 0;
        size_t head_requests = 0;
        std::vector<int> head_statuses;
        bool overran = false;
        std::string accept_error;
        std::vector<std::string> methods;
        std::vector<std::string> all_methods;
        std::condition_variable stall_released;
        bool stalls_released = false;
    };

    class Handler : public Poco::Net::HTTPRequestHandler
    {
    public:
        explicit Handler(std::shared_ptr<State> state_) : state(std::move(state_)) {}

        void handleRequest(Poco::Net::HTTPServerRequest & request, Poco::Net::HTTPServerResponse & response) override
        {
            /// Read the whole body before answering, so the client never sees a reset while still sending.
            Poco::NullOutputStream sink;
            Poco::StreamCopier::copyStream(request.stream(), sink);

            ScriptedAnswer answer;
            {
                std::lock_guard lock(state->mutex);
                state->all_methods.push_back(request.getMethod());
                if (request.getMethod() == Poco::Net::HTTPRequest::HTTP_HEAD)
                {
                    answer.status = state->head_requests < state->head_statuses.size()
                        ? state->head_statuses[state->head_requests]
                        : Poco::Net::HTTPResponse::HTTP_NOT_FOUND;
                    ++state->head_requests;
                }
                else
                {
                    state->methods.push_back(request.getMethod());
                    if (state->next < state->script.size())
                    {
                        answer = state->script[state->next++];
                    }
                    else
                    {
                        state->overran = true;
                        answer.status = Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR;
                        answer.body = "<Error><Code>InternalError</Code><Message>request past the end of the script</Message></Error>";
                    }
                }
            }

            if (answer.on_request)
                answer.on_request();

            response.setStatus(static_cast<Poco::Net::HTTPResponse::HTTPStatus>(answer.status));
            for (const auto & [name, value] : answer.headers)
                response.set(name, value);
            if (!answer.body.empty())
                response.setContentType("application/xml");
            response.setContentLength(static_cast<std::streamsize>(answer.body.size() + (answer.stall_body ? 1 : 0)));
            auto & out = response.send();
            if (request.getMethod() != Poco::Net::HTTPRequest::HTTP_HEAD)
                out << answer.body;
            out.flush();
            if (answer.stall_body)
            {
                std::unique_lock lock(state->mutex);
                state->stall_released.wait_for(lock, std::chrono::seconds(10), [this] { return state->stalls_released; });
            }
        }

    private:
        std::shared_ptr<State> state;
    };

    class HandlerFactory : public Poco::Net::HTTPRequestHandlerFactory
    {
    public:
        explicit HandlerFactory(std::shared_ptr<State> state_) : state(std::move(state_)) {}

        Poco::Net::HTTPRequestHandler * createRequestHandler(const Poco::Net::HTTPServerRequest &) override
        {
            return new Handler(state);
        }

    private:
        std::shared_ptr<State> state;
    };

    static std::string getExceptionText()
    {
        try
        {
            throw;
        }
        catch (const Poco::Exception & e)
        {
            return e.displayText();
        }
        catch (const std::exception & e)
        {
            return e.what();
        }
        catch (...)
        {
            return "unknown exception";
        }
    }

    void serve()
    {
        while (true)
        {
            Poco::Net::StreamSocket connection;
            try
            {
                connection = socket.acceptConnection();
            }
            catch (...)
            {
                if (!stopping)
                {
                    std::lock_guard lock(state->mutex);
                    state->accept_error = getExceptionText();
                }
                return;
            }
            if (stopping)
                return;
            try
            {
                Poco::Net::HTTPServerConnection(connection, params, factory).run();
            }
            catch (...) // NOLINT(bugprone-empty-catch): a broken client connection must not stop the server
            {
            }
        }
    }

    std::shared_ptr<State> state;
    Poco::Net::ServerSocket socket;
    Poco::Net::HTTPServerParams::Ptr params;
    Poco::Net::HTTPRequestHandlerFactory::Ptr factory;
    std::atomic<bool> stopping = false;
    std::thread acceptor;

public:
    explicit ExpectedAnswersScriptServer(std::vector<ScriptedAnswer> script, std::vector<int> head_statuses = {})
        : state(std::make_shared<State>())
        , socket(0)
        , params(new Poco::Net::HTTPServerParams())
        , factory(new HandlerFactory(state))
    {
        state->script = std::move(script);
        state->head_statuses = std::move(head_statuses);
        params->setKeepAlive(false);
        /// Bounds the wait for a stalled client, so `acceptor.join` in the destructor cannot hang the binary.
        params->setTimeout(Poco::Timespan(10, 0));
        acceptor = std::thread([this] { serve(); });
    }

    /// The wake-up connection releases the acceptor from `acceptConnection`.
    ~ExpectedAnswersScriptServer()
    {
        releaseStalls();
        DB::HTTPConnectionPools::instance().dropCache();
        stopping = true;
        try
        {
            Poco::Net::StreamSocket wake_up;
            wake_up.connect(Poco::Net::SocketAddress("127.0.0.1", socket.address().port()));
        }
        catch (...) // NOLINT(bugprone-empty-catch): the acceptor may have exited already
        {
        }
        acceptor.join();
    }

    std::string getUrl() const { return "http://127.0.0.1:" + std::to_string(socket.address().port()); }

    void releaseStalls()
    {
        {
            std::lock_guard lock(state->mutex);
            state->stalls_released = true;
        }
        state->stall_released.notify_all();
    }

    /// Non-HEAD requests received, including any past the end of the script.
    size_t requestCount() const
    {
        std::lock_guard lock(state->mutex);
        return state->methods.size();
    }

    size_t headRequestCount() const
    {
        std::lock_guard lock(state->mutex);
        return state->head_requests;
    }

    /// The methods of non-HEAD requests, in arrival order. A client may probe with HEAD after a failed write;
    /// `headRequestCount` counts those probes.
    std::vector<std::string> methods() const
    {
        std::lock_guard lock(state->mutex);
        return state->methods;
    }

    /// The methods of all requests, HEAD included, in arrival order.
    std::vector<std::string> allMethods() const
    {
        std::lock_guard lock(state->mutex);
        return state->all_methods;
    }

    /// Every scripted non-HEAD answer was served, with no extra non-HEAD requests. HEAD requests are checked separately.
    ::testing::AssertionResult scriptConsumedExactly() const
    {
        std::lock_guard lock(state->mutex);
        if (!state->accept_error.empty())
            return ::testing::AssertionFailure() << "the server stopped accepting connections: " << state->accept_error;
        if (state->overran)
            return ::testing::AssertionFailure() << "a request came after the end of the script";
        if (state->next != state->script.size())
            return ::testing::AssertionFailure() << "served " << state->next << " of " << state->script.size() << " scripted answers";
        return ::testing::AssertionSuccess();
    }
};

DB::S3::PocoHTTPClientConfiguration makeExpectedAnswersClientConfiguration(const std::string & url, bool for_disk_s3, unsigned sdk_retries)
{
    static DB::RemoteHostFilter remote_host_filter;
    DB::S3::PocoHTTPClientConfiguration configuration = DB::S3::ClientFactory::instance().createClientConfiguration(
        "us-east-1",
        remote_host_filter,
        /*s3_max_redirects=*/10,
        DB::S3::PocoHTTPClientConfiguration::RetryStrategy{.max_retries = sdk_retries},
        /*s3_slow_all_threads_after_network_error=*/false,
        /*s3_slow_all_threads_after_retryable_error=*/false,
        /*enable_s3_requests_logging=*/false,
        for_disk_s3,
        /*opt_disk_name=*/{},
        /*request_throttler=*/{},
        "http");
    configuration.endpointOverride = url;
    configuration.http_keep_alive_timeout = 0;
    return configuration;
}

/// A nonzero `request_timeout_ms` bounds every wait for the server, adaptive timeouts off.
std::unique_ptr<DB::S3::Client> makeExpectedAnswersUniqueClient(
    const std::string & url, bool for_disk_s3, unsigned sdk_retries, UInt64 request_timeout_ms = 0,
    std::function<void(const DB::ProxyConfiguration &)> error_report = {})
{
    auto configuration = makeExpectedAnswersClientConfiguration(url, for_disk_s3, sdk_retries);
    if (request_timeout_ms != 0)
    {
        configuration.requestTimeoutMs = static_cast<long>(request_timeout_ms); /// NOLINT(google-runtime-int)
        configuration.s3_use_adaptive_timeouts = false;
    }
    configuration.error_report = std::move(error_report);

    return DB::S3::ClientFactory::instance().create(
        configuration,
        DB::S3::ClientSettings{.use_virtual_addressing = false},
        "ACCESS_KEY_ID",
        "SECRET_ACCESS_KEY",
        /*server_side_encryption_customer_key_base64=*/"",
        DB::S3::ServerSideEncryptionKMSConfig(),
        /*headers=*/{},
        DB::S3::CredentialsConfiguration{.use_environment_credentials = false, .use_insecure_imds_request = false});
}

std::shared_ptr<DB::S3::Client> makeExpectedAnswersClient(const std::string & url, bool for_disk_s3, unsigned sdk_retries)
{
    return makeExpectedAnswersUniqueClient(url, for_disk_s3, sdk_retries);
}

struct S3ErrorCounters
{
    UInt64 request_read;
    UInt64 request_read_throttling;
    UInt64 request_write;
    UInt64 request_write_throttling;
    UInt64 disk_read;
    UInt64 disk_write;
    UInt64 buffer_read;
    UInt64 buffer_write;
    UInt64 s3_error;
    UInt64 changed_during_read;
};

S3ErrorCounters snapshotS3ErrorCounters()
{
    auto event = [](ProfileEvents::Event e) { return static_cast<UInt64>(ProfileEvents::global_counters[e]); };
    auto error = [](int code) { return static_cast<UInt64>(DB::ErrorCodes::values[code].get().local.count); };
    return S3ErrorCounters{
        .request_read = event(ProfileEvents::S3ReadRequestsErrors),
        .request_read_throttling = event(ProfileEvents::S3ReadRequestsThrottling),
        .request_write = event(ProfileEvents::S3WriteRequestsErrors),
        .request_write_throttling = event(ProfileEvents::S3WriteRequestsThrottling),
        .disk_read = event(ProfileEvents::DiskS3ReadRequestsErrors),
        .disk_write = event(ProfileEvents::DiskS3WriteRequestsErrors),
        .buffer_read = event(ProfileEvents::ReadBufferFromS3RequestsErrors),
        .buffer_write = event(ProfileEvents::WriteBufferFromS3RequestsErrors),
        .s3_error = error(DB::ErrorCodes::S3_ERROR),
        .changed_during_read = error(DB::ErrorCodes::S3_OBJECT_CHANGED_DURING_READ),
    };
}

/// In disk mode the `DiskS3*` counter moves together with the `S3*` one; in plain mode it stays put.
void expectRequestErrorDeltas(
    const S3ErrorCounters & before, const S3ErrorCounters & after, bool for_disk_s3, UInt64 read, UInt64 write)
{
    EXPECT_EQ(after.request_read - before.request_read, read);
    EXPECT_EQ(after.request_write - before.request_write, write);
    EXPECT_EQ(after.disk_read - before.disk_read, for_disk_s3 ? read : 0);
    EXPECT_EQ(after.disk_write - before.disk_write, for_disk_s3 ? write : 0);
}

const std::string bucket = "test-bucket";
const std::string key = "object";

const std::string precondition_failed_body
    = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>PreconditionFailed</Code>"
      "<Message>At least one of the pre-conditions you specified did not hold</Message></Error>";

const std::string internal_error_body
    = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>InternalError</Code>"
      "<Message>We encountered an internal error. Please try again.</Message></Error>";

DB::S3::PutObjectRequest makePut()
{
    DB::S3::PutObjectRequest request;
    request.SetBucket(bucket);
    request.SetKey(key);
    request.SetBody(std::make_shared<std::stringstream>("payload"));
    return request;
}

/// Runs `call` against a server that answers its single request with `answer`, once per client mode,
/// and checks the request error counters moved by `read` and `write`.
template <typename Call>
void checkOneAnswer(const ScriptedAnswer & answer, const std::string & method, UInt64 read, UInt64 write, Call && call)
{
    for (bool for_disk_s3 : {false, true})
    {
        SCOPED_TRACE(for_disk_s3 ? "disk client" : "plain client");
        ExpectedAnswersScriptServer server(std::vector<ScriptedAnswer>{answer});
        auto client = makeExpectedAnswersClient(server.getUrl(), for_disk_s3, /*sdk_retries=*/0);

        const auto before = snapshotS3ErrorCounters();
        call(*client);
        const auto after = snapshotS3ErrorCounters();

        expectRequestErrorDeltas(before, after, for_disk_s3, read, write);
        EXPECT_TRUE(server.scriptConsumedExactly());
        EXPECT_EQ(server.requestCount(), 1u);
        EXPECT_EQ(server.methods(), std::vector<std::string>{method});
    }
}

}

/// A condition alone is not a declaration: only `setExpectedAnswers` on the request makes a 412 expected.
TEST(S3ExpectedAnswers, UndeclaredConditionalDeleteAnswered412IsARequestError)
{
    checkOneAnswer({412, precondition_failed_body, {}}, "DELETE", /*read=*/0, /*write=*/1, [](const DB::S3::Client & client)
    {
        DB::S3::DeleteObjectRequest request;
        request.SetBucket(bucket);
        request.SetKey(key);
        request.SetIfMatch("\"etag\"");
        auto outcome = client.DeleteObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::PRECONDITION_FAILED);
    });
}

TEST(S3ExpectedAnswers, UnconditionalPutAnswered412IsARequestError)
{
    checkOneAnswer({412, precondition_failed_body, {}}, "PUT", /*read=*/0, /*write=*/1, [](const DB::S3::Client & client)
    {
        auto request = makePut();
        auto outcome = client.PutObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::PRECONDITION_FAILED);
    });
}

TEST(S3ExpectedAnswers, ConditionalGetAnswered412IsARequestError)
{
    checkOneAnswer({412, precondition_failed_body, {}}, "GET", /*read=*/1, /*write=*/0, [](const DB::S3::Client & client)
    {
        DB::S3::GetObjectRequest request;
        request.SetBucket(bucket);
        request.SetKey(key);
        request.SetIfMatch("\"etag\"");
        auto outcome = client.GetObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::PRECONDITION_FAILED);
    });
}

/// A declared 412 needs a condition on the request itself; without one the declaration is dropped.
TEST(S3ExpectedAnswers, DeclaredUnconditionalPutAnswered412IsARequestError)
{
    checkOneAnswer({412, precondition_failed_body, {}}, "PUT", /*read=*/0, /*write=*/1, [](const DB::S3::Client & client)
    {
        auto request = makePut();
        request.setExpectedAnswers({.precondition_failed = true});
        auto outcome = client.PutObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::PRECONDITION_FAILED);
    });
}

TEST(S3ExpectedAnswers, DeclaredMissingKeyDoesNotCoverAConditionalGet412)
{
    checkOneAnswer({412, precondition_failed_body, {}}, "GET", /*read=*/1, /*write=*/0, [](const DB::S3::Client & client)
    {
        DB::S3::GetObjectRequest request;
        request.SetBucket(bucket);
        request.SetKey(key);
        request.SetIfMatch("\"etag\"");
        request.setExpectedAnswers({.missing_key = true});
        auto outcome = client.GetObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::PRECONDITION_FAILED);
    });
}

/// A 412 confirms a failed condition of a write only, so a conditional GET cannot declare one.
TEST(S3ExpectedAnswers, DeclaredPreconditionOnAConditionalGetIsARequestError)
{
    checkOneAnswer({412, precondition_failed_body, {}}, "GET", /*read=*/1, /*write=*/0, [](const DB::S3::Client & client)
    {
        DB::S3::GetObjectRequest request;
        request.SetBucket(bucket);
        request.SetKey(key);
        request.SetIfMatch("\"etag\"");
        request.setExpectedAnswers({.precondition_failed = true});
        auto outcome = client.GetObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::PRECONDITION_FAILED);
    });
}

namespace
{

const std::string no_such_key_document
    = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>NoSuchKey</Code>"
      "<Message>The specified key does not exist.</Message></Error>";

const std::string no_such_bucket_document
    = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>NoSuchBucket</Code>"
      "<Message>The specified bucket does not exist.</Message></Error>";

DB::S3::GetObjectRequest makeGet(DB::S3::ExpectedAnswers expected)
{
    DB::S3::GetObjectRequest request;
    request.SetBucket(bucket);
    request.SetKey(key);
    request.setExpectedAnswers(expected);
    return request;
}

}

TEST(S3ExpectedAnswers, DeclaredGetAnswered404NoSuchKeyIsNotARequestError)
{
    checkOneAnswer({404, no_such_key_document, {}}, "GET", /*read=*/0, /*write=*/0, [](const DB::S3::Client & client)
    {
        auto request = makeGet({.missing_key = true});
        auto outcome = client.GetObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetErrorType(), Aws::S3::S3Errors::NO_SUCH_KEY);
    });
}

TEST(S3ExpectedAnswers, DeclaredGetAnswered404NoSuchBucketIsARequestError)
{
    checkOneAnswer({404, no_such_bucket_document, {}}, "GET", /*read=*/1, /*write=*/0, [](const DB::S3::Client & client)
    {
        auto request = makeGet({.missing_key = true});
        auto outcome = client.GetObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetErrorType(), Aws::S3::S3Errors::NO_SUCH_BUCKET);
    });
}

/// The SDK maps a `<Code>` to its error type by hash, and `NoSuchLFy` hashes like `NoSuchKey`: only the name confirms a
/// missing key.
TEST(S3ExpectedAnswers, DeclaredGetAnswered404WithACodeHashedLikeNoSuchKeyIsARequestError)
{
    const ScriptedAnswer hashed_like_no_such_key{
        404,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>NoSuchLFy</Code><Message>Not a missing key.</Message></Error>",
        {}};
    checkOneAnswer(hashed_like_no_such_key, "GET", /*read=*/1, /*write=*/0, [](const DB::S3::Client & client)
    {
        auto request = makeGet({.missing_key = true});
        auto outcome = client.GetObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        /// The collision is what the test is about.
        EXPECT_EQ(outcome.GetError().GetErrorType(), Aws::S3::S3Errors::NO_SUCH_KEY);
        EXPECT_EQ(outcome.GetError().GetExceptionName(), "NoSuchLFy");
    });
}

/// A missing key is an answer to a GET, or to a write or delete conditioned on `If-Match`; an unconditional one cannot
/// declare it.
TEST(S3ExpectedAnswers, DeclaredMissingKeyOnAnUnconditionalPutIsARequestError)
{
    checkOneAnswer({404, no_such_key_document, {}}, "PUT", /*read=*/0, /*write=*/1, [](const DB::S3::Client & client)
    {
        auto request = makePut();
        request.setExpectedAnswers({.missing_key = true});
        auto outcome = client.PutObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetErrorType(), Aws::S3::S3Errors::NO_SUCH_KEY);
    });
}

TEST(S3ExpectedAnswers, DeclaredMissingKeyOnAnUnconditionalDeleteIsARequestError)
{
    checkOneAnswer({404, no_such_key_document, {}}, "DELETE", /*read=*/0, /*write=*/1, [](const DB::S3::Client & client)
    {
        DB::S3::DeleteObjectRequest request;
        request.SetBucket(bucket);
        request.SetKey(key);
        request.setExpectedAnswers({.missing_key = true});
        auto outcome = client.DeleteObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetErrorType(), Aws::S3::S3Errors::NO_SUCH_KEY);
    });
}

/// The client reads the declaration from the request on every send and keeps nothing of it: a later send of the same
/// request counts by its declaration at that time, and a copy starts with none.
TEST(S3ExpectedAnswers, DeclarationIsReadFromTheRequestOnEverySend)
{
    const ScriptedAnswer not_found{404, no_such_key_document, {}};
    ExpectedAnswersScriptServer server({not_found, not_found, not_found, not_found});
    auto client = makeExpectedAnswersClient(server.getUrl(), /*for_disk_s3=*/false, /*sdk_retries=*/0);
    const auto read_errors_of = [&](DB::S3::GetObjectRequest & request)
    {
        const auto before = snapshotS3ErrorCounters();
        auto outcome = client->GetObject(request);
        EXPECT_FALSE(outcome.IsSuccess());
        return snapshotS3ErrorCounters().request_read - before.request_read;
    };

    auto declared = makeGet({.missing_key = true});
    auto copy = declared;
    copy.SetKey("other");

    EXPECT_EQ(read_errors_of(declared), 0u);
    EXPECT_EQ(read_errors_of(copy), 1u);
    EXPECT_EQ(read_errors_of(declared), 0u);
    declared.setExpectedAnswers({});
    EXPECT_EQ(read_errors_of(declared), 1u);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), (std::vector<std::string>{"GET", "GET", "GET", "GET"}));
}

/// The SDK's checksum interceptor rejects the answer before its error is built, so nothing settles it and the
/// response counts it when released, declared or not.
TEST(S3ExpectedAnswers, AnswerRejectedBeforeItsErrorIsBuiltCounts)
{
    const ScriptedAnswer checksum_mismatch{404, no_such_key_document, {{"x-amz-checksum-crc32", "AQIDBA=="}}};
    checkOneAnswer(checksum_mismatch, "GET", /*read=*/1, /*write=*/0, [](const DB::S3::Client & client)
    {
        auto request = makeGet({.missing_key = true});
        request.SetChecksumMode(Aws::S3::Model::ChecksumMode::ENABLED);
        auto outcome = client.GetObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetErrorType(), Aws::S3::S3Errors::VALIDATION);
    });
}

namespace
{

/// Serves `prefix`, then throws from the next read.
class ThrowingAfterPrefixStreamBuf : public std::streambuf
{
public:
    explicit ThrowingAfterPrefixStreamBuf(std::string prefix_) : prefix(std::move(prefix_)) {}

protected:
    int_type underflow() override
    {
        if (served)
            throw std::runtime_error("the error document cannot be read");
        served = true;
        setg(prefix.data(), prefix.data(), prefix.data() + prefix.size());
        return traits_type::to_int_type(prefix.front());
    }

private:
    std::string prefix;
    bool served = false;
};

}

/// An exception other than a network error while the error document is read counts the answer once, as it escapes.
TEST(S3ExpectedAnswers, ErrorDocumentReadFailureOtherThanANetworkErrorCountsOnce)
{
    ExpectedAnswersScriptServer server(std::vector<ScriptedAnswer>{});
    auto client = makeExpectedAnswersUniqueClient(server.getUrl(), /*for_disk_s3=*/false, /*sdk_retries=*/0);

    ThrowingAfterPrefixStreamBuf body("<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>NoSuch");
    std::istream body_stream(&body);
    DB::S3::PocoHTTPResponse::SessionPtr no_session;
    auto response = std::make_shared<DB::S3::PocoHTTPResponse>(Aws::Http::CreateHttpRequest(
        Aws::String(server.getUrl() + "/" + bucket + "/" + key),
        Aws::Http::HttpMethod::HTTP_GET,
        Aws::Utils::Stream::DefaultResponseStreamFactoryMethod));
    response->SetResponseCode(Aws::Http::HttpResponseCode::NOT_FOUND);
    response->SetResponseBody(body_stream, no_session);
    response->getDeferredRequestError().arm(ProfileEvents::S3ReadRequestsErrors, std::nullopt);

    const auto before = snapshotS3ErrorCounters();
    EXPECT_THROW(client->BuildAWSError(response), std::runtime_error);
    const auto thrown = snapshotS3ErrorCounters();
    response.reset();
    const auto released = snapshotS3ErrorCounters();

    EXPECT_EQ(thrown.request_read - before.request_read, 1u);
    EXPECT_EQ(released.request_read - before.request_read, 1u);
}

namespace
{

struct ReadCounts
{
    UInt64 errors = 0;
    UInt64 throttling = 0;
};

/// Sends one HEAD answered `status`, declaring a missing key when `declared`, once per client mode, and checks the read
/// request counters moved by `expected`.
void checkHead(int status, bool declared, ReadCounts expected)
{
    for (bool for_disk_s3 : {false, true})
    {
        SCOPED_TRACE(for_disk_s3 ? "disk client" : "plain client");
        ExpectedAnswersScriptServer server(std::vector<ScriptedAnswer>{}, {status});
        auto client = makeExpectedAnswersClient(server.getUrl(), for_disk_s3, /*sdk_retries=*/0);
        DB::S3::HeadObjectRequest request;
        request.SetBucket(bucket);
        request.SetKey(key);
        if (declared)
            request.setExpectedAnswers({.missing_key = true});

        const auto before = snapshotS3ErrorCounters();
        auto outcome = client->HeadObject(request);
        const auto after = snapshotS3ErrorCounters();

        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(static_cast<int>(outcome.GetError().GetResponseCode()), status);
        expectRequestErrorDeltas(before, after, for_disk_s3, expected.errors, /*write=*/0);
        EXPECT_EQ(after.request_read_throttling - before.request_read_throttling, expected.throttling);
        EXPECT_EQ(server.headRequestCount(), 1u);
        EXPECT_TRUE(server.methods().empty());
    }
}

}

/// A HEAD answer has no error document, so a declared missing key is confirmed by the status alone.
TEST(S3ExpectedAnswers, DeclaredHeadAnswered404IsNotARequestError)
{
    checkHead(404, /*declared=*/true, {.errors = 0});
}

TEST(S3ExpectedAnswers, UndeclaredHeadAnswered404IsARequestError)
{
    checkHead(404, /*declared=*/false, {.errors = 1});
}

TEST(S3ExpectedAnswers, DeclaredHeadAnswered403IsARequestError)
{
    checkHead(403, /*declared=*/true, {.errors = 1});
}

TEST(S3ExpectedAnswers, DeclaredHeadAnswered500IsARequestError)
{
    checkHead(500, /*declared=*/true, {.errors = 1});
}

TEST(S3ExpectedAnswers, DeclaredHeadAnswered503IsThrottling)
{
    checkHead(503, /*declared=*/true, {.errors = 0, .throttling = 1});
}

/// Each SDK attempt is judged on its own: the 500 counts, the declared 404 after it does not.
TEST(S3ExpectedAnswers, DeclaredHeadRetriedAfter500ThenAnswered404CountsOnlyThe500)
{
    for (bool for_disk_s3 : {false, true})
    {
        SCOPED_TRACE(for_disk_s3 ? "disk client" : "plain client");
        ExpectedAnswersScriptServer server(std::vector<ScriptedAnswer>{}, {500, 404});
        auto client = makeExpectedAnswersClient(server.getUrl(), for_disk_s3, /*sdk_retries=*/1);
        DB::S3::HeadObjectRequest request;
        request.SetBucket(bucket);
        request.SetKey(key);
        request.setExpectedAnswers({.missing_key = true});

        const auto before = snapshotS3ErrorCounters();
        auto outcome = client->HeadObject(request);
        const auto after = snapshotS3ErrorCounters();

        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::NOT_FOUND);
        expectRequestErrorDeltas(before, after, for_disk_s3, /*read=*/1, /*write=*/0);
        EXPECT_EQ(server.headRequestCount(), 2u);
        EXPECT_TRUE(server.methods().empty());
    }
}

/// A 301 is not a declared answer. The client then probes the bucket with its own GET, which carries no declaration,
/// so even a `NoSuchKey` answer to it counts.
TEST(S3ExpectedAnswers, DeclaredHeadAnswered301ThenProbeAnswered404CountsTwoReadErrors)
{
    for (bool for_disk_s3 : {false, true})
    {
        SCOPED_TRACE(for_disk_s3 ? "disk client" : "plain client");
        ExpectedAnswersScriptServer server({{404, no_such_key_document, {}}}, {301});
        auto client = makeExpectedAnswersClient(server.getUrl(), for_disk_s3, /*sdk_retries=*/0);
        DB::S3::HeadObjectRequest request;
        request.SetBucket(bucket);
        request.SetKey(key);
        request.setExpectedAnswers({.missing_key = true});

        const auto before = snapshotS3ErrorCounters();
        auto outcome = client->HeadObject(request);
        const auto after = snapshotS3ErrorCounters();

        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::NOT_FOUND);
        expectRequestErrorDeltas(before, after, for_disk_s3, /*read=*/2, /*write=*/0);
        EXPECT_TRUE(server.scriptConsumedExactly());
        EXPECT_EQ(server.allMethods(), (std::vector<std::string>{"HEAD", "GET"}));
    }
}

namespace
{

/// Names this server as the bucket's endpoint, so the client resends the request there.
const std::string permanent_redirect_document
    = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>PermanentRedirect</Code>"
      "<Message>The bucket you are attempting to access must be addressed using the specified endpoint.</Message>"
      "<Endpoint>http://127.0.0.1</Endpoint></Error>";

/// A HEAD answered 301, whose probe GET is redirected and then succeeds, so the client resends the HEAD to the
/// discovered endpoint, and that HEAD is answered 404. Only the disk client marks the final error message.
void checkRedirectedHeadAnswered404(bool declared, UInt64 read, const std::string & disk_message)
{
    for (bool for_disk_s3 : {false, true})
    {
        SCOPED_TRACE(for_disk_s3 ? "disk client" : "plain client");
        ExpectedAnswersScriptServer server({{301, permanent_redirect_document, {}}, {200, "ob", {}}}, {301, 404});
        auto client = makeExpectedAnswersClient(server.getUrl(), for_disk_s3, /*sdk_retries=*/0);
        DB::S3::HeadObjectRequest request;
        request.SetBucket(bucket);
        request.SetKey(key);
        if (declared)
            request.setExpectedAnswers({.missing_key = true});

        const auto before = snapshotS3ErrorCounters();
        auto outcome = client->HeadObject(request);
        const auto after = snapshotS3ErrorCounters();

        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::NOT_FOUND);
        expectRequestErrorDeltas(before, after, for_disk_s3, read, /*write=*/0);
        EXPECT_TRUE(server.scriptConsumedExactly());
        EXPECT_EQ(server.allMethods(), (std::vector<std::string>{"HEAD", "GET", "GET", "HEAD"}));
        if (for_disk_s3)
            EXPECT_TRUE(outcome.GetError().GetMessage().ends_with(disk_message)) << outcome.GetError().GetMessage();
    }
}

}

/// The resent HEAD keeps the declaration: the two 301s count, its 404 does not.
TEST(S3ExpectedAnswers, DeclaredHeadRedirectedThenAnswered404CountsOnlyThe301s)
{
    checkRedirectedHeadAnswered404(/*declared=*/true, /*read=*/2, "This error is expected for S3 disk.");
}

TEST(S3ExpectedAnswers, UndeclaredHeadRedirectedThenAnswered404CountsEveryError)
{
    checkRedirectedHeadAnswered404(/*declared=*/false, /*read=*/3, "This error happened for S3 disk.");
}

/// The status alone confirms a missing key only for a HEAD: a GET must still name `NoSuchKey`.
TEST(S3ExpectedAnswers, DeclaredGetAnswered404WithoutADocumentIsARequestError)
{
    checkOneAnswer({404, "", {}}, "GET", /*read=*/1, /*write=*/0, [](const DB::S3::Client & client)
    {
        auto request = makeGet({.missing_key = true});
        auto outcome = client.GetObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::NOT_FOUND);
    });
}

namespace
{

/// Once armed, sends one GET answered 404 to a credentials-like endpoint the next time the client asks for credentials,
/// as an instance-profile or STS provider does while the client signs a request. Armed only inside the measured call,
/// because the client also asks for credentials while it is created.
class HelperRequestCredentialsProvider : public Aws::Auth::AWSCredentialsProvider
{
public:
    HelperRequestCredentialsProvider(std::string url_, std::shared_ptr<Aws::Http::HttpClient> http_client_)
        : url(std::move(url_)), http_client(std::move(http_client_))
    {
    }

    Aws::Auth::AWSCredentials GetAWSCredentials() override
    {
        if (armed && !helper_status)
        {
            auto request = Aws::Http::CreateHttpRequest(
                Aws::String(url + "/latest/meta-data/iam/security-credentials"),
                Aws::Http::HttpMethod::HTTP_GET,
                Aws::Utils::Stream::DefaultResponseStreamFactoryMethod);
            helper_status = http_client->MakeRequest(request)->GetResponseCode();
        }
        return Aws::Auth::AWSCredentials("ACCESS_KEY_ID", "SECRET_ACCESS_KEY");
    }

    std::atomic<bool> armed = false;
    std::optional<Aws::Http::HttpResponseCode> helper_status;

private:
    std::string url;
    std::shared_ptr<Aws::Http::HttpClient> http_client;
};

}

/// A helper request the client sends while it signs a declared request carries no declaration, so its 404 counts.
TEST(S3ExpectedAnswers, HelperRequestDuringADeclaredCallCounts)
{
    ExpectedAnswersScriptServer server({{404, no_such_key_document, {}}, {412, precondition_failed_body, {}}});
    auto configuration = makeExpectedAnswersClientConfiguration(server.getUrl(), /*for_disk_s3=*/false, /*sdk_retries=*/0);
    configuration.retryStrategy = std::make_shared<DB::S3::Client::RetryStrategy>(configuration.retry_strategy);
    auto provider = std::make_shared<HelperRequestCredentialsProvider>(
        server.getUrl(), std::make_shared<DB::S3::PocoHTTPClient>(configuration));
    auto client = DB::S3::Client::create(
        /*max_redirects_=*/10,
        DB::S3::ServerSideEncryptionKMSConfig(),
        provider,
        configuration,
        Aws::Client::AWSAuthV4Signer::PayloadSigningPolicy::Never,
        DB::S3::ClientSettings{.use_virtual_addressing = false});

    auto request = makePut();
    request.SetIfMatch("\"etag\"");
    request.setExpectedAnswers({.missing_key = true, .precondition_failed = true});

    const auto before = snapshotS3ErrorCounters();
    {
        /// The log scope the CAS backend opens around a conditional write.
        DB::Expect404ResponseScope absent_key_is_a_lost_precondition;
        provider->armed = true;
        auto outcome = client->PutObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::PRECONDITION_FAILED);
    }
    const auto after = snapshotS3ErrorCounters();

    ASSERT_TRUE(provider->helper_status.has_value());
    EXPECT_EQ(*provider->helper_status, Aws::Http::HttpResponseCode::NOT_FOUND);
    expectRequestErrorDeltas(before, after, /*for_disk_s3=*/false, /*read=*/1, /*write=*/0);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), (std::vector<std::string>{"GET", "PUT"}));
}

/// The transport counts the error status; the network handler of `doRequestWithRetryNetworkErrors` must not count
/// the same attempt again when the error document then times out.
TEST(S3ExpectedAnswers, ErrorDocumentTimeoutOnAPutCountsOnce)
{
    for (bool for_disk_s3 : {false, true})
    {
        SCOPED_TRACE(for_disk_s3 ? "disk client" : "plain client");
        ScriptedAnswer stalled{500, internal_error_body, {}};
        stalled.stall_body = true;
        ExpectedAnswersScriptServer server({stalled});
        auto client = makeExpectedAnswersUniqueClient(
            server.getUrl(), for_disk_s3, /*sdk_retries=*/0, /*request_timeout_ms=*/1000);

        auto request = makePut();
        const auto before = snapshotS3ErrorCounters();
        auto outcome = client->PutObject(request);
        const auto after = snapshotS3ErrorCounters();
        server.releaseStalls();

        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetErrorType(), Aws::S3::S3Errors::NETWORK_CONNECTION);
        expectRequestErrorDeltas(before, after, for_disk_s3, /*read=*/0, /*write=*/1);
        EXPECT_TRUE(server.scriptConsumedExactly());
    }
}

/// A declared answer whose error document times out is unconfirmed, so it counts.
TEST(S3ExpectedAnswers, ErrorDocumentTimeoutOnADeclaredGetCounts)
{
    ScriptedAnswer stalled{404, no_such_key_document, {}};
    stalled.stall_body = true;
    ExpectedAnswersScriptServer server({stalled});
    auto client = makeExpectedAnswersUniqueClient(
        server.getUrl(), /*for_disk_s3=*/false, /*sdk_retries=*/0, /*request_timeout_ms=*/1000);

    auto request = makeGet({.missing_key = true});
    const auto before = snapshotS3ErrorCounters();
    bool thrown = false;
    {
        /// The log scope the CAS backend opens around an optional read.
        DB::Expect404ResponseScope absent_key_is_an_answer;
        try
        {
            auto outcome = client->GetObject(request);
            ADD_FAILURE() << "the GET returned an outcome: " << outcome.IsSuccess();
        }
        catch (...)
        {
            thrown = true;
        }
    }
    const auto after = snapshotS3ErrorCounters();
    server.releaseStalls();

    EXPECT_TRUE(thrown);
    expectRequestErrorDeltas(before, after, /*for_disk_s3=*/false, /*read=*/1, /*write=*/0);
    EXPECT_TRUE(server.scriptConsumedExactly());
}

namespace
{

template <typename Request>
concept CanLeaveNetworkErrorsToTheCaller = requires(const Request & request) { request.setNetworkErrorsCountedByCaller(); }
    || requires(const Request & request) { request.setNetworkErrorsCountedByCaller(true); };

}

static_assert(!CanLeaveNetworkErrorsToTheCaller<DB::S3::PutObjectRequest>, "only the client may leave a network error to its handler");

/// The network handler of `doRequestWithRetryNetworkErrors` covers its own call only: the request keeps no mark that
/// would leave a later send's network error uncounted.
TEST(S3ExpectedAnswers, NetworkErrorsAreLeftToTheCallerOnlyDuringItsCall)
{
    ExpectedAnswersScriptServer server({{200, "", {{"ETag", "\"etag\""}}}});
    auto client = makeExpectedAnswersClient(server.getUrl(), /*for_disk_s3=*/false, /*sdk_retries=*/0);
    auto request = makePut();
    auto outcome = client->PutObject(request);
    ASSERT_TRUE(outcome.IsSuccess());
    EXPECT_FALSE(request.areNetworkErrorsCountedByCaller());
    EXPECT_TRUE(server.scriptConsumedExactly());
}

/// A copy taken while the client handles network errors of the original is another request: sent outside the client's
/// handler, a timeout on its error document counts.
TEST(S3ExpectedAnswers, CopyTakenDuringACallCountsATimeoutOnItsErrorDocument)
{
    ScriptedAnswer stalled{500, internal_error_body, {}};
    stalled.stall_body = true;
    ExpectedAnswersScriptServer server({{200, "", {{"ETag", "\"etag\""}}}, stalled});
    auto client = makeExpectedAnswersUniqueClient(
        server.getUrl(), /*for_disk_s3=*/false, /*sdk_retries=*/0, /*request_timeout_ms=*/1000);

    auto request = makePut();
    std::optional<DB::S3::PutObjectRequest> copy;
    request.SetRequestSignedHandler([&](const Aws::Http::HttpRequest &) { copy.emplace(request); });
    ASSERT_TRUE(client->PutObject(request).IsSuccess());
    ASSERT_TRUE(copy.has_value());

    copy->SetBody(std::make_shared<std::stringstream>("payload"));
    auto http_request = Aws::Http::CreateHttpRequest(
        Aws::String(server.getUrl() + "/" + bucket + "/" + key),
        Aws::Http::HttpMethod::HTTP_PUT,
        Aws::Utils::Stream::DefaultResponseStreamFactoryMethod);
    client->BuildHttpRequest(*copy, http_request);

    const auto before = snapshotS3ErrorCounters();
    auto response = client->GetHttpClient()->MakeRequest(http_request);
    EXPECT_THROW(client->BuildAWSError(response), Poco::Exception);
    response.reset();
    const auto after = snapshotS3ErrorCounters();
    server.releaseStalls();

    expectRequestErrorDeltas(before, after, /*for_disk_s3=*/false, /*read=*/0, /*write=*/1);
    EXPECT_TRUE(server.scriptConsumedExactly());
}

/// An HTTP request built again for a model without a declaration carries none of the earlier one.
TEST(S3ExpectedAnswers, BareModelBuiltAfterADeclaredOneCountsAMissingKey)
{
    ExpectedAnswersScriptServer server({{404, no_such_key_document, {}}});
    auto client = makeExpectedAnswersUniqueClient(server.getUrl(), /*for_disk_s3=*/false, /*sdk_retries=*/0);
    auto http_request = Aws::Http::CreateHttpRequest(
        Aws::String(server.getUrl() + "/" + bucket + "/" + key),
        Aws::Http::HttpMethod::HTTP_GET,
        Aws::Utils::Stream::DefaultResponseStreamFactoryMethod);
    client->BuildHttpRequest(makeGet({.missing_key = true}), http_request);
    Aws::S3::Model::GetObjectRequest bare;
    bare.SetBucket(bucket);
    bare.SetKey(key);
    client->BuildHttpRequest(bare, http_request);

    const auto before = snapshotS3ErrorCounters();
    auto response = client->GetHttpClient()->MakeRequest(http_request);
    const auto error = client->BuildAWSError(response);
    response.reset();
    const auto after = snapshotS3ErrorCounters();

    EXPECT_EQ(error.GetExceptionName(), "NoSuchKey");
    expectRequestErrorDeltas(before, after, /*for_disk_s3=*/false, /*read=*/1, /*write=*/0);
    EXPECT_TRUE(server.scriptConsumedExactly());
}

namespace
{

/// `error_report` runs once the transport has an error answer. Whatever it throws, the answer counts once.
template <typename Send>
void checkThrowingErrorReportCountsOnce(const ScriptedAnswer & answer, const std::string & method, Send && send)
{
    const std::vector<std::pair<std::string, std::function<void()>>> throwers{
        {"DB::Exception", [] { throw DB::Exception(DB::ErrorCodes::BAD_ARGUMENTS, "the error report failed"); }},
        {"Poco::TimeoutException", [] { throw Poco::TimeoutException("the error report timed out"); }},
    };
    for (const auto & [name, thrower] : throwers)
    {
        for (bool for_disk_s3 : {false, true})
        {
            SCOPED_TRACE(name + (for_disk_s3 ? ", disk client" : ", plain client"));
            ExpectedAnswersScriptServer server({answer});
            auto client = makeExpectedAnswersUniqueClient(
                server.getUrl(), for_disk_s3, /*sdk_retries=*/0, /*request_timeout_ms=*/0,
                [&thrower](const DB::ProxyConfiguration &) { thrower(); });

            const auto before = snapshotS3ErrorCounters();
            try
            {
                send(*client);
            }
            catch (const DB::Exception &) // NOLINT(bugprone-empty-catch): only the counters are checked
            {
            }
            const auto after = snapshotS3ErrorCounters();

            expectRequestErrorDeltas(before, after, for_disk_s3, /*read=*/0, /*write=*/1);
            EXPECT_TRUE(server.scriptConsumedExactly());
            EXPECT_EQ(server.methods(), std::vector<std::string>{method});
        }
    }
}

}

TEST(S3ExpectedAnswers, ThrowingErrorReportOnAServerErrorCountsOnce)
{
    checkThrowingErrorReportCountsOnce({500, internal_error_body, {}}, "PUT", [](DB::S3::Client & client)
    {
        auto request = makePut();
        (void)client.PutObject(request);
    });
}

TEST(S3ExpectedAnswers, ThrowingErrorReportOnAnErrorInASuccessfulCopyCountsOnce)
{
    checkThrowingErrorReportCountsOnce({200, internal_error_body, {}}, "PUT", [](DB::S3::Client & client)
    {
        DB::S3::CopyObjectRequest request;
        request.SetBucket(bucket);
        request.SetKey(key);
        request.SetCopySource(bucket + "/source");
        (void)client.CopyObject(request);
    });
}

namespace
{

/// Sends a HEAD answered 404, under an `Expect404ResponseScope` when `scoped`; expects `read` counted errors.
void checkHead404(bool scoped, UInt64 read)
{
    for (bool for_disk_s3 : {false, true})
    {
        SCOPED_TRACE(for_disk_s3 ? "disk client" : "plain client");
        ExpectedAnswersScriptServer server(std::vector<ScriptedAnswer>{});
        auto client = makeExpectedAnswersClient(server.getUrl(), for_disk_s3, /*sdk_retries=*/0);

        DB::S3::HeadObjectRequest request;
        request.SetBucket(bucket);
        request.SetKey(key);

        const auto before = snapshotS3ErrorCounters();
        {
            std::optional<DB::Expect404ResponseScope> scope;
            if (scoped)
                scope.emplace();
            auto outcome = client->HeadObject(request);
            ASSERT_FALSE(outcome.IsSuccess());
            EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::NOT_FOUND);
        }
        const auto after = snapshotS3ErrorCounters();

        expectRequestErrorDeltas(before, after, for_disk_s3, read, /*write=*/0);
        EXPECT_TRUE(server.scriptConsumedExactly());
        EXPECT_EQ(server.headRequestCount(), 1u);
        EXPECT_TRUE(server.methods().empty());
    }
}

}

/// The scope only mutes the log.
TEST(S3ExpectedAnswers, Scoped404IsARequestError)
{
    checkHead404(/*scoped=*/true, /*read=*/1);
}

TEST(S3ExpectedAnswers, Unscoped404IsARequestError)
{
    checkHead404(/*scoped=*/false, /*read=*/1);
}

TEST(S3ExpectedAnswers, ScopeQueriesFollowTheScopesOnTheThread)
{
    using Scope = DB::Expect404ResponseScope;
    EXPECT_FALSE(Scope::is404Expected());
    {
        Scope outer;
        EXPECT_TRUE(Scope::is404Expected());
        {
            Scope inner;
            EXPECT_TRUE(Scope::is404Expected());
        }
        EXPECT_TRUE(Scope::is404Expected());
    }
    EXPECT_FALSE(Scope::is404Expected());
}

TEST(S3ExpectedAnswers, DeclaredGcsGenerationMatchAnswered412IsNotARequestError)
{
    checkOneAnswer({412, precondition_failed_body, {}}, "PUT", /*read=*/0, /*write=*/0, [](const DB::S3::Client & client)
    {
        auto request = makePut();
        request.SetAdditionalCustomHeaderValue("x-goog-if-generation-match", "0");
        request.setExpectedAnswers({.precondition_failed = true});
        auto outcome = client.PutObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::PRECONDITION_FAILED);
    });
}

TEST(S3ExpectedAnswers, UndeclaredGcsGenerationMatchAnswered412IsARequestError)
{
    checkOneAnswer({412, precondition_failed_body, {}}, "PUT", /*read=*/0, /*write=*/1, [](const DB::S3::Client & client)
    {
        auto request = makePut();
        request.SetAdditionalCustomHeaderValue("x-goog-if-generation-match", "0");
        auto outcome = client.PutObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::PRECONDITION_FAILED);
    });
}

TEST(S3ExpectedAnswers, ServerErrorIsARequestError)
{
    checkOneAnswer({500, internal_error_body, {}}, "PUT", /*read=*/0, /*write=*/1, [](const DB::S3::Client & client)
    {
        auto request = makePut();
        request.SetIfNoneMatch("*");
        auto outcome = client.PutObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::INTERNAL_SERVER_ERROR);
    });
}

/// `S3ObjectStorage::removeObjectIfTokenMatches` returns a 412 as `TokenMismatch`, so it declares the answer.
TEST(S3ExpectedAnswers, DeclaredConditionalDeleteAnswered412IsNotARequestError)
{
    (void)getContext();
    for (bool for_disk_s3 : {false, true})
    {
        SCOPED_TRACE(for_disk_s3 ? "disk client" : "plain client");
        ExpectedAnswersScriptServer server({{412, precondition_failed_body, {}}});
        DB::S3::URI uri;
        uri.bucket = bucket;
        auto object_storage = std::make_shared<DB::S3ObjectStorage>(
            makeExpectedAnswersUniqueClient(server.getUrl(), for_disk_s3, /*sdk_retries=*/0),
            std::make_unique<DB::S3Settings>(),
            uri,
            DB::S3Capabilities{},
            DB::ObjectStorageKeyGeneratorPtr{},
            "expected-answers-disk");

        const auto before = snapshotS3ErrorCounters();
        const auto result = object_storage->removeObjectIfTokenMatches(DB::StoredObject(key), "\"etag\"");
        const auto after = snapshotS3ErrorCounters();

        EXPECT_EQ(result.outcome, DB::ConditionalRemoveOutcome::TokenMismatch);
        expectRequestErrorDeltas(before, after, for_disk_s3, /*read=*/0, /*write=*/0);
        EXPECT_EQ(after.s3_error - before.s3_error, 0u);
        EXPECT_TRUE(server.scriptConsumedExactly());
        EXPECT_EQ(server.methods(), std::vector<std::string>{"DELETE"});
    }
}

namespace
{

const std::string no_such_key_body
    = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>NoSuchKey</Code>"
      "<Message>The specified key does not exist.</Message></Error>";

const std::string invalid_part_body
    = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>InvalidPart</Code>"
      "<Message>One or more of the specified parts could not be found.</Message></Error>";

const ScriptedAnswer precondition_failed{412, precondition_failed_body, {}};
const ScriptedAnswer no_such_key{404, no_such_key_body, {}};
const ScriptedAnswer invalid_part{400, invalid_part_body, {}};
const ScriptedAnswer internal_error{500, internal_error_body, {}};

/// A multipart upload of a one-part body: create, upload the part, the completion answers, abort after the failure.
std::vector<ScriptedAnswer> multipartScript(const std::vector<ScriptedAnswer> & completion_answers)
{
    std::vector<ScriptedAnswer> script{
        {200,
         "<?xml version=\"1.0\" encoding=\"UTF-8\"?><InitiateMultipartUploadResult><Bucket>" + bucket + "</Bucket><Key>" + key
             + "</Key><UploadId>upload-id</UploadId></InitiateMultipartUploadResult>",
         {}},
        {200, "", {{"ETag", "\"part-etag\""}}},
    };
    script.insert(script.end(), completion_answers.begin(), completion_answers.end());
    script.push_back({204, "", {}});
    return script;
}

enum class Condition : uint8_t
{
    None,
    IfNoneMatch,
    IfMatch,
};

DB::WriteSettings writeSettings(Condition condition, bool failure_is_expected)
{
    DB::WriteSettings settings;
    if (condition == Condition::IfNoneMatch)
        settings.object_storage_write_if_none_match = "*";
    if (condition == Condition::IfMatch)
        settings.object_storage_write_if_match = "\"etag\"";
    settings.object_storage_write_condition_failure_is_expected = failure_is_expected;
    return settings;
}

struct BufferWrite
{
    DB::WriteSettings write_settings;
    unsigned sdk_retries = 0;
    bool for_disk_s3 = false;
    UInt64 write_retries = 1;
    bool multipart = false;
    bool under_expect_404_scope = false;
    bool on_pool_thread = false;
    UInt64 request_timeout_ms = 0;
};

struct BufferWriteResult
{
    size_t tasks_on_caller_thread = 0;
    size_t tasks_off_caller_thread = 0;
    UInt64 request_read = 0;
    UInt64 request_write = 0;
    UInt64 request_write_throttling = 0;
    UInt64 disk_write = 0;
    UInt64 buffer_write = 0;
    UInt64 s3_error = 0;
    std::optional<std::pair<int, std::string>> thrown;
    /// The AWS error type and `<Code>` name of the thrown `S3Exception`.
    std::optional<Aws::S3::S3Errors> thrown_type;
    std::string thrown_name;
};

/// Writes a small body through `WriteBufferFromS3` against `server`; `finalize` sends the upload.
BufferWriteResult writeThroughBuffer(const ExpectedAnswersScriptServer & server, const BufferWrite & write)
{
    std::shared_ptr<DB::S3::Client> client
        = makeExpectedAnswersUniqueClient(server.getUrl(), write.for_disk_s3, write.sdk_retries, write.request_timeout_ms);

    DB::S3::S3RequestSettings request_settings;
    request_settings[DB::S3RequestSetting::max_unexpected_write_error_retries] = write.write_retries;
    if (write.multipart)
        request_settings[DB::S3RequestSetting::max_single_part_upload_size] = 1;

    const std::string payload = "payload";
    BufferWriteResult result;
    const auto before = snapshotS3ErrorCounters();
    auto on_caller_thread = std::make_shared<std::atomic<size_t>>(0);
    auto off_caller_thread = std::make_shared<std::atomic<size_t>>(0);
    {
        /// Declared before the buffer, so the buffer waits for its uploads before the pool goes away.
        std::optional<ThreadPool> pool;
        DB::ThreadPoolCallbackRunnerUnsafe<void> schedule;
        if (write.on_pool_thread)
        {
            /// Unlimited queue: an upload task schedules the final task from the pool thread,
            /// and a queue of one would block that call on the task that makes it.
            pool.emplace(
                CurrentMetrics::LocalThread,
                CurrentMetrics::LocalThreadActive,
                CurrentMetrics::LocalThreadScheduled,
                /*max_threads_=*/1,
                /*max_free_threads_=*/1,
                /*queue_size_=*/0);
            auto runner = DB::threadPoolCallbackRunnerUnsafe<void>(*pool, DB::ThreadName::UNKNOWN);
            schedule = [runner, caller = std::this_thread::get_id(), on_caller_thread, off_caller_thread](
                           std::function<void()> && task, Priority priority) mutable
            {
                return runner(
                    std::function<void()>(
                        [upload = std::move(task), caller, on_caller_thread, off_caller_thread]
                        {
                            if (std::this_thread::get_id() == caller)
                                ++*on_caller_thread;
                            else
                                ++*off_caller_thread;
                            upload();
                        }),
                    priority);
            };
        }

        DB::WriteBufferFromS3 buffer(
            client,
            bucket,
            key,
            DB::DBMS_DEFAULT_BUFFER_SIZE,
            request_settings,
            /*blob_log_=*/nullptr,
            /*object_metadata_=*/std::nullopt,
            schedule,
            write.write_settings);
        buffer.write(payload.data(), payload.size());

        std::optional<DB::Expect404ResponseScope> scope;
        if (write.under_expect_404_scope)
            scope.emplace();
        try
        {
            buffer.finalize();
        }
        catch (const DB::S3Exception & e)
        {
            /// `S3Exception::code` is the AWS error type and hides `Exception::code`.
            const DB::Exception & exception = e;
            result.thrown.emplace(exception.code(), exception.message());
            result.thrown_type = e.getS3ErrorCode();
            result.thrown_name = e.getExceptionName();
        }
    }
    const auto after = snapshotS3ErrorCounters();
    result.request_read = after.request_read - before.request_read;
    result.request_write = after.request_write - before.request_write;
    result.request_write_throttling = after.request_write_throttling - before.request_write_throttling;
    result.disk_write = after.disk_write - before.disk_write;
    result.buffer_write = after.buffer_write - before.buffer_write;
    result.s3_error = after.s3_error - before.s3_error;
    result.tasks_on_caller_thread = on_caller_thread->load();
    result.tasks_off_caller_thread = off_caller_thread->load();
    return result;
}

void expectS3ErrorThrown(const BufferWriteResult & result)
{
    ASSERT_TRUE(result.thrown.has_value()) << "finalize did not throw an S3Exception";
    EXPECT_EQ(result.thrown->first, DB::ErrorCodes::S3_ERROR);
}

/// The SDK has no modeled error for a conditional-write 412, so the name is the only typed signal.
void expectPreconditionFailedThrown(const BufferWriteResult & result)
{
    expectS3ErrorThrown(result);
    if (result.thrown)
        EXPECT_TRUE(result.thrown->second.contains("PreconditionFailed")) << result.thrown->second;
    ASSERT_TRUE(result.thrown_type.has_value());
    EXPECT_EQ(*result.thrown_type, Aws::S3::S3Errors::UNKNOWN);
    EXPECT_EQ(result.thrown_name, "PreconditionFailed");
}

/// Retry exhaustion on a missing key throws the modeled error type without a name.
void expectNoSuchKeyThrown(const BufferWriteResult & result)
{
    expectS3ErrorThrown(result);
    ASSERT_TRUE(result.thrown_type.has_value());
    EXPECT_EQ(*result.thrown_type, Aws::S3::S3Errors::NO_SUCH_KEY);
}

const std::vector<std::string> single_put{"PUT"};

}

TEST(S3ExpectedAnswers, DeclaredSinglePartPreconditionFailedIsSilent)
{
    ExpectedAnswersScriptServer server({precondition_failed});
    const auto result = writeThroughBuffer(server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true)});
    EXPECT_EQ(result.request_write, 0u);
    EXPECT_EQ(result.buffer_write, 0u);
    EXPECT_EQ(result.s3_error, 0u);
    expectPreconditionFailedThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.allMethods(), single_put);
}

/// The disk client rewrites the error message of a failed outcome; the declared answer must still be recognized.
TEST(S3ExpectedAnswers, DeclaredSinglePartPreconditionFailedIsSilentWithTheDiskClient)
{
    ExpectedAnswersScriptServer server({precondition_failed});
    const auto result = writeThroughBuffer(
        server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true), .for_disk_s3 = true});
    EXPECT_EQ(result.request_write, 0u);
    EXPECT_EQ(result.disk_write, 0u);
    EXPECT_EQ(result.buffer_write, 0u);
    EXPECT_EQ(result.s3_error, 0u);
    expectPreconditionFailedThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_put);
}

TEST(S3ExpectedAnswers, DeclaredIfMatchNoSuchKeyIsSilent)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = writeThroughBuffer(
        server, {.write_settings = writeSettings(Condition::IfMatch, /*failure_is_expected=*/true), .write_retries = 1});
    EXPECT_EQ(result.request_write, 0u);
    EXPECT_EQ(result.buffer_write, 0u);
    EXPECT_EQ(result.s3_error, 0u);
    expectNoSuchKeyThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.allMethods(), single_put);
}

/// The scope the CAS backend keeps around an `If-Match` write only mutes the log; the declaration decides the counters.
TEST(S3ExpectedAnswers, DeclaredIfMatchNoSuchKeyUnderALogScopeIsSilent)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = writeThroughBuffer(
        server,
        {.write_settings = writeSettings(Condition::IfMatch, /*failure_is_expected=*/true),
         .write_retries = 1,
         .under_expect_404_scope = true});
    EXPECT_EQ(result.request_write, 0u);
    EXPECT_EQ(result.buffer_write, 0u);
    EXPECT_EQ(result.s3_error, 0u);
    expectNoSuchKeyThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.allMethods(), single_put);
}

/// The token-conditional delete returns a 404 `NoSuchKey` as the `NotFound` outcome, also through the overload without
/// a control request, so no counter counts it.
TEST(S3ExpectedAnswers, ConditionalDeleteWithoutAControlRequestAnswered404NoSuchKeyIsNotARequestError)
{
    (void)getContext();
    for (bool for_disk_s3 : {false, true})
    {
        SCOPED_TRACE(for_disk_s3 ? "disk client" : "plain client");
        ExpectedAnswersScriptServer server({no_such_key});
        DB::S3::URI uri;
        uri.bucket = bucket;
        auto object_storage = std::make_shared<DB::S3ObjectStorage>(
            makeExpectedAnswersUniqueClient(server.getUrl(), for_disk_s3, /*sdk_retries=*/0),
            std::make_unique<DB::S3Settings>(),
            uri,
            DB::S3Capabilities{},
            DB::ObjectStorageKeyGeneratorPtr{},
            "expected-answers-disk");

        const auto before = snapshotS3ErrorCounters();
        const auto result = object_storage->removeObjectIfTokenMatches(DB::StoredObject(key), "\"etag\"");
        const auto after = snapshotS3ErrorCounters();

        EXPECT_EQ(result.outcome, DB::ConditionalRemoveOutcome::NotFound);
        expectRequestErrorDeltas(before, after, for_disk_s3, /*read=*/0, /*write=*/0);
        EXPECT_EQ(after.s3_error - before.s3_error, 0u);
        EXPECT_FALSE(DB::Expect404ResponseScope::is404Expected());
        EXPECT_TRUE(server.scriptConsumedExactly());
        EXPECT_EQ(server.methods(), std::vector<std::string>{"DELETE"});
    }
}

/// Control: a 404 `NoSuchBucket` is not the `NotFound` outcome, so the delete throws and `S3_ERROR` counts it.
TEST(S3ExpectedAnswers, ConditionalDeleteAnswered404NoSuchBucketThrowsAndCountsInS3Error)
{
    (void)getContext();
    const ScriptedAnswer no_such_bucket{
        404,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>NoSuchBucket</Code>"
        "<Message>The specified bucket does not exist.</Message></Error>",
        {}};
    for (bool for_disk_s3 : {false, true})
    {
        SCOPED_TRACE(for_disk_s3 ? "disk client" : "plain client");
        ExpectedAnswersScriptServer server({no_such_bucket});
        DB::S3::URI uri;
        uri.bucket = bucket;
        auto object_storage = std::make_shared<DB::S3ObjectStorage>(
            makeExpectedAnswersUniqueClient(server.getUrl(), for_disk_s3, /*sdk_retries=*/0),
            std::make_unique<DB::S3Settings>(),
            uri,
            DB::S3Capabilities{},
            DB::ObjectStorageKeyGeneratorPtr{},
            "expected-answers-disk");

        const auto before = snapshotS3ErrorCounters();
        std::optional<Aws::S3::S3Errors> thrown_type;
        try
        {
            object_storage->removeObjectIfTokenMatches(DB::StoredObject(key), "\"etag\"");
        }
        catch (const DB::S3Exception & e)
        {
            thrown_type = e.getS3ErrorCode();
        }
        const auto after = snapshotS3ErrorCounters();

        ASSERT_TRUE(thrown_type.has_value()) << "the delete did not throw an S3Exception";
        EXPECT_EQ(*thrown_type, Aws::S3::S3Errors::NO_SUCH_BUCKET);
        expectRequestErrorDeltas(before, after, for_disk_s3, /*read=*/0, /*write=*/1);
        EXPECT_EQ(after.s3_error - before.s3_error, 1u);
        EXPECT_TRUE(server.scriptConsumedExactly());
        EXPECT_EQ(server.methods(), std::vector<std::string>{"DELETE"});
    }
}

namespace
{

std::shared_ptr<DB::S3ObjectStorage> makeExpectedAnswersObjectStorage(
    const ExpectedAnswersScriptServer & server, bool for_disk_s3, unsigned sdk_retries = 0)
{
    DB::S3::URI uri;
    uri.bucket = bucket;
    return std::make_shared<DB::S3ObjectStorage>(
        makeExpectedAnswersUniqueClient(server.getUrl(), for_disk_s3, sdk_retries),
        std::make_unique<DB::S3Settings>(),
        uri,
        DB::S3Capabilities{},
        DB::ObjectStorageKeyGeneratorPtr{},
        "expected-answers-disk");
}

}

namespace
{

/// Sends one metadata request for a missing object through `request` and expects `read` counted errors.
void checkMetadataRequestForAMissingObject(
    const std::function<std::optional<DB::ObjectMetadata>(const DB::S3ObjectStorage &)> & request, UInt64 read)
{
    (void)getContext();
    ExpectedAnswersScriptServer server(std::vector<ScriptedAnswer>{});
    auto object_storage = makeExpectedAnswersObjectStorage(server, /*for_disk_s3=*/true);

    const auto before = snapshotS3ErrorCounters();
    const auto metadata = request(*object_storage);
    const auto after = snapshotS3ErrorCounters();

    EXPECT_FALSE(metadata.has_value());
    expectRequestErrorDeltas(before, after, /*for_disk_s3=*/true, read, /*write=*/0);
    EXPECT_EQ(after.s3_error - before.s3_error, 0u);
    EXPECT_EQ(server.headRequestCount(), 1u);
    EXPECT_TRUE(server.methods().empty());
}

}

TEST(S3ExpectedAnswers, DeclaredMetadataRequestForAMissingObjectIsNotARequestError)
{
    checkMetadataRequestForAMissingObject(
        [](const DB::S3ObjectStorage & storage)
        {
            return storage.tryGetObjectMetadataWithNativeToken(
                key, /*with_tags=*/false, DB::ObjectStorageControlRequest{.missing_object_is_expected = true});
        },
        /*read=*/0);
}

TEST(S3ExpectedAnswers, ControlRequestWithoutTheDeclarationForAMissingObjectIsARequestError)
{
    checkMetadataRequestForAMissingObject(
        [](const DB::S3ObjectStorage & storage)
        {
            return storage.tryGetObjectMetadataWithNativeToken(key, /*with_tags=*/false, DB::ObjectStorageControlRequest{});
        },
        /*read=*/1);
}

TEST(S3ExpectedAnswers, NativeTokenMetadataRequestForAMissingObjectIsARequestError)
{
    checkMetadataRequestForAMissingObject(
        [](const DB::S3ObjectStorage & storage)
        { return storage.tryGetObjectMetadataWithNativeToken(key, /*with_tags=*/false); },
        /*read=*/1);
}

TEST(S3ExpectedAnswers, UndeclaredMetadataRequestForAMissingObjectIsARequestError)
{
    checkMetadataRequestForAMissingObject(
        [](const DB::S3ObjectStorage & storage) { return storage.tryGetObjectMetadata(key, /*with_tags=*/false); },
        /*read=*/1);
}

namespace
{

/// A CAS HEAD that finds no object, e.g. the HEAD before writing a new blob body, through the backend's
/// default or single-attempt client profile. The single-attempt clone is cached on first use, so its presence
/// shows which profile the HEAD ran.
void checkCasHeadOfAMissingKey(bool single_attempt_control_plane)
{
    constexpr uint64_t attempt_timeout_ms = 5000;
    constexpr uint64_t connect_timeout_cap_ms = 3000;
    (void)getContext();
    ExpectedAnswersScriptServer server(std::vector<ScriptedAnswer>{});
    auto object_storage = makeExpectedAnswersObjectStorage(server, /*for_disk_s3=*/true);
    auto backend = std::make_shared<DB::Cas::ObjectStorageBackend>(
        object_storage, DB::Cas::ObjectStorageBackend::Mode::Native, single_attempt_control_plane, attempt_timeout_ms, connect_timeout_cap_ms);
    DB::Cas::tests::OperationForTest op(backend);

    const auto before = snapshotS3ErrorCounters();
    const auto head = (*op).head(key, DB::Cas::Retry::once());
    const auto after = snapshotS3ErrorCounters();

    EXPECT_FALSE(head.has_value());
    expectRequestErrorDeltas(before, after, /*for_disk_s3=*/true, /*read=*/0, /*write=*/0);
    EXPECT_EQ(after.s3_error - before.s3_error, 0u);
    EXPECT_EQ(server.headRequestCount(), 1u);
    EXPECT_TRUE(server.methods().empty());
    EXPECT_EQ(object_storage->hasSingleAttemptClientForTest(attempt_timeout_ms, connect_timeout_cap_ms), single_attempt_control_plane)
        << "the HEAD ran the other client profile";
}

}

/// The `CAS` suite prefix puts these in the CAS gtest gate.
TEST(CASObjectStorageBackendS3, HeadOfAMissingKeyIsNotARequestError)
{
    checkCasHeadOfAMissingKey(/*single_attempt_control_plane=*/false);
}

TEST(CASObjectStorageBackendS3, HeadOfAMissingKeyIsNotARequestErrorOnTheSingleAttemptClient)
{
    checkCasHeadOfAMissingKey(/*single_attempt_control_plane=*/true);
}

/// The CAS backend reads a conditional delete of a key that is already gone as `Gone`.
TEST(S3ExpectedAnswers, DeclaredConditionalDeleteAnswered404NoSuchKeyIsNotARequestError)
{
    (void)getContext();
    for (bool for_disk_s3 : {false, true})
    {
        SCOPED_TRACE(for_disk_s3 ? "disk client" : "plain client");
        ExpectedAnswersScriptServer server({no_such_key});
        auto object_storage = makeExpectedAnswersObjectStorage(server, for_disk_s3);

        const auto before = snapshotS3ErrorCounters();
        const auto result = object_storage->removeObjectIfTokenMatches(DB::StoredObject(key), "\"etag\"", DB::ObjectStorageControlRequest{});
        const auto after = snapshotS3ErrorCounters();

        EXPECT_EQ(result.outcome, DB::ConditionalRemoveOutcome::NotFound);
        expectRequestErrorDeltas(before, after, for_disk_s3, /*read=*/0, /*write=*/0);
        EXPECT_EQ(after.s3_error - before.s3_error, 0u);
        EXPECT_TRUE(server.scriptConsumedExactly());
        EXPECT_EQ(server.methods(), std::vector<std::string>{"DELETE"});
    }
}

TEST(S3ExpectedAnswers, DeclaredConditionalDeleteAnswered404NoSuchBucketCounts)
{
    (void)getContext();
    const ScriptedAnswer no_such_bucket{404, no_such_bucket_document, {}};
    ExpectedAnswersScriptServer server({no_such_bucket});
    auto object_storage = makeExpectedAnswersObjectStorage(server, /*for_disk_s3=*/true);

    const auto before = snapshotS3ErrorCounters();
    std::optional<Aws::S3::S3Errors> thrown_type;
    {
        /// A log scope around the call changes no counter.
        DB::Expect404ResponseScope absent_key_is_already_removed;
        try
        {
            object_storage->removeObjectIfTokenMatches(DB::StoredObject(key), "\"etag\"", DB::ObjectStorageControlRequest{});
        }
        catch (const DB::S3Exception & e)
        {
            thrown_type = e.getS3ErrorCode();
        }
    }
    const auto after = snapshotS3ErrorCounters();

    ASSERT_TRUE(thrown_type.has_value()) << "the delete did not throw an S3Exception";
    EXPECT_EQ(*thrown_type, Aws::S3::S3Errors::NO_SUCH_BUCKET);
    expectRequestErrorDeltas(before, after, /*for_disk_s3=*/true, /*read=*/0, /*write=*/1);
    EXPECT_EQ(after.s3_error - before.s3_error, 1u);
    EXPECT_TRUE(server.scriptConsumedExactly());
}

/// A batch of one key is sent as one conditional `DeleteObject` and keeps the declaration.
TEST(S3ExpectedAnswers, DeclaredConditionalBatchOfOneKeyAnswered404NoSuchKeyIsNotARequestError)
{
    (void)getContext();
    ExpectedAnswersScriptServer server({no_such_key});
    auto object_storage = makeExpectedAnswersObjectStorage(server, /*for_disk_s3=*/true);

    std::vector<DB::ConditionalRemoveObject> objects{{DB::StoredObject(key), "\"etag\""}};
    const auto before = snapshotS3ErrorCounters();
    const auto results = object_storage->removeObjectsIfTokensMatch(std::move(objects), DB::ObjectStorageControlRequest{});
    const auto after = snapshotS3ErrorCounters();

    ASSERT_EQ(results.size(), 1u);
    ASSERT_TRUE(results[0].has_value());
    EXPECT_EQ(results[0]->outcome, DB::ConditionalRemoveOutcome::NotFound);
    expectRequestErrorDeltas(before, after, /*for_disk_s3=*/true, /*read=*/0, /*write=*/0);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), std::vector<std::string>{"DELETE"});
}

/// A 404 to a whole `DeleteObjects` request says nothing about any one key, so it counts, even as `NoSuchKey`.
TEST(S3ExpectedAnswers, DeclaredConditionalBatchAnswered404Counts)
{
    (void)getContext();
    ExpectedAnswersScriptServer server({no_such_key});
    auto object_storage = makeExpectedAnswersObjectStorage(server, /*for_disk_s3=*/true);

    std::vector<DB::ConditionalRemoveObject> objects{{DB::StoredObject("first"), "\"etag-1\""}, {DB::StoredObject("second"), "\"etag-2\""}};
    const auto before = snapshotS3ErrorCounters();
    bool thrown = false;
    {
        /// A log scope around the call changes no counter.
        DB::Expect404ResponseScope absent_key_is_already_removed;
        try
        {
            object_storage->removeObjectsIfTokensMatch(std::move(objects), DB::ObjectStorageControlRequest{});
        }
        catch (const DB::Exception &)
        {
            thrown = true;
        }
    }
    const auto after = snapshotS3ErrorCounters();

    EXPECT_TRUE(thrown);
    expectRequestErrorDeltas(before, after, /*for_disk_s3=*/true, /*read=*/0, /*write=*/1);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), std::vector<std::string>{"POST"});
}

/// The Iceberg and backup shape: a condition without the declaration counts at both layers.
TEST(S3ExpectedAnswers, UndeclaredSinglePartPreconditionFailedCounts)
{
    ExpectedAnswersScriptServer server({precondition_failed});
    const auto result = writeThroughBuffer(server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/false)});
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectPreconditionFailedThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_put);
}

TEST(S3ExpectedAnswers, UndeclaredSinglePartPreconditionFailedCountsWithTheDiskClient)
{
    ExpectedAnswersScriptServer server({precondition_failed});
    const auto result = writeThroughBuffer(
        server, {.write_settings = writeSettings(Condition::IfMatch, /*failure_is_expected=*/false), .for_disk_s3 = true});
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.disk_write, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectPreconditionFailedThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_put);
}

TEST(S3ExpectedAnswers, UndeclaredMultipartCompletionPreconditionFailedCounts)
{
    ExpectedAnswersScriptServer server(multipartScript({precondition_failed}));
    const auto result = writeThroughBuffer(
        server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/false), .write_retries = 3, .multipart = true});
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectPreconditionFailedThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), (std::vector<std::string>{"POST", "PUT", "POST", "DELETE"}));
}

TEST(S3ExpectedAnswers, UnconditionalPutAnswered412CountsEverywhere)
{
    ExpectedAnswersScriptServer server({precondition_failed});
    const auto result = writeThroughBuffer(server, {.write_settings = writeSettings(Condition::None, /*failure_is_expected=*/true)});
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectPreconditionFailedThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
}

TEST(S3ExpectedAnswers, SinglePartServerErrorCounts)
{
    ExpectedAnswersScriptServer server({internal_error, internal_error, internal_error});
    const auto result = writeThroughBuffer(
        server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true), .sdk_retries = 2, .write_retries = 4});
    EXPECT_EQ(result.request_write, 3u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
}

TEST(S3ExpectedAnswers, DeclaredMultipartCompletionPreconditionFailedIsSilent)
{
    ExpectedAnswersScriptServer server(multipartScript({precondition_failed}));
    const auto result = writeThroughBuffer(
        server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true), .write_retries = 3, .multipart = true});
    EXPECT_EQ(result.request_write, 0u);
    EXPECT_EQ(result.buffer_write, 0u);
    EXPECT_EQ(result.s3_error, 0u);
    expectPreconditionFailedThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), (std::vector<std::string>{"POST", "PUT", "POST", "DELETE"}));
}

/// The declaration travels on the request, so it holds on the pool thread that sends it.
TEST(S3ExpectedAnswers, DeclaredSinglePartPreconditionFailedOnAPoolThreadIsSilent)
{
    ExpectedAnswersScriptServer server({precondition_failed});
    const auto result = writeThroughBuffer(
        server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true), .on_pool_thread = true});
    EXPECT_EQ(result.tasks_on_caller_thread, 0u);
    EXPECT_EQ(result.tasks_off_caller_thread, 1u);
    EXPECT_EQ(result.request_write, 0u);
    EXPECT_EQ(result.buffer_write, 0u);
    EXPECT_EQ(result.s3_error, 0u);
    expectPreconditionFailedThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_put);
}

TEST(S3ExpectedAnswers, DeclaredMultipartCompletionPreconditionFailedOnAPoolThreadIsSilent)
{
    ExpectedAnswersScriptServer server(multipartScript({precondition_failed}));
    const auto result = writeThroughBuffer(
        server,
        {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true),
         .write_retries = 3,
         .multipart = true,
         .on_pool_thread = true});
    /// The part upload and the completion, both on the pool thread.
    EXPECT_EQ(result.tasks_on_caller_thread, 0u);
    EXPECT_EQ(result.tasks_off_caller_thread, 2u);
    EXPECT_EQ(result.request_write, 0u);
    EXPECT_EQ(result.buffer_write, 0u);
    EXPECT_EQ(result.s3_error, 0u);
    expectPreconditionFailedThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), (std::vector<std::string>{"POST", "PUT", "POST", "DELETE"}));
}

/// The declaration belongs to the declared request: a following undeclared 412 on the same thread counts.
TEST(S3ExpectedAnswers, DeclarationDoesNotReachTheNextRequest)
{
    ExpectedAnswersScriptServer server({precondition_failed, precondition_failed});
    const auto declared = writeThroughBuffer(server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true)});
    EXPECT_EQ(declared.request_write, 0u);
    expectPreconditionFailedThrown(declared);

    auto client = makeExpectedAnswersClient(server.getUrl(), /*for_disk_s3=*/false, /*sdk_retries=*/0);
    auto request = makePut();
    request.SetIfNoneMatch("*");
    const auto before = snapshotS3ErrorCounters();
    auto outcome = client->PutObject(request);
    const auto after = snapshotS3ErrorCounters();
    ASSERT_FALSE(outcome.IsSuccess());
    EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::PRECONDITION_FAILED);
    expectRequestErrorDeltas(before, after, /*for_disk_s3=*/false, /*read=*/0, /*write=*/1);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), (std::vector<std::string>{"PUT", "PUT"}));
}

TEST(S3ExpectedAnswers, SdkRetried500ThenDeclared412IsSilentAtTheOperationLayer)
{
    ExpectedAnswersScriptServer server({internal_error, precondition_failed});
    const auto result = writeThroughBuffer(server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true), .sdk_retries = 2});
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.buffer_write, 0u);
    EXPECT_EQ(result.s3_error, 0u);
    expectPreconditionFailedThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), (std::vector<std::string>{"PUT", "PUT"}));
}

/// Every layer needs the parsed name: a 412 whose body does not name `PreconditionFailed` counts everywhere.
TEST(S3ExpectedAnswers, Unparsable412BodyCounts)
{
    ExpectedAnswersScriptServer server({{412, "the condition did not hold", {}}});
    const auto result = writeThroughBuffer(server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true)});
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
}

TEST(S3ExpectedAnswers, CompletionExhaustedOnTransientErrorsCounts)
{
    ExpectedAnswersScriptServer server(multipartScript({no_such_key, invalid_part, invalid_part}));
    const auto result = writeThroughBuffer(
        server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true), .write_retries = 3, .multipart = true});
    EXPECT_EQ(result.request_write, 3u);
    EXPECT_EQ(result.buffer_write, 3u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
}

TEST(S3ExpectedAnswers, CompletionDeclaredThenRealFailureCounts)
{
    ExpectedAnswersScriptServer server(multipartScript({no_such_key, invalid_part, invalid_part}));
    const auto result = writeThroughBuffer(
        server, {.write_settings = writeSettings(Condition::IfMatch, /*failure_is_expected=*/true), .write_retries = 3, .multipart = true});
    EXPECT_EQ(result.request_write, 2u);
    EXPECT_EQ(result.buffer_write, 2u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
}

TEST(S3ExpectedAnswers, CompletionExhaustedOnDeclaredNoSuchKeyIsSilent)
{
    ExpectedAnswersScriptServer server(multipartScript({no_such_key, no_such_key, no_such_key}));
    const auto result = writeThroughBuffer(
        server, {.write_settings = writeSettings(Condition::IfMatch, /*failure_is_expected=*/true), .write_retries = 3, .multipart = true});
    EXPECT_EQ(result.request_write, 0u);
    EXPECT_EQ(result.buffer_write, 0u);
    EXPECT_EQ(result.s3_error, 0u);
    expectNoSuchKeyThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
}

TEST(S3ExpectedAnswers, CompletionTransientThenDeclared412IsSilent)
{
    ExpectedAnswersScriptServer server(multipartScript({invalid_part, precondition_failed}));
    const auto result = writeThroughBuffer(
        server, {.write_settings = writeSettings(Condition::IfMatch, /*failure_is_expected=*/true), .write_retries = 3, .multipart = true});
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 0u);
    expectPreconditionFailedThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
}

namespace
{

const ScriptedAnswer no_such_upload{
    404,
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>NoSuchUpload</Code>"
    "<Message>The specified multipart upload does not exist.</Message></Error>",
    {}};

}

/// Only the conditional `PutObject` and `CompleteMultipartUpload` carry the declaration: a part answered 404 counts.
TEST(S3ExpectedAnswers, DeclaredIfMatchWritePartAnswered404Counts)
{
    ExpectedAnswersScriptServer server({multipartScript({}).front(), no_such_key, {204, "", {}}});
    const auto result = writeThroughBuffer(
        server,
        {.write_settings = writeSettings(Condition::IfMatch, /*failure_is_expected=*/true),
         .write_retries = 1,
         .multipart = true,
         .under_expect_404_scope = true});
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), (std::vector<std::string>{"POST", "PUT", "DELETE"}));
}

TEST(S3ExpectedAnswers, DeclaredIfMatchWriteCreateAnswered404Counts)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = writeThroughBuffer(
        server,
        {.write_settings = writeSettings(Condition::IfMatch, /*failure_is_expected=*/true),
         .write_retries = 1,
         .multipart = true,
         .under_expect_404_scope = true});
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), std::vector<std::string>{"POST"});
}

/// The completion's declared 412 is silent; the abort that follows is a request of its own, and its 404 counts.
TEST(S3ExpectedAnswers, DeclaredIfMatchWriteAbortAnswered404Counts)
{
    auto script = multipartScript({precondition_failed});
    script.back() = no_such_key;
    ExpectedAnswersScriptServer server(script);
    const auto result = writeThroughBuffer(
        server,
        {.write_settings = writeSettings(Condition::IfMatch, /*failure_is_expected=*/true),
         .write_retries = 1,
         .multipart = true,
         .under_expect_404_scope = true});
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectPreconditionFailedThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), (std::vector<std::string>{"POST", "PUT", "POST", "DELETE"}));
}

/// A missing upload is not a missing key, and the HEAD the client then sends to look for the object is a new request
/// without the declaration: both 404 answers count.
TEST(S3ExpectedAnswers, DeclaredIfMatchCompletionNoSuchUploadAndItsHeadCount)
{
    ExpectedAnswersScriptServer server(multipartScript({no_such_upload}));
    const auto result = writeThroughBuffer(
        server,
        {.write_settings = writeSettings(Condition::IfMatch, /*failure_is_expected=*/true),
         .write_retries = 1,
         .multipart = true,
         .under_expect_404_scope = true});
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.request_read, 1u);
    expectS3ErrorThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.allMethods(), (std::vector<std::string>{"POST", "PUT", "POST", "HEAD", "DELETE"}));
}

namespace
{

/// Failures that are not a failed condition but carry the `PreconditionFailed` token in their message.
const ScriptedAnswer access_denied_mentioning_precondition{
    403,
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>AccessDenied</Code>"
    "<Message>Access denied for prefix PreconditionFailed/</Message></Error>",
    {}};

const ScriptedAnswer slow_down_mentioning_precondition{
    503,
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>SlowDown</Code>"
    "<Message>Reduce your request rate for prefix PreconditionFailed/</Message></Error>",
    {}};

const ScriptedAnswer invalid_part_mentioning_precondition{
    400,
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>InvalidPart</Code>"
    "<Message>Part of upload PreconditionFailed/1 could not be found.</Message></Error>",
    {}};

/// A 412 whose `<Code>` contradicts the token in its message: the parsed code decides.
const ScriptedAnswer precondition_failed_coded_no_such_key{
    412,
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>NoSuchKey</Code>"
    "<Message>The key PreconditionFailed/object does not exist.</Message></Error>",
    {}};

const ScriptedAnswer no_such_key_mentioning_precondition{
    404,
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>NoSuchKey</Code>"
    "<Message>The key PreconditionFailed/object does not exist.</Message></Error>",
    {}};

}

TEST(S3ExpectedAnswers, DeclaredWriteAnswered403MentioningPreconditionCounts)
{
    ExpectedAnswersScriptServer server({access_denied_mentioning_precondition});
    const auto result = writeThroughBuffer(server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true)});
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_put);
}

/// The request layer counts a 503 as throttling, never as a request error; the operation layers still count it.
TEST(S3ExpectedAnswers, DeclaredWriteAnswered503MentioningPreconditionCounts)
{
    ExpectedAnswersScriptServer server({slow_down_mentioning_precondition});
    const auto result = writeThroughBuffer(server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true)});
    EXPECT_EQ(result.request_write, 0u);
    EXPECT_EQ(result.request_write_throttling, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_put);
}

/// A missing key is declared only for `If-Match`; the token in the message does not change that.
TEST(S3ExpectedAnswers, DeclaredIfNoneMatchNoSuchKeyMentioningPreconditionCounts)
{
    ExpectedAnswersScriptServer server({no_such_key_mentioning_precondition});
    const auto result = writeThroughBuffer(
        server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true), .write_retries = 1});
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_put);
}

/// Every layer needs the parsed `<Code>` to say `PreconditionFailed`; a token in the message does not override a
/// different code.
TEST(S3ExpectedAnswers, Declared412WithAContradictoryCodeCounts)
{
    ExpectedAnswersScriptServer server({precondition_failed_coded_no_such_key});
    const auto result = writeThroughBuffer(
        server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true), .write_retries = 1});
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_put);
}

/// An empty `<Code>` names no failed condition, whatever the message says.
TEST(S3ExpectedAnswers, Declared412WithAnEmptyCodeCounts)
{
    ExpectedAnswersScriptServer server({{
        412,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code></Code><Message>Bad key PreconditionFailed/object</Message></Error>",
        {}}});
    const auto result = writeThroughBuffer(
        server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true), .write_retries = 1});
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result);
    EXPECT_TRUE(result.thrown_name.empty()) << result.thrown_name;
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_put);
}

TEST(S3ExpectedAnswers, DeclaredCompletionExhaustedOnTransientMentioningPreconditionCounts)
{
    ExpectedAnswersScriptServer server(multipartScript({invalid_part_mentioning_precondition}));
    const auto result = writeThroughBuffer(
        server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true), .write_retries = 1, .multipart = true});
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), (std::vector<std::string>{"POST", "PUT", "POST", "DELETE"}));
}

namespace
{

const std::string no_such_bucket_body
    = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>NoSuchBucket</Code>"
      "<Message>The specified bucket does not exist.</Message></Error>";

/// A 404 without an error document: the SDK has no `<Code>` to parse.
const ScriptedAnswer bare_not_found{404, "", {}};

struct BufferRead
{
    UInt64 read_retries = 1;
    unsigned sdk_retries = 0;
    /// Sets `ReadSettings::object_storage_missing_object_is_expected`.
    bool missing_object_expected = false;
    bool under_expect_404_scope = false;
    std::string expected_etag = {};
    bool for_disk_s3 = false;
};

struct BufferReadResult
{
    UInt64 request_read = 0;
    UInt64 disk_read = 0;
    UInt64 buffer_read = 0;
    UInt64 s3_error = 0;
    UInt64 changed_during_read = 0;
    std::optional<std::pair<int, std::string>> thrown;
    std::optional<Aws::S3::S3Errors> thrown_s3_error_type;
};

/// Reads the object through `ReadBufferFromS3` against `server`; the first `eof` sends the GET.
BufferReadResult readThroughBuffer(const ExpectedAnswersScriptServer & server, const BufferRead & read)
{
    auto client = makeExpectedAnswersClient(server.getUrl(), read.for_disk_s3, read.sdk_retries);

    DB::S3::S3RequestSettings request_settings;
    request_settings[DB::S3RequestSetting::max_single_read_retries] = read.read_retries;
    DB::ReadSettings read_settings;
    read_settings.object_storage_missing_object_is_expected = read.missing_object_expected;

    BufferReadResult result;
    const auto before = snapshotS3ErrorCounters();
    {
        DB::ReadBufferFromS3 buffer(
            client,
            bucket,
            key,
            /*version_id_=*/"",
            request_settings,
            read_settings,
            /*use_external_buffer=*/false,
            /*offset_=*/0,
            /*read_until_position_=*/0,
            /*restricted_seek_=*/false,
            /*file_size=*/std::nullopt,
            /*credentials_refresh_callback_=*/[] { return std::unique_ptr<const DB::S3::Client>{}; },
            /*blob_storage_log_=*/{},
            read.expected_etag);

        std::optional<DB::Expect404ResponseScope> scope;
        if (read.under_expect_404_scope)
            scope.emplace();
        try
        {
            buffer.eof();
        }
        catch (const DB::S3Exception & e)
        {
            /// `S3Exception::code` is the AWS error type and hides `Exception::code`.
            const DB::Exception & exception = e;
            result.thrown.emplace(exception.code(), exception.message());
            result.thrown_s3_error_type = e.getS3ErrorCode();
        }
        catch (const DB::Exception & e)
        {
            result.thrown.emplace(e.code(), e.message());
        }
    }
    const auto after = snapshotS3ErrorCounters();
    result.request_read = after.request_read - before.request_read;
    result.disk_read = after.disk_read - before.disk_read;
    result.buffer_read = after.buffer_read - before.buffer_read;
    result.s3_error = after.s3_error - before.s3_error;
    result.changed_during_read = after.changed_during_read - before.changed_during_read;
    return result;
}

void expectS3ErrorThrown(const BufferReadResult & result, Aws::S3::S3Errors error_type)
{
    ASSERT_TRUE(result.thrown.has_value()) << "the read did not throw";
    EXPECT_EQ(result.thrown->first, DB::ErrorCodes::S3_ERROR);
    ASSERT_TRUE(result.thrown_s3_error_type.has_value()) << "the read threw something other than an S3Exception";
    EXPECT_EQ(*result.thrown_s3_error_type, error_type);
}

const std::vector<std::string> single_get{"GET"};

}

TEST(S3ExpectedAnswers, Declared404ReadIsSilent)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = readThroughBuffer(server, {.read_retries = 4, .missing_object_expected = true});
    EXPECT_EQ(result.request_read, 0u);
    EXPECT_EQ(result.buffer_read, 0u);
    EXPECT_EQ(result.s3_error, 0u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::NO_SUCH_KEY);
    /// `NO_SUCH_KEY` is not retried even though the limit allows four attempts.
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

/// The scope alone declares nothing: the 404 counts at every layer, as with no scope.
TEST(S3ExpectedAnswers, Scoped404ReadCounts)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = readThroughBuffer(server, {.read_retries = 4, .under_expect_404_scope = true});
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.buffer_read, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::NO_SUCH_KEY);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

TEST(S3ExpectedAnswers, Scoped404ReadCountsWithTheDiskClient)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = readThroughBuffer(server, {.read_retries = 4, .under_expect_404_scope = true, .for_disk_s3 = true});
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.disk_read, 1u);
    EXPECT_EQ(result.buffer_read, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::NO_SUCH_KEY);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

TEST(S3ExpectedAnswers, Unscoped404ReadCounts)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = readThroughBuffer(server, {.read_retries = 4});
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.buffer_read, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::NO_SUCH_KEY);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

/// A 404 without an error document confirms no missing key, so it counts even when a missing object is declared.
TEST(S3ExpectedAnswers, DeclaredResourceNotFoundReadCounts)
{
    ExpectedAnswersScriptServer server({bare_not_found});
    const auto result = readThroughBuffer(server, {.read_retries = 1, .missing_object_expected = true, .under_expect_404_scope = true});
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.buffer_read, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::RESOURCE_NOT_FOUND);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

TEST(S3ExpectedAnswers, UnscopedResourceNotFoundReadCounts)
{
    ExpectedAnswersScriptServer server({bare_not_found});
    const auto result = readThroughBuffer(server, {.read_retries = 1});
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.buffer_read, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::RESOURCE_NOT_FOUND);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

TEST(S3ExpectedAnswers, ConditionalGet412Counts)
{
    ExpectedAnswersScriptServer server({precondition_failed});
    const auto result = readThroughBuffer(server, {.read_retries = 4, .expected_etag = "\"etag\""});
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.buffer_read, 1u);
    EXPECT_EQ(result.changed_during_read, 1u);
    EXPECT_EQ(result.s3_error, 0u);
    ASSERT_TRUE(result.thrown.has_value()) << "the read did not throw";
    EXPECT_EQ(result.thrown->first, DB::ErrorCodes::S3_OBJECT_CHANGED_DURING_READ);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

/// Only the `NoSuchKey` name confirms a missing key; `NoSuchLFy` has its hash and so its SDK error type.
TEST(S3ExpectedAnswers, DeclaredReadAnswered404WithACodeHashedLikeNoSuchKeyCounts)
{
    ExpectedAnswersScriptServer server({{
        404,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>NoSuchLFy</Code><Message>Not a missing key.</Message></Error>",
        {}}});
    const auto result = readThroughBuffer(server, {.read_retries = 1, .missing_object_expected = true, .under_expect_404_scope = true});
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.buffer_read, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::NO_SUCH_KEY);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

/// A declared missing object is a missing key: a missing bucket counts at every layer.
TEST(S3ExpectedAnswers, DeclaredNoSuchBucketReadCounts)
{
    ExpectedAnswersScriptServer server({{404, no_such_bucket_body, {}}});
    const auto result = readThroughBuffer(server, {.read_retries = 4, .missing_object_expected = true, .under_expect_404_scope = true});
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.buffer_read, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::NO_SUCH_BUCKET);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

namespace
{

/// The SDK takes the error type from the `<Code>` name, whatever the status.
const ScriptedAnswer server_error_named_no_such_key{500, no_such_key_body, {}};

const ScriptedAnswer bad_request_named_resource_not_found{
    400,
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>ResourceNotFound</Code>"
    "<Message>The resource was not found.</Message></Error>",
    {}};

}

TEST(S3ExpectedAnswers, DeclaredServerErrorNamedNoSuchKeyReadCounts)
{
    ExpectedAnswersScriptServer server({server_error_named_no_such_key});
    const auto result = readThroughBuffer(server, {.read_retries = 4, .missing_object_expected = true, .under_expect_404_scope = true});
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.buffer_read, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::NO_SUCH_KEY);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

TEST(S3ExpectedAnswers, DeclaredBadRequestNamedResourceNotFoundReadCounts)
{
    ExpectedAnswersScriptServer server({bad_request_named_resource_not_found});
    const auto result = readThroughBuffer(server, {.read_retries = 1, .missing_object_expected = true, .under_expect_404_scope = true});
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.buffer_read, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::RESOURCE_NOT_FOUND);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

TEST(S3ExpectedAnswers, Declared404ReadIsSilentWithTheDiskClient)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = readThroughBuffer(server, {.read_retries = 4, .missing_object_expected = true, .under_expect_404_scope = true, .for_disk_s3 = true});
    EXPECT_EQ(result.request_read, 0u);
    EXPECT_EQ(result.disk_read, 0u);
    EXPECT_EQ(result.buffer_read, 0u);
    EXPECT_EQ(result.s3_error, 0u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::NO_SUCH_KEY);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

TEST(S3ExpectedAnswers, DeclaredServerErrorNamedNoSuchKeyReadCountsWithTheDiskClient)
{
    ExpectedAnswersScriptServer server({server_error_named_no_such_key});
    const auto result = readThroughBuffer(server, {.read_retries = 4, .missing_object_expected = true, .for_disk_s3 = true});
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.disk_read, 1u);
    EXPECT_EQ(result.buffer_read, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::NO_SUCH_KEY);
    if (result.thrown)
    {
        EXPECT_TRUE(result.thrown->second.contains("This error happened for S3 disk")) << result.thrown->second;
        EXPECT_FALSE(result.thrown->second.contains("expected for S3 disk")) << result.thrown->second;
    }
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

TEST(S3ExpectedAnswers, DeclaredBadRequestNamedResourceNotFoundReadCountsWithTheDiskClient)
{
    ExpectedAnswersScriptServer server({bad_request_named_resource_not_found});
    const auto result = readThroughBuffer(server, {.read_retries = 1, .missing_object_expected = true, .for_disk_s3 = true});
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.disk_read, 1u);
    EXPECT_EQ(result.buffer_read, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::RESOURCE_NOT_FOUND);
    if (result.thrown)
        EXPECT_FALSE(result.thrown->second.contains("expected for S3 disk")) << result.thrown->second;
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

/// The disk client says "expected" for an answer it does not count, and for any error under the 404 scope.
TEST(S3ExpectedAnswers, DiskClientCallsADeclared404Expected)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = readThroughBuffer(server, {.read_retries = 1, .missing_object_expected = true, .for_disk_s3 = true});
    EXPECT_EQ(result.request_read, 0u);
    ASSERT_TRUE(result.thrown.has_value());
    EXPECT_TRUE(result.thrown->second.contains("This error is expected for S3 disk")) << result.thrown->second;
}

/// The log scope alone declares nothing, so the 404 counts, but the scoped caller handles it: it is called expected.
TEST(S3ExpectedAnswers, DiskClientCallsAScopedUndeclared404Expected)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = readThroughBuffer(server, {.read_retries = 1, .under_expect_404_scope = true, .for_disk_s3 = true});
    EXPECT_EQ(result.request_read, 1u);
    ASSERT_TRUE(result.thrown.has_value());
    EXPECT_TRUE(result.thrown->second.contains("This error is expected for S3 disk")) << result.thrown->second;
    EXPECT_FALSE(result.thrown->second.contains("happened for S3 disk")) << result.thrown->second;
}

/// A 404 without an error document counts as a request error, so outside the scope the message must not call it expected.
TEST(S3ExpectedAnswers, DiskClientDoesNotCallADeclaredBodyless404Expected)
{
    ExpectedAnswersScriptServer server({bare_not_found});
    const auto result = readThroughBuffer(server, {.read_retries = 1, .missing_object_expected = true, .for_disk_s3 = true});
    EXPECT_EQ(result.request_read, 1u);
    ASSERT_TRUE(result.thrown.has_value());
    EXPECT_TRUE(result.thrown->second.contains("This error happened for S3 disk")) << result.thrown->second;
}

TEST(S3ExpectedAnswers, DiskClientDoesNotCallAnUnscoped404Expected)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = readThroughBuffer(server, {.read_retries = 1, .for_disk_s3 = true});
    ASSERT_TRUE(result.thrown.has_value());
    EXPECT_TRUE(result.thrown->second.contains("This error happened for S3 disk")) << result.thrown->second;
    EXPECT_FALSE(result.thrown->second.contains("expected for S3 disk")) << result.thrown->second;
}

TEST(S3ExpectedAnswers, DiskClientCallsAScopedServerErrorExpected)
{
    ExpectedAnswersScriptServer server({internal_error, internal_error, internal_error});
    const auto result = readThroughBuffer(server, {.read_retries = 1, .under_expect_404_scope = true, .for_disk_s3 = true});
    ASSERT_TRUE(result.thrown.has_value());
    EXPECT_TRUE(result.thrown->second.contains("This error is expected for S3 disk")) << result.thrown->second;
    EXPECT_FALSE(result.thrown->second.contains("happened for S3 disk")) << result.thrown->second;
}

TEST(S3ExpectedAnswers, DiskClientCallsAScopedMissingBucketExpected)
{
    ExpectedAnswersScriptServer server({{404, no_such_bucket_body, {}}});
    const auto result = readThroughBuffer(server, {.read_retries = 1, .under_expect_404_scope = true, .for_disk_s3 = true});
    ASSERT_TRUE(result.thrown.has_value());
    EXPECT_TRUE(result.thrown->second.contains("This error is expected for S3 disk")) << result.thrown->second;
}

namespace
{

std::unique_ptr<DB::ReadBufferFromS3> makeReader(const std::shared_ptr<DB::S3::Client> & client, const DB::ReadSettings & read_settings)
{
    DB::S3::S3RequestSettings request_settings;
    request_settings[DB::S3RequestSetting::max_single_read_retries] = 1;
    return std::make_unique<DB::ReadBufferFromS3>(
        client,
        bucket,
        key,
        /*version_id_=*/"",
        request_settings,
        read_settings,
        /*use_external_buffer=*/false,
        /*offset_=*/0,
        /*read_until_position_=*/0,
        /*restricted_seek_=*/false,
        /*file_size=*/std::nullopt);
}

}

/// The declaration travels with the reader: a later GET that finds the object gone still throws `NoSuchKey`, but no
/// counter counts it.
TEST(S3ExpectedAnswers, DeclaredReaderGetAfterASuccessIsNotCounted)
{
    ExpectedAnswersScriptServer server({{200, "payload", {}}, no_such_key});
    auto client = makeExpectedAnswersClient(server.getUrl(), /*for_disk_s3=*/false, /*sdk_retries=*/0);
    DB::ReadSettings read_settings;
    read_settings.object_storage_missing_object_is_expected = true;
    auto buffer = makeReader(client, read_settings);

    std::string first;
    DB::readStringUntilEOF(first, *buffer);
    EXPECT_EQ(first, "payload");

    buffer->seek(0, SEEK_SET);
    const auto before = snapshotS3ErrorCounters();
    std::optional<Aws::S3::S3Errors> thrown_type;
    try
    {
        buffer->eof();
    }
    catch (const DB::S3Exception & e)
    {
        thrown_type = e.getS3ErrorCode();
    }
    const auto after = snapshotS3ErrorCounters();

    ASSERT_TRUE(thrown_type.has_value()) << "the GET did not throw an S3Exception";
    EXPECT_EQ(*thrown_type, Aws::S3::S3Errors::NO_SUCH_KEY);
    expectRequestErrorDeltas(before, after, /*for_disk_s3=*/false, /*read=*/0, /*write=*/0);
    EXPECT_EQ(after.buffer_read - before.buffer_read, 0u);
    EXPECT_EQ(after.s3_error - before.s3_error, 0u);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.allMethods(), (std::vector<std::string>{"GET", "GET"}));
}

/// Each attempt is decided on its own answer: an undeclared answer the SDK retries counts once, the declared one
/// that follows does not.
TEST(S3ExpectedAnswers, DeclaredReadRetriedAfterAnUndeclared404CountsOnce)
{
    const ScriptedAnswer not_found_internal_error{404, internal_error_body, {}};
    ExpectedAnswersScriptServer server({not_found_internal_error, no_such_key});
    const auto result = readThroughBuffer(
        server, {.read_retries = 1, .sdk_retries = 1, .missing_object_expected = true, .under_expect_404_scope = true});
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.buffer_read, 0u);
    EXPECT_EQ(result.s3_error, 0u);
    ASSERT_TRUE(result.thrown_s3_error_type.has_value());
    EXPECT_EQ(*result.thrown_s3_error_type, Aws::S3::S3Errors::NO_SUCH_KEY);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), (std::vector<std::string>{"GET", "GET"}));
}

/// A HEAD answer has no body, so a missing bucket looks like a missing key. The 404 is a read request error and
/// nothing else.
TEST(S3ExpectedAnswers, MissingBucketHeadProbeIsOnlyARequestError)
{
    ExpectedAnswersScriptServer server(std::vector<ScriptedAnswer>{});
    auto client = makeExpectedAnswersClient(server.getUrl(), /*for_disk_s3=*/false, /*sdk_retries=*/0);

    const auto before = snapshotS3ErrorCounters();
    EXPECT_FALSE(DB::S3::objectExists(*client, "missing-bucket", key));
    const auto after = snapshotS3ErrorCounters();

    expectRequestErrorDeltas(before, after, /*for_disk_s3=*/false, /*read=*/1, /*write=*/0);
    EXPECT_EQ(after.buffer_read - before.buffer_read, 0u);
    EXPECT_EQ(after.s3_error - before.s3_error, 0u);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.headRequestCount(), 1u);
    EXPECT_TRUE(server.methods().empty());
}

/// A DELETE 404 is counted as a write error, whatever the body names.
TEST(S3ExpectedAnswers, MissingBucketDeleteIsARequestError)
{
    checkOneAnswer({404, no_such_bucket_body, {}}, "DELETE", /*read=*/0, /*write=*/1, [](const DB::S3::Client & client)
    {
        DB::S3::DeleteObjectRequest request;
        request.SetBucket(bucket);
        request.SetKey(key);
        auto outcome = client.DeleteObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetErrorType(), Aws::S3::S3Errors::NO_SUCH_BUCKET);
    });
}

namespace
{

struct ObjectStorageReadResult
{
    UInt64 request_read = 0;
    UInt64 disk_read = 0;
    UInt64 buffer_read = 0;
    UInt64 s3_error = 0;
    std::optional<Aws::S3::S3Errors> thrown_type;
};

/// Reads a missing object through `S3ObjectStorage::readObject`, or through `readSmallObjectAndGetObjectMetadata`
/// when `small_object`.
ObjectStorageReadResult readMissingObjectThroughStorage(bool missing_object_expected, bool small_object)
{
    (void)getContext();
    ExpectedAnswersScriptServer server({no_such_key});
    auto object_storage = makeExpectedAnswersObjectStorage(server, /*for_disk_s3=*/true);
    DB::ReadSettings read_settings;
    read_settings.object_storage_missing_object_is_expected = missing_object_expected;

    ObjectStorageReadResult result;
    const auto before = snapshotS3ErrorCounters();
    try
    {
        if (small_object)
            (void)object_storage->readSmallObjectAndGetObjectMetadata(
                DB::StoredObject(key), read_settings, /*max_size_bytes=*/1024, /*read_hint=*/std::nullopt);
        else
            object_storage->readObject(DB::StoredObject(key), read_settings, /*read_hint=*/std::nullopt)->eof();
    }
    catch (const DB::S3Exception & e)
    {
        result.thrown_type = e.getS3ErrorCode();
    }
    const auto after = snapshotS3ErrorCounters();
    result.request_read = after.request_read - before.request_read;
    result.disk_read = after.disk_read - before.disk_read;
    result.buffer_read = after.buffer_read - before.buffer_read;
    result.s3_error = after.s3_error - before.s3_error;
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
    return result;
}

/// Writes through `S3ObjectStorage::writeObject` with `If-None-Match`; the store answers 412.
BufferWriteResult writeConditionallyThroughStorage(bool failure_is_expected)
{
    (void)getContext();
    ExpectedAnswersScriptServer server({precondition_failed});
    auto object_storage = makeExpectedAnswersObjectStorage(server, /*for_disk_s3=*/true);
    auto write_settings = writeSettings(Condition::IfNoneMatch, failure_is_expected);
    write_settings.s3_allow_parallel_part_upload = false;

    BufferWriteResult result;
    const auto before = snapshotS3ErrorCounters();
    {
        auto buffer = object_storage->writeObject(
            DB::StoredObject(key), DB::WriteMode::Rewrite, /*attributes=*/std::nullopt, DB::DBMS_DEFAULT_BUFFER_SIZE, write_settings);
        const std::string payload = "payload";
        buffer->write(payload.data(), payload.size());
        try
        {
            buffer->finalize();
        }
        catch (const DB::S3Exception & e)
        {
            const DB::Exception & exception = e;
            result.thrown.emplace(exception.code(), exception.message());
            result.thrown_type = e.getS3ErrorCode();
            result.thrown_name = e.getExceptionName();
        }
    }
    const auto after = snapshotS3ErrorCounters();
    result.request_write = after.request_write - before.request_write;
    result.disk_write = after.disk_write - before.disk_write;
    result.buffer_write = after.buffer_write - before.buffer_write;
    result.s3_error = after.s3_error - before.s3_error;
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_put);
    return result;
}

}

TEST(S3ExpectedAnswers, DeclaredReadThroughTheObjectStorageIsSilent)
{
    const auto result = readMissingObjectThroughStorage(/*missing_object_expected=*/true, /*small_object=*/false);
    ASSERT_TRUE(result.thrown_type.has_value()) << "the read did not throw an S3Exception";
    EXPECT_EQ(*result.thrown_type, Aws::S3::S3Errors::NO_SUCH_KEY);
    EXPECT_EQ(result.request_read, 0u);
    EXPECT_EQ(result.disk_read, 0u);
    EXPECT_EQ(result.buffer_read, 0u);
    EXPECT_EQ(result.s3_error, 0u);
}

TEST(S3ExpectedAnswers, UndeclaredReadThroughTheObjectStorageCounts)
{
    const auto result = readMissingObjectThroughStorage(/*missing_object_expected=*/false, /*small_object=*/false);
    ASSERT_TRUE(result.thrown_type.has_value()) << "the read did not throw an S3Exception";
    EXPECT_EQ(*result.thrown_type, Aws::S3::S3Errors::NO_SUCH_KEY);
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.disk_read, 1u);
    EXPECT_EQ(result.buffer_read, 1u);
    EXPECT_EQ(result.s3_error, 1u);
}

TEST(S3ExpectedAnswers, DeclaredSmallObjectReadThroughTheObjectStorageIsSilent)
{
    const auto result = readMissingObjectThroughStorage(/*missing_object_expected=*/true, /*small_object=*/true);
    ASSERT_TRUE(result.thrown_type.has_value()) << "the read did not throw an S3Exception";
    EXPECT_EQ(*result.thrown_type, Aws::S3::S3Errors::NO_SUCH_KEY);
    EXPECT_EQ(result.request_read, 0u);
    EXPECT_EQ(result.disk_read, 0u);
    EXPECT_EQ(result.buffer_read, 0u);
    EXPECT_EQ(result.s3_error, 0u);
}

TEST(S3ExpectedAnswers, UndeclaredSmallObjectReadThroughTheObjectStorageCounts)
{
    const auto result = readMissingObjectThroughStorage(/*missing_object_expected=*/false, /*small_object=*/true);
    ASSERT_TRUE(result.thrown_type.has_value()) << "the read did not throw an S3Exception";
    EXPECT_EQ(*result.thrown_type, Aws::S3::S3Errors::NO_SUCH_KEY);
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.disk_read, 1u);
    EXPECT_EQ(result.buffer_read, 1u);
    EXPECT_EQ(result.s3_error, 1u);
}

TEST(S3ExpectedAnswers, DeclaredConditionalWriteThroughTheObjectStorageIsSilent)
{
    const auto result = writeConditionallyThroughStorage(/*failure_is_expected=*/true);
    expectPreconditionFailedThrown(result);
    EXPECT_EQ(result.request_write, 0u);
    EXPECT_EQ(result.disk_write, 0u);
    EXPECT_EQ(result.buffer_write, 0u);
    EXPECT_EQ(result.s3_error, 0u);
}

TEST(S3ExpectedAnswers, UndeclaredConditionalWriteThroughTheObjectStorageCounts)
{
    const auto result = writeConditionallyThroughStorage(/*failure_is_expected=*/false);
    expectPreconditionFailedThrown(result);
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.disk_write, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
}

/// A declared answer whose error document times out is unconfirmed: the request and buffer layers count it. The
/// transport exception escapes the buffer as it is and is not a `DB::Exception`, so nothing reaches `system.errors` here.
TEST(S3ExpectedAnswers, ErrorDocumentTimeoutOnADeclaredBufferReadCounts)
{
    ScriptedAnswer stalled{404, no_such_key_document, {}};
    stalled.stall_body = true;
    ExpectedAnswersScriptServer server({stalled});
    std::shared_ptr<DB::S3::Client> client = makeExpectedAnswersUniqueClient(
        server.getUrl(), /*for_disk_s3=*/false, /*sdk_retries=*/0, /*request_timeout_ms=*/1000);
    DB::ReadSettings read_settings;
    read_settings.object_storage_missing_object_is_expected = true;
    auto buffer = makeReader(client, read_settings);

    const auto before = snapshotS3ErrorCounters();
    EXPECT_THROW(buffer->eof(), Poco::TimeoutException);
    const auto after = snapshotS3ErrorCounters();
    server.releaseStalls();

    expectRequestErrorDeltas(before, after, /*for_disk_s3=*/false, /*read=*/1, /*write=*/0);
    EXPECT_EQ(after.buffer_read - before.buffer_read, 1u);
    EXPECT_EQ(after.s3_error - before.s3_error, 0u);
    EXPECT_TRUE(server.scriptConsumedExactly());
}

TEST(S3ExpectedAnswers, ErrorDocumentTimeoutOnADeclaredBufferWriteCounts)
{
    ScriptedAnswer stalled = precondition_failed;
    stalled.stall_body = true;
    ExpectedAnswersScriptServer server({stalled});
    const auto result = writeThroughBuffer(
        server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true), .request_timeout_ms = 1000});
    server.releaseStalls();
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result);
    ASSERT_TRUE(result.thrown_type.has_value());
    EXPECT_EQ(*result.thrown_type, Aws::S3::S3Errors::NETWORK_CONNECTION);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_put);
}

/// The SDK retries a 500; the declared answer that follows does not count.
TEST(S3ExpectedAnswers, DeclaredReadRetriedAfterAServerErrorCountsOnce)
{
    const auto read_errors_before = snapshotS3ErrorCounters().request_read;
    auto read_errors_at_retry = std::make_shared<std::atomic<UInt64>>(0);
    ScriptedAnswer declared_answer = no_such_key;
    declared_answer.on_request = [read_errors_at_retry] { *read_errors_at_retry = snapshotS3ErrorCounters().request_read; };
    ExpectedAnswersScriptServer server({internal_error, declared_answer});
    const auto result = readThroughBuffer(server, {.read_retries = 1, .sdk_retries = 1, .missing_object_expected = true});
    EXPECT_EQ(*read_errors_at_retry - read_errors_before, 1u) << "the 500 was not counted before the retry was sent";
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.buffer_read, 0u);
    EXPECT_EQ(result.s3_error, 0u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::NO_SUCH_KEY);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), (std::vector<std::string>{"GET", "GET"}));
}

TEST(S3ExpectedAnswers, ConditionalDeleteRetriedAfterAServerErrorCountsOnce)
{
    (void)getContext();
    const auto before = snapshotS3ErrorCounters();
    auto write_errors_at_retry = std::make_shared<std::atomic<UInt64>>(0);
    ScriptedAnswer declared_answer = no_such_key;
    declared_answer.on_request = [write_errors_at_retry] { *write_errors_at_retry = snapshotS3ErrorCounters().request_write; };
    ExpectedAnswersScriptServer server({internal_error, declared_answer});
    auto object_storage = makeExpectedAnswersObjectStorage(server, /*for_disk_s3=*/true, /*sdk_retries=*/1);

    const auto result = object_storage->removeObjectIfTokenMatches(DB::StoredObject(key), "\"etag\"", DB::ObjectStorageControlRequest{});
    const auto after = snapshotS3ErrorCounters();

    EXPECT_EQ(*write_errors_at_retry - before.request_write, 1u) << "the 500 was not counted before the retry was sent";
    EXPECT_EQ(result.outcome, DB::ConditionalRemoveOutcome::NotFound);
    expectRequestErrorDeltas(before, after, /*for_disk_s3=*/true, /*read=*/0, /*write=*/1);
    EXPECT_EQ(after.s3_error - before.s3_error, 0u);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), (std::vector<std::string>{"DELETE", "DELETE"}));
}

/// A declared `If-Match` write confirms a missing key only by a 404 named `NoSuchKey`.
TEST(S3ExpectedAnswers, DeclaredIfMatchWriteAnsweredNoSuchBucketCounts)
{
    ExpectedAnswersScriptServer server({{404, no_such_bucket_body, {}}});
    const auto result = writeThroughBuffer(
        server, {.write_settings = writeSettings(Condition::IfMatch, /*failure_is_expected=*/true), .write_retries = 1});
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result);
    ASSERT_TRUE(result.thrown_type.has_value());
    EXPECT_EQ(*result.thrown_type, Aws::S3::S3Errors::NO_SUCH_BUCKET);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_put);
}

TEST(S3ExpectedAnswers, DeclaredIfMatchWriteAnsweredBodyless404Counts)
{
    ExpectedAnswersScriptServer server({bare_not_found});
    const auto result = writeThroughBuffer(
        server, {.write_settings = writeSettings(Condition::IfMatch, /*failure_is_expected=*/true), .write_retries = 1});
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result);
    ASSERT_TRUE(result.thrown_type.has_value());
    EXPECT_EQ(*result.thrown_type, Aws::S3::S3Errors::RESOURCE_NOT_FOUND);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_put);
}

TEST(S3ExpectedAnswers, ConditionalDeleteAnsweredBodyless404Counts)
{
    (void)getContext();
    ExpectedAnswersScriptServer server({bare_not_found});
    auto object_storage = makeExpectedAnswersObjectStorage(server, /*for_disk_s3=*/true);

    const auto before = snapshotS3ErrorCounters();
    std::optional<Aws::S3::S3Errors> thrown_type;
    try
    {
        object_storage->removeObjectIfTokenMatches(DB::StoredObject(key), "\"etag\"", DB::ObjectStorageControlRequest{});
    }
    catch (const DB::S3Exception & e)
    {
        thrown_type = e.getS3ErrorCode();
    }
    const auto after = snapshotS3ErrorCounters();

    ASSERT_TRUE(thrown_type.has_value()) << "the delete did not throw an S3Exception";
    EXPECT_EQ(*thrown_type, Aws::S3::S3Errors::RESOURCE_NOT_FOUND);
    expectRequestErrorDeltas(before, after, /*for_disk_s3=*/true, /*read=*/0, /*write=*/1);
    EXPECT_EQ(after.s3_error - before.s3_error, 1u);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), std::vector<std::string>{"DELETE"});
}

namespace
{

UInt64 errorCount(int code)
{
    return DB::ErrorCodes::values[code].get().local.count;
}

}

TEST(S3ExpectedAnswers, ConstructNotCountedLeavesTheReturnedExceptionUncounted)
{
    const auto before = errorCount(DB::ErrorCodes::S3_ERROR);
    const auto exception = DB::S3::constructNotCounted(
        [] { return DB::S3Exception("412", Aws::S3::S3Errors::UNKNOWN, "PreconditionFailed"); });
    EXPECT_TRUE(exception.isPreconditionFailed());
    EXPECT_EQ(errorCount(DB::ErrorCodes::S3_ERROR) - before, 0u);
}

/// An exception from the factory is a failure of its own, not the expected answer, so it counts.
TEST(S3ExpectedAnswers, ConstructNotCountedCountsAnExceptionFromTheFactory)
{
    const auto bad_arguments_before = errorCount(DB::ErrorCodes::BAD_ARGUMENTS);
    const auto s3_error_before = errorCount(DB::ErrorCodes::S3_ERROR);
    std::optional<DB::Exception> thrown;
    try
    {
        DB::S3::constructNotCounted([]() -> DB::S3Exception { throw DB::Exception(DB::ErrorCodes::BAD_ARGUMENTS, "the factory failed"); });
    }
    catch (const DB::S3Exception &)
    {
        FAIL() << "the factory's exception was replaced by an S3Exception";
    }
    catch (const DB::Exception & e)
    {
        thrown.emplace(e);
    }
    ASSERT_TRUE(thrown.has_value()) << "the factory's exception did not propagate";
    EXPECT_EQ(thrown->code(), DB::ErrorCodes::BAD_ARGUMENTS);
    EXPECT_EQ(thrown->message(), "the factory failed");
    EXPECT_EQ(errorCount(DB::ErrorCodes::BAD_ARGUMENTS) - bad_arguments_before, 1u);
    EXPECT_EQ(errorCount(DB::ErrorCodes::S3_ERROR) - s3_error_before, 0u);
}

namespace
{

class ScopedAwsClientErrorLogCapture
{
public:
    ScopedAwsClientErrorLogCapture()
        : logger(getLogger("AWSClient"))
        , channel(new Poco::StreamChannel(stream))
        , old_channel(logger->getChannel(), /*shared=*/true)
        , old_level(logger->getLevel())
    {
        logger->setChannel(channel.get());
        logger->setLevel("error");
    }

    ~ScopedAwsClientErrorLogCapture()
    {
        logger->setChannel(old_channel);
        logger->setLevel(old_level);
    }

    std::string captured() const { return stream.str(); }

private:
    LoggerPtr logger;
    std::ostringstream stream;
    Poco::AutoPtr<Poco::StreamChannel> channel;
    Poco::AutoPtr<Poco::Channel> old_channel;
    int old_level;
};

const std::string conflict_body
    = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>ConditionalRequestConflict</Code>"
      "<Message>A conflicting operation occurred. If using PutObject you can retry the request.</Message></Error>";

DB::S3::PutObjectRequest makeConditionalPut(DB::S3::ExpectedAnswers expected)
{
    auto request = makePut();
    request.SetIfNoneMatch("*");
    request.setExpectedAnswers(expected);
    return request;
}

struct LoggedAnswer
{
    std::string log;
    UInt64 request_write = 0;
    UInt64 s3_error = 0;
    Int64 no_such_key_gauge = 0;
};

LoggedAnswer sendConditionalPut(const ScriptedAnswer & answer, DB::S3::ExpectedAnswers expected, bool for_disk_s3)
{
    ExpectedAnswersScriptServer server(std::vector<ScriptedAnswer>{answer});
    auto client = makeExpectedAnswersClient(server.getUrl(), for_disk_s3, /*sdk_retries=*/0);

    LoggedAnswer result;
    const auto before = snapshotS3ErrorCounters();
    ScopedAwsClientErrorLogCapture capture;
    auto request = makeConditionalPut(expected);
    const auto outcome = client->PutObject(request);
    EXPECT_FALSE(outcome.IsSuccess());
    const auto after = snapshotS3ErrorCounters();
    result.log = capture.captured();
    result.request_write = after.request_write - before.request_write;
    result.s3_error = after.s3_error - before.s3_error;
    return result;
}

LoggedAnswer sendGet(const ScriptedAnswer & answer, DB::S3::ExpectedAnswers expected, bool for_disk_s3)
{
    ExpectedAnswersScriptServer server(std::vector<ScriptedAnswer>{answer});
    auto client = makeExpectedAnswersClient(server.getUrl(), for_disk_s3, /*sdk_retries=*/0);

    LoggedAnswer result;
    const auto before = snapshotS3ErrorCounters();
    const auto gauge_before = CurrentMetrics::get(CurrentMetrics::DiskS3NoSuchKeyErrors);
    ScopedAwsClientErrorLogCapture capture;
    auto request = makeGet(expected);
    const auto outcome = client->GetObject(request);
    EXPECT_FALSE(outcome.IsSuccess());
    const auto after = snapshotS3ErrorCounters();
    result.log = capture.captured();
    result.request_write = after.request_write - before.request_write;
    result.s3_error = after.s3_error - before.s3_error;
    result.no_such_key_gauge = CurrentMetrics::get(CurrentMetrics::DiskS3NoSuchKeyErrors) - gauge_before;
    return result;
}

}

TEST(S3ExpectedAnswers, DeclaredConflictAnswered409IsNotARequestErrorAndWritesNoErrorLine)
{
    for (bool for_disk_s3 : {false, true})
    {
        SCOPED_TRACE(for_disk_s3 ? "disk client" : "plain client");
        const auto result = sendConditionalPut({409, conflict_body, {}}, {.conflict = true}, for_disk_s3);
        EXPECT_EQ(result.request_write, 0u);
        EXPECT_EQ(result.s3_error, 0u);
        EXPECT_EQ(result.log, "");
    }
}

TEST(S3ExpectedAnswers, UndeclaredConflictAnswered409IsARequestErrorAndWritesAnErrorLine)
{
    for (bool for_disk_s3 : {false, true})
    {
        SCOPED_TRACE(for_disk_s3 ? "disk client" : "plain client");
        const auto result = sendConditionalPut({409, conflict_body, {}}, {}, for_disk_s3);
        EXPECT_EQ(result.request_write, 1u);
        EXPECT_NE(result.log.find("Response status: 409"), std::string::npos) << result.log;
    }
}

TEST(S3ExpectedAnswers, DeclaredConflictOnAnUnconditionalPutIsARequestErrorAndWritesAnErrorLine)
{
    ExpectedAnswersScriptServer server({{409, conflict_body, {}}});
    auto client = makeExpectedAnswersClient(server.getUrl(), /*for_disk_s3=*/false, /*sdk_retries=*/0);

    const auto before = snapshotS3ErrorCounters();
    ScopedAwsClientErrorLogCapture capture;
    auto request = makePut();
    request.setExpectedAnswers({.conflict = true});
    EXPECT_FALSE(client->PutObject(request).IsSuccess());
    const auto after = snapshotS3ErrorCounters();

    EXPECT_EQ(after.request_write - before.request_write, 1u);
    EXPECT_NE(capture.captured().find("Response status: 409"), std::string::npos) << capture.captured();
}

TEST(S3ExpectedAnswers, DeclaredMissingKeyAnswered404WritesNoErrorLineAndNoDiskGauge)
{
    const auto result = sendGet({404, no_such_key_document, {}}, {.missing_key = true}, /*for_disk_s3=*/true);
    EXPECT_EQ(result.s3_error, 0u);
    EXPECT_EQ(result.log, "");
    EXPECT_EQ(result.no_such_key_gauge, 0);
}

TEST(S3ExpectedAnswers, UndeclaredMissingKeyAnswered404WritesAnErrorLineAndCountsInTheDiskGauge)
{
    const auto result = sendGet({404, no_such_key_document, {}}, {}, /*for_disk_s3=*/true);
    EXPECT_NE(result.log.find("Response status: 404"), std::string::npos) << result.log;
    EXPECT_EQ(result.no_such_key_gauge, 1);
}


namespace
{

/// The error log of one HEAD answered 404 outside an `Expect404ResponseScope`.
String headAnswered404Log(bool declared)
{
    ExpectedAnswersScriptServer server(std::vector<ScriptedAnswer>{}, {404});
    auto client = makeExpectedAnswersClient(server.getUrl(), /*for_disk_s3=*/true, /*sdk_retries=*/0);
    DB::S3::HeadObjectRequest request;
    request.SetBucket(bucket);
    request.SetKey(key);
    if (declared)
        request.setExpectedAnswers({.missing_key = true});

    ScopedAwsClientErrorLogCapture capture;
    EXPECT_FALSE(client->HeadObject(request).IsSuccess());
    return capture.captured();
}

}

TEST(S3ExpectedAnswers, DeclaredHeadAnswered404WritesNoErrorLine)
{
    EXPECT_EQ(headAnswered404Log(/*declared=*/true), "");
}

TEST(S3ExpectedAnswers, UndeclaredHeadAnswered404WritesAnErrorLine)
{
    const auto log = headAnswered404Log(/*declared=*/false);
    EXPECT_NE(log.find("Response status: 404"), std::string::npos) << log;
}

#endif
