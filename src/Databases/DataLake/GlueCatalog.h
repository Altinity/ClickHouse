#pragma once
#include "config.h"

#if USE_AWS_S3 && USE_AVRO

#include <aws/core/auth/AWSCredentials.h>
#include <aws/glue/model/Column.h>
#include <aws/glue/model/Table.h>
#include <aws/glue/model/TableInput.h>
#include <Databases/DataLake/ICatalog.h>
#include <Interpreters/Context_fwd.h>
#include <Poco/JSON/Object.h>

#include <Common/SecretString.h>
#include <Databases/DataLake/DatabaseDataLakeSettings.h>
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
        const DB::SecretString & table_engine_definition_,
        bool allow_server_credentials_in_user_queries_);

    ~GlueCatalog() override;

    [[nodiscard]] bool empty() const override;

    [[nodiscard]] CatalogTables getTables() const override;

    [[nodiscard]] Namespaces getNamespaces() const override;

    [[nodiscard]] bool existsTable(const std::string & database_name, const std::string & table_name) const override;

    void getTableMetadata(
        const std::string & database_name,
        const std::string & table_name,
        TableMetadata & result) const override;

    bool tryGetTableMetadata(
        const std::string & database_name,
        const std::string & table_name,
        TableMetadata & result) const override;

    [[nodiscard]] std::optional<StorageType> getStorageType() const override
    {
        /// Glue catalog is AWS service, so it supports only data in S3
        return StorageType::S3;
    }

    [[nodiscard]] DB::DatabaseDataLakeCatalogType getCatalogType() const override
    {
        return DB::DatabaseDataLakeCatalogType::GLUE;
    }

<<<<<<< HEAD
    [[nodiscard]] DataLakeTableFormat getTableFormat(const TableMetadata &) const override { return DataLakeTableFormat::ICEBERG; }

    [[nodiscard]] std::optional<std::string> getDefaultTableLocation(
        const std::string & namespace_name,
        const std::string & table_name) const override;

    void createTable(const String & namespace_name, const String & table_name, const String & new_metadata_path, Poco::JSON::Object::Ptr metadata_content) const override;

    void createNamespaceIfNotExists(const String & namespace_name) const override;

    [[nodiscard]] bool supportsMetadataUpdates() const override { return true; }

    [[nodiscard]] bool updateMetadata(const String & namespace_name, const String & table_name, const String & new_metadata_path, const String & base_catalog_metadata_location, Poco::JSON::Object::Ptr new_snapshot, Poco::JSON::Object::Ptr new_metadata) const override;

    [[nodiscard]] bool updateSchema(
=======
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
>>>>>>> d187557347d2 (Merge pull request #2861 from Altinity/2733-optimize-on-a-glue-iceberg-table-can-drop-a-commit-that-lands-while-it-is-publishing)
        const String & namespace_name,
        const String & table_name,
        const String & new_metadata_path,
        const String & base_catalog_metadata_location,
        Poco::JSON::Object::Ptr new_schema,
        Int32 previous_schema_id) const override;

    void dropTable(const String & namespace_name, const String & table_name, bool delete_data) const override;

    /// Returns a callback that re-vends fresh AWS credentials from the configured
    /// credentials provider chain. Invoked by `ReadBufferFromS3` when an S3 call
    /// fails with `ExpiredToken`, so that a long-running read can recover without
    /// the user having to restart the query.
    ICatalog::CredentialsRefreshCallback getCredentialsConfigurationCallback(
        const DB::StorageID & storage_id, const TableMetadata & table_metadata) override;

    /// Converts top-level Iceberg fields to Glue columns with Hive types and `iceberg.field.*` parameters.
    static Aws::Vector<Aws::Glue::Model::Column> glueColumnsFromIcebergSchema(const Poco::JSON::Object::Ptr & schema);

    /// Selects the `schemas` entry referenced by `current-schema-id`, or the top-level v1 `schema` when there is no `schemas`.
    static Poco::JSON::Object::Ptr getCurrentSchema(const Poco::JSON::Object::Ptr & metadata_object);

private:
    /// Updates `metadata_location` and columns while preserving the rest of the Glue table `existing`.
    /// Columns are rebuilt from `new_schema` if given, otherwise from the current schema of `new_metadata`.
    static Aws::Glue::Model::TableInput buildUpdatedTableInput(
        const Aws::Glue::Model::Table & existing,
        const String & new_metadata_path,
        const Poco::JSON::Object::Ptr & new_schema,
        const Poco::JSON::Object::Ptr & new_metadata);

    /// Moves `metadata_location` to `new_metadata_path` with `UpdateTable` guarded by `VersionId`.
    /// Returns `false` if the pointer no longer names `base_catalog_metadata_location`.
    [[nodiscard]] bool commitTableUpdate(
        const String & namespace_name,
        const String & table_name,
        const String & new_metadata_path,
        const String & base_catalog_metadata_location,
        const Poco::JSON::Object::Ptr & new_schema,
        const Poco::JSON::Object::Ptr & new_metadata) const;

    std::unique_ptr<Aws::Glue::GlueClient> glue_client;
    const LoggerPtr log;
    std::shared_ptr<Aws::Auth::AWSCredentialsProvider> credentials_provider;
    std::string region;
    CatalogSettings settings;
    DB::SecretString table_engine_definition;

    [[nodiscard]] DataLake::ICatalog::Namespaces getDatabases(const std::string & prefix, size_t limit = 0) const;
    [[nodiscard]] CatalogTables getTablesForDatabase(const std::string & db_name, size_t limit = 0) const;
    [[nodiscard]] CatalogTables listTablesInNamespaceDirect(const std::string & namespace_name) const override;
    void setCredentials(TableMetadata & metadata) const;

    [[nodiscard]] String resolveMetadataPathFromTableLocation(const String & table_location, const TableMetadata & table_metadata) const;

    struct ObjectStorageWithPath
    {
        DB::ObjectStoragePtr object_storage;
        String bucket_name;
        String table_path;  /// Path within bucket
    };

<<<<<<< HEAD
    [[nodiscard]] ObjectStorageWithPath createObjectStorageForEarlyTableAccess(const String & s3_location, const TableMetadata & table_metadata) const;
=======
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
>>>>>>> d187557347d2 (Merge pull request #2861 from Altinity/2733-optimize-on-a-glue-iceberg-table-can-drop-a-commit-that-lands-while-it-is-publishing)
};

}

#endif
