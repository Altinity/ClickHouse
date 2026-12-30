#!/usr/bin/env bash
# Tags: no-fasttest

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

WORKING_DIR="${CLICKHOUSE_USER_FILES_UNIQUE}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/subchunks.parquet"

# One row group of 1000 rows with data pages of 100 rows. Page number p = number DIV 100.
#   a: one value per page.
#   s: the same, as a string.
#   n: Nullable; entirely NULL on even pages, and 5 on odd pages.
#   f: the same as `a`, but Float64. min == max does not prove a single value for floating point.
#   m: 9 on even pages, a varying value on odd pages.
${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT
    number AS k,
    intDiv(number, 100)::Int64 AS a,
    concat('v', toString(intDiv(number, 100))) AS s,
    if(intDiv(number, 100) % 2 = 0, NULL, 5)::Nullable(Int64) AS n,
    intDiv(number, 100)::Float64 AS f,
    if(intDiv(number, 100) % 2 = 0, 9, number)::Int64 AS m
  FROM numbers(1000)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 1000,
           output_format_parquet_data_page_size = 1, output_format_parquet_batch_size = 100,
           output_format_parquet_compression_method = 'none', output_format_parquet_write_bloom_filter = 0
"

STRUCTURE="k UInt64, a Int64, s String, n Nullable(Int64), f Float64, m Int64"
BASE="input_format_parquet_verify_checksums = 0"
TIER2="${BASE}, input_format_parquet_use_column_index_for_constant_columns = 1, input_format_parquet_max_block_size = 100"

QUERY="SELECT sum(k), sum(a), uniqExact(s), countIf(n IS NULL), sum(n), sum(f), sum(m) FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}')"
GROUP_QUERY="SELECT a, s, f, count() FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}') GROUP BY a, s, f ORDER BY a"

echo "-- reference result, the optimization is off"
${CLICKHOUSE_CLIENT} -q "${QUERY} SETTINGS input_format_parquet_use_constant_column_optimization = 0, ${BASE}"

echo "-- subgroups that are constant over their pages: the same result"
${CLICKHOUSE_CLIENT} -q "${QUERY} SETTINGS ${TIER2}"

echo "-- GROUP BY on the constant columns: the same result with and without the optimization"
${CLICKHOUSE_CLIENT} -q "${GROUP_QUERY} SETTINGS input_format_parquet_use_constant_column_optimization = 0, ${BASE}" > "${WORKING_DIR}/group_off.tsv"
${CLICKHOUSE_CLIENT} -q "${GROUP_QUERY} SETTINGS ${TIER2}" > "${WORKING_DIR}/group_on.tsv"
cmp "${WORKING_DIR}/group_off.tsv" "${WORKING_DIR}/group_on.tsv" && echo "same"
head -n 3 "${WORKING_DIR}/group_on.tsv"

echo "-- filters on a column with the Column Index loaded for the predicate"
${CLICKHOUSE_CLIENT} -q "SELECT count(), sum(m), uniqExact(s) FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}') WHERE a IN (2, 3, 7) SETTINGS ${TIER2}"
${CLICKHOUSE_CLIENT} -q "SELECT count(), sum(m), uniqExact(s) FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}') WHERE a IN (2, 3, 7) SETTINGS input_format_parquet_use_constant_column_optimization = 0, ${BASE}"

run_with_events()
{
    local name="$1"
    local query="$2"
    local settings="$3"
    ${CLICKHOUSE_CLIENT} --query_id="${CLICKHOUSE_TEST_UNIQUE_NAME}_${name}" -q "${query} SETTINGS ${settings}" > /dev/null
}

event()
{
    ${CLICKHOUSE_CLIENT} -q "
      SELECT ProfileEvents['$2']
      FROM system.query_log
      WHERE event_date >= yesterday() AND event_time >= now() - 600
        AND query_id = '${CLICKHOUSE_TEST_UNIQUE_NAME}_$1' AND type = 'QueryFinish' AND current_database = currentDatabase()
    "
}

run_with_events tier2 "${QUERY}" "${TIER2}"
run_with_events no_force "${QUERY}" "${BASE}, input_format_parquet_max_block_size = 100"
run_with_events off "${QUERY}" "input_format_parquet_use_constant_column_optimization = 0, ${TIER2}"
run_with_events float "SELECT sum(f), count() FROM file('${DATA_FILE}', Parquet, 'f Float64')" "${TIER2}"

${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log"

echo "-- the Column Index is loaded and constant subchunks are materialized"
event tier2 ParquetConstantColumnSubchunks | awk '{print ($1 > 0)}'
echo "-- no Column Index is loaded without the setting or a predicate: no constant subchunks"
event no_force ParquetConstantColumnSubchunks
echo "-- the optimization is off: no constant subchunks"
event off ParquetConstantColumnSubchunks
echo "-- a Float64 column is never materialized from the Column Index"
event float ParquetConstantColumnSubchunks

rm -rf "${WORKING_DIR}"
