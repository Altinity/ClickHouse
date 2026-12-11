#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel, no-parallel-replicas
# Tag no-fasttest: reads Iceberg files through the mock S3 server
# Tag no-parallel: the identity cache and the parquet metadata cache are process-global
# Tag no-parallel-replicas: per-query S3 request counts change when a read is spread across replicas

# The `iceberg` table function (and the `Iceberg` engine and `icebergCluster`) wraps the configuration of the
# storage type. The wrapper has to say the same as the wrapped configuration about the data files: they are never
# overwritten in place. When it did not, a read took the identity of a data file from the cache, and then sent a HEAD
# for every file whose footer was in the parquet metadata cache, as if the file could have been replaced.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

TABLE="t_${CLICKHOUSE_DATABASE}_${RANDOM}"
TABLE_PATH="05834_iceberg_table_function_identity_cache/${CLICKHOUSE_TEST_UNIQUE_NAME}"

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
${CLICKHOUSE_CLIENT} -q "SYSTEM DROP PARQUET METADATA CACHE" || fail "drop parquet metadata cache failed"

READ_SETTINGS="max_threads = 1, use_query_condition_cache = 0, use_cache_for_count_from_files = 0, enable_filesystem_cache = 0, use_page_cache_for_object_storage = 0, use_parquet_metadata_cache = 1, remote_filesystem_read_prefetch = 0, s3_validate_etag_on_read = 1"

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

# The first read stores the identity and the footer of the data file, the following ones use both.
for i in 1 2 3
do
    rows=$(${CLICKHOUSE_CLIENT} --query_id "idcache_iceberg_fn_${i}_${CLICKHOUSE_DATABASE}" \
        -q "SELECT sum(c0) FROM iceberg(s3_conn, filename = '${TABLE_PATH}') SETTINGS ${READ_SETTINGS}" 2>&1) \
        || fail "read ${i} failed: ${rows}"
    [[ $rows == "6" ]] || fail "read ${i} returned '${rows}', expected 6"
done

for i in 2 3
do
    qid="idcache_iceberg_fn_${i}_${CLICKHOUSE_DATABASE}"
    hits=$(counter_of "$qid" ObjectStorageIdentityCacheHits) || fail "query_log failed"
    [[ $hits -ge 1 ]] || fail "read ${i} had ObjectStorageIdentityCacheHits=${hits}, expected >= 1"
    footer_hits=$(counter_of "$qid" ParquetMetadataCacheHits) || fail "query_log failed"
    [[ $footer_hits -ge 1 ]] || fail "read ${i} had ParquetMetadataCacheHits=${footer_hits}, expected >= 1"
    heads=$(counter_of "$qid" S3HeadObject) || fail "query_log failed"
    [[ $heads == "0" ]] || fail "read ${i} sent ${heads} HEAD requests for the data file of an Iceberg table, expected 0"
done

echo OK
