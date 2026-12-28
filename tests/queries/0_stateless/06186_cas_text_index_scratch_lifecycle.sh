#!/usr/bin/env bash
# Tags: zookeeper, no-fasttest, no-parallel, no-replicated-database, no-shared-merge-tree, no-random-settings, no-random-merge-tree-settings
# The rename failpoint is global. A single replica must retry the same merge locally.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh
set -eo pipefail

sql()
{
    ${CLICKHOUSE_CLIENT} --allow_repeated_settings --insert_keeper_fault_injection_probability=0 \
        --allow_experimental_full_text_index=1 --send_logs_level=fatal --query "$1"
}

fp=cas_fail_after_part_staging_move
armed=0
cleanup()
{
    if (( armed )); then sql "SYSTEM DISABLE FAILPOINT $fp" || return 1; fi
    sql "DROP TABLE IF EXISTS $table SYNC" &&
        sql "SYSTEM CAS FORGET '$disk'" &&
        rm -rf -- "${pool:?}"
}

# ManifestWrite has no part name. Match each write to the ref events for that exact
# manifest, including every failed attempt at the same temporary name.
check_manifests()
{
    local tmp=$1 result=$2 direct=$3 min_scratch=$4
    sql "WITH manifests AS
        (
            SELECT namespace, manifest_id,
                countIf(event_type = 'ManifestWrite' AND NOT is_files_truncated AND notEmpty(files.name)
                    AND arrayAll(f -> startsWith(f, 'text_index_tmp/'), files.name)) = 1 AS scratch,
                countIf(event_type = 'ManifestWrite' AND NOT is_files_truncated
                    AND hasAll(files.name, ['k.bin', 's.bin', 'checksums.txt', 'skp_idx_idx_s.idx',
                                            'skp_idx_idx_s.dct.idx', 'skp_idx_idx_s.pst.idx'])
                    AND NOT arrayExists(f -> startsWith(f, 'text_index_tmp/'), files.name)) = 1 AS complete,
                maxIf(ref_log_id, event_type = 'RefPublish' AND ref_name = '$tmp') AS published_tmp,
                maxIf(ref_log_id, event_type = 'RefDrop' AND ref_name = '$tmp') AS dropped,
                maxIf(ref_log_id, event_type = 'RefPublish' AND ref_name = '$result') AS published_final,
                maxIf(ref_log_id, event_type = 'RefMove' AND old_ref_name = '$tmp' AND ref_name = '$result') AS moved,
                countIf(event_type = 'RefPublish' AND ref_name = '$tmp') AS tmp_publications,
                countIf(event_type IN ('RefPublish', 'RefMove') AND ref_name = '$result') AS final_bindings,
                countIf(event_type = 'RefRepoint' AND ref_name IN ('$tmp', '$result')) AS repoints
            FROM system.cas_log
            WHERE disk_name = '$disk' AND status = 'Ok' AND manifest_id != ''
            GROUP BY namespace, manifest_id
        )
        SELECT throwIf(countIf(scratch) < $min_scratch OR countIf(scratch AND
                    (published_tmp = '' OR dropped <= published_tmp OR moved != '')) > 0, 'Unaccounted temporary segments'),
               throwIf(sum(tmp_publications) != countIf(scratch) + (1 - $direct)
                    OR sum(final_bindings) != 1 OR sum(repoints) != 0
                    OR countIf(complete AND if($direct, published_final != '' AND published_tmp = '',
                        published_tmp != '' AND moved > published_tmp)) != 1, 'Unexpected result manifest'),
               throwIf(maxIf(dropped, scratch) >= maxIf(if($direct, published_final, published_tmp), complete
                    AND (published_final != '' OR moved != '')), 'Final publication preceded scratch cleanup')
        FROM manifests" >/dev/null
}

