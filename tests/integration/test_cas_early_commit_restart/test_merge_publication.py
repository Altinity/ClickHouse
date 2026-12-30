"""Merge and mutation failures must preserve the inputs until a replacement is published."""

import pytest

from helpers.cluster import ClickHouseCluster
from helpers.test_tools import wait_condition
from test_cas_early_commit_restart.test import DISK, _assert_fsck_clean


FAILPOINT = "cas_fail_after_part_promote"


@pytest.fixture(scope="module")
def node():
    cluster = ClickHouseCluster(__file__)
    instance = cluster.add_instance(
        "node1",
        main_configs=[
            "configs/storage_conf.xml",
            "configs/server_root_id_node1.xml",
            "configs/quiet_system_logs.xml",
        ],
        with_rustfs=True,
        with_remote_database_disk=False,
        stay_alive=True,
    )
    try:
        cluster.start()
        yield instance
    finally:
        cluster.shutdown()


def _read_rows(node, name):
    return node.query(
        f"SELECT id, expires, payload = repeat(toString(id), 1024) FROM {name} ORDER BY id"
    ).splitlines()


def _part(node, name):
    (part,) = node.query(
        "SELECT disk_name, name, default_compression_codec, data_compressed_bytes, data_uncompressed_bytes "
        f"FROM system.parts WHERE database = 'default' AND table = '{name}' AND active"
    ).splitlines()
    disk, *details = part.split("\t")
    assert disk == DISK, part
    return details


def _ref_changes(node, uuid, condition):
    # Within one namespace the fixed-width ref log IDs order the commits, even
    # if audit events from the merge and cleanup workers arrive out of order.
    rows = node.query(
        "SYSTEM FLUSH LOGS cas_log; "
        "SELECT ref_log_id, event_type, ref_name, manifest_id FROM system.cas_log "
        f"WHERE disk_name = '{DISK}' AND position(namespace, '{uuid}') > 0 AND status = 'Ok' "
        "AND event_type IN ('RefPublish', 'RefMove', 'RefDrop') "
        f"AND ({condition}) ORDER BY ref_log_id"
    ).splitlines()
    changes = [row.split("\t") for row in rows]
    assert all(txn and manifest for txn, _, _, manifest in changes), changes
    return changes


def _fail_publication(node, name, uuid, prefix):
    # A merge that fails in `finish` has no terminal `MergeParts` row.
    # Match the exception to this table and the temporary ref instead.
    node.query(f"SYSTEM ENABLE FAILPOINT {FAILPOINT}")
    try:
        node.query(f"SYSTEM START MERGES {name}")
        node.wait_for_log_line(f"{FAILPOINT} manifest=[0-9:]+ for .*{uuid}.*/{prefix}", timeout=90)
        node.query(f"SYSTEM STOP MERGES {name}")
        wait_condition(
            lambda: node.query(
                f"SELECT count() FROM system.merges WHERE database = 'default' AND table = '{name}'"
            ),
            lambda count: count == "0\n",
            max_attempts=120,
            delay=0.5,
        )
    finally:
        node.query(f"SYSTEM DISABLE FAILPOINT {FAILPOINT}")

    # The scheduler can make multiple attempts before STOP. Each must
    # retire exactly the manifest it published under the temporary name.
    changes = _ref_changes(node, uuid, f"startsWith(ref_name, '{prefix}')")
    published = [(ref, manifest) for _, event, ref, manifest in changes if event == "RefPublish"]
    dropped = [(ref, manifest) for _, event, ref, manifest in changes if event == "RefDrop"]
    assert published and published == dropped, changes
    temp, manifest = published[0]
    assert node.contains_in_log(f"{FAILPOINT} manifest={manifest} for .*{uuid}.*/{temp}")
    return temp[len(prefix) :]


