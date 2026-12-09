#include <Access/ForwardedAuthToken.h>

#include <Access/Credentials.h>
#include <Common/SipHash.h>

namespace DB
{

ForwardedAuthTokenPtr makeForwardedAuthToken(const TokenCredentials & credentials, const String & principal)
{
    auto result = std::make_shared<ForwardedAuthToken>();
    result->token = credentials.getToken();
    result->fingerprint = getSipHash128AsHexString(sipHash128(result->token.data(), result->token.size()));
    result->principal = principal;
    return result;
}

ForwardedAuthTokenPtr makeServiceIdentityAuthToken(const String & initiator)
{
    auto result = std::make_shared<ForwardedAuthToken>();
    /// A user token fingerprint is a 32-character hex string, so this value cannot collide with one.
    result->fingerprint = "service-identity";
    result->principal = initiator;
    result->is_service_identity = true;
    return result;
}

bool isServiceIdentityAuthToken(const ForwardedAuthTokenPtr & token)
{
    return token && token->is_service_identity;
}

}
