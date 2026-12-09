#pragma once
#include <chrono>
#include <Access/ForwardedAuthToken.h>
#include <optional>
#include <Core/Types.h>
#include <Core/NamesAndTypes.h>
#include <Core/SettingsEnums.h>
#include <Common/SettingsChanges.h>
#include <IO/CompressionMethod.h>
#include <Interpreters/StorageID.h>
#include <Parsers/IAST_fwd.h>
#include <Databases/DataLake/StorageCredentials.h>
#include <Storages/ObjectStorage/StorageObjectStorageSettings.h>
#include <Databases/DataLake/DatabaseDataLakeStorageType.h>
#include <Poco/JSON/Object.h>

#include <functional>
#include <map>
#include <string_view>
#include <unordered_map>

namespace DB
{
struct DatabaseDataLakeSettings;

class Context;
using ContextPtr = std::shared_ptr<const Context>;
}

namespace DataLake
{

using StorageType = DB::DatabaseDataLakeStorageType;
StorageType parseStorageTypeFromLocation(const std::string & location);
StorageType parseStorageTypeFromString(const std::string &type);
std::string storageTypeToScheme(StorageType type);

/// Registry of `ALTER DATABASE ... MODIFY SETTING` validators. Each catalog that
/// supports altering settings registers its own validator; catalog types without
/// a registered validator do not support altering settings and get `NOT_IMPLEMENTED`.
class CatalogSettingsAlterValidatorFactory
{
public:
    using Validator = std::function<void(const DB::DatabaseDataLakeSettings & current_settings, const DB::SettingsChanges & changes)>;

    static CatalogSettingsAlterValidatorFactory & instance();

    void registerValidator(DB::DatabaseDataLakeCatalogType catalog_type, Validator validator);

    void validate(const DB::DatabaseDataLakeSettings & current_settings, const DB::SettingsChanges & changes) const;

private:
    std::unordered_map<DB::DatabaseDataLakeCatalogType, Validator> validators;
};

enum class DataLakeTableFormat : uint8_t
{
    UNKNOWN,
    DELTA,
    ICEBERG,
    PAIMON,
};

struct DataLakeSpecificProperties
{
    std::string iceberg_metadata_file_location;
    /// The `table-uuid` of the Iceberg metadata file at that location, empty if the catalog does not report it.
    /// Unlike `TableMetadata::getTableUUID`, which is whatever identifier the catalog uses for the table
    /// (Unity returns its own table id there), this is the uuid inside the metadata file.
    std::string iceberg_table_uuid = {};
};

/// A class representing table metadata,
/// which was received from Catalog.
class TableMetadata
{
public:
    TableMetadata() = default;

    TableMetadata & withLocation() { with_location = true; return *this; }
    TableMetadata & withSchema() { with_schema = true; return *this; }
    TableMetadata & withStorageCredentials() { with_storage_credentials = true; return *this; }
    TableMetadata & withDataLakeSpecificProperties() { with_datalake_specific_metadata = true; return *this; }
    TableMetadata & withForceAddBucket() { force_add_bucket = true; return *this; }
    TableMetadata & withPartitionAndSortingKeys() { with_partition_and_sorting_keys = true; return *this; }

    bool hasLocation() const;
    bool hasSchema() const;
    bool hasStorageCredentials() const;
    bool hasDataLakeSpecificProperties() const;

    void setLocation(const std::string & location_);
    std::string getLocation() const;
    std::string getLocationWithEndpoint(const std::string & endpoint_, DB::S3UriStyle uri_style = DB::S3UriStyle::AUTO) const;
    std::string getMetadataLocation(const std::string & iceberg_metadata_file_location) const;

    void setEndpoint(const std::string & endpoint_);
    std::string getEndpoint() const { return endpoint; }

    void setSchema(const DB::NamesAndTypesList & schema_);
    const DB::NamesAndTypesList & getSchema() const;

    void setStorageCredentials(std::shared_ptr<IStorageCredentials> credentials_);
    std::shared_ptr<IStorageCredentials> getStorageCredentials() const;

    void setDataLakeSpecificProperties(std::optional<DataLakeSpecificProperties> && metadata);
    std::optional<DataLakeSpecificProperties> getDataLakeSpecificProperties() const;

