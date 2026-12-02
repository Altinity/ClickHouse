#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel
# Tag no-fasttest: needs MinIO
# Tag no-parallel: uses global PAUSEABLE failpoints, which concurrent instances would share.

# `input_format_parquet_hedged_read_max_inflight` is a cap for the whole scan, not for each file
# it reads, and 0 means "no limit" (like `input_format_parquet_hedged_read_max_bytes`).
#
# The failpoints park the first primary read and the first hedge job in the IO thread pool. The parked
# hedge keeps its slot of the cap for as long as it is parked, so with a cap of 1 no other hedge may
# start in the scan, however many files it reads and however slow their reads are (the threshold of
# 1 ms makes almost every read slow). A cap per file would let each of the other files start its own.
# The test does not wait for a time to see that no other hedge starts: a third failpoint parks the first
# hedge job that the cap refuses, which is the event that the test waits for, and the number of the hedges
# is counted at that moment.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

FP_PRIMARY="parquet_prefetcher_primary_read_pause"
FP_HEDGE="parquet_prefetcher_hedge_job_pause"
FP_REFUSED="parquet_prefetcher_hedge_refused_pause"

DIR="${CLICKHOUSE_TEST_UNIQUE_NAME}"
Q="${CLICKHOUSE_TEST_UNIQUE_NAME}_"
ROWS_PER_FILE=40000
FILES=4

function cleanup()
{
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_PRIMARY" 2>/dev/null ||:
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_HEDGE" 2>/dev/null ||:
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_REFUSED" 2>/dev/null ||:
    wait 2>/dev/null ||:
}
trap cleanup EXIT

for i in $(seq 1 $FILES)
do
    ${CLICKHOUSE_CLIENT} -q "
      INSERT INTO FUNCTION s3(s3_conn, filename = '${DIR}/f_${i}.parquet', format = Parquet)
      SELECT
        number AS k,
        number % 1000 AS a,
        cityHash64(number) AS b,
        toString(number) AS s1,
        toString(number * 7) AS s2
      FROM numbers(${ROWS_PER_FILE})
      SETTINGS s3_truncate_on_insert = 1, output_format_parquet_row_group_size = 10000,
               output_format_parquet_compression_method = 'none'
    "
done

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

# Starts the query in the background. $2 is the cap.
# The IO pool has more threads than the query has reads, so that no read waits in the queue of the pool: the job
# of a hedge that waited behind the reads of the other files would take the slot after all of them were over,
# and nothing would be left to be refused.
function start_query()
{
    $CLICKHOUSE_CLIENT --query_id "${Q}$1" \
        --enable_parallel_replicas 0 --use_page_cache_for_object_storage 0 --use_page_cache_for_disks_without_file_cache 0 --max_threads $FILES --max_download_threads 64 --input_format_parquet_enable_row_group_prefetch 1 \
        --input_format_parquet_hedged_read_threshold_ms 1 --input_format_parquet_hedged_read_max_inflight "$2" -q "
        SELECT sum(k), sum(a), sum(b), sum(length(s1)), sum(length(s2))
        FROM s3(s3_conn, filename = '${DIR}/f_{1..${FILES}}.parquet', format = Parquet, structure = 'k UInt64, a UInt32, b UInt64, s1 String, s2 String')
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

echo "-- cap 1: a parked hedge holds the only slot of the whole query"
arm "$FP_PRIMARY" && arm "$FP_HEDGE" && arm "$FP_REFUSED" && {
    start_query_until_parked "$FP_PRIMARY" cap1 1
    wait_for_pause_or_fail "$FP_HEDGE"
    # The readers of the other files go on reading, and their reads are slower than the threshold: one of them
    # wants a hedge, and the cap refuses it, because the parked hedge holds the only slot. With a cap per file
    # the other files would hedge instead, and nothing would be refused.
    wait_for_pause_or_fail "$FP_REFUSED"
    echo "hedged reads while the only hedge is parked: $(hedged_reads_of_running_query "${Q}cap1")"
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_PRIMARY"
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_HEDGE"
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_REFUSED"
    finish_query cap1
}

echo "-- cap 0: no limit, the hedge delivers the data of a stalled read"
arm "$FP_PRIMARY" && {
    start_query_until_parked "$FP_PRIMARY" nocap 0
    all_rows=$((ROWS_PER_FILE * FILES))
    delivered=0
    for _ in $(seq 1 300)
    do
        rows=$($CLICKHOUSE_CLIENT --query "SELECT sum(read_rows) FROM system.processes WHERE query_id = '${Q}nocap'")
        [ "$rows" = "$all_rows" ] && { delivered=1; break; }
        sleep 0.2
    done
    [ "$delivered" = 1 ] && echo "all rows read while the primary read was parked" || { echo "FAIL: no hedge with max_inflight = 0"; failed=1; }
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_PRIMARY"
    finish_query nocap
}

[ "$failed" -eq 0 ] || exit 1
