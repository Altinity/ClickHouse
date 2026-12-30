#!/usr/bin/env bash
# Tags: no-fasttest
# ^ cas is an object-storage metadata type; keep it off the minimal fasttest image.

# Per-disk GC health: `system.cas_gc` (`is_leader`, `last_success_time`), `system.cas_disks`
# (`namespaces_wedged`) and the asynchronous metric `CASPoolBlobsCondemned_<disk>` (the deletion backlog of the pool),
# replacing the retired process-global CasGcIsLeader / CasGcPendingReclaimEntries CurrentMetrics gauges
# (clobbered with >= 2 CAS disks).
# Build one named inline CA disk, run a synchronous GC round so this process has led at least once,
# then assert the column shapes on the healthy single-disk fixture.
#
# This is a .sh test (not .sql) because `SYSTEM CAS GC RUN` now returns a
# one-row-per-disk result set (UX pass); the round below only cares about its side effect (leading
# once), so its own output is redirected to /dev/null.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

${CLICKHOUSE_CLIENT} --multiline -q """
DROP TABLE IF EXISTS t_cas_gc_health;

CREATE TABLE t_cas_gc_health (a UInt64, s String)
ENGINE = MergeTree ORDER BY a
SETTINGS disk = disk(
    type = object_storage,
    object_storage_type = local,
    metadata_type = cas,
    cas_unsafe_remount_no_delay = 1,
    cas_server_root_id = '${CLICKHOUSE_DATABASE}_05010',
    name = '${CLICKHOUSE_DATABASE}_05010_cas_gc_health',
    path = '${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_DATABASE}_05010_cas_gc_health_pool/',
    cas_gc_enabled = 1,
    cas_gc_interval_sec = 1),
    old_parts_lifetime = 1;

INSERT INTO t_cas_gc_health SELECT number, toString(number) FROM numbers(100);
TRUNCATE TABLE t_cas_gc_health;
"""

${CLICKHOUSE_CLIENT} -q "SYSTEM CAS GC RUN '${CLICKHOUSE_DATABASE}_05010_cas_gc_health'" > /dev/null

${CLICKHOUSE_CLIENT} --multiline -q """
SELECT
    (SELECT is_leader FROM system.cas_gc WHERE disk_name = '${CLICKHOUSE_DATABASE}_05010_cas_gc_health'),
    (SELECT namespaces_wedged FROM system.cas_disks WHERE disk_name = '${CLICKHOUSE_DATABASE}_05010_cas_gc_health');

-- The reload updates the metrics in this query's thread, so a warning about the server's state, e.g. about
-- the CAS disk of a concurrent test, would reach stderr.
SET send_logs_level = 'error';
SYSTEM RELOAD ASYNCHRONOUS METRICS;

SELECT
    (SELECT value >= 0 FROM system.asynchronous_metrics WHERE metric = 'CASPoolBlobsCondemned_${CLICKHOUSE_DATABASE}_05010_cas_gc_health'),
    (SELECT dateDiff('second', last_success_time, now()) < 60 FROM system.cas_gc WHERE disk_name = '${CLICKHOUSE_DATABASE}_05010_cas_gc_health');

DROP TABLE t_cas_gc_health;
SELECT 'ok';
"""

# FORGET logs an operator WARNING; the harness runs the client at --send_logs_level=warning, which would
# stream that expected warning to stderr and be flagged as a failure. Suppress it for the FORGET call only.
${CLICKHOUSE_CLIENT} --allow_repeated_settings --send_logs_level=fatal \
    --query "SYSTEM CAS FORGET '${CLICKHOUSE_DATABASE}_05010_cas_gc_health'" || {
    echo "FORGET failed"; exit 1; }
