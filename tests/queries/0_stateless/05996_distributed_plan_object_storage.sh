#!/usr/bin/env bash
# Tags: no-fasttest, no-old-analyzer
# - no-fasttest: reads Parquet files from Minio
# - no-old-analyzer: make_distributed_plan requires the analyzer

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

URL="http://localhost:11111/test/${CLICKHOUSE_DATABASE}_distplan_objstorage"
AUTH="'test', 'testtest'"

# Create 4 Parquet files so multi-bucket partitioning (bucket_count=3) distributes files across buckets.
${CLICKHOUSE_CLIENT} --query "
    INSERT INTO FUNCTION s3('${URL}/part_1.parquet', ${AUTH}, 'Parquet')
    SELECT number AS id, number % 7 AS grp, concat('v_', toString(number)) AS val
    FROM numbers(0, 100)
    SETTINGS s3_truncate_on_insert = 1;

    INSERT INTO FUNCTION s3('${URL}/part_2.parquet', ${AUTH}, 'Parquet')
    SELECT number AS id, number % 7 AS grp, concat('v_', toString(number)) AS val
    FROM numbers(100, 100)
    SETTINGS s3_truncate_on_insert = 1;

    INSERT INTO FUNCTION s3('${URL}/part_3.parquet', ${AUTH}, 'Parquet')
    SELECT number AS id, number % 7 AS grp, concat('v_', toString(number)) AS val
    FROM numbers(200, 100)
    SETTINGS s3_truncate_on_insert = 1;

    INSERT INTO FUNCTION s3('${URL}/part_4.parquet', ${AUTH}, 'Parquet')
    SELECT number AS id, number % 7 AS grp, concat('v_', toString(number)) AS val
    FROM numbers(300, 100)
    SETTINGS s3_truncate_on_insert = 1;
"

TABLE_FN="s3('${URL}/part_{1,2,3,4}.parquet', ${AUTH}, 'Parquet')"

DIST_SETTINGS=(
    --enable_analyzer=1
    --enable_parallel_replicas=0
    --automatic_parallel_replicas_mode=0
    --make_distributed_plan=1
    --distributed_plan_execute_locally=1
    --distributed_plan_default_reader_bucket_count=3
    --distributed_plan_default_shuffle_join_bucket_count=3
    --max_rows_to_group_by=0
)

echo "-- 1. s3() count(), WHERE, PREWHERE, GROUP BY, ORDER BY LIMIT (3 buckets)"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT count(), sum(id) FROM ${TABLE_FN};
"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT count(), sum(id) FROM ${TABLE_FN} WHERE id >= 150 AND id < 250;
"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT count(), sum(id) FROM ${TABLE_FN} PREWHERE grp = 3 WHERE id >= 50;
"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT grp, count(), sum(id) FROM ${TABLE_FN} GROUP BY grp ORDER BY grp;
"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT id, val FROM ${TABLE_FN} WHERE grp = 0 ORDER BY id DESC LIMIT 5;
"

echo "-- 2. s3() self-join with distributed plan (3 buckets)"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT count(), sum(a.id)
    FROM ${TABLE_FN} AS a
    INNER JOIN ${TABLE_FN} AS b ON a.id = b.id
    WHERE a.grp = 1;
"

echo "-- 3. EXPLAIN distributed = 1 shows GatherExchange over ReadFromObjectStorage"
${CLICKHOUSE_CLIENT} --enable_analyzer=1 --enable_parallel_replicas=0 --automatic_parallel_replicas_mode=0 --max_rows_to_group_by=0 \
    --query "
        SELECT countIf(explain LIKE '%ReadFromObjectStorage%') >= 1,
               countIf(explain LIKE '%GatherExchange%') >= 1
        FROM (
            EXPLAIN distributed = 1
            SELECT count() FROM ${TABLE_FN}
            SETTINGS make_distributed_plan = 1, distributed_plan_default_reader_bucket_count = 3, enable_parallel_replicas = 0, max_rows_to_group_by = 0
        );
    "

echo "-- 4. StorageS3 table engine with distributed plan"
${CLICKHOUSE_CLIENT} --query "
    DROP TABLE IF EXISTS s3_distplan_tbl;
    CREATE TABLE s3_distplan_tbl (id UInt64, grp UInt64, val String)
    ENGINE = S3('${URL}/part_{1,2,3,4}.parquet', ${AUTH}, 'Parquet');
