#!/usr/bin/env bash
# Tags: no-fasttest

# Decode with the offset index splits every page of a chunk into one prefetch range set.
# `clearColumnChunk` then releases those page handles in row order. The sum must stay
# correct after that cleanup, including when the constant-column path splits pages
# one read window at a time.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

WORKING_DIR="${CLICKHOUSE_USER_FILES_UNIQUE}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/pages.parquet"
ROWS=20000

${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT number::Int64 AS a FROM numbers(${ROWS})
  SETTINGS engine_file_truncate_on_insert = 1,
           output_format_parquet_row_group_size = ${ROWS},
           output_format_parquet_data_page_size = 1,
           output_format_parquet_batch_size = 1,
           output_format_parquet_compression_method = 'none',
           output_format_parquet_write_bloom_filter = 0,
           output_format_parquet_max_dictionary_size = 0,
           output_format_parquet_write_page_index = 1
"

STRUCTURE="a Int64"
BASE="max_threads = 1, input_format_parquet_verify_checksums = 0"

echo "-- decode, offset index on"
${CLICKHOUSE_CLIENT} -q "
  SELECT sum(a), count() FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}')
  SETTINGS ${BASE},
           input_format_parquet_use_constant_column_optimization = 0,
           input_format_parquet_use_offset_index = 1
"

echo "-- decode, offset index off"
${CLICKHOUSE_CLIENT} -q "
  SELECT sum(a), count() FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}')
  SETTINGS ${BASE},
           input_format_parquet_use_constant_column_optimization = 0,
           input_format_parquet_use_offset_index = 0
"

echo "-- constant-column path, offset index on"
${CLICKHOUSE_CLIENT} -q "
  SELECT sum(a), count() FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}')
  SETTINGS ${BASE},
           input_format_parquet_use_constant_column_optimization = 1,
           input_format_parquet_use_offset_index = 1
"
