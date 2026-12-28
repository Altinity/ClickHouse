#!/usr/bin/env bash
# Tags: no-fasttest
# ^ cas is an object-storage metadata type; keep it off the minimal fasttest image.

# `SYSTEM CAS GC RUN` returns the column names and types of `system.cas_gc_log` for the facts they share.
# Pins the column list, a drain loop on `system.cas_gc.blobs_condemned`, and the join key `gc_round_attempt_id`.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

DISK_NAME="${CLICKHOUSE_DATABASE}_05823_cas_gc_run_columns"

${CLICKHOUSE_CLIENT} --multiline -q """
DROP TABLE IF EXISTS t_cas_gc_run_columns;

CREATE TABLE t_cas_gc_run_columns (a UInt64) ENGINE = MergeTree ORDER BY a
SETTINGS disk = disk(
    type = object_storage,
    object_storage_type = local,
    metadata_type = cas,
    cas_unsafe_remount_no_delay = 1,
    cas_server_root_id = '${CLICKHOUSE_DATABASE}_05823',
    name = '${DISK_NAME}',
    path = '${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_DATABASE}_05823_cas_gc_run_columns_pool/',
    cas_gc_enabled = 1,
    cas_gc_interval_sec = 100000),
    old_parts_lifetime = 1;

INSERT INTO t_cas_gc_run_columns SELECT number FROM numbers(100);
TRUNCATE TABLE t_cas_gc_run_columns;
"""

${CLICKHOUSE_CLIENT} --query "SYSTEM CAS GC STOP '${DISK_NAME}'"

echo "--- column names and types"
${CLICKHOUSE_CLIENT} --format TSVWithNamesAndTypes --query "SYSTEM CAS GC RUN '${DISK_NAME}'" \
    | awk -F'\t' 'NR <= 2 { for (i = 1; i <= NF; i++) print (NR == 1 ? "name" : "type"), i, $i }'

echo "--- drain"
LAST_ATTEMPT=""
PENDING=""
for _ in $(seq 1 60)
do
    ROW=$(${CLICKHOUSE_CLIENT} --format TSVWithNames --query "SYSTEM CAS GC RUN '${DISK_NAME}'" \
        | awk -F'\t' 'NR == 1 { for (i = 1; i <= NF; i++) col[$i] = i; next }
                      { print $col["status"] "\t" $col["gc_round_attempt_id"] }')
    LAST_ATTEMPT=$(echo "${ROW}" | cut -f2)
    if [ "$(echo "${ROW}" | cut -f1)" = "Ok" ]; then
        PENDING=$(${CLICKHOUSE_CLIENT} --query "SELECT blobs_condemned FROM system.cas_gc WHERE disk_name = '${DISK_NAME}'")
        [ "${PENDING}" = "0" ] && break
    fi
    sleep 0.5
done
echo "blobs_condemned ${PENDING}"

echo "--- join key"
${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS cas_gc_log"
${CLICKHOUSE_CLIENT} -q "
    SELECT count()
    FROM system.cas_gc_log
    WHERE disk_name = '${DISK_NAME}' AND trigger = 'Manual' AND event_type = 'RoundFinish'
        AND gc_round_attempt_id = '${LAST_ATTEMPT}' AND status = 'Ok'"

${CLICKHOUSE_CLIENT} -q "DROP TABLE t_cas_gc_run_columns SYNC"

# FORGET logs an operator WARNING; the harness runs the client at --send_logs_level=warning, which would
# stream that expected warning to stderr and be flagged as a failure. Suppress it for the FORGET call only.
${CLICKHOUSE_CLIENT} --allow_repeated_settings --send_logs_level=fatal \
    --query "SYSTEM CAS FORGET '${DISK_NAME}'" || {
    echo "FORGET failed"; exit 1; }