"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT count(), sum(id) FROM s3_distplan_tbl WHERE id < 200;
"
${CLICKHOUSE_CLIENT} --query "DROP TABLE s3_distplan_tbl;"

echo "-- 5. clickhouse-local with make_distributed_plan = 1"
${CLICKHOUSE_LOCAL} --enable_analyzer=1 --enable_parallel_replicas=0 \
    --make_distributed_plan=1 --distributed_plan_execute_locally=1 \
    --distributed_plan_default_reader_bucket_count=3 \
    --query "SELECT count(), sum(id) FROM ${TABLE_FN} WHERE grp = 2;"

echo "-- 6. Explicit schema on headerless CSV s3() (3 buckets)"
${CLICKHOUSE_CLIENT} --query "
    INSERT INTO FUNCTION s3('${URL}/csv_1.csv', ${AUTH}, 'CSV')
    SELECT number AS a, concat('s_', toString(number)) AS b
    FROM numbers(0, 50)
    SETTINGS s3_truncate_on_insert = 1;

    INSERT INTO FUNCTION s3('${URL}/csv_2.csv', ${AUTH}, 'CSV')
    SELECT number AS a, concat('s_', toString(number)) AS b
    FROM numbers(50, 50)
    SETTINGS s3_truncate_on_insert = 1;
"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT count(), sum(a), min(b), max(b)
    FROM s3('${URL}/csv_{1,2}.csv', ${AUTH}, 'CSV', 'a UInt32, b String')
    WHERE a >= 10 AND a < 90;
"

echo "-- 7. Hive partitioning on s3() (3 buckets)"
${CLICKHOUSE_CLIENT} --query "
    INSERT INTO FUNCTION s3('${URL}/hive/year=2025/part_1.parquet', ${AUTH}, 'Parquet')
    SELECT number AS v FROM numbers(0, 10)
    SETTINGS s3_truncate_on_insert = 1;

    INSERT INTO FUNCTION s3('${URL}/hive/year=2026/part_2.parquet', ${AUTH}, 'Parquet')
    SELECT number AS v FROM numbers(10, 10)
    SETTINGS s3_truncate_on_insert = 1;
"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --use_hive_partitioning=1 --query "
    SELECT year, count(), sum(v)
    FROM s3('${URL}/hive/year=*/part_*.parquet', ${AUTH}, 'Parquet')
    GROUP BY year
    ORDER BY year;
"

echo "-- 8. PREWHERE IN + WHERE on Parquet s3() (3 buckets)"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT count(), sum(id)
    FROM ${TABLE_FN}
    PREWHERE grp IN (1, 3)
    WHERE id >= 100 AND id < 200;
"

echo "-- 9. Tuple subcolumn on Parquet v2 (supports_tuple_elements = false, 3 buckets)"
${CLICKHOUSE_CLIENT} --query "
    INSERT INTO FUNCTION s3('${URL}/tuple_1.parquet', ${AUTH}, 'Parquet')
    SELECT tuple(number, number * 2)::Tuple(a UInt64, b UInt64) AS t
    FROM numbers(0, 20)
    SETTINGS s3_truncate_on_insert = 1;

    INSERT INTO FUNCTION s3('${URL}/tuple_2.parquet', ${AUTH}, 'Parquet')
    SELECT tuple(number, number * 2)::Tuple(a UInt64, b UInt64) AS t
    FROM numbers(20, 20)
    SETTINGS s3_truncate_on_insert = 1;
"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --input_format_parquet_use_native_reader_v3=0 --query "
    SELECT count(), sum(t.a)
    FROM s3('${URL}/tuple_{1,2}.parquet', ${AUTH}, 'Parquet');
"

echo "-- 10. Hive-partitioned CSV selecting only non-partition column (3 buckets)"
${CLICKHOUSE_CLIENT} --query "
    INSERT INTO FUNCTION s3('${URL}/hive_csv/year=2025/part_1.csv', ${AUTH}, 'CSV')
    SELECT number AS v FROM numbers(0, 10)
    SETTINGS s3_truncate_on_insert = 1;

    INSERT INTO FUNCTION s3('${URL}/hive_csv/year=2026/part_2.csv', ${AUTH}, 'CSV')
    SELECT number AS v FROM numbers(10, 10)
    SETTINGS s3_truncate_on_insert = 1;
"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --use_hive_partitioning=1 --query "
    SELECT count(), sum(c1)
    FROM s3('${URL}/hive_csv/year=*/part_*.csv', ${AUTH}, 'CSV');
"