    void setPartitionAndSortingKeys(DB::ASTPtr partition_by_, DB::ASTPtr order_by_, std::string unsupported_properties_);
    const std::string & getUnsupportedProperties() const
    {
        return unsupported_properties;
    }
    DB::ASTPtr getPartitionBy() const;
    DB::ASTPtr getOrderBy() const;

    void setTableUUID(const std::string & uuid_) { table_uuid = uuid_; }
    std::optional<std::string> getTableUUID() const { return table_uuid; }
    void setTableFormat(DataLakeTableFormat format) { table_format = format; }
    DataLakeTableFormat getTableFormat() const { return table_format; }

    bool requiresLocation() const { return with_location; }
    bool requiresSchema() const { return with_schema; }
    bool requiresCredentials() const { return with_storage_credentials; }
    bool requiresDataLakeSpecificProperties() const { return with_datalake_specific_metadata; }
    bool requiresPartitionAndSortingKeys() const { return with_partition_and_sorting_keys; }

    StorageType getStorageType() const;

    /// Some catalogs (Unity or Glue) may store not only Iceberg/DeltaLake tables but other kinds of "tables"
    /// as simple files or some in-memory tables, or even DataLake tables but in some private storages.
    /// ClickHouse can see these tables via catalog, but obviously cannot read them.
    /// We use these methods to hide such tables from listings (SHOW TABLES, system.tables);
    /// SHOW CREATE TABLE can still describe them (with engine `Other`).
    void setTableIsNotReadable(const std::string & reason)
    {
        if (is_default_readable_table)
        {
            is_default_readable_table = false;
            reason_why_table_is_not_readable = reason;
        }
    }
    bool isDefaultReadableTable() const { return is_default_readable_table; }
    std::string getReasonWhyTableIsUnreadable() const { return reason_why_table_is_not_readable; }

private:
    /// Starts with s3://, file://, etc.
    /// For example, `s3://bucket/`
    std::string location_without_path;
    /// Path to table's data: `/path/to/table/data/`
    std::string path;
    DB::NamesAndTypesList schema;
    // Type of storage
    std::string storage_type_str;

    std::string bucket;
    /// For Azure ABFSS URLs: stores the account with suffix (e.g., "account.dfs.core.windows.net")
    /// This is extracted from URLs like: abfss://container@account.dfs.core.windows.net/path
    std::string azure_account_with_suffix;
    bool force_add_bucket = false;
    /// Endpoint is set and used in case we have non-AWS storage implementation, for example, Minio.
    /// Also not all catalogs support non-AWS storages.
    std::string endpoint;

    /// Storage credentials, which are called "vended credentials".
    std::shared_ptr<IStorageCredentials> storage_credentials;

    /// Specific settings for iceberg and datalake
    std::optional<DataLakeSpecificProperties> data_lake_specific_metadata;

    DB::ASTPtr partition_by;
    DB::ASTPtr order_by;
    std::string unsupported_properties;

    std::string reason_why_table_is_not_readable;
    std::optional<std::string> table_uuid;
    DataLakeTableFormat table_format = DataLakeTableFormat::UNKNOWN;

    bool is_default_readable_table = true;

    bool with_location = false;
    bool with_schema = false;
    bool with_storage_credentials = false;
    bool with_datalake_specific_metadata = false;
    bool with_partition_and_sorting_keys = false;

    std::string constructLocation(const std::string & endpoint_, DB::S3UriStyle uri_style) const;
};


/// A table as returned by a catalog's bulk listing, without a per-table metadata fetch.
struct CatalogTable
{
    /// Full name including namespace, e.g. "namespace.table".
    std::string name;

    /// Whether ClickHouse can read this table (Iceberg for Glue/REST/Hive, Delta for Unity).
    /// Mixed catalogs set it from the bulk listing so SHOW TABLES can hide unreadable tables.
    bool is_readable = true;
};

using CatalogTables = std::vector<CatalogTable>;

/// Catalog-layer view of the `name` predicate (translated from `DB::TablesFilter`
/// by `DatabaseDataLake`) so the catalog can restrict which namespaces it lists.
struct TableNameFilter
{
    /// Equals (`name = 'ns.table'`) and Like (`name LIKE 'ns.%'`) prune to specific
    /// namespaces; All lists the whole catalog (fallback when we can't prune).
    enum class Kind
    {
        All,
        Equals,
        Like,
    };

