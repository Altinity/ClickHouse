import time
from typing import NamedTuple, Optional

import pytest

from helpers.export_partition_helpers import (
    first_partition_id,
    make_iceberg_s3,
    make_source,
    unique_suffix,
    wait_for_export_status,
)

CLUSTER_INSTANCES = ["replica1"]

# The Iceberg sort-order gate. An export writes the rows of a part in the order they are stored, so the
# sort order that the destination Iceberg table declares is honoured by the exported files only when the
# source sorting key guarantees it: the destination sort order has to be a prefix of the source sorting key,
# each element being the source one or a monotonic function of it in the same direction, and a non-strictly
# monotonic function (`day`) can only be the last element. Rejections are synchronous.

COLUMNS = "id Int64, x DateTime64(6), y Int64, z Int64"
ROWS = (
    "(1, '2024-03-05 01:00:00', 9, 1), "
    "(2, '2024-03-05 20:00:00', 1, 2), "
    "(3, '2024-03-06 02:00:00', 5, 3)"
)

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
    # A destination without a sort order holds any order.
    pytest.param(SortOrderCase("(x, y)", ""), id="destination_unsorted"),
    pytest.param(SortOrderCase("(x, y)", "(x, y)"), id="same_key"),
    pytest.param(SortOrderCase("(x, y, z)", "(x, y)"), id="strict_prefix"),
    pytest.param(SortOrderCase("(x, y)", "(x)"), id="first_element"),
    # `day` is monotonic but not strictly, so it is only allowed as the last element.
    pytest.param(SortOrderCase("(x, y)", "toRelativeDayNum(x)"), id="day_of_last_element"),
    pytest.param(SortOrderCase("(y, x)", "(y, toRelativeDayNum(x))"), id="day_after_identical_prefix"),
    pytest.param(
        SortOrderCase("(x DESC, y)", "(x DESC)", source_settings=REVERSE_KEY),
        id="descending_prefix",
    ),
]

REJECTED_CASES = [
    # `day` merges several values of `x` into ties that the rows are not ordered by `y` within.
    pytest.param(
        SortOrderCase("(x, y)", "(toRelativeDayNum(x), y)", error_substring="non-strictly monotonic"),
        id="day_is_not_the_last_element",
    ),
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
            "(x)", "(x)", columns="id Int64, x Int64, y Int64", rows="(1, 1, 20), (2, 2, 10)",
            destination_columns="id Int64, y Int64, x Int64", error_substring="same position",
        ),
        id="swapped_columns",
    ),
    pytest.param(
        SortOrderCase(
            "(x)", "(a)", columns="id Int64, x Int64, y Int64", rows="(1, 1, 20), (2, 2, 10)",
            destination_columns="id Int64, a Int64, y Int64", error_substring="same position",
        ),
        id="renamed_column",
    ),
    # Casting `DateTime64(9)` to `DateTime64(6)` turns the two distinct values into a tie, which `id` would have to order.
    pytest.param(
        SortOrderCase(
            "(ts, id)", "(ts, id)", columns="ts DateTime64(9), id Int64",
            rows="('2024-03-05 01:00:00.000000100', 9), ('2024-03-05 01:00:00.000000200', 1)",
            destination_columns="ts DateTime64(6), id Int64", error_substring="non-strictly monotonic",
        ),
        id="datetime64_precision_loss",
    ),
    # A hash is not monotonic, so nothing relates the order of its values to the order of the source key.
    pytest.param(
        SortOrderCase(
            "(k)", "icebergBucket(8, k)", columns="id Int64, k Int64", rows="(1, 10), (2, 20)",
            error_substring="destination sort order",
        ),
        id="bucket_is_not_monotonic",
    ),
    # MergeTree stores the NULLs of an ascending key last, while a table created by ClickHouse declares `nulls-first`.
    pytest.param(
        SortOrderCase(
            "(k)", "(k)", columns="id Int64, k Nullable(Int64)", rows="(1, 10), (2, NULL)",
            source_settings="allow_nullable_key = 1", error_substring="nulls-first",
        ),
        id="nullable_null_order",
    ),
]


def create_tables(node, case: SortOrderCase, source_engine: str):
    uid = unique_suffix()
    mt_table = f"mt_sort_{uid}"
    iceberg_table = f"iceberg_sort_{uid}"

    make_source(
        node, mt_table, case.columns, "tuple()", engine=source_engine,
        order_by=case.source_order_by, replica_name="replica1", extra_settings=case.source_settings,
    )
    node.query(f"INSERT INTO {mt_table} VALUES {case.rows}")
    make_iceberg_s3(
        node, iceberg_table, case.destination_columns or case.columns, order_by=case.destination_order_by)
    return mt_table, iceberg_table


