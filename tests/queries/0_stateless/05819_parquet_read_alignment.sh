#!/usr/bin/env bash
# Tags: no-fasttest

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

USER_FILES_PATH=$($CLICKHOUSE_CLIENT_BINARY --query "select _path,_file from file('nonexist.txt', 'CSV', 'val1 char')" 2>&1 | grep Exception | awk '{gsub("/nonexist.txt","",$9); print $9}')
WORKING_DIR="${USER_FILES_PATH}/${CLICKHOUSE_TEST_UNIQUE_NAME}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/alignment.parquet"

# `input_format_parquet_read_alignment_bytes` must keep every coalesced read task (a task that covers more than one
# requested range) inside one window of the fixed grid, and must not change the result. A task made of a single
# requested range larger than the window may still cross a boundary, it is not coalescing.
# The tasks are read from the `Read task` test-level log lines of the Parquet v3 prefetcher.

# 200000 rows, 20000 rows per row group => 10 row groups with 8 neighbouring column chunks each, so that the
# prefetcher coalesces the chunks of a row group into shared read tasks.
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
GUARD_MIN=65536
# The large local-file seek threshold lets the prefetcher coalesce neighbouring column chunks.
COMMON="input_format_parquet_use_native_reader_v3 = 1, input_format_parquet_local_file_min_bytes_for_seek = 1048576, max_threads = 4"

run()
{
    ${CLICKHOUSE_CLIENT} --query_id="${CLICKHOUSE_TEST_UNIQUE_NAME}_$1" --send_logs_level=test -q "
      SELECT sum(k), sum(a), sum(b), sum(length(s1)), sum(length(s2)), sum(toUInt64(d)), sum(length(e)), sum(f)
      FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}')
      SETTINGS ${COMMON}, $2
    " 2> "${WORKING_DIR}/$1.log"
}

# Prints: the number of tasks that cover more than one requested range, and how many of them cross a multiple of
# ${STRIDE}. (The third number is for the checks of the guard, see count_fragments.)
count_tasks()
{
    awk -v stride=${STRIDE} '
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
      END { print multi + 0, crossing + 0 }' "${WORKING_DIR}/$1.log"
}

# Prints the number of tasks that are shorter than $2 bytes and are followed by another task closer than
# the seek threshold: the fragment that a cut leaves before the next task. (The task that ends the data is
# followed by the tasks of the metadata far after it.) The anti-fragmentation guard must not leave such a
# fragment: the cut that does is skipped.
count_fragments()
{
    awk '
      /ParquetPrefetcher.*Read task: / {
        match($0, /offset=[0-9]+/);  offset = substr($0, RSTART + 7, RLENGTH - 7) + 0;
        match($0, /length=[0-9]+/);  length_ = substr($0, RSTART + 7, RLENGTH - 7) + 0;
        print offset, length_
      }' "${WORKING_DIR}/$1.log" \
    | sort -n \
    | awk -v min_part="$2" 'NR > 1 && $1 >= prev_end && $1 - prev_end < 1048576 && prev_length < min_part { n += 1 } { prev_end = $1 + $2; prev_length = $2 } END { print n + 0 }'
}

echo "-- read alignment off (default)"
run off "input_format_parquet_read_alignment_bytes = 0"
echo "-- aligned to a fixed grid: same result"
run aligned "input_format_parquet_read_alignment_bytes = ${STRIDE}, input_format_parquet_read_alignment_min_bytes = 1"
echo "-- aligned with a minimum that lets a short part straddle: same result"
run guarded "input_format_parquet_read_alignment_bytes = ${STRIDE}, input_format_parquet_read_alignment_min_bytes = ${GUARD_MIN}"
echo "-- aligned, but the part before the boundary is smaller than the minimum: same result"
run small "input_format_parquet_read_alignment_bytes = ${STRIDE}, input_format_parquet_read_alignment_min_bytes = 1048576"

echo "-- read alignment engages only when enabled, and the minimum size guard skips it"
${CLICKHOUSE_CLIENT} -q "
  SYSTEM FLUSH LOGS query_log;
  SELECT
    substring(query_id, length('${CLICKHOUSE_TEST_UNIQUE_NAME}_') + 1) AS name,
    multiIf(
      name = 'off', ProfileEvents['ParquetPrefetcherPartAlignedTasks'] = 0 AND ProfileEvents['ParquetPrefetcherAlignmentSkippedSmall'] = 0,
      name = 'aligned', ProfileEvents['ParquetPrefetcherPartAlignedTasks'] > 0 AND ProfileEvents['ParquetPrefetcherAlignmentSkippedSmall'] = 0,
      name = 'guarded', ProfileEvents['ParquetPrefetcherPartAlignedTasks'] > 0,
      ProfileEvents['ParquetPrefetcherPartAlignedTasks'] = 0 AND ProfileEvents['ParquetPrefetcherAlignmentSkippedSmall'] > 0) AS ok
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND query_id LIKE '${CLICKHOUSE_TEST_UNIQUE_NAME}_%' AND type = 'QueryFinish' AND current_database = currentDatabase()
  ORDER BY name
"

# The control: without alignment, coalesced tasks do cross the multiples of the stride, so the check can fail.
read -r multi crossing < <(count_tasks off)
echo "-- off: coalescing happens and crosses the grid"
[ "$multi" -gt 0 ] && [ "$crossing" -gt 0 ] && echo "ok" || echo "fail: multi=$multi crossing=$crossing"

read -r multi crossing < <(count_tasks aligned)
echo "-- aligned: coalescing still happens, no coalesced task crosses the grid"
[ "$multi" -gt 0 ] && [ "$crossing" -eq 0 ] && echo "ok" || echo "fail: multi=$multi crossing=$crossing"

# The control: when every pair is cut, the fragments before the cuts are short.
echo "-- aligned: the cuts leave fragments shorter than the minimum"
fragments=$(count_fragments aligned ${GUARD_MIN})
[ "$fragments" -gt 0 ] && echo "ok" || echo "fail: fragments=$fragments"

# A fragment that a cut leaves may be a run of several neighbouring ranges: the guard has to measure the whole run,
# not only the range before the cut.
echo "-- guarded: no cut leaves a fragment shorter than the minimum"
fragments=$(count_fragments guarded ${GUARD_MIN})
[ "$fragments" -eq 0 ] && echo "ok" || echo "fail: fragments=$fragments"

rm -rf "${WORKING_DIR}"
