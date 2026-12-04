#!/usr/bin/env bash
# Tags: no-fasttest

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

USER_FILES_PATH=$($CLICKHOUSE_CLIENT_BINARY --query "select _path,_file from file('nonexist.txt', 'CSV', 'val1 char')" 2>&1 | grep Exception | awk '{gsub("/nonexist.txt","",$9); print $9}')
WORKING_DIR="${USER_FILES_PATH}/${CLICKHOUSE_TEST_UNIQUE_NAME}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/checksums.parquet"

# `c_int` holds 42 in every row, so its column chunks are constant according to their statistics.
# Constant chunks are materialized without reading their data pages, which would skip page checksum
# verification, so the optimization must not apply while input_format_parquet_verify_checksums is on.
${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT number AS k, 42::Int64 AS c_int
  FROM numbers(1000)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 100
"

STRUCTURE="k UInt64, c_int Int64"

qid_default="${CLICKHOUSE_TEST_UNIQUE_NAME}_default"
qid_no_verify="${CLICKHOUSE_TEST_UNIQUE_NAME}_no_verify"

echo "-- default settings: checksums are verified, so the optimization does not apply"
${CLICKHOUSE_CLIENT} --query_id="${qid_default}" -q "
  SELECT sum(c_int), count()
  FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}')
  SETTINGS input_format_parquet_use_constant_column_optimization = 1
"

echo "-- verification disabled: the optimization applies"
${CLICKHOUSE_CLIENT} --query_id="${qid_no_verify}" -q "
  SELECT sum(c_int), count()
  FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}')
  SETTINGS input_format_parquet_use_constant_column_optimization = 1, input_format_parquet_verify_checksums = 0
"

echo "-- profile events"
${CLICKHOUSE_CLIENT} -q "
  SYSTEM FLUSH LOGS query_log;
  SELECT ProfileEvents['ParquetConstantColumnChunks'] = 0
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND query_id = '${qid_default}' AND type = 'QueryFinish' AND current_database = currentDatabase();
  SELECT ProfileEvents['ParquetConstantColumnChunks'] > 0
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND query_id = '${qid_no_verify}' AND type = 'QueryFinish' AND current_database = currentDatabase();
"

rm -rf "${WORKING_DIR}"
