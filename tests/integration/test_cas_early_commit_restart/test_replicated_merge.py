import json
import logging
import time

import pytest

from helpers.cluster import ClickHouseCluster
from helpers.network import PartitionManager
from helpers.test_tools import assert_eq_with_retry, wait_condition

cluster = ClickHouseCluster(__file__)
node = cluster.add_instance(
    "node1",
    main_configs=[
        "configs/storage_conf.xml",
        "configs/server_root_id_node1.xml",
        "configs/quiet_system_logs.xml",
    ],
    with_rustfs=True,
    with_zookeeper=True,
    with_remote_database_disk=False,
    stay_alive=True,
)

peer = cluster.add_instance(
    "node2",
    main_configs=["configs/storage_conf.xml", "configs/server_root_id_node2.xml"],
    with_rustfs=True,
    with_zookeeper=True,
    with_remote_database_disk=False,
)

KEEP_SOURCES = "old_parts_lifetime = 3600"
CLEANUP_INTERVAL = "cleanup_delay_period = 1, max_cleanup_delay_period = 1, cleanup_delay_period_random_add = 0"


AFTER_COMMIT = "part_storage_pause_after_commit_transaction"
REPLICA = "/clickhouse/merge_restart/replicas/r1"
PEER = "/clickhouse/merge_restart/replicas/r2"
TABLE = "database = 'default' AND table = 'merge_restart'"
READONLY = f"SELECT is_readonly FROM system.replicas WHERE {TABLE}"
QUEUE = f"FROM system.replication_queue WHERE {TABLE} AND type = 'MERGE_PARTS'"


@pytest.fixture(scope="module")
def keeper():
    try:
        cluster.start()
        zk = cluster.get_kazoo_client("zoo1")
        try:
            yield zk
        finally:
            zk.stop()
            zk.close()
    finally:
        cluster.shutdown()


@pytest.fixture
def cleanup_settings():
    return KEEP_SOURCES


def create_table(instance, replica, policy, cleanup=KEEP_SOURCES):
    # Suppress automatic merge selection. OPTIMIZE FINAL can still request
    # this merge. Only the cleanup case needs the source parts to expire.
    instance.query(
        "CREATE TABLE merge_restart (id UInt64) "
        f"ENGINE = ReplicatedMergeTree('/clickhouse/merge_restart', '{replica}') ORDER BY id "
        f"SETTINGS storage_policy = '{policy}', {cleanup}, "
        "min_bytes_for_full_part_storage = 0, min_rows_for_full_part_storage = 0, "
        "min_bytes_for_wide_part = 0, min_rows_for_wide_part = 0, "
        "max_bytes_to_merge_at_max_space_in_pool = 1, initialization_retry_period = 2"
    )


@pytest.fixture
def table_uuid(keeper, policy, cleanup_settings):
    create_table(node, "r1", policy, cleanup_settings)
    try:
        for values in ("(1), (2)", "(3), (4)"):
            node.query(f"INSERT INTO merge_restart SETTINGS async_insert = 0 VALUES {values}")
        yield node.query(
            "SELECT toString(uuid) FROM system.tables "
            "WHERE database = 'default' AND name = 'merge_restart'"
        ).strip()
    finally:
        # A failed donor assertion can leave r1 stopped between the kill and restart.
        if node.get_process_pid("clickhouse") is None:
            node.start_clickhouse(start_wait_sec=180)
        node.query("DROP TABLE merge_restart SYNC")


def read_parts(stage, keeper, instance=node, replica=REPLICA):
    rows = instance.query("SELECT id, _part FROM merge_restart ORDER BY id").splitlines()
    states = dict(
        line.split("\t")
        for line in instance.query(
            f"SELECT name, _state FROM system.parts WHERE {TABLE} ORDER BY name"
        ).splitlines()
    )
    detached = instance.query(f"SELECT name, reason FROM system.detached_parts WHERE {TABLE}")
    registered = sorted(keeper.get_children(f"{replica}/parts"))
    logging.info(
        "%s: rows=%s states=%s detached=%r Keeper=%s",
        stage,
        rows,
        states,
        detached,
        registered,
    )
    active = [name for name, state in states.items() if state == "Active"]
    assert sorted({row.split("\t")[1] for row in rows}) == active
    return [row.split("\t")[0] for row in rows], active, registered, detached


