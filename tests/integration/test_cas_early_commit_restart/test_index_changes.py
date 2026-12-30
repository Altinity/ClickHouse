"""Check the CAS file bindings selected by index and projection changes."""

import json
import re
from contextlib import contextmanager

import pytest

from test_cas_early_commit_restart.cas_log import publications


@contextmanager
def cas_table(node, table, columns, *, engine="MergeTree", partition="", packed=0):
    node.query(
        f"CREATE TABLE {table} (id UInt64, {columns}) ENGINE = {engine} {partition} ORDER BY id "
        "SETTINGS storage_policy = 'cas_shared', old_parts_lifetime = 3600, "
        "min_bytes_for_full_part_storage = 0, min_rows_for_full_part_storage = 0, "
        "min_bytes_for_wide_part = 0, min_rows_for_wide_part = 0, "
        "max_bytes_to_merge_at_max_space_in_pool = 1, materialize_projections_on_merge = 1, "
        "index_granularity = 1024, compress_marks = 1, auto_statistics_types = '', "
        f"packed_skip_index_max_bytes = {packed}"
    )
    try:
        yield node.query(
            f"SELECT uuid FROM system.tables WHERE database = 'default' AND name = '{table}'"
        ).strip()
    finally:
        node.query(f"DROP TABLE {table} SYNC")


def active_parts(node, table, uuid):
    names = node.query(
        f"SELECT name FROM system.parts WHERE database = 'default' AND table = '{table}' "
        "AND active ORDER BY partition_id, min_block_number"
    ).splitlines()
    files, events = publications(node, uuid)
    result = []
    for name in names:
        [(op, manifest)] = [(op, mid) for op, ref, _, mid in events if ref == name]
        assert op in ("RefMove", "RefPublish")
        result.append((name, manifest, files[manifest]))
    return result


def index_paths(paths):
    return {path for path in paths if path.startswith("skp_idx")}


def check_table(node, table):
    assert node.query(f"CHECK TABLE {table} SETTINGS check_query_single_value_result = 1") == "1\n"


BLOOM = {"skp_idx_ix.idx", "skp_idx_ix.cmrk2"}
PACKED = {"skp_idx.packed"}


def test_clear_drop_and_readd_index(node):
    table = "index_changes"
    with cas_table(node, table, "x UInt64, y UInt64") as uuid:
        node.query(f"INSERT INTO {table} SELECT number, number + 1, 4096 - number FROM numbers(4096)")

        def alter(command, expected):
            node.query(f"ALTER TABLE {table} {command} SETTINGS mutations_sync = 2")
            [(_, manifest, paths)] = active_parts(node, table, uuid)
            assert index_paths(paths) == expected
            return manifest

        # Reuse the name with another expression and file format. A leftover
        # minmax stream or a stale lookup on x must not survive the change.
        minmax = {"skp_idx_ix.idx2", "skp_idx_ix.cmrk2"}
        alter("ADD INDEX ix x TYPE minmax GRANULARITY 1", set())
        original = alter("MATERIALIZE INDEX ix", minmax)
        alter("CLEAR INDEX ix", set())
        rebuilt = alter("MATERIALIZE INDEX ix", minmax)
        assert original != rebuilt
        assert node.query(f"SELECT id FROM {table} WHERE x = 43 SETTINGS force_data_skipping_indices = 'ix'") == "42\n"
        alter("DROP INDEX ix", set())
        alter("ADD INDEX ix y TYPE bloom_filter(0.01) GRANULARITY 1", set())
        current = alter("MATERIALIZE INDEX ix", BLOOM)
        assert current not in (original, rebuilt)
        assert node.query(f"SELECT id FROM {table} WHERE y = 43 SETTINGS force_data_skipping_indices = 'ix'") == "4053\n"
        check_table(node, table)


def manifest_entries(node, uuid, manifest):
    row = json.loads(node.query(
        "SELECT build_id, arrayZip(files.name, files.payload_bytes, files.blob_hash) AS entries "
        "FROM system.cas_log WHERE disk_name = 'disk_cas_shared' AND event_type = 'ManifestWrite' "
        f"AND position(namespace, '{uuid}') > 0 AND manifest_id = '{manifest}' "
        "AND status = 'Ok' AND NOT is_files_truncated FORMAT JSONEachRow"
    ))
    return row["build_id"], {name: (int(size), blob) for name, size, blob in row["entries"]}


