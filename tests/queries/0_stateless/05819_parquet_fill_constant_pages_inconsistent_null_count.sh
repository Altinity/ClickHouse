#!/usr/bin/env bash
# Tags: no-fasttest

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

USER_FILES_PATH=$($CLICKHOUSE_CLIENT_BINARY --query "select _path,_file from file('nonexist.txt', 'CSV', 'val1 char')" 2>&1 | grep Exception | awk '{gsub("/nonexist.txt","",$9); print $9}')
WORKING_DIR="${USER_FILES_PATH}/${CLICKHOUSE_TEST_UNIQUE_NAME}"
mkdir -p "${WORKING_DIR}"

VALID_FILE="${WORKING_DIR}/valid.parquet"
INCONSISTENT_FILE="${WORKING_DIR}/inconsistent.parquet"

# A valid file with four data pages of 10 rows in the `v` column chunk: a page that only holds 7,
# a page that is entirely NULL, a page of distinct values, and another page that only holds 7.
${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${VALID_FILE}', Parquet)
  SELECT number AS k, multiIf(number < 10, 7, number < 20, NULL, number < 30, number, 7)::Nullable(Int64) AS v
  FROM numbers(40)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 40,
           output_format_parquet_data_page_size = 1, output_format_parquet_batch_size = 10,
           output_format_parquet_compression_method = 'none', output_format_parquet_write_bloom_filter = 0
"

# The same file with the footer statistics patched to say that `v` has no NULLs (`null_count = 0`),
# while the Column Index of `v` still marks the second page as entirely NULL. The footer and the
# Column Index disagree. The data pages are untouched, so the NULL page really has no values.
cp "${CUR_DIR}/data_parquet/05819_parquet_fill_constant_pages_inconsistent_null_count.parquet" "${INCONSISTENT_FILE}"

STRUCTURE="k UInt64, v Nullable(Int64)"
SETTINGS="input_format_parquet_verify_checksums = 0, input_format_parquet_use_column_index_for_constant_columns = 1, input_format_parquet_fill_constant_pages"

echo "-- valid file: filling constant and all-null pages gives the same result as decoding them"
for fill in 0 1
do
    ${CLICKHOUSE_CLIENT} -q "
      SELECT sum(v), countIf(v IS NULL), count()
      FROM file('${VALID_FILE}', Parquet, '${STRUCTURE}')
      SETTINGS ${SETTINGS} = ${fill}
    "
done

# The footer says there are no NULLs, so there is no null map for the all-null page. The reader must
# not fill that page from the Column Index; it reads it normally and reports the bad data.
echo "-- inconsistent file: an error, with and without filling"
for fill in 0 1
do
    ${CLICKHOUSE_CLIENT} -q "
      SELECT sum(v), countIf(v IS NULL), count()
      FROM file('${INCONSISTENT_FILE}', Parquet, '${STRUCTURE}')
      SETTINGS ${SETTINGS} = ${fill}
    " 2>&1 | grep -o -m1 'ATTEMPT_TO_READ_AFTER_EOF'
done

rm -rf "${WORKING_DIR}"
