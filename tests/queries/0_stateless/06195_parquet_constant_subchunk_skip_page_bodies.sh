#!/usr/bin/env bash
# Tags: no-fasttest

# Two uncompressed constant pages, each larger than the default remote seek plus a 16 KiB header
# prefix, fit in one default read task. A remote read of those pages must skip the bodies.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

URL="http://localhost:11111/test/${CLICKHOUSE_TEST_UNIQUE_NAME}.parquet"

${CLICKHOUSE_LOCAL} -q "
  INSERT INTO FUNCTION s3('${URL}', 'test', 'testtest', 'Parquet', 'a Int64')
  SELECT intDiv(number, 600000)::Int64 FROM numbers(1200000)
  SETTINGS s3_truncate_on_insert = 1, output_format_parquet_row_group_size = 1200000,
           output_format_parquet_data_page_size = 1, output_format_parquet_batch_size = 600000,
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
           input_format_parquet_max_block_size = 100000, input_format_parquet_verify_checksums = 0
"

s3_bytes()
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
      $0 ~ /ReadBufferFromS3Bytes:/ { bytes += $(NF-1) }
      $1 == "600000" && $2 == "1200000" { rows = 1 }
      END {
        if (rows != 1) exit 2
        print bytes + 0
      }
    '
}

DECODE_BYTES=$(s3_bytes "input_format_parquet_use_constant_column_optimization = 0") \
  || { echo "decode path byte count failed"; exit 1; }
TIER2_BYTES=$(s3_bytes "input_format_parquet_use_column_index_for_constant_columns = 1, input_format_parquet_max_block_size = 100000") \
  || { echo "constant subgroup byte count failed"; exit 1; }

# Each page is about 4.8 MiB, so a full decode reads both bodies. Header prefixes are 16 KiB.
if [ "$DECODE_BYTES" -lt 8000000 ]; then
  echo "decode path read too few bytes: $DECODE_BYTES"
  exit 1
fi
if [ "$TIER2_BYTES" -ge $((DECODE_BYTES / 4)) ]; then
  echo "constant subgroups still downloaded page bodies: $TIER2_BYTES vs decode $DECODE_BYTES"
  exit 1
fi

echo OK
