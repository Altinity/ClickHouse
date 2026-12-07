#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel, no-parallel-replicas
# Tag no-fasttest: reads a file through the mock S3 server at localhost:11111
# Tag no-parallel: SYSTEM CLEAR OBJECT STORAGE IDENTITY CACHE clears the process-global cache
# Tag no-parallel-replicas: the test compares the metadata that a read reports

# `_etag` and `_time` of a file inside an archive describe the archive. After the archive was replaced they must
# describe the new archive, which is the one that the rows come from, and not the previous one that the identity cache
# may still hold.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

URL_PREFIX="http://localhost:11111/test/${CLICKHOUSE_TEST_UNIQUE_NAME}"
ARCHIVE_URL="${URL_PREFIX}_a1.zip"
PAYLOAD_DIR="${CLICKHOUSE_TMP}/${CLICKHOUSE_TEST_UNIQUE_NAME}_payload"

cleanup()
{
    curl -fsS -X DELETE "$ARCHIVE_URL" >/dev/null 2>&1
    rm -rf "$PAYLOAD_DIR"
}
# The failpoint is server-global. The trap comes first and disables it before anything else, so that no exit path
# leaves it enabled for the tests that run after this one.
trap '${CLICKHOUSE_CLIENT} -q "SYSTEM DISABLE FAILPOINT object_storage_identity_cache_for_mutable_data" >/dev/null 2>&1; cleanup' EXIT
# The identity cache is used only for immutable data. The failpoint makes the `s3` table function use it too.
${CLICKHOUSE_CLIENT} -q "SYSTEM ENABLE FAILPOINT object_storage_identity_cache_for_mutable_data"

READ_SETTINGS="max_threads = 1, use_hive_partitioning = 0, parallel_replicas_for_cluster_engines = 0, enable_filesystem_cache = 0, use_page_cache_for_object_storage = 0, remote_filesystem_read_prefetch = 0, s3_validate_etag_on_read = 1, use_object_storage_list_objects_cache = 0, use_query_condition_cache = 0, use_cache_for_count_from_files = 0, schema_inference_use_cache_for_s3 = 0"

fail()
{
    echo "FAIL: $*" >&2
    exit 1
}

# $1 value of the single row of the file `f.csv` inside the archive
put_archive()
{
    mkdir -p "$PAYLOAD_DIR"
    python3 - "$PAYLOAD_DIR/archive.zip" "$1" <<'PY' || fail "cannot create the archive"
import sys
import zipfile
with zipfile.ZipFile(sys.argv[1], "w") as z:
    z.writestr("f.csv", sys.argv[2] + "\n")
PY
    curl -fsS -X PUT "$ARCHIVE_URL" --upload-file "$PAYLOAD_DIR/archive.zip" >/dev/null || fail "put of the archive failed"
}

# `_etag` of the archive from a read that confirms the object with a HEAD, as `One` never reads the object.
current_etag()
{
    ${CLICKHOUSE_CLIENT} -q "SELECT _etag FROM s3('${ARCHIVE_URL}', 'test', 'testtest', 'One') SETTINGS ${READ_SETTINGS}"
}

read_entry()
{
    ${CLICKHOUSE_CLIENT} -q "
        SELECT x, _etag FROM s3('${URL_PREFIX}_a*.zip :: f.csv', 'test', 'testtest', 'CSV', 'x UInt64')
        SETTINGS ${READ_SETTINGS} FORMAT TabSeparated"
}

${CLICKHOUSE_CLIENT} -q "SYSTEM CLEAR OBJECT STORAGE IDENTITY CACHE" || fail "clear failed"

put_archive 1
etag1=$(current_etag) || fail "etag of the first archive failed"

# Two reads: the first one stores the identity of the archive, the second one finds it.
for i in 1 2
do
    row=$(read_entry) || fail "read ${i} failed"
    [[ $row == $'1\t'"${etag1}" ]] || fail "read ${i} returned '${row}', expected the row 1 and the etag ${etag1}"
done

put_archive 2

# The read comes first: a read of the archive with `One` confirms the object with a HEAD and refreshes the cache.
row=$(read_entry) || fail "read after the replace failed"
etag2=$(current_etag) || fail "etag of the second archive failed"
[[ $etag1 != "$etag2" ]] || fail "the replaced archive has the same etag ${etag1}"
[[ $row == $'2\t'"${etag2}" ]] || fail "read after the replace returned '${row}', expected the row 2 and the etag ${etag2} of the new archive"

echo OK
