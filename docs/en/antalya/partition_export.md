# ALTER TABLE EXPORT PARTITION

## Overview

The `ALTER TABLE EXPORT PARTITION` command exports entire partitions from `MergeTree`-family tables to object storage (S3, Azure Blob Storage, etc.) or data lakes like Apache Iceberg tables (with and without catalogs), typically in Parquet format.

- On non replicated `MergeTree` tables the export runs entirely on the single node that received the command.
- On `Replicated*MergeTree` tables the export is coordinated across all replicas using ZooKeeper.

The set of parts that are exported is based on the list of parts the replica that received the export command sees. On `Replicated*MergeTree`, the other replicas will assist in the export process if they have those parts locally. Otherwise they will ignore it.

The partition export tasks of both engines can be observed through `system.partition_exports`.

`system.replicated_partition_exports` is kept as an alias of `system.partition_exports` for backwards compatibility. It returns exactly the same rows, including exports of plain `MergeTree` tables.

The same partition can not be exported to the same destination more than once. This behavior can be overriden with `export_merge_tree_partition_force_export`.

The export task can be killed by issuing the kill command: `KILL EXPORT PARTITION <where predicate for system.partition_exports>`.

The task is persistent - it should be resumed after crashes, failures and etc.

A part with no surviving rows writes no file. This happens when every row of the part was removed by a lightweight delete: the part is still exported, and counts as done, but it contributes nothing to the destination. If that is true of every part of the partition, the export produces no files at all and there is nothing to commit, so the task reaches `COMPLETED` without touching the destination. Such a part therefore has no entry in the `destination_file_paths` column of `system.partition_exports`.

### On Apache Iceberg storage exports:

Each MergeTree part that has surviving rows will become a separate file (or more depending on `max_bytes` and `max_rows` settings) following the engine naming convention. Once all parts have been exported, new snapshots / manifest files are generated and the data is comitted using the Apache Iceberg commit mechanism.

The manifest file produced by the commit contains a summary field `clickhouse.export-partition-transaction-id` that stores the transaction id. This field is used to implement idempotency and avoid data duplication. Some Apache Iceberg storage managers employ old manifests cleanup, ClickHouse does not.

**IMPORTANT**: In case the storage is managed by a 3rd party application that cleans up old manifest files, it is important that the TTL of such files are greater than the timeout of export partition tasks. If it is not configured in such a way, it is possible to accidentally duplicate data in the extremely rare case a ClickHouse node is the only node working on a given export task, commits the data to Iceberg, crashes before marking the task as done and only boots up after the manifest cleanup has deleted the commit manifest. In such scenario, ClickHouse would attempt to commit those files again producing duplicates. The task timeout on ClickHouse side is controlled by the setting `export_merge_tree_partition_task_timeout_seconds`.

The Iceberg manifest files contain statistics about the data. Exporting a merge tree partition is a non ephemeral long running task, in which nodes can be turned off and turned on. This means the stats of individual files need to be persisted somewhere in order to produce the final manifest. This is implemented through sidecars. Each data file exported will contain a "sibling" sidecar file named `<data_file_name>_clickhouse_export_part_sidecar.avro`. ClickHouse does not clean up these files, and they can be safely deleted once the data is comitted.

#### Source partition key compatibility

The source partition must not be split in the destination. This is validated at schedule time through two mechanisms:

1. Structural match: in case the source and destination are identical, the destination expression is a subset of the source expression or the destination expression can be entirely computed using only constants and the exact values guaranteed (pinned) by the source.
2. Dynamic proof: the destination expression is monotonic over the source partition min/max range.

#### Destination sort order compatibility {#destination-sort-order-compatibility}

An Apache Iceberg destination declares a sort order, and a plain object storage destination can declare one with `ORDER BY`. The export writes the rows of each part in the order the source stores them, without sorting, so every exported data file is sorted by the destination sort order only if the source `ORDER BY` guarantees it. This is validated at schedule time, and an export that cannot be proven to satisfy the sort order is rejected with `BAD_ARGUMENTS`:

