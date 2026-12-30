#!/usr/bin/env bash
# Tags: no-fasttest

# A constant-subgroup page-header mismatch is detected while `ColumnDataPrefetch`
# is scheduled. The error must name that stage. The previous stage's batch used
# to label the same mismatch `ColumnIndexAndOffsetIndex`. Decode still reports
# `ColumnData`, because it checks the page header while decoding the page.
# The first default-size subgroup has to be constant, otherwise the header check
# never runs on the constant-subchunk path.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

WORKING_DIR="${CLICKHOUSE_USER_FILES_UNIQUE}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/pages.parquet"
HOLE_FILE="${WORKING_DIR}/hole.parquet"

${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT if(number < 80000, 7, 8)::Int64 AS a
  FROM numbers(120000)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 120000,
           output_format_parquet_data_page_size = 1, output_format_parquet_batch_size = 100,
           output_format_parquet_compression_method = 'none', output_format_parquet_write_bloom_filter = 0,
           output_format_parquet_max_dictionary_size = 0
"

STRUCTURE="a Int64"
BASE="max_threads = 1, input_format_parquet_max_block_size = 65409, input_format_parquet_verify_checksums = 0"
TIER2="${BASE}, input_format_parquet_use_column_index_for_constant_columns = 1"

echo "-- valid file, the constant-subchunk path returns the same sum"
${CLICKHOUSE_CLIENT} -q "SELECT sum(a), countIf(a = 7), countIf(a = 8) FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}') SETTINGS ${TIER2}"

cp "${DATA_FILE}" "${HOLE_FILE}"

# Rewrite the second page's first_row_index from 100 to 110. That page sits in the
# first constant subgroup. Both values use two bytes in the Thrift compact protocol.
python3 -I "$CUR_DIR"/helpers/parquet_offset_index_first_row.py "${HOLE_FILE}" 1 --expect-starts 0,100

expect_stage()
{
    local out stages unique
    out=$(${CLICKHOUSE_CLIENT} -q "SELECT sum(a) FROM file('${HOLE_FILE}', Parquet, '${STRUCTURE}') SETTINGS $1" 2>&1 || true)
    echo "${out}" | grep -q "doesn't match offset index" || { echo "missing error"; return; }
    stages=$(echo "${out}" | grep -o 'read stage: [A-Za-z0-9_]*' || true)
    unique=$(echo "${stages}" | sed '/^$/d' | sort -u)
    if [ -z "${unique}" ]; then
        echo "missing stage"
    elif [ "$(echo "${unique}" | wc -l | tr -d ' ')" -eq 1 ]; then
        echo "${unique}"
    else
        echo "${stages}" | paste -sd ',' -
    fi
}

echo "-- first-subgroup hole, decode path"
expect_stage "${BASE}, input_format_parquet_use_column_index_for_constant_columns = 0"

echo "-- first-subgroup hole, constant-subchunk path"
expect_stage "${TIER2}"

echo "-- first-subgroup hole, constant-subchunk path, small block"
expect_stage "${TIER2}, input_format_parquet_max_block_size = 100"

rm -rf "${WORKING_DIR}"