@pytest.mark.parametrize("replicated", [False, True], ids=["plain", "replicated"])
def test_mutation_reuses_index_and_projection_blobs(node, replicated):
    table = "reuse_replicated" if replicated else "reuse_plain"
    engine = f"ReplicatedMergeTree('/clickhouse/{table}', 'r1')" if replicated else "MergeTree"
    columns = (
        "x UInt64, y UInt64, payload String, INDEX ix x TYPE bloom_filter(0.0001) GRANULARITY 1, "
        "PROJECTION p (SELECT id, y ORDER BY y)"
    )
    with cas_table(node, table, columns, engine=engine) as uuid:
        # Make even the .idx stream exceed the 1 MiB inline limit.
        node.query(
            f"INSERT INTO {table} SELECT number, number + 1, 655360 - number, toString(number) "
            "FROM numbers(655360) SETTINGS async_insert = 0, max_threads = 1, max_block_size = 655360"
        )
        [(_, original, paths)] = active_parts(node, table, uuid)
        assert index_paths(paths) == BLOOM and "p.proj/y.bin" in paths
        _, before = manifest_entries(node, uuid, original)
        node.query(
            f"ALTER TABLE {table} UPDATE payload = 'changed' WHERE id = 42 "
            "SETTINGS mutations_sync = 2, alter_update_mode = 'heavy'"
        )
        [(_, result, paths)] = active_parts(node, table, uuid)
        assert result != original
        build, after = manifest_entries(node, uuid, result)
        assert build and before["payload.bin"] != after["payload.bin"]
        assert index_paths(paths) == BLOOM
        unchanged = BLOOM | {name for name in before if name.startswith("p.proj/")}
        assert unchanged == BLOOM | {name for name in after if name.startswith("p.proj/")}
        assert all(before[path] == after[path] for path in unchanged)

        # Rebuilding identical bytes can also give the same hash. Only adoption
        # from a committed manifest records this reason in the new build.
        adopted = set(node.query(
            "SELECT blob_hash FROM system.cas_log WHERE disk_name = 'disk_cas_shared' "
            f"AND build_id = '{build}' AND event_type = 'BlobReuse' AND status = 'Ok' "
            "AND reason = 'BlobReferencedByManifest'"
        ).splitlines())
        for path in BLOOM | {"p.proj/y.bin"}:
            assert after[path][1] and after[path][1] in adopted, (path, after[path], adopted)
        # Check the read paths separately. Projection analysis would also
        # require `ix` on `p`, where only `id` and `y` are available.
        assert node.query(
            f"SELECT payload FROM {table} WHERE x = 43 "
            "SETTINGS optimize_use_projections = 0, force_data_skipping_indices = 'ix'"
        ) == "changed\n"
        assert node.query(
            f"SELECT id FROM {table} WHERE y = 655318 SETTINGS force_optimize_projection = 1, "
            "force_optimize_projection_name = 'p'"
        ) == "42\n"
        check_table(node, table)


@pytest.mark.parametrize("pack", [False, True], ids=["unpack", "pack"])
def test_skip_index_layout_after_failed_merge(node, pack):
    table = "pack_index" if pack else "unpack_index"
    old, new = (BLOOM, PACKED) if pack else (PACKED, BLOOM)
    columns = "x UInt64, INDEX ix x TYPE bloom_filter(0.01) GRANULARITY 1"
    with cas_table(node, table, columns, packed=0 if pack else 65536) as uuid:
        for start in (0, 4096):
            node.query(f"INSERT INTO {table} SELECT number, number + 1 FROM numbers({start}, 4096)")
        sources = active_parts(node, table, uuid)
        assert len(sources) == 2 and all(index_paths(paths) == old for _, _, paths in sources)
        node.query(f"ALTER TABLE {table} MODIFY SETTING packed_skip_index_max_bytes = {65536 if pack else 0}")
        before, events = publications(node, uuid)
        query = f"SELECT id FROM {table} WHERE x IN (43, 5001) ORDER BY id SETTINGS force_data_skipping_indices = 'ix'"
        optimize = f"OPTIMIZE TABLE {table} FINAL SETTINGS optimize_throw_if_noop = 1"
        fault = "cas_fail_after_part_promote"
        node.query(f"SYSTEM ENABLE FAILPOINT {fault}")
        try:
            error = node.query_and_get_error(optimize, timeout=120)
        finally:
            node.query(f"SYSTEM DISABLE FAILPOINT {fault}")
        match = re.search(rf"{fault} manifest=(\d+:\d+:\d+) for [^\s]*{uuid}[^\s]*/tmp_merge_(all_[\d_]+)", error)
        assert "FAULT_INJECTED" in error and match, error
        failed, target = match.groups()
        temp = f"tmp_merge_{target}"
        files, changes = publications(node, uuid)
        assert files.keys() - before.keys() == {failed}
        assert index_paths(files[failed]) == new
        assert changes == events + [("RefPublish", temp, "", failed), ("RefDrop", temp, "", failed)]
        assert active_parts(node, table, uuid) == sources
        assert node.query(query) == "42\n5000\n"
        check_table(node, table)

        node.query(optimize, timeout=120)
        [(result, committed, paths)] = active_parts(node, table, uuid)
        assert result == target and committed != failed
        assert paths == files[failed] and index_paths(paths) == new
        final, transitions = publications(node, uuid)
        assert final.keys() - files.keys() == {committed}
        assert transitions == changes + [("RefPublish", temp, "", committed), ("RefMove", target, temp, committed)]
        assert node.query(query) == "42\n5000\n"
        check_table(node, table)


