#!/usr/bin/env bash
# Tags: no-fasttest
# Regression test for use-after-free in `applyIcebergIdentityPartitionAggregationIfPossible`
# when building `min`/`max` state for `String` identity-partition values longer than
# `SingleValueDataString`'s inline buffer (~48 bytes).

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

set -euo pipefail

TABLE="t_${CLICKHOUSE_TEST_UNIQUE_NAME}"
TABLE_PATH="${USER_FILES_PATH}/${TABLE}/"

cleanup()
{
    ${CLICKHOUSE_CLIENT} --query "DROP TABLE IF EXISTS ${TABLE}" || true
    rm -rf "${TABLE_PATH}"
}
trap cleanup EXIT

S1="aaaa_long_partition_value_exceeding_single_value_data_string_inline_buffer_00001"
S2="mmmm_long_partition_value_exceeding_single_value_data_string_inline_buffer_00002"
S3="zzzz_long_partition_value_exceeding_single_value_data_string_inline_buffer_00003"

${CLICKHOUSE_CLIENT} --query "
    CREATE TABLE ${TABLE} (s String, g String, k Int64)
    ENGINE = IcebergLocal('${TABLE_PATH}', 'Parquet')
    PARTITION BY (s, g)
    SETTINGS allow_experimental_iceberg_compaction = 0"

${CLICKHOUSE_CLIENT} --query "
    INSERT INTO ${TABLE}
    SETTINGS allow_insert_into_iceberg = 1, async_insert = 0
    VALUES
        ('${S1}', 'g1', 1),
        ('${S1}', 'g1', 2),
        ('${S2}', 'g1', 3),
        ('${S2}', 'g2', 4),
        ('${S3}', 'g2', 5)"

SETTINGS="SETTINGS allow_experimental_iceberg_read_optimization = 1, use_iceberg_metadata_files_cache = 0, enable_parallel_replicas = 0"

${CLICKHOUSE_CLIENT} --query "SELECT min(s), max(s), count() FROM ${TABLE} ${SETTINGS}"
${CLICKHOUSE_CLIENT} --query "SELECT g, min(s), max(s), count() FROM ${TABLE} GROUP BY g ORDER BY g ${SETTINGS}"
${CLICKHOUSE_CLIENT} --query "SELECT min(s), max(s) FROM ${TABLE} WHERE s > '${S1}' ${SETTINGS}"
