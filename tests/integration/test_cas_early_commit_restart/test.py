import shlex
import threading
import time

import pytest
from helpers.cluster import ClickHouseCluster

cluster = ClickHouseCluster(__file__)

DISK = "disk_cas_shared"


@pytest.fixture(scope="module", autouse=True)
def start_cluster():
    cluster.add_instance(
        "node1",
        main_configs=["configs/storage_conf.xml", "configs/server_root_id_node1.xml", "configs/quiet_system_logs.xml"],
        with_rustfs=True,
        stay_alive=True,
    )
    try:
        cluster.start()
        yield cluster
    finally:
        cluster.shutdown()


def _wait(pred, timeout=120, desc=""):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            if pred():
                return
        except Exception:
            pass
        time.sleep(1)
    raise AssertionError("timeout: " + (desc() if callable(desc) else desc))


def _cli_rows(node, query):
    # SYSTEM queries take no FORMAT clause; the format is a client option. Columns are looked up by header name.
    out = node.exec_in_container(
        ["bash", "-c", "clickhouse client --format TSVWithNames --query " + shlex.quote(query)]
    ).strip().split("\n")
    header = out[0].split("\t")
    return [dict(zip(header, line.split("\t"))) for line in out[1:]]


def _assert_fsck_clean(node):
    # Same shape as tests/queries/0_stateless/04290_cas_no_leftovers.sh: the dropped temporary ref leaves unreachable
    # blobs that GC retires over later rounds, so run rounds until FSCK finds nothing left. The wait reads FSCK, not
    # the row of a manual round: rounds share one deferral counter, so the scheduled round may do every fold while
    # each manual one is deferred.
    last = []

    def clean():
        _cli_rows(node, f"SYSTEM CAS GC RUN '{DISK}'")
        last[:] = _cli_rows(node, f"SYSTEM CAS FSCK '{DISK}'")
        return bool(last) and last[0]["status"] == "Ok" and all(
            last[0][column] == "0" for column in ("blobs_unreferenced", "manifests_unreferenced", "blobs_unaccounted", "intents_listed"))

    _wait(clean, timeout=120, desc=lambda: "FSCK clean after GC: {}".format(last))


def test_crash_between_early_commit_and_rename_leaves_no_part(start_cluster):
    node = cluster.instances["node1"]
    node.query("DROP TABLE IF EXISTS t_restart SYNC")
    node.query(
        "CREATE TABLE t_restart (a UInt64) ENGINE = MergeTree ORDER BY a "
        "SETTINGS storage_policy = 'cas_shared', min_bytes_for_wide_part = 0, "
        "temporary_directories_lifetime = 1, merge_tree_clear_old_temporary_directories_interval_seconds = 1"
    )
    node.query("SYSTEM ENABLE FAILPOINT part_storage_pause_after_commit_transaction")

    def insert():
        try:
            node.query("INSERT INTO t_restart SELECT number FROM numbers(1000)")
        except Exception:
            pass  # the server is killed under this query

    t = threading.Thread(target=insert, daemon=True)
    t.start()
    try:
        # The failpoint is global and pauses only the first part commit. Waiting on it instead of polling
        # cas_log: a log flush would itself be a part commit.
        node.query("SYSTEM WAIT FAILPOINT part_storage_pause_after_commit_transaction PAUSE", timeout=120)
        assert (
            node.query("SELECT count() FROM system.processes WHERE query LIKE 'INSERT INTO t_restart%'").strip() == "1"
        ), "the parked commit must belong to the INSERT"
        node.stop_clickhouse(kill=True)
    finally:
        # Releases the parked INSERT if the kill was not reached; a no-op once the server is gone.
        try:
            node.query("SYSTEM DISABLE FAILPOINT part_storage_pause_after_commit_transaction")
        except Exception:
            pass
        t.join(timeout=60)
    node.start_clickhouse()

    assert node.query("SELECT count() FROM t_restart").strip() == "0"
    _wait(
        lambda: node.query(
            "SYSTEM FLUSH LOGS cas_log; SELECT count() FROM system.cas_log "
            "WHERE event_type = 'RefDrop' AND ref_name LIKE 'tmp_insert_%'"
        ).strip()
        == "1",
        desc="temporary ref removed by clearOldTemporaryDirectories",
    )
    assert node.query("SELECT count() FROM system.parts WHERE table = 't_restart' AND name LIKE 'tmp_%'").strip() == "0"
    _assert_fsck_clean(node)
    node.query("DROP TABLE t_restart SYNC")


