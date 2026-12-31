import time

import pytest

from helpers.cluster import ClickHouseCluster
from helpers.test_tools import wait_condition

cluster = ClickHouseCluster(__file__)

# Two replicas of one ReplicatedMergeTree on a SHARED content-addressed pool.
STORAGE_POLICY = "cas_shared"
LOST_REPLY = "replicated_merge_tree_commit_zk_fail_after_op"


@pytest.fixture(scope="module", autouse=True)
def start_cluster():
    cluster.add_instance(
        "node1",
        main_configs=["configs/storage_conf.xml", "configs/server_root_id_node1.xml"],
        macros={"replica": "node1"},
        with_rustfs=True,
        with_zookeeper=True,
        stay_alive=True,
    )
    cluster.add_instance(
        "node2",
        main_configs=["configs/storage_conf.xml", "configs/server_root_id_node2.xml"],
        macros={"replica": "node2"},
        with_rustfs=True,
        with_zookeeper=True,
        stay_alive=True,
    )

    try:
        cluster.start()
        yield cluster
    finally:
        cluster.shutdown()


def _wait_until(predicate, timeout=180, interval=2, desc=""):
    # Condition-based wait (systematic-debugging): the ordinary lost-part recovery is asynchronous
    # (part-check retry/backoff), so gating on a fixed-timeout `SYSTEM SYNC REPLICA` is inherently flaky —
    # that call blocks on the very recovery we are waiting for. Poll the actual OUTCOME instead, with a
    # generous cap. Transient errors while node1 is mid-restart are swallowed and retried.
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        try:
            last = predicate()
        except Exception as e:  # node briefly unavailable during restart, etc.
            last = e
        if last is True:
            return
        time.sleep(interval)
    raise AssertionError("timed out after {}s waiting for: {} (last={!r})".format(timeout, desc, last))


@pytest.fixture
def zk(start_cluster):
    client = cluster.get_kazoo_client("zoo1")
    try:
        yield client
    finally:
        client.stop()
        client.close()


@pytest.mark.parametrize("failpoint", [
    "disk_object_storage_fail_commit_metadata_transaction",
    "part_storage_fail_commit_transaction",
])
def test_disk_failure_before_keeper_multi_leaves_no_registration(zk, failpoint):
    # The disk can fail an autocommit operation as well. The second failpoint
    # targets the part's own disk transaction immediately before commit.
    node1 = cluster.instances["node1"]
    node2 = cluster.instances["node2"]

    node1.query("DROP TABLE IF EXISTS t SYNC")
    node2.query("DROP TABLE IF EXISTS t SYNC")

    create = (
        "CREATE TABLE t (a UInt64) ENGINE = ReplicatedMergeTree('/clickhouse/tables/t', '{{replica}}') "
        "ORDER BY a SETTINGS storage_policy = '{policy}'"
    ).format(policy=STORAGE_POLICY)
    node1.query(create)
    node2.query(create)

    def logical_errors(node):
        # Include the log rotated by the restart, but exclude previous cases.
        return len(node.grep_in_log("LOGICAL_ERROR").splitlines())

    errors_before = {node.name: logical_errors(node) for node in (node1, node2)}

    def assert_unregistered():
        for replica in ("node1", "node2"):
            assert zk.get_children(f"/clickhouse/tables/t/replicas/{replica}/parts") == []
        assert zk.get_children("/clickhouse/tables/t/deduplication_hashes") == []

    insert = "INSERT INTO t SETTINGS async_insert = 0, insert_deduplicate = 1 VALUES (1)"
    node1.query(f"SYSTEM ENABLE FAILPOINT {failpoint}")
    try:
        error = node1.query_and_get_error(insert, timeout=120)
    finally:
        node1.query(f"SYSTEM DISABLE FAILPOINT {failpoint}")
    assert "FAULT_INJECTED" in error and failpoint in error, error
    assert_unregistered()
    node1.restart_clickhouse()

    # The process-wide ReplicatedDataLoss event resets on restart. The
    # table's lost_part_count persists in Keeper across server processes.
    def clean(node):
        return (
            node.query(
                "SELECT is_readonly, queue_size, lost_part_count FROM system.replicas "
                "WHERE database = 'default' AND table = 't'"
            ) == "0\t0\t0\n"
            and node.query("SELECT a FROM t") == ""
        )

    _wait_until(lambda: clean(node1) and clean(node2), timeout=120, desc="both replicas ready and empty")
    assert_unregistered()

    # The identical retry must install a part instead of deduplicating a failed insert.
    node1.query(insert)

    def retry_landed_everywhere():
        return (
            node1.query("SELECT a FROM t") == "1\n"
            and node2.query("SELECT a FROM t") == "1\n"
        )

    _wait_until(
        retry_landed_everywhere,
        timeout=120,
        desc="the retried identical INSERT lands and replicates (no phantom-block_id dedup)",
    )

    # Server is healthy (no wedge): a fresh, different INSERT also succeeds end to end.
    node1.query("INSERT INTO t VALUES (2)")

    def replicated_two_rows():
        return (
            node1.query("SELECT a FROM t ORDER BY a") == "1\n2\n"
            and node2.query("SELECT a FROM t ORDER BY a") == "1\n2\n"
        )

    _wait_until(replicated_two_rows, timeout=120, desc="fresh INSERT replicates to both replicas")
    for node in (node1, node2):
        assert logical_errors(node) == errors_before[node.name], node.name

    node1.query("DROP TABLE IF EXISTS t SYNC")
    node2.query("DROP TABLE IF EXISTS t SYNC")


