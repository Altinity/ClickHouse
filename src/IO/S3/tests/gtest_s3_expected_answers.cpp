#include <gtest/gtest.h>

#include "config.h"

#if USE_AWS_S3

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <Poco/AutoPtr.h>
#include <Poco/Exception.h>
#include <Poco/NullStream.h>
#include <Poco/SharedPtr.h>
#include <Poco/StreamCopier.h>
#include <Poco/Net/HTTPRequestHandler.h>
#include <Poco/Net/HTTPRequestHandlerFactory.h>
#include <Poco/Net/HTTPServerConnection.h>
#include <Poco/Net/HTTPServerParams.h>
#include <Poco/Net/HTTPServerRequest.h>
#include <Poco/Net/HTTPServerResponse.h>
#include <Poco/Net/ServerSocket.h>
#include <Poco/Net/SocketAddress.h>
#include <Poco/Net/StreamSocket.h>

#include <Common/ErrorCodes.h>
#include <Common/HTTPConnectionPool.h>
#include <Common/ProfileEvents.h>
#include <Common/RemoteHostFilter.h>
#include <IO/Expect404ResponseScope.h>
#include <IO/HTTPHeaderEntries.h>
#include <IO/S3/Client.h>
#include <IO/S3/Credentials.h>
#include <IO/S3/PocoHTTPClient.h>
#include <IO/S3/Requests.h>
#include <IO/S3Common.h>

namespace ProfileEvents
{
    extern const Event S3ReadRequestsErrors;
    extern const Event S3WriteRequestsErrors;
    extern const Event DiskS3ReadRequestsErrors;
    extern const Event DiskS3WriteRequestsErrors;
    extern const Event ReadBufferFromS3RequestsErrors;
    extern const Event WriteBufferFromS3RequestsErrors;
}

namespace DB::ErrorCodes
{
    extern const int S3_ERROR;
    extern const int S3_OBJECT_CHANGED_DURING_READ;
}

namespace
{

struct ScriptedAnswer
{
    int status;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
};

/// Answers non-HEAD requests from a fixed script, in order. HEAD requests are not scripted: they get 404,
/// so a probe for an object (upstream's idempotency-id check after a `PreconditionFailed`) finds nothing.
/// One thread accepts and serves connections one at a time; keep-alive is off, so each carries one request.
class ScriptedS3Server
{
    struct State
    {
        mutable std::mutex mutex;
        std::vector<ScriptedAnswer> script;
        size_t next = 0;
        size_t head_requests = 0;
        bool overran = false;
        std::string accept_error;
        std::vector<std::string> methods;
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
                state->methods.push_back(request.getMethod());
                if (request.getMethod() == Poco::Net::HTTPRequest::HTTP_HEAD)
                {
                    ++state->head_requests;
                    answer.status = Poco::Net::HTTPResponse::HTTP_NOT_FOUND;
                }
                else if (state->next < state->script.size())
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

            response.setStatus(static_cast<Poco::Net::HTTPResponse::HTTPStatus>(answer.status));
            for (const auto & [name, value] : answer.headers)
                response.set(name, value);
            if (!answer.body.empty())
                response.setContentType("application/xml");
            response.setContentLength(static_cast<std::streamsize>(answer.body.size()));
            auto & out = response.send();
            if (request.getMethod() != Poco::Net::HTTPRequest::HTTP_HEAD)
                out << answer.body;
            out.flush();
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
    explicit ScriptedS3Server(std::vector<ScriptedAnswer> script)
        : state(std::make_shared<State>())
        , socket(0)
        , params(new Poco::Net::HTTPServerParams())
        , factory(new HandlerFactory(state))
    {
        state->script = std::move(script);
        params->setKeepAlive(false);
        acceptor = std::thread([this] { serve(); });
    }

