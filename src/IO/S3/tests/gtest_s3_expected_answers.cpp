#include <gtest/gtest.h>

#include "config.h"

#if USE_AWS_S3

#include <atomic>
#include <functional>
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

#include <Common/ErrorCodes.h>
#include <Common/HTTPConnectionPool.h>
#include <Common/ProfileEvents.h>
#include <Common/CurrentMetrics.h>
#include <Common/RemoteHostFilter.h>
#include <Common/ThreadPool.h>
#include <Common/setThreadName.h>
#include <Common/threadPoolCallbackRunner.h>
#include <Common/tests/gtest_global_context.h>
#include <Disks/DiskObjectStorage/ObjectStorages/S3/S3ObjectStorage.h>
#include <IO/Expect404ResponseScope.h>
#include <IO/ExpectPreconditionFailedResponseScope.h>
#include <IO/HTTPHeaderEntries.h>
#include <IO/ReadBufferFromS3.h>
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

namespace ProfileEvents
{
    extern const Event S3ReadRequestsErrors;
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
};

/// Answers non-HEAD requests from a fixed script, in order. HEAD requests are not scripted: they get 404,
/// so a probe for an object (upstream's idempotency-id check after a `PreconditionFailed`) finds nothing.
/// One thread accepts and serves connections one at a time; keep-alive is off, so each carries one request.
class ExpectedAnswersScriptServer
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
        std::vector<std::string> all_methods;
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
                    ++state->head_requests;
                    answer.status = Poco::Net::HTTPResponse::HTTP_NOT_FOUND;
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
    explicit ExpectedAnswersScriptServer(std::vector<ScriptedAnswer> script)
        : state(std::make_shared<State>())
        , socket(0)
        , params(new Poco::Net::HTTPServerParams())
        , factory(new HandlerFactory(state))
    {
        state->script = std::move(script);
        params->setKeepAlive(false);
        /// Bounds the wait for a stalled client, so `acceptor.join` in the destructor cannot hang the binary.
        params->setTimeout(Poco::Timespan(10, 0));
        acceptor = std::thread([this] { serve(); });
    }

    /// The wake-up connection releases the acceptor from `acceptConnection`.
    ~ExpectedAnswersScriptServer()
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
std::unique_ptr<DB::S3::Client> makeExpectedAnswersUniqueClient(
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

std::shared_ptr<DB::S3::Client> makeExpectedAnswersClient(
    const std::string & url, bool for_disk_s3, unsigned sdk_retries, const DB::HTTPHeaderEntries & extra_headers = {})
{
    return makeExpectedAnswersUniqueClient(url, for_disk_s3, sdk_retries, extra_headers);
}

struct S3ErrorCounters
{
    UInt64 request_read;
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
void checkOneAnswer(
    const ScriptedAnswer & answer, const std::string & method, UInt64 read, UInt64 write, Call && call, const DB::HTTPHeaderEntries & extra_headers = {})
{
    for (bool for_disk_s3 : {false, true})
    {
        SCOPED_TRACE(for_disk_s3 ? "disk client" : "plain client");
        ExpectedAnswersScriptServer server(std::vector<ScriptedAnswer>{answer});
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

/// A condition alone is not a declaration: only `ExpectPreconditionFailedResponseScope` makes a 412 expected.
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

/// The scope covers every request of the call; only a conditional write in it is the declared one.
TEST(S3ExpectedAnswers, ScopedUnconditionalPutAnswered412IsARequestError)
{
    checkOneAnswer({412, precondition_failed_body, {}}, "PUT", /*read=*/0, /*write=*/1, [](const DB::S3::Client & client)
    {
        auto request = makePut();
        DB::ExpectPreconditionFailedResponseScope scope;
        auto outcome = client.PutObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::PRECONDITION_FAILED);
    });
}

TEST(S3ExpectedAnswers, ScopedConditionalGetAnswered412IsARequestError)
{
    checkOneAnswer({412, precondition_failed_body, {}}, "GET", /*read=*/1, /*write=*/0, [](const DB::S3::Client & client)
    {
        DB::S3::GetObjectRequest request;
        request.SetBucket(bucket);
        request.SetKey(key);
        request.SetIfMatch("\"etag\"");
        DB::ExpectPreconditionFailedResponseScope scope;
        auto outcome = client.GetObject(request);
        ASSERT_FALSE(outcome.IsSuccess());
        EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::PRECONDITION_FAILED);
    });
}

namespace
{

using ScopeMode = DB::Expect404ResponseScope::ErrorCounters;

/// How a test opens an `Expect404ResponseScope`; `Default` passes no argument.
enum class OpenScope
{
    None,
    Default,
    Count,
    Skip,
};

void openScope(std::optional<DB::Expect404ResponseScope> & slot, OpenScope how)
{
    switch (how)
    {
        case OpenScope::None:
            break;
        case OpenScope::Default:
            slot.emplace();
            break;
        case OpenScope::Count:
            slot.emplace(ScopeMode::Count);
            break;
        case OpenScope::Skip:
            slot.emplace(ScopeMode::Skip);
            break;
    }
}

/// Sends a HEAD answered 404 under `outer` and, nested in it, `inner`; expects `read` counted errors.
void checkHead404(OpenScope outer, OpenScope inner, UInt64 read)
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
            std::optional<DB::Expect404ResponseScope> outer_scope;
            std::optional<DB::Expect404ResponseScope> inner_scope;
            openScope(outer_scope, outer);
            openScope(inner_scope, inner);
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

TEST(S3ExpectedAnswers, SkipScoped404IsNotARequestError)
{
    checkHead404(OpenScope::Skip, OpenScope::None, /*read=*/0);
}

TEST(S3ExpectedAnswers, DefaultScoped404IsARequestError)
{
    checkHead404(OpenScope::Default, OpenScope::None, /*read=*/1);
    DB::Expect404ResponseScope default_scope;
    EXPECT_TRUE(DB::Expect404ResponseScope::is404Expected());
    EXPECT_FALSE(DB::Expect404ResponseScope::is404SkippedInErrorCounters());
}

TEST(S3ExpectedAnswers, CountScoped404IsARequestError)
{
    checkHead404(OpenScope::Count, OpenScope::None, /*read=*/1);
}

TEST(S3ExpectedAnswers, Unscoped404IsARequestError)
{
    checkHead404(OpenScope::None, OpenScope::None, /*read=*/1);
}

TEST(S3ExpectedAnswers, CountScopeInsideSkipScopeStillSkips)
{
    checkHead404(OpenScope::Skip, OpenScope::Default, /*read=*/0);
}

TEST(S3ExpectedAnswers, SkipScopeInsideCountScopeSkips)
{
    checkHead404(OpenScope::Default, OpenScope::Skip, /*read=*/0);
}

TEST(S3ExpectedAnswers, ScopeQueriesFollowTheScopesOnTheThread)
{
    using Scope = DB::Expect404ResponseScope;
    EXPECT_FALSE(Scope::is404Expected());
    EXPECT_FALSE(Scope::is404SkippedInErrorCounters());
    {
        Scope skip(ScopeMode::Skip);
        EXPECT_TRUE(Scope::is404Expected());
        EXPECT_TRUE(Scope::is404SkippedInErrorCounters());
        {
            Scope count(ScopeMode::Count);
            EXPECT_TRUE(Scope::is404SkippedInErrorCounters());
        }
        EXPECT_TRUE(Scope::is404SkippedInErrorCounters());
    }
    EXPECT_FALSE(Scope::is404Expected());
    EXPECT_FALSE(Scope::is404SkippedInErrorCounters());
    {
        Scope count(ScopeMode::Count);
        EXPECT_TRUE(Scope::is404Expected());
        EXPECT_FALSE(Scope::is404SkippedInErrorCounters());
        {
            Scope skip(ScopeMode::Skip);
            EXPECT_TRUE(Scope::is404SkippedInErrorCounters());
        }
        EXPECT_FALSE(Scope::is404SkippedInErrorCounters());
    }
    EXPECT_FALSE(Scope::is404Expected());
}

TEST(S3ExpectedAnswers, DeclaredGcsGenerationMatchAnswered412IsNotARequestError)
{
    checkOneAnswer({412, precondition_failed_body, {}}, "PUT", /*read=*/0, /*write=*/0, [](const DB::S3::Client & client)
    {
        auto request = makePut();
        request.SetAdditionalCustomHeaderValue("x-goog-if-generation-match", "0");
        DB::ExpectPreconditionFailedResponseScope scope;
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

TEST(S3ExpectedAnswers, DeclaredConditionFromExtraHeadersIsSeen)
{
    checkOneAnswer(
        {412, precondition_failed_body, {}},
        "PUT",
        /*read=*/0,
        /*write=*/0,
        [](const DB::S3::Client & client)
        {
            auto request = makePut();
            DB::ExpectPreconditionFailedResponseScope scope;
            auto outcome = client.PutObject(request);
            ASSERT_FALSE(outcome.IsSuccess());
            EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::PRECONDITION_FAILED);
        },
        DB::HTTPHeaderEntries{{"If-None-Match", "*"}});
}

/// A condition the user configured in `extra_headers` declares nothing.
TEST(S3ExpectedAnswers, UndeclaredConditionFromExtraHeadersIsARequestError)
{
    checkOneAnswer(
        {412, precondition_failed_body, {}},
        "PUT",
        /*read=*/0,
        /*write=*/1,
        [](const DB::S3::Client & client)
        {
            auto request = makePut();
            auto outcome = client.PutObject(request);
            ASSERT_FALSE(outcome.IsSuccess());
            EXPECT_EQ(outcome.GetError().GetResponseCode(), Aws::Http::HttpResponseCode::PRECONDITION_FAILED);
        },
        DB::HTTPHeaderEntries{{"If-None-Match", "*"}});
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
        EXPECT_FALSE(DB::ExpectPreconditionFailedResponseScope::isPreconditionFailedExpected());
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
    ScopeMode expect_404_counters = ScopeMode::Skip;
    bool on_pool_thread = false;
    /// Opened on the calling thread around `finalize`.
    bool under_precondition_failed_scope = false;
};

struct BufferWriteResult
{
    size_t tasks_on_caller_thread = 0;
    size_t tasks_off_caller_thread = 0;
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
    auto client = makeExpectedAnswersClient(server.getUrl(), write.for_disk_s3, write.sdk_retries);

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
            scope.emplace(write.expect_404_counters);
        std::optional<DB::ExpectPreconditionFailedResponseScope> precondition_failed_scope;
        if (write.under_precondition_failed_scope)
            precondition_failed_scope.emplace();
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
        server, {.write_settings = writeSettings(Condition::IfMatch, /*failure_is_expected=*/true), .write_retries = 1, .under_expect_404_scope = true});
    EXPECT_EQ(result.request_write, 0u);
    EXPECT_EQ(result.buffer_write, 0u);
    EXPECT_EQ(result.s3_error, 0u);
    expectNoSuchKeyThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.allMethods(), single_put);
}

/// A default scope still counts the 404 in the request counters, and only the request counters see the scope mode.
TEST(S3ExpectedAnswers, CountScopedIfMatchNoSuchKeyWriteIsARequestError)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = writeThroughBuffer(
        server,
        {.write_settings = writeSettings(Condition::IfMatch, /*failure_is_expected=*/true),
         .write_retries = 1,
         .under_expect_404_scope = true,
         .expect_404_counters = ScopeMode::Count});
    EXPECT_EQ(result.request_write, 1u);
    expectNoSuchKeyThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.allMethods(), single_put);
}

/// The token-conditional delete returns a 404 `NoSuchKey` as the `NotFound` outcome. `S3::Client::DeleteObject` opens a
/// default scope, so the 404 is a request error and does not reach `system.errors`.
TEST(S3ExpectedAnswers, ConditionalDeleteAnswered404NoSuchKeyCountsAsARequestError)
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
        expectRequestErrorDeltas(before, after, for_disk_s3, /*read=*/0, /*write=*/1);
        EXPECT_EQ(after.s3_error - before.s3_error, 0u);
        EXPECT_FALSE(DB::Expect404ResponseScope::is404Expected());
        EXPECT_TRUE(server.scriptConsumedExactly());
        EXPECT_EQ(server.methods(), std::vector<std::string>{"DELETE"});
    }
}

