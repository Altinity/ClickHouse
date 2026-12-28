#!/usr/bin/env bash
# Tags: no-fasttest, no-random-settings, no-random-merge-tree-settings
# ^ cas is an object-storage metadata type; keep it off the minimal fasttest image. Randomized settings could
#   split the insert into several parts, and then one insert could reuse blobs of its own earlier part.

# Object events of one `INSERT` into a content-addressed disk, from `system.query_log`. The first insert uploads
# every blob; the same rows inserted into a second table on the same disk reuse all of them. Each insert writes one
# part manifest.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

DISK_NAME="${CLICKHOUSE_DATABASE}_05819_cas"
POOL_DIR="${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_TEST_UNIQUE_NAME}_05819"
DISK="disk(type = object_storage, object_storage_type = local, metadata_type = cas, cas_unsafe_remount_no_delay = 1,
    cas_server_root_id = '${CLICKHOUSE_DATABASE}_05819',
    cas_gc_enabled = 1, cas_gc_interval_sec = 100000,
    name = '${DISK_NAME}',
    path = '${POOL_DIR}/')"

rm -rf "${POOL_DIR:?}"

CLIENT="${CLICKHOUSE_CLIENT} --send_logs_level=error"

for t in t1 t2
do
    ${CLIENT} -q "DROP TABLE IF EXISTS ${t} SYNC"
    ${CLIENT} -q "CREATE TABLE ${t} (a UInt64, b UInt64) ENGINE = MergeTree ORDER BY a SETTINGS disk = ${DISK}"
    ${CLIENT} -q "SYSTEM STOP MERGES ${t}"
done

INSERT_SELECT="SELECT number, number * 7 FROM numbers(1000)"
Q_FIRST="${CLICKHOUSE_DATABASE}_05819_first"
Q_SECOND="${CLICKHOUSE_DATABASE}_05819_second"

${CLIENT} --query_id "${Q_FIRST}" -q "INSERT INTO t1 ${INSERT_SELECT}"
${CLIENT} --query_id "${Q_SECOND}" -q "INSERT INTO t2 ${INSERT_SELECT}"
${CLIENT} -q "SYSTEM FLUSH LOGS query_log"

${CLIENT} -q "
    WITH
        (SELECT ProfileEvents FROM system.query_log
         WHERE current_database = currentDatabase() AND query_id = '${Q_FIRST}' AND type = 'QueryFinish') AS first,
        (SELECT ProfileEvents FROM system.query_log
         WHERE current_database = currentDatabase() AND query_id = '${Q_SECOND}' AND type = 'QueryFinish') AS second
    SELECT
        first['CASBlobsWritten'] > 0 AND first['CASBlobsReused'] = 0 AS first_writes,
        second['CASBlobsWritten'] = 0 AND second['CASBlobsReused'] > 0 AS second_reuses,
        second['CASBlobsReused'] = first['CASBlobsWritten'] AS same_blob_count,
        second['CASBlobsReusedBytes'] = first['CASBlobsWrittenBytes'] AS same_payload_bytes,
        first['CASManifestsWritten'] AS first_manifests,
        second['CASManifestsWritten'] AS second_manifests
    FORMAT TSVWithNames"

${CLIENT} -q "DROP TABLE t1 SYNC"
${CLIENT} -q "DROP TABLE t2 SYNC"
# FORGET logs an operator WARNING; keep it off the client's stderr.
${CLICKHOUSE_CLIENT} --send_logs_level=fatal -q "SYSTEM CAS FORGET '${DISK_NAME}'"
rm -rf "${POOL_DIR:?}"
