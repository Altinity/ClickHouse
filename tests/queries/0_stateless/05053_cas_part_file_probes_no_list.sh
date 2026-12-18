#!/usr/bin/env bash
# Tags: no-fasttest
# ^ cas is an object-storage metadata type; keep it off the minimal fasttest image.

# ATTACH of a table on a cas disk reloads every part through checkSize, which asks existsDirectory for
# every checksum entry of every part. The LIST count of the `existsDirectory` probes alone is pinned by
# `CASDirectoryProbes.CheckSizeProbesOfFiftyPartsAddNoList`. This test checks that the parts load. The LIST
# count of the ATTACH is pinned by `test_cas_s3::test_attach_lists_do_not_grow_with_parts`.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

DISK="disk(type = object_storage, object_storage_type = local, metadata_type = cas, cas_unsafe_remount_no_delay = 1,
    cas_server_root_id = '${CLICKHOUSE_DATABASE}_cas95',
    name = '${CLICKHOUSE_DATABASE}_cas95_cas',
    path = '${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_DATABASE}_cas95_cas_pool/')"

for n in 20 200; do
    ${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS t_$n"
    ${CLICKHOUSE_CLIENT} -q "CREATE TABLE t_$n (a UInt64) ENGINE = MergeTree ORDER BY a
        SETTINGS disk = $DISK, max_bytes_to_merge_at_max_space_in_pool = 1"
    # One row per block, one block per part: n parts from one INSERT.
    ${CLICKHOUSE_CLIENT} -q "INSERT INTO t_$n SELECT number FROM numbers($n)
        SETTINGS max_block_size = 1, min_insert_block_size_rows = 1, min_insert_block_size_bytes = 1"
    ${CLICKHOUSE_CLIENT} -q "SELECT 'parts_$n', count() FROM system.parts
        WHERE database = currentDatabase() AND table = 't_$n' AND active"
    ${CLICKHOUSE_CLIENT} -q "DETACH TABLE t_$n"
    ${CLICKHOUSE_CLIENT} -q "ATTACH TABLE t_$n"
    ${CLICKHOUSE_CLIENT} -q "SELECT 'rows_after_attach_$n', count() FROM t_$n"
done

${CLICKHOUSE_CLIENT} -q "DROP TABLE t_20"
${CLICKHOUSE_CLIENT} -q "DROP TABLE t_200"
${CLICKHOUSE_CLIENT} -q "SELECT 'dropped_ok'"

# FORGET logs an operator WARNING (the decommission is deliberately prominent in the server log); the
# clickhouse-test harness runs the client at --send_logs_level=warning, which would stream that expected
# warning to stderr and be flagged as a failure. Suppress it for the FORGET call only.
${CLICKHOUSE_CLIENT} --send_logs_level=fatal -q "SYSTEM CAS FORGET '${CLICKHOUSE_DATABASE}_cas95_cas'"
