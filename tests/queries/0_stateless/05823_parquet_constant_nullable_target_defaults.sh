#!/usr/bin/env bash
# Tags: no-fasttest

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

USER_FILES_PATH=$($CLICKHOUSE_CLIENT_BINARY --query "select _path,_file from file('nonexist.txt', 'CSV', 'val1 char')" 2>&1 | grep Exception | awk '{gsub("/nonexist.txt","",$9); print $9}')
WORKING_DIR="${USER_FILES_PATH}/${CLICKHOUSE_TEST_UNIQUE_NAME}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/nulls.parquet"

# One row group of 300 rows, with small data pages so that every subgroup of 100 rows is a whole run of pages.
# `a` is NULL in rows 0..99 (an all-null run of pages inside a row group that is not all-null: materialized per
# subgroup), mixed in rows 100..199, and non-null in rows 200..299. `b` and `c` are entirely NULL (materialized per
# column chunk).
${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT
    number AS k,
    if(number < 100, NULL, if(number < 200, if(number % 2 = 0, NULL, number), number))::Nullable(Int64) AS a,
    CAST(NULL AS Nullable(String)) AS b,
    CAST(NULL AS Nullable(Int64)) AS c
  FROM numbers(300)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 300,
           output_format_parquet_data_page_size = 1, output_format_parquet_batch_size = 10,
           output_format_parquet_compression_method = 'none', output_format_parquet_write_bloom_filter = 0
"

# `a` and `b` are Nullable and have a DEFAULT: their NULLs must be kept, not replaced by the DEFAULT. `c` is not
# Nullable: its NULLs are substituted by the DEFAULT (input_format_null_as_default).
for optimization in 0 1
do
    echo "-- constant-column optimization ${optimization}"
    ${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS t_${optimization}"
    ${CLICKHOUSE_CLIENT} -q "
      CREATE TABLE t_${optimization} (k UInt64, a Nullable(Int64) DEFAULT 42, b Nullable(String) DEFAULT 'x', c Int64 DEFAULT 42)
      ENGINE = MergeTree ORDER BY k
    "
    ${CLICKHOUSE_CLIENT} --input_format_defaults_for_omitted_fields=1 --input_format_null_as_default=1 \
        --input_format_parquet_verify_checksums=0 --input_format_parquet_use_constant_column_optimization=${optimization} \
        --input_format_parquet_use_column_index_for_constant_columns=1 --input_format_parquet_max_block_size=100 \
        --query_id="${CLICKHOUSE_TEST_UNIQUE_NAME}_${optimization}" --query "INSERT INTO t_${optimization} FORMAT Parquet" < "${DATA_FILE}"
    ${CLICKHOUSE_CLIENT} -q "SELECT count(), countIf(a IS NULL), countIf(a = 42), sum(ifNull(a, -1)), countIf(b IS NULL), countIf(b = 'x'), sum(c) FROM t_${optimization}"
    ${CLICKHOUSE_CLIENT} -q "DROP TABLE t_${optimization}"
done

echo "-- checksums are verified (normal decode), for comparison"
${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS t_checksums"
${CLICKHOUSE_CLIENT} -q "
  CREATE TABLE t_checksums (k UInt64, a Nullable(Int64) DEFAULT 42, b Nullable(String) DEFAULT 'x', c Int64 DEFAULT 42)
  ENGINE = MergeTree ORDER BY k
"
${CLICKHOUSE_CLIENT} --input_format_defaults_for_omitted_fields=1 --input_format_null_as_default=1 \
    --input_format_parquet_verify_checksums=1 \
    --query "INSERT INTO t_checksums FORMAT Parquet" < "${DATA_FILE}"
${CLICKHOUSE_CLIENT} -q "SELECT count(), countIf(a IS NULL), countIf(a = 42), sum(ifNull(a, -1)), countIf(b IS NULL), countIf(b = 'x'), sum(c) FROM t_checksums"
${CLICKHOUSE_CLIENT} -q "DROP TABLE t_checksums"

# Check that the constant path is used (per-subgroup for `a`, per-chunk for `b` and `c`), by reading the same file
# with the optimization on.
echo "-- the constant path is used"
${CLICKHOUSE_CLIENT} --query_id="${CLICKHOUSE_TEST_UNIQUE_NAME}_select" -q "
  SELECT countIf(a IS NULL), countIf(b IS NULL), countIf(c IS NULL)
  FROM file('${DATA_FILE}', Parquet, 'k UInt64, a Nullable(Int64), b Nullable(String), c Nullable(Int64)')
  SETTINGS input_format_parquet_verify_checksums = 0, input_format_parquet_use_constant_column_optimization = 1,
           input_format_parquet_use_column_index_for_constant_columns = 1, input_format_parquet_max_block_size = 100
" > /dev/null
${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log"
${CLICKHOUSE_CLIENT} -q "
  SELECT ProfileEvents['ParquetConstantColumnSubchunks'] > 0, ProfileEvents['ParquetConstantColumnChunks'] > 0
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND query_id = '${CLICKHOUSE_TEST_UNIQUE_NAME}_select' AND type = 'QueryFinish' AND current_database = currentDatabase()
"

rm -rf "${WORKING_DIR}"
