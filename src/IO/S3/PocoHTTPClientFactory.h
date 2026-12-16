#pragma once

#include <IO/S3/ExpectedAnswers.h>

#include <aws/core/http/HttpClientFactory.h>
#include <aws/core/http/standard/StandardHttpRequest.h>

namespace Aws::Http
{
class HttpClient;
class HttpRequest;
}

namespace DB::S3
{

/// The typed HTTP request every `PocoHTTPClientFactory::CreateHttpRequest` overload constructs,
/// carrying the `NativeConditional` bit `Client::BuildHttpRequest` derives on every SDK attempt from
/// the operation wrapper's `RequestWithNativeConditionalMode::isNativeConditional`. A request
/// reaching `PocoHTTPClient` through any other path (e.g. built directly in a test) is foreign and
/// reads as `Default` via `isNativeConditionalRequest`.
class ExtendedHttpRequest final : public Aws::Http::Standard::StandardHttpRequest
{
public:
    using StandardHttpRequest::StandardHttpRequest;

    void setNativeConditional(bool value = true) { native_conditional = value; }
    bool isNativeConditional() const { return native_conditional; }

    /// Set by `Client::BuildHttpRequest`: an error answer to this attempt is counted by `Client::BuildAWSError`
    /// after parsing, not by `PocoHTTPClient` from the status. A request the SDK builds without a model request,
    /// and every credentials helper request, keeps it unset and is counted from the status.
    void setErrorCountedAfterParsing() { error_counted_after_parsing = true; }
    bool isErrorCountedAfterParsing() const { return error_counted_after_parsing; }

    void setExpectedAnswers(ExpectedAnswers value) { expected_answers = value; }
    ExpectedAnswers getExpectedAnswers() const { return expected_answers; }

    void setNetworkErrorsCountedByCaller(bool value) { network_errors_counted_by_caller = value; }
    bool areNetworkErrorsCountedByCaller() const { return network_errors_counted_by_caller; }

private:
    bool native_conditional = false;
    bool error_counted_after_parsing = false;
    ExpectedAnswers expected_answers;
    bool network_errors_counted_by_caller = false;
};

/// False for a foreign `Aws::Http::HttpRequest` that isn't an `ExtendedHttpRequest`.
bool isNativeConditionalRequest(const Aws::Http::HttpRequest & request) noexcept;

class PocoHTTPClientFactory : public Aws::Http::HttpClientFactory
{
public:
    ~PocoHTTPClientFactory() override = default;
    [[nodiscard]] std::shared_ptr<Aws::Http::HttpClient>
    CreateHttpClient(const Aws::Client::ClientConfiguration & client_configuration) const override;
    [[nodiscard]] std::shared_ptr<Aws::Http::HttpRequest>
    CreateHttpRequest(const Aws::String & uri, Aws::Http::HttpMethod method, const Aws::IOStreamFactory & streamFactory) const override;
    [[nodiscard]] std::shared_ptr<Aws::Http::HttpRequest>
    CreateHttpRequest(const Aws::Http::URI & uri, Aws::Http::HttpMethod method, const Aws::IOStreamFactory & streamFactory) const override;

private:
    const Aws::IOStreamFactory null_factory = []() { return nullptr; };
};

}
