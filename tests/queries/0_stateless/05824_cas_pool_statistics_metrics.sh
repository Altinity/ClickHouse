#!/usr/bin/env bash
# Tags: no-fasttest
# ^ cas is an object-storage metadata type; keep it off the minimal fasttest image.

# The pool statistics of a CAS disk as asynchronous metrics `CAS<Name>_<disk>` and as columns of `system.cas_gc`:
# absent while unknown, equal to the columns after a GC round. The `CASFsck*` metrics appear after `SYSTEM CAS FSCK`.
# `CASGCPendingReclaim_<disk>` is gone.

CLICKHOUSE_CLIENT_SERVER_LOGS_LEVEL=error

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

DISK="${CLICKHOUSE_DATABASE}_05824_cas"
POOL_DIR="${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_TEST_UNIQUE_NAME}_05824"
rm -rf "${POOL_DIR:?}"

${CLICKHOUSE_CLIENT} --multiline -q """
DROP TABLE IF EXISTS t_cas_pool_statistics SYNC;

CREATE TABLE t_cas_pool_statistics (a UInt64, s String)
ENGINE = MergeTree ORDER BY a
SETTINGS disk = disk(
    type = object_storage,
    object_storage_type = local,
    metadata_type = cas,
    cas_unsafe_remount_no_delay = 1,
    cas_server_root_id = '${CLICKHOUSE_DATABASE}_05824',
    name = '${DISK}',
    path = '${POOL_DIR}/',
    cas_gc_enabled = 1,
    cas_gc_interval_sec = 100000);

INSERT INTO t_cas_pool_statistics SELECT number, toString(number) FROM numbers(1000);
"""

# Number of this disk's metrics whose name starts with the prefix.
count_metrics()
{
    ${CLICKHOUSE_CLIENT} -q "SYSTEM RELOAD ASYNCHRONOUS METRICS"
    ${CLICKHOUSE_CLIENT} -q "SELECT count() FROM system.asynchronous_metrics WHERE endsWith(metric, '_${DISK}') AND startsWith(metric, '$1')"
}

echo "before a round: pool statistics, fsck"
count_metrics 'CASPoolStatistics'
count_metrics 'CASFsck'

${CLICKHOUSE_CLIENT} -q "SYSTEM CAS GC RUN '${DISK}'" > /dev/null
${CLICKHOUSE_CLIENT} -q "SYSTEM RELOAD ASYNCHRONOUS METRICS"

echo "after a round: each value is known, its metric exists, and the metric equals the column"
${CLICKHOUSE_CLIENT} --multiline -q """
WITH
    (
        SELECT mapFromArrays(groupArray(replaceOne(metric, '_${DISK}', '')), groupArray(value))
        FROM system.asynchronous_metrics
        WHERE endsWith(metric, '_${DISK}') AND startsWith(metric, 'CAS')
    ) AS m,
    g AS (SELECT * FROM system.cas_gc WHERE disk_name = '${DISK}')
SELECT
    t.1 AS column_name,
    t.3 IS NOT NULL AS known,
    mapContains(m, t.2) AS has_metric,
    mapContains(m, t.2) AND m[t.2] = t.3 AS equal
FROM g
ARRAY JOIN [
    ('namespaces_live', 'CASPoolNamespacesLive', namespaces_live),
    ('namespaces_creating', 'CASPoolNamespacesCreating', namespaces_creating),
    ('namespaces_removing', 'CASPoolNamespacesRemoving', namespaces_removing),
    ('namespaces_stuck_removing', 'CASPoolNamespacesStuckRemoving', namespaces_stuck_removing),
    ('namespaces_held', 'CASPoolNamespacesHeld', namespaces_held),
    ('server_roots_live', 'CASPoolServerRootsLive', server_roots_live),
    ('server_roots_fenced', 'CASPoolServerRootsFenced', server_roots_fenced),
    ('ref_log_objects', 'CASPoolRefLogObjects', ref_log_objects),
    ('blobs_condemned', 'CASPoolBlobsCondemned', blobs_condemned),
    ('blobs_condemned_stored_bytes', 'CASPoolBlobsCondemnedStoredBytes', blobs_condemned_stored_bytes),
    ('blobs_referenced', 'CASPoolBlobsReferenced', blobs_referenced),
    ('blob_references', 'CASPoolBlobReferences', blob_references),
    ('blobs_referenced_payload_bytes', 'CASPoolBlobsReferencedPayloadBytes', blobs_referenced_payload_bytes),
    ('blob_references_payload_bytes', 'CASPoolBlobReferencesPayloadBytes', blob_references_payload_bytes),
    ('manifests_owned', 'CASPoolManifestsOwned', manifests_owned),
    ('manifests_owned_stored_bytes', 'CASPoolManifestsOwnedStoredBytes', manifests_owned_stored_bytes),
    ('inline_files', 'CASPoolInlineFiles', inline_files),
    ('inline_payload_bytes', 'CASPoolInlinePayloadBytes', inline_payload_bytes),
    ('statistics_generation', 'CASPoolStatisticsGeneration', statistics_generation)] AS t
"""