def check_rows(stage, keeper, instance=node, replica=REPLICA):
    ids, active, registered, detached = read_parts(stage, keeper, instance, replica)
    assert ids == ["1", "2", "3", "4"]
    return active, registered, detached


def merge_entry(queue_node, target):
    return f"{QUEUE} AND node_name = '{queue_node}' AND new_part_name = '{target}'"


def interrupt_merge(keeper, table_uuid, sources, policy):
    # A replicated merge commits its disk transaction under the final name
    # before registering that name in Keeper. Kill only inside this window.
    # Keep existing system-log merges from consuming a one-shot storage failpoint.
    # The server restart clears the per-table locks, including those on system tables.
    node.query("SYSTEM STOP MERGES")
    stopped = False
    try:
        node.query("SYSTEM START MERGES merge_restart")
        assert_eq_with_retry(node, "SELECT count() FROM system.merges WHERE database = 'system'", "0")
        node.query(f"SYSTEM ENABLE FAILPOINT {AFTER_COMMIT}")
        node.query(
            "OPTIMIZE TABLE merge_restart FINAL SETTINGS alter_sync = 0, optimize_throw_if_noop = 1"
        )
        node.query(f"SYSTEM WAIT FAILPOINT {AFTER_COMMIT} PAUSE", timeout=120)
        entry = json.loads(
            node.query(
                f"SELECT node_name, new_part_name, parts_to_merge {QUEUE} "
                "AND is_currently_executing FORMAT JSONEachRow"
            )
        )
        target = entry["new_part_name"]
        queue_node = entry["node_name"]
        assert sorted(entry["parts_to_merge"]) == sources
        # The pause is global. Match the durable publication to this table
        # and this merge while the table transaction is still open.
        # Request _state explicitly, otherwise system.parts hides PreActive parts.
        disk, state = (
            node.query(
                f"SELECT disk_name, _state FROM system.parts WHERE {TABLE} AND name = '{target}'"
            )
            .strip()
            .split("\t")
        )
        assert state == "PreActive"
        if policy == "cas_shared":
            assert disk == "disk_cas_shared"
            node.query("SYSTEM FLUSH LOGS cas_log")
            publication = node.query(
                "SELECT ref_log_id FROM system.cas_log WHERE disk_name = 'disk_cas_shared' "
                f"AND event_type = 'RefPublish' AND ref_name = '{target}' "
                f"AND position(namespace, '{table_uuid}') > 0"
            ).splitlines()
            assert len(publication) == 1 and publication[0]
            logging.info("Published %s at %s", target, publication[0])
        else:
            assert disk == "default"
            # The native disk moves the directory during rename, before the
            # (empty) disk commit. Check the final directory on the node.
            path = node.query(
                "SELECT data_paths[1] FROM system.tables "
                f"WHERE uuid = '{table_uuid}'"
            ).strip()
            assert node.path_exists(f"{path}/{target}/checksums.txt")
            assert not node.path_exists(f"{path}/tmp_merge_{target}")
        assert check_rows("before kill", keeper) == (sources, sources, "")
        logging.info("Stopping after %s commit of %s, queue=%s", disk, target, queue_node)
        stopped = node.stop_clickhouse(kill=True)
        assert stopped
    finally:
        if not stopped:
            node.query(f"SYSTEM DISABLE FAILPOINT {AFTER_COMMIT}")
            node.query("SYSTEM START MERGES")

    assert sorted(keeper.get_children(f"{REPLICA}/parts")) == sources
    assert keeper.exists(f"{REPLICA}/queue/{queue_node}")
    return target, queue_node


def read_queue(stage, keeper):
    entries = node.query(
        "SELECT node_name, type, new_part_name, is_currently_executing, num_tries, "
        f"splitByChar('\\n', last_exception)[1] FROM system.replication_queue WHERE {TABLE} "
        "ORDER BY node_name"
    ).splitlines()
    znodes = sorted(keeper.get_children(f"{REPLICA}/queue"))
    logging.info("%s: queue=%s Keeper queue=%s", stage, entries, znodes)
    return entries, znodes


