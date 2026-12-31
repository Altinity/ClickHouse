"""Restart a replicated mutation with the disk commit durable but no Keeper commit."""

import json

import pytest

from helpers.cluster import ClickHouseCluster
from helpers.test_tools import assert_eq_with_retry, wait_condition
from test_cas_early_commit_restart.cas_log import publications


BEFORE_RENAME = "rmt_mutate_task_pause_before_rename_part"
AFTER_RENAME = "rmt_mutate_task_pause_after_temporary_part_released"
REPLICA = "/clickhouse/mutation_restart/replicas/r1"
TABLE = "database = 'default' AND table = 'mutation_restart'"
ROWS = "SELECT id, v, _part FROM mutation_restart ORDER BY id SETTINGS apply_mutations_on_fly = 0"


@pytest.fixture(scope="module")
def replica():
    cluster = ClickHouseCluster(__file__)
    node = cluster.add_instance(
        "node1",
        main_configs=["configs/storage_conf.xml", "configs/server_root_id_node1.xml"],
        with_rustfs=True,
        with_zookeeper=True,
        with_remote_database_disk=False,
        stay_alive=True,
    )
    try:
        cluster.start()
        keeper = cluster.get_kazoo_client("zoo1")
        try:
            yield node, keeper
        finally:
            keeper.stop()
            keeper.close()
    finally:
        cluster.shutdown()


@pytest.mark.parametrize("pause", [BEFORE_RENAME, AFTER_RENAME], ids=["before_rename", "after_rename"])
def test_replicated_mutation_restart(replica, pause):
    node, keeper = replica
    node.query(
        "CREATE TABLE mutation_restart (id UInt64, v UInt64) "
        "ENGINE = ReplicatedMergeTree('/clickhouse/mutation_restart', 'r1') ORDER BY id "
        "SETTINGS storage_policy = 'cas_shared', old_parts_lifetime = 3600, "
        "min_bytes_for_full_part_storage = 0, min_rows_for_full_part_storage = 0, "
        "min_bytes_for_wide_part = 0, min_rows_for_wide_part = 0, initialization_retry_period = 2"
    )
    try:
        uuid = node.query(
            "SELECT uuid FROM system.tables WHERE database = 'default' AND name = 'mutation_restart'"
        ).strip()
        node.query("INSERT INTO mutation_restart SETTINGS async_insert = 0 VALUES (1, 10), (2, 20)")
        (source,) = node.query(f"SELECT name FROM system.parts WHERE {TABLE} AND active").splitlines()
        before, _ = publications(node, uuid)
        node.query(f"SYSTEM ENABLE FAILPOINT {pause}")
        stopped = False
        try:
            # A second application of the update would produce 12 instead of 11.
            node.query(
                "ALTER TABLE mutation_restart UPDATE v = v + 1 WHERE id = 1 "
                "SETTINGS mutations_sync = 0, alter_update_mode = 'heavy'"
            )
            node.query(f"SYSTEM WAIT FAILPOINT {pause} PAUSE", timeout=120)
            entry = json.loads(node.query(
                f"SELECT node_name, new_part_name, parts_to_merge FROM system.replication_queue WHERE {TABLE} "
                "AND type = 'MUTATE_PART' AND is_currently_executing FORMAT JSONEachRow"
            ))
            assert entry["parts_to_merge"] == [source]
            target = entry["new_part_name"]
            temp = f"tmp_mut_{target}"
            assert node.query(
                f"SELECT _state FROM system.parts WHERE {TABLE} AND name = '{target}'"
            ) == "PreActive\n"
            assert node.query(ROWS) == f"1\t10\t{source}\n2\t20\t{source}\n"

            # Both pauses see a PreActive part. Only the second has moved its ref.
            files, changes = publications(node, uuid, previous=before)
            (interrupted,) = files
            expected = [("RefPublish", temp, "", interrupted)]
            if pause == AFTER_RENAME:
                expected.append(("RefMove", target, temp, interrupted))
            assert changes == expected
            stopped = node.stop_clickhouse(kill=True)
            assert stopped
            assert keeper.get_children(f"{REPLICA}/parts") == [source]
            assert keeper.exists(f"{REPLICA}/queue/{entry['node_name']}")
        finally:
            if stopped:
                node.start_clickhouse(start_wait_sec=180)
            else:
                node.query(f"SYSTEM DISABLE FAILPOINT {pause}")

        assert_eq_with_retry(node, f"SELECT is_readonly FROM system.replicas WHERE {TABLE}", "0", retry_count=180)
        assert_eq_with_retry(node, f"SELECT is_done FROM system.mutations WHERE {TABLE}", "1", retry_count=180)
        assert_eq_with_retry(node, f"SELECT node_name FROM system.replication_queue WHERE {TABLE}", "")
        wait_condition(lambda: keeper.get_children(f"{REPLICA}/queue"), lambda entries: not entries, max_attempts=100)
        assert keeper.exists(f"{REPLICA}/parts/{target}")
        assert node.query(f"SELECT name FROM system.parts WHERE {TABLE} AND active") == f"{target}\n"
        assert node.query(ROWS) == f"1\t11\t{target}\n2\t20\t{target}\n"

        # The retry reuses the part name. Identify the abandoned attempt by its manifest.
        _, changes = publications(node, uuid, previous=before)
        if pause == BEFORE_RENAME:
            assert ("RefDrop", temp, "", interrupted) in changes
        else:
            assert node.query(
                f"SELECT name FROM system.detached_parts WHERE {TABLE} AND reason = 'ignored'"
            ) == f"ignored_{target}\n"
        assert any(
            event == "RefMove" and ref == target and old == temp and manifest != interrupted
            for event, ref, old, manifest in changes
        ), changes
    finally:
        node.query("DROP TABLE mutation_restart SYNC")
