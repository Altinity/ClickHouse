#!/usr/bin/env bash
# Tags: no-fasttest, no-replicated-database, no-distributed-cache
# Tag no-fasttest: needs the S3 disks of the CI config and the mock S3 server
# Tag no-replicated-database, no-distributed-cache: the tables use `disk = '...'`

# A data lake table on a disk reads through a storage that shares the S3 client of the disk. Creating or reading one more
# table on the same disk must not build another client: the client is the one the disk and the other tables use.
#
# This test sees the regression only on a server whose disks have not been reloaded: a config reload rebuilds the client
# of a disk and clears its restriction mode, after which a copy of the mode does not trigger a rebuild either.
# The sharing of the learned `DeleteObjects` capability is covered by the gtest
# `S3BulkDeleteFallback.ImmutableDataViewSharesLearnedBatchDeleteCapabilityWithTheDiskStorage`.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

fail()
{
    echo "FAIL: $*" >&2
    exit 1
}

TABLES=()
cleanup()
{
    for table in "${TABLES[@]}"
    do
        ${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS ${table}" >/dev/null 2>&1
    done
}
trap cleanup EXIT

READ_SETTINGS="max_threads = 1, enable_filesystem_cache = 0, use_page_cache_for_object_storage = 0, remote_filesystem_read_prefetch = 0, schema_inference_use_cache_for_s3 = 0, use_query_condition_cache = 0, use_cache_for_count_from_files = 0"

# Runs a query and sets `built` to the number of S3 clients that it builds. The client logs its provider type once, when
# it is built. Not run in a subshell: a failed query must end the test.
built=0
run_counting_clients()
{
    local output
    output=$(${CLICKHOUSE_CLIENT} --send_logs_level=trace -q "$1" 2>&1) || fail "query failed: $1: ${output}"
    built=$(grep -c "Provider type" <<< "${output}")
}

# Positive control: a query on an S3 storage that is new builds a client, and the counter must see it. Without this a
# changed log line would make every "built == 0" below true.
control_url="http://localhost:11111/test/05848_shares_client/${CLICKHOUSE_TEST_UNIQUE_NAME}_control.csv"
run_counting_clients "INSERT INTO FUNCTION s3('${control_url}', 'clickhouse', 'clickhouse', 'CSV', 'c0 Int32') SELECT 1"
[[ $built -ge 1 ]] || fail "the control query on a new S3 storage built ${built} S3 clients, expected at least 1: the counter does not work"

for disk in s3_disk s3_cache
do
    table_path="05848_shares_client/${CLICKHOUSE_TEST_UNIQUE_NAME}_${disk}/"
    first="t1_${disk}_${CLICKHOUSE_DATABASE}"
    second="t2_${disk}_${CLICKHOUSE_DATABASE}"
    TABLES+=("$first" "$second")

    ${CLICKHOUSE_CLIENT} -q "DROP TABLE IF EXISTS ${first}; DROP TABLE IF EXISTS ${second}" || fail "${disk}: drop failed"
    ${CLICKHOUSE_CLIENT} -q "CREATE TABLE ${first} (c0 Int32) ENGINE = Iceberg('${table_path}', 'Parquet') SETTINGS disk = '${disk}'" \
        || fail "${disk}: create failed"
    ${CLICKHOUSE_CLIENT} --allow_insert_into_iceberg=1 --async_insert=0 -q "INSERT INTO ${first} VALUES (1), (2), (3)" \
        || fail "${disk}: insert failed"
    rows=$(${CLICKHOUSE_CLIENT} -q "SELECT sum(c0) FROM ${first} SETTINGS ${READ_SETTINGS}") || fail "${disk}: first read failed"
    [[ $rows == "6" ]] || fail "${disk}: first read returned '${rows}', expected 6"

    # The first table has made whatever rebuild the disk needs. Another table on the disk must not make one more.
    run_counting_clients "CREATE TABLE ${second} ENGINE = Iceberg('${table_path}', 'Parquet') SETTINGS disk = '${disk}'"
    [[ $built == "0" ]] || fail "${disk}: creating the second table built ${built} S3 clients, expected 0"
    run_counting_clients "SELECT sum(c0) FROM ${second} SETTINGS ${READ_SETTINGS}"
    [[ $built == "0" ]] || fail "${disk}: reading the second table built ${built} S3 clients, expected 0"
    rows=$(${CLICKHOUSE_CLIENT} -q "SELECT sum(c0) FROM ${second} SETTINGS ${READ_SETTINGS}") || fail "${disk}: second read failed"
    [[ $rows == "6" ]] || fail "${disk}: second read returned '${rows}', expected 6"
done

echo OK