def restart_offline(keeper, sources, target, queue_entry):
    # The independent Keeper client remains connected. Stop the queue
    # before reconnecting so the first retry cannot mask the attach decision.
    with PartitionManager() as pm:
        pm.drop_instance_zk_connections(node)
        node.start_clickhouse(start_wait_sec=180)
        assert node.query(READONLY) == "1\n"
        offline, registered, _ = check_rows("offline restart", keeper)
        assert registered == sources
        assert offline in (sources, [target])
        node.query("SYSTEM STOP REPLICATION QUEUES merge_restart")

    try:
        assert_eq_with_retry(node, READONLY, "0", retry_count=180)
        assert node.query(f"SELECT num_tries {queue_entry}") == "0\n"
        check_rows("reconnected before retry", keeper)
    finally:
        node.query("SYSTEM START REPLICATION QUEUES merge_restart")


def wait_for_keeper_removal(keeper, queue_node):
    # removeProcessedEntry erases the in-memory entry before removing the znode.
    wait_condition(
        lambda: keeper.exists(f"{REPLICA}/queue/{queue_node}"),
        lambda stat: stat is None,
        max_attempts=100,
        delay=0.1,
    )


def wait_for_retry(keeper, table_uuid, target, queue_node, queue_entry):
    # Allow retries. A failed fetch can leave all rows readable locally
    # even though the merge has never been registered in Keeper.
    pending = node.query_with_retry(
        f"SELECT num_tries, splitByChar('\\n', last_exception)[1], postpone_reason {queue_entry}",
        check_callback=lambda result: not result,
        retry_count=60,
    )
    final, keeper_parts, _ = check_rows("after retry", keeper)
    if not pending:
        wait_for_keeper_removal(keeper, queue_node)
    queued = keeper.exists(f"{REPLICA}/queue/{queue_node}") is not None
    node.query("SYSTEM FLUSH LOGS part_log")
    attempts = node.query(
        "SELECT event_type, error, errorCodeToName(error), count() FROM system.part_log "
        f"WHERE table_uuid = '{table_uuid}' AND part_name = '{target}' "
        "AND event_type IN ('MergeParts', 'DownloadPart') "
        "GROUP BY event_type, error ORDER BY event_type, error"
    )
    logging.info("Merge %s: queued=%s pending=%r attempts=%r", target, queued, pending, attempts)
    return pending, queued, final, keeper_parts


def retry_after_online_start(keeper, table_uuid, sources, target, queue_node, queue_entry):
    # The retry can finish before SQL is available. A global commit pause can
    # stop a system table instead. Match the completed merge to both inputs.
    node.start_clickhouse(start_wait_sec=180)
    assert_eq_with_retry(node, READONLY, "0", retry_count=180)
    # Read a single snapshot as soon as the replica is ready. The merge may already have finished.
    rows = node.query("SELECT id, _part FROM merge_restart ORDER BY id").splitlines()
    assert rows in (
        [f"{i}\t{sources[(i - 1) // 2]}" for i in range(1, 5)],
        [f"{i}\t{target}" for i in range(1, 5)],
    ), rows
    pending, queued, final, registered = wait_for_retry(keeper, table_uuid, target, queue_node, queue_entry)
    assert not pending and not queued, (pending, queued)
    assert final == [target] and target in registered

    def merged_from():
        node.query("SYSTEM FLUSH LOGS part_log")
        return node.query(
            "SELECT arrayJoin(merged_from) AS source FROM system.part_log "
            f"WHERE table_uuid = '{table_uuid}' AND part_name = '{target}' "
            "AND event_type = 'MergeParts' AND error = 0 AND rows = 4 ORDER BY source"
        ).splitlines()

    wait_condition(merged_from, lambda parts: parts == sources, max_attempts=60, delay=0.5)


