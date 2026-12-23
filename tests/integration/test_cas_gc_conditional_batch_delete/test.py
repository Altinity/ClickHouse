import json
import logging
import os
import re
import subprocess
import time
from urllib.parse import unquote, urlsplit

import pytest

from helpers.cluster import ClickHouseCluster
from helpers.cas_paced_body import control_call

cluster = ClickHouseCluster(__file__)

# Blob deletes start at `cas_gc_blob_delete_initial_chunk_keys`, 8 by default. With one GC worker no trial
# round runs, so a wave of more blobs than that sends a multi-key request.
NUM_INSERTS = 12
MAX_GC_ROUNDS = 12
BLOB_REQUEST_START_KEYS = 8


@pytest.fixture(scope="module", autouse=True)
def start_cluster():
    cluster.add_instance(
        "node",
        main_configs=["configs/storage_conf.xml"],
        with_rustfs=True,
        stay_alive=True,
    )
    cluster.base_cmd.extend(["--file", os.path.join(os.path.dirname(__file__), "docker_compose_proxy.yml")])
    try:
        cluster.start()
        binding = subprocess.check_output(cluster.base_cmd + ["port", "s3proxy", "8474"], text=True).strip()
        cluster.proxy_url = f"http://{binding}"
        yield cluster
    finally:
        cluster.shutdown()


def list_keys(pool_prefix, prefix):
    return {
        o.object_name
        for o in cluster.rustfs_client.list_objects(
            cluster.rustfs_bucket, f"{pool_prefix}/{prefix}/", recursive=True
        )
    }


def latest_gc_round(node, disk_name):
    node.query("SYSTEM FLUSH LOGS")
    return int(
        node.query(
            f"SELECT max(gc_round_number) FROM system.cas_gc_log WHERE disk_name = '{disk_name}'"
        ).strip()
    )


def gc_pending_delete_rows(node, disk_name, after_round):
    node.query("SYSTEM FLUSH LOGS")
    rows = node.query(
        "SELECT f.gc_round_number AS round_no, p.phase_metrics AS metrics, "
        "f.blobs_deleted AS deleted, f.blob_deletes_answered AS answered, "
        "i.intents_deleted AS intents_deleted, "
        "p.ProfileEvents['DiskS3DeleteObjects'] AS s3_requests "
        "FROM system.cas_gc_log AS p INNER JOIN "
        "(SELECT gc_round_attempt_id, gc_round_number, blobs_deleted, blob_deletes_answered FROM system.cas_gc_log "
        f"WHERE disk_name = '{disk_name}' AND event_type = 'RoundFinish' AND status = 'Ok' "
        f"AND gc_round_number > {after_round}) AS f USING gc_round_attempt_id "
        "LEFT JOIN (SELECT gc_round_attempt_id, count() AS intents_deleted FROM system.cas_log "
        "WHERE event_type = 'BlobIntentDelete' AND status = 'Ok' GROUP BY gc_round_attempt_id) AS i "
        "USING gc_round_attempt_id "
        f"WHERE p.disk_name = '{disk_name}' AND p.event_type = 'PhaseFinish' "
        "AND p.phase = 'DeleteScheduledBlobs' ORDER BY f.gc_round_number FORMAT JSONEachRow",
        settings={"output_format_json_quote_64bit_integers": 0},
    )
    return [json.loads(row) for row in rows.splitlines()]


def cas_request_total(node, cas_object, request):
    """Sum of the `cas_requests_total` cells of one object and request over every outcome."""
    return int(
        float(
            node.query(
                "SELECT sum(value) FROM system.dimensional_metrics WHERE metric = 'cas_requests_total' "
                f"AND labels['object'] = '{cas_object}' AND labels['request'] = '{request}'"
            ).strip()
            or 0
        )
    )


def populate_redelete_table(node, table, pool_prefix):
    node.query(
        f"CREATE TABLE {table} (k UInt64, v String) ENGINE = MergeTree ORDER BY k "
        f"SETTINGS storage_policy = '{pool_prefix}'"
    )
    node.query(f"SYSTEM STOP MERGES {table}")
    for i in range(NUM_INSERTS):
        node.query(
            f"INSERT INTO {table} SELECT number + {i * 1000}, "
            f"concat(toString(number), '-{i}') FROM numbers(1000) "
            "SETTINGS max_insert_block_size = 1000"
        )


