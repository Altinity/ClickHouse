#!/usr/bin/env bash
# Tags: no-fasttest, no-ordinary-database, no-replicated-database, no-shared-merge-tree, no-parallel
# no-fasttest: cas is an object-storage metadata type; not available on the minimal fasttest image.
# no-ordinary-database, no-replicated-database, no-shared-merge-tree: uses transactions.
# no-parallel: enables a server-wide failpoint.

# `COMMIT` records the commit number of each part from a `noexcept` callback. On a content-addressed
# disk that write moves the committed ref to a new manifest. The write fails once; it must be retried,
# reach the disk, and leave the transaction visible. The failure is injected before the disk is
# touched, so the disk itself refuses nothing here.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh
# shellcheck source=./transactions.lib
. "$CUR_DIR"/transactions.lib

DISK_NAME="${CLICKHOUSE_DATABASE}_cmr"
POOL_DIR="${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_TEST_UNIQUE_NAME}_cmr"

function cleanup()
{
    $CLICKHOUSE_CLIENT -q "SYSTEM DISABLE FAILPOINT transaction_metadata_store_fail" ||:
}
trap cleanup EXIT

function repoint_rows()
{
    $CLICKHOUSE_CLIENT -q "SYSTEM FLUSH LOGS cas_log"
    $CLICKHOUSE_CLIENT -q "SELECT count() FROM system.cas_log
        WHERE disk_name = '${DISK_NAME}' AND event_type = 'RefRepoint' AND status = 'Ok'"
}

$CLICKHOUSE_CLIENT -q "
    CREATE TABLE t_cas_commit_retry (k Int64) ENGINE = MergeTree ORDER BY k
    SETTINGS disk = disk(type = object_storage, object_storage_type = local, metadata_type = cas,
        cas_unsafe_remount_no_delay = 1, cas_gc_enabled = 0, cas_server_root_id = '${DISK_NAME}', name = '${DISK_NAME}',
        path = '${POOL_DIR}/'), old_parts_lifetime = 3600;
    SYSTEM STOP MERGES t_cas_commit_retry;
"
uuid=$($CLICKHOUSE_CLIENT -q "SELECT uuid FROM system.tables WHERE database = currentDatabase() AND name = 't_cas_commit_retry'")

tx_sync 1 "BEGIN TRANSACTION"
tx_sync 1 "INSERT INTO t_cas_commit_retry VALUES (1)"
tid=$(tx 1 "SELECT transactionID()" | cut -f2)

repoints_before=$(repoint_rows)
$CLICKHOUSE_CLIENT -q "SYSTEM ENABLE FAILPOINT transaction_metadata_store_fail"
tx_sync 1 "COMMIT"
echo "repoints made by the commit: $(($(repoint_rows) - repoints_before))"

$CLICKHOUSE_CLIENT -q "SYSTEM FLUSH LOGS text_log, transactions_info_log"
$CLICKHOUSE_CLIENT -q "
    SELECT
        'failed once', countIf(message LIKE 'Cannot store transaction metadata for part % of ${CLICKHOUSE_DATABASE}.t_cas_commit_retry (${uuid}), will retry%'),
        'stored on the second attempt', countIf(message LIKE 'Stored transaction metadata for part % of ${CLICKHOUSE_DATABASE}.t_cas_commit_retry (${uuid}) after 2 attempts')
    FROM system.text_log WHERE event_date >= yesterday()"
csn=$($CLICKHOUSE_CLIENT -q "SELECT csn FROM system.transactions_info_log WHERE type = 'Commit' AND tid = ${tid} ORDER BY event_time DESC LIMIT 1")
$CLICKHOUSE_CLIENT -q "
    SELECT 'parts with the commit number', count() FROM system.parts
    WHERE database = currentDatabase() AND table = 't_cas_commit_retry' AND active AND creation_csn = ${csn}"
# The parts in memory can hold a commit number that never reached the disk, so read the stored `txn_version.txt` too: a
# small file is inline in the manifest. The manifest of the part also names `columns.txt`; the temporary manifest that
# protects the new file does not. GC is off to keep the files in place while they are read.
${CLICKHOUSE_LOCAL} -q "
    SELECT 'part manifests with the commit number', count() FROM
    (
        SELECT _path FROM file('${POOL_DIR}/ca/cas/manifests/**/*.zst', 'LineAsString')
        GROUP BY _path HAVING countIf(line = 'creation_csn: ${csn}') > 0 AND countIf(line LIKE '%columns.txt%') > 0
    )"
$CLICKHOUSE_CLIENT -q "SELECT 'rows after commit', count() FROM t_cas_commit_retry"
$CLICKHOUSE_CLIENT -q "DETACH TABLE t_cas_commit_retry; ATTACH TABLE t_cas_commit_retry"
$CLICKHOUSE_CLIENT -q "SELECT 'rows after reattach', count() FROM t_cas_commit_retry"

# FORGET logs an operator WARNING; keep it off the client's stderr. The server still uses the pool until both succeed.
$CLICKHOUSE_CLIENT -q "DROP TABLE t_cas_commit_retry SYNC" &&
    $CLICKHOUSE_CLIENT --allow_repeated_settings --send_logs_level=fatal -q "SYSTEM CAS FORGET '${DISK_NAME}'" &&
    rm -rf "${POOL_DIR:?}"