    /// The wake-up connection releases the acceptor from `acceptConnection`.
    ~ScriptedS3Server()
    {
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

    /// Non-HEAD requests received, including any past the end of the script.
    size_t requestCount() const
    {
        std::lock_guard lock(state->mutex);
        return state->methods.size() - state->head_requests;
    }

    size_t headRequestCount() const
    {
        std::lock_guard lock(state->mutex);
        return state->head_requests;
    }

    /// Every request's method, in arrival order.
    std::vector<std::string> methods() const
    {
        std::lock_guard lock(state->mutex);
        return state->methods;
    }

    /// Every scripted answer was served and no request came after them.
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

/// Upstream takes `HTTPConnectionGroupType` instead of `bool for_disk_s3` and `NormalizedHTTPHeaderEntries` instead of `HTTPHeaderEntries`.
std::shared_ptr<DB::S3::Client> makeExpectedAnswersClient(
    const std::string & url, bool for_disk_s3, unsigned sdk_retries, const DB::HTTPHeaderEntries & extra_headers = {})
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

    return DB::S3::ClientFactory::instance().create(
        configuration,
        DB::S3::ClientSettings{.use_virtual_addressing = false},
        "ACCESS_KEY_ID",
        "SECRET_ACCESS_KEY",
        /*server_side_encryption_customer_key_base64=*/"",
        DB::S3::ServerSideEncryptionKMSConfig(),
        extra_headers,
        DB::S3::CredentialsConfiguration{.use_environment_credentials = false, .use_insecure_imds_request = false});
}

struct S3ErrorCounters
{
    UInt64 request_read;
    UInt64 request_write;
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
        .request_write = event(ProfileEvents::S3WriteRequestsErrors),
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
void checkOneAnswer(
    const ScriptedAnswer & answer, const std::string & method, UInt64 read, UInt64 write, Call && call, const DB::HTTPHeaderEntries & extra_headers = {})
{
    for (bool for_disk_s3 : {false, true})
    {
        SCOPED_TRACE(for_disk_s3 ? "disk client" : "plain client");
        ScriptedS3Server server(std::vector<ScriptedAnswer>{answer});
        auto client = makeExpectedAnswersClient(server.getUrl(), for_disk_s3, /*sdk_retries=*/0, extra_headers);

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

TEST(S3ExpectedAnswers, ConditionalDeleteAnswered412IsNotARequestError)
{
    checkOneAnswer({412, precondition_failed_body, {}}, "DELETE", /*read=*/0, /*write=*/0, [](const DB::S3::Client & client)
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

namespace
{

void checkHead404(bool scoped, UInt64 read)
{
    for (bool for_disk_s3 : {false, true})
    {
        SCOPED_TRACE(for_disk_s3 ? "disk client" : "plain client");
        ScriptedS3Server server(std::vector<ScriptedAnswer>{});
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
        EXPECT_EQ(server.methods(), std::vector<std::string>{"HEAD"});
    }
}

}

TEST(S3ExpectedAnswers, Scoped404IsNotARequestError)
{
    checkHead404(/*scoped=*/true, /*read=*/0);
}

TEST(S3ExpectedAnswers, Unscoped404IsARequestError)
{
    checkHead404(/*scoped=*/false, /*read=*/1);
}

TEST(S3ExpectedAnswers, GcsGenerationMatchAnswered412IsNotARequestError)
{
    checkOneAnswer({412, precondition_failed_body, {}}, "PUT", /*read=*/0, /*write=*/0, [](const DB::S3::Client & client)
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

TEST(S3ExpectedAnswers, ConditionFromExtraHeadersIsSeen)
{
    checkOneAnswer(
        {412, precondition_failed_body, {}},
        "PUT",
        /*read=*/0,
        /*write=*/0,
        [](const DB::S3::Client & client)
        {
            auto request = makePut();
            auto outcome = client.PutObject(request);
            ASSERT_FALSE(outcome.IsSuccess());
            EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::PRECONDITION_FAILED);
        },
        DB::HTTPHeaderEntries{{"If-None-Match", "*"}});
}

#endif
