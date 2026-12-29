#!/usr/bin/env bash

# Column chunks materialized from their statistics must still be usable by the filters that prune row groups and pages
# when `input_format_parquet_filter_push_down` is off, and must not make the columns cache read their dictionary.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

WORKING_DIR="${CLICKHOUSE_USER_FILES_UNIQUE}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/filters.parquet"

# In the first row group `x` is always 5 and `n` is always NULL.
${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT number, if(number < 100, 5, number)::UInt64 AS x, if(number < 100, NULL, number)::Nullable(UInt64) AS n
  FROM numbers(200)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 100, max_block_size = 1000,
           output_format_parquet_write_page_index = 1, output_format_parquet_write_bloom_filter = 1,
           output_format_parquet_max_dictionary_size = 1048576, output_format_parquet_row_group_size_bytes = 536870912,
           output_format_parquet_bloom_filter_bits_per_value = 10.5, output_format_parquet_compression_method = 'zstd'
"

# Args: the filter, then the page, bloom and dictionary filter settings
function check()
{
    for optimization in 0 1
    do
        ${CLICKHOUSE_CLIENT} -q "
          SELECT count(), sum(number)
          FROM file('${DATA_FILE}', Parquet, 'number UInt64, x UInt64, n UInt64')
          WHERE indexHint($1)
          SETTINGS input_format_parquet_use_constant_column_optimization = ${optimization}, input_format_parquet_verify_checksums = 0,
                   input_format_null_as_default = 1, use_columns_cache = 0, input_format_parquet_filter_push_down = 0,
                   input_format_parquet_page_filter_push_down = $2, input_format_parquet_bloom_filter_push_down = $3,
                   input_format_parquet_dictionary_filter_push_down = $4, input_format_parquet_memory_high_watermark = 4294967296
        "
    done
}

echo "-- column index: without and with the optimization"
check "x = 150" 1 0 0
check "n = 150" 1 0 0
check "x = 5" 1 0 0
check "n = 0" 1 0 0
echo "-- bloom filter"
check "x = 150" 0 1 0
check "x = 5" 0 1 0
echo "-- dictionary filter"
check "x = 150" 0 0 1048576
check "x = 5" 0 0 1048576

echo "-- columns cache, a constant dictionary-encoded string without size statistics"
cp "${CUR_DIR}/data_parquet/row_group.parquet" "${WORKING_DIR}/strings.parquet"
# Only a file that has not been modified for a few seconds is cached.
touch -d "1 minute ago" "${WORKING_DIR}/strings.parquet"
for optimization in 0 1
do
    ${CLICKHOUSE_CLIENT} -q "
      SELECT col_str, count() FROM file('${WORKING_DIR}/strings.parquet', Parquet, 'col_str String') GROUP BY col_str ORDER BY col_str
      SETTINGS input_format_parquet_use_constant_column_optimization = ${optimization}, input_format_parquet_verify_checksums = 0,
               use_columns_cache = 1, enable_reads_from_columns_cache = 0, enable_writes_to_columns_cache = 1
    "
done

rm -rf "${WORKING_DIR}"
