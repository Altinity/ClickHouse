#!/usr/bin/env bash
# Tags: no-fasttest

# `input_format_parquet_read_alignment_bytes` must keep every coalesced read task (a task that covers more than one
# requested range) inside one window of the fixed grid. A task made of a single requested range larger than the
# window may still cross a boundary, it is not coalescing.
# The check reads the `Read task` test-level log lines of the Parquet v3 prefetcher.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

USER_FILES_PATH=$($CLICKHOUSE_CLIENT_BINARY --query "select _path,_file from file('nonexist.txt', 'CSV', 'val1 char')" 2>&1 | grep Exception | awk '{gsub("/nonexist.txt","",$9); print $9}')
WORKING_DIR="${USER_FILES_PATH}/${CLICKHOUSE_TEST_UNIQUE_NAME}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/alignment.parquet"

# 10 row groups with 8 neighbouring column chunks each, so that the prefetcher coalesces the chunks of a row group.
${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT
    number AS k,
    number % 1000 AS a,
    cityHash64(number) AS b,
    toString(number) AS s1,
    toString(number * 7) AS s2,
    number / 3 AS d,
    toString(cityHash64(number)) AS e,
    number * number AS f
  FROM numbers(200000)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 20000,
           output_format_parquet_compression_method = 'none'
"

STRUCTURE="k UInt64, a UInt32, b UInt64, s1 String, s2 String, d Float64, e String, f UInt64"
STRIDE=262144

# Prints: the number of tasks that cover more than one requested range, and how many of them cross a multiple
# of ${STRIDE}.
run()
{
    ${CLICKHOUSE_CLIENT} --send_logs_level=test -q "
      SELECT sum(k), sum(a), sum(b), sum(length(s1)), sum(length(s2)), sum(toUInt64(d)), sum(length(e)), sum(f)
      FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}')
      SETTINGS input_format_parquet_use_native_reader_v3 = 1, max_threads = 4,
        input_format_parquet_local_file_min_bytes_for_seek = 1048576, $1
      FORMAT Null
    " 2>&1 | awk -v stride=${STRIDE} '
      /ParquetPrefetcher.*Read task: / {
        match($0, /offset=[0-9]+/);  offset = substr($0, RSTART + 7, RLENGTH - 7) + 0;
        match($0, /length=[0-9]+/);  length_ = substr($0, RSTART + 7, RLENGTH - 7) + 0;
        match($0, /ranges=[0-9]+/);  ranges = substr($0, RSTART + 7, RLENGTH - 7) + 0;
        if (ranges > 1)
        {
          multi += 1;
          if (int(offset / stride) != int((offset + length_ - 1) / stride))
            crossing += 1;
        }
      }
      END { print multi + 0, crossing + 0 }'
}

# The control: without alignment, coalesced tasks do cross the multiples of the stride, so the check below can fail.
read -r multi crossing < <(run "input_format_parquet_read_alignment_bytes = 0")
echo "-- off: coalescing happens and crosses the grid"
[ "$multi" -gt 0 ] && [ "$crossing" -gt 0 ] && echo "ok" || echo "fail: multi=$multi crossing=$crossing"

read -r multi crossing < <(run "input_format_parquet_read_alignment_bytes = ${STRIDE}, input_format_parquet_read_alignment_min_bytes = 1")
echo "-- aligned: coalescing still happens, no coalesced task crosses the grid"
[ "$multi" -gt 0 ] && [ "$crossing" -eq 0 ] && echo "ok" || echo "fail: multi=$multi crossing=$crossing"

rm -rf "${WORKING_DIR}"
