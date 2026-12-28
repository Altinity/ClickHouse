#include <string_view>
#include <base/pathToString.h>
#include <Databases/DataLake/DataLakeConstants.h>
#include "config.h"

#include <Core/Settings.h>
#include <Core/SettingsEnums.h>

#include <Access/Common/AccessType.h>
#include <Access/ContextAccess.h>
#include <Analyzer/FunctionNode.h>
#include <Analyzer/TableFunctionNode.h>
#include <Interpreters/Context.h>
#include <Parsers/ASTSetQuery.h>

#include <TableFunctions/TableFunctionFactory.h>
#include <Storages/ObjectStorage/Azure/AzureSecretArguments.h>
#include <Storages/ObjectStorage/S3/S3SecretArguments.h>
#include <TableFunctions/TableFunctionObjectStorage.h>
#include <TableFunctions/TableFunctionObjectStorageCluster.h>
#include <TableFunctions/registerTableFunctions.h>

#include <Interpreters/parseColumnsListForTableFunction.h>

#include <Common/FullyQualifiedObjectPath.h>
#include <Poco/URI.h>

#include <Storages/ObjectStorage/Utils.h>
#include <Storages/NamedCollectionsHelpers.h>
#include <Storages/ObjectStorage/Azure/Configuration.h>
#include <Storages/ObjectStorage/HDFS/Configuration.h>
#include <Storages/ObjectStorage/Local/Configuration.h>
#include <Storages/ObjectStorage/S3/Configuration.h>
#if USE_AWS_S3 && USE_GOOGLE_CLOUD
#include <Storages/ObjectStorage/GCS/Configuration.h>
#endif
#include <Storages/ObjectStorage/StorageObjectStorage.h>
#include <Storages/ObjectStorage/StorageObjectStorageCluster.h>
#include <Storages/ObjectStorage/DataLakes/DataLakeStorageSettings.h>
#include <Storages/ObjectStorage/DataLakes/DataLakeConfiguration.h>
#include <Storages/HivePartitioningUtils.h>


