#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel, no-parallel-replicas
# Tag no-fasttest: reads a file through the mock S3 server at localhost:11111
# Tag no-parallel: the identity cache is process-global
# Tag no-parallel-replicas: per-query cache counters change when a read is spread across replicas

# A read with `s3_ignore_file_doesnt_exist = 1` asks the store for the object without the identity cache. What it
# observes is as fresh as a miss, so it must replace the identity cached for an object that was overwritten outside
# the server. The next plain read then takes the new identity from the cache: it needs no HEAD and does not fail on
# the previous ETag.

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

read_query()
{
    echo "SELECT count() FROM s3('${URL}', 'test', 'testtest', 'TSV', 'n UInt64') SETTINGS ${READ_SETTINGS}$1"
}

${CLICKHOUSE_CLIENT} -q "SYSTEM CLEAR OBJECT STORAGE IDENTITY CACHE" || fail "clear identity cache failed"

curl -fsS -X PUT "$URL" --data-binary $'1\n2\n3\n' >/dev/null || fail "put failed"

# The first read stores the identity, the second one is a hit.
for i in 1 2
do
    rows=$(${CLICKHOUSE_CLIENT} -q "$(read_query '')") || fail "read ${i} failed"
    [[ $rows == "3" ]] || fail "read ${i} returned '${rows}', expected 3"
done

curl -fsS -X PUT "$URL" --data-binary $'1\n2\n3\n4\n5\n' >/dev/null || fail "external overwrite failed"

# The read that does not use the cache sees the new object and must store its identity.
rows=$(${CLICKHOUSE_CLIENT} -q "$(read_query ', s3_ignore_file_doesnt_exist = 1')") || fail "uncached read failed"
[[ $rows == "5" ]] || fail "uncached read returned '${rows}', expected 5"

QID="idcache_updated_by_uncached_${CLICKHOUSE_DATABASE}"
rows=$(${CLICKHOUSE_CLIENT} --query_id "$QID" -q "$(read_query '')") || fail "read after the uncached read failed"
[[ $rows == "5" ]] || fail "read after the uncached read returned '${rows}', expected 5"

${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log" || fail "flush logs failed"
row=$(${CLICKHOUSE_CLIENT} -q "
    SELECT ProfileEvents['S3HeadObject'], ProfileEvents['ObjectStorageIdentityCacheHits']
    FROM system.query_log
    WHERE event_date >= yesterday()
        AND event_time >= now() - 600
        AND type = 'QueryFinish'
        AND query_id = '${QID}'
        AND current_database = currentDatabase()
    ORDER BY event_time_microseconds DESC
    LIMIT 1
    FORMAT TabSeparated") || fail "query_log failed"
[[ $row == $'0\t1' ]] || fail "read after the uncached read had (S3HeadObject, hits) = '${row}', expected '0	1'"

echo OK