    Kind kind = Kind::All;
    /// `Equals`: the literal value (e.g. `ns.table`). `Like`: the pattern (e.g. `ns.%`).
    std::string value;
};


struct CatalogSettings
{
    String storage_endpoint;
    String aws_access_key_id;
    String aws_secret_access_key;
    String region;
    String namespaces;
    String aws_role_arn;
    String aws_role_session_name;
    String aws_external_id;
    String aws_sts_endpoint;
    bool forward_user_token = false;
    /// With `forward_user_token`: background work without a user session may use the service credential.
    bool background_service_identity = true;

    DB::SettingsChanges allChanged() const;
};

/// Base class for catalog implementation.
/// Used for communication with the catalog.
class ICatalog
{
public:
    using Namespaces = std::vector<std::string>;
    using CredentialsRefreshCallback = std::optional<std::function<std::shared_ptr<DataLake::IStorageCredentials>()>>;

    explicit ICatalog(const std::string & warehouse_) : warehouse(warehouse_) {}

    virtual DB::DatabaseDataLakeCatalogType getCatalogType() const = 0;

    /// Format of the data lake table served for `table_metadata`. Catalogs serving a single
    /// format rely on the database-level table engine and never set the format per table;
    /// mixed-format catalogs (e.g. `UnityV2Catalog`) set it in `getTableMetadata`.
    virtual DataLakeTableFormat getTableFormat(const TableMetadata & table_metadata) const
    {
        return table_metadata.getTableFormat();
    }

    /// Table storage engine name for `table_metadata` ("DeltaLake", "Iceberg", "Paimon",
    /// or the fake engine for unreadable tables). Throws LOGICAL_ERROR when a readable
    /// table has no known format; callers handling single-format catalogs (which never set
    /// the format) must check `getTableFormat() != UNKNOWN` first and keep their
    /// database-level engine name otherwise.
    std::string_view getTableEngineName(const TableMetadata & table_metadata) const;

    virtual ~ICatalog() = default;

    /// Does catalog have any tables?
    virtual bool empty(const DB::ForwardedAuthTokenPtr & auth_token) const = 0;

    /// Fetch the list of tables (names contain full namespaces). Each entry carries an
    /// `is_readable` flag so listings can drop unreadable tables without a metadata fetch.
    virtual CatalogTables getTables(const DB::ForwardedAuthTokenPtr & auth_token) const = 0;

    /// Enumerate every namespace as a full dot-separated path (hierarchical catalogs
    /// return every nested level; flat catalogs their single-level names).
    virtual Namespaces getNamespaces(const DB::ForwardedAuthTokenPtr & auth_token) const = 0;

    /// Fetch the list of tables restricted by the `name` predicate (see `TableNameFilter`);
    /// each entry carries an `is_readable` flag like getTables(). Default impl prunes
    /// namespaces via `getNamespaces()`.
    virtual CatalogTables getTables(const TableNameFilter & filter, const DB::ForwardedAuthTokenPtr & auth_token) const;

    /// Check that a table exists in a given namespace.
    virtual bool existsTable(
        const std::string & namespace_naem,
        const std::string & table_name,
        const DB::ForwardedAuthTokenPtr & auth_token) const = 0;

    /// Get table metadata in the given namespace.
    /// Throw exception if table does not exist.
    virtual void getTableMetadata(
        const std::string & namespace_name,
        const std::string & table_name,
        DB::ContextPtr context,
        TableMetadata & result) const = 0;

    /// Get table metadata in the given namespace.
    /// Return `false` if table does not exist, `true` otherwise.
    virtual bool tryGetTableMetadata(
        const std::string & namespace_name,
        const std::string & table_name,
        DB::ContextPtr context,
        TableMetadata & result) const = 0;

    /// Get storage type, where Iceberg tables' data is stored.
    /// E.g. one of S3, Azure, Local, HDFS.
    virtual std::optional<StorageType> getStorageType() const = 0;

    /// Loads catalog-wide configuration with the given token if it has not been loaded yet.
    virtual void loadConfigIfNeeded(const DB::ForwardedAuthTokenPtr & /*auth_token*/) const {}

