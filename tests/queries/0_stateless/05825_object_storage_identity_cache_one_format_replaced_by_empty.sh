#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel, no-parallel-replicas
# Tag no-fasttest: reads a file through the mock S3 server at localhost:11111
# Tag no-parallel: the identity cache is process-global
# Tag no-parallel-replicas: per-query cache counters change when a read is spread across replicas

# The `One` format returns a row per object without reading it, so no GET follows and `If-Match` cannot
# reject an identity cached for a replaced object. An object that was replaced outside the server by an empty
# one must be skipped as empty (`s3_skip_empty_files` is on by default), not counted from the cached identity.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

URL="http://localhost:11111/test/${CLICKHOUSE_TEST_UNIQUE_NAME}.tsv"
READ_SETTINGS="max_threads = 1, use_hive_partitioning = 0, parallel_replicas_for_cluster_engines = 0, enable_filesystem_cache = 0, use_page_cache_for_object_storage = 0, s3_validate_etag_on_read = 1, use_object_storage_list_objects_cache = 0, use_cache_for_count_from_files = 0, schema_inference_use_cache_for_s3 = 0, remote_filesystem_read_prefetch = 0, use_query_condition_cache = 0"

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

curl -fsS -X PUT "$URL" --data-binary $'1\n2\n3\n' >/dev/null || fail "put failed"

read_query()
{
    echo "SELECT count() FROM s3('${URL}', 'test', 'testtest', 'One') SETTINGS ${READ_SETTINGS}"
}

# The first read stores the identity, the second one is a hit.
for i in 1 2
do
    rows=$(${CLICKHOUSE_CLIENT} --query_id "idcache_one_empty_read${i}_${CLICKHOUSE_DATABASE}" -q "$(read_query)") || fail "read ${i} failed"
    [[ $rows == "1" ]] || fail "read ${i} returned '${rows}', expected 1"
done

curl -fsS -X PUT "$URL" --data-binary '' >/dev/null || fail "external overwrite by an empty object failed"

rows=$(${CLICKHOUSE_CLIENT} --query_id "idcache_one_empty_replaced_${CLICKHOUSE_DATABASE}" -q "$(read_query)") || fail "read after the overwrite failed"
[[ $rows == "0" ]] || fail "read after the overwrite returned '${rows}', expected 0 (the empty object is skipped)"

check_cache_hit "idcache_one_empty_read2_${CLICKHOUSE_DATABASE}" "second read"
check_cache_hit "idcache_one_empty_replaced_${CLICKHOUSE_DATABASE}" "read after the overwrite"

echo OK
