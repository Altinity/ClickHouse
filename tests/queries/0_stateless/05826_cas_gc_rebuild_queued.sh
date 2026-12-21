#!/usr/bin/env bash
# Tags: no-fasttest
# ^ cas is an object-storage metadata type; keep it off the minimal fasttest image.

# `SYSTEM CAS GC REBUILD FORCE` on the lease holder answers one `Queued` row, and the scheduler runs the rebuild as
# its next round, with trigger `Rebuild` in `system.cas_gc_log`. Without `FORCE` a readable `gc/state` is refused.

CLICKHOUSE_CLIENT_SERVER_LOGS_LEVEL=error

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

DISK_NAME="${CLICKHOUSE_DATABASE}_05826_cas"
POOL_DIR="${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_TEST_UNIQUE_NAME}_05826"
# The interval is long enough that no background round runs: only the requested rounds run.
DISK="disk(type = object_storage, object_storage_type = local, metadata_type = cas, cas_unsafe_remount_no_delay = 1,
    cas_server_root_id = '${CLICKHOUSE_DATABASE}_05826',
    cas_gc_enabled = 1, cas_gc_interval_sec = 100000,
    name = '${DISK_NAME}',
    path = '${POOL_DIR}/')"

rm -rf "${POOL_DIR:?}"

CLIENT="${CLICKHOUSE_CLIENT}"

${CLIENT} -q "DROP TABLE IF EXISTS t_cas_rebuild SYNC"
${CLIENT} -q "CREATE TABLE t_cas_rebuild (a UInt64) ENGINE = MergeTree ORDER BY a SETTINGS disk = ${DISK}"
${CLIENT} -q "INSERT INTO t_cas_rebuild SELECT number FROM numbers(100)"
${CLIENT} -q "SYSTEM CAS GC RUN '${DISK_NAME}'" > /dev/null

echo "without FORCE"
${CLIENT} -q "SYSTEM CAS GC REBUILD '${DISK_NAME}'" 2>&1 | grep -o -m1 "gc/state is readable; FORCE replaces a readable baseline" | head -n1

echo "queued"
GC_ID=$(${CLIENT} -q "SELECT gc_id FROM system.cas_gc WHERE disk_name = '${DISK_NAME}'")
# Columns: disk_name, gc_id, status, is_forced.
${CLIENT} -q "SYSTEM CAS GC REBUILD FORCE '${DISK_NAME}'" | awk -F'\t' -v id="${GC_ID}" '{ print $3, ($2 == id), $4 }'

rebuild_rows()
{
    ${CLIENT} -q "SYSTEM FLUSH LOGS cas_gc_log"
    ${CLIENT} -q "
        SELECT count() FROM system.cas_gc_log
        WHERE disk_name = '${DISK_NAME}' AND trigger = 'Rebuild' AND event_type = 'RoundFinish'"
}

for _ in $(seq 1 600); do
    [ "$(rebuild_rows)" -ge 1 ] && break
done

echo "round"
${CLIENT} -q "
    SELECT status, gc_generation IS NOT NULL, gc_id = '${GC_ID}'
    FROM system.cas_gc_log
    WHERE disk_name = '${DISK_NAME}' AND trigger = 'Rebuild' AND event_type = 'RoundFinish'"
echo "phases"
${CLIENT} -q "
    SELECT phase FROM system.cas_gc_log
    WHERE disk_name = '${DISK_NAME}' AND trigger = 'Rebuild' AND event_type = 'PhaseFinish'
    ORDER BY event_time_microseconds"

echo "data"
${CLIENT} -q "SELECT count(), sum(a) FROM t_cas_rebuild"

${CLIENT} -q "DROP TABLE t_cas_rebuild SYNC"
# FORGET logs an operator WARNING; keep it off the client's stderr.
${CLIENT} --send_logs_level=fatal -q "SYSTEM CAS FORGET '${DISK_NAME}'"
rm -rf "${POOL_DIR:?}"
