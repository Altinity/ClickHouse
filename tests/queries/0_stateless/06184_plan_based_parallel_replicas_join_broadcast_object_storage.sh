#!/usr/bin/env bash
# Tags: no-fasttest
# - no-fasttest: reads from S3

# Plan-based parallel replicas ship a JOIN to replicas when every step on its broadcast side is
# serializable. A broadcast side that reads from object storage must keep working: either the join
# stays local, or the shipped `ReadFromObjectStorage` step is accepted by the replica.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

DIM_FILE="${CLICKHOUSE_DATABASE}_pr_dim.parquet"

$CLICKHOUSE_CLIENT -q "
    DROP TABLE IF EXISTS mt_fact;
    CREATE TABLE mt_fact (k UInt64, x UInt64) ENGINE = MergeTree ORDER BY k;
    INSERT INTO mt_fact SELECT number, number FROM numbers(1000);
    INSERT INTO FUNCTION s3(s3_conn, filename = '${DIM_FILE}', format = 'Parquet', structure = 'k UInt64, v UInt64')
        SELECT number, number * 2 FROM numbers(1000) SETTINGS s3_truncate_on_insert = 1;
"

PR_SETTINGS="
    enable_analyzer = 1,
    enable_parallel_replicas = 1,
    max_parallel_replicas = 3,
    cluster_for_parallel_replicas = 'test_cluster_one_shard_three_replicas_localhost',
    parallel_replicas_for_non_replicated_merge_tree = 1,
    parallel_replicas_plan_based = 1,
    automatic_parallel_replicas_mode = 0,
    parallel_replicas_local_plan = 1,
    query_plan_optimize_join_order_randomize = 0,
    query_plan_join_swap_table = 'false'"

QUERY_BODY="FROM mt_fact LEFT JOIN s3(s3_conn, filename = '${DIM_FILE}', format = 'Parquet') AS dim ON mt_fact.k = dim.k"

echo "-- plan steps"
$CLICKHOUSE_CLIENT -q "
    SELECT arrayStringConcat(groupArray(step), ' ')
    FROM (
        SELECT trimLeft(explain) AS step
        FROM (EXPLAIN actions = 0, pretty = 0, optimize = 1, description = 0, header = 0
              SELECT count(), sum(dim.v) ${QUERY_BODY} SETTINGS ${PR_SETTINGS})
        WHERE step IN ('Aggregating', 'Union', 'Join', 'ReadFromMergeTree', 'ReadFromParallelReplicas', 'ReadFromObjectStorage')
    )"

echo "-- result"
QUERY_ID="${CLICKHOUSE_DATABASE}_pr_join_s3_$RANDOM"
$CLICKHOUSE_CLIENT --query_id "$QUERY_ID" -q "SELECT count(), sum(dim.v) ${QUERY_BODY} SETTINGS ${PR_SETTINGS}"

# The query can still return the right result when the initiator finishes before a failing replica
# reports back, so also check the secondary queries. Ignore the errors that only mean that the initiator
# finished first: `QUERY_WAS_CANCELLED_BY_CLIENT` (735), when it cancels a replica it no longer needs, and
# `NETWORK_ERROR` (210), when a replica hits a broken connection after the initiator closed the socket.
echo "-- failed secondary queries"
$CLICKHOUSE_CLIENT -q "SYSTEM FLUSH LOGS query_log"
$CLICKHOUSE_CLIENT -q "
    SELECT count()
    FROM system.query_log
    WHERE event_date >= yesterday() AND initial_query_id = '${QUERY_ID}' AND NOT is_initial_query
        AND exception_code NOT IN (0, 210, 735)"

$CLICKHOUSE_CLIENT -q "DROP TABLE mt_fact"