@pytest.mark.parametrize("policy", ["cas_shared", "default"], ids=["cas", "local"])
def test_merge_retry_with_healthy_replica(keeper, table_uuid, policy):
    sources, registered, _ = check_rows("after inserts", keeper)
    assert len(sources) == 2 and registered == sources
    create_table(peer, "r2", policy)
    try:
        peer.query("SYSTEM SYNC REPLICA merge_restart", timeout=120)
        assert check_rows("donor before merge", keeper, peer, PEER) == (sources, sources, "")
        # Do not let the healthy replica finish first. It must have both
        # inputs at the crash and a registered result before r1 can retry.
        peer.query("SYSTEM STOP REPLICATION QUEUES merge_restart")
        try:
            target, queue_node = interrupt_merge(keeper, table_uuid, sources, policy)
        finally:
            peer.query("SYSTEM START REPLICATION QUEUES merge_restart")
        peer.query("SYSTEM SYNC REPLICA merge_restart", timeout=120)
        donor_active, donor_registered, _ = check_rows("donor ready", keeper, peer, PEER)
        assert donor_active == [target] and target in donor_registered
        assert keeper.exists(f"{PEER}/is_active")
        assert not keeper.exists(f"{REPLICA}/parts/{target}")

        queue_entry = merge_entry(queue_node, target)
        restart_offline(keeper, sources, target, queue_entry)
        pending, queued, final, keeper_parts = wait_for_retry(
            keeper, table_uuid, target, queue_node, queue_entry
        )
        # A matching header can make fetch select a local clone. This log
        # only shows selection, not successful completion of the clone.
        logging.info(
            "Selected local part to clone: %s",
            node.contains_in_log(
                f"{table_uuid}.*Found local part {target} with the same checksums and columns hash as {target}"
            ),
        )
        donor_active, donor_registered, _ = check_rows("donor after retry", keeper, peer, PEER)
        assert donor_active == [target] and target in donor_registered
        assert keeper.exists(f"{PEER}/is_active")
        assert not pending and not queued
        assert final == [target] and target in keeper_parts
    finally:
        peer.query("DROP TABLE merge_restart SYNC")


@pytest.mark.parametrize("policy", ["cas_shared", "default"], ids=["cas", "local"])
@pytest.mark.parametrize("keeper_available", [True, False], ids=["online", "offline"])
def test_replicated_merge_restart(keeper, table_uuid, policy, keeper_available):
    sources, registered, _ = check_rows("after inserts", keeper)
    assert len(sources) == 2 and registered == sources
    target, queue_node = interrupt_merge(keeper, table_uuid, sources, policy)
    queue_entry = merge_entry(queue_node, target)
    if keeper_available:
        retry_after_online_start(keeper, table_uuid, sources, target, queue_node, queue_entry)
        assert node.query(
            f"SELECT name, reason FROM system.detached_parts WHERE {TABLE}"
        ) == f"ignored_{target}\tignored\n"
    else:
        restart_offline(keeper, sources, target, queue_entry)
        # Leaving readonly does not guarantee that a pending merge has been reconciled.
        pending, queued, final, keeper_parts = wait_for_retry(
            keeper, table_uuid, target, queue_node, queue_entry
        )
        assert not pending and not queued, (pending, queued)
        assert final == [target] and target in keeper_parts


def check_clean_restart(keeper, queue_node, target):
    # A fixed server can register the result before cleanup. Still check the second startup.
    assert_eq_with_retry(node, f"SELECT node_name FROM system.replication_queue WHERE {TABLE}", "", retry_count=180)
    wait_for_keeper_removal(keeper, queue_node)
    node.restart_clickhouse()
    assert_eq_with_retry(node, READONLY, "0", retry_count=180)
    active, registered, _ = check_rows("restart after successful recovery", keeper)
    assert active == [target] and target in registered
    assert read_queue("restart after successful recovery", keeper) == ([], [])


def verify_source_cleanup(keeper, table_uuid, sources, policy):
    names = ", ".join(f"'{name}'" for name in sources)
    # Cleanup removes the in-memory entries before it emits RemovePart.
    # Filter by row count in case the lost parts are recreated under the same names.
    def removed_sources():
        node.query("SYSTEM FLUSH LOGS part_log")
        return node.query(
            "SELECT part_name FROM system.part_log "
            f"WHERE table_uuid = '{table_uuid}' AND event_type = 'RemovePart' AND error = 0 "
            f"AND rows = 2 AND part_name IN ({names}) ORDER BY part_name"
        ).splitlines()

    removed = wait_condition(removed_sources, lambda parts: parts == sources, max_attempts=60, delay=0.5)
    logging.info("Cleaned up source parts on %s: %s", policy, removed)
    assert not set(sources).intersection(keeper.get_children(f"{REPLICA}/parts"))
    if policy == "cas_shared":
        # Audit events can be delivered after the part leaves system.parts.
        def dropped_refs():
            node.query("SYSTEM FLUSH LOGS cas_log")
            return node.query(
                "SELECT ref_name, manifest_id, ref_log_id FROM system.cas_log "
                "WHERE disk_name = 'disk_cas_shared' AND event_type = 'RefDrop' AND status = 'Ok' "
                f"AND position(namespace, '{table_uuid}') > 0 AND ref_name IN ({names}) "
                "AND notEmpty(manifest_id) AND notEmpty(ref_log_id) ORDER BY ref_name"
            ).splitlines()

        drops = wait_condition(
            dropped_refs, lambda rows: [row.split("\t")[0] for row in rows] == sources,
            max_attempts=60, delay=0.5,
        )
        logging.info("Source RefDrop events: %s", drops)
    else:
        path = node.query(
            f"SELECT data_paths[1] FROM system.tables WHERE uuid = '{table_uuid}'"
        ).strip()
        assert path and all(not node.path_exists(f"{path}/{part}") for part in sources)
        logging.info("Source directories removed under %s: %s", path, sources)


