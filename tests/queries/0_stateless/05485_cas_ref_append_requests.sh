#!/usr/bin/env bash
# Tags: no-fasttest, no-random-settings, no-random-merge-tree-settings
# ^ cas is an object-storage metadata type; keep it off the minimal fasttest image. Randomized settings could
#   move the steps out of the measured query.

# The publish steps of an insert and of a merge, per query, from `system.cas_log`: manifests written, parts
# precommitted, published, moved, repointed and dropped. That an ordinary ref-log append is one create of
# `_log/{epoch,seq}`, with no `_ckpt` write and no read of `_ckpt` or of a log, is pinned by `CASRefWriterAppendLane`
# (`PositiveAppendIsOneCreate`, `MoveAppendIsOneCreate`, `InsertIsOneManifestCreateAndThreeLogCreates`); requests
# added above that layer are not.
# The first insert is not measured.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

DISK_NAME="${CLICKHOUSE_DATABASE}_05485_cas"
DISK="disk(type = object_storage, object_storage_type = local, metadata_type = cas, cas_unsafe_remount_no_delay = 1,
    cas_server_root_id = '${CLICKHOUSE_DATABASE}_05485',
    cas_gc_enabled = 0,
    name = '${DISK_NAME}',
    path = '${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_DATABASE}_05485_cas_pool/')"

Q1="${CLICKHOUSE_DATABASE}_05485_insert"

${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS t"
${CLICKHOUSE_CLIENT} -q "CREATE TABLE t (a UInt64) ENGINE = MergeTree ORDER BY a SETTINGS disk = $DISK"
${CLICKHOUSE_CLIENT} -q "INSERT INTO t SELECT number FROM numbers(10)"
${CLICKHOUSE_CLIENT} --query_id "$Q1" -q "INSERT INTO t SELECT number FROM numbers(10)"
${CLICKHOUSE_CLIENT} -q "OPTIMIZE TABLE t FINAL"
${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS cas_log"

# A merge writes its rows under the query id `<table uuid>::<result part>`, not under the id of `OPTIMIZE`.
MERGED=$(${CLICKHOUSE_CLIENT} -q "SELECT name FROM system.parts WHERE database = currentDatabase() AND table = 't' AND active")

for condition in "query_id = '$Q1'" "endsWith(query_id, '::${MERGED}')"
do
    ${CLICKHOUSE_CLIENT} -q "
        SELECT countIf(event_type = 'ManifestWrite'), countIf(event_type = 'PrecommitAdd'), countIf(event_type = 'RefPublish'), countIf(event_type = 'RefMove'),
               countIf(event_type = 'RefRepoint'), countIf(event_type = 'RefDrop')
        FROM system.cas_log
        WHERE disk_name = '${DISK_NAME}' AND $condition"
done

# An insert publishes its part without reading a manifest back: no manifest body is fetched from the store, with
# the decode cache on or off.
${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log"
${CLICKHOUSE_CLIENT} -q "
    SELECT ProfileEvents['CASPartFolderManifestGets']
    FROM system.query_log
    WHERE current_database = currentDatabase() AND query_id = '$Q1' AND type = 'QueryFinish'"

${CLICKHOUSE_CLIENT} -q "DROP TABLE t"

# FORGET logs an operator WARNING; the harness runs the client at --send_logs_level=warning, which would
# stream that expected warning to stderr and be flagged as a failure. Suppress it for the FORGET call only.
${CLICKHOUSE_CLIENT} --send_logs_level=fatal -q "SYSTEM CAS FORGET '${DISK_NAME}'"
