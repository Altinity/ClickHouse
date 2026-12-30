#!/usr/bin/env bash
# Tags: no-fasttest

# A constant subgroup can span more constant-only pages than one local read window.
# Every overlapping page header still has to be checked. An Offset Index hole past the
# first window must fail the same way as decode, including a hole that would otherwise
# return the neighbouring page's constant.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

WORKING_DIR="${CLICKHOUSE_USER_FILES_UNIQUE}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/pages.parquet"
HOLE_FILE="${WORKING_DIR}/hole.parquet"
SHIFT_FILE="${WORKING_DIR}/shift.parquet"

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
BASE="max_threads = 1, input_format_parquet_verify_checksums = 0"
TIER2="${BASE}, input_format_parquet_use_column_index_for_constant_columns = 1"

echo "-- valid file, the constant-subchunk path returns the same sum"
${CLICKHOUSE_CLIENT} -q "SELECT sum(a), countIf(a = 7), countIf(a = 8) FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}') SETTINGS ${TIER2}"

cp "${DATA_FILE}" "${HOLE_FILE}"
cp "${DATA_FILE}" "${SHIFT_FILE}"

# Page 400 starts at row 40000, inside the constant run of 7 and past the first local
# header window. The shifted file also moves every later page, so only the preceding
# page's claimed span disagrees with its header.
python3 -I "$CUR_DIR"/helpers/parquet_offset_index_first_row.py "${HOLE_FILE}" 400
python3 -I "$CUR_DIR"/helpers/parquet_offset_index_first_row.py "${SHIFT_FILE}" 800 --shift-rest

expect_mismatch()
{
    ${CLICKHOUSE_CLIENT} -q "SELECT sum(a) FROM file('$1', Parquet, '${STRUCTURE}') SETTINGS $2" 2>&1 \
        | grep -o -m1 "doesn't match offset index" || echo "missing error"
}

echo "-- hole past the first header window, decode path"
expect_mismatch "${HOLE_FILE}" "${BASE}, input_format_parquet_use_column_index_for_constant_columns = 0"

echo "-- hole past the first header window, constant-subchunk path"
expect_mismatch "${HOLE_FILE}" "${TIER2}"

echo "-- shifted hole that would return the wrong constant, decode path"
expect_mismatch "${SHIFT_FILE}" "${BASE}, input_format_parquet_max_block_size = 80010, input_format_parquet_use_column_index_for_constant_columns = 0"

echo "-- shifted hole that would return the wrong constant, constant-subchunk path"
expect_mismatch "${SHIFT_FILE}" "${TIER2}, input_format_parquet_max_block_size = 80010"

rm -rf "${WORKING_DIR}"