def reclaim_blob_bodies(pool_prefix, blob_chunk_keys, intent_chunk_keys):
    node = cluster.instances["node"]
    disk_name = f"disk_{pool_prefix}"
    table = f"{pool_prefix}_redelete"
    node.query(f"SYSTEM CAS GC STOP '{disk_name}'")
    assert not list_keys(pool_prefix, "blobs")
    populate_redelete_table(node, table, pool_prefix)

    created_blobs = list_keys(pool_prefix, "blobs")
    assert len(created_blobs) > BLOB_REQUEST_START_KEYS
    first_round = latest_gc_round(node, disk_name)
    intent_requests_before = cas_request_total(node, "intent", "delete_batch")
    blob_requests_before = cas_request_total(node, "blob", "delete_batch")
    before_drop_us = int(node.query("SELECT toUnixTimestamp64Micro(now64(6))"))
    node.query(f"DROP TABLE {table} SYNC")

    for _ in range(MAX_GC_ROUNDS):
        node.query(f"SYSTEM CAS GC RUN '{disk_name}'")
        remaining = created_blobs & list_keys(pool_prefix, "blobs")
        if not remaining and not list_keys(pool_prefix, "blob-intents"):
            break
    else:
        pytest.fail(f"{disk_name}: GC left blobs {remaining} or intents {list_keys(pool_prefix, 'blob-intents')}")

    total_deleted = total_body_requests = total_intent_requests = 0
    total_s3_requests = 0
    max_single_blob_requests = max_single_intent_requests = 0
    intent_keys_at_round_start = intent_chunk_keys
    saw_intent_request_over_blob_start = False
    for row in gc_pending_delete_rows(node, disk_name, first_round):
        logging.info("Conditional delete requests on %s: %s", disk_name, row)
        metrics = row["metrics"]
        assert metrics["blob_delete_jobs_scheduled"] == 0, row
        assert metrics["blob_delete_errors"] == metrics["delete_chunk_jobs_failed"] == 0, row
        assert metrics["delete_chunk_job_schedule_failures"] == 0, row
        # No other writer replaces or removes these blobs after the drop.
        assert row["answered"] == row["deleted"], row
        # A slow answer lowers the request size, so only its bounds are known.
        chunk_keys = metrics["delete_blob_keys_per_chunk"]
        bodies = row["answered"]
        chunks = metrics["delete_chunks"]
        if bodies:
            assert 1 <= chunk_keys <= blob_chunk_keys, row
        else:
            assert chunk_keys == 0, row
        assert (bodies + blob_chunk_keys - 1) // blob_chunk_keys <= chunks <= bodies, row
        assert metrics["delete_blob_attempts_no_response"] == 0, row
        assert metrics["delete_blob_keys_resent"] == 0, row
        # The phase sees the blob delete requests, which run inline, and the write-once intent deletes.
        body_requests = chunks
        row["intent_requests"] = row["s3_requests"] - body_requests
        # Without retries or capability fallback, logical requests and physical attempts both reach S3.
        # Compare them with the S3 calls left after body deletes, and confirmed keys with the per-key events.
        assert metrics["delete_intent_requests"] == row["intent_requests"], row
        assert metrics["delete_intent_attempts"] == row["intent_requests"], row
        intents = row["intents_deleted"]
        assert metrics["delete_intent_keys_confirmed"] == intents, row
        assert (intents + intent_chunk_keys - 1) // intent_chunk_keys <= row["intent_requests"] <= intents, row
        if intents:
            next_intent_keys = metrics["delete_intent_keys_per_chunk"]
            assert 1 <= next_intent_keys <= intent_chunk_keys, row
            assert metrics["delete_intent_keys_ceiling"] <= intent_chunk_keys, row
            if intents <= intent_keys_at_round_start:
                assert row["intent_requests"] == 1, row
            # A slow tail carries the lower size into the next round. A recovery request needs
            # a full configured chunk, so a smaller cohort cannot raise an inherited size.
            if not metrics["delete_intent_size_reductions"] and (
                intent_keys_at_round_start == intent_chunk_keys or intents < intent_chunk_keys
            ):
                assert next_intent_keys == intent_keys_at_round_start, row
                assert row["intent_requests"] == (intents + next_intent_keys - 1) // next_intent_keys, row
            intent_keys_at_round_start = next_intent_keys
        else:
            assert metrics["delete_intent_keys_per_chunk"] == metrics["delete_intent_keys_ceiling"] == 0, row
            assert metrics["delete_intent_size_reductions"] == metrics["delete_intent_microseconds"] == 0, row
        total_s3_requests += row["s3_requests"]
        total_deleted += row["deleted"]
        total_body_requests += body_requests
        total_intent_requests += row["intent_requests"]
        # The most one-key requests `chunks` requests of at most `blob_chunk_keys` keys can hold for `bodies` keys.
        if blob_chunk_keys > 1:
            max_single_blob_requests += (blob_chunk_keys * chunks - bodies) // (blob_chunk_keys - 1)
        if intent_chunk_keys > 1:
            max_single_intent_requests += (intent_chunk_keys * row["intent_requests"] - intents) // (intent_chunk_keys - 1)
        if row["intents_deleted"] > row["intent_requests"] * BLOB_REQUEST_START_KEYS:
            saw_intent_request_over_blob_start = True
    assert total_deleted == len(created_blobs)
    assert total_intent_requests > 0
    # Three counts taken apart: the engine's requests per object kind, and the store's requests of the delete phase.
    # No term of one comes from another, so errors that cancel between rounds or between kinds fail one of them.
    intent_request_delta = cas_request_total(node, "intent", "delete_batch") - intent_requests_before
    blob_request_delta = cas_request_total(node, "blob", "delete_batch") - blob_requests_before
    assert intent_request_delta == total_intent_requests, (intent_request_delta, total_intent_requests)
    assert blob_request_delta == total_body_requests, (blob_request_delta, total_body_requests)
    assert total_s3_requests == blob_request_delta + intent_request_delta, (
        total_s3_requests,
        blob_request_delta,
        intent_request_delta,
    )
    if blob_chunk_keys > 1:
        assert total_body_requests < total_deleted, "expected a multi-key blob delete request"
    # The intent request size does not follow the blob request size.
    if intent_chunk_keys > BLOB_REQUEST_START_KEYS:
        assert saw_intent_request_over_blob_start, "expected an intent request larger than the blob request start size"
    timed_deletes = node.query(
        "SELECT remote_path, elapsed_microseconds FROM system.blob_storage_log "
        f"WHERE disk_name = '{disk_name}' AND event_type = 'Delete' "
        f"AND toUnixTimestamp64Micro(event_time_microseconds) >= {before_drop_us} "
        f"AND (startsWith(remote_path, '{pool_prefix}/blobs/') "
        f"OR startsWith(remote_path, '{pool_prefix}/blob-intents/')) FORMAT JSONEachRow"
    )
    body_times = {}
    intent_times = []
    for row in map(json.loads, timed_deletes.splitlines()):
        elapsed = int(row["elapsed_microseconds"])
        if row["remote_path"] in created_blobs:
            assert row["remote_path"] not in body_times, row
            body_times[row["remote_path"]] = elapsed
        else:
            intent_times.append(elapsed)
    assert body_times.keys() == created_blobs
    assert any(body_times.values()), body_times
    assert any(intent_times), intent_times
    # At least one timed row must come from a multi-key request, even if every one-key request was timed.
    if blob_chunk_keys > 1:
        assert sum(t > 0 for t in body_times.values()) > max_single_blob_requests
    if intent_chunk_keys > 1:
        assert sum(t > 0 for t in intent_times) > max_single_intent_requests
    return total_deleted, total_body_requests