echo "what the round counted"
${CLICKHOUSE_CLIENT} -q "
    SELECT namespaces_live, namespaces_held, blobs_condemned, blobs_referenced > 0, blob_references >= blobs_referenced,
        statistics_time IS NOT NULL, leader_server_root_id = server_root_id
    FROM system.cas_gc WHERE disk_name = '${DISK}'"

echo "age and duration: each metric exists once and is in range"
${CLICKHOUSE_CLIENT} -q "
    SELECT
        (SELECT count() = 1 AND min(value) < 60 FROM system.asynchronous_metrics WHERE metric = 'CASPoolStatisticsAgeSeconds_${DISK}'),
        (SELECT count() = 1 AND min(value) >= 0 FROM system.asynchronous_metrics WHERE metric = 'CASGCLastSuccessfulRoundDurationSeconds_${DISK}')"

echo "removed metrics"
count_metrics 'CASGCPendingReclaim'

echo "fsck metrics are absent until this server ran fsck"
count_metrics 'CASFsck'
FSCK=$(${CLICKHOUSE_CLIENT} --format Vertical -q "SYSTEM CAS FSCK '${DISK}'")
${CLICKHOUSE_CLIENT} -q "SYSTEM RELOAD ASYNCHRONOUS METRICS"
echo "$FSCK" | grep -E '^(status|is_partial):' | tr -d ' '
${CLICKHOUSE_CLIENT} -q "
    SELECT
        (SELECT value FROM system.asynchronous_metrics WHERE metric = 'CASFsckStatus_${DISK}'),
        (SELECT value FROM system.asynchronous_metrics WHERE metric = 'CASFsckIsPartial_${DISK}'),
        (SELECT value < 60 FROM system.asynchronous_metrics WHERE metric = 'CASFsckAgeSeconds_${DISK}')"
LISTED=$(echo "$FSCK" | grep -E '^blobs_listed_stored_bytes:' | sed 's/.*: *//')
LISTED_METRIC=$(${CLICKHOUSE_CLIENT} -q "SELECT toUInt64(value) FROM system.asynchronous_metrics WHERE metric = 'CASFsckBlobsListedStoredBytes_${DISK}'")
echo "listed stored bytes: the result equals the metric and is not zero"
[ -n "$LISTED" ] && [ "$LISTED" = "$LISTED_METRIC" ] && [ "$LISTED" -gt 0 ] && echo "yes" || echo "no: result '$LISTED', metric '$LISTED_METRIC'"
echo "fsck metrics are the allowlist"
${CLICKHOUSE_CLIENT} -q "
    SELECT replaceOne(metric, '_${DISK}', '') AS m
    FROM system.asynchronous_metrics WHERE endsWith(metric, '_${DISK}') AND startsWith(metric, 'CASFsck')
    ORDER BY m"

${CLICKHOUSE_CLIENT} -q "DROP TABLE t_cas_pool_statistics SYNC"
# FORGET logs an operator WARNING; keep it off the client's stderr.
${CLICKHOUSE_CLIENT} --send_logs_level=fatal -q "SYSTEM CAS FORGET '${DISK}'"
rm -rf "${POOL_DIR:?}"