1. A destination without a sort order is always accepted.
2. The destination sort order must be a prefix of the source sorting key. Every element must be the source element at the same position, or a monotonic function of it, in the same direction. For example, a source `ORDER BY (ts, id)` satisfies a destination sort order of `(ts)`, `(ts, id)` and `day(ts)`, but not `(id)`, `(id, ts)` or `(day(ts), id)`.
3. A function that is monotonic but not strictly (such as `day`, which maps many values to one) can only be the last element, because the rows tied on its result are not ordered by the elements that follow it.
4. For a `Nullable` source element, the `null-order` of the destination field must match where `MergeTree` stores the NULLs: last for an ascending key element and first for a descending one. A table created by ClickHouse declares `nulls-first` for every field, so it matches only descending elements.
5. A sort order that cannot be represented as a ClickHouse key (a multi-argument transform, for example) is rejected, not ignored.
6. With `export_merge_tree_part_schema_match_mode = 'POSITION'` (the default), every column the destination sort order reads must have the same name at the same position in both tables, as for the partition key columns. Otherwise the export is rejected, because the destination column would receive the values of a different source column.

The same rules apply to the `ORDER BY` clause of a plain object storage destination (`S3`, `Azure`, ...), except for the `null-order` rule, which does not exist there. The engine itself ignores that clause, so it only matters for this check. A destination without an `ORDER BY` accepts any source, ordered or not.

### On plain object storage exports:

Each MergeTree part will become a separate file with the following name convention: `<table_directory>/<partitioning>/<data_part_name>_<merge_tree_part_checksum>.<format>`. To ensure atomicity, a commit file containing the relative paths of all exported parts is also shipped. A data file should only be considered part of the dataset if a commit file references it. The commit file will be named using the following convention: `<table_directory>/commit_<partition_id>_<transaction_id>`.

## Plain (non-replicated) MergeTree {#plain-non-replicated-mergetree}

The command, its settings, the partition-key compatibility rules and the destination file layout are the same for both engines. Only the coordination differs as it is performed by a single node in the plain MergeTree case.

### Pending mutations {#plain-merge-tree-pending-mutations}

The pending-mutation gate is more conservative than on a `Replicated*MergeTree`. A plain `MergeTree` does not scope its mutation snapshot by partition, so a mutation restricted with `IN PARTITION` still marks the parts of every other partition as having pending mutations, and exporting an unaffected partition is refused with `PENDING_MUTATIONS_NOT_ALLOWED`. The gate fails closed - it never exports data that a pending mutation would have changed - so the effect is that you may have to wait for an unrelated mutation to finish, or set `export_merge_tree_part_throw_on_pending_mutations` to `false`.

## Syntax

```sql
ALTER TABLE [database.]table_name 
EXPORT PARTITION ID 'partition_id' 
TO TABLE [destination_database.]destination_table 
[SETTINGS setting_name = value, ...]
```

### Parameters

- **`table_name`**: The source Replicated*MergeTree table containing the partition to export
- **`partition_id`**: The partition identifier to export (e.g., `'2020'`, `'2021'`)
- **`destination_table`**: The target table for the export (typically an S3, Azure, or other object storage table)

## Requirements