def test_unsent_insert_move_is_not_replayed_after_restart(start_cluster):
    node = cluster.instances["node1"]
    table = "t_unsent_move"
    failpoint = "cas_fail_before_ref_move_write"
    insert_settings = {"async_insert": 0}
    node.query(f"DROP TABLE IF EXISTS {table} SYNC")
    node.query(
        f"CREATE TABLE {table} (a UInt64) ENGINE = MergeTree ORDER BY a "
        "SETTINGS storage_policy = 'cas_shared', non_replicated_deduplication_window = 0"
    )
    try:
        node.query(f"SYSTEM ENABLE FAILPOINT {failpoint}")
        try:
            error = node.query_and_get_error(f"INSERT INTO {table} VALUES (1)", settings=insert_settings)
        finally:
            node.query(f"SYSTEM DISABLE FAILPOINT {failpoint}")
        assert "MEMORY_LIMIT_EXCEEDED" in error and failpoint in error and "tmp_insert_" in error, error

        # The next append used to replay the unsent rename. The running table does not know
        # that part, but a restart discovers it under its permanent name.
        read_rows = f"SELECT a FROM {table} ORDER BY a"
        assert node.query(read_rows) == ""
        node.query(f"INSERT INTO {table} VALUES (2)", settings=insert_settings)
        assert node.query(read_rows) == "2\n"
        node.restart_clickhouse()
        assert node.query(read_rows) == "2\n"
    finally:
        node.query(f"DROP TABLE IF EXISTS {table} SYNC")


def test_storage_commit_does_not_hold_parts_lock(start_cluster):
    node = cluster.instances["node1"]
    node.query("DROP TABLE IF EXISTS t_lock SYNC")
    node.query(
        "CREATE TABLE t_lock (a UInt64) ENGINE = MergeTree ORDER BY a "
        "SETTINGS storage_policy = 'cas_shared', min_bytes_for_wide_part = 0"
    )
    node.query("SYSTEM ENABLE FAILPOINT part_storage_pause_before_commit_transaction")

    def insert_a():
        node.query("INSERT INTO t_lock SELECT number FROM numbers(1000)")

    t = threading.Thread(target=insert_a, daemon=True)
    t.start()
    try:
        # Pauses only the first part commit (A); B is not held by the failpoint.
        node.query("SYSTEM WAIT FAILPOINT part_storage_pause_before_commit_transaction PAUSE", timeout=120)
        assert (
            node.query("SELECT count() FROM system.processes WHERE query LIKE 'INSERT INTO t_lock SELECT number FROM numbers(1000)%'").strip()
            == "1"
        ), "the parked commit must belong to INSERT A"
        # B needs DataPartsLock to commit. It runs in its own thread: `max_execution_time` cannot
        # interrupt a mutex wait, so a regression must fail the join instead of hanging the runner.
        b_errors = []

        def insert_b():
            try:
                node.query("INSERT INTO t_lock SELECT number FROM numbers(10)")
            except Exception as e:
                b_errors.append(e)

        tb = threading.Thread(target=insert_b, daemon=True)
        tb.start()
        tb.join(timeout=60)
        if tb.is_alive():
            # The finally block releases A first, so B can finish and the thread does not leak.
            pytest.fail("insert B blocked while A was parked")
        assert not b_errors, b_errors
        assert node.query("SELECT count() FROM t_lock").strip() == "10"
        assert (
            node.query(
                "SELECT count() FROM system.processes WHERE query LIKE 'INSERT INTO t_lock SELECT number FROM numbers(1000)%'"
            ).strip()
            == "1"
        ), "A must still be parked"
    finally:
        node.query("SYSTEM DISABLE FAILPOINT part_storage_pause_before_commit_transaction")
        t.join()
    assert node.query("SELECT count() FROM t_lock").strip() == "1010"
    node.query("DROP TABLE t_lock SYNC")
