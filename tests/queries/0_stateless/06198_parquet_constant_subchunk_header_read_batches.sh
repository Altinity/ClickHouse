#!/usr/bin/env bash
# Tags: no-fasttest

# Constant-only pages below the header-prefix threshold are read in full so the Offset Index
# span can be checked. Those header reads are started and released in bounded windows, and the
# constant subgroups must still return the same sum without decoding the page bodies.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

WORKING_DIR="${CLICKHOUSE_USER_FILES_UNIQUE}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/constant_only.parquet"

${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT intDiv(number, 100)::Int64 AS a
  FROM numbers(26214400)
  SETTINGS max_rows_to_read = 0, engine_file_truncate_on_insert = 1,
           output_format_parquet_row_group_size = 26214400,
           output_format_parquet_data_page_size = 1, output_format_parquet_batch_size = 100,
           output_format_parquet_compression_method = 'none', output_format_parquet_write_bloom_filter = 0,
           output_format_parquet_max_dictionary_size = 0
"

echo "-- decode and constant subgroups return the same sum"
${CLICKHOUSE_CLIENT} -q "
  SELECT sum(a), count() FROM file('${DATA_FILE}', Parquet, 'a Int64')
  SETTINGS max_rows_to_read = 0, input_format_parquet_use_constant_column_optimization = 0,
           input_format_parquet_max_block_size = 100, input_format_parquet_verify_checksums = 0
"
${CLICKHOUSE_CLIENT} -q "
  SELECT sum(a), count() FROM file('${DATA_FILE}', Parquet, 'a Int64')
  SETTINGS max_rows_to_read = 0, input_format_parquet_use_column_index_for_constant_columns = 1,
           input_format_parquet_max_block_size = 100, input_format_parquet_verify_checksums = 0
"

echo "-- constant subgroups skipped page bodies"
${CLICKHOUSE_CLIENT} --query_id="${CLICKHOUSE_TEST_UNIQUE_NAME}_batches" -q "
  SELECT sum(a) FROM file('${DATA_FILE}', Parquet, 'a Int64')
  SETTINGS max_rows_to_read = 0, input_format_parquet_use_column_index_for_constant_columns = 1,
           input_format_parquet_max_block_size = 100, input_format_parquet_verify_checksums = 0
" > /dev/null
${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log"
${CLICKHOUSE_CLIENT} -q "
  SELECT ProfileEvents['ParquetConstantColumnSubchunks'] > 0 AND ProfileEvents['ParquetReadPages'] = 0
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND query_id = '${CLICKHOUSE_TEST_UNIQUE_NAME}_batches' AND type = 'QueryFinish'
    AND current_database = currentDatabase()
"
