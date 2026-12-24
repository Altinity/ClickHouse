"""
A dropped table's ref stream drains in the namespace janitor on RustFS: in one deleting round on a store with a
batch delete and on one with a small `objects_chunk_size_to_delete`, and with one request per key on one without a
batch delete.
"""
import pytest

from helpers.cluster import ClickHouseCluster

cluster = ClickHouseCluster(__file__)

# Enough for more than one janitor page; small enough for the INSERT to finish under MSan.
INSERTS = 1100
MAX_ROUNDS = 3
# One request per key can outlast the time budget of a janitor pass on a slow host; the next round continues.
MAX_ROUNDS_NO_BATCH = 30


@pytest.fixture(scope="module", autouse=True)
def start_cluster():
    cluster.add_instance(
        "node",
        main_configs=["configs/storage_conf.xml"],
        with_rustfs=True,
        stay_alive=True,
    )
    try:
        cluster.start()
        yield cluster
    finally:
        cluster.shutdown()


def stream_keys(disk):
    prefix = f"cas_janitor_{disk.removeprefix('cas_')}/cas/ns/stream/"
    return [
        o.object_name
        for o in cluster.rustfs_client.list_objects(cluster.rustfs_bucket, prefix, recursive=True)
        if "/_log/" in o.object_name or "/_snap/" in o.object_name
    ]


def seed_and_drop(node, disk):
    node.query(f"DROP TABLE IF EXISTS t_{disk} SYNC")
    node.query(
        f"CREATE TABLE t_{disk} (k UInt64) ENGINE = MergeTree ORDER BY k "
        f"SETTINGS storage_policy = '{disk}', parts_to_delay_insert = 100000, parts_to_throw_insert = 100000"
    )
    node.query(f"SYSTEM STOP MERGES t_{disk}")
    # One row per block gives one part per row without INSERTS client round trips.
    node.query(
        f"INSERT INTO t_{disk} SELECT number FROM numbers({INSERTS}) SETTINGS max_block_size = 1, "
        "max_insert_block_size = 1, min_insert_block_size_rows = 1, min_insert_block_size_bytes = 0, "
        "max_insert_threads = 1",
        timeout=600,
    )
    assert len(stream_keys(disk)) >= INSERTS
    node.query(f"DROP TABLE t_{disk} SYNC")
    return len(stream_keys(disk))


def janitor_rows(node, disk, since):
    node.query("SYSTEM FLUSH LOGS")
    columns = [
        "removed_namespace_pages",
        "removed_namespace_objects_deleted",
        "removed_namespace_objects_listed",
        "removed_namespace_objects_leaked",
        "is_time_budget_exhausted",
    ]
    select = ", ".join(f"phase_metrics['{c}']" for c in columns)
    out = node.query(
        f"SELECT {select}, ProfileEvents['DiskS3DeleteObjects'] FROM system.cas_gc_log WHERE event_type = 'PhaseFinish' AND phase = 'DeleteRemovedNamespaceObjects' "
        f"AND hasAll(mapKeys(phase_metrics), {columns}) "
        f"AND disk_name = '{disk}' AND event_time_microseconds >= toDateTime64('{since}', 6) "
        "ORDER BY event_time_microseconds FORMAT TSV"
    )
    return [dict(zip(columns + ["delete_requests"], map(int, line.split("\t")))) for line in out.strip().splitlines()]


@pytest.mark.parametrize("disk", ["cas_batch", "cas_small_chunk", "cas_no_batch"])
def test_dropped_table_drains(disk):
    node = cluster.instances["node"]
    since = node.query("SELECT now64(6)").strip()
    dead_keys = seed_and_drop(node, disk)
    max_rounds = MAX_ROUNDS_NO_BATCH if disk == "cas_no_batch" else MAX_ROUNDS
    for _ in range(max_rounds):
        node.query(f"SYSTEM CAS GC RUN {disk}")
        if not stream_keys(disk):
            break
    assert not stream_keys(disk), f"{disk}: dead ref stream keys left after {max_rounds} rounds"
    rows = janitor_rows(node, disk, since)
    deleting = [r for r in rows if r["removed_namespace_objects_deleted"] > 0]
    assert deleting, f"{disk}: no round deleted anything: {rows}"
    if disk == "cas_no_batch":
        # The last deleting round can also end on its budget: it can delete the last keys on the page that uses it up.
        assert all(r["is_time_budget_exhausted"] == 1 for r in deleting[:-1]), f"{disk}: a round stopped early: {rows}"
    else:
        assert len(deleting) == 1, f"{disk}: expected one deleting round, got {rows}"
        assert deleting[-1]["is_time_budget_exhausted"] == 0, f"{disk}: {rows}"
    total = {column: sum(r[column] for r in deleting) for column in deleting[0]}
    assert total["removed_namespace_objects_deleted"] >= dead_keys, f"{disk}: not all {dead_keys} dead keys were deleted: {rows}"
    assert total["removed_namespace_objects_listed"] >= dead_keys
    assert total["removed_namespace_pages"] >= 3, f"{disk}: the janitor listed the dead keys in fewer than three pages: {rows}"
    assert total["removed_namespace_objects_leaked"] == 0
    if disk == "cas_batch":
        assert total["delete_requests"] * 10 < dead_keys, f"{disk}: the dead keys did not go in batches: {rows}"
    elif disk == "cas_small_chunk":
        # One request per 100 keys, plus a short request at the end of each listing page.
        assert dead_keys // 100 <= total["delete_requests"] < dead_keys // 50, f"{disk}: {rows}"
    else:
        assert total["delete_requests"] >= dead_keys, f"{disk}: expected one request per key: {rows}"
