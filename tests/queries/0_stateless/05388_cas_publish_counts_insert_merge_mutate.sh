#!/usr/bin/env bash
# Tags: no-fasttest, no-random-settings, no-random-merge-tree-settings
# One manifest per part on a content-addressed disk: the part is published once under its
# temporary name and renamed with one owner move. `RefDrop` is not counted: outdated parts are removed by
# the cleanup thread on its own schedule. `min_bytes_for_full_part_storage = 0` pins off packed parts:
# packed parts on a content-addressed disk are a known separate defect.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

DISK="disk(type = object_storage, object_storage_type = local, metadata_type = cas, cas_unsafe_remount_no_delay = 1, cas_server_root_id = '${CLICKHOUSE_DATABASE}_pc1', name = '${CLICKHOUSE_DATABASE}_pc1', path = '${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_DATABASE}_pc1_pool/')"

# Runs `SYSTEM CAS GC RUN` until `SYSTEM CAS FSCK` reads zero in every named column, at most 60 rounds; returns 1
# if it never does. The loop reads FSCK, not the figures of a round: a round that did not fold reports none, and the
# scheduled round may do the last fold. A column missing from the FSCK header, or a non-numeric value, fails the test
# instead of reading as 0.
drain_gc_until_fsck_zero()
{
    local disk_name=$1
    local columns=$2
    local leftovers=""

    for _ in $(seq 1 60); do
        ${CLICKHOUSE_CLIENT} --query "SYSTEM CAS GC RUN '${disk_name}'" > /dev/null
        leftovers=$(${CLICKHOUSE_CLIENT} --query "SYSTEM CAS FSCK '${disk_name}'" --format TSVWithNames \
            | awk -F'\t' -v names="${columns}" '
                NR == 1 { for (i = 1; i <= NF; i++) col[$i] = i; next }
                {
                    n = split(names, wanted, " ")
                    for (i = 1; i <= n; i++)
                        if (!(wanted[i] in col)) { print "missing " wanted[i]; exit }
                    sum = 0
                    for (i = 1; i <= n; i++)
                    {
                        if ($col[wanted[i]] == "\\N") { print "null " wanted[i]; exit }
                        if ($col[wanted[i]] !~ /^[0-9]+$/) { print "nonnumeric " wanted[i] "=" $col[wanted[i]]; exit }
                        sum += $col[wanted[i]]
                    }
                    print sum
                }')
        case "${leftovers}" in
            missing*) echo "SYSTEM CAS FSCK has no column '${leftovers#missing }'" >&2; exit 1 ;;
            nonnumeric*) echo "SYSTEM CAS FSCK returned a non-numeric value: ${leftovers#nonnumeric }" >&2; exit 1 ;;
            0) return 0 ;;
        esac
        sleep 0.5
    done

    echo "GC did not drain ${disk_name}: ${columns} read ${leftovers}" >&2
    return 1
}

# Per manifest (the `manifest_id` shared by `ManifestWrite`, `RefPublish` and `RefMove`): exactly one of each,
# and the publish is under a temporary name. Background merges may add parts between the steps, so the
# part count is a lower bound.
counts() {
    ${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS cas_log"
    ${CLICKHOUSE_CLIENT} -q "SELECT '$1', count() >= $2 AS parts_ok, min(bp = 1 AND mp = 1 AND mv = 1) AS all_one FROM
        (SELECT manifest_id,
                countIf(event_type = 'RefPublish' AND startsWith(ref_name, 'tmp_')) AS bp,
                countIf(event_type = 'ManifestWrite') AS mp,
                countIf(event_type = 'RefMove') AS mv
         FROM system.cas_log
         WHERE disk_name = '${CLICKHOUSE_DATABASE}_pc1'
           AND event_type IN ('RefPublish', 'ManifestWrite', 'RefMove')
         GROUP BY manifest_id)"
}

${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS t_pc1 SYNC"
${CLICKHOUSE_CLIENT} -q "CREATE TABLE t_pc1 (a UInt64, v UInt64, PROJECTION p1 (SELECT v % 10, sum(a) GROUP BY v % 10)) ENGINE = MergeTree ORDER BY a SETTINGS disk = ${DISK}, min_bytes_for_wide_part = 0, min_bytes_for_full_part_storage = 0"
${CLICKHOUSE_CLIENT} -q "SYSTEM STOP MERGES t_pc1"
${CLICKHOUSE_CLIENT} -q "INSERT INTO t_pc1 SELECT number, number FROM numbers(1000)"
counts insert 1
${CLICKHOUSE_CLIENT} -q "INSERT INTO t_pc1 SELECT number + 1000, number FROM numbers(1000)"
${CLICKHOUSE_CLIENT} -q "SYSTEM START MERGES t_pc1"
${CLICKHOUSE_CLIENT} -q "OPTIMIZE TABLE t_pc1 FINAL"
counts optimize 3
${CLICKHOUSE_CLIENT} -q "ALTER TABLE t_pc1 UPDATE v = v + 1 WHERE 1 SETTINGS mutations_sync = 2"
counts mutate 4
# A mutation that touches no row clones the part (hardlinks) instead of rewriting it: still one
# publish under a temporary name and one owner move.
${CLICKHOUSE_CLIENT} -q "ALTER TABLE t_pc1 DELETE WHERE a < 0 SETTINGS mutations_sync = 2"
counts untouched_mutate 5
${CLICKHOUSE_CLIENT} -q "DROP TABLE t_pc1 SYNC"

# The renamed and merged parts leave nothing behind: the FSCK counts asserted below drain to zero.
if drain_gc_until_fsck_zero "${CLICKHOUSE_DATABASE}_pc1" "blobs_unreferenced manifests_unreferenced blobs_unaccounted intents_listed"; then
    echo "gc_drained 1"
else
    echo "gc_drained 0"
fi

${CLICKHOUSE_CLIENT} --query "SYSTEM CAS FSCK '${CLICKHOUSE_DATABASE}_pc1'" --format TSVWithNames \
    | awk -F'\t' 'NR==1 { for (i = 1; i <= NF; i++) col[$i] = i; next }
                  { n = split("status first_failure_reason blobs_unreferenced manifests_unreferenced blobs_unaccounted", names, " ");
                    for (i = 1; i <= n; i++) print "fsck_" names[i], $col[names[i]] }'
