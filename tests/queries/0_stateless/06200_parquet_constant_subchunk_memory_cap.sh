#!/usr/bin/env bash
# Tags: no-fasttest

# Constant pages alternate with pages that the next subgroup decodes. Checking headers past
# the decoded page used to leave enough extra memory that this query failed a memory cap the
# decode path still passed.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

WORKING_DIR="${CLICKHOUSE_USER_FILES_UNIQUE}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/alternating.parquet"

${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT if(intDiv(number, 100) % 2 = 0, 7, number)::Int64 AS a
  FROM numbers(1600000)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 1600000,
           output_format_parquet_data_page_size = 1, output_format_parquet_batch_size = 100,
           output_format_parquet_compression_method = 'none', output_format_parquet_write_bloom_filter = 0,
           output_format_parquet_max_dictionary_size = 0
"

read_sum()
{
    local extra_settings="$1"
    ${CLICKHOUSE_CLIENT} -q "
      SELECT sum(a) FROM file('${DATA_FILE}', Parquet, 'a Int64')
      SETTINGS
        max_threads = 1,
        input_format_parquet_max_block_size = 100,
        input_format_parquet_verify_checksums = 0,
        max_memory_usage = 12000000,
        ${extra_settings}
    "
}

echo "-- decode and constant subgroups both pass the same memory cap"
DECODE_SUM=$(read_sum "input_format_parquet_use_constant_column_optimization = 0")
TIER2_SUM=$(read_sum "input_format_parquet_use_column_index_for_constant_columns = 1")

if [ "$DECODE_SUM" != "$TIER2_SUM" ]; then
    echo "constant subgroups returned $TIER2_SUM, decode returned $DECODE_SUM"
    exit 1
fi

echo "$DECODE_SUM"
echo "$TIER2_SUM"
