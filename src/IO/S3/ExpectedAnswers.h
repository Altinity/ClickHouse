#pragma once

#include "config.h"

#if USE_AWS_S3

#include <aws/core/client/AWSError.h>
#include <aws/core/http/HttpResponse.h>

namespace DB::S3
{

/// Error answers the owner of one S3 request handles as outcomes, so they are not request errors.
/// The owner sets it on the typed request; `Client::BuildHttpRequest` copies to every HTTP attempt of that request
/// the part the attempt can confirm, and to nothing else, so a helper request sent meanwhile counts its errors.
/// Conditional headers configured on the disk for all requests are unsupported with conditional writes: the store may
/// evaluate them instead of the request's own condition, and error accounting is then undefined.
struct ExpectedAnswers
{
    /// A 404 whose parsed `<Code>` is `NoSuchKey`, to a GET or to a write or delete with its own `If-Match`.
    /// A missing bucket or upload, or a 404 without an error document, still counts.
    bool missing_key = false;
    /// A 412 `PreconditionFailed` to a write, for the condition the write itself sends.
    bool precondition_failed = false;
    /// Any 404. `Client::getConfirmableAnswers` derives it for a HEAD that declares `missing_key` and ignores a
    /// declaration of it. A HEAD answer has no body, so a missing bucket is not told from a missing key and not counted.
    bool missing_key_by_status = false;
    /// A 409 `ConditionalRequestConflict` to a write, for the condition the write itself sends: another write to the
    /// same key was in flight.
    bool conflict = false;
};

/// True when the parsed `error` is one of the `expected` answers: the status and the parsed `<Code>` name must both
/// match, unless `missing_key_by_status` makes a 404 enough. The SDK error type alone does not do, because the SDK maps
/// a name to it by hash.
template <typename ErrorType>
bool isExpectedAnswer(const ExpectedAnswers & expected, const Aws::Client::AWSError<ErrorType> & error)
{
    switch (error.GetResponseCode())
    {
        case Aws::Http::HttpResponseCode::NOT_FOUND:
            return expected.missing_key_by_status || (expected.missing_key && error.GetExceptionName() == "NoSuchKey");
        case Aws::Http::HttpResponseCode::PRECONDITION_FAILED:
            return expected.precondition_failed && error.GetExceptionName() == "PreconditionFailed";
        case Aws::Http::HttpResponseCode::CONFLICT:
            return expected.conflict && error.GetExceptionName() == "ConditionalRequestConflict";
        default:
            return false;
    }
}

}

#endif
