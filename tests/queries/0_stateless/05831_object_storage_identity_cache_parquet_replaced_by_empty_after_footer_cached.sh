#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel, no-parallel-replicas
# Tag no-fasttest: reads a file through the mock S3 server at localhost:11111
# Tag no-parallel: the identity cache and the parquet metadata cache are process-global
# Tag no-parallel-replicas: per-query S3 request counts change when a read is spread across replicas

# A Parquet read whose footer is in the parquet metadata cache confirms a hit of the identity cache with a HEAD
# before it opens the object. When the object was replaced outside the server by an empty one, the HEAD finds
# that out after the empty-file check, which only looked at the cached size. The file is skipped, as
# `s3_skip_empty_files` does for an empty file, and the query must not fail with `INCORRECT_DATA`.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

URL="http://localhost:11111/test/${CLICKHOUSE_TEST_UNIQUE_NAME}.parquet"
READ_SETTINGS="max_threads = 1, use_hive_partitioning = 0, parallel_replicas_for_cluster_engines = 0, enable_filesystem_cache = 0, use_page_cache_for_object_storage = 0, s3_validate_etag_on_read = 1, use_object_storage_list_objects_cache = 0, use_cache_for_count_from_files = 0, schema_inference_use_cache_for_s3 = 0, use_parquet_metadata_cache = 1, use_query_condition_cache = 0, remote_filesystem_read_prefetch = 0, s3_skip_empty_files = 1, optimize_count_from_files = 1"

cleanup()
{
    curl -fsS -X DELETE "$URL" >/dev/null 2>&1
}
# The failpoint is server-global. The trap comes first and disables it before anything else, so that no exit path
# leaves it enabled for the tests that run after this one.
trap '${CLICKHOUSE_CLIENT} -q "SYSTEM DISABLE FAILPOINT object_storage_identity_cache_for_mutable_data" >/dev/null 2>&1; cleanup' EXIT
# The identity cache is used only for immutable data. The failpoint makes the `s3` table function use it too.
${CLICKHOUSE_CLIENT} -q "SYSTEM ENABLE FAILPOINT object_storage_identity_cache_for_mutable_data"

fail()
{
    echo "FAIL: $*" >&2
    exit 1
}

# $1 query id, $2 what was read. The read must have found the object in the identity cache. Without this check the test
# passes also when the cache is off and the scenario does not run at all.
check_cache_hit()
{
    local hits
    ${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log" || fail "$2: flush logs failed"
    hits=$(${CLICKHOUSE_CLIENT} -q "
        SELECT ProfileEvents['ObjectStorageIdentityCacheHits']
        FROM system.query_log
        WHERE event_date >= yesterday()
            AND event_time >= now() - 600
            AND type IN ('QueryFinish', 'ExceptionBeforeStart', 'ExceptionWhileProcessing')
            AND query_id = '$1'
            AND current_database = currentDatabase()
        ORDER BY event_time_microseconds DESC
        LIMIT 1
        FORMAT TabSeparated") || fail "$2: query_log failed"
    [[ -n $hits ]] || fail "$2: no query_log row"
    [[ $hits -ge 1 ]] || fail "$2: ObjectStorageIdentityCacheHits=${hits}, expected >= 1"
}

${CLICKHOUSE_CLIENT} -q "SYSTEM CLEAR OBJECT STORAGE IDENTITY CACHE" || fail "clear identity cache failed"
${CLICKHOUSE_CLIENT} -q "SYSTEM DROP PARQUET METADATA CACHE" || fail "drop parquet metadata cache failed"

${CLICKHOUSE_CLIENT} -q "
    INSERT INTO FUNCTION s3('${URL}', 'test', 'testtest', 'Parquet', 'n UInt64')
    SELECT number FROM numbers(3)
    SETTINGS s3_truncate_on_insert = 1" || fail "insert failed"

read_query()
{
    echo "SELECT count() FROM s3('${URL}', 'test', 'testtest', 'Parquet', 'n UInt64') SETTINGS ${READ_SETTINGS}"
}

# The first read stores the identity and the footer, the second one is a hit.
for i in 1 2
do
    rows=$(${CLICKHOUSE_CLIENT} --query_id "idcache_footer_read${i}_${CLICKHOUSE_DATABASE}" -q "$(read_query)") || fail "read ${i} failed"
    [[ $rows == "3" ]] || fail "read ${i} returned '${rows}', expected 3"
done

curl -fsS -X PUT "$URL" --data-binary '' >/dev/null || fail "external overwrite with an empty object failed"

rows=$(${CLICKHOUSE_CLIENT} --query_id "idcache_footer_replaced_${CLICKHOUSE_DATABASE}" -q "$(read_query)" 2>&1) || fail "read of the object replaced by an empty one failed: ${rows}"
[[ $rows == "0" ]] || fail "read of the object replaced by an empty one returned '${rows}', expected 0"

check_cache_hit "idcache_footer_read2_${CLICKHOUSE_DATABASE}" "second read"
check_cache_hit "idcache_footer_replaced_${CLICKHOUSE_DATABASE}" "read of the object replaced by an empty one"

echo OK
