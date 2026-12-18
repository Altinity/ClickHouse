#!/usr/bin/env bash
# Tags: no-fasttest, no-random-settings, no-random-merge-tree-settings
# Publish steps of one INSERT into a warm namespace on a content-addressed disk, from `system.cas_log`: the
# manifest, the ref-log append that precommits it, the one that publishes the part under its temporary name, and
# the one that moves it to its final name. The request counts of the store-level sequence are pinned by
# `CASRefWriterAppendLane.InsertIsOneManifestCreateAndThreeLogCreates`. The ref, manifest and catalog requests of
# an insert and of a merge are pinned by `test_cas_s3::test_ref_and_manifest_requests_per_insert_and_merge`.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

D="${CLICKHOUSE_DATABASE}_rp1"
DISK="disk(type = object_storage, object_storage_type = local, metadata_type = cas, cas_unsafe_remount_no_delay = 1, cas_server_root_id = '${D}', name = '${D}', path = '${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_TEST_UNIQUE_NAME}_rp1/', cas_gc_enabled = 0)"

${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS t_rp1 SYNC"
${CLICKHOUSE_CLIENT} -q "CREATE TABLE t_rp1 (a UInt64, v UInt64) ENGINE = MergeTree ORDER BY a SETTINGS disk = ${DISK}, min_bytes_for_full_part_storage = 0"
${CLICKHOUSE_CLIENT} -q "SYSTEM STOP MERGES t_rp1"
# The first insert creates the namespace; the measured ones land in a warm one.
${CLICKHOUSE_CLIENT} -q "INSERT INTO t_rp1 SELECT number, number FROM numbers(1000)"
for i in 1 2 3; do
    ${CLICKHOUSE_CLIENT} -q "INSERT INTO t_rp1 SELECT number, number FROM numbers(1000) SETTINGS log_comment = '${D}_insert_${i}'"
done
${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log, cas_log"
${CLICKHOUSE_CLIENT} -q "
    SELECT 'publish_rows_per_insert', groupUniqArray(rows), count()
    FROM
    (
        SELECT (countIf(c.event_type = 'ManifestWrite'), countIf(c.event_type = 'PrecommitAdd'), countIf(c.event_type = 'RefPublish'), countIf(c.event_type = 'RefMove')) AS rows
        FROM system.query_log AS q
        LEFT JOIN (SELECT query_id, event_type FROM system.cas_log WHERE disk_name = '${D}') AS c ON c.query_id = q.query_id
        WHERE q.type = 'QueryFinish' AND q.current_database = currentDatabase() AND q.log_comment LIKE '${D}_insert_%'
        GROUP BY q.query_id
    )"
${CLICKHOUSE_CLIENT} -q "DROP TABLE t_rp1 SYNC"
${CLICKHOUSE_CLIENT} --allow_repeated_settings --send_logs_level=fatal -q "SYSTEM CAS FORGET '${D}'"
rm -rf "${CLICKHOUSE_DISKS_FILES:?}/${CLICKHOUSE_TEST_UNIQUE_NAME:?}_rp1"
