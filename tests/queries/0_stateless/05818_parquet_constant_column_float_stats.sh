#!/usr/bin/env bash
# Tags: no-fasttest

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

USER_FILES_PATH=$($CLICKHOUSE_CLIENT_BINARY --query "select _path,_file from file('nonexist.txt', 'CSV', 'val1 char')" 2>&1 | grep Exception | awk '{gsub("/nonexist.txt","",$9); print $9}')
WORKING_DIR="${USER_FILES_PATH}/${CLICKHOUSE_TEST_UNIQUE_NAME}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/float_stats.parquet"

# Floating-point min/max statistics do not prove that a column chunk is single-valued:
#  - NaN is not reflected in the statistics, so a chunk that alternates between 1.0 and NaN has
#    min == max == 1.0;
#  - +0.0 and -0.0 compare equal, so a chunk that alternates between them has min == max.
# The constant-column optimization must not materialize such columns as a single value.
# `c_int` holds 42 in every row and is the control: it is still materialized from its statistics.
${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT
    number AS k,
    if(number % 2 = 0, 1.0, nan)::Float64 AS f_nan,
    if(number % 2 = 0, 1.0, nan)::Float32 AS f32_nan,
    if(number % 2 = 0, 0.0, -0.0)::Float64 AS f_zero,
    42::Int64 AS c_int
  FROM numbers(1000)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 100
"

STRUCTURE="k UInt64, f_nan Float64, f32_nan Float32, f_zero Float64, c_int Int64"

qid_on="${CLICKHOUSE_TEST_UNIQUE_NAME}_on"
qid_off="${CLICKHOUSE_TEST_UNIQUE_NAME}_off"
qid_int="${CLICKHOUSE_TEST_UNIQUE_NAME}_int"

QUERY="
  SELECT countIf(isNaN(f_nan)), countIf(f_nan = 1), countIf(isNaN(f32_nan)), countIf(1 / f_zero < 0), countIf(1 / f_zero > 0), count()
  FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}')
"

echo "-- floats with NaN and signed zeros, optimization on"
${CLICKHOUSE_CLIENT} --query_id="${qid_on}" -q "${QUERY} SETTINGS input_format_parquet_verify_checksums = 0"

echo "-- optimization off (must be identical)"
${CLICKHOUSE_CLIENT} --query_id="${qid_off}" -q "${QUERY} SETTINGS input_format_parquet_use_constant_column_optimization = 0, input_format_parquet_verify_checksums = 0"

echo "-- control: the integer column is materialized from its statistics"
${CLICKHOUSE_CLIENT} --query_id="${qid_int}" -q "
  SELECT sum(c_int), count()
  FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}')
  SETTINGS input_format_parquet_verify_checksums = 0
"

echo "-- float columns are not materialized as constants"
${CLICKHOUSE_CLIENT} -q "
  SYSTEM FLUSH LOGS query_log;
  SELECT ProfileEvents['ParquetConstantColumnChunks'] = 0
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND query_id = '${qid_on}' AND type = 'QueryFinish' AND current_database = currentDatabase();
  SELECT ProfileEvents['ParquetConstantColumnChunks'] > 0
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND query_id = '${qid_int}' AND type = 'QueryFinish' AND current_database = currentDatabase();
"

rm -rf "${WORKING_DIR}"
