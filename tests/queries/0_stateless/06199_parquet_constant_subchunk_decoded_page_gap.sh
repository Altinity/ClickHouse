#!/usr/bin/env bash
# Tags: no-fasttest

# Constant-only pages alternate with pages that a later subgroup decodes. The file is larger
# than the default remote seek size, and each decoded page is shorter than that seek size.
# A constant-subgroup header read must not download those decoded bodies and then read them
# again for decode.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

URL="http://localhost:11111/test/${CLICKHOUSE_TEST_UNIQUE_NAME}.parquet"

${CLICKHOUSE_LOCAL} -q "
  INSERT INTO FUNCTION s3('${URL}', 'test', 'testtest', 'Parquet', 'a Int64')
  SELECT if(intDiv(number, 100) % 2 = 0, 7, number)::Int64 FROM numbers(800000)
  SETTINGS s3_truncate_on_insert = 1, output_format_parquet_row_group_size = 800000,
           output_format_parquet_data_page_size = 1, output_format_parquet_batch_size = 100,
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
           input_format_parquet_max_block_size = 100, input_format_parquet_verify_checksums = 0
"

s3_reads()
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
      $0 ~ /S3GetObject:/ { gets += $(NF-1) }
      $1 == "160022600000" && $2 == "800000" { rows = 1 }
      END {
        if (rows != 1) exit 2
        print bytes + 0, gets + 0
      }
    '
}

DECODE_READS=$(s3_reads "input_format_parquet_use_constant_column_optimization = 0") \
  || { echo "decode path read count failed"; exit 1; }
TIER2_READS=$(s3_reads "input_format_parquet_use_column_index_for_constant_columns = 1, input_format_parquet_max_block_size = 100") \
  || { echo "constant subgroup read count failed"; exit 1; }
read -r DECODE_BYTES DECODE_GETS <<< "$DECODE_READS"
read -r TIER2_BYTES TIER2_GETS <<< "$TIER2_READS"

# 800000 Int64 rows are about 6.4 MiB, above the remote seek size. Reading each decoded page
# twice puts the constant-subgroup path near twice the decode byte count. Isolating every
# constant page from the decoded page beside it turns the same read into one GET per page.
if [ "$DECODE_BYTES" -lt 6000000 ]; then
  echo "decode path read too few bytes: $DECODE_BYTES"
  exit 1
fi
if [ "$TIER2_BYTES" -ge $((DECODE_BYTES + DECODE_BYTES / 4)) ]; then
  echo "constant subgroups downloaded decoded pages twice: $TIER2_BYTES vs decode $DECODE_BYTES"
  exit 1
fi
if [ "$TIER2_GETS" -ge $((DECODE_GETS + 10)) ]; then
  echo "constant subgroups used too many S3 GETs: $TIER2_GETS vs decode $DECODE_GETS"
  exit 1
fi

echo OK
