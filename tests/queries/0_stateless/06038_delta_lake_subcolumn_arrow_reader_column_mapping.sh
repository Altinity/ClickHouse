#!/usr/bin/env bash
# Tags: no-fasttest, no-msan
# Tag no-fasttest: delta-kernel-rs is not in fast test
# Tag no-msan: delta-kernel-rs is not built with MSan

# https://github.com/Altinity/ClickHouse/issues/2622
# A subcolumn of a struct of a Delta Lake table with column mapping read as `NULL` when the table was created
# with `input_format_parquet_use_native_reader_v3 = 0` (the Arrow reader), whichever reader the `SELECT` used.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

DATA_DIR="${CUR_DIR}/data_delta_lake/struct_column_mapping"

for create_v3 in 0 1
do
    for select_v3 in 0 1
    do
        echo "--- created with native reader v3 = ${create_v3}, selected with ${select_v3}"
        $CLICKHOUSE_LOCAL --allow_experimental_delta_kernel_rs=1 -q "
        CREATE TABLE t ENGINE = DeltaLakeLocal('${DATA_DIR}') SETTINGS input_format_parquet_use_native_reader_v3 = ${create_v3};
        SELECT c1.id FROM t ORDER BY c1.id SETTINGS input_format_parquet_use_native_reader_v3 = ${select_v3};
        SELECT c1.values FROM t ORDER BY c1.id SETTINGS input_format_parquet_use_native_reader_v3 = ${select_v3};
        SELECT c1 FROM t ORDER BY c1.id SETTINGS input_format_parquet_use_native_reader_v3 = ${select_v3};
        "
    done
done
