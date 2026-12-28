#!/usr/bin/env bash
# Tags: no-fasttest
# ^ cas is an object-storage metadata type; keep it off the minimal fasttest image.

# `SYSTEM CAS FSCK` checks its query's time limit before it publishes a report: a query past `max_execution_time`
# ends with `TIMEOUT_EXCEEDED`, publishes no `CASFsck*` metrics, and is not counted in `CASFsckRunsFailed`.
# Without the interruption the scan runs to the end and the server raises the timeout only afterwards,
# so the error code alone does not tell the two apart; the absent metrics do. The check between requests is
# pinned by the `CASFsckInterrupt` unit tests, not here.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

DISK_NAME="ca_fsck_int_${CLICKHOUSE_TEST_UNIQUE_NAME}_${RANDOM}"
POOL_DIR="${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_TEST_UNIQUE_NAME}_fsck_int_${RANDOM}"
rm -rf "${POOL_DIR:?}"
mkdir -p "${POOL_DIR}"
DISK_CA="disk(
    type = object_storage,
    object_storage_type = local,
    metadata_type = cas,
    cas_unsafe_remount_no_delay = 1,
    cas_server_root_id = '${CLICKHOUSE_DATABASE}_05827',
    name = '${DISK_NAME}',
    path = '${POOL_DIR}/')"

${CLICKHOUSE_CLIENT} --query "DROP TABLE IF EXISTS t_fsck_int SYNC"
${CLICKHOUSE_CLIENT} --query "
CREATE TABLE t_fsck_int (id UInt64) ENGINE = MergeTree ORDER BY id
SETTINGS disk = ${DISK_CA}"
${CLICKHOUSE_CLIENT} --query "INSERT INTO t_fsck_int SELECT number FROM numbers(1000)"

count_fsck_metrics()
{
    # The reload updates the metrics in this query's thread, so a warning about the server's state, e.g. about
    # the CAS disk of a concurrent test, would reach stderr.
    ${CLICKHOUSE_CLIENT} --allow_repeated_settings --send_logs_level=error --query "SYSTEM RELOAD ASYNCHRONOUS METRICS"
    ${CLICKHOUSE_CLIENT} --query "
        SELECT count() > 0 FROM system.asynchronous_metrics
        WHERE endsWith(metric, '_${DISK_NAME}') AND startsWith(metric, 'CASFsck')"
}

FAILED_BEFORE=$(${CLICKHOUSE_CLIENT} --query "SELECT sumIf(value, event = 'CASFsckRunsFailed') FROM system.events")

echo -n 'fsck_past_time_limit: '
${CLICKHOUSE_CLIENT} --max_execution_time 0.000001 --query "SYSTEM CAS FSCK '${DISK_NAME}'" 2>&1 \
    | grep -o -m1 'TIMEOUT_EXCEEDED'

echo -n 'metrics_after_interrupted_scan: '
count_fsck_metrics

# The event is server-wide, but no other test makes a scan fail, and a refused run is not counted either.
FAILED_AFTER=$(${CLICKHOUSE_CLIENT} --query "SELECT sumIf(value, event = 'CASFsckRunsFailed') FROM system.events")
echo "interrupted_run_counted_as_failed: $((FAILED_AFTER - FAILED_BEFORE))"

# Control: the same scan without a limit finishes, returns its row and publishes the metrics.
echo -n 'fsck_without_limit_rows: '
${CLICKHOUSE_CLIENT} --query "SYSTEM CAS FSCK '${DISK_NAME}'" | wc -l
echo -n 'metrics_after_finished_scan: '
count_fsck_metrics

${CLICKHOUSE_CLIENT} --query "DROP TABLE t_fsck_int SYNC"
${CLICKHOUSE_CLIENT} --allow_repeated_settings --send_logs_level=fatal \
    --query "SYSTEM CAS FORGET '${DISK_NAME}'" || {
    echo "FORGET failed — leaving pool dir in place (fail-closed)"; exit 1; }
LIFECYCLE=$(${CLICKHOUSE_CLIENT} --query "
    SELECT state FROM system.cas_disks
    WHERE disk_name = '${DISK_NAME}'")
[ "${LIFECYCLE}" = "PoolForgotten" ] || {
    echo "unexpected lifecycle after FORGET: ${LIFECYCLE}"; exit 1; }

rm -rf "${POOL_DIR:?}"   # safe: FORGET stopped and joined every CAS thread for this disk
