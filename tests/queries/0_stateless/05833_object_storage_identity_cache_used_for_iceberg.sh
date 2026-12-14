#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel, no-parallel-replicas
# Tag no-fasttest: reads Iceberg files through the mock S3 server
# Tag no-parallel: the identity cache is process-global
# Tag no-parallel-replicas: per-query cache counters change when a read is spread across replicas

# The data files of an Iceberg table are never overwritten in place, so its reads use the identity cache without
# any setting: the second read of the table takes the identity of its data file from the cache.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

TABLE="t_${CLICKHOUSE_DATABASE}_${RANDOM}"
TABLE_PATH="05833_iceberg_identity_cache/${CLICKHOUSE_TEST_UNIQUE_NAME}"

fail()
{
    echo "FAIL: $*" >&2
    exit 1
}

cleanup()
{
    ${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS ${TABLE}" >/dev/null 2>&1
}
trap cleanup EXIT

${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS ${TABLE}" || fail "drop failed"
${CLICKHOUSE_CLIENT} -q "CREATE TABLE ${TABLE} (c0 Int32) ENGINE = IcebergS3(s3_conn, filename = '${TABLE_PATH}')" || fail "create failed"
${CLICKHOUSE_CLIENT} --allow_insert_into_iceberg=1 -q "INSERT INTO ${TABLE} VALUES (1), (2), (3)" || fail "insert failed"
${CLICKHOUSE_CLIENT} -q "SYSTEM CLEAR OBJECT STORAGE IDENTITY CACHE" || fail "clear identity cache failed"

# Cache hits of the second read.
hits_of()
{
    local qid=$1
    ${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log" || fail "flush logs failed"
    ${CLICKHOUSE_CLIENT} -q "
        SELECT ProfileEvents['ObjectStorageIdentityCacheHits']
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

for i in 1 2
do
    rows=$(${CLICKHOUSE_CLIENT} --query_id "idcache_iceberg_${i}_${CLICKHOUSE_DATABASE}" \
        -q "SELECT sum(c0) FROM ${TABLE} SETTINGS max_threads = 1, use_query_condition_cache = 0, use_cache_for_count_from_files = 0, enable_filesystem_cache = 0, use_page_cache_for_object_storage = 0, remote_filesystem_read_prefetch = 0, s3_validate_etag_on_read = 1, schema_inference_use_cache_for_s3 = 0" 2>&1) \
        || fail "read ${i} failed: ${rows}"
    [[ $rows == "6" ]] || fail "read ${i} returned '${rows}', expected 6"
done

hits=$(hits_of "idcache_iceberg_2_${CLICKHOUSE_DATABASE}") || fail "query_log failed"
[[ $hits -ge 1 ]] || fail "second read of the Iceberg table had ObjectStorageIdentityCacheHits=${hits}, expected >= 1"

echo OK
