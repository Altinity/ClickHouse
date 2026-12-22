#!/usr/bin/env bash
# Tags: no-fasttest

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

USER_FILES_PATH=$($CLICKHOUSE_CLIENT_BINARY --query "select _path,_file from file('nonexist.txt', 'CSV', 'val1 char')" 2>&1 | grep Exception | awk '{gsub("/nonexist.txt","",$9); print $9}')
WORKING_DIR="${USER_FILES_PATH}/${CLICKHOUSE_TEST_UNIQUE_NAME}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/validation.parquet"

${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT number AS k FROM numbers(1000)
  SETTINGS engine_file_truncate_on_insert = 1
"

run()
{
    ${CLICKHOUSE_CLIENT} -q "
      SELECT sum(k), count()
      FROM file('${DATA_FILE}', Parquet, 'k UInt64')
      SETTINGS input_format_parquet_use_native_reader_v3 = 1, input_format_parquet_prefetch_bandwidth_hide_seconds = $1
    " 2>&1 | grep -o -m1 "input_format_parquet_prefetch_bandwidth_hide_seconds must be non-negative\|[0-9]*	[0-9]*"
}

echo "-- valid values"
run 0
run 0.5

echo "-- negative value is rejected"
run -1

rm -rf "${WORKING_DIR}"
