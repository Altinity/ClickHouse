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

# A plain scan: no page index and no filters, so every row group is ready to be read ahead right away, in the
# very first scheduling pass, when no read has completed yet and the read throughput is unknown.
# 500000 rows, 5000 rows per row group => 100 row groups, about 14 MB of uncompressed pages.
${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION ${DATA_FILE}
  SELECT number AS k, toString(cityHash64(number)) AS s
  FROM numbers(500000)
  SETTINGS s3_truncate_on_insert = 1, output_format_parquet_row_group_size = 5000,
           output_format_parquet_row_group_size_bytes = 536870912, output_format_parquet_compression_method = 'none',
           output_format_parquet_write_page_index = 0, output_format_parquet_write_bloom_filter = 0
"

# The read-ahead depth (max_download_threads) and the memory budget alone would let the first pass start
# reading 64 row groups, about 9 MB.
COMMON="max_threads = 1, max_parsing_threads = 4, max_download_threads = 64, remote_read_min_bytes_for_seek = 131072,
        input_format_parquet_use_native_reader_v3 = 1, input_format_parquet_enable_row_group_prefetch = 1,
        input_format_parquet_memory_low_watermark = 0, input_format_parquet_memory_high_watermark = 4294967296,
        enable_parallel_replicas = 0, use_page_cache_for_object_storage = 0, use_columns_cache = 0"

run()
{
    ${CLICKHOUSE_CLIENT} --query_id="${CLICKHOUSE_TEST_UNIQUE_NAME}_$1" -q "
      SELECT sum(k), sum(cityHash64(s)), count()
      FROM ${DATA_FILE}
      SETTINGS ${COMMON}, input_format_parquet_prefetch_bandwidth_hide_seconds = $2
    "
}

echo "-- back-pressure disabled"
run off 0
# One hour of throughput is never exceeded by this file once the throughput is known, so only the
# bounded read-ahead before the throughput is known can hold row groups back here.
echo "-- long target: same result"
run long 3600

echo "-- the initial prefetch burst is bounded while the throughput is unknown"
${CLICKHOUSE_CLIENT} -q "
  SYSTEM FLUSH LOGS query_log;
  SELECT ProfileEvents['ParquetColumnDataReadAheadRowGroups'] > 0, ProfileEvents['ParquetPrefetchBackPressureStalls'] = 0
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND query_id = '${CLICKHOUSE_TEST_UNIQUE_NAME}_off' AND type = 'QueryFinish' AND current_database = currentDatabase();
  SELECT ProfileEvents['ParquetPrefetchBackPressureStalls'] > 0
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND query_id = '${CLICKHOUSE_TEST_UNIQUE_NAME}_long' AND type = 'QueryFinish' AND current_database = currentDatabase();
"