@pytest.mark.parametrize(
    "case,reason",
    [
        ("delete", "TTLDeleteMerge"),
        ("drop", "TTLDropMerge"),
        ("materialize", "NotAMerge"),
        ("recompress", "TTLRecompressMerge"),
    ],
    ids=["delete", "drop", "materialize", "recompress"],
)
def test_ttl_publication_after_rollback(node, case, reason):
    name = f"cas_ttl_{case}"
    action = "RECOMPRESS CODEC(NONE)" if case == "recompress" else "DELETE"
    node.query(
        f"CREATE TABLE {name} (id UInt64, expires DateTime('UTC'), payload String) "
        f"ENGINE = MergeTree ORDER BY id TTL expires {action} "
        "SETTINGS storage_policy = 'cas_shared', default_compression_codec = 'ZSTD(3)', "
        "min_bytes_for_full_part_storage = 0, min_rows_for_full_part_storage = 0, "
        "min_bytes_for_wide_part = 0, min_rows_for_wide_part = 0, "
        "merge_with_ttl_timeout = 0, merge_with_recompression_ttl_timeout = 0, "
        "old_parts_lifetime = 0, cleanup_delay_period = 1, max_cleanup_delay_period = 1, "
        "cleanup_delay_period_random_add = 0, remove_empty_parts = 0"
    )
    try:
        node.query(f"SYSTEM STOP MERGES {name}")
        uuid = node.query(
            f"SELECT uuid FROM system.tables WHERE database = 'default' AND name = '{name}'"
        ).strip()
        mixed = case in ("delete", "materialize")
        years = [2000, 2100, 2000, 2100] if mixed else [2000] * 4
        values = ", ".join(
            f"({i}, '{year}-01-01 00:00:00', repeat('{i}', 1024))" for i, year in enumerate(years, 1)
        )
        node.query(f"INSERT INTO {name} SETTINGS async_insert = 0 VALUES {values}")
        original = [f"{i}\t{year}-01-01 00:00:00\t1" for i, year in enumerate(years, 1)]
        assert _read_rows(node, name) == original
        source, codec, compressed, raw = _part(node, name)
        assert codec == "ZSTD(3)" and int(compressed) < int(raw) / 10

        if case == "materialize":
            # Keep the background TTL selector out of the mutation's way.
            node.query(f"SYSTEM STOP TTL MERGES {name}")
            node.query(f"ALTER TABLE {name} MATERIALIZE TTL SETTINGS mutations_sync = 0")

        prefix = "tmp_mut_" if case == "materialize" else "tmp_merge_"
        target = _fail_publication(node, name, uuid, prefix)
        assert target != source
        assert _part(node, name) == [source, codec, compressed, raw]
        assert _read_rows(node, name) == original
        refs = f"ref_name IN ('{source}', '{target}')"
        (insert,) = _ref_changes(node, uuid, refs)
        assert insert[1:3] == ["RefMove", source], insert

        node.query(f"SYSTEM START MERGES {name}")
        changes = wait_condition(
            lambda: _ref_changes(node, uuid, refs),
            lambda rows: any(row[1:3] == ["RefDrop", source] for row in rows),
            max_attempts=120,
            delay=0.5,
        )
        assert [row[1:3] for row in changes] == [
            ["RefMove", source],
            ["RefMove", target],
            ["RefDrop", source],
        ], changes
        assert changes[0] == insert and changes[2][3] == insert[3], changes
        assert changes[1][0] < changes[2][0], changes

        event = "MutatePart" if case == "materialize" else "MergeParts"
        result = node.query(
            "SYSTEM FLUSH LOGS part_log; "
            "SELECT merge_reason, read_rows, read_bytes FROM system.part_log "
            f"WHERE table_uuid = '{uuid}' AND event_type = '{event}' AND error = 0 "
            f"AND merged_from = ['{source}'] AND part_name = '{target}'"
        ).splitlines()
        (operation,) = result
        kind, read_rows, read_bytes = operation.split("\t")
        assert kind == reason, result
        if case == "drop":
            assert (read_rows, read_bytes) == ("0", "0"), result
        elif case == "delete":
            # A partially expired part must go through the read pipeline.
            assert int(read_rows) > 0 and int(read_bytes) > 0, result

        expected = original if case == "recompress" else [
            row for row, year in zip(original, years) if year == 2100
        ]

        def check_replacement():
            part, codec, compressed, raw = _part(node, name)
            assert part == target and _read_rows(node, name) == expected
            if case == "recompress":
                # The recorded codec and the physical column sizes must agree.
                assert codec == "NONE" and int(compressed) >= int(raw) > 0

        check_replacement()
        node.restart_clickhouse()
        check_replacement()
        _assert_fsck_clean(node)
    finally:
        node.query(f"DROP TABLE {name} SYNC")