/// Control: a 404 `NoSuchBucket` is not the `NotFound` outcome, so the delete throws and `S3_ERROR` counts it.
/// The delete scope is a default one, so the request layer counts the 404 as a write error.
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

/// The declaration travels in `WriteSettings`; the upload task opens the request-layer scope on the pool thread
/// that sends the request. A scope opened on the caller thread would leave the 412 counted there.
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

/// The scope is per thread: one opened by the caller does not reach a request sent from a pool thread.
TEST(S3ExpectedAnswers, CallerThreadScopeDoesNotReachAPoolThreadUpload)
{
    ExpectedAnswersScriptServer server({precondition_failed});
    const auto result = writeThroughBuffer(
        server,
        {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/false),
         .on_pool_thread = true,
         .under_precondition_failed_scope = true});
    EXPECT_EQ(result.tasks_on_caller_thread, 0u);
    EXPECT_EQ(result.tasks_off_caller_thread, 1u);
    EXPECT_EQ(result.request_write, 1u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectPreconditionFailedThrown(result);
    EXPECT_TRUE(server.scriptConsumedExactly());
}

/// The buffer closes the scope after its one call: a following undeclared 412 on the same thread counts.
TEST(S3ExpectedAnswers, DeclaredWriteScopeClosesAfterTheCall)
{
    ExpectedAnswersScriptServer server({precondition_failed, precondition_failed});
    const auto declared = writeThroughBuffer(server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true)});
    EXPECT_EQ(declared.request_write, 0u);
    expectPreconditionFailedThrown(declared);
    EXPECT_FALSE(DB::ExpectPreconditionFailedResponseScope::isPreconditionFailedExpected());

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

