#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel, no-parallel-replicas
# Tag no-fasttest: reads a file through the mock S3 server at localhost:11111
# Tag no-parallel: SYSTEM CLEAR OBJECT STORAGE IDENTITY CACHE clears the process-global cache, and the test reads the global metric
# Tag no-parallel-replicas: the cache is per server, and the read is spread across replicas otherwise

# The identity cache is weighted by its memory use, and the key of an entry (endpoint, bucket and object path) is part
# of that memory, twice: the cache policy keeps one copy in its hashmap and another in its eviction queue. With a long
# object path the key is most of an entry, so the weight has to count both copies. Otherwise the cache holds more memory
# than `object_storage_identity_cache_size` and `ObjectStorageIdentityCacheBytes` report. Here one entry with a 100-byte
# path, under the test name prefix, must weigh at least 600 bytes. Without the key the weight is about 240 bytes, with
# one copy of the key about 450 and with both about 660. The mock S3 server rejects longer keys, so the path stays short.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

# The failpoint is server-global. The trap comes first and disables it before anything else, so that no exit path
# leaves it enabled for the tests that run after this one.
trap '${CLICKHOUSE_CLIENT} -q "SYSTEM DISABLE FAILPOINT object_storage_identity_cache_for_mutable_data" >/dev/null 2>&1' EXIT
# The identity cache is used only for immutable data. The failpoint makes the `s3` table function use it too.
${CLICKHOUSE_CLIENT} -q "SYSTEM ENABLE FAILPOINT object_storage_identity_cache_for_mutable_data"

LONG_NAME=$(printf 'p%.0s' $(seq 1 100))
URL="http://localhost:11111/test/${CLICKHOUSE_TEST_UNIQUE_NAME}_${LONG_NAME}.tsv"
READ_SETTINGS="max_threads = 1, use_hive_partitioning = 0, parallel_replicas_for_cluster_engines = 0, enable_filesystem_cache = 0, use_page_cache_for_object_storage = 0, s3_validate_etag_on_read = 1, use_object_storage_list_objects_cache = 0, remote_filesystem_read_prefetch = 0, use_query_condition_cache = 0, use_cache_for_count_from_files = 0, schema_inference_use_cache_for_s3 = 0"

fail()
{
    echo "FAIL: $*" >&2
    exit 1
}

${CLICKHOUSE_CLIENT} -q "
    INSERT INTO FUNCTION s3('${URL}', 'test', 'testtest', 'TSV', 'n UInt64')
    SELECT 42
    SETTINGS s3_truncate_on_insert = 1" || fail "insert failed"

${CLICKHOUSE_CLIENT} -q "SYSTEM CLEAR OBJECT STORAGE IDENTITY CACHE" || fail "clear failed"

# A cold read stores exactly one entry: the identity of this object.
data=$(${CLICKHOUSE_CLIENT} -q "SELECT n FROM s3('${URL}', 'test', 'testtest', 'TSV', 'n UInt64') SETTINGS ${READ_SETTINGS} FORMAT TabSeparated") \
    || fail "select failed"
[[ $data == "42" ]] || fail "data '${data}'"

bytes=$(${CLICKHOUSE_CLIENT} -q "SELECT value FROM system.metrics WHERE metric = 'ObjectStorageIdentityCacheBytes'") \
    || fail "metric query failed"
[[ $bytes -ge 600 ]] || fail "ObjectStorageIdentityCacheBytes=${bytes} is less than 600, the entry does not count both copies of its key"

echo OK
