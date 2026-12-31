#!/usr/bin/env bash
# Tags: no-fasttest

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

WORKING_DIR="${CLICKHOUSE_USER_FILES_UNIQUE}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/nulls.parquet"

# One row group with a single data page per column. `allnull` is entirely NULL, so its chunk is
# materialized as a constant (no data pages are read). `mixed` has NULLs and values.
${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT
    number AS k,
    CAST(NULL AS Nullable(Int64)) AS allnull,
    if(number % 2 = 0, NULL, number)::Nullable(Int64) AS mixed,
    CAST(NULL AS Nullable(String)) AS allnull_s
  FROM numbers(6)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 100,
           output_format_parquet_compression_method = 'none'
"

# The target columns are not Nullable and have a DEFAULT. With input_format_null_as_default, the
# NULLs of the file are read as the column DEFAULT, and with input_format_defaults_for_omitted_fields
# the rows marked as defaulted get the DEFAULT expression.
SETTINGS="--input_format_defaults_for_omitted_fields=1 --input_format_null_as_default=1"

for optimization in 0 1
do
    echo "-- constant-column optimization ${optimization}"
    ${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS t_${optimization}"
    ${CLICKHOUSE_CLIENT} -q "
      CREATE TABLE t_${optimization} (k UInt64, allnull Int64 DEFAULT 42, mixed Int64 DEFAULT 42, allnull_s String DEFAULT 'x')
      ENGINE = MergeTree ORDER BY k
    "
    ${CLICKHOUSE_CLIENT} ${SETTINGS} --input_format_parquet_verify_checksums=0 \
        --input_format_parquet_use_constant_column_optimization=${optimization} \
        --query_id="${CLICKHOUSE_TEST_UNIQUE_NAME}_${optimization}" --query "INSERT INTO t_${optimization} FORMAT Parquet" < "${DATA_FILE}"
    ${CLICKHOUSE_CLIENT} -q "SELECT k, allnull, mixed, allnull_s FROM t_${optimization} ORDER BY k"
    ${CLICKHOUSE_CLIENT} -q "DROP TABLE t_${optimization}"
done

echo "-- checksums are verified (normal decode), for comparison"
${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS t_checksums"
${CLICKHOUSE_CLIENT} -q "
  CREATE TABLE t_checksums (k UInt64, allnull Int64 DEFAULT 42, mixed Int64 DEFAULT 42, allnull_s String DEFAULT 'x')
  ENGINE = MergeTree ORDER BY k
"
${CLICKHOUSE_CLIENT} ${SETTINGS} --input_format_parquet_verify_checksums=1 \
    --query "INSERT INTO t_checksums FORMAT Parquet" < "${DATA_FILE}"
${CLICKHOUSE_CLIENT} -q "SELECT k, allnull, mixed, allnull_s FROM t_checksums ORDER BY k"
${CLICKHOUSE_CLIENT} -q "DROP TABLE t_checksums"

# Check the constant path with a SELECT that reads the all-null column (count() alone reads no columns).
# clickhouse-test randomizes use_columns_cache. With the cache, the second query could take the column from
# the entry written by the first one, so the cache is turned off.
echo "-- the constant path is used only with the optimization"
for optimization in 0 1
do
    ${CLICKHOUSE_CLIENT} --query_id="${CLICKHOUSE_TEST_UNIQUE_NAME}_select_${optimization}" -q "
      SELECT countIf(allnull IS NULL) FROM file('${DATA_FILE}', Parquet, 'k UInt64, allnull Nullable(Int64), mixed Nullable(Int64), allnull_s Nullable(String)')
      SETTINGS input_format_parquet_verify_checksums = 0, input_format_parquet_use_constant_column_optimization = ${optimization},
               use_columns_cache = 0
    " > /dev/null
done
${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log"
for optimization in 0 1
do
    ${CLICKHOUSE_CLIENT} -q "
      SELECT ProfileEvents['ParquetConstantColumnChunks'] > 0
      FROM system.query_log
      WHERE event_date >= yesterday() AND event_time >= now() - 600
        AND query_id = '${CLICKHOUSE_TEST_UNIQUE_NAME}_select_${optimization}' AND type = 'QueryFinish' AND current_database = currentDatabase()
    "
done

rm -rf "${WORKING_DIR}"