def test_pending_blob_deletes_use_conditional_batches():
    singleton_deleted, singleton_requests = reclaim_blob_bodies(
        "cas_gc_conditional_singleton", blob_chunk_keys=1, intent_chunk_keys=1
    )
    batch_deleted, batch_requests = reclaim_blob_bodies(
        "cas_gc_conditional_batch", blob_chunk_keys=32, intent_chunk_keys=32
    )

    # With the real mount probe gating multi-key chunks, a passed comparison proves batching
    # was enabled and reached RustFS. Both disks reclaim the same size workload.
    assert singleton_deleted == batch_deleted
    assert batch_requests < singleton_requests


def wait_for_proxy(path, select, timeout=8):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = select(control_call(cluster.proxy_url, path))
        if value:
            return value
        time.sleep(0.05)
    pytest.fail(f"proxy condition timed out: {control_call(cluster.proxy_url, path)}")


def adopted_fold(pool_prefix):
    response = cluster.rustfs_client.get_object(cluster.rustfs_bucket, f"{pool_prefix}/gc/state")
    try:
        state = response.read().decode()
    finally:
        response.close()
        response.release_conn()
    return tuple(re.search(rf'"{field}":"(\d+)"', state)[1] for field in ("round", "snap_generation", "snap_attempt"))


