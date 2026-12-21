#!/usr/bin/env bash
# Tags: no-fasttest

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

USER_FILES_PATH=$($CLICKHOUSE_CLIENT_BINARY --query "select _path,_file from file('nonexist.txt', 'CSV', 'val1 char')" 2>&1 | grep Exception | awk '{gsub("/nonexist.txt","",$9); print $9}')
WORKING_DIR="${USER_FILES_PATH}/${CLICKHOUSE_TEST_UNIQUE_NAME}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/events.parquet"

# One row group of 1000 rows with data pages of 100 rows.
#   n: varies.
#   c: the same value in the whole column chunk (constant according to the column chunk statistics).
#   a: one value per page (constant per page, according to the Column Index).
${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT number AS n, 42::Int64 AS c, intDiv(number, 100)::Int64 AS a
  FROM numbers(1000)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 1000,
           output_format_parquet_data_page_size = 1, output_format_parquet_batch_size = 100,
           output_format_parquet_compression_method = 'none', output_format_parquet_write_bloom_filter = 0
"

SETTINGS="input_format_parquet_verify_checksums = 0, input_format_parquet_use_column_index_for_constant_columns = 1, input_format_parquet_max_block_size = 100"
STRUCTURE="n UInt64, c Int64, a Int64"

# The constant columns are only counted when a block is actually served from them, not when the optimization is
# detected: a PREWHERE that removes every row never decodes them.
${CLICKHOUSE_CLIENT} --query_id="${CLICKHOUSE_TEST_UNIQUE_NAME}_served" -q "
  SELECT count(), sum(c), sum(a) FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}') PREWHERE n % 2 = 0
  SETTINGS ${SETTINGS}
" > /dev/null
${CLICKHOUSE_CLIENT} --query_id="${CLICKHOUSE_TEST_UNIQUE_NAME}_filtered" -q "
  SELECT count(), sum(c), sum(a) FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}') PREWHERE n % 2 = 5
  SETTINGS ${SETTINGS}
" > /dev/null

${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log"

event()
{
    ${CLICKHOUSE_CLIENT} -q "
      SELECT ProfileEvents['$2'] > 0
      FROM system.query_log
      WHERE event_date >= yesterday() AND event_time >= now() - 600
        AND query_id = '${CLICKHOUSE_TEST_UNIQUE_NAME}_$1' AND type = 'QueryFinish' AND current_database = currentDatabase()
    "
}

echo "-- rows pass the PREWHERE: the chunk constant and the page constants are used"
event served ParquetConstantColumnChunks
event served ParquetConstantColumnSubchunks
echo "-- no row passes the PREWHERE: nothing is served from the constants"
event filtered ParquetConstantColumnChunks
event filtered ParquetConstantColumnSubchunks

echo "-- the results"
${CLICKHOUSE_CLIENT} -q "SELECT count(), sum(c), sum(a) FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}') PREWHERE n % 2 = 0 SETTINGS ${SETTINGS}"
${CLICKHOUSE_CLIENT} -q "SELECT count(), sum(c), sum(a) FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}') PREWHERE n % 2 = 5 SETTINGS ${SETTINGS}"

rm -rf "${WORKING_DIR}"