echo "-- 11. Explicit gzip compression on extensionless S3 keys (3 buckets)"
${CLICKHOUSE_CLIENT} --query "
    INSERT INTO FUNCTION s3('${URL}/comp_no_ext_1.dat', ${AUTH}, 'CSV', 'k UInt64', 'gzip')
    SELECT number FROM numbers(0, 10)
    SETTINGS s3_truncate_on_insert = 1;

    INSERT INTO FUNCTION s3('${URL}/comp_no_ext_2.dat', ${AUTH}, 'CSV', 'k UInt64', 'gzip')
    SELECT number FROM numbers(10, 10)
    SETTINGS s3_truncate_on_insert = 1;
"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT count(), sum(k)
    FROM s3('${URL}/comp_no_ext_{1,2}.dat', ${AUTH}, 'CSV', 'k UInt64', 'gzip');
"

echo "-- 12. StorageS3 table-level SETTINGS (format_csv_delimiter = ';', 3 buckets)"
${CLICKHOUSE_CLIENT} --query "
    INSERT INTO FUNCTION s3('${URL}/semi_1.csv', ${AUTH}, 'CSV')
    SELECT number AS a, number * 10 AS b FROM numbers(0, 10)
    SETTINGS s3_truncate_on_insert = 1, format_csv_delimiter = ';';

    INSERT INTO FUNCTION s3('${URL}/semi_2.csv', ${AUTH}, 'CSV')
    SELECT number AS a, number * 10 AS b FROM numbers(10, 10)
    SETTINGS s3_truncate_on_insert = 1, format_csv_delimiter = ';';

    DROP TABLE IF EXISTS test_s3_semi;
    CREATE TABLE test_s3_semi (a UInt64, b UInt64)
    ENGINE = S3('${URL}/semi_{1,2}.csv', ${AUTH}, 'CSV')
    SETTINGS format_csv_delimiter = ';';
"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT count(), sum(a), sum(b) FROM test_s3_semi;
"
${CLICKHOUSE_CLIENT} --query "DROP TABLE IF EXISTS test_s3_semi;"

echo "-- 13. StorageS3 multi-path table with s3_create_new_file_on_insert = 1 (3 buckets)"
${CLICKHOUSE_CLIENT} --query "
    DROP TABLE IF EXISTS test_s3_multipath;
    CREATE TABLE test_s3_multipath (a UInt64)
    ENGINE = S3('${URL}/multipath.parquet', ${AUTH}, 'Parquet');

    INSERT INTO test_s3_multipath SELECT number FROM numbers(0, 10) SETTINGS s3_truncate_on_insert = 1;
    INSERT INTO test_s3_multipath SELECT number FROM numbers(10, 10) SETTINGS s3_create_new_file_on_insert = 1;
    INSERT INTO test_s3_multipath SELECT number FROM numbers(20, 10) SETTINGS s3_create_new_file_on_insert = 1;
"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT count(), sum(a) FROM test_s3_multipath;
"
${CLICKHOUSE_CLIENT} --query "DROP TABLE IF EXISTS test_s3_multipath;"

echo "-- 14. StorageS3 with partition_strategy = 'hive' and root path (3 buckets)"
${CLICKHOUSE_CLIENT} --query "
    INSERT INTO FUNCTION s3('${URL}/hive_strat/year=2025/part_1.parquet', ${AUTH}, 'Parquet')
    SELECT number AS a FROM numbers(0, 10)
    SETTINGS s3_truncate_on_insert = 1;

    INSERT INTO FUNCTION s3('${URL}/hive_strat/year=2026/part_2.parquet', ${AUTH}, 'Parquet')
    SELECT number AS a FROM numbers(10, 10)
    SETTINGS s3_truncate_on_insert = 1;

    DROP TABLE IF EXISTS test_s3_hive_strat;
    CREATE TABLE test_s3_hive_strat (a UInt64, year UInt32)
    ENGINE = S3('${URL}/hive_strat', ${AUTH}, 'Parquet', partition_strategy = 'hive')
    PARTITION BY (year);
"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --use_hive_partitioning=1 --query "
    SELECT year, count(), sum(a) FROM test_s3_hive_strat GROUP BY year ORDER BY year;
"
${CLICKHOUSE_CLIENT} --query "DROP TABLE IF EXISTS test_s3_hive_strat;"

