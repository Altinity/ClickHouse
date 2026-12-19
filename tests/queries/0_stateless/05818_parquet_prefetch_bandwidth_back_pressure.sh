#!/usr/bin/env bash
# Tags: no-fasttest

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

USER_FILES_PATH=$($CLICKHOUSE_CLIENT_BINARY --query "select _path,_file from file('nonexist.txt', 'CSV', 'val1 char')" 2>&1 | grep Exception | awk '{gsub("/nonexist.txt","",$9); print $9}')
WORKING_DIR="${USER_FILES_PATH}/${CLICKHOUSE_TEST_UNIQUE_NAME}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/back_pressure.parquet"

# 500000 rows, 5000 rows per row group => 100 row groups, so that many row groups are waiting to be
# prefetched while a few are decoded.
${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT number AS k, toString(cityHash64(number)) AS s
  FROM numbers(500000)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 5000,
           output_format_parquet_compression_method = 'none'
"

STRUCTURE="k UInt64, s String"
# A small memory budget keeps most row groups unscheduled at first. The sleep slows the consumer down, so
# that the scheduler runs again after the read throughput estimate has become available.
COMMON="input_format_parquet_use_native_reader_v3 = 1, max_threads = 4, input_format_parquet_memory_high_watermark = 4194304"

run()
{
    ${CLICKHOUSE_CLIENT} --query_id="${CLICKHOUSE_TEST_UNIQUE_NAME}_$1" -q "
      SELECT sum(k), sum(cityHash64(s)), count()
      FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}')
      WHERE sleepEachRow(0.000003) = 0
      SETTINGS ${COMMON}, input_format_parquet_prefetch_bandwidth_hide_seconds = $2
    "
}

echo "-- back-pressure disabled (default)"
run off 0
echo "-- back-pressure with a tiny target: same result, no hang"
run tiny 0.000001

echo "-- back-pressure engages only when enabled"
${CLICKHOUSE_CLIENT} -q "
  SYSTEM FLUSH LOGS query_log;
  SELECT ProfileEvents['ParquetPrefetchBackPressureStalls'] = 0
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND query_id = '${CLICKHOUSE_TEST_UNIQUE_NAME}_off' AND type = 'QueryFinish' AND current_database = currentDatabase();
  SELECT ProfileEvents['ParquetPrefetchBackPressureStalls'] > 0
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND query_id = '${CLICKHOUSE_TEST_UNIQUE_NAME}_tiny' AND type = 'QueryFinish' AND current_database = currentDatabase();
"

rm -rf "${WORKING_DIR}"
