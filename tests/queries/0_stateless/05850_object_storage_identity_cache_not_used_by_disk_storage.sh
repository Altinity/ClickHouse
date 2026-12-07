#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel, no-replicated-database, no-distributed-cache, no-encrypted-storage, no-cas-storage
# Tag no-fasttest: uses the S3 disk through the mock S3 server
# Tag no-parallel: the identity cache and the failpoint are process-global
# Tag no-replicated-database, no-distributed-cache: the backup is restored into the database of the test
# Tag no-encrypted-storage, no-cas-storage: the backup goes to a fixed plain S3 disk of the test config

# The identity cache serves data lake files, which are immutable. The storage of a disk keeps mutable objects, so a
# restore from a backup on an S3 disk must not put entries into the cache, also when a data lake table is created on the
# same disk. The failpoint that lets any S3 storage use the cache makes the same restore fill it, which shows that the
# metric used here can see such a use.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

fail()
{
    echo "FAIL: $*" >&2
    exit 1
}

DISK=s3_plain_disk
TABLE="t_${CLICKHOUSE_DATABASE}_${RANDOM}"
cleanup()
{
    ${CLICKHOUSE_CLIENT} -q "SYSTEM DISABLE FAILPOINT object_storage_identity_cache_for_mutable_data" >/dev/null 2>&1
    ${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS ${TABLE}" >/dev/null 2>&1
}
trap cleanup EXIT

cells()
{
    ${CLICKHOUSE_CLIENT} -q "SELECT value FROM system.metrics WHERE metric = 'ObjectStorageIdentityCacheCells' FORMAT TabSeparated"
}

# Restoring from a backup on the disk reads the backup files through the storage of the disk, which asks it for the size of
# every file.
backup_name="${TABLE}_backup"
${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS ${TABLE}" || fail "drop failed"
${CLICKHOUSE_CLIENT} -q "CREATE TABLE ${TABLE} (c0 Int32) ENGINE = MergeTree ORDER BY c0" || fail "create failed"
${CLICKHOUSE_CLIENT} -q "INSERT INTO ${TABLE} VALUES (1), (2), (3)" || fail "insert failed"
${CLICKHOUSE_CLIENT} -q "BACKUP TABLE ${TABLE} TO Disk('${DISK}', '${CLICKHOUSE_TEST_UNIQUE_NAME}/${backup_name}') FORMAT Null" || fail "backup failed"

restore()
{
    local qid=$1
    ${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS ${TABLE}" || fail "drop failed"
    ${CLICKHOUSE_CLIENT} --query_id "${qid}" -q "RESTORE TABLE ${TABLE} FROM Disk('${DISK}', '${CLICKHOUSE_TEST_UNIQUE_NAME}/${backup_name}') FORMAT Null" \
        || fail "restore ${qid} failed"
    local rows
    rows=$(${CLICKHOUSE_CLIENT} -q "SELECT sum(c0) FROM ${TABLE}" 2>&1) || fail "read after ${qid} failed: ${rows}"
    [[ $rows == "6" ]] || fail "read after ${qid} returned '${rows}', expected 6"
}

# A data lake table on the same disk gets an immutable view of the storage. It must not mark the storage of the disk.
lake_table="${TABLE}_lake"
${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS ${lake_table}" || fail "drop lake failed"
${CLICKHOUSE_CLIENT} -q "CREATE TABLE ${lake_table} (c0 Int32) ENGINE = Iceberg('05850_not_used_by_disk/${CLICKHOUSE_TEST_UNIQUE_NAME}/', 'Parquet') SETTINGS disk = '${DISK}'" \
    || fail "create lake failed"
${CLICKHOUSE_CLIENT} -q "DROP TABLE ${lake_table}" || fail "drop lake failed"

${CLICKHOUSE_CLIENT} -q "SYSTEM CLEAR OBJECT STORAGE IDENTITY CACHE" || fail "clear identity cache failed"
restore "idcache_disk_storage_off_${CLICKHOUSE_DATABASE}"
off=$(cells) || fail "reading the metric failed"
[[ $off == "0" ]] || fail "a restore from ${DISK} put ${off} entries into the identity cache, expected 0"

${CLICKHOUSE_CLIENT} -q "SYSTEM ENABLE FAILPOINT object_storage_identity_cache_for_mutable_data" || fail "enable failpoint failed"
restore "idcache_disk_storage_on_${CLICKHOUSE_DATABASE}"
on=$(cells) || fail "reading the metric failed"
[[ $on -ge 1 ]] || fail "with the failpoint the restore put ${on} entries into the identity cache, expected >= 1: the check above sees nothing"

echo OK