retry_merge()
{
    local sources entry deadline target node pointer
    sources=$(sql "SELECT arraySort(groupArray(name)) FROM system.parts WHERE $parts AND active")
    sql "SELECT throwIf((SELECT value FROM system.server_settings WHERE name = 'abort_on_logical_error') != '1')" >/dev/null
    sql "SYSTEM ENABLE FAILPOINT $fp"
    armed=1
    sql "$merge, alter_sync = 0"
    deadline=$((SECONDS + 60))
    while true; do
        entry=$(sql "SELECT node_name, new_part_name FROM system.replication_queue
            WHERE $parts AND type = 'MERGE_PARTS' AND arraySort(parts_to_merge) = $sources AND num_tries > 0
              AND position(last_exception, '$fp') > 0 AND position(last_exception, 'CAS_OWNERSHIP_CONFLICT') > 0")
        [[ -z "$entry" ]] || break
        (( SECONDS < deadline )) || { echo 'No rename conflict in the replication queue' >&2; exit 1; }
        sleep 0.2
    done
    IFS=$'\t' read -r node target <<< "$entry"
    pointer=$(sql "SELECT log_pointer FROM system.replicas WHERE $parts AND NOT is_readonly")
    [[ -n "$pointer" && -n "$node" && -n "$target" ]]
    sql "SYSTEM FLUSH LOGS cas_log;
         SELECT throwIf(count() != 1) FROM system.replication_queue
           WHERE $parts AND node_name = '$node' AND new_part_name = '$target';
         SELECT throwIf(arraySort(groupArray(name)) != $sources OR count() != 2)
         FROM system.parts WHERE $parts AND active;
         SELECT throwIf(count() != 0) FROM system.cas_log WHERE disk_name = '$disk'
           AND ref_name = '$target' AND event_type IN ('RefPublish', 'RefMove')" >/dev/null
    sql "SYSTEM DISABLE FAILPOINT $fp"
    armed=0
    sql "SET receive_timeout = 60; SYSTEM SYNC REPLICA $table STRICT;
         SYSTEM FLUSH LOGS part_log;
         SELECT throwIf(count() != 0) FROM system.replication_queue WHERE $parts;
         SELECT throwIf(count() != 1 OR max(log_pointer) != $pointer) FROM system.replicas WHERE $parts;
         SELECT throwIf(groupArray(name) != ['$target']) FROM system.parts WHERE $parts AND active;
         SELECT throwIf(countIf(event_type = 'MergePartsStart') < 2 OR countIf(event_type = 'MergeParts' AND error = 0) != 1)
         FROM system.part_log WHERE $parts AND part_name = '$target' AND arraySort(merged_from) = $sources" >/dev/null
}

run_case()
{
    local engine=$1 operation=$2 id="${RANDOM}_${RANDOM}"
    local table="t_scratch_$id" disk="${CLICKHOUSE_DATABASE}_scratch_$id"
    local pool="${CLICKHOUSE_DISKS_FILES:?}/${CLICKHOUSE_TEST_UNIQUE_NAME:?}_$id"
    local parts="database = currentDatabase() AND table = '$table'"
    local storage=$engine index="" direct=0 event=MergeParts prefix=tmp_merge_ minimum=1 result
    local merge="OPTIMIZE TABLE $table FINAL DEDUPLICATE SETTINGS optimize_throw_if_noop = 1"
    local definition="INDEX idx_s (s) TYPE text(tokenizer = 'splitByNonAlpha')"
    if [[ "$engine" == ReplicatedMergeTree ]]; then
        storage="ReplicatedMergeTree('/clickhouse/tables/$CLICKHOUSE_TEST_ZOOKEEPER_PREFIX/$id', 'r1')"
        if [[ "$operation" != mutation ]]; then direct=1; fi
    fi
    if [[ "$operation" != mutation ]]; then index=", $definition"; fi
    trap cleanup EXIT
    sql "CREATE TABLE $table (k UInt64, s String $index) ENGINE = $storage ORDER BY k
         SETTINGS disk = disk(type = object_storage, object_storage_type = local, metadata_type = cas,
                      name = '$disk', cas_server_root_id = '$disk', path = '$pool/', cas_unsafe_remount_no_delay = 1),
                  min_bytes_for_full_part_storage = 0, min_rows_for_full_part_storage = 0,
                  min_bytes_for_wide_part = 0, min_rows_for_wide_part = 0,
                  max_bytes_to_merge_at_max_space_in_pool = 1, max_postpone_time_for_failed_replicated_merges_ms = 1000,
                  merge_max_block_size = 8, index_granularity = 8, text_index_max_processed_tokens_before_flush = 1"
    sql "INSERT INTO $table SELECT number, concat('word', toString(number)) FROM numbers(64)"
    if [[ "$operation" == mutation ]]; then
        event=MutatePart
        prefix=tmp_mut_
        sql "ALTER TABLE $table ADD $definition SETTINGS alter_sync = 1"
        sql "ALTER TABLE $table MATERIALIZE INDEX idx_s SETTINGS mutations_sync = 2, max_block_size = 8"
    else
        # DEDUPLICATE forces a rebuild even when both inputs have the index.
        sql "INSERT INTO $table SELECT number, concat('word', toString(number)) FROM numbers(32, 32)"
        if [[ "$operation" == retry ]]; then
            minimum=2
            retry_merge
        else
            sql "$merge, alter_sync = 2"
        fi
    fi
    result=$(sql "SELECT name FROM system.parts WHERE $parts AND active")
    sql "SYSTEM FLUSH LOGS part_log, cas_log;
         SELECT throwIf(count() != 1 OR max(ProfileEvents['TextIndexTemporarySegmentsWritten']) = 0)
         FROM system.part_log WHERE $parts AND part_name = '$result' AND event_type = '$event' AND error = 0;
         SELECT throwIf(count() != 64 OR sum(k) != 2016 OR uniqExact(_part) != 1) FROM $table;
         SELECT throwIf(groupArray(k) != [42]) FROM $table WHERE hasToken(s, 'word42')
            SETTINGS force_data_skipping_indices = 'idx_s'" >/dev/null
    check_manifests "$prefix$result" "$result" "$direct" "$minimum"
    [[ $(sql "CHECK TABLE $table SETTINGS check_query_single_value_result = 1") == 1 ]]
    cleanup
    trap - EXIT
    echo "$engine $operation OK"
}

for engine in MergeTree ReplicatedMergeTree; do
    run_case "$engine" merge
    run_case "$engine" mutation
done
run_case ReplicatedMergeTree retry
