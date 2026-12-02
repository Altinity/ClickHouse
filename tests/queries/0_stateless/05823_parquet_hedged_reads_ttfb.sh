#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel
# Tag no-fasttest: needs MinIO
# Tag no-parallel: uses a global PAUSEABLE failpoint, which concurrent instances would share.

# `input_format_parquet_hedged_read_ttfb_threshold_ms` hedges a read only if its first byte does not
# arrive in time. A transfer that has started and then stalls must not be hedged by it, while the
# total-time threshold `input_format_parquet_hedged_read_threshold_ms` does hedge it.
#
# The failpoint `parquet_prefetcher_primary_after_first_byte_pause` parks the first primary read in the
# IO thread pool right after its first byte has been reported. A parked job keeps the thread of the
# file reader's IO pool, so the query itself cannot finish until the failpoint is released.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

FP="parquet_prefetcher_primary_after_first_byte_pause"

FILE="${CLICKHOUSE_TEST_UNIQUE_NAME}/hedged_ttfb.parquet"
Q="${CLICKHOUSE_TEST_UNIQUE_NAME}_"
ROWS=40000

function cleanup()
{
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP" 2>/dev/null ||:
    wait 2>/dev/null ||:
}
trap cleanup EXIT

${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION s3(s3_conn, filename = '${FILE}', format = Parquet)
  SELECT
    number AS k,
    number % 1000 AS a,
    cityHash64(number) AS b,
    toString(number) AS s1,
    toString(number * 7) AS s2
  FROM numbers(${ROWS})
  SETTINGS s3_truncate_on_insert = 1, output_format_parquet_row_group_size = 10000,
           output_format_parquet_compression_method = 'none'
"

failed=0

function arm()
{
    if ! $CLICKHOUSE_CLIENT --query "SYSTEM ENABLE FAILPOINT $1"; then
        echo "cannot arm failpoint $1"
        failed=1
        return 1
    fi
}

# Waits until a thread is parked at the failpoint. `SYSTEM WAIT FAILPOINT` itself has no timeout, so it is
# bounded here, and given up as soon as the query (`QPID`, started by start_query) is gone: a failpoint that
# is never reached (the query failed, or every read ran in a consumer thread instead of the IO pool) must
# fail the test, not hang it until the test runner kills it.
function wait_for_pause()
{
    $CLICKHOUSE_CLIENT --query "SYSTEM WAIT FAILPOINT $1 PAUSE" &
    local waiter=$!
    local deadline=$((SECONDS + 120))
    while kill -0 "$waiter" 2>/dev/null
    do
        if ! kill -0 "$QPID" 2>/dev/null || [ "$SECONDS" -ge "$deadline" ]
        then
            kill "$waiter" 2>/dev/null
            wait "$waiter" 2>/dev/null ||:
            echo "failpoint $1 was not reached: the query has ended, or 120 seconds have passed"
            failed=1
            return 1
        fi
        sleep 0.1
    done
    if ! wait "$waiter"
    then
        echo "wait for failpoint $1 failed"
        failed=1
        return 1
    fi
}

function hedged_reads_of_running_query()
{
    $CLICKHOUSE_CLIENT --query "SELECT sum(ProfileEvents['ParquetPrefetcherHedgedReads']) FROM system.processes WHERE query_id = '$1'"
}

# Waits until the query has read all the rows.
function wait_for_all_rows()
{
    for _ in $(seq 1 300)
    do
        rows=$($CLICKHOUSE_CLIENT --query "SELECT sum(read_rows) FROM system.processes WHERE query_id = '$1'")
        [ "$rows" = "$ROWS" ] && return 0
        sleep 0.2
    done
    return 1
}

# Starts the query in the background. $2 is the name of the setting with the 100 ms threshold.
function start_query()
{
    $CLICKHOUSE_CLIENT --query_id "${Q}$1" \
        --enable_parallel_replicas 0 --max_download_threads 4 --input_format_parquet_enable_row_group_prefetch 1 \
        --"$2" 100 -q "
        SELECT sum(k), sum(a), sum(b), sum(length(s1)), sum(length(s2))
        FROM s3(s3_conn, filename = '${FILE}', format = Parquet, structure = 'k UInt64, a UInt32, b UInt64, s1 String, s2 String')
    " > "${CLICKHOUSE_TMP}/${CLICKHOUSE_TEST_UNIQUE_NAME}_$1.out" 2>&1 &
    QPID=$!
}

function finish_query()
{
    wait "$QPID" || { echo "query $1 failed"; failed=1; }
    cat "${CLICKHOUSE_TMP}/${CLICKHOUSE_TEST_UNIQUE_NAME}_$1.out"
    rm -f "${CLICKHOUSE_TMP}/${CLICKHOUSE_TEST_UNIQUE_NAME}_$1.out"
}

echo "-- ttfb threshold: the transfer stalls after the first byte, no hedge"
arm "$FP" && {
    start_query ttfb input_format_parquet_hedged_read_ttfb_threshold_ms
    wait_for_pause "$FP"
    # Ten times the threshold: a hedge, if there were one, would have been issued long ago.
    sleep 1
    echo "hedged reads while the transfer is stalled: $(hedged_reads_of_running_query "${Q}ttfb")"
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP"
    finish_query ttfb
}

echo "-- total threshold: the same stall is hedged and the hedge delivers the data"
arm "$FP" && {
    start_query total input_format_parquet_hedged_read_threshold_ms
    wait_for_pause "$FP"
    wait_for_all_rows "${Q}total" && echo "all rows read while the transfer was parked" || { echo "FAIL: the stalled read was not hedged"; failed=1; }
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP"
    finish_query total
}

${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log"

echo "-- hedged reads in the finished queries"
${CLICKHOUSE_CLIENT} -q "
  SELECT
    substring(query_id, length('${Q}') + 1) AS name,
    if(name = 'ttfb',
       ProfileEvents['ParquetPrefetcherHedgedReads'] = 0,
       ProfileEvents['ParquetPrefetcherHedgedReads'] > 0) AS ok
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND query_id LIKE '${Q}%' AND type = 'QueryFinish' AND current_database = currentDatabase()
  ORDER BY name
"

[ "$failed" -eq 0 ] || exit 1
