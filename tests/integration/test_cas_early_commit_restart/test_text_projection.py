import json
import re

import pytest

from test_cas_early_commit_restart.cas_log import publications


def check_segments(paths, source):
    # Only the input written before ADD INDEX needs temporary segments.
    prefix = f"text_index_tmp/tmp_{source}_"
    assert all(path.startswith(prefix) for path in paths), paths
    assert f"{prefix}0_skp_idx_txt.idx" in paths


@pytest.mark.parametrize("algorithm", ["Horizontal", "Vertical"])
@pytest.mark.parametrize("mode", ["plain", "replicated", "plain_retry"])
def test_merge_projection_with_partial_text_index(node, algorithm, mode):
    table = f"text_projection_{mode}_{algorithm}"
    replicated = mode == "replicated"
    engine = f"ReplicatedMergeTree('/clickhouse/{table}', 'r1')" if replicated else "MergeTree"
    node.query(
        f"CREATE TABLE {table} (id UInt64, body String, PROJECTION p (SELECT id % 4, sum(id) GROUP BY id % 4)) "
        f"ENGINE = {engine} ORDER BY id SETTINGS storage_policy = 'cas_shared', "
        "min_bytes_for_full_part_storage = 0, min_rows_for_full_part_storage = 0, "
        "min_bytes_for_wide_part = 0, min_rows_for_wide_part = 0, "
        "max_bytes_to_merge_at_max_space_in_pool = 1, old_parts_lifetime = 3600, "
        f"enable_vertical_merge_algorithm = {int(algorithm == 'Vertical')}, "
        "vertical_merge_algorithm_min_columns_to_activate = 1, vertical_merge_algorithm_min_rows_to_activate = 1, "
        "vertical_merge_algorithm_min_bytes_to_activate = 0, index_granularity = 8, merge_max_block_size = 8, "
        "text_index_max_processed_tokens_before_flush = 1"
    )
    try:
        uuid = node.query(f"SELECT uuid FROM system.tables WHERE database = 'default' AND name = '{table}'").strip()
        parts = f"SELECT name FROM system.parts WHERE database = 'default' AND table = '{table}' AND active ORDER BY min_block_number"
        optimize = f"OPTIMIZE TABLE {table} FINAL SETTINGS optimize_throw_if_noop = 1, alter_sync = 2"
        for offset in (0, 1):
            if offset:
                node.query(
                    f"ALTER TABLE {table} ADD INDEX txt (body) TYPE text(tokenizer = 'splitByNonAlpha') "
                    "SETTINGS alter_sync = 2"
                )
            node.query(
                f"INSERT INTO {table} SELECT number * 2 + {offset}, "
                f"if(number = {21 + offset * 20}, 'needle', concat('word', toString(number))) FROM numbers(64) SETTINGS async_insert = 0"
            )
        sources = node.query(parts).splitlines()
        assert len(sources) == 2
        previous, inserts = publications(node, uuid)
        inputs = [previous[mid] for _, ref, _, mid in inserts if ref in sources]
        index = {"skp_idx_txt.idx", "skp_idx_txt.dct.idx", "skp_idx_txt.pst.idx"}
        assert len(inputs) == 2 and inputs[0].isdisjoint(index) and index <= inputs[1]
        assert all("p.proj/checksums.txt" in paths for paths in inputs)

        if mode == "plain_retry":
            # The first promote belongs to the temporary segments. Verify its
            # rollback before a second OPTIMIZE can reuse the temporary name.
            fault = "cas_fail_after_part_promote"
            node.query(f"SYSTEM ENABLE FAILPOINT {fault}")
            try:
                error = node.query_and_get_error(optimize, timeout=120)
            finally:
                node.query(f"SYSTEM DISABLE FAILPOINT {fault}")
            match = re.search(rf"{fault} manifest=(\d+:\d+:\d+) for [^\s]+/tmp_merge_(all_[\d_]+)", error)
            assert "FAULT_INJECTED" in error and match, error
            failed, target = match.groups()
            temp = f"tmp_merge_{target}"
            files, events = publications(node, uuid, previous)
            assert list(files) == [failed]
            check_segments(files[failed], sources[0])
            assert events == [("RefPublish", temp, "", failed), ("RefDrop", temp, "", failed)]
            assert node.query(parts).splitlines() == sources
            previous.update(files)

        node.query(optimize, timeout=120)
        [result] = node.query(parts).splitlines()
        if mode == "plain_retry":
            assert result == target
        node.query("SYSTEM FLUSH LOGS part_log")
        merge = json.loads(node.query(
            "SELECT part_name, merged_from, merge_algorithm, ProfileEvents['TextIndexTemporarySegmentsWritten'] AS segments, "
            "ProfileEvents['MergedProjections'] AS projections FROM system.part_log "
            f"WHERE table_uuid = '{uuid}' AND event_type = 'MergeParts' AND error = 0 FORMAT JSONEachRow"
        ))
        assert merge["part_name"] == result and merge["merged_from"] == sources
        assert merge["merge_algorithm"] == algorithm and int(merge["segments"]) > 0 and int(merge["projections"]) == 1

        files, events = publications(node, uuid, previous)
        assert len(files) == 2, (files, events)
        scratch = events[0][3]
        [final] = files.keys() - {scratch}
        temp = f"tmp_merge_{result}"
        expected = [("RefPublish", temp, "", scratch), ("RefDrop", temp, "", scratch)]
        if replicated:
            expected.append(("RefPublish", result, "", final))
        else:
            expected.extend([("RefPublish", temp, "", final), ("RefMove", result, temp, final)])
        assert events == expected
        check_segments(files[scratch], sources[0])
        assert index | {"id.bin", "body.bin", "checksums.txt", "p.proj/checksums.txt"} <= files[final]
        assert not any("text_index_tmp/" in path or ".tmp_proj" in path for path in files[final])

        assert node.query(
            f"SELECT id FROM {table} WHERE hasToken(body, 'needle') ORDER BY id SETTINGS force_data_skipping_indices = 'txt'"
        ) == "42\n83\n"
        assert node.query(f"SELECT count(), sum(id) FROM {table} SETTINGS optimize_use_projections = 0") == "128\t8128\n"
        buckets = f"SELECT id % 4 AS bucket, sum(id) FROM {table} GROUP BY bucket ORDER BY bucket"
        assert node.query(f"{buckets} SETTINGS force_optimize_projection_name = 'p'") == node.query(
            f"{buckets} SETTINGS optimize_use_projections = 0"
        )
        assert node.query(f"CHECK TABLE {table} SETTINGS check_query_single_value_result = 1") == "1\n"
    finally:
        node.query(f"DROP TABLE {table} SYNC")