@pytest.mark.parametrize("outcome", ["crash", "rejected", "lost_rejection"])
def test_unregistered_insert_after_rename(zk, outcome):
    node = cluster.instances["node1"]
    root = f"/clickhouse/tables/cas_before_multi_{outcome}"
    parts = f"{root}/replicas/node1/parts"
    hashes = f"{root}/deduplication_hashes"
    delay = "rmt_delay_commit_part"
    insert = (
        "INSERT INTO before_multi SETTINGS async_insert = 0, deduplicate_insert = 'enable', "
        "insert_deduplication_token = 'original', insert_keeper_max_retries = 0 VALUES (1)"
    )
    rows = "SELECT id FROM before_multi ORDER BY id"
    table = "database = 'default' AND table = 'before_multi'"
    try:
        node.query(
            f"CREATE TABLE before_multi (id UInt64) ENGINE = ReplicatedMergeTree('{root}', 'node1') "
            f"PARTITION BY id % 2 ORDER BY id SETTINGS storage_policy = '{STORAGE_POLICY}', "
            "replicated_deduplication_window = 100, cleanup_delay_period = 1, "
            "max_cleanup_delay_period = 1, cleanup_delay_period_random_add = 0"
        )
        # Keep the unexpected row below the startup sanity threshold. The
        # control partition cannot merge with the insert we are interrupting.
        node.query("INSERT INTO before_multi SETTINGS async_insert = 0, deduplicate_insert = 'enable' VALUES (0), (2)")
        baseline = _registration(zk, root)
        uuid = node.query("SELECT uuid FROM system.tables WHERE database = 'default' AND name = 'before_multi'").strip()
        events = (
            "FROM system.cas_log WHERE disk_name = 'disk_cas_shared' AND status = 'Ok' "
            f"AND position(namespace, '{uuid}') > 0"
        )

        def assert_unregistered():
            zk.sync(root)
            assert _registration(zk, root) == baseline

        def moved_part():
            # The delay is finite. Only a successful move by this query
            # together with the still PreActive part identifies the window.
            return node.query(
                "SYSTEM FLUSH LOGS cas_log; "
                f"SELECT ref_name, old_ref_name, manifest_id {events} AND query_id = '{uuid}' "
                "AND event_type = 'RefMove' AND startsWith(old_ref_name, 'tmp_insert_') "
                f"AND ref_name IN (SELECT name FROM system.parts WHERE {table} AND _state = 'PreActive')",
                timeout=30,
            ).splitlines()

        stopped = False
        request = None
        node.query(f"SYSTEM ENABLE FAILPOINT {delay}")
        try:
            if outcome == "lost_rejection":
                node.query(f"SYSTEM ENABLE FAILPOINT {LOST_REPLY}")
            request = node.get_query_request(insert, query_id=uuid, timeout=120)
            (move,) = wait_condition(moved_part, bool, max_attempts=100)
            part, temp, manifest = move.split("\t")
            assert manifest and request.process.poll() is None
            assert_unregistered()
            if outcome == "crash":
                stopped = node.stop_clickhouse(kill=True)
                assert stopped
                assert_unregistered()
            else:
                # Removing the block lock makes the unlock in the real
                # Keeper multi fail with ZNONODE, aborting the whole multi.
                locks = f"{root}/block_numbers/1"
                (lock,) = zk.get_children(locks)
                number = int(lock.removeprefix("block-"))
                assert part == f"1_{number}_{number}_0"
                zk.delete(f"{locks}/{lock}")
        finally:
            if stopped:
                try:
                    request.get_error()
                finally:
                    node.start_clickhouse(start_wait_sec=180)
            else:
                try:
                    if request is not None:
                        _, error = request.get_answer_and_error()
                finally:
                    node.query(f"SYSTEM DISABLE FAILPOINT {delay}")
                    if outcome == "lost_rejection":
                        node.query(f"SYSTEM DISABLE FAILPOINT {LOST_REPLY}")

        assert request.process.returncode != 0
        if outcome == "rejected":
            assert "QUERY_WAS_CANCELLED" in error and f"{locks}/{lock}" in error, error
        elif outcome == "lost_rejection":
            assert "KEEPER_EXCEPTION" in error and "Operation timeout" in error, error
            # After checking Keeper, rollback must restore this precise
            # manifest to its original temporary name before cleanup.
            assert node.query(
                f"SYSTEM FLUSH LOGS cas_log; SELECT manifest_id {events} "
                f"AND event_type = 'RefMove' AND old_ref_name = '{part}' AND ref_name = '{temp}'"
            ) == f"{manifest}\n"

        if outcome != "crash":
            dropped = temp if outcome == "lost_rejection" else part
            _wait_until(
                lambda: node.query(
                    f"SYSTEM FLUSH LOGS cas_log; SELECT count() {events} "
                    f"AND event_type = 'RefDrop' AND ref_name = '{dropped}'"
                ) == "1\n",
                desc=f"rollback cleanup of {dropped}",
            )
        _wait_until(
            lambda: node.query(f"SELECT is_readonly, queue_size, lost_part_count FROM system.replicas WHERE {table}")
            == "0\t0\t0\n",
            desc="replica ready without lost parts",
        )
        assert node.query(rows) == "0\n2\n"
        assert_unregistered()
        node.query(insert)
        node.query(insert)
        assert node.query(rows) == "0\n1\n2\n"
        control, control_key, _ = baseline
        keys = set(zk.get_children(hashes))
        assert control_key in keys
        (key,) = keys - {control_key}
        value, stat = zk.get(f"{hashes}/{key}")
        retry = value.decode()
        assert zk.exists(f"{parts}/{retry}").czxid == stat.czxid
        assert retry != part and node.query("SELECT _part FROM before_multi WHERE id = 1") == f"{retry}\n"
        assert set(zk.get_children(parts)) == {control, retry}
    finally:
        node.query("DROP TABLE IF EXISTS before_multi SYNC")


