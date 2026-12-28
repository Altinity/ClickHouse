#!/usr/bin/env bash
# Tags: no-fasttest, no-random-settings, no-random-merge-tree-settings
# ^ cas is an object-storage metadata type; keep it off the minimal fasttest image. Randomized settings could
#   split the insert into several parts, and then blobs shared between parts would change the counts.

# `cas_requests_total` in `system.dimensional_metrics` counts the requests of an `INSERT` into a content-addressed
# disk. The cells are server-wide and other tests add to them, so each check is a lower bound from the object events
# of the query: a written blob costs a `HEAD` and a `PUT`, a reused one a `HEAD` and an intent `GET`.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

DISK_NAME="${CLICKHOUSE_DATABASE}_05820_cas"
POOL_DIR="${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_TEST_UNIQUE_NAME}_05820"
DISK="disk(type = object_storage, object_storage_type = local, metadata_type = cas, cas_unsafe_remount_no_delay = 1,
    cas_server_root_id = '${CLICKHOUSE_DATABASE}_05820',
    cas_gc_enabled = 1, cas_gc_interval_sec = 100000,
    name = '${DISK_NAME}',
    path = '${POOL_DIR}/')"

rm -rf "${POOL_DIR:?}"

CLIENT="${CLICKHOUSE_CLIENT} --send_logs_level=error"

${CLIENT} -q "DROP TABLE IF EXISTS t SYNC"
${CLIENT} -q "CREATE TABLE t (a UInt64, b UInt64) ENGINE = MergeTree ORDER BY a SETTINGS disk = ${DISK}"
${CLIENT} -q "SYSTEM STOP MERGES t"

INSERT_SELECT="SELECT number, number * 7 FROM numbers(1000)"
Q_NEW="${CLICKHOUSE_DATABASE}_05820_new"
Q_DUPLICATE="${CLICKHOUSE_DATABASE}_05820_duplicate"

# Prints the blob `HEAD`, blob write and intent `GET` cells, each summed over its outcomes.
cells()
{
    ${CLIENT} -q "
        SELECT
            toUInt64(sumIf(value, labels['object'] = 'blob' AND labels['request'] = 'head')),
            toUInt64(sumIf(value, labels['object'] = 'blob' AND labels['request'] IN ('put', 'compare_and_swap'))),
            toUInt64(sumIf(value, labels['object'] = 'intent' AND labels['request'] = 'get'))
        FROM system.dimensional_metrics
        WHERE metric = 'cas_requests_total'"
}

read -r HEAD_0 PUT_0 _ <<< "$(cells)"
${CLIENT} --query_id "${Q_NEW}" -q "INSERT INTO t ${INSERT_SELECT}"
read -r HEAD_1 PUT_1 INTENT_GET_1 <<< "$(cells)"
${CLIENT} --query_id "${Q_DUPLICATE}" -q "INSERT INTO t ${INSERT_SELECT}"
read -r HEAD_2 _ INTENT_GET_2 <<< "$(cells)"
${CLIENT} -q "SYSTEM FLUSH LOGS query_log"

echo "family"
${CLIENT} -q "
    SELECT groupUniqArray(arraySort(mapKeys(labels))) = [['object', 'outcome', 'request']]
    FROM system.dimensional_metrics
    WHERE metric = 'cas_requests_total'"
${CLIENT} -q "
    SELECT count() = 1 AND min(value) > 0
    FROM system.dimensional_metrics
    WHERE metric = 'cas_requests_total'
        AND labels['object'] = 'blob' AND labels['request'] = 'put' AND labels['outcome'] = 'ok'"

echo "new content"
${CLIENT} -q "
    SELECT
        ProfileEvents['CASBlobsWritten'] > 0,
        ${PUT_1} - ${PUT_0} >= ProfileEvents['CASBlobsWritten'],
        ${HEAD_1} - ${HEAD_0} >= ProfileEvents['CASBlobsWritten'] + ProfileEvents['CASBlobsReused']
    FROM system.query_log
    WHERE current_database = currentDatabase() AND query_id = '${Q_NEW}' AND type = 'QueryFinish'"

echo "duplicate"
${CLIENT} -q "
    SELECT
        ProfileEvents['CASBlobsReused'] > 0,
        ${HEAD_2} - ${HEAD_1} >= ProfileEvents['CASBlobsWritten'] + ProfileEvents['CASBlobsReused'],
        ${INTENT_GET_2} - ${INTENT_GET_1} >= ProfileEvents['CASBlobsReused']
    FROM system.query_log
    WHERE current_database = currentDatabase() AND query_id = '${Q_DUPLICATE}' AND type = 'QueryFinish'"

${CLIENT} -q "DROP TABLE t SYNC"
# FORGET logs an operator WARNING; keep it off the client's stderr.
${CLICKHOUSE_CLIENT} --send_logs_level=fatal -q "SYSTEM CAS FORGET '${DISK_NAME}'"
rm -rf "${POOL_DIR:?}"
