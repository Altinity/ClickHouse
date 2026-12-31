import json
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


def test_crash_after_merge_commit_before_rename(start_cluster):
    node = cluster.instances["node1"]
    name = "merge_before_rename"
    optimize = f"OPTIMIZE TABLE {name} FINAL SETTINGS optimize_throw_if_noop = 1"
    pause = "part_storage_pause_after_commit_transaction"
    node.query(
        f"CREATE TABLE {name} (id UInt64) ENGINE = MergeTree ORDER BY id "
        "SETTINGS storage_policy = 'cas_shared', merge_selector_algorithm = 'Manual', "
        "min_bytes_for_full_part_storage = 0, min_bytes_for_wide_part = 0, "
        "temporary_directories_lifetime = 1, merge_tree_clear_old_temporary_directories_interval_seconds = 1"
    )
    try:
        table = f"database = 'default' AND table = '{name}'"
        uuid = node.query(f"SELECT uuid FROM system.tables WHERE database = 'default' AND name = '{name}'").strip()
        events = f"FROM system.cas_log WHERE disk_name = '{DISK}' AND position(namespace, '{uuid}') > 0"
        rows = f"SELECT id, _part FROM {name} ORDER BY id"
        parts = f"SELECT name FROM system.parts WHERE {table} AND active ORDER BY name"
        for values in ("(1), (2)", "(3), (4)"):
            node.query(f"INSERT INTO {name} SETTINGS async_insert = 0 VALUES {values}")
        sources = node.query(parts).splitlines()
        assert len(sources) == 2
        original = node.query(rows)
        a, b = sources
        assert original == f"1\t{a}\n2\t{a}\n3\t{b}\n4\t{b}\n"

        node.query(f"SYSTEM ENABLE FAILPOINT {pause}")
        stopped = False
        request = None
        try:
            request = node.get_query_request(optimize, timeout=180)
            node.query(f"SYSTEM WAIT FAILPOINT {pause} PAUSE", timeout=120)
            # The pause is global. Match the running merge and its temporary
            # publication before killing the server, while both inputs still serve reads.
            merge = json.loads(
                node.query(
                    f"SELECT source_part_names, result_part_name FROM system.merges WHERE {table} FORMAT JSONEachRow",
                    timeout=30,
                )
            )
            assert sorted(merge["source_part_names"]) == sources
            target = merge["result_part_name"]
            temp = f"tmp_merge_{target}"
            node.query("SYSTEM FLUSH LOGS cas_log", timeout=30)
            published = node.query(
                f"SELECT manifest_id {events} AND event_type = 'RefPublish' AND ref_name = '{temp}'", timeout=30
            ).splitlines()
            assert len(published) == 1 and published[0]
            assert node.query(
                f"SELECT count() {events} AND event_type = 'RefMove' AND ref_name = '{target}'", timeout=30
            ) == "0\n"
            assert node.query(rows, timeout=30) == original
            assert request.process.poll() is None
            stopped = node.stop_clickhouse(kill=True)
            assert stopped
        finally:
            if stopped:
                try:
                    request.get_error()
                finally:
                    node.start_clickhouse(start_wait_sec=180)
            else:
                node.query(f"SYSTEM DISABLE FAILPOINT {pause}")
                if request is not None:
                    request.get_answer_and_error()

        assert node.query(parts).splitlines() == sources
        assert node.query(rows) == original
        # Wait for cleanup before retrying: a retry may reclaim the same
        # deterministic directory and mask a leaked temporary publication.
        _wait(
            lambda: node.query(
                f"SYSTEM FLUSH LOGS cas_log; SELECT manifest_id {events} "
                f"AND event_type = 'RefDrop' AND ref_name = '{temp}'"
            ).splitlines() == published,
            desc=f"cleanup of {temp} ({published})",
        )
        node.query(optimize)
        assert node.query(parts).splitlines() == [target]
        assert node.query(rows) == "".join(f"{i}\t{target}\n" for i in range(1, 5))
        moved = node.query(
            f"SYSTEM FLUSH LOGS cas_log; SELECT manifest_id {events} "
            f"AND event_type = 'RefMove' AND old_ref_name = '{temp}' AND ref_name = '{target}'"
        ).splitlines()
        assert len(moved) == 1 and moved[0] and moved != published
    finally:
        node.query(f"DROP TABLE {name} SYNC")
