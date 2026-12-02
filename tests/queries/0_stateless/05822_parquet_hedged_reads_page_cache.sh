#!/usr/bin/env bash
# Tags: no-fasttest
# Tag no-fasttest: needs MinIO

# Regression test: Parquet v3 hedged reads must skip readers backed by the userspace page cache
# (`supportsReadAtRetainCells()`), both on direct `CachedInMemoryReadBufferFromFile` reads and when
# wrapped in `AsynchronousBoundedReadBuffer` (small objects with `remote_filesystem_read_prefetch = 1`).
# Previously `canHedge` checked `task->cached_region.has_value()` while the IO thread was still
# running and writing `cached_region`, causing both a data race on `cached_region` and spurious
# hedged reads on page-cache reads.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

URL="http://localhost:11111/test/${CLICKHOUSE_TEST_UNIQUE_NAME}"
CONFIG_FILE="${CLICKHOUSE_TMP}/${CLICKHOUSE_TEST_UNIQUE_NAME}_page_cache.yaml"
cat > "${CONFIG_FILE}" <<'EOF'
page_cache_max_size: 134217728
EOF

function cleanup()
{
    rm -f "${CONFIG_FILE}"
}
trap cleanup EXIT

# 1) Larger multi-row-group file (above 2 * max_download_buffer_size when lowered, or direct read):
#    exercises CachedInMemoryReadBufferFromFile directly.
${CLICKHOUSE_CLIENT} -q "
    INSERT INTO FUNCTION s3('${URL}/large.parquet', 'test', 'testtest', 'Parquet')
    SELECT
        number AS k,
        number % 1000 AS a,
        cityHash64(number) AS b,
        toString(number) AS s1,
        toString(number * 7) AS s2
    FROM numbers(40000)
    SETTINGS s3_truncate_on_insert = 1,
             output_format_parquet_row_group_size = 10000,
             output_format_parquet_compression_method = 'none'
"

# 2) Small file (< 2 * max_download_buffer_size): exercises AsynchronousBoundedReadBuffer wrapping
#    CachedInMemoryReadBufferFromFile when `remote_filesystem_read_prefetch = 1`.
${CLICKHOUSE_CLIENT} -q "
    INSERT INTO FUNCTION s3('${URL}/small.parquet', 'test', 'testtest', 'Parquet')
    SELECT
        number AS k,
        toString(number * 13) AS s
    FROM numbers(2000)
    SETTINGS s3_truncate_on_insert = 1,
             output_format_parquet_row_group_size = 500,
             output_format_parquet_compression_method = 'none'
"

echo "-- direct page-cache read (cold then warm): zero hedged reads"
${CLICKHOUSE_LOCAL} --config-file "${CONFIG_FILE}" --multiquery "
SELECT sum(k), sum(a), sum(b), sum(length(s1)), sum(length(s2))
FROM s3('${URL}/large.parquet', 'test', 'testtest', 'Parquet', 'k UInt64, a UInt32, b UInt64, s1 String, s2 String')
SETTINGS use_page_cache_for_object_storage = 1,
         remote_filesystem_read_method = 'read',
         remote_filesystem_read_prefetch = 0,
         max_download_threads = 4,
         input_format_parquet_enable_row_group_prefetch = 1,
         input_format_parquet_hedged_read_threshold_ms = 1;

SELECT sum(k), sum(a), sum(b), sum(length(s1)), sum(length(s2))
FROM s3('${URL}/large.parquet', 'test', 'testtest', 'Parquet', 'k UInt64, a UInt32, b UInt64, s1 String, s2 String')
SETTINGS use_page_cache_for_object_storage = 1,
         remote_filesystem_read_method = 'read',
         remote_filesystem_read_prefetch = 0,
         max_download_threads = 4,
         input_format_parquet_enable_row_group_prefetch = 1,
         input_format_parquet_hedged_read_threshold_ms = 1;

SELECT
    (SELECT sum(value) FROM system.events WHERE event = 'PageCacheReadBytes') > 0 AS page_cache_used,
    (SELECT sum(value) FROM system.events WHERE event = 'ParquetPrefetcherHedgedReads') AS hedged_reads;
"

echo "-- async-prefetch wrapper over page cache (cold then warm): zero hedged reads"
${CLICKHOUSE_LOCAL} --config-file "${CONFIG_FILE}" --multiquery "
SELECT sum(k), sum(length(s))
FROM s3('${URL}/small.parquet', 'test', 'testtest', 'Parquet', 'k UInt64, s String')
SETTINGS use_page_cache_for_object_storage = 1,
         remote_filesystem_read_method = 'threadpool',
         remote_filesystem_read_prefetch = 1,
         max_download_threads = 4,
         input_format_parquet_enable_row_group_prefetch = 1,
         input_format_parquet_hedged_read_threshold_ms = 1;

SELECT sum(k), sum(length(s))
FROM s3('${URL}/small.parquet', 'test', 'testtest', 'Parquet', 'k UInt64, s String')
SETTINGS use_page_cache_for_object_storage = 1,
         remote_filesystem_read_method = 'threadpool',
         remote_filesystem_read_prefetch = 1,
         max_download_threads = 4,
         input_format_parquet_enable_row_group_prefetch = 1,
         input_format_parquet_hedged_read_threshold_ms = 1;

SELECT
    (SELECT sum(value) FROM system.events WHERE event = 'PageCacheReadBytes') > 0 AS page_cache_used,
    (SELECT sum(value) FROM system.events WHERE event = 'ParquetPrefetcherHedgedReads') AS hedged_reads;
"