def cleanup_snapshot(stage, keeper):
    # A missing part may be replaced by an empty part under the same name.
    rows = node.query("SELECT id, _part FROM merge_restart ORDER BY id").splitlines()
    parts = node.query(
        f"SELECT name, _state, rows FROM system.parts WHERE {TABLE} ORDER BY name"
    ).splitlines()
    detached = node.query(f"SELECT name, reason FROM system.detached_parts WHERE {TABLE}").splitlines()
    registered = sorted(keeper.get_children(f"{REPLICA}/parts"))
    replica = node.query(
        "SELECT is_readonly, queue_size, parts_to_check, lost_part_count "
        f"FROM system.replicas WHERE {TABLE} FORMAT JSONEachRow"
    ).strip()
    logging.info(
        "%s: rows=%s parts=%s detached=%s Keeper=%s replica=%s",
        stage, rows, parts, detached, registered, replica,
    )
    entries, znodes = read_queue(stage, keeper)
    return rows, entries, znodes


def wait_for_source_and_result_removal(keeper, table_uuid, policy, sources, target, queue_entry):
    # The five-minute part check can run before or after the source parts expire.
    # Observe both transitions, including Deleting parts, without issuing any cleanup.
    deadline = time.monotonic() + 660
    sources_removed = result_detached = False
    while time.monotonic() < deadline:
        parts = node.query(f"SELECT name, _state FROM system.parts WHERE {TABLE} AND rows > 0")
        nonempty = dict(line.split("\t") for line in parts.splitlines())
        if (
            not sources_removed
            and not set(sources).intersection(nonempty)
            and not set(sources).intersection(keeper.get_children(f"{REPLICA}/parts"))
        ):
            verify_source_cleanup(keeper, table_uuid, sources, policy)
            cleanup_snapshot("after source cleanup", keeper)
            sources_removed = True
        if not result_detached and target not in nonempty and node.query(
            f"SELECT count() FROM system.detached_parts WHERE {TABLE} "
            f"AND name = 'unexpected_{target}' AND reason = 'unexpected'"
        ) == "1\n":
            cleanup_snapshot("after result cleanup", keeper)
            result_detached = True
        if sources_removed and result_detached:
            return True
        if nonempty.get(target) == "Active" and not node.query(f"SELECT node_name {queue_entry}"):
            active, registered, _ = check_rows("merge completed", keeper)
            assert active == [target] and target in registered
            return False
        time.sleep(2)

    cleanup_snapshot("cleanup timed out", keeper)
    pytest.fail(f"Cleanup incomplete: {sources_removed=}, {result_detached=}")


