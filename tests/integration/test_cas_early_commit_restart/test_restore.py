import uuid

from test_cas_early_commit_restart.cas_log import publications


DISK = "disk_cas_shared"


def active_parts(node, table):
    rows = node.query(
        "SELECT disk_name, name FROM system.parts "
        f"WHERE database = 'default' AND table = '{table}' AND active ORDER BY partition_id, name"
    ).splitlines()
    parts = []
    for row in rows:
        disk, name = row.split("\t")
        assert disk == DISK, row
        parts.append(name)
    return parts


def ref_changes(node, table):
    table_uuid = node.query(
        f"SELECT uuid FROM system.tables WHERE database = 'default' AND name = '{table}'"
    ).strip()
    assert table_uuid
    _, events = publications(node, table_uuid)
    return events


def test_restore_replica_after_metadata_loss(node):
    table = "cas_restore_replica"
    path = f"/clickhouse/{table}"
    replica_parts = f"{path}/replicas/r1/parts"
    condition = f"database = 'default' AND table = '{table}'"
    detached = f"SELECT name, reason, disk FROM system.detached_parts WHERE {condition} ORDER BY name"
    readonly = f"SELECT is_readonly FROM system.replicas WHERE {condition}"
    rows = f"SELECT p, id FROM {table} ORDER BY p, id"
    pause = "rmt_restore_replica_pause_before_metadata_version_raise"
    node.query(
        f"CREATE TABLE {table} (p UInt32, id UInt32) ENGINE = ReplicatedMergeTree('{path}', 'r1') "
        "PARTITION BY p ORDER BY id SETTINGS storage_policy = 'cas_shared', "
        "old_parts_lifetime = 3600, max_bytes_to_merge_at_max_space_in_pool = 1"
    )
    keeper = node.cluster.get_kazoo_client("zoo1")
    try:
        node.query(f"INSERT INTO {table} SETTINGS async_insert = 0 VALUES (1, 10)")
        node.query(f"INSERT INTO {table} SETTINGS async_insert = 0 VALUES (1, 11), (2, 20)")
        node.query(f"OPTIMIZE TABLE {table} PARTITION 1 FINAL SETTINGS alter_sync = 2, optimize_throw_if_noop = 1")
        original = active_parts(node, table)
        outdated = node.query(
            f"SELECT name FROM system.parts WHERE {condition} AND _state = 'Outdated' ORDER BY name"
        ).splitlines()
        assert len(original) == len(outdated) == 2
        assert set(original) <= set(keeper.get_children(replica_parts))

        # Stop writers to this subtree before removing it. Only the CAS disk
        # still has the parts when the replica comes back read-only.
        node.query(f"DETACH TABLE {table} SYNC")
        try:
            keeper.delete(path, recursive=True)
            assert keeper.exists(path) is None
        finally:
            node.query(f"ATTACH TABLE {table}")
        assert node.query(readonly) == "1\n"
        assert node.query(rows) == "1\t10\n1\t11\n2\t20\n"

        ignored = [f"ignored_{name}\tignored\t{DISK}" for name in outdated]
        node.query(f"SYSTEM ENABLE FAILPOINT {pause}")
        request = None
        try:
            request = node.get_query_request(f"SYSTEM RESTORE REPLICA {table}", timeout=180)
            node.query(f"SYSTEM WAIT FAILPOINT {pause} PAUSE", timeout=90)
            # Keeper has a new replica, but no part has been attached yet.
            assert keeper.get_children(replica_parts) == []
            assert active_parts(node, table) == []
            assert node.query(detached).splitlines() == [f"{name}\t\t{DISK}" for name in original] + ignored
        finally:
            node.query(f"SYSTEM DISABLE FAILPOINT {pause}")
            if request is not None:
                request.get_answer()

        assert node.query(readonly) == "0\n"
        restored = active_parts(node, table)
        assert len(restored) == 2
        assert sorted(keeper.get_children(replica_parts)) == restored
        assert node.query(detached).splitlines() == ignored
        # Keeper allocates fresh block numbers. Match each old name to
        # its destination through the actual move out of detached/.
        attached = sorted(
            (old, new)
            for event, new, old, _ in ref_changes(node, table)
            if event == "RefMove" and old.startswith("detached/attaching_")
        )
        assert attached == [(f"detached/attaching_{old}", new) for old, new in zip(original, restored)]
        assert node.query(rows) == "1\t10\n1\t11\n2\t20\n"
        node.query(f"INSERT INTO {table} SETTINGS async_insert = 0 VALUES (3, 30)")
        assert node.query(rows) == "1\t10\n1\t11\n2\t20\n3\t30\n"
    finally:
        keeper.stop()
        keeper.close()
        node.query(f"DROP TABLE {table} SYNC")


def test_restore_selected_partitions_into_nonempty_table(node):
    source, target = "cas_partition_source", "cas_partition_target"
    destination = f"S3('http://rustfs1:11121/test/backups/{uuid.uuid4().hex}', 'clickhouse', 'clickhouse')"
    node.query(
        f"CREATE TABLE {source} (p UInt32, id UInt32) ENGINE = MergeTree PARTITION BY p "
        "ORDER BY id SETTINGS storage_policy = 'cas_shared'"
    )
    try:
        node.query(f"INSERT INTO {source} SETTINGS async_insert = 0 VALUES (1, 10), (2, 20), (3, 30), (4, 40)")
        assert len(active_parts(node, source)) == 4
        node.query(f"BACKUP TABLE {source} TO {destination}")
        node.query(f"CREATE TABLE {target} AS {source}")
        node.query(f"INSERT INTO {target} SETTINGS async_insert = 0 VALUES (1, 99)")
        (existing,) = active_parts(node, target)
        before = ref_changes(node, target)
        assert before and before[-1][1] == existing

        node.query(
            f"RESTORE TABLE {source} AS {target} PARTITIONS '2', '3' FROM {destination} "
            "SETTINGS allow_non_empty_tables = 1"
        )
        assert node.query(f"SELECT p, id FROM {target} ORDER BY p, id") == "1\t99\n2\t20\n3\t30\n"
        original, second, third = active_parts(node, target)
        assert original == existing
        assert node.query(f"CHECK TABLE {target} SETTINGS check_query_single_value_result = 1") == "1\n"

        # The temporary ref can be repointed when RESTORE writes
        # invalidated_system_columns.txt. Its last manifest must move to the
        # final name. Even temporary refs for unselected partitions are a bug.
        changes = ref_changes(node, target)
        assert changes[: len(before)] == before
        changes = changes[len(before) :]
        temporary = {}
        moved = []
        for event, name, old, manifest in changes:
            if event in ("RefPublish", "RefRepoint"):
                assert name.startswith(("tmp_restore_2_", "tmp_restore_3_")), changes
                temporary[name] = manifest
            else:
                assert event == "RefMove" and name in (second, third), changes
                assert old.startswith(f"tmp_restore_{name.split('_')[0]}_"), changes
                assert temporary.pop(old) == manifest, changes
                moved.append(name)
        assert not temporary and sorted(moved) == [second, third], changes
    finally:
        node.query(f"DROP TABLE IF EXISTS {target} SYNC")
        node.query(f"DROP TABLE {source} SYNC")
