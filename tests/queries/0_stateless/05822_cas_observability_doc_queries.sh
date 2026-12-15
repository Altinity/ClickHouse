#!/usr/bin/env bash
# Tags: no-fasttest
# ^ cas is an object-storage metadata type; keep it off the minimal fasttest image.

# Runs the queries of the monitoring page (operator questions, monitoring recipe, GC health) against a healthy
# CAS disk. Each query is the page's text with the disk name `cas` replaced. The output is the row count of each
# query: the expected shape on a healthy single-server pool after one GC round.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

DISK="${CLICKHOUSE_DATABASE}_05822_cas_doc_queries"

${CLICKHOUSE_CLIENT} --multiline -q """
DROP TABLE IF EXISTS t_cas_doc_queries;

CREATE TABLE t_cas_doc_queries (a UInt64, s String)
ENGINE = MergeTree ORDER BY a
SETTINGS disk = disk(
    type = object_storage,
    object_storage_type = local,
    metadata_type = cas,
    cas_unsafe_remount_no_delay = 1,
    cas_server_root_id = '${CLICKHOUSE_DATABASE}_05822',
    name = '${DISK}',
    path = '${CLICKHOUSE_DISKS_FILES}/${DISK}_pool/',
    cas_gc_enabled = 1,
    cas_gc_interval_sec = 3600),
    old_parts_lifetime = 1;

INSERT INTO t_cas_doc_queries SELECT number, toString(number) FROM numbers(100);
TRUNCATE TABLE t_cas_doc_queries;
"""

${CLICKHOUSE_CLIENT} -q "SYSTEM CAS GC RUN '${DISK}'" > /dev/null
${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS cas_gc_log, cas_log"

# Prints the row count of the query. The server also has the disks of other tests, so a query over all disks
# is counted for this test's disk only: the optional third argument is a condition on the query's columns.
count_rows()
{
    local label="$1"
    local condition="${3:-1}"
    local from="'cas'"
    local to="'${DISK}'"
    local query="${2//$from/$to}"
    echo -n "${label}: "
    ${CLICKHOUSE_CLIENT} -q "SELECT count() FROM (${query}) WHERE ${condition}"
}

count_rows 'writable' "
SELECT disk_name, state, state_detail, is_read_only, namespaces_wedged,
       lease_renewal_state, is_lease_renewal_in_progress, lease_renewal_attempts, last_lease_renewal_error
FROM system.cas_disks
WHERE disk_name = 'cas'"

count_rows 'members' "
SELECT pool_id, server_root_id, is_local, state, hostname, process_id
FROM system.cas_pool_members
WHERE disk_name = 'cas'
ORDER BY server_root_id"

count_rows 'dead slots' "
SELECT server_root_id, state, build_sequence_watermark, is_fenced, is_retirement_verified
FROM system.cas_pool_members
WHERE disk_name = 'cas' AND state != 'Live'
ORDER BY server_root_id"

count_rows 'check mount leases' "
SELECT event_time, gc_round_number, phase_metrics
FROM system.cas_gc_log
WHERE disk_name = 'cas' AND event_type = 'PhaseFinish' AND phase = 'CheckMountLeases'
ORDER BY event_time DESC
LIMIT 5"

count_rows 'write admission' "
SELECT d.write_admission_remaining_milliseconds, m.lease_expiration_time
FROM system.cas_disks AS d
INNER JOIN system.cas_pool_members AS m ON d.pool_id = m.pool_id AND d.server_root_id = m.server_root_id
WHERE d.disk_name = 'cas' AND m.disk_name = 'cas'"

count_rows 'fenced' "
SELECT m.is_fenced, m.writer_epoch AS slot_epoch, d.writer_epoch AS own_epoch
FROM system.cas_pool_members AS m
INNER JOIN system.cas_disks AS d ON m.pool_id = d.pool_id AND m.server_root_id = d.server_root_id
WHERE m.disk_name = 'cas' AND d.disk_name = 'cas' AND m.is_local"

count_rows 'fence log' "
SELECT event_time, event_type, reason
FROM system.cas_log
WHERE disk_name = 'cas' AND event_type IN ('MountFence', 'MountRemount')
ORDER BY event_time DESC
LIMIT 10"

count_rows 'recipe' "
SELECT disk_name, state, write_admission_remaining_milliseconds
FROM system.cas_disks
WHERE state != 'Live' OR is_read_only OR write_admission_remaining_milliseconds = 0" "disk_name = '${DISK}'"

count_rows 'gc leader' "
SELECT disk_name, state, is_leader, last_success_time,
       dateDiff('second', last_success_time, now()) AS last_success_age_seconds
FROM system.cas_gc
WHERE disk_name = 'cas'"

count_rows 'backlog' "
SELECT disk_name, event_time, blobs_pending_delete
FROM system.cas_gc_log
WHERE event_type = 'RoundFinish' AND gc_generation IS NOT NULL AND disk_name = 'cas'
ORDER BY event_time DESC
LIMIT 5"

# The facts the page says each query shows.
${CLICKHOUSE_CLIENT} -q "
SELECT state, is_read_only, namespaces_wedged FROM system.cas_disks WHERE disk_name = '${DISK}'"
${CLICKHOUSE_CLIENT} -q "
SELECT is_local, state, is_fenced FROM system.cas_pool_members WHERE disk_name = '${DISK}'"
${CLICKHOUSE_CLIENT} -q "
SELECT is_leader, last_success_time IS NOT NULL FROM system.cas_gc WHERE disk_name = '${DISK}'"

${CLICKHOUSE_CLIENT} -q "DROP TABLE t_cas_doc_queries SYNC"

# FORGET logs an operator WARNING that the harness would flag; silence it for this call only.
${CLICKHOUSE_CLIENT} --allow_repeated_settings --send_logs_level=fatal \
    --query "SYSTEM CAS FORGET '${DISK}'" || {
    echo "FORGET failed"; exit 1; }
