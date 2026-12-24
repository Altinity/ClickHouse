#!/usr/bin/env bash
# Tags: no-fasttest

# Each data page holds one value, and neighbouring pages differ. A subgroup that stays inside
# one page is constant, and a subgroup that crosses a page boundary decodes both pages.
# The header check of those shared pages must leave the decoded sum unchanged.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

WORKING_DIR="${CLICKHOUSE_USER_FILES_UNIQUE}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/mixed_pages.parquet"

${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT intDiv(number, 131072)::Int64 AS a
  FROM numbers(524288)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 524288,
           output_format_parquet_data_page_size = 1048576, output_format_parquet_batch_size = 131072,
           output_format_parquet_compression_method = 'none', output_format_parquet_write_bloom_filter = 0,
           output_format_parquet_max_dictionary_size = 0
"

echo "-- decode and constant subgroups return the same sum"
${CLICKHOUSE_CLIENT} -q "
  SELECT sum(a), count() FROM file('${DATA_FILE}', Parquet, 'a Int64')
  SETTINGS input_format_parquet_use_constant_column_optimization = 0, input_format_parquet_verify_checksums = 0
"
${CLICKHOUSE_CLIENT} -q "
  SELECT sum(a), count() FROM file('${DATA_FILE}', Parquet, 'a Int64')
  SETTINGS input_format_parquet_use_column_index_for_constant_columns = 1,
           input_format_parquet_max_block_size = 10000, input_format_parquet_verify_checksums = 0
"

echo "-- constant subgroups counted"
${CLICKHOUSE_CLIENT} --query_id="${CLICKHOUSE_TEST_UNIQUE_NAME}_mixed" -q "
  SELECT sum(a) FROM file('${DATA_FILE}', Parquet, 'a Int64')
  SETTINGS input_format_parquet_use_column_index_for_constant_columns = 1,
           input_format_parquet_max_block_size = 10000, input_format_parquet_verify_checksums = 0
" > /dev/null
${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log"
${CLICKHOUSE_CLIENT} -q "
  SELECT ProfileEvents['ParquetConstantColumnSubchunks'] > 0
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND query_id = '${CLICKHOUSE_TEST_UNIQUE_NAME}_mixed' AND type = 'QueryFinish'
    AND current_database = currentDatabase()
"