def test_parallel_intent_deletes_drain_after_refusal_and_recover():
    node = cluster.instances["node"]
    pool_prefix = "cas_gc_intent_parallel"
    disk = f"disk_{pool_prefix}"
    table = f"{pool_prefix}_redelete"
    node.query(f"SYSTEM CAS GC STOP '{disk}'")
    populate_redelete_table(node, table, pool_prefix)
    node.query(f"DROP TABLE {table} SYNC")

    for _ in range(MAX_GC_ROUNDS):
        node.query(f"SYSTEM CAS GC RUN '{disk}'")
        pending = list_keys(pool_prefix, "blob-intents")
        if len(pending) >= 8 and not list_keys(pool_prefix, "blobs"):
            break
    else:
        pytest.fail("expected a cohort of eligible deletion intents")

    before = adopted_fold(pool_prefix)
    before_attempt_us = int(node.query("SELECT toUnixTimestamp64Micro(now64(6))"))
    path = f"/{cluster.rustfs_bucket}/{pool_prefix}/blob-intents/"
    match = {"method": "DELETE", "path_substring": path}
    control_call(cluster.proxy_url, "/config", {
        "reset": True, "trace": True, "trace_path_substring": path,
        "rules": [dict(match, action="hold", count=4), dict(match, action="403", count=len(pending))],
    })
    request = None
    try:
        request = node.get_query_request(f"SYSTEM CAS GC RUN '{disk}'", timeout=60)
        # Four distinct unanswered singleton DELETEs prove overlap before any key can be removed.
        parked = wait_for_proxy("/parked", lambda stats: stats["parked"] if len(stats["parked"]) == 4 else None)
        applied = {unquote(urlsplit(r["path"]).path).removeprefix(f"/{cluster.rustfs_bucket}/") for r in parked}
        assert len(applied) == 4 and applied <= pending
        assert list_keys(pool_prefix, "blob-intents") == pending
        assert not any(r["rule"] == "403" for r in control_call(cluster.proxy_url, "/stats")["trace"])
        control_call(cluster.proxy_url, "/release", {"id": parked[0]["id"], "respond": "forward"})
        # The first worker takes its next key and encounters a permanent S3 refusal.
        wait_for_proxy("/stats", lambda stats: any(
            r["rule"] == "403" and r["status"] == 403 and r["t_done_mono_ms"] is not None
            for r in stats["trace"]
        ))
        for entry in parked[1:]:
            control_call(cluster.proxy_url, "/release", {"id": entry["id"], "respond": "forward"})
        error = request.get_error()
        assert "AccessDenied" in error or "Access Denied" in error, error
    finally:
        control_call(cluster.proxy_url, "/config", {"reset": True})
        if request is not None and request.process.poll() is None:
            request.wait_and_read_output()

    assert adopted_fold(pool_prefix) == before
    assert list_keys(pool_prefix, "blob-intents") == pending - applied
    node.query("SYSTEM FLUSH LOGS")
    events = node.query(
        "SELECT blob_hash, object_version FROM system.cas_log "
        f"WHERE disk_name = '{disk}' AND event_type = 'BlobIntentDelete' AND status = 'Ok' "
        f"AND toUnixTimestamp64Micro(event_time_microseconds) >= {before_attempt_us} FORMAT JSONEachRow"
    )
    expected = set()
    for key in applied:
        algo, _, digest, dialect, hex_tag = key.split("/blob-intents/")[1].split("/")
        expected.add((f"{algo}:{digest}", f"{dialect}:{bytes.fromhex(hex_tag).decode()}"))
    rows = [json.loads(row) for row in events.splitlines()]
    assert len(rows) == 4 and {(r["blob_hash"], r["object_version"]) for r in rows} == expected

    node.query(f"SYSTEM CAS GC RUN '{disk}'")
    assert not list_keys(pool_prefix, "blob-intents")
    assert adopted_fold(pool_prefix) != before
