#!/usr/bin/env bash
# Tags: no-fasttest, no-random-settings, no-random-merge-tree-settings
# The other routes that rebuild a projection from several temporary parts on a content-addressed disk: a lightweight
# `DELETE`, `OPTIMIZE ... DEDUPLICATE`, a packed part and a rebuild with two merge levels. Each case checks
# that no manifest carries a `.tmp_proj` entry and that `CHECK TABLE` passes. It also asserts that the rebuild merged
# several temporary parts, otherwise the case would prove nothing.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

disk_of()
{
    local name=$1 packed=$2
    echo "disk(type = object_storage, object_storage_type = local, metadata_type = cas, cas_unsafe_remount_no_delay = 1, cas_gc_enabled = 0, cas_allow_packed_parts = ${packed}, cas_server_root_id = '${CLICKHOUSE_DATABASE}_${name}', name = '${CLICKHOUSE_DATABASE}_${name}', path = '${CLICKHOUSE_DISKS_FILES}/${CLICKHOUSE_DATABASE}_${name}_pool/')"
}

# Each key `b` holds two rows, so a query prefers the aggregating projection over the table.
AGGREGATING="SELECT b, sum(a) GROUP BY b"
AGGREGATING_QUERY="SELECT sum(cityHash64(b, s)) FROM (SELECT b, sum(a) AS s FROM __TABLE__ GROUP BY b)"

# `create_table name packed extra_settings`: no data, the aggregating projection is part of the definition.
create_table()
{
    local name=$1 packed=$2 extra=$3
    ${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS ${name} SYNC"
    ${CLICKHOUSE_CLIENT} -q "CREATE TABLE ${name} (a UInt64, b UInt64, PROJECTION p (${AGGREGATING})) ENGINE = MergeTree ORDER BY a
        SETTINGS disk = $(disk_of "${name}" "${packed}"), min_bytes_for_wide_part = 0, index_granularity = 8192, index_granularity_bytes = 10485760 ${extra}"
}

# `insert name offset rows`
insert()
{
    ${CLICKHOUSE_CLIENT} -q "INSERT INTO ${1} SELECT number + $2, intDiv(number + $2, 2) FROM numbers($3)
        SETTINGS min_insert_block_size_rows = $3, max_insert_block_size = $3, min_insert_block_size_bytes = 0"
}

# Prints the `.tmp_proj` entries in every manifest of the pool; whether the newest manifest, which belongs to the rebuilt
# part, lists a `p.proj/` entry (without it an unread manifest would print 0 leftovers); whether the projection query
# matches the one without projections; `CHECK TABLE`; and the longest rebuild seen in `text_log`
# (`Merged N parts in level L`): the most parts merged at once and the deepest level. Then drops the table and its pool.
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
    echo "${name} merged_parts_levels $(${CLICKHOUSE_CLIENT} -q "SELECT max(toUInt64OrZero(extract(message, 'Merged ([0-9]+) parts in level'))) > 1,
            max(toUInt64OrZero(extract(message, 'parts in level ([0-9]+)')))
        FROM system.text_log
        WHERE event_date >= yesterday() AND logger_name = 'MergeProjectionPartsTask' AND message LIKE 'Merged % parts in level %'
            AND startsWith(query_id, toString((SELECT uuid FROM system.tables WHERE database = currentDatabase() AND name = '${name}')) || '::')")"
    ${CLICKHOUSE_CLIENT} -q "DROP TABLE ${name} SYNC"
    ${CLICKHOUSE_CLIENT} --allow_repeated_settings --send_logs_level=fatal -q "SYSTEM CAS FORGET '${CLICKHOUSE_DATABASE}_${name}'"
    rm -rf "${CLICKHOUSE_DISKS_FILES:?}/${CLICKHOUSE_DATABASE:?}_${name}_pool"
}

# A lightweight `DELETE` rebuilds the projection of the part it rewrites.
create_table t_delete 0 ", lightweight_mutation_projection_mode = 'rebuild'"
insert t_delete 0 2400000
${CLICKHOUSE_CLIENT} -q "DELETE FROM t_delete WHERE a % 7 = 0 SETTINGS lightweight_deletes_sync = 2"
report t_delete "${AGGREGATING_QUERY//__TABLE__/t_delete}"

# A deduplicating merge of two parts rebuilds the projection.
create_table t_dedup 0 ", deduplicate_merge_projection_mode = 'rebuild'"
${CLICKHOUSE_CLIENT} -q "SYSTEM STOP MERGES t_dedup"
insert t_dedup 0 1200000
insert t_dedup 1200000 1200000
${CLICKHOUSE_CLIENT} -q "SYSTEM START MERGES t_dedup"
${CLICKHOUSE_CLIENT} -q "OPTIMIZE TABLE t_dedup FINAL DEDUPLICATE"
report t_dedup "${AGGREGATING_QUERY//__TABLE__/t_dedup}"

# A packed part: the rebuild has to leave a packed part behind, which the printed storage type shows.
create_table t_packed 1 ", min_bytes_for_full_part_storage = 1000000000"
insert t_packed 0 2400000
${CLICKHOUSE_CLIENT} -q "ALTER TABLE t_packed MATERIALIZE PROJECTION p SETTINGS mutations_sync = 2"
${CLICKHOUSE_CLIENT} -q "SELECT 't_packed storage', groupUniqArray(part_storage_type) FROM system.parts WHERE database = currentDatabase() AND table = 't_packed' AND active"
report t_packed "${AGGREGATING_QUERY//__TABLE__/t_packed}"

# One merge takes at most ten temporary parts, so an eleventh needs a second level. The rebuild block is about
# `min_insert_block_size_rows` rows (1048449 by default, which the tags keep), so 16 million rows give about fifteen parts.
# The printed level shows that the second level ran.
${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS t_levels SYNC"
${CLICKHOUSE_CLIENT} -q "CREATE TABLE t_levels (a UInt32, b UInt8) ENGINE = MergeTree ORDER BY a
    SETTINGS disk = $(disk_of t_levels 0), min_bytes_for_wide_part = 0"
${CLICKHOUSE_CLIENT} -q "INSERT INTO t_levels SELECT number, number % 16 FROM numbers(16000000)
    SETTINGS min_insert_block_size_rows = 16000000, max_insert_block_size = 16000000, min_insert_block_size_bytes = 0"
${CLICKHOUSE_CLIENT} -q "ALTER TABLE t_levels ADD PROJECTION p (SELECT a, b ORDER BY b)"
${CLICKHOUSE_CLIENT} -q "ALTER TABLE t_levels MATERIALIZE PROJECTION p SETTINGS mutations_sync = 2"
report t_levels "SELECT sum(a), count() FROM t_levels WHERE b = 3"
