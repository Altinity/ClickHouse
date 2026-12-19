#!/usr/bin/env bash
# Tags: zookeeper, no-fasttest, no-random-settings, no-random-merge-tree-settings
# A projection rebuilt from several temporary parts on a content-addressed disk: the published manifests carry no
# `.tmp_proj` entry and `CHECK TABLE` passes. Each case also asserts that the rebuild did merge several temporary parts,
# otherwise it would prove nothing.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

# Each key `b` holds two rows, so the aggregating projection is half the table and a query prefers it. The rebuild squashes
# its input into blocks of about `min_insert_block_size_rows` rows (1048449 unless a setting changes it, which the tags rule
# out) and writes a temporary projection part per block. ROWS is more than twice that; each case prints whether several
# temporary parts were merged.
ROWS=2400000

disk_of()
{
    local name=$1
    echo "disk(type = object_storage, object_storage_type = local, metadata_type = cas, cas_unsafe_remount_no_delay = 1, cas_gc_enabled = 0, cas_server_root_id = '${CLICKHOUSE_DATABASE}_${name}', name = '${CLICKHOUSE_DATABASE}_${name}', path = '${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_DATABASE}_${name}_pool/')"
}

create_table()
{
    local name=$1 engine=$2 wide=$3 projection=$4
    local min_bytes_for_wide_part=0
    [ "$wide" = 1 ] || min_bytes_for_wide_part=10000000000
    ${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS ${name} SYNC"
    ${CLICKHOUSE_CLIENT} -q "CREATE TABLE ${name} (a UInt64, b UInt64 ${projection}) ENGINE = ${engine} ORDER BY a
        SETTINGS disk = $(disk_of "${name}"), min_bytes_for_wide_part = ${min_bytes_for_wide_part}, index_granularity = 8192, index_granularity_bytes = 10485760"
    ${CLICKHOUSE_CLIENT} -q "INSERT INTO ${name} SELECT number, intDiv(number, 2) FROM numbers(${ROWS})
        SETTINGS min_insert_block_size_rows = ${ROWS}, max_insert_block_size = ${ROWS}, min_insert_block_size_bytes = 0"
}

# Prints, for the table `name`: the `.tmp_proj` entries in every manifest of its pool; whether the newest manifest, which
# belongs to the rebuilt part, lists a `p.proj/` entry (without it an unread manifest would print 0 leftovers); whether a
# query through the projection matches the same query without projections; `CHECK TABLE`; and whether the rebuild merged
# more than one temporary part. A background task logs under the query id `<table uuid>::<part>`. Then drops the table
# and its pool.
report()
{
    local name=$1 query=$2
    local pool="${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_DATABASE}_${name}_pool"
    local manifests="${pool}/ca/cas/manifests/**/*.zst"
    echo "${name} $(${CLICKHOUSE_LOCAL} -q "
        WITH lines AS (SELECT line, replaceRegexpOne(_path, '/[^/]+\$', '') AS manifest_dir FROM file('${manifests}', 'LineAsString'))
        SELECT 'leftovers', countIf(position(line, '.tmp_proj/') > 0),
            'newest_manifest_has_projection', countIf(manifest_dir = (SELECT max(manifest_dir) FROM lines) AND position(line, 'p.proj/') > 0) > 0
        FROM lines" --format TSV | tr '\t' ' ')"
    local through_projection without_projection
    through_projection=$(${CLICKHOUSE_CLIENT} -q "${query} SETTINGS force_optimize_projection = 1")
    without_projection=$(${CLICKHOUSE_CLIENT} -q "${query} SETTINGS optimize_use_projections = 0")
    echo "${name} projection_matches $([ -n "${through_projection}" ] && [ "${through_projection}" = "${without_projection}" ] && echo 1 || echo 0)"
    echo "${name} check $(${CLICKHOUSE_CLIENT} -q "CHECK TABLE ${name} SETTINGS check_query_single_value_result = 1")"
    ${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS text_log"
    echo "${name} several_temporary_parts $(${CLICKHOUSE_CLIENT} -q "SELECT countIf(toUInt64OrZero(extract(message, 'Merged ([0-9]+) parts in level')) > 1) > 0
        FROM system.text_log
        WHERE event_date >= yesterday() AND logger_name = 'MergeProjectionPartsTask'
            AND startsWith(query_id, toString((SELECT uuid FROM system.tables WHERE database = currentDatabase() AND name = '${name}')) || '::')")"
    ${CLICKHOUSE_CLIENT} -q "DROP TABLE ${name} SYNC"
    ${CLICKHOUSE_CLIENT} --allow_repeated_settings --send_logs_level=fatal -q "SYSTEM CAS FORGET '${CLICKHOUSE_DATABASE}_${name}'"
    rm -rf "${CLICKHOUSE_DISKS_FILES:?}/${CLICKHOUSE_DATABASE:?}_${name}_pool"
}

AGGREGATING="SELECT b, sum(a) GROUP BY b"
AGGREGATING_QUERY="SELECT sum(cityHash64(b, s)) FROM (SELECT b, sum(a) AS s FROM __TABLE__ GROUP BY b)"
SORTING="SELECT a, b ORDER BY b"
SORTING_QUERY="SELECT sum(a), count() FROM __TABLE__ WHERE b BETWEEN 100000 AND 100100"

materialize_case()
{
    local name=$1 engine=$2 wide=$3 projection=$4 query=$5
    create_table "${name}" "${engine}" "${wide}" ""
    ${CLICKHOUSE_CLIENT} -q "ALTER TABLE ${name} ADD PROJECTION p (${projection})"
    ${CLICKHOUSE_CLIENT} -q "ALTER TABLE ${name} MATERIALIZE PROJECTION p SETTINGS mutations_sync = 2"
    report "${name}" "${query//__TABLE__/${name}}"
}

materialize_case t_wide_agg "MergeTree" 1 "${AGGREGATING}" "${AGGREGATING_QUERY}"
materialize_case t_wide_sort "MergeTree" 1 "${SORTING}" "${SORTING_QUERY}"
materialize_case t_compact_agg "MergeTree" 0 "${AGGREGATING}" "${AGGREGATING_QUERY}"
materialize_case t_compact_sort "MergeTree" 0 "${SORTING}" "${SORTING_QUERY}"
materialize_case t_replicated "ReplicatedMergeTree('/clickhouse/tables/{database}/t_replicated', 'r1')" 1 "${SORTING}" "${SORTING_QUERY}"

# An `ALTER TABLE ... UPDATE` of a column the projection reads rebuilds the projection.
create_table t_update "MergeTree" 1 ", PROJECTION p (${SORTING})"
${CLICKHOUSE_CLIENT} -q "ALTER TABLE t_update UPDATE b = b + 1 WHERE 1 SETTINGS mutations_sync = 2"
report t_update "${SORTING_QUERY//__TABLE__/t_update}"
