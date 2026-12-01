#pragma once

#include <base/types.h>

#include <memory>

namespace DB
{

class TokenCredentials;

struct ForwardedAuthToken
{
    String token;
    /// Use the token fingerprint so rotation cannot reuse credentials cached for the previous token.
    String fingerprint;
    String principal;
    /// Marks a context that must authenticate to a catalog with the catalog's own service identity
    /// instead of a user token. Such a token carries no bearer token (`token` is empty), so it can
    /// never be sent to a catalog as a user credential. It is installed only by background work
    /// that has no user session, such as export partition tasks. `principal` then names the
    /// initiator for logging only.
    bool is_service_identity = false;
};

using ForwardedAuthTokenPtr = std::shared_ptr<const ForwardedAuthToken>;

/// `principal` must be the canonical `AuthResult::user_name`, not the name the client sent.
ForwardedAuthTokenPtr makeForwardedAuthToken(const TokenCredentials & credentials, const String & principal);

/// Creates the marker that selects the catalog's service identity for background work.
/// `initiator` is used for logging only.
ForwardedAuthTokenPtr makeServiceIdentityAuthToken(const String & initiator);

/// True if `token` is the service-identity marker.
inline bool isServiceIdentityAuthToken(const ForwardedAuthTokenPtr & token)
{
    return token && token->is_service_identity;
}

}
