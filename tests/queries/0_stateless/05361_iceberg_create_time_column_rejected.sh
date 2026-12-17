#!/usr/bin/env bash
# Tags: no-fasttest
# Tag no-fasttest: IcebergLocal needs Avro and Parquet

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

TABLE_PATH="${USER_FILES_PATH}/${CLICKHOUSE_DATABASE}_iceberg_time/"

CLIENT="${CLICKHOUSE_CLIENT} --allow_insert_into_iceberg=1 --enable_time_time64_type=1"

cleanup()
{
    ${CLICKHOUSE_CLIENT} --query "DROP TABLE IF EXISTS t_time"
    rm -rf "${TABLE_PATH}"
}
trap cleanup EXIT

# Iceberg `time` is microseconds since midnight: `Time` and `Time64` up to scale 6 map to it,
# a finer `Time64` can not be represented, so no schema may declare it.
for columns in "id Int64, tm Time64(9)" "id Int64, tm Nullable(Time64(9))" "id Int64, tm Array(Time64(9))" \
               "id Int64, tm Map(String, Time64(9))" "id Int64, tm Tuple(a Time64(9))"
do
    ${CLIENT} --query "CREATE TABLE t_time (${columns}) ENGINE = IcebergLocal('${TABLE_PATH}')" 2>&1 \
        | grep -o "Unsupported type for iceberg Time64(9)" | head -n1
done
# Nothing was written, so the path is still free for a table Iceberg can hold.
ls "${TABLE_PATH}" 2>/dev/null

${CLIENT} --query "CREATE TABLE t_time (id Int64, tm Nullable(Time)) ENGINE = IcebergLocal('${TABLE_PATH}')"
${CLIENT} --query "ALTER TABLE t_time ADD COLUMN tm64 Nullable(Time64(9))" 2>&1 \
    | grep -o "Unsupported type for iceberg Time64(9)" | head -n1
${CLIENT} --query "ALTER TABLE t_time ADD COLUMN c Nullable(Int64)"
${CLIENT} --query "ALTER TABLE t_time MODIFY COLUMN c Nullable(Time64(9))" 2>&1 \
    | grep -o "Unsupported type for iceberg Time64(9)" | head -n1
${CLIENT} --query "INSERT INTO t_time VALUES (1, '01:02:03', 7), (2, NULL, NULL)"
${CLIENT} --query "SELECT * FROM t_time ORDER BY id"
${CLIENT} --query "DESCRIBE TABLE t_time FORMAT TSV" | cut -f1,2