# These diagnostics wait for the five-minute part check or for 480 s of source retention.
# Allow time for both server starts on slow builds without skipping these tests in CI.
@pytest.mark.timeout(1200)
@pytest.mark.parametrize("policy", ["cas_shared", "default"], ids=["cas", "local"])
def test_rows_survive_background_part_check(keeper, table_uuid, policy):
    sources, registered, _ = check_rows("after inserts", keeper)
    assert len(sources) == 2 and registered == sources
    target, queue_node = interrupt_merge(keeper, table_uuid, sources, policy)
    queue_entry = merge_entry(queue_node, target)
    restart_offline(keeper, sources, target, queue_entry)

    # An unregistered covering part can serve all rows until the checker
    # revisits it after five minutes. Wait for the actual transition or for
    # successful registration, without touching timestamps or Keeper state.
    deadline = time.monotonic() + 420
    while True:
        if not node.query(f"SELECT node_name {queue_entry}"):
            active, registered, _ = check_rows("merge completed", keeper)
            assert active == [target] and target in registered
            check_clean_restart(keeper, queue_node, target)
            return
        if node.query(
            f"SELECT count() FROM system.detached_parts WHERE {TABLE} "
            f"AND name = 'unexpected_{target}' AND reason = 'unexpected'"
        ) == "1\n" and node.query(
            f"SELECT count() FROM system.parts WHERE {TABLE} AND active AND name = '{target}'"
        ) == "0\n":
            break
        if time.monotonic() >= deadline:
            check_rows("background check timed out", keeper)
            pytest.fail(f"{target} was neither registered nor detached")
        time.sleep(2)

    # The retry can switch the active parts between queries. Capture the rows in one snapshot.
    ids = node.query("SELECT id FROM merge_restart ORDER BY id").splitlines()
    logging.info("Rows after background part check: %s", ids)
    if not ids:
        entries, znodes = read_queue("before second restart", keeper)
        assert entries and queue_node in znodes
        assert sorted(keeper.get_children(f"{REPLICA}/parts")) == sources
        assert node.query(READONLY) == "0\n"
        assert node.stop_clickhouse(stop_wait_sec=90)
        assert keeper.exists(f"{REPLICA}/queue/{queue_node}")
        retry_after_online_start(keeper, table_uuid, sources, target, queue_node, queue_entry)
        assert read_queue("after second restart and retry", keeper) == ([], [])
    else:
        check_clean_restart(keeper, queue_node, target)

    # Successful recovery must not hide the earlier disappearance of rows.
    assert ids == ["1", "2", "3", "4"]


@pytest.mark.timeout(1200)
@pytest.mark.parametrize(
    "cleanup_settings",
    ["old_parts_lifetime = 1, " + CLEANUP_INTERVAL, "old_parts_lifetime = 480, " + CLEANUP_INTERVAL],
    ids=["fast", "480s"],
)
@pytest.mark.parametrize("policy", ["cas_shared", "default"], ids=["cas", "local"])
def test_restart_after_source_cleanup(keeper, table_uuid, policy):
    sources, registered, _ = check_rows("after inserts", keeper)
    assert len(sources) == 2 and registered == sources
    target, queue_node = interrupt_merge(keeper, table_uuid, sources, policy)
    queue_entry = merge_entry(queue_node, target)
    restart_offline(keeper, sources, target, queue_entry)
    if not wait_for_source_and_result_removal(keeper, table_uuid, policy, sources, target, queue_entry):
        check_clean_restart(keeper, queue_node, target)
        return

    before, _, _ = cleanup_snapshot("before restart without sources", keeper)
    assert node.stop_clickhouse(stop_wait_sec=90)
    # No writer is active now. Capture which registrations and losses predate
    # the second startup even if the queue retries before SQL is available.
    loss_path = "/clickhouse/merge_restart/lost_part_count"
    lost = keeper.get(loss_path)[0] if keeper.exists(loss_path) else b""
    logging.info(
        "While stopped: Keeper parts=%s queue=%s lost_part_count=%d",
        sorted(keeper.get_children(f"{REPLICA}/parts")),
        sorted(keeper.get_children(f"{REPLICA}/queue")),
        int(lost or b"0"),
    )
    node.start_clickhouse(start_wait_sec=180)
    assert_eq_with_retry(node, READONLY, "0", retry_count=180)
    cleanup_snapshot("restarted without sources", keeper)
    node.query_with_retry(
        f"SELECT node_name FROM system.replication_queue WHERE {TABLE}",
        check_callback=lambda result: not result,
        retry_count=120,
    )
    if not node.query(f"SELECT node_name {queue_entry}"):
        wait_for_keeper_removal(keeper, queue_node)
    node.query("SYSTEM FLUSH LOGS part_log")
    events = node.query(
        "SELECT event_type, part_name, rows, merged_from, error, count(), "
        "min(event_time_microseconds), max(event_time_microseconds) FROM system.part_log "
        f"WHERE table_uuid = '{table_uuid}' AND event_type IN ('MergeParts', 'NewPart', 'DownloadPart', 'RemovePart') "
        "GROUP BY event_type, part_name, rows, merged_from, error ORDER BY min(event_time_microseconds)"
    ).splitlines()
    logging.info("Part events after restart: %s", events)
    rows, entries, znodes = cleanup_snapshot("after retries without sources", keeper)
    assert not entries and not znodes
    # Queue completion alone also accepts a successful merge of empty replacements.
    assert [row.split("\t")[0] for row in rows] == ["1", "2", "3", "4"]
    assert [row.split("\t")[0] for row in before] == ["1", "2", "3", "4"]
