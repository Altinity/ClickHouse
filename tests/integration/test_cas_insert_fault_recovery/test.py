import time

import pytest

from helpers.cluster import ClickHouseCluster

cluster = ClickHouseCluster(__file__)

# Two replicas of one ReplicatedMergeTree on a SHARED content-addressed pool.
STORAGE_POLICY = "cas_shared"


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


@pytest.mark.parametrize("lose_reply", [False, True], ids=["acknowledged", "lost_reply"])
def test_crash_after_keeper_multi_before_local_commit(zk, lose_reply):
    # Only node1 owns this table. A fetch from a donor must not mask a
    # missing local part when we restart after Keeper accepted the insert.
    node = cluster.instances["node1"]
    root = "/clickhouse/tables/cas_insert_after_multi_" + ("lost" if lose_reply else "ack")
    lost_reply = "replicated_merge_tree_commit_zk_fail_after_op"
    parts = f"{root}/replicas/node1/parts"
    hashes = f"{root}/deduplication_hashes"
    pause = "rmt_pause_before_commit_local_part"
    insert = "INSERT INTO after_multi VALUES (1), (2)"
    settings = {"async_insert": 0, "insert_deduplicate": 1, "insert_deduplication_token": "original"}
    rows = "SELECT id, _part FROM after_multi ORDER BY id"

    def registration():
        # The same Keeper multi must have created both znodes. Comparing
        # czxid across restarts also detects deletion followed by recreation.
        (part,) = zk.get_children(parts)
        (key,) = zk.get_children(hashes)
        value, stat = zk.get(f"{hashes}/{key}")
        assert value.decode() == part
        assert zk.exists(f"{parts}/{part}").czxid == stat.czxid
        return part, key, stat.czxid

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
                node.query(f"SYSTEM ENABLE FAILPOINT {lost_reply}")
            request = node.get_query_request(insert, settings=settings, timeout=180)
            node.query(f"SYSTEM WAIT FAILPOINT {pause} PAUSE", timeout=120)
            original = registration()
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
            assert registration() == original
        finally:
            if stopped:
                try:
                    request.get_error()
                finally:
                    node.start_clickhouse(start_wait_sec=180)
            else:
                node.query(f"SYSTEM DISABLE FAILPOINT {pause}")
                if lose_reply:
                    node.query(f"SYSTEM DISABLE FAILPOINT {lost_reply}")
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
        assert registration() == original
        node.query(insert, settings=settings)
        node.query("SYSTEM SYNC REPLICA after_multi", timeout=120)
        assert node.query(rows) == expected
        assert registration() == original

        # The same bytes with a new token must still be accepted.
        node.query(insert, settings={**settings, "insert_deduplication_token": "fresh"})
        assert node.query("SELECT id FROM after_multi ORDER BY id") == "1\n1\n2\n2\n"
    finally:
        node.query("DROP TABLE IF EXISTS after_multi SYNC")
