#!/usr/bin/env bash
# Tags: no-fasttest
# Tag no-fasttest: needs MinIO

# Hedged reads: if a read the Parquet reader is blocked on does not finish (or does not receive its first byte)
# within a threshold, the reader issues a duplicate read of the same range and uses the one that returns first.
# The results must not change, and the hedges must be bounded by the size and concurrency caps.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

FILE="${CLICKHOUSE_TEST_UNIQUE_NAME}/hedged.parquet"
Q="${CLICKHOUSE_TEST_UNIQUE_NAME}_"

# Several row groups with neighbouring column chunks, so that the reader issues a number of read tasks.
${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION s3(s3_conn, filename = '${FILE}', format = Parquet)
  SELECT
    number AS k,
    number % 1000 AS a,
    cityHash64(number) AS b,
    toString(number) AS s1,
    toString(number * 7) AS s2
  FROM numbers(40000)
  SETTINGS s3_truncate_on_insert = 1, output_format_parquet_row_group_size = 10000,
           output_format_parquet_compression_method = 'none'
"

run()
{
    ${CLICKHOUSE_CLIENT} --query_id="${Q}$1" -q "
      SELECT sum(k), sum(a), sum(b), sum(length(s1)), sum(length(s2))
      FROM s3(s3_conn, filename = '${FILE}', format = Parquet, structure = 'k UInt64, a UInt32, b UInt64, s1 String, s2 String')
      SETTINGS $2
    "
}

echo "-- hedging off (default)"
run off "input_format_parquet_hedged_read_threshold_ms = 0"
echo "-- hedge when the whole read exceeds the threshold: same result"
run total "input_format_parquet_hedged_read_threshold_ms = 1"
echo "-- hedge when the first byte does not arrive in time (it usually arrives in time here): same result"
run ttfb "input_format_parquet_hedged_read_ttfb_threshold_ms = 1"
echo "-- reads larger than the size cap are not hedged: same result"
run capped "input_format_parquet_hedged_read_threshold_ms = 1, input_format_parquet_hedged_read_max_bytes = 1"
echo "-- no limit on concurrent hedges (max_inflight = 0): same result"
run unlimited "input_format_parquet_hedged_read_threshold_ms = 1, input_format_parquet_hedged_read_max_inflight = 0"

${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log"

# With parallel replicas, `s3` is rewritten to `s3Cluster` and the files are read by secondary queries,
# which run with `current_database = 'default'`, so the events are summed over `initial_query_id`.
# Whether a hedge is issued when it is allowed depends on the timing (a read can finish before the threshold), so
# only the cases where it must not be issued are asserted here. `05821_parquet_hedged_reads_race` and
# `05824_parquet_hedged_reads_max_inflight` stall a read to make a hedge certain.
echo "-- hedged reads are not issued when off or over the size cap, and a hedge never wins more often than it is issued"
${CLICKHOUSE_CLIENT} -q "
  SELECT
    substring(initial_query_id, length('${Q}') + 1) AS name,
    if(name IN ('off', 'capped'),
      sum(ProfileEvents['ParquetPrefetcherHedgedReads']) = 0,
      sum(ProfileEvents['ParquetPrefetcherHedgedWins']) <= sum(ProfileEvents['ParquetPrefetcherHedgedReads'])) AS ok
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND initial_query_id LIKE '${Q}%' AND type = 'QueryFinish'
    AND (current_database = currentDatabase() OR NOT is_initial_query)
  GROUP BY name
  ORDER BY name
"
