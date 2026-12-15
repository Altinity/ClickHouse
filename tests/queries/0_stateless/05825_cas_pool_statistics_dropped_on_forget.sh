#!/usr/bin/env bash
# Tags: no-fasttest
# ^ cas is an object-storage metadata type; keep it off the minimal fasttest image.

# A disk that no longer has its pool (`SYSTEM CAS FORGET`) shows no pool statistics and no `CASFsck*` metrics:
# a metric that is no longer emitted leaves `system.asynchronous_metrics` at the next reload.

CLICKHOUSE_CLIENT_SERVER_LOGS_LEVEL=error

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

DISK="${CLICKHOUSE_DATABASE}_05825_cas"
POOL_DIR="${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_TEST_UNIQUE_NAME}_05825"
rm -rf "${POOL_DIR:?}"

${CLICKHOUSE_CLIENT} --multiline -q """
DROP TABLE IF EXISTS t_cas_statistics_forget SYNC;

CREATE TABLE t_cas_statistics_forget (a UInt64, s String)
ENGINE = MergeTree ORDER BY a
SETTINGS disk = disk(
    type = object_storage,
    object_storage_type = local,
    metadata_type = cas,
    cas_unsafe_remount_no_delay = 1,
    cas_server_root_id = '${CLICKHOUSE_DATABASE}_05825',
    name = '${DISK}',
    path = '${POOL_DIR}/',
    cas_gc_enabled = 1,
    cas_gc_interval_sec = 100000);

INSERT INTO t_cas_statistics_forget SELECT number, toString(number) FROM numbers(1000);
"""

# Whether this disk has pool statistics metrics, fsck metrics, the round duration, and the wedged count, and the value of
# `CASDiskIsLive`, which is emitted in every state.
count_metrics()
{
    ${CLICKHOUSE_CLIENT} -q "SYSTEM RELOAD ASYNCHRONOUS METRICS"
    ${CLICKHOUSE_CLIENT} -q "
        SELECT
            countIf(startsWith(metric, 'CASPoolStatistics') OR (startsWith(metric, 'CASNamespaces') AND NOT startsWith(metric, 'CASNamespacesWedged'))
                OR startsWith(metric, 'CASBlobsReferenced')) > 0,
            countIf(startsWith(metric, 'CASFsck')) > 0,
            countIf(metric = 'CASGCLastSuccessfulRoundDurationSeconds_${DISK}') > 0,
            countIf(metric = 'CASNamespacesWedged_${DISK}') > 0,
            groupArrayIf(value, metric = 'CASDiskIsLive_${DISK}')
        FROM system.asynchronous_metrics WHERE endsWith(metric, '_${DISK}')"
}

echo "before a round and a scan: the wedged count only"
count_metrics

${CLICKHOUSE_CLIENT} -q "SYSTEM CAS GC RUN '${DISK}'" > /dev/null
${CLICKHOUSE_CLIENT} -q "SYSTEM CAS FSCK '${DISK}'" > /dev/null
echo "after a round and a scan: pool statistics, fsck, round duration, wedged count"
count_metrics

${CLICKHOUSE_CLIENT} -q "DROP TABLE t_cas_statistics_forget SYNC"
# FORGET logs an operator WARNING; keep it off the client's stderr.
${CLICKHOUSE_CLIENT} --send_logs_level=fatal -q "SYSTEM CAS FORGET '${DISK}'"
echo "after forget: nothing"
count_metrics

echo "system.cas_gc shows no statistics for the forgotten disk"
${CLICKHOUSE_CLIENT} -q "
    SELECT count(), countIf(statistics_generation IS NOT NULL OR namespaces_live IS NOT NULL OR blobs_referenced IS NOT NULL)
    FROM system.cas_gc WHERE disk_name = '${DISK}'"

rm -rf "${POOL_DIR:?}"
