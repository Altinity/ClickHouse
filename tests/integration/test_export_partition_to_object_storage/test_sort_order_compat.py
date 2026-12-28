from typing import NamedTuple, Optional

import pytest

from helpers.export_partition_helpers import (
    first_partition_id,
    make_source,
    unique_suffix,
    wait_for_export_status,
)

CLUSTER_INSTANCES = ["replica1"]

# The sort-order gate for a plain object-storage destination. The engine ignores the `ORDER BY` of its
# definition, but the export validates it like the sort order of an Iceberg table: it has to be guaranteed by
# the source sorting key, and a destination without one accepts any source. Rejections are synchronous.

COLUMNS = "id UInt64, year UInt16, x Int64, y Int64, z Int64"
ROWS = "(1, 2020, 3, 9, 1), (2, 2020, 1, 5, 2), (3, 2020, 2, 7, 3)"

REVERSE_KEY = "allow_experimental_reverse_key = 1"


class SortOrderCase(NamedTuple):
    source_order_by: str
    destination_order_by: str
    columns: str = COLUMNS
    rows: str = ROWS
    # The columns of the destination table, the same as the source ones by default.
    destination_columns: Optional[str] = None
    source_settings: str = ""
    # Substring of the error of a rejected case, `None` for an accepted one.
    error_substring: Optional[str] = None


ACCEPTED_CASES = [
    pytest.param(SortOrderCase("(x, y)", ""), id="destination_unsorted"),
    pytest.param(SortOrderCase("tuple()", ""), id="both_unsorted"),
    pytest.param(SortOrderCase("(x, y)", "(x, y)"), id="same_key"),
    pytest.param(SortOrderCase("(x, y, z)", "(x, y)"), id="strict_prefix"),
    # A subcolumn sort key is located by the position of the column that owns it.
    pytest.param(
        SortOrderCase(
            "(t.a)", "(t.a)", columns="id UInt64, year UInt16, t Tuple(a Int64, b Int64)",
            rows="(1, 2020, (3, 1)), (2, 2020, (1, 2)), (3, 2020, (2, 3))",
        ),
        id="tuple_subcolumn",
    ),
    pytest.param(
        SortOrderCase("(x DESC, y)", "(x DESC)", source_settings=REVERSE_KEY),
        id="descending_prefix",
    ),
]

REJECTED_CASES = [
    pytest.param(SortOrderCase("(x, y, z)", "(y)", error_substring="destination sort order"), id="skips_first_element"),
    pytest.param(SortOrderCase("(x, y)", "(y, x)", error_substring="destination sort order"), id="wrong_element_order"),
    pytest.param(SortOrderCase("(x, y)", "(x, z)", error_substring="destination sort order"), id="column_not_in_source_key"),
    pytest.param(SortOrderCase("(x)", "(x, y)", error_substring="more than"), id="longer_than_source_key"),
    pytest.param(SortOrderCase("tuple()", "(x)", error_substring="more than"), id="unsorted_source"),
    pytest.param(SortOrderCase("(x)", "(x DESC)", error_substring="is DESCENDING"), id="descending_over_ascending"),
    pytest.param(
        SortOrderCase("(x DESC)", "(x)", source_settings=REVERSE_KEY, error_substring="is ASCENDING"),
        id="ascending_over_descending",
    ),
    # The columns are matched by position, so the destination `x` receives the values of the source `y`, which are not sorted.
    pytest.param(
        SortOrderCase(
            "(x)", "(x)", columns="id UInt64, year UInt16, x Int64, y Int64", rows="(1, 2020, 1, 20), (2, 2020, 2, 10)",
            destination_columns="id UInt64, year UInt16, y Int64, x Int64", error_substring="same position",
        ),
        id="swapped_columns",
    ),
    pytest.param(
        SortOrderCase(
            "(x)", "(a)", columns="id UInt64, year UInt16, x Int64, y Int64", rows="(1, 2020, 1, 20), (2, 2020, 2, 10)",
            destination_columns="id UInt64, year UInt16, a Int64, y Int64", error_substring="same position",
        ),
        id="renamed_column",
    ),
]


def create_tables(node, case: SortOrderCase, source_engine: str):
    uid = unique_suffix()
    mt_table = f"mt_sort_{uid}"
    s3_table = f"s3_sort_{uid}"

    make_source(
        node, mt_table, case.columns, "year", engine=source_engine,
        order_by=case.source_order_by, replica_name="replica1", extra_settings=case.source_settings,
    )
    node.query(f"INSERT INTO {mt_table} VALUES {case.rows}")

    order_by_clause = f"ORDER BY {case.destination_order_by}" if case.destination_order_by else ""
    node.query(
        f"CREATE TABLE {s3_table} ({case.destination_columns or case.columns})"
        f" ENGINE = S3(s3_conn, filename='{s3_table}', format=Parquet, partition_strategy='hive')"
        f" PARTITION BY year {order_by_clause}"
    )
    return mt_table, s3_table


@pytest.mark.parametrize("case", ACCEPTED_CASES)
def test_export_partition_sort_order_accepted(cluster, source_engine, case):
    node = cluster.instances["replica1"]
    mt_table, s3_table = create_tables(node, case, source_engine)

    pid = first_partition_id(node, mt_table)
    node.query(f"ALTER TABLE {mt_table} EXPORT PARTITION ID '{pid}' TO TABLE {s3_table}")
    wait_for_export_status(node, mt_table, s3_table, pid, "COMPLETED", timeout=90)

    src = node.query(f"SELECT * FROM {mt_table} ORDER BY id")
    dst = node.query(f"SELECT * FROM {s3_table} ORDER BY id")
    assert src == dst, f"destination rows differ from source:\n{src}\n---\n{dst}"


@pytest.mark.parametrize("case", REJECTED_CASES)
def test_export_partition_sort_order_rejected(cluster, source_engine, case):
    node = cluster.instances["replica1"]
    mt_table, s3_table = create_tables(node, case, source_engine)

    pid = first_partition_id(node, mt_table)
    error = node.query_and_get_error(f"ALTER TABLE {mt_table} EXPORT PARTITION ID '{pid}' TO TABLE {s3_table}")
    assert "BAD_ARGUMENTS" in error, f"Expected BAD_ARGUMENTS, got: {error!r}"
    assert case.error_substring in error, f"Expected {case.error_substring!r} in: {error!r}"

    count = int(node.query(f"SELECT count() FROM {s3_table}").strip())
    assert count == 0, f"Expected 0 rows in the destination after a rejected export, got {count}"
