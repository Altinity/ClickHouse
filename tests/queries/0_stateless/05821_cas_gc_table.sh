#!/usr/bin/env bash
# Tags: no-fasttest
# ^ cas is an object-storage metadata type; keep it off the minimal fasttest image.

# `system.cas_gc` has one row per CAS disk, and after `SYSTEM CAS GC RUN` it shows how that round ended.
# The column list is printed so that a change of the table shows in the reference.

CLICKHOUSE_CLIENT_SERVER_LOGS_LEVEL=error

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

DISK_NAME="${CLICKHOUSE_DATABASE}_05821_cas"
POOL_DIR="${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_TEST_UNIQUE_NAME}_05821"
# The interval is long enough that no background round runs: only `SYSTEM CAS GC RUN` runs a round.
DISK="disk(type = object_storage, object_storage_type = local, metadata_type = cas, cas_unsafe_remount_no_delay = 1,
    cas_server_root_id = '${CLICKHOUSE_DATABASE}_05821',
    cas_gc_enabled = 1, cas_gc_interval_sec = 100000,
    name = '${DISK_NAME}',
    path = '${POOL_DIR}/')"

rm -rf "${POOL_DIR:?}"

CLIENT="${CLICKHOUSE_CLIENT}"

${CLIENT} -q "DROP TABLE IF EXISTS t_cas_gc SYNC"
${CLIENT} -q "CREATE TABLE t_cas_gc (a UInt64) ENGINE = MergeTree ORDER BY a SETTINGS disk = ${DISK}"
${CLIENT} -q "INSERT INTO t_cas_gc SELECT number FROM numbers(100)"

echo "before a round"
${CLIENT} -q "
    SELECT count(), countIf(state IN ('Running', 'Idle', 'Follower', 'Stopped', 'Disabled'))
    FROM system.cas_gc WHERE disk_name = '${DISK_NAME}'"

${CLIENT} -q "SYSTEM CAS GC RUN '${DISK_NAME}'" > /dev/null

echo "after a round"
${CLIENT} -q "
    SELECT state, is_leader, last_round_status IS NOT NULL, last_round_end_time IS NOT NULL, gc_round_attempt_id, phase_number, phase, gc_id = leader_gc_id
    FROM system.cas_gc WHERE disk_name = '${DISK_NAME}'"

echo "columns"
${CLIENT} -q "SELECT name, type FROM system.columns WHERE database = 'system' AND table = 'cas_gc' ORDER BY position"

${CLIENT} -q "DROP TABLE t_cas_gc SYNC"
# FORGET logs an operator WARNING; keep it off the client's stderr.
${CLIENT} --send_logs_level=fatal -q "SYSTEM CAS FORGET '${DISK_NAME}'"
rm -rf "${POOL_DIR:?}"
