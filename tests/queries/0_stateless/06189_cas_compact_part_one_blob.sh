#!/usr/bin/env bash
# Tags: no-fasttest, no-random-settings, no-random-merge-tree-settings
# ^ cas is an object-storage metadata type; keep it off the minimal fasttest image. Randomized settings could split the
#   insert into several parts or make the part `Wide`.

# A `Compact` part on a content-addressed disk is one blob, `data.bin`: its small metadata files are kept in the part
# manifest. The small-parts advice of `docs/en/antalya/cas/deployment.md` rests on this. The inserted block is about 23 MiB
# uncompressed: above the default `min_bytes_for_wide_part` of 10 MiB, below the recommended 150 MiB, so the part is
# `Compact` only with the recommended setting.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

DISK_NAME="${CLICKHOUSE_DATABASE}_cob"
POOL_DIR="${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_TEST_UNIQUE_NAME}_cob"
DISK="disk(type = object_storage, object_storage_type = local, metadata_type = cas, cas_unsafe_remount_no_delay = 1,
    cas_server_root_id = '${CLICKHOUSE_DATABASE}_cob', name = '${DISK_NAME}', path = '${POOL_DIR}/')"
QUERY_ID="${CLICKHOUSE_DATABASE}_cob_insert"

rm -rf "${POOL_DIR:?}"

${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS t_compact SYNC"
${CLICKHOUSE_CLIENT} -q "CREATE TABLE t_compact (a UInt64, b String) ENGINE = MergeTree ORDER BY a
    SETTINGS disk = ${DISK}, min_bytes_for_wide_part = 157286400"
${CLICKHOUSE_CLIENT} --query_id "${QUERY_ID}" -q "
    INSERT INTO t_compact SELECT number, concat(toString(number), repeat('x', 100)) FROM numbers(200000)"
${CLICKHOUSE_CLIENT} -q "
    SELECT 'part', part_type, part_storage_type, data_uncompressed_bytes BETWEEN 10485760 AND 157286400 FROM system.parts
    WHERE database = currentDatabase() AND table = 't_compact' AND active"
${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log"
${CLICKHOUSE_CLIENT} -q "
    SELECT 'blobs written', ProfileEvents['CASBlobsWritten'] FROM system.query_log
    WHERE current_database = currentDatabase() AND query_id = '${QUERY_ID}' AND type = 'QueryFinish'"
echo "blob objects $(find "${POOL_DIR}" -path '*/blobs/*' -type f ! -name '*.meta' | wc -l)"

${CLICKHOUSE_CLIENT} -q "DROP TABLE t_compact SYNC"
# FORGET logs an operator WARNING; keep it off the client's stderr.
${CLICKHOUSE_CLIENT} --send_logs_level=fatal -q "SYSTEM CAS FORGET '${DISK_NAME}'"
rm -rf "${POOL_DIR:?}"