    /// Catalog-wide base location for new tables, e.g. `s3://warehouse/data`. Empty if unknown.
    virtual String getDefaultBaseLocation() const { return ""; }

    /// Creates new table in catalog. Callers must ensure the namespace exists before
    /// writing any table files to storage: a catalog that shares its storage view with
    /// the data refuses to create a namespace over a plain directory those files create.
    /// `metadata_compression_method` applies only to catalogs that write the initial metadata file
    /// themselves (`new_metadata_path` is empty): they must name it `v1.<ext>.metadata.json` and compress
    /// it accordingly, like `DB::IcebergMetadata::createInitial` does.
    /// Returns `true` if this call created the table, `false` if `if_not_exists` is set and the shared
    /// catalog reported that another client had already created it.
    virtual bool createTable(
        const String & namespace_name,
        const String & table_name,
        const String & new_metadata_path,
        Poco::JSON::Object::Ptr metadata_content,
        DB::CompressionMethod metadata_compression_method,
        bool if_not_exists,
        const DB::ForwardedAuthTokenPtr & auth_token) const;

    /// Creates the namespace unless it already exists.
    virtual void createNamespaceIfNotExists(const String & namespace_name, const String & location, const DB::ForwardedAuthTokenPtr & auth_token) const;

    virtual bool managesTableLocation() const { return false; }

    /// Updates metadata in catalog.
    virtual bool updateMetadata(const String & namespace_name, const String & table_name, const String & new_metadata_path, Poco::JSON::Object::Ptr new_snapshot, const DB::ForwardedAuthTokenPtr & auth_token) const;

    /// Like `updateMetadata`, and also sets the table properties `properties_to_set` in the same commit.
    /// A non-transactional catalog only stores a pointer to `new_metadata_path`, which already holds the
    /// properties, so the default implementation delegates to `updateMetadata` for it. A transactional
    /// catalog applies the updates itself and must override this to send the properties.
    virtual bool updateMetadataAndProperties(
        const String & namespace_name,
        const String & table_name,
        const String & new_metadata_path,
        Poco::JSON::Object::Ptr new_snapshot,
        const std::map<String, String> & properties_to_set,
        const DB::ForwardedAuthTokenPtr & auth_token) const;

    /// Like `updateMetadata`, but the update must only take effect if the catalog still points at
    /// `expected_metadata_location`, the metadata file the new snapshot was built on. It is the value the
    /// catalog reported in `DataLakeSpecificProperties::iceberg_metadata_file_location`, unmodified.
    /// Returns false if the catalog moved on in the meantime. A catalog that is itself a compare-and-swap
    /// (REST) enforces the base through the update requirements and uses this default, which ignores it.
    virtual bool updateMetadataIfCurrent(
        const String & namespace_name,
        const String & table_name,
        const String & new_metadata_path,
        Poco::JSON::Object::Ptr new_snapshot,
        const String & expected_metadata_location,
        const DB::ForwardedAuthTokenPtr & auth_token) const;

    /// Commit a schema evolution (ADD/DROP/MODIFY/RENAME COLUMN) to the catalog.
    /// `new_metadata_path` is the path of the freshly written `vN.metadata.json`; it is used by
    /// non-transactional catalogs (e.g. Glue) that only store a pointer to the metadata file.
    /// `new_schema` is the full new schema object and `previous_schema_id` is the schema id that the
    /// catalog is expected to currently have - used to build the optimistic-concurrency requirement
    /// (`assert-current-schema-id`) on transactional catalogs (e.g. Iceberg REST).
    /// `previous_properties` are the table properties before the change.
    /// Returns `false` on a recoverable conflict so the caller can retry, throws otherwise.
    virtual bool updateSchema(
        const String & namespace_name,
        const String & table_name,
        const String & new_metadata_path,
        Poco::JSON::Object::Ptr new_schema,
        Int32 previous_schema_id,
        Int32 new_last_column_id,
        Poco::JSON::Object::Ptr metadata,
        Poco::JSON::Object::Ptr previous_properties,
        const DB::ForwardedAuthTokenPtr & auth_token) const;

