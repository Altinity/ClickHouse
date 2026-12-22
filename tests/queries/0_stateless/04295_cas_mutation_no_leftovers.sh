#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel
# ^ cas is an object-storage metadata type (keep it off the minimal fasttest image);
#   no-parallel because we inspect a known on-disk pool directory from the shell and must not race
#   another test sharing the same path.

# No-leftovers oracle for MUTATIONS + lightweight DELETE (patch parts) on the content-addressed pool
# (CAS M7), exercised over a `local` object_storage backend so the pool is a plain directory the test
# shell can inspect directly. Mirrors 04290 but adds heavy mutations and a patch-part lightweight
# DELETE before the drop: a mutation supersedes the source part (its uniquely-owned blobs become
# unreachable) and writes a new part; carried-forward columns stay referenced. We assert that after
# DROP, draining the retire pipeline via `SYSTEM CAS GC RUN` then running `FSCK` on the
# running disk (T13) reads back zero unreferenced or missing objects (no mutated-away or patch-part
# blobs left behind), and that `_pool_meta` survives. Teardown is fail-closed (spec rev.8 §5/§9): FORGET
# the disk, verify `PoolForgotten`, then rm.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

POOL_DIR="${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_TEST_UNIQUE_NAME}_04295_${RANDOM}"

rm -rf "${POOL_DIR:?}"
mkdir -p "${POOL_DIR}"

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
        $CLICKHOUSE_CLIENT --query "SYSTEM CAS GC RUN '${disk_name}'" > /dev/null
        leftovers=$($CLICKHOUSE_CLIENT --query "SYSTEM CAS FSCK '${disk_name}'" --format TSVWithNames \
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

count_pool_objects() {
    local n_blobs n_parts
    n_blobs=$(find "${POOL_DIR}/ca/blobs" "${POOL_DIR}/ca/packs" -type f 2>/dev/null | wc -l)
    n_parts=$(find "${POOL_DIR}/ca/trees" -type f 2>/dev/null | wc -l)
    echo $(( n_blobs + n_parts ))
}

DISK_NAME="ca_04295_${CLICKHOUSE_TEST_UNIQUE_NAME}_${RANDOM}"
DISK_DEF="disk(
    type = object_storage,
    object_storage_type = local,
    metadata_type = cas,
    cas_unsafe_remount_no_delay = 1,
    cas_server_root_id = '${CLICKHOUSE_DATABASE}_04295',
    name = '${DISK_NAME}',
    path = '${POOL_DIR}/',
    cas_gc_enabled = 1,
    cas_gc_interval_sec = 1)"

$CLICKHOUSE_CLIENT --query "DROP TABLE IF EXISTS t_cas_mut_leftovers SYNC"

BASELINE=$(count_pool_objects)

$CLICKHOUSE_CLIENT --query "
CREATE TABLE t_cas_mut_leftovers (a UInt64, v UInt64, s String)
ENGINE = MergeTree ORDER BY a
SETTINGS disk = ${DISK_DEF}, enable_block_number_column = 1, enable_block_offset_column = 1"

# Several distinct inserts -> several distinct parts/blobs.
for i in 0 1 2 3; do
    $CLICKHOUSE_CLIENT --query "
        INSERT INTO t_cas_mut_leftovers
        SELECT number + ${i} * 100000, (number + ${i} * 100000) * 10, toString(number + ${i} * 100000)
        FROM numbers(100000)"
done

AFTER_INSERT=$(count_pool_objects)
if [ "$AFTER_INSERT" -gt "$BASELINE" ]; then
    echo "grew_above_baseline 1"
else
    echo "grew_above_baseline 0 (baseline=${BASELINE} after_insert=${AFTER_INSERT})"
fi

# Heavy mutation (rewrites the v column; a/s carry forward by reference -> shared blobs).
$CLICKHOUSE_CLIENT --query "ALTER TABLE t_cas_mut_leftovers UPDATE v = v + 1 WHERE a % 2 = 0 SETTINGS mutations_sync = 2"
# Heavy mutation: delete part of the data.
$CLICKHOUSE_CLIENT --query "ALTER TABLE t_cas_mut_leftovers DELETE WHERE a % 5 = 0 SETTINGS mutations_sync = 2"
# Patch part: forced lightweight-update DELETE (throws if unsupported, so success == patch path).
$CLICKHOUSE_CLIENT --query "
    DELETE FROM t_cas_mut_leftovers WHERE a % 7 = 0
    SETTINGS enable_lightweight_update = 1, lightweight_delete_mode = 'lightweight_update_force', lightweight_deletes_sync = 2"

# Self-checking row count: a ranges over [0, 400000); the two deletes drop a%5=0 and a%7=0
# (the UPDATE does not change the row count), so the survivors are exactly a%5!=0 AND a%7!=0.
$CLICKHOUSE_CLIENT --query "
SELECT 'rows_after_mutations_correct',
       count() = (SELECT count() FROM numbers(400000) WHERE number % 5 != 0 AND number % 7 != 0)
FROM t_cas_mut_leftovers"

# Drop: every ref (original, mutated, and patch parts) is unlinked; all blobs/footers become GC fodder.
$CLICKHOUSE_CLIENT --query "DROP TABLE t_cas_mut_leftovers SYNC"

# Drain GC: the FSCK columns asserted below must read zero.
drain_gc_until_fsck_zero "${DISK_NAME}" "blobs_unreferenced manifests_unreferenced blobs_missing manifests_missing_or_mismatched intents_listed" || exit 1

# FSCK runs directly on the running disk (T13): a reachability audit that must read back zero
# unreferenced or missing objects.
$CLICKHOUSE_CLIENT --query "SYSTEM CAS FSCK '${DISK_NAME}'" --format TSVWithNames \
    | awk -F'\t' 'function total(a, b) { return ($col[a] == "\\N" || $col[b] == "\\N") ? "NULL" : $col[a] + $col[b] }
                  NR==1 { for (i = 1; i <= NF; i++) col[$i] = i; next }
                  { print "fsck_status", $col["status"]; print "fsck_unreachable", total("blobs_unreferenced", "manifests_unreferenced"); print "fsck_dangling", total("blobs_missing", "manifests_missing_or_mismatched") }'

if [ -f "${POOL_DIR}/ca/_pool_meta" ]; then
    echo "pool_meta_present 1"
else
    echo "pool_meta_present 0"
fi

# Fail-closed teardown (spec rev.8 §5/§9): FORGET the disk (force-Vanish, node-local; the table is
# already dropped above), verify it reads exactly `PoolForgotten` in `system.cas_disks`, and only
# then rm. A failed FORGET or an unexpected lifecycle aborts with the pool dir left in place. FORGET logs
# an operator WARNING; the harness runs the client at --send_logs_level=warning, so that expected warning
# would stream to stderr and be flagged as a failure -- suppress it for this call.
$CLICKHOUSE_CLIENT --allow_repeated_settings --send_logs_level=fatal \
    --query "SYSTEM CAS FORGET '${DISK_NAME}'" || {
    echo "FORGET failed — leaving pool dir in place (fail-closed)"; exit 1; }
LIFECYCLE=$($CLICKHOUSE_CLIENT --query "
    SELECT state FROM system.cas_disks
    WHERE disk_name = '${DISK_NAME}'")
[ "${LIFECYCLE}" = "PoolForgotten" ] || {
    echo "unexpected lifecycle after FORGET: ${LIFECYCLE}"; exit 1; }

rm -rf "${POOL_DIR:?}"   # safe: FORGET stopped and joined every CAS thread for this disk
