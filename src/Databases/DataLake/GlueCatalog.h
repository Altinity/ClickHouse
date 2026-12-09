#pragma once
#include "config.h"

#if USE_AWS_S3 && USE_AVRO

#include <aws/core/auth/AWSCredentials.h>
#include <aws/glue/model/Column.h>
#include <Databases/DataLake/ICatalog.h>
#include <Interpreters/Context_fwd.h>
#include <Poco/JSON/Object.h>
#include <Poco/LRUCache.h>

#include <Common/CacheBase.h>
#include <Databases/DataLake/DatabaseDataLakeSettings.h>

#include <functional>
#include <Disks/DiskObjectStorage/ObjectStorages/IObjectStorage_fwd.h>

namespace Aws::Glue
{
    class GlueClient;
}

namespace Aws::Auth
{
    class AWSCredentialsProvider;
}

namespace DataLake
{

class GlueCatalog final : public ICatalog, private DB::WithContext
{
public:
    GlueCatalog(
        const String & endpoint,
        DB::ContextPtr context_,
        const CatalogSettings & settings_,
        DB::ASTPtr table_engine_definition_,
        bool allow_server_credentials_in_user_queries_);

    ~GlueCatalog() override;

    bool empty(const DB::ForwardedAuthTokenPtr & auth_token) const override;

    CatalogTables getTables(const DB::ForwardedAuthTokenPtr & auth_token) const override;

    Namespaces getNamespaces(const DB::ForwardedAuthTokenPtr & auth_token) const override;

    bool existsTable(const std::string & database_name, const std::string & table_name, const DB::ForwardedAuthTokenPtr & auth_token) const override;

    void getTableMetadata(
        const std::string & database_name,
        const std::string & table_name,
        DB::ContextPtr context_,
        TableMetadata & result) const override;

    void onTokenForwardingDisabled() const override { user_clients.clear(); }

    bool hasServiceIdentity() const override;

    bool forwardsUserTokens() const override { return static_cast<bool>(make_user_client); }

    bool tryGetTableMetadata(
        const std::string & database_name,
        const std::string & table_name,
        DB::ContextPtr context_,
        TableMetadata & result) const override;

    std::optional<StorageType> getStorageType() const override
    {
        /// Glue catalog is AWS service, so it supports only data in S3
        return StorageType::S3;
    }

    DB::DatabaseDataLakeCatalogType getCatalogType() const override
    {
        return DB::DatabaseDataLakeCatalogType::GLUE;
    }

    bool createTable(
        const String & namespace_name,
        const String & table_name,
        const String & new_metadata_path,
        Poco::JSON::Object::Ptr metadata_content,
        DB::CompressionMethod metadata_compression_method,
        bool if_not_exists,
        const DB::ForwardedAuthTokenPtr & auth_token) const override;

    void createNamespaceIfNotExists(const String & namespace_name, const String & location, const DB::ForwardedAuthTokenPtr & auth_token) const override;

    bool updateMetadata(const String & namespace_name, const String & table_name, const String & new_metadata_path, Poco::JSON::Object::Ptr new_snapshot, const DB::ForwardedAuthTokenPtr & auth_token) const override;

    bool updateMetadataIfCurrent(
        const String & namespace_name,
        const String & table_name,
        const String & new_metadata_path,
        Poco::JSON::Object::Ptr new_snapshot,
        const String & expected_metadata_location,
        const DB::ForwardedAuthTokenPtr & auth_token) const override;

    bool updateSchema(
        const String & namespace_name,
        const String & table_name,
        const String & new_metadata_path,
        Poco::JSON::Object::Ptr new_schema,
        Int32 previous_schema_id,
        Int32 new_last_column_id,
        Poco::JSON::Object::Ptr metadata,
        Poco::JSON::Object::Ptr previous_properties,
        const DB::ForwardedAuthTokenPtr & auth_token) const override;

    void dropTable(
        const String & namespace_name,
        const String & table_name,
        bool purge,
        bool if_exists,
        const DB::ForwardedAuthTokenPtr & auth_token) const override;

    /// Returns a callback that re-vends fresh AWS credentials from the configured
    /// credentials provider chain. Invoked by `ReadBufferFromS3` when an S3 call
    /// fails with `ExpiredToken`, so that a long-running read can recover without
    /// the user having to restart the query.
    ICatalog::CredentialsRefreshCallback getCredentialsConfigurationCallback(
        const DB::StorageID & storage_id, const TableMetadata & table_metadata, const DB::ForwardedAuthTokenPtr & auth_token) override;

