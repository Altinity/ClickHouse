#!/usr/bin/env bash
# Tags: no-fasttest
# ^ cas is an object-storage metadata type; keep it off the minimal fasttest image.

# A lost or damaged `gc/state` is recovered by `SYSTEM CAS GC REBUILD` without `FORCE`: the data still reads, GC rounds
# work again and `SYSTEM CAS FSCK` is clean. Both variants: the file is removed, and the file holds garbage.
#
# Disk `a` writes the data and loses its state. Disk `b` is a second disk object over the same pool directory: it has
# never read `gc/state`, like a server after a restart, so the absent state names the rebuild in its error. A disk
# that already read the state reports it as vanished or truncated, with code `CORRUPTED_DATA` and no advice.

CLICKHOUSE_CLIENT_SERVER_LOGS_LEVEL=error

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

CLIENT="${CLICKHOUSE_CLIENT} --send_logs_level=none"

disk_definition()
{
    local suffix=$1 member=$2
    echo "disk(type = object_storage, object_storage_type = local, metadata_type = cas, cas_unsafe_remount_no_delay = 1,
        cas_server_root_id = '${CLICKHOUSE_DATABASE}_06038_${suffix}_${member}',
        cas_gc_enabled = 1, cas_gc_interval_sec = 100000,
        name = '${CLICKHOUSE_DATABASE}_06038_${suffix}_${member}',
        path = '${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_TEST_UNIQUE_NAME}_06038_${suffix}/')"
}

# The error code and the advice named by the error of a failed statement.
error_names()
{
    grep -o -E "CORRUPTED_DATA|run SYSTEM CAS GC REBUILD" | sort -u | tr '\n' ' '
    echo
}

run_variant()
{
    local suffix=$1
    local pool_dir="${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_TEST_UNIQUE_NAME}_06038_${suffix}"
    local disk_a="${CLICKHOUSE_DATABASE}_06038_${suffix}_a"
    local disk_b="${CLICKHOUSE_DATABASE}_06038_${suffix}_b"
    local table_a="t_a_${suffix}"
    local table_b="t_b_${suffix}"
    rm -rf "${pool_dir:?}"

    ${CLIENT} -q "CREATE TABLE ${table_a} (a UInt64) ENGINE = MergeTree ORDER BY a SETTINGS disk = $(disk_definition "${suffix}" a)"
    ${CLIENT} -q "CREATE TABLE ${table_b} (a UInt64) ENGINE = MergeTree ORDER BY a SETTINGS disk = $(disk_definition "${suffix}" b)"
    ${CLIENT} -q "INSERT INTO ${table_a} SELECT number FROM numbers(100)"
    ${CLIENT} -q "INSERT INTO ${table_a} SELECT number + 100 FROM numbers(100)"
    ${CLIENT} -q "SYSTEM CAS GC RUN '${disk_a}'" > /dev/null

    echo "${suffix}: lose gc/state"
    if [ "${suffix}" = "absent" ]
    then
        rm "${pool_dir}/ca/gc/state"
    else
        printf 'garbage' > "${pool_dir}/ca/gc/state"
    fi

    echo "${suffix}: run on the disk that read the state"
    ${CLIENT} -q "SYSTEM CAS GC RUN '${disk_a}'" 2>&1 | error_names
    echo "${suffix}: run on the disk that never read it"
    ${CLIENT} -q "SYSTEM CAS GC RUN '${disk_b}'" 2>&1 | error_names

    echo "${suffix}: rebuild without FORCE"
    # Columns: disk_name, gc_id, status, is_forced.
    ${CLIENT} -q "SYSTEM CAS GC REBUILD '${disk_b}'" | awk -F'\t' '{ print $3, $4 }'

    for _ in $(seq 1 120)
    do
        ${CLIENT} -q "SYSTEM FLUSH LOGS cas_gc_log"
        # A failing query ends the wait: the output then differs from the reference at once.
        FINISHED=$(${CLIENT} -q "
            SELECT count() FROM system.cas_gc_log
            WHERE disk_name = '${disk_b}' AND trigger = 'Rebuild' AND event_type = 'RoundFinish'") || break
        [ "${FINISHED}" -ge 1 ] && break
        sleep 0.5
    done

    echo "${suffix}: rebuild round"
    ${CLIENT} -q "
        SELECT status, error_code
        FROM system.cas_gc_log
        WHERE disk_name = '${disk_b}' AND trigger = 'Rebuild' AND event_type = 'RoundFinish'"

    echo "${suffix}: data"
    ${CLIENT} -q "SELECT count(), sum(a) FROM ${table_a}"

    echo "${suffix}: run after the rebuild, round not failed"
    # Columns: disk_name, gc_id, gc_generation, status.
    ${CLIENT} -q "SYSTEM CAS GC RUN '${disk_b}'" | awk -F'\t' '{ print ($4 == "Ok" || $4 == "TooFewChanges") }'

    echo "${suffix}: fsck status"
    ${CLIENT} -q "SYSTEM CAS FSCK '${disk_b}'" | awk -F'\t' '{ print $2 }'

    ${CLIENT} -q "DROP TABLE ${table_a} SYNC"
    ${CLIENT} -q "DROP TABLE ${table_b} SYNC"
    ${CLIENT} -q "SYSTEM CAS FORGET '${disk_a}'"
    ${CLIENT} -q "SYSTEM CAS FORGET '${disk_b}'"
    rm -rf "${pool_dir:?}"
}

run_variant absent
run_variant garbage
