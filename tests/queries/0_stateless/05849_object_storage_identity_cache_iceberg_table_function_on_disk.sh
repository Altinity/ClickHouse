#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel, no-parallel-replicas, no-replicated-database, no-distributed-cache
# Tag no-fasttest: reads Iceberg files through the mock S3 server
# Tag no-parallel: the identity cache is process-global
# Tag no-parallel-replicas: per-query cache counters change when a read is spread across replicas
# Tag no-replicated-database, no-distributed-cache: the queries use `disk = '...'`

# The `iceberg` table function on a disk uses the identity cache like the table engine does: the second read takes the
# identity of the data file from the cache. This holds with the structure given and with the structure inferred.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

fail()
{
    echo "FAIL: $*" >&2
    exit 1
}

TABLE="t_${CLICKHOUSE_DATABASE}_${RANDOM}"
cleanup()
{
    ${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS ${TABLE}" >/dev/null 2>&1
}
trap cleanup EXIT

READ_SETTINGS="max_threads = 1, use_query_condition_cache = 0, use_cache_for_count_from_files = 0, enable_filesystem_cache = 0, use_page_cache_for_object_storage = 0, remote_filesystem_read_prefetch = 0, use_parquet_metadata_cache = 1, s3_validate_etag_on_read = 1, schema_inference_use_cache_for_s3 = 0"

counter_of()
{
    ${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log" || fail "flush logs failed"
    ${CLICKHOUSE_CLIENT} -q "
        SELECT ProfileEvents['$2']
        FROM system.query_log
        WHERE event_date >= yesterday()
            AND event_time >= now() - 600
            AND type = 'QueryFinish'
            AND query_id = '$1'
            AND current_database = currentDatabase()
        ORDER BY event_time_microseconds DESC
        LIMIT 1
        FORMAT TabSeparated"
}

for disk in s3_disk s3_cache
do
    table_path="05849_iceberg_tf_on_disk/${CLICKHOUSE_TEST_UNIQUE_NAME}_${disk}/"
    ${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS ${TABLE}" || fail "${disk}: drop failed"
    ${CLICKHOUSE_CLIENT} -q "CREATE TABLE ${TABLE} (c0 Int32) ENGINE = Iceberg('${table_path}', 'Parquet') SETTINGS disk = '${disk}'" \
        || fail "${disk}: create failed"
    ${CLICKHOUSE_CLIENT} --allow_insert_into_iceberg=1 --async_insert=0 -q "INSERT INTO ${TABLE} VALUES (1), (2), (3)" \
        || fail "${disk}: insert failed"

    for arm in explicit inferred
    do
        if [[ $arm == explicit ]]
        then
            function="iceberg('${table_path}', 'Parquet', 'c0 Int32', SETTINGS disk = '${disk}')"
        else
            function="iceberg('${table_path}', SETTINGS disk = '${disk}')"
        fi

        ${CLICKHOUSE_CLIENT} -q "SYSTEM CLEAR OBJECT STORAGE IDENTITY CACHE" || fail "${disk} ${arm}: clear identity cache failed"
        for i in 1 2
        do
            qid="idcache_iceberg_tf_${disk}_${arm}_${i}_${CLICKHOUSE_DATABASE}"
            rows=$(${CLICKHOUSE_CLIENT} --query_id "${qid}" -q "SELECT sum(c0) FROM ${function} SETTINGS ${READ_SETTINGS}" 2>&1) \
                || fail "${disk} ${arm}: read ${i} failed: ${rows}"
            [[ $rows == "6" ]] || fail "${disk} ${arm}: read ${i} returned '${rows}', expected 6"
        done

        hits=$(counter_of "idcache_iceberg_tf_${disk}_${arm}_2_${CLICKHOUSE_DATABASE}" ObjectStorageIdentityCacheHits) || fail "${disk} ${arm}: query_log failed"
        [[ $hits -ge 1 ]] || fail "${disk} ${arm}: second read had ObjectStorageIdentityCacheHits=${hits}, expected >= 1"
        heads=$(counter_of "idcache_iceberg_tf_${disk}_${arm}_2_${CLICKHOUSE_DATABASE}" S3HeadObject) || fail "${disk} ${arm}: query_log failed"
        [[ $heads -eq 0 ]] || fail "${disk} ${arm}: second read sent S3HeadObject=${heads}, expected 0"
    done
done

echo OK