    /// Drop table from catalog.
    /// If `purge`, the catalog is also asked to delete the underlying data files.
    virtual void dropTable(
        const String & namespace_name, const String & table_name, bool purge, bool if_exists, const DB::ForwardedAuthTokenPtr & auth_token) const;

    /// Does the catalog support transactions or anything like that?
    /// For example, the Iceberg REST catalog supports atomic operations "compare if snapshot X is equal to" and "add new snapshot Y".
    /// So the REST catalog is transactional.
    /// The Glue catalog does not support such operation.
    virtual bool isTransactional() const { return false; }

    /// The callback outlives the query context, so retain the token directly.
    virtual CredentialsRefreshCallback getCredentialsConfigurationCallback(
        const DB::StorageID & /*storage_id*/, const TableMetadata & /*table_metadata*/, const DB::ForwardedAuthTokenPtr & /*auth_token*/)
    {
        return std::nullopt;
    }

    virtual void onTokenForwardingDisabled() const {}

    /// Whether the catalog can authenticate without a user token, for background work that has
    /// no user session (e.g. export partition). Catalogs that do not forward user tokens always
    /// use their own credentials. A catalog that forwards user tokens overrides this to report
    /// whether it was also given a service credential.
    virtual bool hasServiceIdentity() const { return true; }

    /// Whether the catalog authenticates requests with the token of the user that makes them (`oauth_forward_user_token`).
    /// Together with `hasServiceIdentity`, this tells when background work runs under a service identity that is a
    /// carve-out from the per-user model, and not simply the credential every request uses.
    virtual bool forwardsUserTokens() const { return false; }

    virtual void setVendedCredentialsCacheTTL(std::chrono::seconds /*ttl*/) {}
    virtual CredentialsRefreshCallback getWriteCredentialsConfigurationCallback(const DB::StorageID & /*storage_id*/)
    {
        return std::nullopt;
    }

    /// Result of `prepareSettingsChanges`: the new catalog state built off to the side,
    /// ready to be published by `commitSettingsChanges`.
    struct PreparedSettingsChanges
    {
        virtual ~PreparedSettingsChanges() = default;
    };
    using PreparedSettingsChangesPtr = std::unique_ptr<PreparedSettingsChanges>;

    /// Validate `ALTER DATABASE ... MODIFY SETTING` changes and build the new catalog
    /// state without publishing anything (may throw, may do network I/O). The state
    /// becomes visible only after `commitSettingsChanges`, so the caller can persist
    /// the changes in between and abandon the prepared state on failure.
    virtual PreparedSettingsChangesPtr prepareSettingsChanges(
        const DB::SettingsChanges & changes, const DB::ForwardedAuthTokenPtr & auth_token = {});

    /// Publish the state built by `prepareSettingsChanges`. Must not fail.
    virtual void commitSettingsChanges(PreparedSettingsChangesPtr prepared);

    void applySettingsChanges(const DB::SettingsChanges & changes, const DB::ForwardedAuthTokenPtr & auth_token = {})
    {
        commitSettingsChanges(prepareSettingsChanges(changes, auth_token));
    }

protected:
    /// Checks a forwarded user token: token forwarding must still be enabled on the server and the token must be present.
    /// Throws `CATALOG_USER_TOKEN_NOT_AVAILABLE` otherwise.
    void validateForwardedToken(
        const DB::ContextPtr & context,
        const DB::ForwardedAuthTokenPtr & auth_token,
        const std::string & catalog_description) const;

    /// For background work that carries the service-identity marker (no user session, so no token to check): checks that
    /// the database is set up to serve it, that is, `hasServiceIdentity`. Throws `CATALOG_USER_TOKEN_NOT_AVAILABLE` otherwise.
    /// It does not depend on token forwarding being enabled on the server.
    void requireServiceIdentity(const std::string & catalog_description) const;

    /// List tables directly in `namespace_name` (non-recursive), as fully-qualified
    /// `namespace.table` entries carrying an `is_readable` flag like getTables().
    virtual CatalogTables listTablesInNamespaceDirect(const std::string & namespace_name, const DB::ForwardedAuthTokenPtr & auth_token) const = 0;

    /// Name of the warehouse,
    /// which is sometimes also called "catalog name".
    const std::string warehouse;
};


}
