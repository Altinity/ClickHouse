#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel, no-parallel-replicas
# Tag no-fasttest: reads a file through the mock S3 server at localhost:11111
# Tag no-parallel: the identity cache is process-global
# Tag no-parallel-replicas: per-query cache counters change when a read is spread across replicas

# An object that another client can overwrite in place is not read through the identity cache by default. The read
# after an external overwrite sends its own HEAD, sees the new object and succeeds the first time, instead of failing
# on the ETag that a cached identity would have pinned the GET to. The setting
# `object_storage_identity_cache_for_mutable_data` opts back in.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

URL="http://localhost:11111/test/${CLICKHOUSE_TEST_UNIQUE_NAME}.tsv"
READ_SETTINGS="max_threads = 1, use_hive_partitioning = 0, parallel_replicas_for_cluster_engines = 0, enable_filesystem_cache = 0, use_page_cache_for_object_storage = 0, s3_validate_etag_on_read = 1, use_object_storage_list_objects_cache = 0, use_cache_for_count_from_files = 0, schema_inference_use_cache_for_s3 = 0"

cleanup()
{
    curl -fsS -X DELETE "$URL" >/dev/null 2>&1
}
trap cleanup EXIT

fail()
{
    echo "FAIL: $*" >&2
    exit 1
}

# $1 label, $2 extra settings, $3 expected rows, $4 expected hits ("0" or "ge1"), $5 expected S3HeadObject ("ge1" or "any")
read_and_check()
{
    local label=$1
    local extra=$2
    local expected=$3
    local hits_mode=$4
    local qid="idcache_mutable_${label}_${CLICKHOUSE_DATABASE}"
    local data
    data=$(${CLICKHOUSE_CLIENT} --query_id "$qid" -q "
        SELECT n FROM s3('${URL}', 'test', 'testtest', 'TSV', 'n UInt64') ORDER BY n
        SETTINGS ${READ_SETTINGS}${extra} FORMAT TabSeparated" 2>&1) || fail "${label}: select failed: ${data}"
    [[ $data == "$expected" ]] || fail "${label}: data '${data}', expected '${expected}'"

    ${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log" || fail "${label}: flush logs failed"
    local row
    row=$(${CLICKHOUSE_CLIENT} -q "
        SELECT ProfileEvents['S3HeadObject'], ProfileEvents['ObjectStorageIdentityCacheHits']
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

    local head hits
    IFS=$'\t' read -r head hits <<< "$row"
    if [[ $hits_mode == "0" ]]
    then
        [[ $hits == "0" ]] || fail "${label}: ObjectStorageIdentityCacheHits=${hits}, expected 0"
        [[ $head -ge 1 ]] || fail "${label}: S3HeadObject=${head}, expected >= 1"
    else
        [[ $hits -ge 1 ]] || fail "${label}: ObjectStorageIdentityCacheHits=${hits}, expected >= 1"
    fi
}

${CLICKHOUSE_CLIENT} -q "SYSTEM CLEAR OBJECT STORAGE IDENTITY CACHE" || fail "clear identity cache failed"

${CLICKHOUSE_CLIENT} -q "
    INSERT INTO FUNCTION s3('${URL}', 'test', 'testtest', 'TSV', 'n UInt64')
    SELECT 1
    SETTINGS s3_truncate_on_insert = 1" || fail "insert failed"

# Two reads: with the cache the second one would not send a HEAD.
read_and_check first "" $'1' 0
read_and_check second "" $'1' 0

payload="${CLICKHOUSE_TMP}/${CLICKHOUSE_TEST_UNIQUE_NAME}.tsv"
printf '10\n20\n30\n' > "$payload"
curl -fsS -X PUT "$URL" --upload-file "$payload" >/dev/null || fail "external put failed"
rm -f "$payload"

# The first read after the overwrite returns the new rows.
read_and_check after_overwrite "" $'10\n20\n30' 0

# With the setting the first read stores the identity, and the second one is a hit.
read_and_check opted_in_cold ", object_storage_identity_cache_for_mutable_data = 1" $'10\n20\n30' 0
read_and_check opted_in_warm ", object_storage_identity_cache_for_mutable_data = 1" $'10\n20\n30' ge1

echo OK
