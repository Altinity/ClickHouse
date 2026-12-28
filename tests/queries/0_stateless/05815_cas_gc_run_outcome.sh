#!/usr/bin/env bash
# Tags: no-fasttest
# ^ cas is an object-storage metadata type; keep it off the minimal fasttest image.

# `SYSTEM CAS GC RUN` names the round's outcome in its result row as the status `system.cas_gc_log` logs.
# Two disks, two server roots, one pool: only one root can lead, so the other reports `NotLeader`. A round that did not fold measures no gauge: `blobs_pending_delete` is `NULL`.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

SUFFIX="${CLICKHOUSE_TEST_UNIQUE_NAME}_${RANDOM}${RANDOM}"
DISK_A="gc_outcome_a_${SUFFIX}"
DISK_B="gc_outcome_b_${SUFFIX}"
POOL_DIR="${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_TEST_UNIQUE_NAME}_gc_outcome_${RANDOM}"
rm -rf "${POOL_DIR:?}"
mkdir -p "${POOL_DIR}"
MOUNTED_A=0
MOUNTED_B=0

create_table()
{
    # $1 = table, $2 = disk, $3 = server root id
    ${CLICKHOUSE_CLIENT} --query "
    CREATE TABLE $1 (k UInt32) ENGINE = MergeTree ORDER BY k
    SETTINGS disk = disk(
        type = object_storage,
        object_storage_type = local,
        metadata_type = cas,
        cas_unsafe_remount_no_delay = 1,
        cas_server_root_id = '$3',
        name = '$2',
        path = '${POOL_DIR}/',
        cas_gc_enabled = 1,
        cas_gc_interval_sec = 100000)"
}

# The scheduler may wake on its own before the first interval; stop it so only manual rounds run.
stop_gc()
{
    ${CLICKHOUSE_CLIENT} --query "SYSTEM CAS GC STOP '$1'"
}

cleanup()
{
    local status=$?
    trap - EXIT
    local drop_failed=0
    ${CLICKHOUSE_CLIENT} --query "DROP TABLE IF EXISTS t_gc_outcome_a SYNC" || drop_failed=1
    ${CLICKHOUSE_CLIENT} --query "DROP TABLE IF EXISTS t_gc_outcome_b SYNC" || drop_failed=1
    if [ "$drop_failed" = 1 ]
    then
        echo "FAIL: teardown could not drop the tables; FORGET skipped" >&2
        exit 1
    fi
    local forget_failed=0
    if [ "$MOUNTED_A" = 1 ]
    then
        ${CLICKHOUSE_CLIENT} --allow_repeated_settings --send_logs_level=fatal \
            --query "SYSTEM CAS FORGET '${DISK_A}'" || { echo "FAIL: FORGET of disk A" >&2; forget_failed=1; }
    fi
    if [ "$MOUNTED_B" = 1 ]
    then
        ${CLICKHOUSE_CLIENT} --allow_repeated_settings --send_logs_level=fatal \
            --query "SYSTEM CAS FORGET '${DISK_B}'" || { echo "FAIL: FORGET of disk B" >&2; forget_failed=1; }
    fi
    if [ "$forget_failed" = 1 ]
    then
        echo "FAIL: pool directory kept: ${POOL_DIR}" >&2
        exit 1
    fi
    rm -rf "${POOL_DIR:?}"   # safe: FORGET stopped and joined every CAS thread of the mounted disks
    exit "$status"
}
trap cleanup EXIT

# Prints "<label>: <values of the requested fields>"; a missing field prints `missing:<name>`, a missing or
# duplicated result row prints `missing:row`.
gc_run()
{
    # $1 = label, $2 = disk, rest = field names
    local label=$1 disk=$2
    shift 2
    ${CLICKHOUSE_CLIENT} --format TSVWithNames --query "SYSTEM CAS GC RUN '${disk}'" \
        | awk -F'\t' -v label="$label" -v fields="$*" '
            NR == 1 { for (i = 1; i <= NF; i++) col[$i] = i; next }
            { rows++; for (i = 1; i <= NF; i++) val[i] = $i }
            END {
                n = split(fields, names, " ")
                out = label ":"
                if (rows != 1) { print out " missing:row" }
                else
                {
                    for (j = 1; j <= n; j++)
                        out = out " " ((names[j] in col) ? val[col[names[j]]] : "missing:" names[j])
                    print out
                }
            }'
}

# 1 when the disk has exactly $2 manual `RoundFinish` rows and exactly one with status $3.
log_check()
{
    ${CLICKHOUSE_CLIENT} --query "
        SELECT count() = $2 AND countIf(status = '$3') = 1
        FROM system.cas_gc_log
        WHERE disk_name = '$1' AND trigger = 'Manual' AND event_type = 'RoundFinish'"
}

create_table t_gc_outcome_a "${DISK_A}" "root_a_${SUFFIX}" || exit 1
MOUNTED_A=1
stop_gc "${DISK_A}" || exit 1
create_table t_gc_outcome_b "${DISK_B}" "root_b_${SUFFIX}" || exit 1
MOUNTED_B=1
stop_gc "${DISK_B}" || exit 1

A_EMPTY=$(gc_run "A empty" "${DISK_A}" status blobs_pending_delete gc_round_attempt_id gc_round_number)
echo "${A_EMPTY}" | cut -d' ' -f1-4
A_EMPTY_ATTEMPT=$(echo "${A_EMPTY}" | cut -d' ' -f5)
A_EMPTY_ROUND=$(echo "${A_EMPTY}" | cut -d' ' -f6)
gc_run "B empty" "${DISK_B}" status gc_round_number blobs_pending_delete

${CLICKHOUSE_CLIENT} --query "INSERT INTO t_gc_outcome_a SETTINGS async_insert = 0 VALUES (1)"
gc_run "A after insert" "${DISK_A}" status blobs_pending_delete

${CLICKHOUSE_CLIENT} --query "SYSTEM FLUSH LOGS cas_gc_log"
echo -n "A TooFewChanges: "; log_check "${DISK_A}" 2 TooFewChanges
echo -n "A Ok: "; log_check "${DISK_A}" 2 Ok
echo -n "B NotLeader: "; log_check "${DISK_B}" 1 NotLeader
# A round that does not fold reports the round it attempted, the number its own `cas_gc_log` row carries.
echo -n "A empty round is the round of its log row: "
${CLICKHOUSE_CLIENT} --query "
    SELECT count() = 1 AND countIf(toString(gc_round_number) = '${A_EMPTY_ROUND}') = 1
    FROM system.cas_gc_log
    WHERE disk_name = '${DISK_A}' AND event_type = 'RoundFinish' AND gc_round_attempt_id = '${A_EMPTY_ATTEMPT}'"