def _registration(zk, root):
    # The same Keeper multi must have created both znodes. Comparing
    # czxid across restarts also detects deletion followed by recreation.
    parts = f"{root}/replicas/node1/parts"
    hashes = f"{root}/deduplication_hashes"
    (part,) = zk.get_children(parts)
    (key,) = zk.get_children(hashes)
    value, stat = zk.get(f"{hashes}/{key}")
    assert value.decode() == part
    assert zk.exists(f"{parts}/{part}").czxid == stat.czxid
    return part, key, stat.czxid


def test_applied_keeper_multi_with_failed_recheck(zk):
    node = cluster.instances["node1"]
    root = "/clickhouse/tables/cas_failed_recheck"
    fail_recheck = "replicated_merge_tree_commit_zk_fail_when_recovering_from_hw_fault"
    insert = (
        "INSERT INTO failed_recheck SETTINGS async_insert = 0, deduplicate_insert = 'enable', "
        "insert_deduplication_token = 'original', insert_keeper_max_retries = 0 VALUES (1), (2)"
    )
    rows = "SELECT id, _part FROM failed_recheck ORDER BY id"
    try:
        node.query(
            f"CREATE TABLE failed_recheck (id UInt64) ENGINE = ReplicatedMergeTree('{root}', 'node1') "
            f"ORDER BY id SETTINGS storage_policy = '{STORAGE_POLICY}', replicated_deduplication_window = 100"
        )
        node.query(f"SYSTEM ENABLE FAILPOINT {LOST_REPLY}")
        try:
            node.query(f"SYSTEM ENABLE FAILPOINT {fail_recheck}")
            error = node.query_and_get_error(insert, timeout=120)
        finally:
            node.query(f"SYSTEM DISABLE FAILPOINT {fail_recheck}")
            node.query(f"SYSTEM DISABLE FAILPOINT {LOST_REPLY}")
        original = _registration(zk, root)
        part = original[0]
        assert "UNKNOWN_STATUS_OF_INSERT" in error and f"Unknown status of part {part}" in error, error
        assert "Initial Keeper error: Operation timeout" in error and "Fault injection before operation" in error, error
        expected = f"1\t{part}\n2\t{part}\n"
        assert node.query(rows) == expected
        node.restart_clickhouse()
        _wait_until(
            lambda: node.query(
                "SELECT is_readonly, lost_part_count FROM system.replicas "
                "WHERE database = 'default' AND table = 'failed_recheck'"
            ) == "0\t0\n",
            desc="replica ready after an ambiguous insert",
        )
        assert node.query(rows) == expected
        assert _registration(zk, root) == original
        node.query(insert)
        node.query("SYSTEM SYNC REPLICA failed_recheck", timeout=120)
        assert node.query(rows) == expected
        assert _registration(zk, root) == original
    finally:
        node.query("DROP TABLE IF EXISTS failed_recheck SYNC")


