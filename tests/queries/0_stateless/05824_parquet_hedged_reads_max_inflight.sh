#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel
# Tag no-fasttest: needs MinIO
# Tag no-parallel: uses global PAUSEABLE failpoints, which concurrent instances would share.

# `input_format_parquet_hedged_read_max_inflight` is a cap for the whole scan, not for each file
# it reads, and 0 means "no limit" (like `input_format_parquet_hedged_read_max_bytes`).
#
# The failpoints park the primary reads (all of them, or only the first one, as each case needs) and the first
# hedge job in the IO thread pool. The parked
# hedge keeps its slot of the cap for as long as it is parked, so with a cap of 1 no other hedge may
# start in the scan, however many files it reads and however slow their reads are (the threshold of
# 1 ms makes almost every read slow). A cap per file would let each of the other files start its own.
# The test does not wait for a time to see that no other hedge starts: a third failpoint parks the first
# hedge job that the cap refuses, which is the event that the test waits for, and the number of the hedges
# is counted at that moment.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh
# shellcheck source=./05815_parquet_hedged_reads.lib
. "$CUR_DIR"/05815_parquet_hedged_reads.lib

FP_PRIMARY="parquet_prefetcher_primary_read_pause"
FP_HEDGE="parquet_prefetcher_hedge_job_pause"
FP_REFUSED="parquet_prefetcher_hedge_refused_pause"
FP_STALL="parquet_prefetcher_primary_read_stall_pause"

DIR="${CLICKHOUSE_TEST_UNIQUE_NAME}"
Q="${CLICKHOUSE_TEST_UNIQUE_NAME}_"
ROWS_PER_FILE=40000
FILES=4
ROWS=$((ROWS_PER_FILE * FILES))

function cleanup()
{
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_PRIMARY" 2>/dev/null ||:
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_HEDGE" 2>/dev/null ||:
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_REFUSED" 2>/dev/null ||:
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_STALL" 2>/dev/null ||:
    wait 2>/dev/null ||:
}
trap cleanup EXIT

for i in $(seq 1 $FILES)
do
    write_parquet_file "${DIR}/f_${i}.parquet" "$ROWS_PER_FILE"
done

failed=0

# Starts the query in the background. $2 is the cap.
# The IO pool has more threads than the query has reads, so that no read waits in the queue of the pool: the job
# of a hedge that waited behind the reads of the other files would take the slot after all of them were over,
# and nothing would be left to be refused.
function start_query()
{
    $CLICKHOUSE_CLIENT --query_id "${Q}$1" \
        --enable_parallel_replicas 0 --use_page_cache_for_object_storage 0 --use_page_cache_for_disks_without_file_cache 0 --max_threads $FILES --max_download_threads 64 --input_format_parquet_enable_row_group_prefetch 1 \
        --input_format_parquet_hedged_read_ttfb_threshold_ms 1 --input_format_parquet_hedged_read_max_inflight "$2" -q "
        SELECT sum(k), sum(a), sum(b), sum(length(s1)), sum(length(s2))
        FROM s3(s3_conn, filename = '${DIR}/f_{1..${FILES}}.parquet', format = Parquet, structure = 'k UInt64, a UInt32, b UInt64, s1 String, s2 String')
    " > "${CLICKHOUSE_TMP}/${CLICKHOUSE_TEST_UNIQUE_NAME}_$1.out" 2>&1 &
    QPID=$!
}

echo "-- cap 1: a parked hedge holds the only slot of the whole query"
# Every primary read of the IO pool is parked, so the consumers of all the files wait for a read that is slower than
# the threshold, and all of them want a hedge. The first hedge job is parked holding the only slot, and the cap
# refuses the next one. With a cap per file the other files would hedge instead, and nothing would be refused.
# A consumer runs a task itself if no IO thread has started it yet (the IO pool has just started, the machine is
# busy). If that happens to the consumers of all the files but one, no second hedge is ever wanted, and the attempt
# is made again: a refusal that is not reached within the limit does not fail the test, the last attempt does.
cap1_done=0
for attempt in $(seq 1 15)
do
    arm "$FP_STALL" && arm "$FP_HEDGE" && arm "$FP_REFUSED" || break
    start_query_until_parked "$FP_STALL" cap1 1 || break
    wait_for_pause_or_fail "$FP_HEDGE" || break
    wait_for_pause "$FP_REFUSED" 6 && rc=0 || rc=$?
    if [ "$rc" -eq 0 ]
    then
        echo "hedged reads while the only hedge is parked: $(hedged_reads_of_running_query "${Q}cap1")"
        $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_STALL"
        $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_HEDGE"
        $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_REFUSED"
        finish_query cap1
        cap1_done=1
        break
    fi
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_STALL"
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_HEDGE"
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_REFUSED"
    wait "$QPID" ||:
    rm -f "${CLICKHOUSE_TMP}/${CLICKHOUSE_TEST_UNIQUE_NAME}_cap1.out"
    # 3 is the limit passed to wait_for_pause. 1 has been reported already, and 2 means that the query has ended.
    if [ "$rc" -ne 3 ]
    then
        [ "$rc" -eq 2 ] && { echo "failpoint $FP_REFUSED was not reached: the query has ended"; failed=1; }
        failed=1
        break
    fi
done
if [ "$cap1_done" -eq 0 ] && [ "$failed" -eq 0 ]
then
    echo "failpoint $FP_REFUSED was not reached in 15 attempts"
    failed=1
fi

echo "-- cap 0: no limit, the hedge delivers the data of a stalled read"
arm "$FP_PRIMARY" && {
    start_query_until_parked "$FP_PRIMARY" nocap 0
    wait_for_all_rows "${Q}nocap" && echo "all rows read while the primary read was parked" || { echo "FAIL: no hedge with max_inflight = 0"; failed=1; }
    $CLICKHOUSE_CLIENT --query "SYSTEM DISABLE FAILPOINT $FP_PRIMARY"
    finish_query nocap
}

[ "$failed" -eq 0 ] || exit 1
