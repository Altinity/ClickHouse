#include "config.h"

#if USE_AVRO && USE_SSL && USE_PARQUET

#include <gtest/gtest.h>

#include <Common/tests/gtest_global_context.h>
#include <Databases/DataLake/RestCatalog.h>
#include <Databases/DataLake/StorageCredentials.h>

#include <chrono>

using namespace std::chrono_literals;

namespace
{

/// Uses the protected constructor, which does not send any request to a catalog.
class RestCatalogWithOpenCache : public DataLake::RestCatalog
{
public:
    explicit RestCatalogWithOpenCache(std::chrono::seconds cache_ttl)
        : DataLake::RestCatalog(
              /* warehouse */ "warehouse",
              /* base_url */ "http://localhost:1/v1",
              /* auth_scope */ "",
              /* oauth_server_uri */ "",
              /* oauth_server_use_request_body */ false,
              /* namespaces */ "*",
              ::getContext().context)
    {
        setVendedCredentialsCacheTTL(cache_ttl);
    }

    using DataLake::RestCatalog::cacheCredentials;
    using DataLake::RestCatalog::tryGetCachedCredentials;
};

DataLake::VendedStorageCredentials makeCredentials(std::optional<std::chrono::system_clock::time_point> expires_at)
{
    return {std::make_shared<DataLake::S3Credentials>("access_key", "secret_key", "session_token"), /* endpoint */ "", expires_at};
}

}

TEST(RestCatalogCredentialsCache, ReusesTokenThatIsValidForLong)
{
    RestCatalogWithOpenCache catalog(/* cache_ttl */ 300s);

    catalog.cacheCredentials("sales", "orders", makeCredentials(std::chrono::system_clock::now() + 1h));

    auto cached = catalog.tryGetCachedCredentials("sales", "orders");
    ASSERT_TRUE(cached.has_value());
    auto s3_credentials = std::dynamic_pointer_cast<DataLake::S3Credentials>(cached->credentials);
    ASSERT_NE(s3_credentials, nullptr);
    EXPECT_EQ(s3_credentials->getSessionToken(), "session_token");
}

/// A query needs the token for the whole read, not only when it starts.
/// So the cache must not return a token that expires in a few seconds.
TEST(RestCatalogCredentialsCache, DoesNotReuseTokenThatIsAboutToExpire)
{
    RestCatalogWithOpenCache catalog(/* cache_ttl */ 300s);

    catalog.cacheCredentials("sales", "orders", makeCredentials(std::chrono::system_clock::now() + 30s));

    EXPECT_FALSE(catalog.tryGetCachedCredentials("sales", "orders").has_value());
}

TEST(RestCatalogCredentialsCache, StopsReusingTokenOneMinuteBeforeItExpires)
{
    RestCatalogWithOpenCache catalog(/* cache_ttl */ 300s);
    const auto token_expires_at = std::chrono::system_clock::now() + 200s;

    catalog.cacheCredentials("sales", "orders", makeCredentials(token_expires_at));

    auto cached = catalog.tryGetCachedCredentials("sales", "orders");
    ASSERT_TRUE(cached.has_value());
    /// `expires_at` of a cache entry is the time when the cache stops using it.
    EXPECT_EQ(cached->expires_at.value(), token_expires_at - 60s);
}

TEST(RestCatalogCredentialsCache, DoesNotKeepTokenLongerThanCacheTTL)
{
    RestCatalogWithOpenCache catalog(/* cache_ttl */ 300s);

    catalog.cacheCredentials("sales", "orders", makeCredentials(std::chrono::system_clock::now() + 1h));

    auto cached = catalog.tryGetCachedCredentials("sales", "orders");
    ASSERT_TRUE(cached.has_value());
    EXPECT_LE(cached->expires_at.value(), std::chrono::system_clock::now() + 300s);
}

TEST(RestCatalogCredentialsCache, ZeroTTLDisablesCache)
{
    RestCatalogWithOpenCache catalog(/* cache_ttl */ 0s);

    catalog.cacheCredentials("sales", "orders", makeCredentials(std::chrono::system_clock::now() + 1h));

    EXPECT_FALSE(catalog.tryGetCachedCredentials("sales", "orders").has_value());
}

#endif
