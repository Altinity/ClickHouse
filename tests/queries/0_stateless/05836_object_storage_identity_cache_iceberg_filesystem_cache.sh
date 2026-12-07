#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel, no-parallel-replicas
# Tag no-fasttest: reads Iceberg files through the mock S3 server
# Tag no-parallel: the identity cache is process-global and the test uses a named filesystem cache
# Tag no-parallel-replicas: per-query S3 request counts change when a read is spread across replicas

# A data file of an Iceberg table is never overwritten in place, so the ETag in the identity cache is a valid key of
# the filesystem cache. A read that finds both must not send a HEAD to confirm the ETag, as it does for a file that
# an external writer can replace.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

TABLE="t_${CLICKHOUSE_DATABASE}_${RANDOM}"
TABLE_PATH="05836_iceberg_filesystem_cache/${CLICKHOUSE_TEST_UNIQUE_NAME}"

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
${CLICKHOUSE_CLIENT} -q "SYSTEM CLEAR FILESYSTEM CACHE 'cache_for_readbigat'" || fail "clear filesystem cache failed"

# The parquet metadata cache is off, so that only the filesystem cache could ask for a HEAD.
READ_SETTINGS="max_threads = 1, use_query_condition_cache = 0, use_cache_for_count_from_files = 0, enable_filesystem_cache = 1, filesystem_cache_name = 'cache_for_readbigat', read_from_filesystem_cache_if_exists_otherwise_bypass_cache = 0, use_page_cache_for_object_storage = 0, use_parquet_metadata_cache = 0, remote_filesystem_read_prefetch = 0, s3_validate_etag_on_read = 1"

# A counter of the query with the given id.
counter_of()
{
    local qid=$1
    local event=$2
    ${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log" || fail "flush logs failed"
    ${CLICKHOUSE_CLIENT} -q "
        SELECT ProfileEvents['${event}']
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

# The first read stores the identity and fills the filesystem cache, the following ones use both.
for i in 1 2 3
do
    rows=$(${CLICKHOUSE_CLIENT} --query_id "idcache_iceberg_fscache_${i}_${CLICKHOUSE_DATABASE}" \
        -q "SELECT sum(c0) FROM ${TABLE} SETTINGS ${READ_SETTINGS}" 2>&1) \
        || fail "read ${i} failed: ${rows}"
    [[ $rows == "6" ]] || fail "read ${i} returned '${rows}', expected 6"
done

for i in 2 3
do
    qid="idcache_iceberg_fscache_${i}_${CLICKHOUSE_DATABASE}"
    hits=$(counter_of "$qid" ObjectStorageIdentityCacheHits) || fail "query_log failed"
    [[ $hits -ge 1 ]] || fail "read ${i} had ObjectStorageIdentityCacheHits=${hits}, expected >= 1"
    cache_bytes=$(counter_of "$qid" CachedReadBufferReadFromCacheBytes) || fail "query_log failed"
    [[ $cache_bytes -ge 1 ]] || fail "read ${i} had CachedReadBufferReadFromCacheBytes=${cache_bytes}, expected >= 1"
    heads=$(counter_of "$qid" S3HeadObject) || fail "query_log failed"
    [[ $heads == "0" ]] || fail "read ${i} sent ${heads} HEAD requests for the data file of an Iceberg table, expected 0"
done

echo OK
