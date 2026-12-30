#pragma once

#include <string>

namespace DB
{

inline constexpr int DEFAULT_JWT_COMMAND_TIMEOUT_SECONDS = 30;

}

#if USE_JWT_CPP && USE_SSL

#include <Client/JWTProvider.h>

namespace DB
{

class CommandJWTProvider : public JWTProvider
{
public:
    CommandJWTProvider(std::string command_, int timeout_seconds_);

    std::string getJWT() override;

    /// The command may be slow or interactive, and the expiry of an opaque token is not known,
    /// so the token is reused until a new connection needs another one.
    [[nodiscard]] bool renewsTokenBeforeQuery() const override { return false; }

private:
    std::string command;
    int timeout_seconds;
};

}

#endif
