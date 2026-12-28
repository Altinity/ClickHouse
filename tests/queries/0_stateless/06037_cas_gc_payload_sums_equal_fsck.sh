#!/usr/bin/env bash
# Tags: no-fasttest
# ^ cas is an object-storage metadata type; keep it off the minimal fasttest image.

# The blob figures GC keeps in its fold seal equal what `SYSTEM CAS FSCK` counts by walking the refs, after inserts,
# a merge, a mutation and a drop of a table, then two GC rounds.

CLICKHOUSE_CLIENT_SERVER_LOGS_LEVEL=error

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

DISK="${CLICKHOUSE_DATABASE}_06037_cas"
POOL_DIR="${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_TEST_UNIQUE_NAME}_06037"
rm -rf "${POOL_DIR:?}"

DISK_DEFINITION="disk(
    type = object_storage,
    object_storage_type = local,
    metadata_type = cas,
    cas_unsafe_remount_no_delay = 1,
    cas_server_root_id = '${CLICKHOUSE_DATABASE}_06037',
    name = '${DISK}',
    path = '${POOL_DIR}/',
    cas_gc_enabled = 1,
    cas_gc_interval_sec = 100000)"

${CLICKHOUSE_CLIENT} --multiline -q """
DROP TABLE IF EXISTS t1 SYNC;
DROP TABLE IF EXISTS t2 SYNC;

CREATE TABLE t1 (a UInt64, s String) ENGINE = MergeTree ORDER BY a
SETTINGS old_parts_lifetime = 0, cleanup_delay_period = 1, max_cleanup_delay_period = 1, cleanup_delay_period_random_add = 0,
    disk = ${DISK_DEFINITION};
CREATE TABLE t2 (a UInt64, s String) ENGINE = MergeTree ORDER BY a
SETTINGS old_parts_lifetime = 0, disk = ${DISK_DEFINITION};

INSERT INTO t1 SELECT number, toString(number) FROM numbers(1000);
INSERT INTO t1 SELECT number + 1000, toString(number) FROM numbers(1000);
INSERT INTO t1 SELECT number + 2000, toString(number) FROM numbers(1000);
INSERT INTO t2 SELECT number, toString(number * 7) FROM numbers(1000);
INSERT INTO t2 SELECT number + 1000, toString(number * 7) FROM numbers(1000);
INSERT INTO t2 SELECT number + 2000, toString(number * 7) FROM numbers(1000);

OPTIMIZE TABLE t1 FINAL;
ALTER TABLE t1 UPDATE s = concat(s, 'x') WHERE a % 2 = 0 SETTINGS mutations_sync = 2;
SYSTEM STOP MERGES t1;
SYSTEM STOP MERGES t2;
DROP TABLE t2 SYNC;
"""

# The merge and the mutation leave inactive parts of t1; the figures are compared once they are removed.
for _ in $(seq 1 120)
do
    INACTIVE=$(${CLICKHOUSE_CLIENT} -q "SELECT count() FROM system.parts WHERE database = currentDatabase() AND table = 't1' AND NOT active")
    [ "${INACTIVE}" = "0" ] && break
    sleep 0.5
done
echo "no inactive parts of t1 left: ${INACTIVE}"

${CLICKHOUSE_CLIENT} -q "SYSTEM CAS GC RUN '${DISK}'" > /dev/null
${CLICKHOUSE_CLIENT} -q "SYSTEM CAS GC RUN '${DISK}'" > /dev/null

# `FSCK` walks committed owners only, while the GC figures also count precommits. They are comparable here because
# nothing is in flight: merges are stopped, the mutation is synchronous and the drop of `t2` removed its owners.
FSCK=$(${CLICKHOUSE_CLIENT} --format TSVWithNames -q "SYSTEM CAS FSCK '${DISK}'")

# The value of one column of the `SYSTEM CAS FSCK` row; -1 when it is missing or not a number.
fsck_value()
{
    local value
    value=$(echo "$FSCK" | awk -F'\t' -v name="$1" 'NR == 1 { for (i = 1; i <= NF; i++) if ($i == name) col = i; next } { print $col }')
    [[ "$value" =~ ^[0-9]+$ ]] && echo "$value" || echo "-1"
}

echo "figure, known, equal to fsck, not zero"
for FIELD in blob_references_payload_bytes blobs_referenced blob_references
do
    ${CLICKHOUSE_CLIENT} -q "
        SELECT '${FIELD}', ${FIELD} IS NOT NULL, ${FIELD} = $(fsck_value ${FIELD}), ${FIELD} > 0
        FROM system.cas_gc WHERE disk_name = '${DISK}'"
done

${CLICKHOUSE_CLIENT} -q "DROP TABLE t1 SYNC"
# FORGET logs an operator WARNING; keep it off the client's stderr.
${CLICKHOUSE_CLIENT} --send_logs_level=fatal -q "SYSTEM CAS FORGET '${DISK}'"
rm -rf "${POOL_DIR:?}"
