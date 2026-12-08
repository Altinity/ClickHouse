#include <Access/SessionRolesAndProfiles.h>
#include <Access/User.h>


namespace DB
{

std::shared_ptr<const User> SessionRolesAndProfiles::applyTo(const std::shared_ptr<const User> & user) const
{
    auto res = typeid_cast<std::shared_ptr<User>>(user->clone());
    res->granted_roles.grant(roles);
    res->default_roles.add(roles);
    for (const auto & profile_id : profiles)
    {
        SettingsProfileElement element;
        element.parent_profile = profile_id;
        res->settings.push_back(std::move(element));
    }
    return res;
}

}
