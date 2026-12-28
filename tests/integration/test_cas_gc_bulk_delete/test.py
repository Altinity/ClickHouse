import math
import time

import pytest

from helpers.cluster import ClickHouseCluster

cluster = ClickHouseCluster(__file__)

STORAGE_POLICY = "cas_gc_bulk"
MANIFESTS_PREFIX = "cas_gc_bulk/cas/manifests/"
RECLAIM_RETRIES = 90
RECLAIM_SLEEP = 1.0

# Must match configs/storage_conf.xml's <cas_gc_bulk_delete_chunk_keys>: kept small on purpose so
# the dropped table's owner-removed manifests (>= NUM_PARTS of them) span more than one chunk,
# which is what this test is proving on the wire. One insert makes all the parts, so their audit
# rows arrive in a burst.
CHUNK_KEYS = 2
NUM_PARTS = 100


@pytest.fixture(scope="module", autouse=True)
def start_cluster():
    cluster.add_instance(
        "node",
        main_configs=["configs/storage_conf.xml"],
        with_rustfs=True,
        stay_alive=True,
    )
    try:
        cluster.start()
        yield cluster
    finally:
        cluster.shutdown()


def list_manifests():
    return [
        o.object_name
        for o in cluster.rustfs_client.list_objects(
            cluster.rustfs_bucket, MANIFESTS_PREFIX, recursive=True
        )
    ]


def gc_manifest_delete_totals(node):
    """
    Sum every `DeleteRemovedPartManifests` phase row with work across however many rounds it took: the
    owner-removed manifests from one DROP TABLE are not guaranteed to fold in a single round, so
    reading only the first row would silently under-count on a slow run.

    Chunking happens per round, not over the grand total, so the expected request count is the
    sum over rows of `ceil(row_attempted / CHUNK_KEYS)`, not `ceil(total_attempted / CHUNK_KEYS)`.
    """
    node.query("SYSTEM FLUSH LOGS")
    rows = (
        node.query(
            "SELECT p.phase_metrics['manifest_deletes_attempted'], f.manifests_deleted, "
            "p.ProfileEvents['DiskS3DeleteObjects'] "
            "FROM system.cas_gc_log AS p INNER JOIN "
            "(SELECT gc_round_attempt_id, manifests_deleted FROM system.cas_gc_log WHERE event_type = 'RoundFinish') AS f "
            "ON p.gc_round_attempt_id = f.gc_round_attempt_id "
            "WHERE p.event_type = 'PhaseFinish' AND p.phase = 'DeleteRemovedPartManifests' "
            "AND p.phase_metrics['manifest_deletes_attempted'] > 0"
        )
        .strip()
        .splitlines()
    )
    totals = [0, 0, 0]
    expected_requests = 0
    for row in rows:
        values = [int(x) for x in row.split("\t")]
        for i, value in enumerate(values):
            totals[i] += value
        expected_requests += math.ceil(values[0] / CHUNK_KEYS)
    # attempted, deleted, s3_deletes, expected_requests
    return tuple(totals) + (expected_requests,)


def manifest_delete_requests(node):
    """Calls the engine made to delete manifests in batches, from the `cas_requests_total` cells of every outcome."""
    return int(
        float(
            node.query(
                "SELECT sum(value) FROM system.dimensional_metrics WHERE metric = 'cas_requests_total' "
                "AND labels['object'] = 'manifest' AND labels['request'] = 'delete_batch'"
            ).strip()
            or 0
        )
    )


def manifest_delete_audit(node):
    """
    Per GC round attempt: `manifests_deleted`, the count of its owner-removal `ManifestDelete` rows, and the count of
    distinct manifests in them.
    Orphan sweep rows carry `object_key` and are not counted in `manifests_deleted`.
    """
    node.query("SYSTEM FLUSH LOGS")
    rows = node.query(
        "SELECT f.manifests_deleted, l.row_count, l.manifest_count "
        "FROM (SELECT gc_round_attempt_id, manifests_deleted FROM system.cas_gc_log "
        "WHERE event_type = 'RoundFinish' AND manifests_deleted > 0) AS f "
        "LEFT JOIN (SELECT gc_round_attempt_id, count() AS row_count, uniqExact(namespace, manifest_id) AS manifest_count "
        "FROM system.cas_log "
        "WHERE event_type = 'ManifestDelete' AND object_key = '' GROUP BY gc_round_attempt_id) AS l "
        "ON f.gc_round_attempt_id = l.gc_round_attempt_id"
    )
    return [tuple(int(x) for x in row.split("\t")) for row in rows.strip().splitlines()]


def test_manifest_deletes_go_in_one_request_per_chunk():
    """
    A dropped table's owner-removed manifest bodies are deleted through `DeleteRemovedPartManifests` in
    chunks of `cas_gc_bulk_delete_chunk_keys` write-once keys, one `DeleteObjects` request per
    chunk -- never one request per key. With the chunk size forced down to 2 and >= NUM_PARTS
    manifests to delete, this asserts the store's `DiskS3DeleteObjects` counter matches the chunking math exactly,
    and that `system.cas_log` has one row per deleted manifest of each round.
    """
    node = cluster.instances["node"]
    node.query("DROP TABLE IF EXISTS t SYNC")
    node.query(
        f"CREATE TABLE t (k UInt64, v String) ENGINE = MergeTree PARTITION BY k ORDER BY k "
        f"SETTINGS storage_policy = '{STORAGE_POLICY}'"
    )
    node.query(f"INSERT INTO t SELECT number, toString(number) FROM numbers({NUM_PARTS})")
    manifests_before = list_manifests()
    assert len(manifests_before) >= NUM_PARTS

    requests_before = manifest_delete_requests(node)
    node.query("DROP TABLE t SYNC")

    attempted = accepted = s3_deletes = expected_requests = 0
    for _ in range(RECLAIM_RETRIES):
        node.query("SYSTEM CAS GC RUN")
        (
            attempted,
            accepted,
            s3_deletes,
            expected_requests,
        ) = gc_manifest_delete_totals(node)
        if attempted >= NUM_PARTS:
            break
        time.sleep(RECLAIM_SLEEP)
    assert attempted >= NUM_PARTS, "DeleteRemovedPartManifests never reported the dropped table's manifests"

    assert accepted == attempted, "every owner-removed manifest body is deleted or already absent"
    assert manifest_delete_requests(node) - requests_before == expected_requests, (
        "the engine's own request count must match the chunking math too"
    )
    assert s3_deletes == expected_requests, (
        f"chunking is per round, so {attempted} keys at {CHUNK_KEYS} per chunk across however "
        f"many rounds it took should sum to {expected_requests} requests, got {s3_deletes}"
    )

    for _ in range(RECLAIM_RETRIES):
        if not list_manifests():
            break
        node.query("SYSTEM CAS GC RUN")
        time.sleep(RECLAIM_SLEEP)
    assert not list_manifests()

    # A round writes `RoundFinish` after it has queued its rows, so wait for the finish rows first.
    for _ in range(RECLAIM_RETRIES):
        if sum(deleted for deleted, _rows, _manifests in manifest_delete_audit(node)) >= NUM_PARTS:
            break
        time.sleep(RECLAIM_SLEEP)
    audit = manifest_delete_audit(node)
    assert sum(deleted for deleted, _rows, _manifests in audit) >= NUM_PARTS, audit
    assert all(deleted == rows == manifests for deleted, rows, manifests in audit), audit
