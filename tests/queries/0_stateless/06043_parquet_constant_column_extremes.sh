#!/usr/bin/env bash
# Tags: no-fasttest

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

WORKING_DIR="${CLICKHOUSE_USER_FILES_UNIQUE}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/extremes.parquet"

# Two row groups of 2 rows each: `c` is constant 7 in the first row group and constant 42 in the second.
${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT if(number < 2, 7, 42)::Int64 AS c
  FROM numbers(4)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 2
"

echo "-- extremes with constant-column optimization on"
${CLICKHOUSE_CLIENT} --extremes=1 -q "
  SELECT c FROM file('${DATA_FILE}', Parquet, 'c Int64')
  ORDER BY c
  SETTINGS input_format_parquet_verify_checksums = 0, input_format_parquet_use_constant_column_optimization = 1, max_threads = 1
"

echo "-- extremes with constant-column optimization off"
${CLICKHOUSE_CLIENT} --extremes=1 -q "
  SELECT c FROM file('${DATA_FILE}', Parquet, 'c Int64')
  ORDER BY c
  SETTINGS input_format_parquet_verify_checksums = 0, input_format_parquet_use_constant_column_optimization = 0, max_threads = 1
"

rm -rf "${WORKING_DIR}"
