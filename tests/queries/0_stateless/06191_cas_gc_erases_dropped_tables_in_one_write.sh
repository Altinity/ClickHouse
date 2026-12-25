#!/usr/bin/env bash
# Tags: no-fasttest
# ^ cas is an object-storage metadata type; keep it off the minimal fasttest image.

# GC erases the catalog rows of all dropped tables that are ready for cleanup in one batch, not one row per write.
#
# This test is a cheaper alternative to a CAS integration test on S3 that checks the batching by the number of `PUT`
# requests. A local pool has no such counter, so the test counts how many times GC took its turn in the write queue of
# `cas/ref_catalog`: `CASHotKeyReadStarts` of the phase that erases the rows. GC writes the catalog at most once per
# turn. One write per row would give the number of tables, and writes that bypass the queue would give 0.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

DISK_NAME="${CLICKHOUSE_DATABASE}_06191_cas"
POOL_DIR="${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_TEST_UNIQUE_NAME}_06191"
# The interval is long enough that no background round runs: only `SYSTEM CAS GC RUN` runs a round.
DISK="disk(type = object_storage, object_storage_type = local, metadata_type = cas, cas_unsafe_remount_no_delay = 1,
    cas_server_root_id = '${CLICKHOUSE_DATABASE}_06191',
    cas_gc_enabled = 1, cas_gc_interval_sec = 100000,
    name = '${DISK_NAME}',
    path = '${POOL_DIR}/')"
TABLES=5

rm -rf "${POOL_DIR:?}"

for i in $(seq 1 "${TABLES}")
do
    ${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS t${i} SYNC"
    ${CLICKHOUSE_CLIENT} -q "CREATE TABLE t${i} (a UInt64) ENGINE = MergeTree ORDER BY a SETTINGS disk = ${DISK}"
    ${CLICKHOUSE_CLIENT} -q "INSERT INTO t${i} VALUES (${i})"
done

# All tables are dropped before the first round, so one fold seal confirms all removals.
for i in $(seq 1 "${TABLES}")
do
    ${CLICKHOUSE_CLIENT} -q "DROP TABLE t${i} SYNC"
done

ERASE_PHASE="disk_name = '${DISK_NAME}' AND event_type = 'PhaseFinish' AND phase = 'ReconcileNamespaceCatalog'"

for _ in $(seq 1 40)
do
    ${CLICKHOUSE_CLIENT} -q "SYSTEM CAS GC RUN '${DISK_NAME}'" > /dev/null
    ${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS cas_gc_log"
    ERASED=$(${CLICKHOUSE_CLIENT} -q "
        SELECT sum(phase_metrics['removing_rows_erased']) FROM system.cas_gc_log WHERE ${ERASE_PHASE}")
    [ "${ERASED}" = "${TABLES}" ] && break
done

echo "rows erased, turns in the write queue"
${CLICKHOUSE_CLIENT} -q "
    SELECT phase_metrics['removing_rows_erased'], ProfileEvents['CASHotKeyReadStarts']
    FROM system.cas_gc_log
    WHERE ${ERASE_PHASE} AND phase_metrics['removing_rows_erased'] > 0
    ORDER BY event_time_microseconds"

# FORGET logs an operator WARNING; keep it off the client's stderr.
${CLICKHOUSE_CLIENT} --allow_repeated_settings --send_logs_level=fatal -q "SYSTEM CAS FORGET '${DISK_NAME}'" || {
    echo "FORGET failed, the pool directory is left in place"; exit 1; }
rm -rf "${POOL_DIR:?}"
