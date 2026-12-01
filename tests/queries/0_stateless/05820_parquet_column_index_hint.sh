#!/usr/bin/env bash
# Tags: no-fasttest

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

USER_FILES_PATH=$($CLICKHOUSE_CLIENT_BINARY --query "select _path,_file from file('nonexist.txt', 'CSV', 'val1 char')" 2>&1 | grep Exception | awk '{gsub("/nonexist.txt","",$9); print $9}')
WORKING_DIR="${USER_FILES_PATH}/${CLICKHOUSE_TEST_UNIQUE_NAME}"
mkdir -p "${WORKING_DIR}"

# A file whose Column Index of `v` is malformed: the third page has min_value = 29 > max_value = 20.
# The data pages and the footer are fine.
FILE="${WORKING_DIR}/bad_column_index.parquet"
cp "${CUR_DIR}/data_parquet/05820_parquet_column_index_hint.parquet" "${FILE}"

STRUCTURE="k UInt64, v Nullable(Int64)"
COMMON="input_format_parquet_verify_checksums = 0"

# Prints the hint from the error message, or `ok` if the query succeeded.
run()
{
    ${CLICKHOUSE_CLIENT} -q "SELECT sum(v), count() FROM file('${FILE}', Parquet, '${STRUCTURE}') $1 SETTINGS ${COMMON}, $2" 2>&1 \
        | grep -o -m1 'in column index; use .* to ignore' || true
}

echo "-- no predicate, constant columns do not use the Column Index: not read, not an error"
${CLICKHOUSE_CLIENT} -q "SELECT sum(v), count() FROM file('${FILE}', Parquet, '${STRUCTURE}') SETTINGS ${COMMON}, input_format_parquet_use_column_index_for_constant_columns = 0"

echo "-- no predicate, the Column Index is read for the constant-column optimization"
run "" "input_format_parquet_use_column_index_for_constant_columns = 1"

echo "-- the same even if the offset index and page filtering are disabled"
run "" "input_format_parquet_use_column_index_for_constant_columns = 1, input_format_parquet_use_offset_index = 0, input_format_parquet_page_filter_push_down = 0"

echo "-- predicate on the column, page filtering only"
run "WHERE v > 5" "input_format_parquet_use_column_index_for_constant_columns = 0"

echo "-- predicate on the column and the constant-column optimization"
run "WHERE v > 5" "input_format_parquet_use_column_index_for_constant_columns = 1"

rm -rf "${WORKING_DIR}"
