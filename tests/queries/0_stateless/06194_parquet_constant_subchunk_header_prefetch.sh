#!/usr/bin/env bash
# Tags: no-fasttest

# Constant subgroups read page headers to check the Offset Index span.
# Those header reads must go through the prefetcher, so many small pages do not cost one S3 GET each.
# Large pages that no subgroup decodes must still skip the page body.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

WORKING_DIR="${CLICKHOUSE_USER_FILES_UNIQUE}"
mkdir -p "${WORKING_DIR}"
MIXED_FILE="${WORKING_DIR}/mixed.parquet"
URL="http://localhost:11111/test/${CLICKHOUSE_TEST_UNIQUE_NAME}.parquet"

# A page can hold two values, so a subgroup that covers only one value stays constant
# while a neighbouring subgroup decodes the shared page.
${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${MIXED_FILE}', Parquet)
  SELECT if(intDiv(number, 10000) % 2 = 0, 9, number)::Int64 AS m
  FROM numbers(80000)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 80000,
           output_format_parquet_compression_method = 'none', output_format_parquet_write_bloom_filter = 0,
           output_format_parquet_max_dictionary_size = 0
"

echo "-- mixed constant and decoded pages match a full decode"
${CLICKHOUSE_CLIENT} -q "
  SELECT sum(m), count() FROM file('${MIXED_FILE}', Parquet, 'm Int64')
  SETTINGS input_format_parquet_use_constant_column_optimization = 0, input_format_parquet_verify_checksums = 0
"
${CLICKHOUSE_CLIENT} -q "
  SELECT sum(m), count() FROM file('${MIXED_FILE}', Parquet, 'm Int64')
  SETTINGS input_format_parquet_use_column_index_for_constant_columns = 1,
           input_format_parquet_max_block_size = 10000, input_format_parquet_verify_checksums = 0
"

${CLICKHOUSE_LOCAL} -q "
  INSERT INTO FUNCTION s3('${URL}', 'test', 'testtest', 'Parquet', 'a Int64')
  SELECT intDiv(number, 10000)::Int64 FROM numbers(200000)
  SETTINGS s3_truncate_on_insert = 1, output_format_parquet_row_group_size = 200000,
           output_format_parquet_data_page_size = 1, output_format_parquet_batch_size = 100,
           output_format_parquet_compression_method = 'none', output_format_parquet_write_bloom_filter = 0,
           output_format_parquet_max_dictionary_size = 0
"

echo "-- constant subgroups read the same sum"
${CLICKHOUSE_LOCAL} -q "
  SELECT sum(a), count() FROM s3('${URL}', 'test', 'testtest', 'Parquet', 'a Int64')
  SETTINGS input_format_parquet_use_column_index_for_constant_columns = 1,
           input_format_parquet_max_block_size = 10000, input_format_parquet_verify_checksums = 0
"

GETS=$(${CLICKHOUSE_LOCAL} --print-profile-events --profile-events-delay-ms=-1 -q "
  SELECT sum(a), count() FROM s3('${URL}', 'test', 'testtest', 'Parquet', 'a Int64')
  SETTINGS
    max_threads = 1,
    enable_filesystem_cache = 0,
    use_page_cache_for_object_storage = 0,
    read_through_distributed_cache = 0,
    remote_filesystem_read_prefetch = 0,
    input_format_parquet_footer_read_size = 8,
    input_format_parquet_verify_checksums = 0,
    input_format_parquet_use_column_index_for_constant_columns = 1,
    input_format_parquet_max_block_size = 10000
" 2>&1 | awk '
  $0 ~ /S3GetObject:/ { gets += $(NF-1) }
  $1 == "1900000" && $2 == "200000" { rows = 1 }
  END {
    if (rows != 1) exit 2
    print gets + 0
  }
') || { echo "header prefetch GET count failed"; exit 1; }

# 200000 rows in pages of 100 is 2000 pages. One GET per page would be far above this bound.
if [ "$GETS" -ge 100 ]; then
  echo "constant subgroup header reads used too many S3 GETs: $GETS"
  exit 1
fi

echo OK