/// The request layer sees only the status of the declared request; the operation layer also needs the parsed name.
TEST(S3ExpectedAnswers, Unparsable412BodyCounts)
{
    ExpectedAnswersScriptServer server({{412, "the condition did not hold", {}}});
    const auto result = writeThroughBuffer(server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true)});
    EXPECT_EQ(result.request_write, 0u);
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
    EXPECT_EQ(result.request_write, 3u);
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
    EXPECT_EQ(result.request_write, 3u);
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

/// The request layer skips a declared 412 by status, method and header alone; the operation layers need the parsed
/// `<Code>` to say `PreconditionFailed`, and a token in the message does not override a different code.
TEST(S3ExpectedAnswers, Declared412WithAContradictoryCodeCountsAtTheOperationLayer)
{
    ExpectedAnswersScriptServer server({precondition_failed_coded_no_such_key});
    const auto result = writeThroughBuffer(
        server, {.write_settings = writeSettings(Condition::IfNoneMatch, /*failure_is_expected=*/true), .write_retries = 1});
    EXPECT_EQ(result.request_write, 0u);
    EXPECT_EQ(result.buffer_write, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result);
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
    bool under_expect_404_scope = false;
    ScopeMode expect_404_counters = ScopeMode::Skip;
    /// Opened inside the scope above.
    std::optional<ScopeMode> nested_404_counters = std::nullopt;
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
    auto client = makeExpectedAnswersClient(server.getUrl(), read.for_disk_s3, /*sdk_retries=*/0);

    DB::S3::S3RequestSettings request_settings;
    request_settings[DB::S3RequestSetting::max_single_read_retries] = read.read_retries;

    BufferReadResult result;
    const auto before = snapshotS3ErrorCounters();
    {
        DB::ReadBufferFromS3 buffer(
            client,
            bucket,
            key,
            /*version_id_=*/"",
            request_settings,
            DB::ReadSettings{},
            /*use_external_buffer=*/false,
            /*offset_=*/0,
            /*read_until_position_=*/0,
            /*restricted_seek_=*/false,
            /*file_size=*/std::nullopt,
            /*credentials_refresh_callback_=*/[] { return std::unique_ptr<const DB::S3::Client>{}; },
            /*blob_storage_log_=*/{},
            read.expected_etag);

        std::optional<DB::Expect404ResponseScope> scope;
        std::optional<DB::Expect404ResponseScope> nested_scope;
        if (read.under_expect_404_scope)
            scope.emplace(read.expect_404_counters);
        if (read.nested_404_counters)
            nested_scope.emplace(*read.nested_404_counters);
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

TEST(S3ExpectedAnswers, SkipScoped404ReadIsSilent)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = readThroughBuffer(server, {.read_retries = 4, .under_expect_404_scope = true});
    EXPECT_EQ(result.request_read, 0u);
    EXPECT_EQ(result.buffer_read, 0u);
    EXPECT_EQ(result.s3_error, 0u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::NO_SUCH_KEY);
    /// `NO_SUCH_KEY` is not retried even though the limit allows four attempts.
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

/// A default scope counts the 404 at every layer, as no scope does.
TEST(S3ExpectedAnswers, CountScoped404ReadCounts)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = readThroughBuffer(server, {.read_retries = 4, .under_expect_404_scope = true, .expect_404_counters = ScopeMode::Count});
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.buffer_read, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::NO_SUCH_KEY);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

TEST(S3ExpectedAnswers, CountScoped404ReadCountsWithTheDiskClient)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = readThroughBuffer(
        server, {.read_retries = 4, .under_expect_404_scope = true, .expect_404_counters = ScopeMode::Count, .for_disk_s3 = true});
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.disk_read, 1u);
    EXPECT_EQ(result.buffer_read, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::NO_SUCH_KEY);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

