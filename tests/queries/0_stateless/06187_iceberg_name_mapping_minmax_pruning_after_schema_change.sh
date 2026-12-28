#!/usr/bin/env bash
# Tags: no-fasttest
# Tag no-fasttest: Iceberg is not in fast test

# A table with a name mapping reads a Parquet file written under an older schema with the current schema. The min/max
# statistics of such a file still prune it after a schema change that gives no name of its schema to another field, like an
# added column. After a column is renamed and its old name is added again, the statistics of the old field are not used.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

ROOT="${CLICKHOUSE_USER_FILES}/lakehouses/${CLICKHOUSE_TEST_UNIQUE_NAME}"
rm -rf "${ROOT}"
mkdir -p "${ROOT}"
trap 'rm -rf "${ROOT}"' EXIT

CLIENT="${CLICKHOUSE_CLIENT} --allow_insert_into_iceberg 1 --allow_experimental_iceberg_add_files 1 --use_iceberg_metadata_files_cache 0"

# Three files with field ids, one INSERT each.
${CLIENT} -q "
    CREATE TABLE t (id Nullable(Int32), v Nullable(Int32)) ENGINE = IcebergLocal('${ROOT}', 'Parquet')
        SETTINGS allow_experimental_iceberg_compaction = 0;
    INSERT INTO t SELECT number + 1, number + 1 FROM numbers(10);
    INSERT INTO t SELECT number + 11, number + 11 FROM numbers(10);
    INSERT INTO t SELECT number + 21, number + 21 FROM numbers(10);"

# A file without field ids registered by `add_files`, which gives the table a name mapping.
python3 - "${ROOT}/data/import.parquet" <<'PY'
import sys
import pyarrow as pa, pyarrow.parquet as pq
pq.write_table(pa.table({"id": pa.array([31, 32], type=pa.int32()), "v": pa.array([31, 32], type=pa.int32())}), sys.argv[1])
PY
${CLIENT} -q "ALTER TABLE t EXECUTE add_files('${ROOT}/data/import.parquet') FORMAT Null"

# Pruned files of the query with the comment $1.
pruned()
{
    ${CLICKHOUSE_CLIENT} -q "
        SYSTEM FLUSH LOGS query_log;
        SELECT ProfileEvents['IcebergMinMaxIndexPrunedFiles'] FROM system.query_log
        WHERE current_database = currentDatabase() AND log_comment = '$1' AND type = 'QueryFinish'"
}

echo 'added column'
${CLIENT} -q "
    ALTER TABLE t ADD COLUMN w Nullable(Int32);
    SELECT count() FROM t WHERE id = 5 SETTINGS log_comment = '${CLICKHOUSE_TEST_UNIQUE_NAME}_added';"
pruned "${CLICKHOUSE_TEST_UNIQUE_NAME}_added"

echo 'renamed column, old name added again'
${CLIENT} -q "
    ALTER TABLE t RENAME COLUMN v TO u;
    ALTER TABLE t ADD COLUMN v Nullable(Int32);
    SELECT count(), countIf(u = 5) FROM t WHERE u = 5 SETTINGS log_comment = '${CLICKHOUSE_TEST_UNIQUE_NAME}_readded';
    SELECT count() FROM t WHERE id = 5;"
# The files written under the old schema are not pruned by `u`, whose name there is now the name of the new `v`.
pruned "${CLICKHOUSE_TEST_UNIQUE_NAME}_readded"

${CLIENT} -q "DROP TABLE t"
