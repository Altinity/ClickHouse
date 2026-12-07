#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel, no-parallel-replicas
# Tag no-fasttest: reads a file through the mock S3 server at localhost:11111
# Tag no-parallel: the identity cache is process-global
# Tag no-parallel-replicas: per-query S3 request counts change when a read is spread across replicas

# The `One` format reads no byte of the object, so no GET follows and `If-Match` never checks an identity-cache hit.
# A hit still has the previous size and ETag. The virtual columns `_size` and `_etag` of a replaced object must
# describe the new object, and a deleted object must fail as it does without the cache, instead of giving a row.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

# The failpoint is server-global. The trap comes first and disables it before anything else, so that no exit path
# leaves it enabled for the tests that run after this one.
trap '${CLICKHOUSE_CLIENT} -q "SYSTEM DISABLE FAILPOINT object_storage_identity_cache_for_mutable_data" >/dev/null 2>&1' EXIT
# The identity cache is used only for immutable data. The failpoint makes the `s3` table function use it too.
${CLICKHOUSE_CLIENT} -q "SYSTEM ENABLE FAILPOINT object_storage_identity_cache_for_mutable_data"

URL="http://localhost:11111/test/${CLICKHOUSE_TEST_UNIQUE_NAME}.bin"
READ_SETTINGS="max_threads = 1, use_hive_partitioning = 0, parallel_replicas_for_cluster_engines = 0, enable_filesystem_cache = 0, use_page_cache_for_object_storage = 0, s3_validate_etag_on_read = 1, use_object_storage_list_objects_cache = 0, schema_inference_use_cache_for_s3 = 0"

fail()
{
    echo "FAIL: $*" >&2
    exit 1
}

read_size()
{
    ${CLICKHOUSE_CLIENT} -q "
        SELECT _size FROM s3('${URL}', 'test', 'testtest', 'One')
        SETTINGS ${READ_SETTINGS}"
}

${CLICKHOUSE_CLIENT} -q "SYSTEM CLEAR OBJECT STORAGE IDENTITY CACHE" || fail "clear identity cache failed"

curl -fsS -X PUT "$URL" --data-binary 'abc' >/dev/null || fail "first put failed"

size1=$(read_size) || fail "first read failed"
[[ $size1 == "3" ]] || fail "first size '${size1}', expected 3"

# The second read hits the identity cache. It must still be correct.
size2=$(read_size) || fail "second read failed"
[[ $size2 == "3" ]] || fail "second size '${size2}', expected 3"

curl -fsS -X PUT "$URL" --data-binary 'abcdefghij' >/dev/null || fail "external put failed"

size3=$(read_size) || fail "replaced read failed"
[[ $size3 == "10" ]] || fail "replaced size '${size3}', expected 10"

curl -fsS -X DELETE "$URL" >/dev/null || fail "external delete failed"

if deleted=$(read_size 2>/dev/null); then
    fail "read of a deleted object returned '${deleted}' instead of failing"
fi

# A new object under the same key must be read again.
curl -fsS -X PUT "$URL" --data-binary 'xy' >/dev/null || fail "recreate put failed"
size4=$(read_size) || fail "recreated read failed"
[[ $size4 == "2" ]] || fail "recreated size '${size4}', expected 2"

echo OK
