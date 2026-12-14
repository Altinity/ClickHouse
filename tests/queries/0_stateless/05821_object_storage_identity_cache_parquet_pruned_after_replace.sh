#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel, no-parallel-replicas
# Tag no-fasttest: reads a file through the mock S3 server at localhost:11111
# Tag no-parallel: the identity cache and the parquet metadata cache are process-global
# Tag no-parallel-replicas: per-query S3 request counts change when a read is spread across replicas

# A Parquet read that finds its footer in the parquet metadata cache and prunes every row group by the
# footer statistics never sends a GET, so `If-Match` cannot notice that the object was replaced. The cache
# key includes the object ETag, and an identity-cache hit must not supply that ETag until a HEAD confirms
# it. Otherwise the query keeps the replaced object's statistics and returns no rows.
# The prefetch of a small file sends its GET even when the read does not need it, and swallows the failure.
# The read settings turn it off, so that the test does not depend on it.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

# The failpoint is server-global. The trap comes first and disables it before anything else, so that no exit path
# leaves it enabled for the tests that run after this one.
trap '${CLICKHOUSE_CLIENT} -q "SYSTEM DISABLE FAILPOINT object_storage_identity_cache_for_mutable_data" >/dev/null 2>&1' EXIT
# The identity cache is used only for immutable data. The failpoint makes the `s3` table function use it too.
${CLICKHOUSE_CLIENT} -q "SYSTEM ENABLE FAILPOINT object_storage_identity_cache_for_mutable_data"

URL="http://localhost:11111/test/${CLICKHOUSE_TEST_UNIQUE_NAME}.parquet"
READ_SETTINGS="max_threads = 1, use_hive_partitioning = 0, parallel_replicas_for_cluster_engines = 0, enable_filesystem_cache = 0, use_page_cache_for_object_storage = 0, s3_validate_etag_on_read = 1, use_object_storage_list_objects_cache = 0, use_cache_for_count_from_files = 0, schema_inference_use_cache_for_s3 = 0, use_parquet_metadata_cache = 1, use_query_condition_cache = 0, input_format_parquet_filter_push_down = 1, remote_filesystem_read_prefetch = 0"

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
    SELECT toUInt64(1)
    SETTINGS s3_truncate_on_insert = 1" || fail "insert failed"

rows1=$(${CLICKHOUSE_CLIENT} -q "
    SELECT count() FROM
    (
        SELECT n FROM s3('${URL}', 'test', 'testtest', 'Parquet', 'n UInt64') WHERE n > 1000
        SETTINGS ${READ_SETTINGS}
    )") || fail "first read failed"
[[ $rows1 == "0" ]] || fail "first read returned '${rows1}' rows, expected 0"

payload="${CLICKHOUSE_TMP}/${CLICKHOUSE_TEST_UNIQUE_NAME}.parquet"
${CLICKHOUSE_CLIENT} -q "SELECT toUInt64(5000 + number) AS n FROM numbers(3) FORMAT Parquet" > "$payload" || fail "local parquet failed"
curl -fsS -X PUT "$URL" --upload-file "$payload" >/dev/null || fail "external put failed"

replaced_qid="idcache_parquet_pruned_${CLICKHOUSE_DATABASE}"
rows2=$(${CLICKHOUSE_CLIENT} --query_id "$replaced_qid" -q "
    SELECT count() FROM
    (
        SELECT n FROM s3('${URL}', 'test', 'testtest', 'Parquet', 'n UInt64') WHERE n > 1000
        SETTINGS ${READ_SETTINGS}
    )") || fail "replaced read failed"
[[ $rows2 == "3" ]] || fail "replaced read returned '${rows2}' rows, expected 3"

${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log" || fail "flush logs failed"
heads=$(${CLICKHOUSE_CLIENT} -q "
    SELECT ProfileEvents['S3HeadObject']
    FROM system.query_log
    WHERE event_date >= yesterday()
        AND event_time >= now() - 600
        AND type = 'QueryFinish'
        AND query_id = '${replaced_qid}'
        AND current_database = currentDatabase()
    ORDER BY event_time_microseconds DESC
    LIMIT 1
    FORMAT TabSeparated") || fail "query_log failed"
[[ $heads -ge 1 ]] || fail "replaced read did not HEAD (S3HeadObject=${heads})"
check_cache_hit "$replaced_qid" "replaced read"

echo OK
