#!/usr/bin/env bash
# Tags: no-fasttest

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

USER_FILES_PATH=$($CLICKHOUSE_CLIENT_BINARY --query "select _path,_file from file('nonexist.txt', 'CSV', 'val1 char')" 2>&1 | grep Exception | awk '{gsub("/nonexist.txt","",$9); print $9}')
WORKING_DIR="${USER_FILES_PATH}/${CLICKHOUSE_TEST_UNIQUE_NAME}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/bootstrap.parquet"

# A plain scan: no page index, so every row group is ready for the compressed prefetch stage right away,
# in the very first scheduling pass, when no read has completed yet and the read throughput is unknown.
# 500000 rows, 5000 rows per row group => 100 row groups, about 14 MB of uncompressed pages.
${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT number AS k, toString(cityHash64(number)) AS s
  FROM numbers(500000)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 5000,
           output_format_parquet_compression_method = 'none', output_format_parquet_write_page_index = 0
"

STRUCTURE="k UInt64, s String"
# The default memory budget (4 GiB): the memory limit alone would admit every row group at once.
COMMON="input_format_parquet_use_native_reader_v3 = 1, max_threads = 4, input_format_parquet_memory_high_watermark = 4294967296"

run()
{
    ${CLICKHOUSE_CLIENT} --query_id="${CLICKHOUSE_TEST_UNIQUE_NAME}_$1" -q "
      SELECT sum(k), sum(cityHash64(s)), count()
      FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}')
      SETTINGS ${COMMON}, input_format_parquet_prefetch_bandwidth_hide_seconds = $2
    "
}

echo "-- back-pressure disabled"
run off 0
# One hour of throughput is never exceeded by this file once the throughput is known, so only the
# bounded prefetch before the throughput is known can hold row groups back here.
echo "-- long target: same result"
run long 3600

echo "-- the initial prefetch burst is bounded while the throughput is unknown"
${CLICKHOUSE_CLIENT} -q "
  SYSTEM FLUSH LOGS query_log;
  SELECT ProfileEvents['ParquetPrefetchBackPressureStalls'] = 0
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND query_id = '${CLICKHOUSE_TEST_UNIQUE_NAME}_off' AND type = 'QueryFinish' AND current_database = currentDatabase();
  SELECT ProfileEvents['ParquetPrefetchBackPressureStalls'] > 0
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND query_id = '${CLICKHOUSE_TEST_UNIQUE_NAME}_long' AND type = 'QueryFinish' AND current_database = currentDatabase();
"

rm -rf "${WORKING_DIR}"
