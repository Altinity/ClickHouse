#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel, no-parallel-replicas
# Tag no-fasttest: reads a file through the mock S3 server at localhost:11111
# Tag no-parallel: the identity cache and the parquet metadata cache are process-global
# Tag no-parallel-replicas: per-query S3 request counts change when a read is spread across replicas

# A hit of the identity cache needs a HEAD before a Parquet read only if the parquet metadata cache holds the
# footer: then the read may send no GET, and `If-Match` cannot notice a replaced object. Without the footer
# in the cache the read sends a GET with `If-Match`, which checks the object by itself, and the HEAD is a waste.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

# The failpoint is server-global. The trap comes first and disables it before anything else, so that no exit path
# leaves it enabled for the tests that run after this one.
trap '${CLICKHOUSE_CLIENT} -q "SYSTEM DISABLE FAILPOINT object_storage_identity_cache_for_mutable_data" >/dev/null 2>&1' EXIT
# The identity cache is used only for immutable data. The failpoint makes the `s3` table function use it too.
${CLICKHOUSE_CLIENT} -q "SYSTEM ENABLE FAILPOINT object_storage_identity_cache_for_mutable_data"

URL="http://localhost:11111/test/${CLICKHOUSE_TEST_UNIQUE_NAME}.parquet"
READ_SETTINGS="max_threads = 1, use_hive_partitioning = 0, parallel_replicas_for_cluster_engines = 0, enable_filesystem_cache = 0, use_page_cache_for_object_storage = 0, s3_validate_etag_on_read = 1, use_object_storage_list_objects_cache = 0, use_cache_for_count_from_files = 0, schema_inference_use_cache_for_s3 = 0, use_parquet_metadata_cache = 1, use_query_condition_cache = 0, remote_filesystem_read_prefetch = 0"

fail()
{
    echo "FAIL: $*" >&2
    exit 1
}

${CLICKHOUSE_CLIENT} -q "SYSTEM CLEAR OBJECT STORAGE IDENTITY CACHE" || fail "clear identity cache failed"
${CLICKHOUSE_CLIENT} -q "SYSTEM DROP PARQUET METADATA CACHE" || fail "drop parquet metadata cache failed"

${CLICKHOUSE_CLIENT} -q "
    INSERT INTO FUNCTION s3('${URL}', 'test', 'testtest', 'Parquet', 'n UInt64')
    SELECT number FROM numbers(3)
    SETTINGS s3_truncate_on_insert = 1" || fail "insert failed"

# Runs a read with the given query id and prints the number of HEAD requests that it sent.
read_and_count_heads()
{
    local qid="$1"
    local rows
    rows=$(${CLICKHOUSE_CLIENT} --query_id "$qid" -q "
        SELECT sum(n) FROM s3('${URL}', 'test', 'testtest', 'Parquet', 'n UInt64')
        SETTINGS ${READ_SETTINGS}") || fail "read ${qid} failed"
    [[ $rows == "3" ]] || fail "read ${qid} returned '${rows}', expected 3"

    ${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log" || fail "flush logs failed"
    ${CLICKHOUSE_CLIENT} -q "
        SELECT ProfileEvents['S3HeadObject']
        FROM system.query_log
        WHERE event_date >= yesterday()
            AND event_time >= now() - 600
            AND type = 'QueryFinish'
            AND query_id = '${qid}'
            AND current_database = currentDatabase()
        ORDER BY event_time_microseconds DESC
        LIMIT 1
        FORMAT TabSeparated"
}

# The first read does the HEAD that stores the identity and caches the footer.
heads=$(read_and_count_heads "idcache_pq_footer_1_${CLICKHOUSE_DATABASE}") || fail "first read failed"
[[ $heads -ge 1 ]] || fail "first read did not HEAD (S3HeadObject=${heads})"

# The identity is a hit and the footer is cached: the hit is confirmed with a HEAD.
heads=$(read_and_count_heads "idcache_pq_footer_2_${CLICKHOUSE_DATABASE}") || fail "second read failed"
[[ $heads -ge 1 ]] || fail "read with the cached footer did not HEAD (S3HeadObject=${heads})"

# The identity is a hit and the footer is gone: the GET is checked by `If-Match`, so no HEAD is needed.
${CLICKHOUSE_CLIENT} -q "SYSTEM DROP PARQUET METADATA CACHE" || fail "drop parquet metadata cache failed"
heads=$(read_and_count_heads "idcache_pq_footer_3_${CLICKHOUSE_DATABASE}") || fail "third read failed"
[[ $heads == "0" ]] || fail "read without the cached footer sent ${heads} HEAD requests, expected 0"

echo OK
