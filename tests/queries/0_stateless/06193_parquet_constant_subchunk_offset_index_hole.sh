#!/usr/bin/env bash
# Tags: no-fasttest

# A hole in the Offset Index must not be filled with a neighbour page's constant.
# Page headers still say each page has 100 rows. Moving the second page's
# `first_row_index` from 100 to 110 makes the first page claim rows [0, 110).
# The decode path rejects that mismatch. The constant-subchunk path must reject it too.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

WORKING_DIR="${CLICKHOUSE_USER_FILES_UNIQUE}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/pages.parquet"
HOLE_FILE="${WORKING_DIR}/hole.parquet"

${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT if(number < 100, 7, 8)::Int64 AS a
  FROM numbers(200)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 200,
           output_format_parquet_data_page_size = 1, output_format_parquet_batch_size = 100,
           output_format_parquet_compression_method = 'none', output_format_parquet_write_bloom_filter = 0
"

STRUCTURE="a Int64"
BASE="input_format_parquet_verify_checksums = 0"
TIER2="${BASE}, input_format_parquet_use_column_index_for_constant_columns = 1, input_format_parquet_max_block_size = 10"

echo "-- valid file, the constant-subchunk path returns the same sum"
${CLICKHOUSE_CLIENT} -q "SELECT sum(a), count() FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}') SETTINGS ${TIER2}"

cp "${DATA_FILE}" "${HOLE_FILE}"

# Rewrite the second page's first_row_index from 100 to 110. Both values use two bytes
# in the Thrift compact protocol, so the rest of the file stays in place.
python3 -I "$CUR_DIR"/helpers/parquet_offset_index_first_row.py "${HOLE_FILE}" 1 --expect-starts 0,100

expect_mismatch()
{
    ${CLICKHOUSE_CLIENT} -q "SELECT sum(a) FROM file('${HOLE_FILE}', Parquet, '${STRUCTURE}') SETTINGS $1" 2>&1 \
        | grep -o -m1 "doesn't match offset index" || echo "missing error"
}

echo "-- patched middle hole, decode path"
expect_mismatch "${BASE}, input_format_parquet_use_column_index_for_constant_columns = 0"

echo "-- patched middle hole, constant-subchunk path"
expect_mismatch "${TIER2}"

rm -rf "${WORKING_DIR}"
