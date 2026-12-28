#!/usr/bin/env bash
# Tags: no-fasttest
# ^ cas is an object-storage metadata type; keep it off the minimal fasttest image.

# Default-ON contract for `system.cas_log`: the per-event content-addressed audit log is
# enabled by default. `programs/server/config.xml` ships a `<cas_log>` section because the
# CAS disk feature is experimental and this audit log is its primary forensic instrument (it costs
# nothing when no CAS disk is configured — events are emitted only by content-addressed disks). After we
# exercise a content-addressed disk end-to-end (INSERT, OPTIMIZE), the table exists and carries this
# disk's write-path events.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

${CLICKHOUSE_CLIENT} --multiquery <<EOF
DROP TABLE IF EXISTS t_cas_event_log;

CREATE TABLE t_cas_event_log (a UInt64, s String)
ENGINE = MergeTree ORDER BY a
SETTINGS disk = disk(
    type = object_storage,
    object_storage_type = local,
    metadata_type = cas,
    cas_unsafe_remount_no_delay = 1,
    cas_server_root_id = '${CLICKHOUSE_DATABASE}_05009',
    name = '${CLICKHOUSE_DATABASE}_05009_cas_event_log',
    path = '${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_DATABASE}_05009_cas_event_log_pool/');

-- Exercise the content-addressed write/merge path: this is exactly the work that emits put/ref events.
INSERT INTO t_cas_event_log SELECT number, toString(number % 7) FROM numbers(1000);
INSERT INTO t_cas_event_log SELECT number, toString(number % 7) FROM numbers(1000, 1000);
OPTIMIZE TABLE t_cas_event_log FINAL;

SELECT 'rows', count() FROM t_cas_event_log;

-- Make the buffered events durable before we read them back.
SYSTEM FLUSH LOGS cas_log;

-- Default-on assertion #1: the table exists (the config ships the section).
EXISTS TABLE system.cas_log;

-- Default-on assertion #2: our disk's write path emitted at least one \`BlobWrite\` event. Filter by
-- disk_name so parallel tests sharing this system table (e.g. the lane's own cas_s3 disk)
-- cannot perturb the result.
SELECT 'has_blob_put', count() > 0
FROM system.cas_log
WHERE disk_name = '${CLICKHOUSE_DATABASE}_05009_cas_event_log' AND event_type = 'BlobWrite';

-- The write path fills its typed columns.
SELECT 'blob_write', min(status = 'Ok' AND reason IN ('', 'IntentPresent', 'VersionUnrecognized')
        AND blob_hash != '' AND length(build_id) = 32 AND payload_bytes IS NOT NULL AND stored_bytes > payload_bytes)
FROM system.cas_log
WHERE disk_name = '${CLICKHOUSE_DATABASE}_05009_cas_event_log' AND event_type = 'BlobWrite';
SELECT 'manifest_write', count() > 0, min(status = 'Ok' AND reason = '' AND namespace != '' AND manifest_id != ''
        AND object_version != '' AND length(build_id) = 32 AND NOT is_files_truncated AND length(files.name) = files_count
        AND payload_bytes = arraySum(files.payload_bytes))
FROM system.cas_log
WHERE disk_name = '${CLICKHOUSE_DATABASE}_05009_cas_event_log' AND event_type = 'ManifestWrite';
-- One row per manifest file; a blob file names its blob, an inline file names none.
SELECT 'manifest_files', count() > 0, min(f.name != ''), min((f.storage = 'blob') = (f.blob_hash != ''))
FROM system.cas_log
ARRAY JOIN files AS f
WHERE disk_name = '${CLICKHOUSE_DATABASE}_05009_cas_event_log' AND event_type = 'ManifestWrite';
SELECT 'ref_publish', count() > 0, min(status = 'Ok' AND reason = '' AND namespace != '' AND ref_name != ''
        AND manifest_id != '' AND ref_log_id != '' AND length(build_id) = 32)
FROM system.cas_log
WHERE disk_name = '${CLICKHOUSE_DATABASE}_05009_cas_event_log' AND event_type = 'RefPublish';

DROP TABLE t_cas_event_log;

-- FORGET logs an operator WARNING; the harness runs the client at --send_logs_level=warning, which would
-- stream that expected warning to stderr and be flagged as a failure. Suppress it for the FORGET call only.
SET send_logs_level = 'fatal';
SYSTEM CAS FORGET '${CLICKHOUSE_DATABASE}_05009_cas_event_log';
SELECT 'ok';
EOF