def test_patch_part_survives_failed_merge_publication(node):
    name = "cas_patch_merge"
    node.query(
        f"CREATE TABLE {name} (id UInt64, v UInt64) ENGINE = MergeTree ORDER BY id "
        "SETTINGS storage_policy = 'cas_shared', merge_selector_algorithm = 'Manual', "
        "enable_block_number_column = 1, enable_block_offset_column = 1, apply_patches_on_merge = 1, "
        "min_bytes_for_full_part_storage = 0, min_rows_for_full_part_storage = 0, "
        "min_bytes_for_wide_part = 0, min_rows_for_wide_part = 0, "
        "old_parts_lifetime = 0, cleanup_delay_period = 1, max_cleanup_delay_period = 1, "
        "cleanup_delay_period_random_add = 0, remove_unused_patch_parts = 1"
    )
    try:
        # Keep the patch on disk even after the successful merge so a read can prove it no longer needs it.
        node.query(f"SYSTEM STOP CLEANUP {name}")
        uuid = node.query(
            f"SELECT uuid FROM system.tables WHERE database = 'default' AND name = '{name}'"
        ).strip()
        parts = f"FROM system.parts WHERE database = 'default' AND table = '{name}'"

        def active_parts():
            rows = node.query(f"SELECT name, disk_name {parts} AND active ORDER BY name").splitlines()
            assert all(row.endswith(f"\t{DISK}") for row in rows), rows
            return {row.split("\t")[0] for row in rows}

        for values in ("(1, 10), (2, 20)", "(3, 30), (4, 40)"):
            node.query(f"INSERT INTO {name} SETTINGS async_insert = 0 VALUES {values}")
        sources = active_parts()
        assert len(sources) == 2
        node.query(f"UPDATE {name} SET v = v + 100 WHERE id = 2", settings={"enable_lightweight_update": 1})
        (patch,) = active_parts() - sources
        assert patch.startswith("patch-")
        inputs = sources | {patch}
        original = "1\t10\n2\t20\n3\t30\n4\t40\n"
        updated = "1\t10\n2\t120\n3\t30\n4\t40\n"

        def check_reads(phase, materialized):
            select = f"SELECT id, v FROM {name} ORDER BY id SETTINGS apply_patch_parts = "
            assert node.query(select + "0") == (updated if materialized else original)
            query_id = f"{uuid}-patch-{phase}"
            assert node.query(select + "1", query_id=query_id, settings={"log_queries": 1, "log_profile_events": 1}) == updated
            # A patch stores the replacement value. Applying it again would return the same rows.
            applied = node.query(
                "SYSTEM FLUSH LOGS query_log; "
                "SELECT ProfileEvents['PatchesAppliedInAllReadTasks'] FROM system.query_log "
                f"WHERE query_id = '{query_id}' AND type = 'QueryFinish'"
            )
            assert (int(applied) > 0) == (not materialized), (phase, applied)

        assert active_parts() == inputs
        check_reads("before", materialized=False)
        (installed,) = _ref_changes(node, uuid, f"ref_name = '{patch}'")
        assert installed[1] == "RefMove", installed
        optimize = f"OPTIMIZE TABLE {name} PARTITION ID 'all' FINAL SETTINGS optimize_throw_if_noop = 1"
        node.query(f"SYSTEM ENABLE FAILPOINT {FAILPOINT}")
        try:
            error = node.query_and_get_error(optimize, timeout=120)
        finally:
            node.query(f"SYSTEM DISABLE FAILPOINT {FAILPOINT}")

        published, dropped = _ref_changes(node, uuid, "startsWith(ref_name, 'tmp_merge_')")
        _, event, temporary, manifest = published
        assert event == "RefPublish" and dropped[1:] == ["RefDrop", temporary, manifest], (published, dropped)
        assert "FAULT_INJECTED" in error and f"{FAILPOINT} manifest={manifest} for " in error, error
        assert uuid in error and f"/{temporary}" in error, error
        target = temporary.removeprefix("tmp_merge_")
        refs = f"ref_name IN ('{patch}', '{target}')"
        assert _ref_changes(node, uuid, refs) == [installed]
        assert active_parts() == inputs
        check_reads("rollback", materialized=False)

        node.query(optimize, timeout=120)
        assert active_parts() == {target, patch}
        check_reads("merged", materialized=True)
        initial, moved = _ref_changes(node, uuid, refs)
        assert initial == installed and moved[1:3] == ["RefMove", target] and moved[3] != manifest, moved

        node.query(f"SYSTEM START CLEANUP {name}")
        changes = wait_condition(
            lambda: _ref_changes(node, uuid, refs),
            lambda rows: any(row[1:3] == ["RefDrop", patch] for row in rows),
            max_attempts=120,
            delay=0.5,
        )
        assert changes[:2] == [installed, moved] and len(changes) == 3, changes
        assert changes[2][1:] == ["RefDrop", patch, installed[3]], changes
        assert active_parts() == {target}
        node.restart_clickhouse()
        assert active_parts() == {target}
        assert node.query(f"SELECT count() {parts} AND name = '{patch}'") == "0\n"
        check_reads("restart", materialized=True)
        _assert_fsck_clean(node)
    finally:
        node.query(f"DROP TABLE {name} SYNC")
