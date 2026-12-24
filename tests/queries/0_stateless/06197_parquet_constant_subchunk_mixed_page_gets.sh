#!/usr/bin/env bash
# Tags: no-fasttest

# Each data page holds one value, and neighbouring pages differ. A subgroup that stays inside
# one page is constant, and a subgroup that crosses a page boundary still decodes that page.
# The constant-subgroup read must not turn those mixed pages into one remote GET per page.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

URL="http://localhost:11111/test/${CLICKHOUSE_TEST_UNIQUE_NAME}.parquet"

${CLICKHOUSE_LOCAL} -q "
  INSERT INTO FUNCTION s3('${URL}', 'test', 'testtest', 'Parquet', 'a Int64')
  SELECT intDiv(number, 131072)::Int64 FROM numbers(2621440)
  SETTINGS s3_truncate_on_insert = 1, output_format_parquet_row_group_size = 2621440,
           output_format_parquet_data_page_size = 1048576, output_format_parquet_batch_size = 131072,
           output_format_parquet_compression_method = 'none', output_format_parquet_write_bloom_filter = 0,
           output_format_parquet_max_dictionary_size = 0
"

echo "-- decode and constant subgroups return the same sum"
${CLICKHOUSE_LOCAL} -q "
  SELECT sum(a), count() FROM s3('${URL}', 'test', 'testtest', 'Parquet', 'a Int64')
  SETTINGS input_format_parquet_use_constant_column_optimization = 0, input_format_parquet_verify_checksums = 0
"
${CLICKHOUSE_LOCAL} -q "
  SELECT sum(a), count() FROM s3('${URL}', 'test', 'testtest', 'Parquet', 'a Int64')
  SETTINGS input_format_parquet_use_column_index_for_constant_columns = 1,
           input_format_parquet_max_block_size = 10000, input_format_parquet_verify_checksums = 0
"

s3_gets()
{
    local extra_settings="$1"
    ${CLICKHOUSE_LOCAL} --print-profile-events --profile-events-delay-ms=-1 -q "
      SELECT sum(a), count() FROM s3('${URL}', 'test', 'testtest', 'Parquet', 'a Int64')
      SETTINGS
        max_threads = 1,
        enable_filesystem_cache = 0,
        use_page_cache_for_object_storage = 0,
        read_through_distributed_cache = 0,
        remote_filesystem_read_prefetch = 0,
        input_format_parquet_footer_read_size = 8,
        input_format_parquet_verify_checksums = 0,
        ${extra_settings}
    " 2>&1 | awk '
      $0 ~ /S3GetObject:/ { gets += $(NF-1) }
      $1 == "24903680" && $2 == "2621440" { rows = 1 }
      END {
        if (rows != 1) exit 2
        print gets + 0
      }
    '
}

DECODE_GETS=$(s3_gets "input_format_parquet_use_constant_column_optimization = 0") \
  || { echo "decode path GET count failed"; exit 1; }
TIER2_GETS=$(s3_gets "input_format_parquet_use_column_index_for_constant_columns = 1, input_format_parquet_max_block_size = 10000") \
  || { echo "constant subgroup GET count failed"; exit 1; }

# 20 mixed pages. One extra GET per page would put the constant-subgroup path far above decode.
if [ "$TIER2_GETS" -ge $((DECODE_GETS + 10)) ]; then
  echo "constant subgroups used too many S3 GETs: $TIER2_GETS vs decode $DECODE_GETS"
  exit 1
fi

echo "-- constant subgroups counted"
${CLICKHOUSE_CLIENT} --query_id="${CLICKHOUSE_TEST_UNIQUE_NAME}_mixed" -q "
  SELECT sum(a) FROM s3('${URL}', 'test', 'testtest', 'Parquet', 'a Int64')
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

echo OK