    /// Resolves the precise Iceberg timestamp type for `column_name` by searching the current schema
    /// in the Iceberg `metadata_object`. Falls back to `"timestamp_ns"` when `glue_column_type` is
    /// `"timestamp_nano"`, or `"timestamp"` otherwise, when the column is not found in the metadata.
    static String resolveTimestampTypeFromMetadata(
        const Poco::JSON::Object::Ptr & metadata_object,
        const String & column_name,
        const String & glue_column_type);

    using FieldTypes = std::unordered_map<String, String>;

    static FieldTypes getCurrentSchemaFieldTypes(const Poco::JSON::Object::Ptr & metadata_object);

    static String resolveTimestampType(const FieldTypes & field_types, const String & column_name, const String & glue_column_type);

private:
    struct AuthenticatedClient
    {
        std::shared_ptr<Aws::Glue::GlueClient> client;
        std::shared_ptr<Aws::Auth::AWSCredentialsProvider> credentials_provider;
        /// Fingerprint of the forwarded token; empty for `service_client`.
        String token_fingerprint;
    };

    AuthenticatedClient service_client;
    std::function<AuthenticatedClient(const DB::ForwardedAuthToken &)> make_user_client;

    static constexpr size_t user_client_cache_max_entries = 1024;
    mutable DB::CacheBase<String, AuthenticatedClient> user_clients;

    AuthenticatedClient getClient(const DB::ForwardedAuthTokenPtr & auth_token) const;

    struct FieldTypesWeightFunction
    {
        size_t operator()(const FieldTypes & field_types) const;
    };

    const LoggerPtr log;
    std::string region;
    CatalogSettings settings;
    DB::ASTPtr table_engine_definition;
    std::unordered_set<std::string> allowed_namespaces;

    bool isNamespaceAllowed(const std::string & namespace_) const;

    DataLake::ICatalog::Namespaces getDatabases(const AuthenticatedClient & client, const std::string & prefix, size_t limit = 0) const;
    CatalogTables getTablesForDatabase(const AuthenticatedClient & client, const std::string & db_name, size_t limit = 0) const;
    CatalogTables listTablesInNamespaceDirect(const std::string & namespace_name, const DB::ForwardedAuthTokenPtr & auth_token) const override;
    void setCredentials(const AuthenticatedClient & client, TableMetadata & metadata) const;

    /// The Glue catalog does not store detailed information about the types of timestamp columns, such as whether the column is timestamp or timestamptz.
    /// This method allows to clarify the actual type of the timestamp column.
    /// `glue_column_type` is the raw Glue type (`"timestamp"` or `"timestamp_nano"`) used as a fallback when the column is not found in Iceberg metadata.
    String getActualTimestampType(
        const AuthenticatedClient & client,
        const String & column_name,
        const TableMetadata & table_metadata,
        const String & glue_column_type) const;

    Poco::JSON::Object::Ptr getIcebergMetadataObject(const AuthenticatedClient & client, const TableMetadata & table_metadata) const;

    String resolveMetadataPathFromTableLocation(
        const AuthenticatedClient & client, const String & table_location, const TableMetadata & table_metadata) const;

    struct ObjectStorageWithPath
    {
        DB::ObjectStoragePtr object_storage;
        String bucket_name;
        String table_path;  /// Path within bucket
    };

    ObjectStorageWithPath createObjectStorageForEarlyTableAccess(
        const AuthenticatedClient & client, const String & s3_location, const TableMetadata & table_metadata) const;

    /// Fetches and caches the parsed Iceberg metadata JSON for `metadata_uri`.
    /// Returns the cached object on subsequent calls for the same URI.
    Poco::JSON::Object::Ptr getOrFetchMetadataObject(
        const AuthenticatedClient & client, const String & metadata_uri, const TableMetadata & table_metadata) const;

    struct TableVersion
    {
        String version_id;
        /// The raw `metadata_location` table parameter; empty if the table has none.
        String metadata_location;
    };

    /// Reads the table with one `GetTable` call. Throws if the call fails.
    TableVersion getTableVersion(
        const String & namespace_name,
        const String & table_name,
        const DB::ForwardedAuthTokenPtr & auth_token) const;

    /// Shared implementation for updateMetadata / updateSchema that optionally
    /// sets StorageDescriptor columns in the Glue UpdateTable call.
    /// When `version_id` is non-empty, the Glue UpdateTable request includes it
    /// for optimistic concurrency control; a version mismatch returns false.
    bool updateTableInGlue(
        const String & namespace_name,
        const String & table_name,
        const String & new_metadata_path,
        const DB::ForwardedAuthTokenPtr & auth_token,
        const std::vector<Aws::Glue::Model::Column> & columns = {},
        const String & version_id = {}) const;

    mutable DB::CacheBase<String, Poco::JSON::Object::Ptr> metadata_objects;
    mutable DB::CacheBase<String, FieldTypes, std::hash<String>, FieldTypesWeightFunction> current_schema_field_types;
};

}

#endif
