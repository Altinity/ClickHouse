#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel
# Tag no-fasttest: needs MinIO
# Tag no-parallel: uses global PAUSEABLE failpoints, which concurrent instances would share.

# A hedged Parquet read races the primary read: the consumer takes whichever finishes first, and a
# slow hedge must not hold it back once the primary is done.
#
# Two failpoints replace timing:
#  - `parquet_prefetcher_primary_read_pause` parks the first primary read in the IO thread pool,
#    which stands for a stalled S3 GET;
#  - `parquet_prefetcher_hedge_job_pause` parks the first hedge job before it starts, which stands
#    for a hedge that is slow or waits for a free thread.
# A parked job keeps the thread of the file reader's IO pool, so the query itself cannot finish until
# the failpoints are released. That is why progress is judged by `read_rows` in `system.processes`:
# the consumers can only get all the rows if they got past the parked read.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

FP_PRIMARY="parquet_prefetcher_primary_read_pause"
FP_HEDGE="parquet_prefetcher_hedge_job_pause"

FILE="${CLICKHOUSE_TEST_UNIQUE_NAME}/hedged_race.parquet"
Q="${CLICKHOUSE_TEST_UNIQUE_NAME}_"
ROWS=40000

function cleanup()
{
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_PRIMARY" 2>/dev/null ||:
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_HEDGE" 2>/dev/null ||:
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

# Fail loudly if a failpoint is not available: a run that proceeds un-armed proves nothing.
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

# Starts the query in the background. The hedge threshold ($2, 50 ms by default) is short, so a parked read is hedged soon.
function start_query()
{
    $CLICKHOUSE_CLIENT --query_id "${Q}$1" \
        --enable_parallel_replicas 0 --use_page_cache_for_object_storage 0 --use_page_cache_for_disks_without_file_cache 0 --max_download_threads 4 --input_format_parquet_enable_row_group_prefetch 1 \
        --input_format_parquet_hedged_read_threshold_ms "${2:-50}" -q "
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

# Like wait_for_pause, for a failpoint that must be reached by a query that has already been parked once.
function wait_for_pause_or_fail()
{
    local rc
    wait_for_pause "$1" && return 0
    rc=$?
    [ "$rc" -eq 2 ] && { echo "failpoint $1 was not reached: the query has ended"; failed=1; }
    return "$rc"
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

echo "-- the primary read is stalled: the hedge delivers the data"
arm "$FP_PRIMARY" && {
    start_query_until_parked "$FP_PRIMARY" hedge_wins
    wait_for_all_rows "${Q}hedge_wins" && echo "all rows read while the primary read was parked" || { echo "FAIL: the hedge did not deliver the data"; failed=1; }
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_PRIMARY"
    finish_query hedge_wins
}

echo "-- the primary read is stalled, the hedge is slow too: the primary result is used when it arrives"
arm "$FP_PRIMARY" && arm "$FP_HEDGE" && {
    # The check below is of every read of the query, so the threshold is larger here: a read of another row group
    # whose primary is slow only because the machine is busy must not hedge and win.
    start_query_until_parked "$FP_PRIMARY" primary_wins 1000
    wait_for_pause_or_fail "$FP_HEDGE"
    # The hedge is parked and will not run. Release the primary read: its result must be enough.
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_PRIMARY"
    wait_for_all_rows "${Q}primary_wins" && echo "all rows read while the hedge job was parked" || { echo "FAIL: the consumer waited for the hedge"; failed=1; }
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_HEDGE"
    finish_query primary_wins
}

${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log"

echo "-- the hedge won only in the first case"
${CLICKHOUSE_CLIENT} -q "
  SELECT name, ok FROM
  (
    SELECT
      substring(query_id, length('${Q}') + 1) AS name,
      if(name = 'hedge_wins',
         ProfileEvents['ParquetPrefetcherHedgedWins'] > 0,
         ProfileEvents['ParquetPrefetcherHedgedWins'] = 0) AS ok,
      event_time_microseconds
    FROM system.query_log
    WHERE event_date >= yesterday() AND event_time >= now() - 600
      AND query_id LIKE '${Q}%' AND type = 'QueryFinish' AND current_database = currentDatabase()
    ORDER BY event_time_microseconds DESC LIMIT 1 BY name
  )
  ORDER BY name
"

[ "$failed" -eq 0 ] || exit 1
