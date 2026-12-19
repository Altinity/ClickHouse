#!/usr/bin/env bash
# Tags: no-fasttest, no-old-analyzer
# - no-fasttest: uses MinIO / S3 and Iceberg
# - no-old-analyzer: make_distributed_plan requires the analyzer

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

URL="http://localhost:11111/test/${CLICKHOUSE_DATABASE}_distplan_05997"
AUTH="'test', 'testtest'"
ICEBERG_PATH="05997_distplan_iceberg/${CLICKHOUSE_TEST_UNIQUE_NAME}"

DIST_SETTINGS=(
    --enable_analyzer=1
    --enable_parallel_replicas=0
    --automatic_parallel_replicas_mode=0
    --make_distributed_plan=1
    --distributed_plan_execute_locally=1
    --distributed_plan_default_reader_bucket_count=3
    --max_rows_to_group_by=0
)

echo "-- 1. IcebergS3 multi-file reads with distributed_plan (3 buckets)"
${CLICKHOUSE_CLIENT} --query "
    DROP TABLE IF EXISTS iceberg_distplan_tbl;
    CREATE TABLE iceberg_distplan_tbl (id Int64, grp Int64, val String)
    ENGINE = IcebergS3(s3_conn, filename = '${ICEBERG_PATH}');

    INSERT INTO iceberg_distplan_tbl
    SELECT number, number % 5, concat('a_', toString(number))
    FROM numbers(0, 100)
    SETTINGS allow_experimental_insert_into_iceberg = 1;

    INSERT INTO iceberg_distplan_tbl
    SELECT number, number % 5, concat('b_', toString(number))
    FROM numbers(100, 100)
    SETTINGS allow_experimental_insert_into_iceberg = 1;

    INSERT INTO iceberg_distplan_tbl
    SELECT number, number % 5, concat('c_', toString(number))
    FROM numbers(200, 100)
    SETTINGS allow_experimental_insert_into_iceberg = 1;
"

${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT count(), sum(id) FROM iceberg_distplan_tbl;
"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT count(), sum(id) FROM iceberg_distplan_tbl WHERE id >= 50 AND id < 250;
"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT grp, count(), sum(id) FROM iceberg_distplan_tbl GROUP BY grp ORDER BY grp;
"
${CLICKHOUSE_CLIENT} --enable_analyzer=1 --enable_parallel_replicas=0 --automatic_parallel_replicas_mode=0 --max_rows_to_group_by=0 \
    --query "
        SELECT countIf(explain LIKE '%ReadFromObjectStorage%') >= 1,
               countIf(explain LIKE '%GatherExchange%') >= 1
        FROM (
            EXPLAIN distributed = 1
            SELECT sum(id) FROM iceberg_distplan_tbl
            SETTINGS make_distributed_plan = 1, distributed_plan_default_reader_bucket_count = 3, enable_parallel_replicas = 0, max_rows_to_group_by = 0
        );
    "

echo "-- 2. IcebergS3 with explicit iceberg_metadata_file_path (ASTSetQuery in createArgsWithAccessData)"
${CLICKHOUSE_CLIENT} --query "
    DROP TABLE IF EXISTS iceberg_distplan_pinned_tbl;
    CREATE TABLE iceberg_distplan_pinned_tbl
    ENGINE = IcebergS3(s3_conn, filename = '${ICEBERG_PATH}')
    SETTINGS iceberg_metadata_file_path = 'metadata/v2.metadata.json';
"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT count(), sum(id) FROM iceberg_distplan_pinned_tbl;
"

echo "-- 3. RBAC: user with only SELECT on StorageS3 (no s3() table function grant)"
USER="user_distplan_05997_${CLICKHOUSE_DATABASE}"
${CLICKHOUSE_CLIENT} --query "
    INSERT INTO FUNCTION s3('${URL}/rbac_1.parquet', ${AUTH}, 'Parquet')
    SELECT number AS id FROM numbers(0, 50)
    SETTINGS s3_truncate_on_insert = 1;

    INSERT INTO FUNCTION s3('${URL}/rbac_2.parquet', ${AUTH}, 'Parquet')
    SELECT number AS id FROM numbers(50, 50)
    SETTINGS s3_truncate_on_insert = 1;

    DROP TABLE IF EXISTS s3_rbac_tbl;
    CREATE TABLE s3_rbac_tbl (id UInt64)
    ENGINE = S3('${URL}/rbac_{1,2}.parquet', ${AUTH}, 'Parquet');

    DROP USER IF EXISTS ${USER};
    CREATE USER ${USER};
    GRANT SELECT ON ${CLICKHOUSE_DATABASE}.s3_rbac_tbl TO ${USER};
"
${CLICKHOUSE_CLIENT} --user "${USER}" "${DIST_SETTINGS[@]}" --query "
    SELECT count(), sum(id) FROM ${CLICKHOUSE_DATABASE}.s3_rbac_tbl WHERE id >= 20;
"

echo "-- 4. Cleanup"
${CLICKHOUSE_CLIENT} --query "
    DROP USER IF EXISTS ${USER};
    DROP TABLE IF EXISTS s3_rbac_tbl;
    DROP TABLE IF EXISTS iceberg_distplan_pinned_tbl;
    DROP TABLE IF EXISTS iceberg_distplan_tbl;
"