@pytest.mark.parametrize("lose_reply", [False, True], ids=["acknowledged", "lost_reply"])
def test_crash_after_keeper_multi_before_local_commit(zk, lose_reply):
    # Only node1 owns this table. A fetch from a donor must not mask a
    # missing local part when we restart after Keeper accepted the insert.
    node = cluster.instances["node1"]
    root = "/clickhouse/tables/cas_insert_after_multi_" + ("lost" if lose_reply else "ack")
    pause = "rmt_pause_before_commit_local_part"
    insert = "INSERT INTO after_multi VALUES (1), (2)"
    settings = {"async_insert": 0, "insert_deduplicate": 1, "insert_deduplication_token": "original"}
    rows = "SELECT id, _part FROM after_multi ORDER BY id"

    try:
        node.query(
            f"CREATE TABLE after_multi (id UInt64) ENGINE = ReplicatedMergeTree('{root}', 'node1') "
            f"ORDER BY id SETTINGS storage_policy = '{STORAGE_POLICY}', replicated_deduplication_window = 100"
        )
        node.query(f"SYSTEM ENABLE FAILPOINT {pause}")
        stopped = False
        request = None
        try:
            if lose_reply:
                node.query(f"SYSTEM ENABLE FAILPOINT {LOST_REPLY}")
            request = node.get_query_request(insert, settings=settings, timeout=180)
            node.query(f"SYSTEM WAIT FAILPOINT {pause} PAUSE", timeout=120)
            original = _registration(zk, root)
            part = original[0]
            if lose_reply:
                # The pause is shared by the normal commit and the recovery path.
                # Require evidence that the insert had to resolve a lost acknowledgement.
                node.wait_for_log_line(f"Insert of part {part} recovered from keeper successfully", timeout=15)
            assert node.query(
                "SELECT name, disk_name, _state FROM system.parts "
                "WHERE database = 'default' AND table = 'after_multi'",
                timeout=30,
            ) == f"{part}\tdisk_cas_shared\tPreActive\n"
            assert node.query(rows, timeout=30) == ""
            assert request.process.poll() is None
            stopped = node.stop_clickhouse(kill=True)
            assert stopped
            assert _registration(zk, root) == original
        finally:
            if stopped:
                try:
                    request.get_error()
                finally:
                    node.start_clickhouse(start_wait_sec=180)
            else:
                node.query(f"SYSTEM DISABLE FAILPOINT {pause}")
                if lose_reply:
                    node.query(f"SYSTEM DISABLE FAILPOINT {LOST_REPLY}")
                if request is not None:
                    request.get_answer_and_error()

        _wait_until(
            lambda: node.query(
                "SELECT is_readonly FROM system.replicas WHERE database = 'default' AND table = 'after_multi'"
            ) == "0\n",
            desc="restarted replica accepted by Keeper",
        )
        expected = f"1\t{part}\n2\t{part}\n"
        assert node.query(rows) == expected
        assert _registration(zk, root) == original
        node.query(insert, settings=settings)
        node.query("SYSTEM SYNC REPLICA after_multi", timeout=120)
        assert node.query(rows) == expected
        assert _registration(zk, root) == original

        # The same bytes with a new token must still be accepted.
        node.query(insert, settings={**settings, "insert_deduplication_token": "fresh"})
        assert node.query("SELECT id FROM after_multi ORDER BY id") == "1\n1\n2\n2\n"
    finally:
        node.query("DROP TABLE IF EXISTS after_multi SYNC")