def export_partition_query(node, mt_table, iceberg_table):
    pid = first_partition_id(node, mt_table)
    return pid, f"ALTER TABLE {mt_table} EXPORT PARTITION ID '{pid}' TO TABLE {iceberg_table}"


def export_part_query(node, mt_table, iceberg_table):
    part = node.query(
        f"SELECT name FROM system.parts WHERE database = currentDatabase() AND table = '{mt_table}' "
        f"AND active ORDER BY name LIMIT 1"
    ).strip()
    return part, f"ALTER TABLE {mt_table} EXPORT PART '{part}' TO TABLE {iceberg_table}"


EXPORT_SETTINGS = {"allow_insert_into_iceberg": 1, "allow_experimental_export_merge_tree_part": 1}


def wait_for_export_part(node, mt_table, part, timeout=60):
    deadline = time.time() + timeout
    while time.time() < deadline:
        node.query("SYSTEM FLUSH LOGS")
        count = node.query(
            f"SELECT count() FROM system.part_log WHERE event_type = 'ExportPart' "
            f"AND database = currentDatabase() AND table = '{mt_table}' AND part_name = '{part}'"
        ).strip()
        if count != "0":
            return
        time.sleep(0.5)
    raise TimeoutError(f"ExportPart event for part {part!r} of {mt_table!r} did not appear within {timeout}s")


@pytest.mark.parametrize("case", ACCEPTED_CASES)
def test_export_partition_sort_order_accepted(cluster, source_engine, case):
    node = cluster.instances["replica1"]
    mt_table, iceberg_table = create_tables(node, case, source_engine)

    pid, query = export_partition_query(node, mt_table, iceberg_table)
    node.query(query, settings=EXPORT_SETTINGS)
    wait_for_export_status(node, mt_table, iceberg_table, pid, "COMPLETED")

    src = node.query(f"SELECT * FROM {mt_table} ORDER BY id")
    dst = node.query(f"SELECT * FROM {iceberg_table} ORDER BY id")
    assert src == dst, f"destination rows differ from source:\n{src}\n---\n{dst}"


@pytest.mark.parametrize("case", REJECTED_CASES)
def test_export_partition_sort_order_rejected(cluster, source_engine, case):
    node = cluster.instances["replica1"]
    mt_table, iceberg_table = create_tables(node, case, source_engine)

    _pid, query = export_partition_query(node, mt_table, iceberg_table)
    error = node.query_and_get_error(query, settings=EXPORT_SETTINGS)
    assert "BAD_ARGUMENTS" in error, f"Expected BAD_ARGUMENTS, got: {error!r}"
    assert case.error_substring in error, f"Expected {case.error_substring!r} in: {error!r}"

    count = int(node.query(f"SELECT count() FROM {iceberg_table}").strip())
    assert count == 0, f"Expected 0 rows in the destination after a rejected export, got {count}"


@pytest.mark.parametrize("case", ACCEPTED_CASES)
def test_export_part_sort_order_accepted(cluster, source_engine, case):
    node = cluster.instances["replica1"]
    mt_table, iceberg_table = create_tables(node, case, source_engine)

    part, query = export_part_query(node, mt_table, iceberg_table)
    node.query(query, settings=EXPORT_SETTINGS)
    wait_for_export_part(node, mt_table, part)

    src = node.query(f"SELECT * FROM {mt_table} ORDER BY id")
    dst = node.query(f"SELECT * FROM {iceberg_table} ORDER BY id")
    assert src == dst, f"destination rows differ from source:\n{src}\n---\n{dst}"


@pytest.mark.parametrize("case", REJECTED_CASES)
def test_export_part_sort_order_rejected(cluster, source_engine, case):
    node = cluster.instances["replica1"]
    mt_table, iceberg_table = create_tables(node, case, source_engine)

    _part, query = export_part_query(node, mt_table, iceberg_table)
    error = node.query_and_get_error(query, settings=EXPORT_SETTINGS)
    assert "BAD_ARGUMENTS" in error, f"Expected BAD_ARGUMENTS, got: {error!r}"
    assert case.error_substring in error, f"Expected {case.error_substring!r} in: {error!r}"

    count = int(node.query(f"SELECT count() FROM {iceberg_table}").strip())
    assert count == 0, f"Expected 0 rows in the destination after a rejected export, got {count}"
