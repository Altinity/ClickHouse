#!/usr/bin/env bash
# Tags: no-fasttest

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

USER_FILES_PATH=$($CLICKHOUSE_CLIENT_BINARY --query "select _path,_file from file('nonexist.txt', 'CSV', 'val1 char')" 2>&1 | grep Exception | awk '{gsub("/nonexist.txt","",$9); print $9}')
WORKING_DIR="${USER_FILES_PATH}/${CLICKHOUSE_TEST_UNIQUE_NAME}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/block_size.parquet"

# One row group. `n` varies; `s` is a long constant string, which the reader estimates as a large column
# when sizing the blocks (`input_format_parquet_prefer_block_bytes`) although a constant column is
# never decoded. The block size must therefore be the same as if `s` was not read at all.
${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT number AS n, repeat('x', 100) AS s
  FROM numbers(100000)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 100000
"

SETTINGS="max_threads = 1, input_format_parquet_verify_checksums = 0, input_format_parquet_prefer_block_bytes = 200000"

blocks_n_only=$(${CLICKHOUSE_CLIENT} -q "
  SELECT uniqExact(blockNumber()), sum(n) > 0 FROM file('${DATA_FILE}', Parquet, 'n UInt64')
  SETTINGS ${SETTINGS}
" | cut -f1)
blocks_constant=$(${CLICKHOUSE_CLIENT} -q "
  SELECT uniqExact(blockNumber()), sum(n) > 0, sum(length(s)) > 0 FROM file('${DATA_FILE}', Parquet, 'n UInt64, s String')
  SETTINGS ${SETTINGS}
" | cut -f1)
blocks_decoded=$(${CLICKHOUSE_CLIENT} -q "
  SELECT uniqExact(blockNumber()), sum(n) > 0, sum(length(s)) > 0 FROM file('${DATA_FILE}', Parquet, 'n UInt64, s String')
  SETTINGS ${SETTINGS}, input_format_parquet_use_constant_column_optimization = 0
" | cut -f1)

echo "-- the constant column is read in as many blocks as when it is not read at all"
echo "$((blocks_constant == blocks_n_only))"
echo "-- the same column decoded needs more, smaller blocks"
echo "$((blocks_decoded > blocks_n_only))"

echo "-- the values are correct"
${CLICKHOUSE_CLIENT} -q "
  SELECT count(), sum(n), uniqExact(s), min(length(s)) FROM file('${DATA_FILE}', Parquet, 'n UInt64, s String')
  SETTINGS ${SETTINGS}
"

rm -rf "${WORKING_DIR}"
