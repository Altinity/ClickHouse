#pragma once

#include <Core/UUID.h>
#include <memory>
#include <vector>


namespace DB
{
struct User;

/// Roles and settings profiles which the authentication gives to one session only, without storing them in the user.
/// `TokenAccessStorage` maps them from the groups of the token the session was authenticated with.
struct SessionRolesAndProfiles
{
    std::vector<UUID> roles;
    std::vector<UUID> profiles;

    bool empty() const { return roles.empty() && profiles.empty(); }

    /// Returns a copy of `user` with `roles` granted and enabled by default, and `profiles` applied after the user's own settings.
    std::shared_ptr<const User> applyTo(const std::shared_ptr<const User> & user) const;

    auto operator<=>(const SessionRolesAndProfiles &) const = default;
};

}