namespace DB
{

namespace Setting
{
    extern const SettingsUInt64 allow_experimental_parallel_reading_from_replicas;
    extern const SettingsString cluster_for_parallel_replicas;
    extern const SettingsInt64 delta_lake_snapshot_end_version;
    extern const SettingsInt64 delta_lake_snapshot_start_version;
    extern const SettingsParallelReplicasMode parallel_replicas_mode;
    extern const SettingsBool use_native_gcs;
}

namespace ErrorCodes
{
    extern const int ACCESS_DENIED;
    extern const int BAD_ARGUMENTS;
    extern const int LOGICAL_ERROR;
    extern const int NUMBER_OF_ARGUMENTS_DOESNT_MATCH;
    extern const int SUPPORT_IS_DISABLED;
}

namespace DataLakeStorageSetting
{
    extern const DataLakeStorageSettingsString disk;
}

template <typename Definition, typename Configuration, bool is_data_lake>
ObjectStoragePtr TableFunctionObjectStorage<Definition, Configuration, is_data_lake>::getObjectStorage(const ContextPtr & context, bool create_readonly) const
{
    /// A client created read-only does not create a missing Azure container, which a write needs. The container
    /// is created only while a client is built, so a cached writable client can also serve a read-only request.
    if (!object_storage || (object_storage_is_readonly && !create_readonly))
    {
        object_storage = configuration->createObjectStorage(context, create_readonly, std::nullopt);
        object_storage_is_readonly = create_readonly;
    }
    return object_storage;
}

template <typename Definition, typename Configuration, bool is_data_lake>
StorageObjectStorageConfigurationPtr TableFunctionObjectStorage<Definition, Configuration, is_data_lake>::getConfiguration(ContextPtr context) const
{
    if (!configuration)
    {
        if constexpr (is_data_lake)
        {
            const auto disk_name = settings && (*settings)[DataLakeStorageSetting::disk].changed
                ? (*settings)[DataLakeStorageSetting::disk].value
                : "";
            if (!disk_name.empty())
            {
                /// Only Iceberg and Delta Lake support the `disk` setting; other data lakes (Paimon, Hudi)
                /// have no configuration over a disk.
                const std::string_view function_name = Definition::name;
                const bool is_iceberg = function_name.starts_with("iceberg");
                const bool is_delta_lake = function_name.starts_with("deltaLake");
                if (!is_iceberg && !is_delta_lake)
                    throw Exception(ErrorCodes::BAD_ARGUMENTS, "Setting `disk` is not supported by table function {}", function_name);

                auto disk = getDiskForDataLake(disk_name, context, arguments_from_stored_definition);
                switch (disk->getObjectStorage()->getType())
                {
#if USE_AWS_S3 && USE_AVRO
                case ObjectStorageType::S3:
                    if (Definition::object_storage_type != "s3")
                        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Disk type doesn't match with table engine type storage");

                    if (is_iceberg)
                        configuration = std::make_shared<StorageS3IcebergConfiguration>(settings);
#if USE_PARQUET && USE_DELTA_KERNEL_RS
                    else if (is_delta_lake)
                        configuration = std::make_shared<StorageS3DeltaLakeConfiguration>(settings);
#endif
                    break;
#endif
#if USE_AWS_S3 && USE_GOOGLE_CLOUD && USE_AVRO
                case ObjectStorageType::GCS:
                    /// A native GCS disk is only reachable for the backend-agnostic `iceberg` function, not for
                    /// a backend-named one: `icebergS3` names the S3-compatibility API, which is a different
                    /// path to the same bucket, and there is no `icebergGCS`. Delta Lake is not wired to the
                    /// native backend at all, so a `deltaLake` over a `gcs` disk falls through to the error
                    /// below rather than silently reading through the wrong configuration.
                    if (Definition::name != "iceberg" && Definition::name != "icebergCluster")
                        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Disk type doesn't match with table engine type storage");

                    configuration = std::make_shared<StorageGCSIcebergConfiguration>(settings);
                    break;
#endif
#if USE_AZURE_BLOB_STORAGE && USE_AVRO
                case ObjectStorageType::Azure:
                    if (Definition::name != "iceberg" &&
                        Definition::name != "icebergCluster" &&
                        Definition::name != "deltaLake" &&
                        Definition::name != "deltaLakeCluster" &&
                        Definition::object_storage_type != "azure")
                        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Disk type doesn't match with table engine type storage");

                    if (is_iceberg)
                        configuration = std::make_shared<StorageAzureIcebergConfiguration>(settings);
#if USE_PARQUET && USE_DELTA_KERNEL_RS
                    else if (is_delta_lake)
                        configuration = std::make_shared<StorageAzureDeltaLakeConfiguration>(settings);
#endif
                    break;
#endif
#if USE_AVRO
                case ObjectStorageType::Local:
                    if (Definition::name != "iceberg" &&
                        Definition::name != "icebergCluster" &&
                        Definition::name != "deltaLake" &&
                        Definition::name != "deltaLakeCluster" &&
                        Definition::object_storage_type != "local")
                        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Disk type doesn't match with table engine type storage");
                    if (is_iceberg)
                        configuration = std::make_shared<StorageLocalIcebergConfiguration>(settings);
#if USE_PARQUET && USE_DELTA_KERNEL_RS
                    else if (is_delta_lake)
                        configuration = std::make_shared<StorageLocalDeltaLakeConfiguration>(settings);
#endif
                    break;
#endif
                default:
                    throw Exception(ErrorCodes::BAD_ARGUMENTS, "Unsupported disk type for iceberg {}", disk->getObjectStorage()->getType());
                }

                if (!configuration)
                    throw Exception(ErrorCodes::LOGICAL_ERROR, "No configuration over disk {} was created for table function {}", disk_name, function_name);
            }
            else
                configuration = std::make_shared<Configuration>(settings);
        }
        else
            configuration = std::make_shared<Configuration>();
    }
    return configuration;
}

template <typename Definition, typename Configuration, bool is_data_lake>
void TableFunctionObjectStorage<Definition, Configuration, is_data_lake>::checkPathsIfSourceGrantFiltered(
    const ContextPtr & context, bool is_insert_query) const
{
    if constexpr (is_data_lake)
    {
        /// An HDFS grant filters the authority only, which no path of the metadata can leave.
        const auto source = getSourceAccessObject();
        if (!source || *source == AccessTypeObjects::Source::HDFS
            || !(configuration->isIcebergConfiguration() || configuration->isDeltaLakeConfiguration()))
            return;

        /// A copy of the query context, e.g. of `viewIfPermitted` or a `JOIN`, can be gone before the files are read. It has the user
        /// of the query context, and the body of a `DEFINER` view has a query context of its own.
        const auto access_context = context->hasQueryContext() ? ContextPtr(context->getQueryContext()) : context;

        /// An insert reads the files of the current snapshot and writes new ones.
        const auto access = access_context->getAccess();
        const bool check_read = !access->isGranted(AccessType::READ, toStringSource(*source));
        const bool check_write = is_insert_query && !access->isGranted(AccessType::WRITE, toStringSource(*source));

        /// Decided once, before the metadata is built. Resolving the structure decides for a read, so an insert that resolved
        /// it first, through `viewIfPermitted`, cannot check WRITE.
        if (paths_checked_for_insert)
        {
            if (check_write && !*paths_checked_for_insert)
                throw Exception(
                    ErrorCodes::ACCESS_DENIED,
                    "Not enough privileges. To execute this query, it's necessary to have the grant WRITE ON {} without a filter, "
                    "or to pass the structure of the table, which was resolved for a read before the insert",
                    toStringSource(*source));
            return;
        }
        paths_checked_for_insert = is_insert_query;
        if (!check_read && !check_write)
            return;

        /// The server lists the files of a relative local path by their absolute paths in `user_files_path`.
        String user_files_path;
        if (configuration->getType() == ObjectStorageType::Local && access_context->getApplicationType() == Context::ApplicationType::SERVER
            && pathFromString(configuration->getRawPath().path).is_relative())
            user_files_path = pathToGenericString((pathFromString(access_context->getUserFilesPath()) / "").lexically_normal());

        /// The context can hold the storage of this function, which holds the configuration.
        configuration->setSourceAccessCheck(
            [weak_context = ContextWeakPtr(access_context),
             weak_configuration = StorageObjectStorageConfigurationWeakPtr(configuration),
             checked_source = *source,
             check_read,
             check_write,
             user_files_path](const String & path, bool is_uri)
            {
                const auto checked_context = weak_context.lock();
                const auto checked_configuration = weak_configuration.lock();
                if (!checked_context || !checked_configuration)
                    throw Exception(ErrorCodes::ACCESS_DENIED, "Cannot check the source grant for '{}' after the query finished", path);
                String uri;
                if (!is_uri)
                {
                    const bool in_user_files = !user_files_path.empty() && path.starts_with(user_files_path);
                    uri = checked_configuration->getURIForAccessCheck(in_user_files ? path.substr(user_files_path.size()) : path);
                }
                else if (const auto qualified = trySplitFullyQualifiedObjectPath(path))
                {
                    /// The storage reads the key in another bucket as written, and the check decodes the path of the URI.
                    String encoded_key;
                    Poco::URI::encode(qualified->key, "", encoded_key);
                    uri = fmt::format("{}://{}/{}", qualified->scheme, qualified->object_namespace, encoded_key);
                }
                try
                {
                    if (check_read)
                        checkSourceAccessForURI(checked_context, AccessType::READ, checked_source, uri);
                    if (check_write)
                        checkSourceAccessForURI(checked_context, AccessType::WRITE, checked_source, uri);
                }
                catch (Exception & e)
                {
                    e.addMessage("while checking the source grant for the file '{}' of the table", path);
                    throw;
                }
            });
    }
}

template <typename Definition, typename Configuration, bool is_data_lake>
VectorWithMemoryTracking<size_t> TableFunctionObjectStorage<Definition, Configuration, is_data_lake>::skipAnalysisForArguments(
    const QueryTreeNodePtr & query_node_table_function, ContextPtr) const
{
    /// `headers(...)` and `extra_credentials(...)` are wrappers that the storage parser removes before it classifies
    /// positional and named arguments (see `S3SecretArguments` and the S3/Azure `Configuration` parsers), so their
    /// nested `key = value` arguments (e.g. `role_arn = ...`) are skipped with them.
    VectorWithMemoryTracking<size_t> result;
    appendNamedArgumentIndexes(query_node_table_function, result, {"headers", "extra_credentials"});
    return result;
}

template <typename Definition, typename Configuration, bool is_data_lake>
std::shared_ptr<typename TableFunctionObjectStorage<Definition, Configuration, is_data_lake>::Settings>
TableFunctionObjectStorage<Definition, Configuration, is_data_lake>::createEmptySettings()
{
    if constexpr (is_data_lake)
        return std::make_shared<DataLakeStorageSettings>();
    else
        return std::make_shared<StorageObjectStorageSettings>();
}

template <typename Definition, typename Configuration, bool is_data_lake>
void TableFunctionObjectStorage<Definition, Configuration, is_data_lake>::parseArguments(const ASTPtr & ast_function, ContextPtr context)
{
    /// Clone ast function, because we can modify its arguments like removing headers.
    auto ast_copy = ast_function->clone();
    ASTs & args_func = ast_copy->children;
    if (args_func.size() != 1)
        throw Exception(ErrorCodes::NUMBER_OF_ARGUMENTS_DOESNT_MATCH, "Table function '{}' must have arguments.", getName());

    settings = createEmptySettings();

    auto & args = args_func.at(0)->children;
    /// Support storage settings in table function,
    /// e.g. `s3(endpoint, ..., SETTINGS setting=value, ..., setting=value)`
    /// We do similarly for some other table functions
    /// whose storage implementation supports storage settings (for example, MySQL).
    for (auto it = args.begin(); it != args.end(); ++it)
    {
        ASTSetQuery * settings_ast = (*it)->as<ASTSetQuery>();
        if (settings_ast)
        {
            settings->loadFromQuery(*settings_ast);
            args.erase(it);
            break;
        }
    }
    parseArgumentsImpl(args, context);
}

template <typename Definition, typename Configuration, bool is_data_lake>
ColumnsDescription TableFunctionObjectStorage<
    Definition, Configuration, is_data_lake>::getActualTableStructure(ContextPtr context, bool /*is_insert_query*/) const
{
    if (configuration->getStructure() == "auto")
    {
        /// The metadata is initialized here, so the check is set before. Resolving the structure only reads: `DESCRIBE` passes
        /// is_insert_query = true too. A table created from the function is not checked, as in `executeImpl`.
        if (!creates_table)
            checkPathsIfSourceGrantFiltered(context, /*is_insert_query*/ false);
        configuration->check(context);
        auto storage = getObjectStorage(context, /*create_readonly=*/ true);
        configuration->lazyInitializeIfNeeded(object_storage, context);

        std::string sample_path;
        ColumnsDescription columns;
        resolveSchemaAndFormat(
            columns,
            std::move(storage),
            configuration,
            /* format_settings */std::nullopt,
            sample_path,
            context);

        HivePartitioningUtils::setupHivePartitioningForObjectStorage(
            columns,
            configuration,
            sample_path,
            /* inferred_schema */ true,
            /* format_settings */ std::nullopt,
            context);

        return columns;
    }
    return parseColumnsListFromString(configuration->getStructure(), context);
}

template <typename Definition, typename Configuration, bool is_data_lake>
StoragePtr TableFunctionObjectStorage<Definition, Configuration, is_data_lake>::executeImpl(
    const ASTPtr & /* ast_function */,
    ContextPtr context,
    const std::string & table_name,
    ColumnsDescription cached_columns,
    bool is_insert_query) const
{
    chassert(configuration);
    if (!isTableDefinition(cached_columns))
        checkPathsIfSourceGrantFiltered(context, is_insert_query);
    ColumnsDescription columns;

    if (configuration->getStructure() != "auto")
        columns = parseColumnsListFromString(configuration->getStructure(), context);
    else if (!structure_hint.empty())
        columns = structure_hint;
    else if (!cached_columns.empty())
        columns = cached_columns;

    StoragePtr storage;
    const auto & query_settings = context->getSettingsRef();

    const auto parallel_replicas_cluster_name = query_settings[Setting::cluster_for_parallel_replicas].toString();
    /// Only use parallel replicas if the Cluster variant of this table function exists
    /// (e.g. `s3Cluster` for `s3`). Table functions without a Cluster variant (e.g. `paimonLocal`)
    /// cannot distribute work via task iterators, so distributing would just read all data on every replica.
    /// `getName`, not `Definition::name`: with `TableFunctionObjectStorageClusterFallback`
    /// the definition is the *Cluster one, while the invoked function is `s3`.
    /// The data files of the change data feed of a Delta Lake table (`delta_lake_snapshot_start_version`) are not
    /// distributed between replicas, because their selected rows and additional columns are not sent to replicas.
    const bool is_delta_lake_change_data_feed = configuration->isDataLakeConfiguration()
        && (query_settings[Setting::delta_lake_snapshot_start_version] != -1
            || query_settings[Setting::delta_lake_snapshot_end_version] != -1);
    const auto can_use_parallel_replicas = context->canReplaceClusterEngineWithClusterVariant()
        && TableFunctionFactory::instance().isTableFunctionName(getName() + "Cluster")
        && !is_delta_lake_change_data_feed;

    const auto is_secondary_query = context->getClientInfo().query_kind == ClientInfo::QueryKind::SECONDARY_QUERY;

    /// Stored columns accompany a table definition rather than an ad-hoc query, so creation and
    /// replay must resolve to the same storage.
    if (can_use_parallel_replicas && !is_secondary_query && !is_insert_query && cached_columns.empty()
        && !context->isSQLSecurityOverriddenBody()
        && StorageObjectStorageCluster::canSendToNodes(*configuration, context, parallel_replicas_cluster_name))
    {
        storage = std::make_shared<StorageObjectStorageCluster>(
            parallel_replicas_cluster_name,
            configuration,
            getObjectStorage(context, !is_insert_query),
            StorageID(getDatabaseName(), table_name),
            columns,
            ConstraintsDescription{},
            partition_by,
            /* order_by */ nullptr,
            context,
            /* comment */ String{},
            /* format_settings */ std::nullopt, /// No format_settings
            /* mode */ LoadingStrictnessLevel::CREATE,
            configuration->getCatalog(context, StorageID(getDatabaseName(), table_name)),
            /* if_not_exists */ false,
            /* is_datalake_query*/ false,
            /* is_table_function */ true);

        storage->startup();
        return storage;
    }

    /// For a data-lake function with `SETTINGS disk = '...'` this returns the table's private copy of the
    /// disk's object storage (see `DataLakeConfiguration::fromDisk`), never the disk's own storage: the
    /// settings update in `lazyInitializeIfNeeded` must not touch the disk.
    ///
    /// Note: distributed_processing is always false for non-cluster table functions (s3, azure, etc.).
    /// Cluster table functions (s3Cluster, etc.) handle distributed processing in their own getStorage() method.
    storage = std::make_shared<StorageObjectStorage>(
        configuration,
        getObjectStorage(context, !is_insert_query),
        context,
        StorageID(getDatabaseName(), table_name),
        columns,
        ConstraintsDescription{},
        /* comment */ String{},
        /* format_settings */ std::nullopt,
        /* mode */ LoadingStrictnessLevel::CREATE,
        /* catalog*/ nullptr,
        /* if_not_exists*/ false,
        /* is_datalake_query*/ false,
        /* distributed_processing */ false,
        /* partition_by */ partition_by,
        /* order_by */ nullptr,
        /* is_table_function */true);

    storage->startup();
    return storage;
}

#if USE_AWS_S3
/// `gcs()` table function. Picks the backend per query: the native GCS configuration when
/// `use_native_gcs` is set, otherwise the S3-compatibility configuration (the default, unchanged).
/// The argument grammar is identical to `s3()` in both cases.
/// On builds without the Google Cloud SDK the setting must fail closed rather than silently
/// falling through to the S3-compatibility path.
class TableFunctionGCS : public TableFunctionObjectStorage<GCSDefinition, StorageS3Configuration>
{
public:
    void parseArgumentsImpl(ASTs & args, const ContextPtr & context) override
    {
        /// A replayed stored definition (`CREATE TABLE ... AS gcs(...)`) always uses the S3-compatibility backend: a new
        /// one cannot be created with `use_native_gcs` (see `checkCanBeUsedToCreateTable`), so it was created on that
        /// backend, and the setting of the session that attaches it must not change the backend.
        if (context->getSettingsRef()[Setting::use_native_gcs] && !arguments_from_stored_definition)
        {
#if USE_GOOGLE_CLOUD
            configuration = std::make_shared<StorageGCSConfiguration>();
#else
            throw Exception(
                ErrorCodes::SUPPORT_IS_DISABLED,
                "The setting `use_native_gcs` is enabled, but ClickHouse was built without Google Cloud support. "
                "Unset `use_native_gcs` to use the S3-compatibility path");
#endif
        }
        else
            configuration = std::make_shared<StorageS3Configuration>();

        configuration->arguments_from_stored_definition = arguments_from_stored_definition;
        configuration->initialize(args, context, /* with_structure */ true);
    }

