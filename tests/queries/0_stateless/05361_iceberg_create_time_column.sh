#!/usr/bin/env bash
# Tags: no-fasttest
# Tag no-fasttest: IcebergLocal needs Avro and Parquet

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

TABLE_PATH="${USER_FILES_PATH}/${CLICKHOUSE_DATABASE}_iceberg_time/"

cleanup()
{
    ${CLICKHOUSE_CLIENT} --query "DROP TABLE IF EXISTS t_time"
    rm -rf "${TABLE_PATH}"
}
trap cleanup EXIT

# Iceberg `time` has microsecond precision, so a finer `Time64` cannot be declared.
for columns in "id Int64, tm Time64(9)" "id Int64, tm Nullable(Time64(7))" "id Int64, tm Array(Time64(9))"
do
    ${CLICKHOUSE_CLIENT} --allow_insert_into_iceberg=1 --enable_time_time64_type=1 \
        --query "CREATE TABLE t_time (${columns}) ENGINE = IcebergLocal('${TABLE_PATH}')" 2>&1 \
        | grep -o "Unsupported type for iceberg Time64([0-9])" | head -n1
done
# Nothing was written, so the path is still free for a table Iceberg can hold.
ls "${TABLE_PATH}" 2>/dev/null

# `Time` and `Time64` up to scale 6 become Iceberg `time`, which is read back as `Time64(6)`.
${CLICKHOUSE_CLIENT} --allow_insert_into_iceberg=1 --enable_time_time64_type=1 --query "
    CREATE TABLE t_time (id Int64, tm Time, tm3 Nullable(Time64(3)), arr Array(Time))
    ENGINE = IcebergLocal('${TABLE_PATH}') PARTITION BY icebergBucket(4, tm);
    ALTER TABLE t_time ADD COLUMN added Nullable(Time);
    ALTER TABLE t_time ADD COLUMN bad Nullable(Time64(9)); -- { serverError BAD_ARGUMENTS }
    DESCRIBE TABLE t_time SETTINGS describe_compact_output = 1;
    INSERT INTO t_time VALUES (1, '12:00:00', '12:10:00.123', ['01:02:03'], '23:59:59'), (2, '13:00:00', NULL, [], NULL);
    SELECT * FROM t_time ORDER BY id;
"
for pruning in 0 1
do
    ${CLICKHOUSE_CLIENT} --use_iceberg_partition_pruning="$pruning" --query "
        SELECT id FROM t_time WHERE tm = '13:00:00';
        SELECT id FROM t_time WHERE tm3 >= '12:10:00' AND tm3 < '12:11:00';
    "
done