TEST(S3ExpectedAnswers, CountScopeInsideSkipScope404ReadIsSilent)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = readThroughBuffer(
        server, {.read_retries = 4, .under_expect_404_scope = true, .expect_404_counters = ScopeMode::Skip, .nested_404_counters = ScopeMode::Count});
    EXPECT_EQ(result.request_read, 0u);
    EXPECT_EQ(result.buffer_read, 0u);
    EXPECT_EQ(result.s3_error, 0u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::NO_SUCH_KEY);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

TEST(S3ExpectedAnswers, SkipScopeInsideCountScope404ReadIsSilent)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = readThroughBuffer(
        server, {.read_retries = 4, .under_expect_404_scope = true, .expect_404_counters = ScopeMode::Count, .nested_404_counters = ScopeMode::Skip});
    EXPECT_EQ(result.request_read, 0u);
    EXPECT_EQ(result.buffer_read, 0u);
    EXPECT_EQ(result.s3_error, 0u);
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

TEST(S3ExpectedAnswers, ScopedResourceNotFoundReadIsSilent)
{
    ExpectedAnswersScriptServer server({bare_not_found});
    const auto result = readThroughBuffer(server, {.read_retries = 1, .under_expect_404_scope = true});
    EXPECT_EQ(result.request_read, 0u);
    EXPECT_EQ(result.buffer_read, 0u);
    EXPECT_EQ(result.s3_error, 0u);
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

/// The request layer sees only the status, so a `Skip`-scoped 404 for a missing bucket stays out of `S3ReadRequestsErrors`;
/// the buffer parses the code and still counts it in `ReadBufferFromS3RequestsErrors` and `system.errors`.
TEST(S3ExpectedAnswers, ScopedNoSuchBucketReadCountsOnlyAtTheOperationLayer)
{
    ExpectedAnswersScriptServer server({{404, no_such_bucket_body, {}}});
    const auto result = readThroughBuffer(server, {.read_retries = 4, .under_expect_404_scope = true});
    EXPECT_EQ(result.request_read, 0u);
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

TEST(S3ExpectedAnswers, ScopedServerErrorNamedNoSuchKeyReadCounts)
{
    ExpectedAnswersScriptServer server({server_error_named_no_such_key});
    const auto result = readThroughBuffer(server, {.read_retries = 4, .under_expect_404_scope = true});
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.buffer_read, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::NO_SUCH_KEY);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

TEST(S3ExpectedAnswers, ScopedBadRequestNamedResourceNotFoundReadCounts)
{
    ExpectedAnswersScriptServer server({bad_request_named_resource_not_found});
    const auto result = readThroughBuffer(server, {.read_retries = 1, .under_expect_404_scope = true});
    EXPECT_EQ(result.request_read, 1u);
    EXPECT_EQ(result.buffer_read, 1u);
    EXPECT_EQ(result.s3_error, 1u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::RESOURCE_NOT_FOUND);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

TEST(S3ExpectedAnswers, Scoped404ReadIsSilentWithTheDiskClient)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = readThroughBuffer(server, {.read_retries = 4, .under_expect_404_scope = true, .for_disk_s3 = true});
    EXPECT_EQ(result.request_read, 0u);
    EXPECT_EQ(result.disk_read, 0u);
    EXPECT_EQ(result.buffer_read, 0u);
    EXPECT_EQ(result.s3_error, 0u);
    expectS3ErrorThrown(result, Aws::S3::S3Errors::NO_SUCH_KEY);
    EXPECT_TRUE(server.scriptConsumedExactly());
    EXPECT_EQ(server.methods(), single_get);
}

TEST(S3ExpectedAnswers, ScopedServerErrorNamedNoSuchKeyReadCountsWithTheDiskClient)
{
    ExpectedAnswersScriptServer server({server_error_named_no_such_key});
    const auto result = readThroughBuffer(server, {.read_retries = 4, .under_expect_404_scope = true, .for_disk_s3 = true});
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

TEST(S3ExpectedAnswers, ScopedBadRequestNamedResourceNotFoundReadCountsWithTheDiskClient)
{
    ExpectedAnswersScriptServer server({bad_request_named_resource_not_found});
    const auto result = readThroughBuffer(server, {.read_retries = 1, .under_expect_404_scope = true, .for_disk_s3 = true});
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

/// The disk client says "expected" only for a missing object inside the scope.
TEST(S3ExpectedAnswers, DiskClientCallsAScoped404Expected)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = readThroughBuffer(server, {.read_retries = 1, .under_expect_404_scope = true, .for_disk_s3 = true});
    ASSERT_TRUE(result.thrown.has_value());
    EXPECT_TRUE(result.thrown->second.contains("This error is expected for S3 disk")) << result.thrown->second;
}

TEST(S3ExpectedAnswers, DiskClientDoesNotCallAnUnscoped404Expected)
{
    ExpectedAnswersScriptServer server({no_such_key});
    const auto result = readThroughBuffer(server, {.read_retries = 1, .for_disk_s3 = true});
    ASSERT_TRUE(result.thrown.has_value());
    EXPECT_TRUE(result.thrown->second.contains("This error happened for S3 disk")) << result.thrown->second;
    EXPECT_FALSE(result.thrown->second.contains("expected for S3 disk")) << result.thrown->second;
}

TEST(S3ExpectedAnswers, DiskClientDoesNotCallAScopedServerErrorExpected)
{
    ExpectedAnswersScriptServer server({internal_error, internal_error, internal_error});
    const auto result = readThroughBuffer(server, {.read_retries = 1, .under_expect_404_scope = true, .for_disk_s3 = true});
    ASSERT_TRUE(result.thrown.has_value());
    EXPECT_TRUE(result.thrown->second.contains("This error happened for S3 disk")) << result.thrown->second;
    EXPECT_FALSE(result.thrown->second.contains("expected for S3 disk")) << result.thrown->second;
}

TEST(S3ExpectedAnswers, DiskClientDoesNotCallAScopedMissingBucketExpected)
{
    ExpectedAnswersScriptServer server({{404, no_such_bucket_body, {}}});
    const auto result = readThroughBuffer(server, {.read_retries = 1, .under_expect_404_scope = true, .for_disk_s3 = true});
    ASSERT_TRUE(result.thrown.has_value());
    EXPECT_TRUE(result.thrown->second.contains("This error happened for S3 disk")) << result.thrown->second;
}

/// A HEAD answer has no body, so a missing bucket looks like a missing key. `objectExists` opens a scope that
/// counts, so the 404 is a read request error and nothing else.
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

#endif
