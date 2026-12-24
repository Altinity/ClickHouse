#!/usr/bin/env bash
# Tags: no-fasttest, no-random-settings

# Constant-subgroup reads split upcoming pages a window at a time and release finished pages.
# Constant-only scans also publish those page-buffer frees before the next allocation. Both
# paths must stay within memory caps the decode path passes. The alternating cap is the same
# 12000000 used by the earlier memory-cap test: on the stateless server the decode path itself
# exceeds 9000000 and 10000000.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

WORKING_DIR="${CLICKHOUSE_USER_FILES_UNIQUE}"
mkdir -p "${WORKING_DIR}"
CONST_FILE="${WORKING_DIR}/constant_pages.parquet"
ALT_FILE="${WORKING_DIR}/alternating_pages.parquet"

${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${CONST_FILE}', Parquet)
  SELECT intDiv(number, 100)::Int64 AS a
  FROM numbers(2621440)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 2621440,
           output_format_parquet_data_page_size = 1, output_format_parquet_batch_size = 100,
           output_format_parquet_compression_method = 'none', output_format_parquet_write_bloom_filter = 0,
           output_format_parquet_max_dictionary_size = 0
"

${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${ALT_FILE}', Parquet)
  SELECT if(intDiv(number, 100) % 2 = 0, 7, number)::Int64 AS a
  FROM numbers(1600000)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 1600000,
           output_format_parquet_data_page_size = 1, output_format_parquet_batch_size = 100,
           output_format_parquet_compression_method = 'none', output_format_parquet_write_bloom_filter = 0,
           output_format_parquet_max_dictionary_size = 0
"

read_sum()
{
    local data_file="$1"
    local memory_cap="$2"
    local extra_settings="$3"
    ${CLICKHOUSE_CLIENT} -q "
      SELECT sum(a) FROM file('${data_file}', Parquet, 'a Int64')
      SETTINGS
        max_threads = 1,
        input_format_parquet_max_block_size = 100,
        input_format_parquet_verify_checksums = 0,
        max_memory_usage = ${memory_cap},
        ${extra_settings}
    "
}

check_cap()
{
    local data_file="$1"
    local memory_cap="$2"
    local decode_sum
    local tier2_sum
    decode_sum=$(read_sum "$data_file" "$memory_cap" "input_format_parquet_use_constant_column_optimization = 0")
    tier2_sum=$(read_sum "$data_file" "$memory_cap" "input_format_parquet_use_column_index_for_constant_columns = 1")
    if [ "$decode_sum" != "$tier2_sum" ]; then
        echo "constant subgroups returned $tier2_sum, decode returned $decode_sum"
        exit 1
    fi
    echo "$decode_sum"
    echo "$tier2_sum"
}

echo "-- constant-only pages"
check_cap "$CONST_FILE" 20000000

echo "-- alternating constant and decoded pages"
check_cap "$ALT_FILE" 12000000