echo "-- 15. StorageS3 CSVWithNames with input_format_with_names_use_header = 0 selecting subset (3 buckets)"
${CLICKHOUSE_CLIENT} --query "
    INSERT INTO FUNCTION s3('${URL}/csv_no_hdr_1.csv', ${AUTH}, 'CSVWithNames')
    SELECT number AS a, number * 10 AS b FROM numbers(0, 10)
    SETTINGS s3_truncate_on_insert = 1;

    INSERT INTO FUNCTION s3('${URL}/csv_no_hdr_2.csv', ${AUTH}, 'CSVWithNames')
    SELECT number AS a, number * 10 AS b FROM numbers(10, 10)
    SETTINGS s3_truncate_on_insert = 1;

    DROP TABLE IF EXISTS test_s3_csv_no_header;
    CREATE TABLE test_s3_csv_no_header (a UInt64, b UInt64)
    ENGINE = S3('${URL}/csv_no_hdr_{1,2}.csv', ${AUTH}, 'CSVWithNames')
    SETTINGS input_format_with_names_use_header = 0;
"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT count(), sum(b) FROM test_s3_csv_no_header;
"
${CLICKHOUSE_CLIENT} --query "DROP TABLE IF EXISTS test_s3_csv_no_header;"

echo "-- 16. StorageS3 preserves original _table virtual column on workers (3 buckets)"
${CLICKHOUSE_CLIENT} --query "
    DROP TABLE IF EXISTS test_s3_table_id;
    CREATE TABLE test_s3_table_id (a UInt64, b String)
    ENGINE = S3('${URL}/part_{1,2}.parquet', ${AUTH}, 'Parquet');
"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT _table, count() FROM test_s3_table_id GROUP BY _table;
"
${CLICKHOUSE_CLIENT} --query "DROP TABLE IF EXISTS test_s3_table_id;"

echo "-- 17. s3() with explicit headers(...) and explicit gzip compression (3 buckets)"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT count(), sum(id) FROM s3('${URL}/part_{1,2}.parquet', ${AUTH}, 'Parquet', headers('X-Custom-Header' = 'test-value'));
    SELECT count(), sum(k) FROM s3('${URL}/comp_no_ext_{1,2}.dat', ${AUTH}, 'CSV', 'k UInt64', 'gzip', headers('X-Custom-Header' = 'test-value'));
"

echo "-- 18. StorageS3 without SETTINGS clause ignores query-level format_csv_delimiter (3 buckets)"
${CLICKHOUSE_CLIENT} --query "
    INSERT INTO FUNCTION s3('${URL}/csv_def_delim_1.csv', ${AUTH}, 'CSV')
    SELECT number AS a, number * 10 AS b FROM numbers(0, 10)
    SETTINGS s3_truncate_on_insert = 1;

    INSERT INTO FUNCTION s3('${URL}/csv_def_delim_2.csv', ${AUTH}, 'CSV')
    SELECT number AS a, number * 10 AS b FROM numbers(10, 10)
    SETTINGS s3_truncate_on_insert = 1;

    DROP TABLE IF EXISTS test_s3_csv_def_delim;
    CREATE TABLE test_s3_csv_def_delim (a UInt64, b UInt64)
    ENGINE = S3('${URL}/csv_def_delim_{1,2}.csv', ${AUTH}, 'CSV');
"
${CLICKHOUSE_CLIENT} "${DIST_SETTINGS[@]}" --query "
    SELECT count(), sum(a), sum(b) FROM test_s3_csv_def_delim SETTINGS format_csv_delimiter = ';';
"
${CLICKHOUSE_CLIENT} --query "DROP TABLE IF EXISTS test_s3_csv_def_delim;"

echo "-- 19. object_storage_cluster and s3Cluster with NOSIGN, format, compression, and headers(...)"
${CLICKHOUSE_CLIENT} --query "
    DROP TABLE IF EXISTS test_s3_cluster_nosign;
    CREATE TABLE test_s3_cluster_nosign (k UInt64)
    ENGINE = S3('${URL}/comp_no_ext_{1,2}.dat', NOSIGN, 'CSV', 'gzip', headers('X-Custom-Header' = 'test-value'));
    SELECT count(), sum(k) FROM test_s3_cluster_nosign SETTINGS object_storage_cluster = 'test_cluster_two_shards_localhost';
    SELECT count(), sum(k) FROM s3Cluster('test_cluster_two_shards_localhost', '${URL}/comp_no_ext_{1,2}.dat', NOSIGN, 'CSV', 'k UInt64', 'gzip', headers('X-Custom-Header' = 'test-value'));
    DROP TABLE IF EXISTS test_s3_cluster_nosign;
"
