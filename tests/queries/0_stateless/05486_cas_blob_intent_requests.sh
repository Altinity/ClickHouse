#!/usr/bin/env bash
# Tags: no-fasttest, no-random-settings, no-random-merge-tree-settings
# ^ cas is an object-storage metadata type; keep it off the minimal fasttest image. Randomized settings could
#   split the insert into several parts, and then blobs shared between parts would change the counts.

# What one `INSERT` into a content-addressed disk does with each blob, from `system.query_log` and `system.cas_log`.
# A writer publishes a new body, reuses an existing body without a deletion intent, and publishes a fresh body over
# one with an intent:
#   1. new content:                    written
#   2. the same content again:         reused
#   3. after DROP and the condemning GC round, the body is still there with its intent:
#                                      intent observed, written
#   4. after DROP and the rounds that delete the body:
#                                      written
# N is the number of blobs the first insert creates. Every other count is stated in terms of N, so the test does
# not depend on how many files a part has. A mismatch prints the counters it saw.
# The requests behind each case are checked in `test_cas_s3/test.py::test_blob_requests_per_insert`.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

DISK_NAME="${CLICKHOUSE_DATABASE}_05486_cas"
POOL_DIR="${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_TEST_UNIQUE_NAME}_05486"
# The interval is long enough that no background round runs: only `SYSTEM CAS GC RUN` advances the pool.
DISK="disk(type = object_storage, object_storage_type = local, metadata_type = cas, cas_unsafe_remount_no_delay = 1,
    cas_server_root_id = '${CLICKHOUSE_DATABASE}_05486',
    cas_gc_enabled = 1, cas_gc_interval_sec = 100000,
    name = '${DISK_NAME}',
    path = '${POOL_DIR}/')"

rm -rf "${POOL_DIR:?}"

CLIENT="${CLICKHOUSE_CLIENT} --send_logs_level=error"

for t in t1 t2 t3
do
    ${CLIENT} -q "DROP TABLE IF EXISTS ${t} SYNC"
    ${CLIENT} -q "CREATE TABLE ${t} (a UInt64, b UInt64) ENGINE = MergeTree ORDER BY a SETTINGS disk = ${DISK}"
    ${CLIENT} -q "SYSTEM STOP MERGES ${t}"
done

INSERT_SELECT="SELECT number, number * 7 FROM numbers(1000)"
Q_NEW="${CLICKHOUSE_DATABASE}_05486_new"
Q_DUPLICATE="${CLICKHOUSE_DATABASE}_05486_duplicate"
Q_CONDEMNED="${CLICKHOUSE_DATABASE}_05486_condemned"
Q_DELETED="${CLICKHOUSE_DATABASE}_05486_deleted"

# One round of `SYSTEM CAS GC RUN`: prints "<status> <blobs_newly_condemned> <blobs_scheduled_for_deletion> <blob_deletes_answered>
# <blob_delete_failures>".
gc_round()
{
    ${CLIENT} -q "SYSTEM CAS GC RUN '${DISK_NAME}'" --format TSVWithNames \
        | awk -F'\t' 'NR == 1 { for (i = 1; i <= NF; i++) col[$i] = i; next }
                      { print $col["status"], $col["blobs_newly_condemned"], $col["blobs_scheduled_for_deletion"], $col["blob_deletes_answered"],
                                    $col["blob_delete_failures"] }'
}

# 1. New content.
${CLIENT} --query_id "${Q_NEW}" -q "INSERT INTO t1 ${INSERT_SELECT}"
${CLIENT} -q "SYSTEM FLUSH LOGS query_log"
N=$(${CLIENT} -q "
    SELECT ProfileEvents['CASBlobsWritten'] FROM system.query_log
    WHERE current_database = currentDatabase() AND query_id = '${Q_NEW}' AND type = 'QueryFinish'")
if ! [[ "${N}" =~ ^[0-9]+$ ]] || [ "${N}" -eq 0 ]
then
    echo "FAIL: the first insert created no blob (N='${N}')"
    exit 1
fi

# 2. The same content again, into the same table: every body exists and has no intent.
${CLIENT} --query_id "${Q_DUPLICATE}" -q "INSERT INTO t1 ${INSERT_SELECT}"

# 3. Drop every reference, then stop at the first round that condemns. Its intents exist and no body is deleted yet.
${CLIENT} -q "DROP TABLE t1 SYNC"
CONDEMN_ROUND=""
for _ in $(seq 1 40)
do
    read -r STATUS CONDEMNED CONFIRMED ANSWERED _ <<< "$(gc_round)"
    if [ "${CONDEMNED:-0}" -gt 0 ]
    then
        CONDEMN_ROUND="${STATUS} ${CONDEMNED} ${CONFIRMED} ${ANSWERED}"
        break
    fi
done
echo "condemning round: status blobs_newly_condemned blobs_scheduled_for_deletion blob_deletes_answered = $([ "${CONDEMN_ROUND}" = "Ok ${N} ${N} 0" ] && echo ok || echo "${CONDEMN_ROUND:-none}")"
${CLIENT} --query_id "${Q_CONDEMNED}" -q "INSERT INTO t2 ${INSERT_SELECT}"

# 4. Drop again and run rounds until the bodies are deleted: the round that moves the intents to the new bodies,
#    then the round that deletes.
${CLIENT} -q "DROP TABLE t2 SYNC"
DELETE_ROUND=""
for _ in $(seq 1 40)
do
    read -r _ _ _ ANSWERED FAILED <<< "$(gc_round)"
    if [ "${ANSWERED:-0}" -gt 0 ]
    then
        DELETE_ROUND="${ANSWERED} ${FAILED}"
        break
    fi
done
echo "bodies deleted by the first deleting round (answered, failures): $([ "${DELETE_ROUND}" = "${N} 0" ] && echo ok || echo "${DELETE_ROUND:-none} of ${N} 0")"
${CLIENT} --query_id "${Q_DELETED}" -q "INSERT INTO t3 ${INSERT_SELECT}"

${CLIENT} -q "SYSTEM FLUSH LOGS query_log, cas_log"

# Prints "ok" when the counters equal the expectation, else the counters seen:
# (intents found by the reuse check, blobs reused, blobs written).
check_blobs()
{
    local label=$1 query_id=$2 expected=$3
    ${CLIENT} -q "
        SELECT '${label}', if(seen = ${expected}, 'ok', toString(seen))
        FROM
        (
            SELECT (
                    (
                        SELECT count() FROM system.cas_log
                        WHERE query_id = '${query_id}' AND event_type = 'BlobIntentObserve' AND status = 'Ok'
                    ),
                    ProfileEvents['CASBlobsReused'], ProfileEvents['CASBlobsWritten']) AS seen
            FROM system.query_log
            WHERE current_database = currentDatabase() AND query_id = '${query_id}' AND type = 'QueryFinish'
        )"
}

check_blobs "new content" "${Q_NEW}" "(0, 0, ${N})"
check_blobs "duplicate" "${Q_DUPLICATE}" "(0, ${N}, 0)"
check_blobs "duplicate after the condemning round" "${Q_CONDEMNED}" "(${N}, 0, ${N})"
check_blobs "duplicate after the body delete" "${Q_DELETED}" "(0, 0, ${N})"

${CLIENT} -q "DROP TABLE t3 SYNC"
# FORGET logs an operator WARNING; keep it off the client's stderr.
${CLICKHOUSE_CLIENT} --send_logs_level=fatal -q "SYSTEM CAS FORGET '${DISK_NAME}'"
rm -rf "${POOL_DIR:?}"