    /// A table created with `CREATE TABLE ... AS gcs(...)` is stored as that definition, which does not record the backend:
    /// it is chosen again by `use_native_gcs` of the session that attaches it, or of the server on startup, so a native
    /// table would turn into an S3-compatibility one (another API and other credentials). Refuse to create one, as
    /// `ENGINE = GCS` stays on the S3-compatibility backend for the same reason. A stored definition is not refused: it
    /// was created without the setting, and it is attached on the S3-compatibility backend whatever the setting is.
    void checkCanBeUsedToCreateTable(const ContextPtr & context) const override
    {
        if (!arguments_from_stored_definition && context->getSettingsRef()[Setting::use_native_gcs])
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "A table cannot be created from the `gcs` table function with `use_native_gcs`: the table definition does not "
                "record the backend, so the table would use the S3-compatibility backend after it is attached again. Use "
                "a native GCS disk (`disk = disk(type = object_storage, object_storage_type = gcs, ...)`), or create the "
                "table without `use_native_gcs`");
    }
};
#endif

void registerTableFunctionObjectStorage(TableFunctionFactory & factory)
{
    UNUSED(factory);
#if USE_AWS_S3
    /// The `gcs` reference page (docs/reference/functions/table-functions/gcs.mdx) is regenerated from this
    /// description, so both registration branches carry the full page body, including the "Native GCS
    /// integration" section: the page documents the feature (experimental, off by default) regardless of
    /// whether this particular build has the native backend compiled in.
    const String gcs_description = R"DOCS_MD(
Provides a table-like interface to `SELECT` and `INSERT` data from [Google Cloud Storage](https://cloud.google.com/storage/). Requires the [`Storage Object User` IAM role](https://cloud.google.com/storage/docs/access-control/iam-roles).

This is an alias of the [s3 table function](/reference/functions/table-functions/s3).

If you have multiple replicas in your cluster, you can use the [s3Cluster function](/reference/functions/table-functions/s3Cluster) (which works with GCS) instead to parallelize inserts.

## Syntax {#syntax}

```sql
gcs(url [, NOSIGN | hmac_key, hmac_secret] [,format] [,structure] [,compression_method] [,partition_strategy])
gcs(named_collection[, option=value [,..]])
```

<Tip>
**GCS**

The GCS Table Function integrates with Google Cloud Storage by using the GCS XML API and HMAC keys.
See the [Google interoperability docs](https://cloud.google.com/storage/docs/interoperability) for more details about the endpoint and HMAC.
</Tip>

## Native GCS integration {#native-gcs}

<Note>
**Experimental feature**

Native GCS integration is an experimental feature (the `use_native_gcs` setting is in the experimental tier and off by default). Its behavior may change in future releases.
</Note>

By default `gcs` talks to Google Cloud Storage through its S3-compatible XML API (using the AWS SDK and HMAC keys). Enable the [`use_native_gcs`](/reference/settings/session-settings/use#use_native_gcs) setting to instead use the native Google Cloud SDK (`google-cloud-cpp`, the GCS JSON API):

```sql
SELECT * FROM gcs('https://storage.googleapis.com/my-bucket/data.parquet')
SETTINGS use_native_gcs = 1;
```

In native mode credentials are resolved via the Google-native mechanisms rather than S3 HMAC keys:

- **Application Default Credentials** (the default when no credentials are given): `GOOGLE_APPLICATION_CREDENTIALS`, the GCE/GKE metadata server, or the `gcloud` SDK configuration.
- **`NOSIGN`**, and **`use_environment_credentials = 0`** — anonymous access (public buckets and the GCS emulator). A named collection that only specifies a `url` is anonymous, because that is what `use_environment_credentials = 0` means and named collections default it to `0`.
- **`google_adc_client_id`, `google_adc_client_secret`, `google_adc_refresh_token`** — a Google "authorized user" refresh-token triple. The access token minted from it is renewed as it nears expiry, so it is also usable by a long-lived disk.
- Those are the authentication modes supported by the SQL surface. Service-account keys are supported by server-configured GCS disks.

Positional HMAC `access_key_id`/`secret_access_key` arguments only apply to the default S3-compatibility path; leave `use_native_gcs` unset (the default) to keep using them.

The native backend uploads objects in the bucket's default storage class, so `storage_class_name` is rejected when `use_native_gcs` is enabled.

Native GCS is also available as a MergeTree storage disk via `object_storage_type: gcs` (or `type: gcs`). `use_native_gcs` gates the `gcs` table function and a dynamic `disk(...)` definition, while a disk defined in the server configuration is selected by that configuration alone and needs no session setting. The `GCS` table engine always stays on the S3-compatible backend, because table metadata must describe a stable backend across `ATTACH` and server restart and the backend choice is not persisted there yet. For the same reason a table cannot be created with `CREATE TABLE ... AS gcs(...)` while `use_native_gcs` is enabled. Such a disk can back an [`Iceberg`](/reference/engines/table-engines/integrations/iceberg) table through the `disk` setting.

## Arguments {#arguments}

| Argument                     | Description                                                                                                                                                                              |
|------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `url`                        | Bucket path to file. Supports following wildcards in readonly mode: `*`, `**`, `?`, `{abc,def}` and `{N..M}` where `N`, `M` — numbers, `'abc'`, `'def'` — strings.                       |
| `NOSIGN`                     | If this keyword is provided in place of credentials, all the requests will not be signed.                                                                                                |
| `hmac_key` and `hmac_secret` | Keys that specify credentials to use with given endpoint. Optional.                                                                                                                      |
| `format`                     | The [format](/reference/formats/index) of the file.                                                                                                                                        |
| `structure`                  | Structure of the table. Format `'column1_name column1_type, column2_name column2_type, ...'`.                                                                                            |
| `compression_method`         | Parameter is optional. Supported values: `none`, `gzip` or `gz`, `deflate`, `brotli` or `br`, `xz` or `LZMA`, `zstd` or `zst`, `lz4`, `bz2`, `snappy`. By default, it will autodetect compression method by file extension. For `snappy`, the wire format is selected by the [snappy_mode](/reference/settings/session-settings/other#snappy_mode) setting (`basic` by default). |
| `partition_strategy`         | Optional. Supported values: `wildcard` or `hive`. `wildcard` requires `{_partition_id}` in the path. Without an explicit strategy, a path with `{_partition_id}` uses `wildcard`. A path with another glob uses no partition strategy and ignores `PARTITION BY`. A path without a glob uses `hive` when `file_like_engine_default_partition_strategy` is `hive`; otherwise it uses no partition strategy. |

<Info>
**GCS**

The GCS path is in this format as the endpoint for the Google XML API is different than the JSON API:

```text
  https://storage.googleapis.com/<bucket>/<folder>/<filename(s)>
```

and not ~~https://storage.cloud.google.com~~.
</Info>

Arguments can also be passed using [named collections](/concepts/features/configuration/server-config/named-collections). In this case `url`, `format`, `structure`, `compression_method`, `partition_strategy` work in the same way, and some extra parameters are supported:

| Parameter                     | Description                                                                                                                                                                                                                       |
|-------------------------------|-----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `access_key_id`               | `hmac_key`, optional.                                                                                                                                                                                                             |
| `secret_access_key`           | `hmac_secret`, optional.                                                                                                                                                                                                          |
| `filename`                    | Appended to the url if specified.                                                                                                                                                                                                 |
| `use_environment_credentials` | Whether a request that carries no credentials of its own may resolve the ones of the server: the environment variables `AWS_CONTAINER_CREDENTIALS_RELATIVE_URI`, `AWS_CONTAINER_CREDENTIALS_FULL_URI`, `AWS_CONTAINER_AUTHORIZATION_TOKEN`, `AWS_EC2_METADATA_DISABLED` on the S3-compatibility path, and Application Default Credentials with `use_native_gcs`. **Named collections default it to `0`**, which is why a collection that only specifies a `url` reads anonymously; the built-in default of `1` applies to the other shapes. Whether `1` is honoured at all for a user query is decided by [`s3_allow_server_credentials_in_user_queries`](/reference/settings/session-settings/s3-allow#s3_allow_server_credentials_in_user_queries). |
| `no_sign_request`             | Disabled by default.                                                                                                                                                                                                              |
| `expiration_window_seconds`   | Default value is 120.                                                                                                                                                                                                             |

## Returned value {#returned-value}

A table with the specified structure for reading or writing data in the specified file.

## Examples {#examples}

Selecting the first two rows from the GCS file `https://storage.googleapis.com/clickhouse_public_datasets/my-test-bucket-768/data.csv.gz`. The compression method is detected automatically from the `.gz` file extension:

```sql
SELECT *
FROM gcs('https://storage.googleapis.com/clickhouse_public_datasets/my-test-bucket-768/data.csv.gz', 'CSV', 'column1 UInt32, column2 UInt32, column3 UInt32')
LIMIT 2;
```

```text
┌─column1─┬─column2─┬─column3─┐
│       1 │       2 │       3 │
│       3 │       2 │       1 │
└─────────┴─────────┴─────────┘
```

The same query as above, but with the `gzip` compression method specified explicitly instead of relying on autodetection:

```sql
SELECT *
FROM gcs('https://storage.googleapis.com/clickhouse_public_datasets/my-test-bucket-768/data.csv.gz', 'CSV', 'column1 UInt32, column2 UInt32, column3 UInt32', 'gzip')
LIMIT 2;
```

```text
┌─column1─┬─column2─┬─column3─┐
│       1 │       2 │       3 │
│       3 │       2 │       1 │
└─────────┴─────────┴─────────┘
```

## Usage {#usage}

Suppose that we have several files with following URIs on GCS:

-   'https://storage.googleapis.com/my-test-bucket-768/some_prefix/some_file_1.csv'
-   'https://storage.googleapis.com/my-test-bucket-768/some_prefix/some_file_2.csv'
-   'https://storage.googleapis.com/my-test-bucket-768/some_prefix/some_file_3.csv'
-   'https://storage.googleapis.com/my-test-bucket-768/some_prefix/some_file_4.csv'
-   'https://storage.googleapis.com/my-test-bucket-768/another_prefix/some_file_1.csv'
-   'https://storage.googleapis.com/my-test-bucket-768/another_prefix/some_file_2.csv'
-   'https://storage.googleapis.com/my-test-bucket-768/another_prefix/some_file_3.csv'
-   'https://storage.googleapis.com/my-test-bucket-768/another_prefix/some_file_4.csv'

Count the amount of rows in files ending with numbers from 1 to 3:

```sql
SELECT count(*)
FROM gcs('https://storage.googleapis.com/clickhouse_public_datasets/my-test-bucket-768/{some,another}_prefix/some_file_{1..3}.csv', 'CSV', 'column1 UInt32, column2 UInt32, column3 UInt32')
```

```text
┌─count()─┐
│      18 │
└─────────┘
```

Count the total amount of rows in all files in these two directories:

```sql
SELECT count(*)
FROM gcs('https://storage.googleapis.com/clickhouse_public_datasets/my-test-bucket-768/{some,another}_prefix/*', 'CSV', 'column1 UInt32, column2 UInt32, column3 UInt32')
```

```text
┌─count()─┐
│      24 │
└─────────┘
```

<Warning>
If your listing of files contains number ranges with leading zeros, use the construction with braces for each digit separately or use `?`.
</Warning>

Count the total amount of rows in files named `file-000.csv`, `file-001.csv`, ... , `file-999.csv`:

```sql
SELECT count(*)
FROM gcs('https://storage.googleapis.com/clickhouse_public_datasets/my-test-bucket-768/big_prefix/file-{000..999}.csv', 'CSV', 'name String, value UInt32');
```

```text
┌─count()─┐
│      12 │
└─────────┘
```

Insert data into file `test-data.csv.gz`:

```sql
INSERT INTO FUNCTION gcs('https://storage.googleapis.com/my-test-bucket-768/test-data.csv.gz', 'CSV', 'name String, value UInt32', 'gzip')
VALUES ('test-data', 1), ('test-data-2', 2);
```

Insert data into file `test-data.csv.gz` from existing table:

```sql
INSERT INTO FUNCTION gcs('https://storage.googleapis.com/my-test-bucket-768/test-data.csv.gz', 'CSV', 'name String, value UInt32', 'gzip')
SELECT name, value FROM existing_table;
```

Glob ** can be used for recursive directory traversal. Consider the below example, it will fetch all files from `my-test-bucket-768` directory recursively:

```sql
SELECT * FROM gcs('https://storage.googleapis.com/my-test-bucket-768/**', 'CSV', 'name String, value UInt32', 'gzip');
```

The below get data from all `test-data.csv.gz` files from any folder inside `my-test-bucket` directory recursively:

```sql
SELECT * FROM gcs('https://storage.googleapis.com/my-test-bucket-768/**/test-data.csv.gz', 'CSV', 'name String, value UInt32', 'gzip');
```

For production use cases it is recommended to use [named collections](/concepts/features/configuration/server-config/named-collections). Here is the example:
```sql

CREATE NAMED COLLECTION creds AS
        access_key_id = '***',
        secret_access_key = '***';
SELECT count(*)
FROM gcs(creds, url='https://s3-object-url.csv')
```

## Partitioned Write {#partitioned-write}

If you specify `PARTITION BY` expression when inserting data into `GCS` table, a separate file is created for each partition value. Splitting the data into separate files helps to improve reading operations efficiency.

A path containing `{_partition_id}` implies the `wildcard` partition strategy, so the explicit `partition_strategy='wildcard'` in the examples below is optional. A path with another glob uses no partition strategy and ignores `PARTITION BY`. A path without a glob uses `hive` when `file_like_engine_default_partition_strategy` is `hive`; otherwise it uses no partition strategy.

**Examples**

1. Using partition ID in a key creates separate files:

```sql
INSERT INTO TABLE FUNCTION
    gcs('http://bucket.amazonaws.com/my_bucket/file_{_partition_id}.csv', 'CSV', 'a String, b UInt32, c UInt32', partition_strategy='wildcard')
    PARTITION BY a VALUES ('x', 2, 3), ('x', 4, 5), ('y', 11, 12), ('y', 13, 14), ('z', 21, 22), ('z', 23, 24);
```
As a result, the data is written into three files: `file_x.csv`, `file_y.csv`, and `file_z.csv`.

2. Using partition ID in a bucket name creates files in different buckets:

```sql
INSERT INTO TABLE FUNCTION
    gcs('http://bucket.amazonaws.com/my_bucket_{_partition_id}/file.csv', 'CSV', 'a UInt32, b UInt32, c UInt32', partition_strategy='wildcard')
    PARTITION BY a VALUES (1, 2, 3), (1, 4, 5), (10, 11, 12), (10, 13, 14), (20, 21, 22), (20, 23, 24);
```
As a result, the data is written into three files in different buckets: `my_bucket_1/file.csv`, `my_bucket_10/file.csv`, and `my_bucket_20/file.csv`.

## Related {#related}
- [S3 table function](/reference/functions/table-functions/s3)
- [S3 engine](/reference/engines/table-engines/integrations/s3)
)DOCS_MD";
    factory.registerFunction<TableFunctionGCS>(
        {.description = gcs_description, .category = FunctionDocumentation::Category::TableFunction},
        s3TableFunctionSecretArguments(false),
        {.allow_readonly = false, .named_collection_argument = 0}
    );

    factory.registerFunction<TableFunctionObjectStorage<COSNDefinition, StorageS3Configuration, false>>(
        {
            .description=R"(The table function can be used to read the data stored on COSN.)",
            .syntax = "cosn(url, access_key_id, secret_access_key)",
            .category = FunctionDocumentation::Category::TableFunction
        },
        s3TableFunctionSecretArguments(false),
        {.allow_readonly = false, .named_collection_argument = 0}
    );

    factory.registerFunction<TableFunctionObjectStorage<OSSDefinition, StorageS3Configuration, false>>(
        {
            .description=R"(The table function can be used to read the data stored on OSS.)",
            .syntax = "oss(url, access_key_id, secret_access_key)",
            .category = FunctionDocumentation::Category::TableFunction
        },
        s3TableFunctionSecretArguments(false),
        {.allow_readonly = false, .named_collection_argument = 0}
    );
#endif
}

#if USE_AZURE_BLOB_STORAGE
template class TableFunctionObjectStorage<AzureDefinition, StorageAzureConfiguration, false>;
template class TableFunctionObjectStorage<AzureClusterDefinition, StorageAzureConfiguration, false>;
#endif

#if USE_AWS_S3
template class TableFunctionObjectStorage<S3Definition, StorageS3Configuration, false>;
template class TableFunctionObjectStorage<S3ClusterDefinition, StorageS3Configuration, false>;
template class TableFunctionObjectStorage<GCSDefinition, StorageS3Configuration, false>;
template class TableFunctionObjectStorage<COSNDefinition, StorageS3Configuration, false>;
template class TableFunctionObjectStorage<OSSDefinition, StorageS3Configuration, false>;
#endif

#if USE_HDFS
template class TableFunctionObjectStorage<HDFSDefinition, StorageHDFSConfiguration, false>;
template class TableFunctionObjectStorage<HDFSClusterDefinition, StorageHDFSConfiguration, false>;
#endif

#if USE_AVRO
template class TableFunctionObjectStorage<IcebergClusterDefinition, StorageIcebergConfiguration, true>;
#endif

#if USE_AVRO
template class TableFunctionObjectStorage<IcebergLocalClusterDefinition, StorageLocalIcebergConfiguration, true>;
#endif

#if USE_AVRO && USE_AWS_S3
template class TableFunctionObjectStorage<IcebergS3ClusterDefinition, StorageS3IcebergConfiguration, true>;
template class TableFunctionObjectStorage<IcebergClusterDefinition, StorageS3IcebergConfiguration, true>;
#endif

#if USE_AVRO && USE_AZURE_BLOB_STORAGE
template class TableFunctionObjectStorage<IcebergAzureClusterDefinition, StorageAzureIcebergConfiguration, true>;
#endif

#if USE_AVRO && USE_HDFS
template class TableFunctionObjectStorage<IcebergHDFSClusterDefinition, StorageHDFSIcebergConfiguration, true>;
#endif

#if USE_AVRO && USE_AWS_S3
template class TableFunctionObjectStorage<PaimonS3ClusterDefinition, StorageS3PaimonConfiguration, true>;
template class TableFunctionObjectStorage<PaimonClusterDefinition, StorageS3PaimonConfiguration, true>;
#endif

#if USE_AVRO && USE_AZURE_BLOB_STORAGE
template class TableFunctionObjectStorage<PaimonAzureClusterDefinition, StorageAzurePaimonConfiguration, true>;
#endif

#if USE_AVRO && USE_HDFS
template class TableFunctionObjectStorage<PaimonHDFSClusterDefinition, StorageHDFSPaimonConfiguration, true>;
#endif

#if USE_PARQUET && USE_AWS_S3 && USE_DELTA_KERNEL_RS
template class TableFunctionObjectStorage<DeltaLakeClusterDefinition, StorageS3DeltaLakeConfiguration, true>;
template class TableFunctionObjectStorage<DeltaLakeS3ClusterDefinition, StorageS3DeltaLakeConfiguration, true>;
#endif

#if USE_PARQUET && USE_AZURE_BLOB_STORAGE && USE_DELTA_KERNEL_RS
template class TableFunctionObjectStorage<DeltaLakeAzureClusterDefinition, StorageAzureDeltaLakeConfiguration, true>;
#endif

#if USE_AWS_S3
template class TableFunctionObjectStorage<HudiClusterDefinition, StorageS3HudiConfiguration, true>;
#endif

#if USE_AVRO
void registerTableFunctionPaimon(TableFunctionFactory & factory);
void registerTableFunctionPaimon(TableFunctionFactory & factory)
{
#if USE_AWS_S3
    factory.registerFunction<TableFunctionPaimon>(
         {.description = R"DOCS_MD(
<ExperimentalBadge />

Provides a read-only table-like interface to Apache [Paimon](https://paimon.apache.org/) tables in Amazon S3, Azure, HDFS or locally stored.

## Syntax {#syntax}

```sql
paimon(url [,access_key_id, secret_access_key] [,format] [,structure] [,compression] [,extra_credentials])

paimonS3(url [,access_key_id, secret_access_key] [,format] [,structure] [,compression] [,extra_credentials])

paimonAzure(connection_string|storage_account_url, container_name, blobpath, [,account_name], [,account_key] [,format] [,compression_method])

paimonHDFS(path_to_table, [,format] [,compression_method])

paimonLocal(path_to_table, [,format] [,compression_method])
```

## Arguments {#arguments}

Description of the arguments coincides with description of arguments in table functions `s3`, `azureBlobStorage`, `HDFS` and `file` correspondingly.
`format` stands for the format of data files in the Paimon table.

For `paimonS3`, an optional `extra_credentials` parameter can be used to pass a `role_arn` for role-based access in ClickHouse Cloud. See [Secure S3](/products/cloud/guides/data-sources/accessing-s3-data-securely) for configuration steps.

### Returned value {#returned-value}

A table with the specified structure for reading data in the specified Paimon table.

## Limitations {#limitations}

Merge-on-read is not implemented, so a primary-key table is read only where Paimon reads it without merging: a bucket is
read when all its data files are above level 0, are known to have no retract rows, and are in one level. With
`deletion-vectors.enabled` or `'merge-engine' = 'first-row'` the files may be in several levels, and, unless
`batch-scan-mode` is set to a mode other than `none`, level-0 files are not read until they are compacted, as in Paimon.
Reading any other bucket throws; a full compaction in Paimon (`compact_strategy => 'full'`) makes it readable.

Deletion vectors are not applied, so **snapshots with deletion vectors cannot be read**: the result would still
contain the rows that later `DELETE` and `UPDATE` statements removed. Reading a snapshot whose index manifest lists
deletion vectors therefore throws, even after `deletion-vectors.enabled` is turned off.
A full compaction in Paimon (`compact_strategy => 'full'`) applies the deletion vectors, and the snapshots created after
it can be read again.

Each data file is read with the schema it was written with, and its top-level columns are matched to the current schema by
Paimon field id, so renamed columns and columns dropped and re-added under the same name read as in Spark.

Fields inside a `ROW` column are matched to data files by name, not by Paimon field id, so **data files written before a
field inside a `ROW` was renamed, or before such a field was dropped and another one with the same name (compared
case-insensitively) was added, cannot be read**: the result would contain `NULL` for the renamed field and the dropped
field's values for the re-added one. Reading such a data file therefore throws. Adding and dropping fields is supported.
Rewriting the table with the current schema in Paimon, for example with `INSERT OVERWRITE <table> SELECT * FROM <table>`,
makes the snapshots created after it readable.

## Defining a named collection {#defining-a-named-collection}

Here is an example of configuring a named collection for storing the URL and credentials:

```xml
<clickhouse>
    <named_collections>
        <paimon_conf>
            <url>http://test.s3.amazonaws.com/clickhouse-bucket/</url>
            <access_key_id>test</access_key_id>
            <secret_access_key>test</secret_access_key>
            <format>auto</format>
            <structure>auto</structure>
        </paimon_conf>
    </named_collections>
</clickhouse>
```

```sql
SELECT * FROM paimonS3(paimon_conf, filename = 'test_table')
DESCRIBE paimonS3(paimon_conf, filename = 'test_table')
```

## Aliases {#aliases}

Table function `paimon` is an alias to `paimonS3` now.

## Virtual Columns {#virtual-columns}

- `_path` — Path to the file. Type: `LowCardinality(String)`.
- `_file` — Name of the file. Type: `LowCardinality(String)`.
- `_size` — Size of the file in bytes. Type: `Nullable(UInt64)`. If the file size is unknown, the value is `NULL`.
- `_time` — Last modified time of the file. Type: `Nullable(DateTime)`. If the time is unknown, the value is `NULL`.
- `_etag` — The etag of the file. Type: `LowCardinality(String)`. If the etag is unknown, the value is `NULL`.

## Data Types supported {#data-types-supported}

| Paimon Data Type | ClickHouse Data Type
|-------|--------|
|BOOLEAN     |Bool      |
|TINYINT     |Int8      |
|SMALLINT     |Int16      |
|INTEGER     |Int32      |
|BIGINT     |Int64      |
|FLOAT     |Float32      |
|DOUBLE     |Float64      |
|STRING,VARCHAR,BYTES,VARBINARY     |String      |
|DATE     |Date32      |
|TIME(p),TIME     |Int64      |
|TIMESTAMP(p) WITH LOCAL TIME ZONE     |DateTime64(p)      |
|TIMESTAMP(p)     |DateTime64(p, 'UTC')      |
|CHAR(n)     |FixedString(n)      |
|BINARY(n)     |FixedString(n)      |
|DECIMAL(P,S)     |Decimal(P,S)      |
|ARRAY     |Array      |
|MAP     |Map    |
|ROW     |Tuple      |

## Partition supported {#partition-supported}
Data types supported in Paimon partition keys:
* `CHAR`
* `VARCHAR`
* `BOOLEAN`
* `DECIMAL`
* `TINYINT`
* `SMALLINT`
* `INTEGER`
* `DATE`
* `TIME`
* `TIMESTAMP`
* `TIMESTAMP WITH LOCAL TIME ZONE`
* `BIGINT`
* `FLOAT`
* `DOUBLE`

## See Also {#see-also}

* [Paimon cluster table function](/reference/functions/table-functions/paimonCluster)
)DOCS_MD", .category = FunctionDocumentation::Category::TableFunction},
         DataLake::withSecretSettings(s3TableFunctionSecretArguments(false)),
         {.allow_readonly = false, .named_collection_argument = 0});
    factory.registerFunction<TableFunctionPaimonS3>(
         {.description = R"(The table function can be used to read the Paimon table stored on S3 object store.)",
            .syntax = "paimonS3(url, access_key_id, secret_access_key)",
            .category = FunctionDocumentation::Category::TableFunction},
         DataLake::withSecretSettings(s3TableFunctionSecretArguments(false)),
         {.allow_readonly = false, .named_collection_argument = 0});

#endif
#if USE_AZURE_BLOB_STORAGE
    factory.registerFunction<TableFunctionPaimonAzure>(
         {.description = R"(The table function can be used to read the Paimon table stored on Azure object store.)",
            .syntax = "paimonAzure(url, access_key_id, secret_access_key)",
            .category = FunctionDocumentation::Category::TableFunction},
         DataLake::withSecretSettings(azureTableFunctionSecretArguments(false)),
         {.allow_readonly = false, .named_collection_argument = 0});
#endif
#if USE_HDFS
    factory.registerFunction<TableFunctionPaimonHDFS>(
         {.description = R"(The table function can be used to read the Paimon table stored on HDFS virtual filesystem.)",
            .syntax = "paimonHDFS(url)",
            .category = FunctionDocumentation::Category::TableFunction},
         DataLake::withSecretSettings(hdfsSecretArguments()),
         {.allow_readonly = false, .named_collection_argument = 0});
#endif
    factory.registerFunction<TableFunctionPaimonLocal>(
         {.description = R"(The table function can be used to read the Paimon table stored locally.)",
            .syntax = "paimonLocal(filename)",
            .category = FunctionDocumentation::Category::TableFunction},
         DataLake::withSecretSettings(SecretArgumentsSpec{}),
         {.allow_readonly = false, .named_collection_argument = 0});
}
#endif

#if USE_PARQUET && USE_DELTA_KERNEL_RS
void registerTableFunctionDeltaLake(TableFunctionFactory & factory);
void registerTableFunctionDeltaLake(TableFunctionFactory & factory)
{
    // Register the new local Delta Lake table function
    factory.registerFunction<TableFunctionDeltaLakeLocal>(
         {.description = R"(The table function can be used to read the DeltaLake table stored locally.)",
            .syntax = "deltaLakeLocal(path)",
            .category = FunctionDocumentation::Category::TableFunction},
         DataLake::withSecretSettings(SecretArgumentsSpec{}),
         {.allow_readonly = false, .named_collection_argument = 0});
}
#endif

void registerDataLakeTableFunctions(TableFunctionFactory & factory)
{
    UNUSED(factory);

#if USE_PARQUET && USE_DELTA_KERNEL_RS
    registerTableFunctionDeltaLake(factory);
#endif
#if USE_AVRO
    registerTableFunctionPaimon(factory);
#endif
}
}
