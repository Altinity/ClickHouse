#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel, no-parallel-replicas
# Tag no-fasttest: reads a file through the mock S3 server at localhost:11111
# Tag no-parallel: the identity cache and the failpoint are process-global, and another test may clear the cache
# Tag no-parallel-replicas: per-query S3 request counts change when a read is spread across replicas

# An identity without an ETag is never reused. The GET of such a read has no `If-Match` and the response ETag has
# nothing to compare with, so a cached size could not detect that an external writer replaced the object by a longer one.
# The failpoint `s3_head_omit_etag` makes the HEAD response carry no ETag, like some S3-compatible stores do.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

URL="http://localhost:11111/test/${CLICKHOUSE_TEST_UNIQUE_NAME}.tsv"
READ_SETTINGS="max_threads = 1, use_hive_partitioning = 0, parallel_replicas_for_cluster_engines = 0, enable_filesystem_cache = 0, use_page_cache_for_object_storage = 0, use_object_storage_list_objects_cache = 0, remote_filesystem_read_prefetch = 0, use_query_condition_cache = 0, use_cache_for_count_from_files = 0, schema_inference_use_cache_for_s3 = 0, s3_validate_etag_on_read = 1"

# The failpoint is server-global. The trap comes first and disables it before anything else, so that no exit path
# leaves it enabled for the tests that run after this one.
trap '${CLICKHOUSE_CLIENT} -q "SYSTEM DISABLE FAILPOINT s3_head_omit_etag; SYSTEM DISABLE FAILPOINT object_storage_identity_cache_for_mutable_data" >/dev/null 2>&1' EXIT
# The identity cache is used only for immutable data. The failpoint makes the `s3` table function use it too.
${CLICKHOUSE_CLIENT} -q "SYSTEM ENABLE FAILPOINT object_storage_identity_cache_for_mutable_data"

fail()
{
    echo "FAIL: $*" >&2
    exit 1
}

check_count()
{
    local label=$1
    local name=$2
    local got=$3
    local mode=$4
    case "$mode" in
        eq0) [[ $got == "0" ]] || fail "${label}: ${name}=${got}, expected 0" ;;
        ge1) [[ $got -ge 1 ]] || fail "${label}: ${name}=${got}, expected >= 1" ;;
        any) ;;
        *) fail "${label}: bad mode ${mode}" ;;
    esac
}

# $1 label, $2 s3_validate_etag_on_read, $3 head mode, $4 hits mode, $5 misses mode
read_and_check()
{
    local label=$1
    local validate=$2
    local head_mode=$3
    local hits_mode=$4
    local misses_mode=$5
    local qid="idcache_noetag_${label}_${CLICKHOUSE_DATABASE}"
    local data row head hits misses

    data=$(${CLICKHOUSE_CLIENT} --query_id "$qid" -q \
        "SELECT n FROM s3('${URL}', 'test', 'testtest', 'TSV', 'n UInt64') ORDER BY n SETTINGS ${READ_SETTINGS}, s3_validate_etag_on_read = ${validate} FORMAT TabSeparated") \
        || fail "${label}: select failed"
    [[ $data == "1" ]] || fail "${label}: data '${data}', expected '1'"

    ${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log" || fail "${label}: flush logs failed"
    row=$(${CLICKHOUSE_CLIENT} -q "
        SELECT
            ProfileEvents['S3HeadObject'],
            ProfileEvents['ObjectStorageIdentityCacheHits'],
            ProfileEvents['ObjectStorageIdentityCacheMisses']
        FROM system.query_log
        WHERE event_date >= yesterday()
            AND event_time >= now() - 600
            AND type = 'QueryFinish'
            AND query_id = '${qid}'
            AND current_database = currentDatabase()
        ORDER BY event_time_microseconds DESC
        LIMIT 1
        FORMAT TabSeparated") || fail "${label}: query_log failed"
    [[ -n $row ]] || fail "${label}: no query_log row"

    IFS=$'\t' read -r head hits misses <<< "$row"
    check_count "$label" S3HeadObject "$head" "$head_mode"
    check_count "$label" Hits "$hits" "$hits_mode"
    check_count "$label" Misses "$misses" "$misses_mode"
}

${CLICKHOUSE_CLIENT} -q "SYSTEM CLEAR OBJECT STORAGE IDENTITY CACHE" || fail "clear failed"
${CLICKHOUSE_CLIENT} -q "
    INSERT INTO FUNCTION s3('${URL}', 'test', 'testtest', 'TSV', 'n UInt64')
    SELECT 1
    SETTINGS s3_truncate_on_insert = 1" || fail "insert failed"

# With an ETag the identity is cached and the next read does not HEAD.
read_and_check with_etag_cold 1 ge1 eq0 ge1
read_and_check with_etag_warm 1 eq0 ge1 eq0

# A HEAD without an ETag drops the identity stored earlier for the object. This read does not check the ETag, so it
# does not use the cache, and the next one finds nothing.
${CLICKHOUSE_CLIENT} -q "SYSTEM ENABLE FAILPOINT s3_head_omit_etag" || fail "enable failpoint failed"
read_and_check no_etag_drops_entry 0 ge1 eq0 any
read_and_check no_etag_after_drop 1 ge1 eq0 ge1

# An identity without an ETag is not stored, so every read still HEADs.
read_and_check no_etag_not_stored 1 ge1 eq0 ge1

# Once the store sends an ETag again, the identity is cached again.
${CLICKHOUSE_CLIENT} -q "SYSTEM DISABLE FAILPOINT s3_head_omit_etag" || fail "disable failpoint failed"
read_and_check etag_back_cold 1 ge1 eq0 ge1
read_and_check etag_back_warm 1 eq0 ge1 eq0

echo OK