`EXPORT PARTITION` exports each part via the same mechanism as [`EXPORT PART`](/docs/en/antalya/part_export.md#requirements), so the source and destination tables must satisfy the same compatibility requirements. Columns are matched by position by default, or by their exact, case-sensitive name if `export_merge_tree_part_schema_match_mode = 'NAME'` is set, and column types may differ: values are cast the way `INSERT ... SELECT` casts them, so a narrowing cast (for example `Int64` to `Int32`) wraps out-of-range values instead of failing. For an Apache Iceberg destination, the destination column types are those of the Iceberg schema (for example `int` is `Int32` and `date` is `Date32`), not the ones the destination table was declared with. When exporting to Apache Iceberg, the partition value written to the metadata is derived from the source partition columns by casting them to the destination partition-field types and applying the destination partition transform, the same computation the exported data files use, so the metadata stays consistent with the data files. Beyond that, the following requirements apply:

1. **Column count** - by default, every source column must have a corresponding destination column, and vice versa; a mismatch throws `NUMBER_OF_COLUMNS_DOESNT_MATCH`. Which source column corresponds to which destination column is determined by `export_merge_tree_part_schema_match_mode`. Set `export_merge_tree_part_ignore_extra_source_columns = 1` to relax this in one direction: a source column without a corresponding destination column is dropped and not exported, instead of throwing. The destination having a column absent from the source is always rejected, regardless of this setting.
2. **`PARTITION BY` expressions** - the whole source partition must land in a single destination partition. Identical expressions always satisfy this; otherwise the destination expression has to be computable from the values the source partition key pins, or be proven single-valued over the partition's min/max range. The same requirement applies to the partition fields and transforms of an Apache Iceberg destination. See [Source partition key compatibility](#source-partition-key-compatibility).
3. **Partition key column positions and layouts** - every top-level column that provides a column or subcolumn used by the source table's partition key must have the same name at the same position in the destination table's schema. Named `Tuple` elements within such a column must also be declared in the same order, including tuples nested inside `Array` or `Map`. This applies even if both tables' `PARTITION BY` expressions are textually identical. See [`EXPORT PART` requirements](/docs/en/antalya/part_export.md#requirements) for a worked example and the corresponding exception message.
4. **Destination sort order** - the sort order of an Apache Iceberg destination, or the `ORDER BY` of a plain object storage one, has to be guaranteed by the source `ORDER BY`. See [Destination sort order compatibility](#destination-sort-order-compatibility).

The destination table must have the same schema and partitioning on every replica that can run the export. A mismatch on any one of them can fail the whole task.

## Settings

### Server Settings

#### `allow_experimental_export_merge_tree_partition` (Required)

- **Type**: `Bool`
- **Default**: `false`
- **Description**: Enable the `EXPORT PARTITION` feature for both `Replicated*MergeTree` and plain `MergeTree` tables. It is experimental and not yet ready for production use.

### Query Settings

#### `export_merge_tree_partition_force_export` (Optional)

- **Type**: `Bool`
- **Default**: `false`
- **Description**: Ignore existing partition export and overwrite the ZooKeeper entry. Allows re-exporting a partition that was already exported to the same destination. **IMPORTANT:** this is dangerous because it can lead to duplicated data, use it with caution.

#### `export_merge_tree_partition_retry_initial_backoff_seconds` (Optional)

- **Type**: `UInt64`
- **Default**: `5`
- **Description**: Initial delay (in seconds) before retrying a failed part export. The delay grows exponentially with the per-replica retry count (`delay = min(initial << (attempts - 1), max)`). The back-off is per-replica in-memory state: it only spaces this replica's retries out in time and never prevents another replica from attempting the same part. Retryable failures (transient memory/network/object-storage/Keeper errors) are retried until the task succeeds or `export_merge_tree_partition_task_timeout_seconds` elapses, while non-retryable failures (e.g. schema/type incompatibilities) fail the task immediately.

#### `export_merge_tree_partition_retry_max_backoff_seconds` (Optional)

- **Type**: `UInt64`
- **Default**: `300`
- **Description**: Maximum delay (in seconds) between retries of a failed part export. Caps the exponential growth controlled by `export_merge_tree_partition_retry_initial_backoff_seconds`.

#### `export_merge_tree_part_file_already_exists_policy` (Optional)

- **Type**: `MergeTreePartExportFileAlreadyExistsPolicy`
- **Default**: `skip`
- **Description**: Policy for handling files that already exist during export. Possible values:
  - `skip` - Skip the file if it already exists
  - `error` - Throw an error if the file already exists
  - `overwrite` - Overwrite the file

### `export_merge_tree_part_throw_on_pending_mutations` (Optional)

- **Type**: `bool`
- **Default**: `true`
- **Description**: If set to true, throws if pending mutations exists for a given part. Note that by default mutations are applied to all parts, which means that if a mutation in practice would only affetct part/partition x, all the other parts/partition will throw upon export. The exception is when the `IN PARTITION` clause was used in the mutation command. Note the `IN PARTITION` clause is not properly implemented for plain MergeTree tables.

### `export_merge_tree_part_throw_on_pending_patch_parts` (Optional)

- **Type**: `bool`
- **Default**: `true`
- **Description**: If set to true, throws if pending patch parts exists for a given part. Note that by default mutations are applied to all parts, which means that if a mutation in practice would only affetct part/partition x, all the other parts/partition will throw upon export. The exception is when the `IN PARTITION` clause was used in the mutation command. Note the `IN PARTITION` clause is not properly implemented for plain MergeTree tables.

### `export_merge_tree_part_filename_pattern` (Optional)

- **Type**: `String`
- **Default**: `{part_name}_{checksum}`
- **Description**: Pattern for the filename of the exported merge tree part. The `part_name` and `checksum` are calculated and replaced on the fly. Additional macros are supported.

### `export_merge_tree_partition_task_timeout_seconds` (Optional)

- **Type**: `UInt64`
- **Default**: `3600`
- **Description**: The timeout is measured from the manifest's create_time. Set to 0 to disable the timeout.
When the timeout is exceeded the task transitions to KILLED (same terminal state as `KILL QUERY ... EXPORT PARTITION`), and a `last_exception_per_replica` entry on the replica that fires the timeout is populated with a timeout reason.

Notes:
- Enforcement is best-effort: actual kill latency is bounded by one manifest-updater poll cycle (~30s) plus ZooKeeper watch propagation.

### `export_merge_tree_part_schema_match_mode` (Optional)

- **Type**: `MergeTreePartExportSchemaMatchMode`
- **Default**: `POSITION`
- **Description**: Controls how `EXPORT PART`/`EXPORT PARTITION` matches source `MergeTree` columns to destination columns. Possible values:
  - `POSITION` (default) - columns are matched positionally, like `INSERT INTO dest SELECT * FROM src`. Column names are not otherwise considered.
  - `NAME` - every destination column is matched to a source column with the same exact, case-sensitive name, so destination columns may be declared in a different order than the source. A destination column absent from the source, including when it was renamed, throws `THERE_IS_NO_COLUMN`; there is no positional fallback.

  See `export_merge_tree_part_ignore_extra_source_columns` below for how a source column without a corresponding destination column is handled in each mode.

### `export_merge_tree_part_ignore_extra_source_columns` (Optional)

- **Type**: `Bool`
- **Default**: `false`
- **Description**: Controls whether `EXPORT PART`/`EXPORT PARTITION` tolerates a source `MergeTree` column that has no corresponding destination column.
  - `false` (default) - such a source column is rejected: the source and destination must match exactly. A mismatch throws `NUMBER_OF_COLUMNS_DOESNT_MATCH`.
  - `true` - a source column without a corresponding destination column is dropped and not exported, instead of throwing. The destination having a column absent from the source is still always rejected.

  Extra source columns are still read and evaluated (including `MATERIALIZED`/`ALIAS` columns, and any column another kept column's `ALIAS`/`MATERIALIZED` expression depends on) before being dropped, so this setting only changes which columns end up in the destination, not what is computed while reading the part. Type conversion is applied after columns are matched.

### `export_merge_tree_part_check_destination_schema_staleness_ms` (Optional)

- **Type**: `UInt64` (milliseconds)
- **Default**: `5000`
- **Description**: How stale the latest metadata version of an Apache Iceberg destination may be when each part export task checks, before it reads or writes anything, that the destination's schema and partition spec are still the ones the export was scheduled against. If they changed, the task fails with `METADATA_MISMATCH`.
  - `0` - the latest version is fetched from the object storage for every part.
  - a larger value - fewer requests, because the latest version is looked up through the Iceberg metadata files cache, shared by all part tasks of the table on a node, so a node lists the table at most once per window however many parts it exports. A change of the destination schema or partition spec can go unnoticed by this check for up to that long. The commit then notices it, after the data files were written, and the files are left behind.

  The destination column types of an export always come from the table metadata saved when the export was scheduled, whatever this setting is.

## Exporting to a catalog that forwards user tokens {#catalog-token-forwarding}

When the destination is a table of a [`DataLakeCatalog`](/engines/database-engines/datalakecatalog) database with `oauth_forward_user_token = 1`, catalog calls normally authenticate as the querying user. An export outlives that query: its tasks run in the background, possibly on another replica and after the user's session and token are gone, and the token is never stored in Keeper. So the export tasks authenticate to the catalog with the **service identity** of the database instead. This is controlled by the database setting `oauth_background_service_identity`, which is on by default:

```sql
CREATE DATABASE demo
ENGINE = DataLakeCatalog('http://lakekeeper:8181/catalog')
SETTINGS
    catalog_type = 'rest',
    warehouse = 'demo',
    catalog_credential = 'clickhouse:<client-secret>',
    oauth_forward_user_token = 1;
```

The service identity is:

- **Iceberg REST**: the `catalog_credential` of the database. ClickHouse requests a token with the client-credentials grant and renews it as it expires. A database in passthrough mode without `catalog_credential` has no service identity.
- **Glue**: `aws_role_arn` (already required for forwarding), assumed with the base credentials of the database. These are `aws_access_key_id` and `aws_secret_access_key` if given (user queries never use them), or else the server's own AWS identity. Assuming a role is not blocked by the restriction on server credentials in user queries (`s3_allow_server_credentials_in_user_queries`): only the credentials of the assumed role are used, and the role's trust policy is what controls access. It must trust the identity ClickHouse signs the `AssumeRole` call with (the owner of the keys, or the server's own identity) in addition to the web identity of the users. Anyone who can create such a database can use it to reach any role that trusts that identity.

If the database has no service identity, or you set `oauth_background_service_identity = 0` on it, `ALTER TABLE ... EXPORT PARTITION` to its tables is rejected right away. Turn it off when every catalog request must be made as a user: the catalog and AWS then never see a service identity for this database. The setting cannot be changed after the database is created, and with it set to `0` the Glue keys are rejected.

The service identity is used only by the export tasks. Ordinary queries without a user token still fail with `CATALOG_USER_TOKEN_NOT_AVAILABLE`.

When the command is issued, the user's token is used to resolve the destination table, and the user needs the `ALTER EXPORT PARTITION` privilege on the source and `INSERT` on the destination. Because the export is then served by the service identity of the database, which the catalog never granted to that user, the user also needs the `USE SERVICE IDENTITY` privilege on the destination table:

```sql
GRANT USE SERVICE IDENTITY ON glue_db.* TO exporter_role;
```

The privilege is required only when the destination is a table of a catalog that forwards user tokens and has a service identity. It is not needed for other destinations, including catalogs that do not forward tokens, where every user with `INSERT` already writes with the credentials of the database. `GRANT ALL` includes it. Like the other privileges, it is checked only when the command is issued: revoking it later does not stop an export that was already accepted. Then the destination is resolved once more with the service identity, so that a destination the background tasks cannot reach is rejected right away with an explicit error, instead of the export being accepted and failing repeatedly in the background. This check covers the catalog only: it does not verify that the service identity can write to the storage of the table.

Note that the tasks write to the destination with the permissions of the service identity, and the catalog sees the service identity, not the user, for this work. For Glue these are the permissions of `aws_role_arn`, which the users get as well. For Iceberg REST they can be broader than those of the user who issued the command.

## Examples

### Basic Export to S3

```sql
CREATE TABLE rmt_table (id UInt64, year UInt16) 
ENGINE = ReplicatedMergeTree('/clickhouse/tables/{database}/rmt_table', 'replica1') 
PARTITION BY year ORDER BY tuple();

CREATE TABLE s3_table (id UInt64, year UInt16) 
ENGINE = S3(s3_conn, filename='data', format=Parquet, partition_strategy='hive') 
PARTITION BY year;

INSERT INTO rmt_table VALUES (1, 2020), (2, 2020), (3, 2020), (4, 2021);

ALTER TABLE rmt_table EXPORT PARTITION ID '2020' TO TABLE s3_table;

## Killing Exports

You can cancel in-progress partition exports using the `KILL EXPORT PARTITION` command:

```sql
KILL EXPORT PARTITION 
WHERE partition_id = '2020' 
  AND source_table = 'rmt_table' 
  AND destination_table = 's3_table'
```

## Monitoring

### Active and Completed Exports

Monitor partition exports using the `system.partition_exports` table:

```sql
arthur :) select * from system.partition_exports Format Vertical;

SELECT *
FROM system.partition_exports
FORMAT Vertical

Query id: 9efc271a-a501-44d1-834f-bc4d20156164

Row 1:
──────
source_database:            default
source_table:               replicated_source
destination_database:       default
destination_table:          s3_destination
create_time:                2025-11-21 18:21:51
partition_id:               2022
transaction_id:             9b2c1e5a-3f47-4c8e-8a1d-6f0b2d4e7c31
query_id:                   3fa3c8d3-7d6b-4f8b-9aa2-2c1f1ad0a111
source_replica:             r1
parts:                      ['2022_0_0_0','2022_1_1_0','2022_2_2_0']
parts_count:                3
parts_to_do:                0
status:                     COMPLETED
last_exception_per_replica: []
exception_count:            0
destination_file_paths:     {'2022_0_0_0':['data/year=2022/2022_0_0_0_<hash>.parquet'],'2022_1_1_0':['data/year=2022/2022_1_1_0_<hash>.parquet'],'2022_2_2_0':['data/year=2022/2022_2_2_0_<hash>.parquet']}
committed_metadata_file:
committed_manifest_list:
committed_manifest_file:
committed_marker_file:      data/commit_2022_9b2c1e5a-3f47-4c8e-8a1d-6f0b2d4e7c31

Row 2:
──────
source_database:            default
source_table:               replicated_source
destination_database:       default
destination_table:          iceberg_destination
create_time:                2025-11-21 18:20:35
partition_id:               2021
transaction_id:             d0e4f7a2-8c19-4b6d-9e3a-1f5c7b2e9d40
query_id:                   1c8e0fd0-6a3a-4d6e-9bd6-bdf64adfe118
source_replica:             r2
parts:                      ['2021_0_0_0']
parts_count:                1
parts_to_do:                0
status:                     COMPLETED
last_exception_per_replica: [('r1','Code: 999. Coordination::Exception: Session expired','2021_0_0_0','2025-11-21 18:20:42',1)]
exception_count:            1
destination_file_paths:     {'2021_0_0_0':['data/year=2021/2021_0_0_0_<hash>.parquet']}
committed_metadata_file:    data/metadata/v3.metadata.json
committed_manifest_list:    data/metadata/snap-4029103741930112856-1-<uuid>.avro
committed_manifest_file:    data/metadata/<uuid>-m0.avro
committed_marker_file:

2 rows in set. Elapsed: 0.019 sec. 

arthur :) 
```

Status values include:
- `PENDING` - Export is queued / in progress
- `COMPLETED` - Export finished successfully
- `FAILED` - Export failed
- `KILLED` - Export was cancelled

### Exception columns

- `last_exception_per_replica` is an `Array(Tuple(replica String, message String, part String, time DateTime, count UInt64))`. Each tuple is the most recent exception observed by a single replica plus a best-effort within-replica `count`. Replicas that have never reported an exception are omitted. A plain `MergeTree` export runs on a single node, so it contributes at most one tuple and its `replica` is empty.
- `exception_count` is the sum of every `count` in `last_exception_per_replica`. Each replica owns its own counter, so cross-replica updates do not race; the sum is exact w.r.t. the snapshot returned. Within a single replica concurrent failing writers may under-count by one.

### Per-part destination file paths

- `destination_file_paths` is a `Map(String, Array(String))` keyed by source part name. Each value is the list of file paths written to the destination object storage when that part was exported (a single part can produce multiple files depending on `max_bytes` / `max_rows`). For an Iceberg destination the values are the full paths registered in the Iceberg metadata (for example `s3://bucket/path/data/file.parquet`); for other object storage destinations they are keys relative to the bucket. On a `Replicated*MergeTree` source, if a refresh cannot read a processed entry from ZooKeeper, the affected key holds the sentinel `<failed to read from zk>` instead of silently under-counting.

### Commit info columns

- `committed_metadata_file` — for Iceberg destinations: path of the new `vN.metadata.json` written by the commit. Empty for non-Iceberg destinations and before the commit lands. If the commit was already finished by a previous run (detected via the transaction id stored in the snapshot summary), this column carries a human-readable sentinel string instead of a path because the original committer's paths are not recoverable from inside the impl.
- `committed_manifest_list` — for Iceberg destinations: path of the manifest list file (`snap-*.avro`) referenced by the new snapshot. Empty under the same conditions as `committed_metadata_file`.
- `committed_manifest_file` — for Iceberg destinations: path of the manifest file referenced by `committed_manifest_list`. Empty under the same conditions as `committed_metadata_file`.
- `committed_marker_file` — for plain object storage destinations: path of the per-transaction commit marker file written by the destination. Empty for Iceberg destinations and for tasks that have not committed yet.

To pick the latest exception across replicas:

```sql
SELECT
    arraySort(x -> -x.time, last_exception_per_replica)[1] AS latest_exception
FROM system.partition_exports
WHERE source_table = 'rmt_table' AND destination_table = 's3_table';
```

## Related Features

- [ALTER TABLE EXPORT PART](/docs/en/antalya/part_export.md) - Export individual parts (non-replicated)