P = "PROJECTION p (SELECT id % 4, sum(id) GROUP BY id % 4)"
Q = "PROJECTION q (SELECT id % 3, max(id) GROUP BY id % 3)"


def check_projections(paths, expected):
    assert {path.split(".proj/")[0] for path in paths if ".proj/" in path} == set(expected)
    assert all(f"{name}.proj/checksums.txt" in paths for name in expected)


def check_projection_query(node, table, name):
    key, aggregate = ("id % 4", "sum(id)") if name == "p" else ("id % 3", "max(id)")
    query = f"SELECT {key} AS bucket, {aggregate} FROM {table} GROUP BY bucket ORDER BY bucket"
    assert node.query(
        f"{query} SETTINGS force_optimize_projection = 1, force_optimize_projection_name = '{name}'"
    ) == node.query(f"{query} SETTINGS optimize_use_projections = 0")


def test_merge_requires_matching_projections(node):
    table = "projection_sets"
    with cas_table(node, table, P) as uuid:
        node.query(f"INSERT INTO {table} SELECT number FROM numbers(4096)")
        node.query(f"ALTER TABLE {table} ADD {Q}")
        node.query(f"INSERT INTO {table} SELECT number FROM numbers(4096, 4096)")
        first, second = active_parts(node, table, uuid)
        check_projections(first[2], {"p"})
        check_projections(second[2], {"p", "q"})
        before = publications(node, uuid)
        optimize = f"OPTIMIZE TABLE {table} FINAL SETTINGS optimize_throw_if_noop = 1"
        error = node.query_and_get_error(optimize)
        assert "CANNOT_ASSIGN_OPTIMIZE" in error and "different projection sets" in error, error
        assert active_parts(node, table, uuid) == [first, second]
        assert publications(node, uuid) == before

        node.query(f"ALTER TABLE {table} MATERIALIZE PROJECTION q SETTINGS mutations_sync = 2")
        node.query(optimize)
        [(_, _, paths)] = active_parts(node, table, uuid)
        check_projections(paths, {"p", "q"})
        check_projection_query(node, table, "p")
        check_projection_query(node, table, "q")
        check_table(node, table)


def test_clear_projection_in_partition_and_drop(node):
    table = "projection_clear"
    with cas_table(node, table, f"batch UInt8, {P}, {Q}", partition="PARTITION BY batch") as uuid:
        # A mutation can clone even an unaffected part under a new name to
        # advance its data version. Compare the projection files themselves.
        def projection_entries(part):
            _, entries = manifest_entries(node, uuid, part[1])
            return {path: entry for path, entry in entries.items() if ".proj/" in path}

        node.query(f"INSERT INTO {table} SELECT number, 1 + intDiv(number, 4096) FROM numbers(8192)")
        first, second = active_parts(node, table, uuid)
        check_projections(first[2], {"p", "q"})
        check_projections(second[2], {"p", "q"})
        preserved = projection_entries(second)
        node.query(f"ALTER TABLE {table} CLEAR PROJECTION p IN PARTITION 1 SETTINGS mutations_sync = 2")
        cleared, untouched = active_parts(node, table, uuid)
        assert projection_entries(untouched) == preserved
        check_projections(cleared[2], {"q"})
        check_projection_query(node, table, "q")

        node.query(f"ALTER TABLE {table} MATERIALIZE PROJECTION p IN PARTITION 1 SETTINGS mutations_sync = 2")
        rebuilt, untouched = active_parts(node, table, uuid)
        assert projection_entries(untouched) == preserved
        check_projections(rebuilt[2], {"p", "q"})
        check_projection_query(node, table, "p")

        node.query(f"ALTER TABLE {table} DROP PROJECTION p SETTINGS mutations_sync = 2")
        first, second = active_parts(node, table, uuid)
        check_projections(first[2], {"q"})
        check_projections(second[2], {"q"})
        check_projection_query(node, table, "q")
        check_table(node, table)
