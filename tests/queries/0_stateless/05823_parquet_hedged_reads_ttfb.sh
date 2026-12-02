#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel
# Tag no-fasttest: needs MinIO
# Tag no-parallel: uses a global PAUSEABLE failpoint, which concurrent instances would share.

# `input_format_parquet_hedged_read_ttfb_threshold_ms` hedges a read only if its first byte does not
# arrive in time. A transfer that has started and then stalls must not be hedged by it, while the
# total-time threshold `input_format_parquet_hedged_read_threshold_ms` does hedge it.
#
# The failpoint `parquet_prefetcher_hedge_skipped_pause` is reached by the consumer that has decided not to hedge the
# transfer, because its first byte has arrived. It makes the decision observable, so no time has to be waited out.
#
# The failpoint `parquet_prefetcher_primary_after_first_byte_pause` parks the first primary read in the
# IO thread pool right after its first byte has been reported. A parked job keeps the thread of the
# file reader's IO pool, so the query itself cannot finish until the failpoint is released.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

FP="parquet_prefetcher_primary_after_first_byte_pause"
FP_SKIPPED="parquet_prefetcher_hedge_skipped_pause"

FILE="${CLICKHOUSE_TEST_UNIQUE_NAME}/hedged_ttfb.parquet"
Q="${CLICKHOUSE_TEST_UNIQUE_NAME}_"
ROWS=40000

function cleanup()
{
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP" 2>/dev/null ||:
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_SKIPPED" 2>/dev/null ||:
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
# bounded here, and given up as soon as the query (`QPID`, started by start_query) is gone, or after 120
# seconds: it must not hang the test until the test runner kills it.
# Returns 0 when a thread is parked, 2 when the query has ended without reaching the failpoint (see
# start_query_until_parked), 1 for any other failure (reported).
function wait_for_pause()
{
    $CLICKHOUSE_CLIENT --query "SYSTEM WAIT FAILPOINT $1 PAUSE" &
    local waiter=$!
    local deadline=$((SECONDS + 120))
    while kill -0 "$waiter" 2>/dev/null
    do
        if ! kill -0 "$QPID" 2>/dev/null
        then
            kill "$waiter" 2>/dev/null
            wait "$waiter" 2>/dev/null ||:
            return 2
        fi
        if [ "$SECONDS" -ge "$deadline" ]
        then
            kill "$waiter" 2>/dev/null
            wait "$waiter" 2>/dev/null ||:
            echo "failpoint $1 was not reached in 120 seconds"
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

# Starts the query in the background. $2 is the name of the threshold setting, and $3 its value (100 ms by default).
function start_query()
{
    $CLICKHOUSE_CLIENT --query_id "${Q}$1" \
        --enable_parallel_replicas 0 --use_page_cache_for_object_storage 0 --use_page_cache_for_disks_without_file_cache 0 --max_download_threads 4 --input_format_parquet_enable_row_group_prefetch 1 \
        --"$2" "${3:-100}" -q "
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

# Starts the query (the arguments are the ones of start_query) and waits until it is parked at the failpoint $1.
# A task that no IO thread has started yet is run by the consumer itself, in its own thread, which is not
# the stalled read of the IO pool that the failpoint stands for. If the consumers win all the tasks of a query
# (the IO pool has just started, the machine is busy), the query ends without reaching the failpoint, and
# is started again.
function start_query_until_parked()
{
    local failpoint=$1
    shift
    local name=$1
    local rc
    for _ in $(seq 1 30)
    do
        start_query "$@"
        wait_for_pause "$failpoint" && return 0
        rc=$?
        [ "$rc" -ne 2 ] && return "$rc"
        wait "$QPID" ||:
    done
    echo "failpoint $failpoint was not reached in 30 attempts, the last query said:"
    cat "${CLICKHOUSE_TMP}/${CLICKHOUSE_TEST_UNIQUE_NAME}_${name}.out"
    rm -f "${CLICKHOUSE_TMP}/${CLICKHOUSE_TEST_UNIQUE_NAME}_${name}.out"
    failed=1
    return 1
}

echo "-- ttfb threshold: the transfer stalls after the first byte, no hedge"
arm "$FP" && arm "$FP_SKIPPED" && {
    # The count below is of the whole query, so the threshold is large: a first byte that is slow only because the
    # machine is busy must not make another read of the query hedge.
    start_query_until_parked "$FP" ttfb input_format_parquet_hedged_read_ttfb_threshold_ms 1000
    # The consumer of the stalled transfer has decided not to hedge it. (The query cannot end before that: it is
    # waiting for the parked read.)
    wait_for_pause "$FP_SKIPPED" || { echo "the decision not to hedge was not reached"; failed=1; }
    echo "hedged reads while the transfer is stalled: $(hedged_reads_of_running_query "${Q}ttfb")"
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_SKIPPED"
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP"
    finish_query ttfb
}

echo "-- total threshold: the same stall is hedged and the hedge delivers the data"
arm "$FP" && {
    start_query_until_parked "$FP" total input_format_parquet_hedged_read_threshold_ms
    wait_for_all_rows "${Q}total" && echo "all rows read while the transfer was parked" || { echo "FAIL: the stalled read was not hedged"; failed=1; }
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP"
    finish_query total
}

${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log"

echo "-- hedged reads in the finished queries"
${CLICKHOUSE_CLIENT} -q "
  SELECT name, ok FROM
  (
    SELECT
      substring(query_id, length('${Q}') + 1) AS name,
      if(name = 'ttfb',
         ProfileEvents['ParquetPrefetcherHedgedReads'] = 0,
         ProfileEvents['ParquetPrefetcherHedgedReads'] > 0) AS ok,
      event_time_microseconds
    FROM system.query_log
    WHERE event_date >= yesterday() AND event_time >= now() - 600
      AND query_id LIKE '${Q}%' AND type = 'QueryFinish' AND current_database = currentDatabase()
    ORDER BY event_time_microseconds DESC LIMIT 1 BY name
  )
  ORDER BY name
"

[ "$failed" -eq 0 ] || exit 1
