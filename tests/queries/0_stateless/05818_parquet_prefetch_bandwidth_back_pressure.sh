#!/usr/bin/env bash
# Tags: no-fasttest
# Tag no-fasttest: depends on S3

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

# The reads go through the distributed cache by default where it is enabled, but the test checks the reads of this server.
CLICKHOUSE_CLIENT="${CLICKHOUSE_CLIENT} --table_engine_read_through_distributed_cache 0"

# The back-pressure holds back reading row groups ahead of decoding, which is only done for files in object
# storage or at a URL.
DATA_FILE="s3(s3_conn, filename = '${CLICKHOUSE_TEST_UNIQUE_NAME}.parquet', format = 'Parquet', structure = 'k UInt64, s String')"

# 500000 rows, 5000 rows per row group => 100 row groups of about 140 KB, so that many row groups are waiting
# to be read ahead while one is decoded. Column chunks with an offset index are not read ahead.
${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION ${DATA_FILE}
  SELECT number AS k, toString(cityHash64(number)) AS s
  FROM numbers(500000)
  SETTINGS s3_truncate_on_insert = 1, output_format_parquet_row_group_size = 5000,
           output_format_parquet_row_group_size_bytes = 536870912, output_format_parquet_compression_method = 'none',
           output_format_parquet_write_page_index = 0, output_format_parquet_write_bloom_filter = 0
"

# One reader that decodes one row group at a time and may read a few ahead. The sleep slows the consumer
# down, so that the reader schedules more reads after the read throughput estimate has become available.
COMMON="max_threads = 1, max_parsing_threads = 4, max_download_threads = 4, remote_read_min_bytes_for_seek = 131072,
        input_format_parquet_use_native_reader_v3 = 1, input_format_parquet_enable_row_group_prefetch = 1,
        input_format_parquet_memory_low_watermark = 0, input_format_parquet_memory_high_watermark = 4294967296,
        enable_parallel_replicas = 0, use_page_cache_for_object_storage = 0, use_columns_cache = 0"

run()
{
    ${CLICKHOUSE_CLIENT} --query_id="${CLICKHOUSE_TEST_UNIQUE_NAME}_$1" -q "
      SELECT sum(k), sum(cityHash64(s)), count()
      FROM ${DATA_FILE}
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
  SELECT ProfileEvents['ParquetColumnDataReadAheadRowGroups'] > 0, ProfileEvents['ParquetPrefetchBackPressureStalls'] = 0
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND query_id = '${CLICKHOUSE_TEST_UNIQUE_NAME}_off' AND type = 'QueryFinish' AND current_database = currentDatabase();
  SELECT ProfileEvents['ParquetPrefetchBackPressureStalls'] > 0
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND query_id = '${CLICKHOUSE_TEST_UNIQUE_NAME}_tiny' AND type = 'QueryFinish' AND current_database = currentDatabase();
  SELECT 'less read-ahead', count() = 2 AND
         sumIf(ProfileEvents['ParquetColumnDataReadAheadRowGroups'], endsWith(query_id, '_tiny')) * 2
         < sumIf(ProfileEvents['ParquetColumnDataReadAheadRowGroups'], endsWith(query_id, '_off'))
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND query_id IN ('${CLICKHOUSE_TEST_UNIQUE_NAME}_off', '${CLICKHOUSE_TEST_UNIQUE_NAME}_tiny')
    AND type = 'QueryFinish' AND current_database = currentDatabase();
"
