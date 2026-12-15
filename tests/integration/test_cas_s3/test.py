import pytest

from helpers.cluster import ClickHouseCluster

cluster = ClickHouseCluster(__file__)

STORAGE_POLICY = "cas_s3"
NUM_ROWS = 1000
CAS_PUBLICATION_EVENTS = ("CASBlobsReused", "CASBlobsWritten")
# Cells of `cas_requests_total` in `system.dimensional_metrics`, by (object, request, outcome).
CAS_REQUEST_CELLS = {
    "blob_head_ok": ("blob", "head", "ok"),
    "blob_head_miss": ("blob", "head", "miss"),
    "intent_put_ok": ("intent", "put", "ok"),
    "intent_put_exists": ("intent", "put", "exists"),
}
# Sums of `cas_requests_total` cells over every outcome, by (object, requests). An object of `None` sums all objects.
CAS_REQUEST_SUMS = {
    "blob_head": ("blob", ("head",)),
    "blob_put": ("blob", ("put", "compare_and_swap")),
    "intent_get": ("intent", ("get",)),
    "list_any": (None, ("list",)),
    "ref_put": ("ref", ("put",)),
    "ref_cas": ("ref", ("compare_and_swap",)),
    "ref_get": ("ref", ("get",)),
    "manifest_put": ("manifest", ("put",)),
    "manifest_get": ("manifest", ("get",)),
    "other_get": ("other", ("get",)),
}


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


def cas_publication_events(node):
    """Return process-wide CAS publication counters and request cells for an isolated before/after budget."""
    rows = node.query(
        "SELECT event, value FROM system.events WHERE event IN ({}) FORMAT TSV".format(
            ", ".join("'{}'".format(event) for event in CAS_PUBLICATION_EVENTS)
        )
    )
    values = {event: 0 for event in CAS_PUBLICATION_EVENTS}
    for row in rows.splitlines():
        event, value = row.split("\t")
        values[event] = int(value)
    cells = node.query(
        "SELECT labels['object'], labels['request'], labels['outcome'], value "
        "FROM system.dimensional_metrics WHERE metric = 'cas_requests_total' FORMAT TSV"
    )
    by_labels = {}
    for row in cells.splitlines():
        cas_object, request, outcome, value = row.split("\t")
        by_labels[(cas_object, request, outcome)] = int(float(value))
    for name, labels in CAS_REQUEST_CELLS.items():
        values[name] = by_labels.get(labels, 0)
    for name, (cas_object, requests) in CAS_REQUEST_SUMS.items():
        values[name] = sum(
            value
            for (row_object, request, _), value in by_labels.items()
            if (cas_object is None or row_object == cas_object) and request in requests
        )
    return values


def event_delta(before, after):
    return {name: after[name] - before[name] for name in after}


def test_disk_accepts_backend_settings_that_used_to_be_rejected():
    """The CAS disk block carries settings of its underlying object storage.

    Before the `cas_` namespace, the CAS settings scanned the whole disk element and rejected every
    key they did not recognise, so `http_keep_alive_timeout` -- the mitigation suggested in #2243 --
    failed server startup. The server having started with the config this module installs is most of
    the proof; this test states it, and checks the disk is actually usable rather than merely
    present.
    """
    node = cluster.instances["node"]
    assert node.query(
        "SELECT count() FROM system.disks WHERE name = 'disk_cas_s3'"
    ).strip() == "1"
    node.query("DROP TABLE IF EXISTS t_foreign_settings SYNC")
    node.query(
        "CREATE TABLE t_foreign_settings (a UInt64) ENGINE = MergeTree ORDER BY a "
        "SETTINGS storage_policy = '{}'".format(STORAGE_POLICY)
    )
    node.query("INSERT INTO t_foreign_settings SELECT number FROM numbers(100)")
    assert node.query("SELECT sum(a) FROM t_foreign_settings").strip() == "4950"
    node.query("DROP TABLE t_foreign_settings SYNC")


def test_cas_s3():
    node = cluster.instances["node"]

    node.query("DROP TABLE IF EXISTS cas_test SYNC")
    node.query(
        """
        CREATE TABLE cas_test (
            id Int64,
            data String
        ) ENGINE = MergeTree()
        ORDER BY id
        SETTINGS storage_policy = '{}'
        """.format(
            STORAGE_POLICY
        )
    )

    # First insert of NUM_ROWS deterministic rows. The RustFS lane has no concurrent query writer,
    # so process-wide ProfileEvents form an exact request budget for this operation.
    before_fresh = cas_publication_events(node)
    node.query(
        "INSERT INTO cas_test SELECT number, toString(number) FROM numbers({})".format(
            NUM_ROWS
        )
    )
    fresh = event_delta(before_fresh, cas_publication_events(node))
    assert fresh["blob_head"] > 0, fresh
    assert (
        fresh["blob_head_ok"] + fresh["blob_head_miss"]
        == fresh["blob_head"]
    ), fresh
    assert fresh["blob_head_miss"] == fresh["blob_head"], fresh
    assert fresh["CASBlobsReused"] == 0, fresh
    # A fresh blob costs one `HEAD` and one `PUT`, and no intent request.
    assert fresh["blob_put"] == fresh["blob_head"], fresh
    # The pool counts the bodies it published apart from the request cells: one `HEAD` and one `PUT` per body.
    assert fresh["CASBlobsWritten"] == fresh["blob_head"], fresh
    assert fresh["intent_get"] == 0, fresh
    assert fresh["intent_put_ok"] + fresh["intent_put_exists"] == 0, fresh

    expected_sum = (NUM_ROWS - 1) * NUM_ROWS // 2
    assert int(node.query("SELECT count() FROM cas_test")) == NUM_ROWS
    assert int(node.query("SELECT sum(id) FROM cas_test")) == expected_sum

    # A second identical insert: the row count doubles. Each part's content is identical, so the
    # content-addressed disk deduplicates the blobs, but the logical row count must still double.
    before_duplicate = cas_publication_events(node)
    node.query(
        "INSERT INTO cas_test SELECT number, toString(number) FROM numbers({})".format(
            NUM_ROWS
        )
    )
    duplicate = event_delta(before_duplicate, cas_publication_events(node))
    assert duplicate["blob_head"] > 0, duplicate
    assert (
        duplicate["blob_head_ok"] + duplicate["blob_head_miss"]
        == duplicate["blob_head"]
    ), duplicate
    assert duplicate["blob_head_ok"] == duplicate["blob_head"], duplicate
    assert duplicate["blob_head_miss"] == 0, duplicate
    assert duplicate["blob_put"] == 0, duplicate
    assert duplicate["CASBlobsReused"] == duplicate["blob_head_ok"], duplicate
    # A duplicate costs one `HEAD` and one intent `GET` that finds no intent.
    assert duplicate["intent_get"] == duplicate["blob_head_ok"], duplicate
    assert duplicate["intent_put_ok"] + duplicate["intent_put_exists"] == 0, duplicate
    assert int(node.query("SELECT count() FROM cas_test")) == 2 * NUM_ROWS
    assert int(node.query("SELECT sum(id) FROM cas_test")) == 2 * expected_sum

    # Merge the two parts together.
    node.query("OPTIMIZE TABLE cas_test FINAL")
    assert int(node.query("SELECT count() FROM cas_test")) == 2 * NUM_ROWS
    assert int(node.query("SELECT sum(id) FROM cas_test")) == 2 * expected_sum

    # Persistence: after a restart the refs/footers/blobs in S3 must still resolve the data.
    node.restart_clickhouse()

    assert int(node.query("SELECT count() FROM cas_test")) == 2 * NUM_ROWS
    assert int(node.query("SELECT sum(id) FROM cas_test")) == 2 * expected_sum

    # Drop must complete without error (ref unlink + deferred GC).
    node.query("DROP TABLE cas_test SYNC")
    assert (
        node.query(
            "SELECT count() FROM system.tables WHERE database = currentDatabase() AND name = 'cas_test'"
        ).strip()
        == "0"
    )


def gc_round(node, disk):
    rows = node.query("SYSTEM CAS GC RUN '{}'".format(disk), parse="dict")
    assert len(rows) == 1, rows
    return rows[0]


def test_blob_requests_per_insert():
    """The blob requests of one `INSERT`, per blob, through the life of a body.

    A writer publishes a new body with a `HEAD` (miss) and one `PUT`, and reuses an existing body after a
    `HEAD` and a `GET` of its deletion intent: no intent means adopt, an intent means publish a fresh body.
      1. new content:                    HEAD miss, PUT, no intent request
      2. the same content again:         HEAD hit, intent GET (absent), no PUT
      3. after DROP and the condemning round, the body is still there with its intent:
                                         HEAD hit, intent GET (present), PUT
      4. after DROP and the rounds that delete the body:
                                         HEAD miss, PUT, no intent request
    The node is the only client of the server, merges are stopped and no background GC round runs, so the
    process-wide request cells change only with the statement under test.
    """
    node = cluster.instances["node"]
    disk = "disk_cas_s3_requests"
    insert = "SELECT number, number * 7, toString(number) FROM numbers({})".format(NUM_ROWS)
    for table in ("t_requests_1", "t_requests_2", "t_requests_3"):
        node.query("DROP TABLE IF EXISTS {} SYNC".format(table))
        node.query(
            "CREATE TABLE {} (a UInt64, b UInt64, c String) ENGINE = MergeTree ORDER BY a "
            "SETTINGS storage_policy = 'cas_s3_requests', min_bytes_for_wide_part = 0".format(table)
        )
        node.query("SYSTEM STOP MERGES {}".format(table))

    def insert_requests(table):
        before = cas_publication_events(node)
        node.query("INSERT INTO {} {}".format(table, insert))
        delta = event_delta(before, cas_publication_events(node))
        return {
            name: delta[name]
            for name in ("blob_head_miss", "blob_head_ok", "blob_head", "intent_get", "blob_put", "CASBlobsWritten")
        }

    def expected(head_miss, head_ok, intent_get, put):
        return {
            "blob_head_miss": head_miss,
            "blob_head_ok": head_ok,
            "blob_head": head_miss + head_ok,
            "intent_get": intent_get,
            "blob_put": put,
            # A body published over its deletion intent counts as written too.
            "CASBlobsWritten": put,
        }

    fresh = insert_requests("t_requests_1")
    blobs = fresh["CASBlobsWritten"]
    assert blobs > 1, fresh
    assert fresh == expected(blobs, 0, 0, blobs)

    duplicate = insert_requests("t_requests_1")
    assert duplicate == expected(0, blobs, blobs, 0)

    node.query("DROP TABLE t_requests_1 SYNC")
    condemned = 0
    for _ in range(40):
        condemned = gc_round(node, disk)["blobs_condemned"]
        if condemned > 0:
            break
    assert condemned == blobs
    after_condemn = insert_requests("t_requests_2")
    assert after_condemn == expected(0, blobs, blobs, blobs)

    node.query("DROP TABLE t_requests_2 SYNC")
    first_deleting_round = None
    for _ in range(40):
        round_report = gc_round(node, disk)
        if round_report["blob_deletes_answered"] > 0:
            first_deleting_round = round_report
            break
    assert first_deleting_round is not None
    assert first_deleting_round["blob_deletes_answered"] == blobs, first_deleting_round
    assert first_deleting_round["blob_delete_failures"] == 0, first_deleting_round
    after_delete = insert_requests("t_requests_3")
    assert after_delete == expected(blobs, 0, 0, blobs)

    node.query("DROP TABLE t_requests_3 SYNC")


def test_attach_lists_do_not_grow_with_parts():
    """The LIST count of `ATTACH TABLE` does not depend on the number of parts.

    The node is the only client, merges are off and no background GC round runs, so the process-wide `list`
    cells change only with the statement under test. A LIST per part would add the difference of the part counts.
    """
    node = cluster.instances["node"]
    lists = {}
    for n in (10, 60):
        table = "t_attach_{}".format(n)
        node.query("DROP TABLE IF EXISTS {} SYNC".format(table))
        node.query(
            "CREATE TABLE {} (a UInt64) ENGINE = MergeTree ORDER BY a "
            "SETTINGS storage_policy = 'cas_s3_requests', max_bytes_to_merge_at_max_space_in_pool = 1".format(table)
        )
        node.query(
            "INSERT INTO {} SELECT number FROM numbers({}) "
            "SETTINGS max_block_size = 1, min_insert_block_size_rows = 1, min_insert_block_size_bytes = 1".format(table, n)
        )
        assert int(node.query("SELECT count() FROM system.parts WHERE table = '{}' AND active".format(table))) == n
        node.query("DETACH TABLE {}".format(table))
        before = cas_publication_events(node)
        node.query("ATTACH TABLE {}".format(table))
        lists[n] = event_delta(before, cas_publication_events(node))["list_any"]
        assert int(node.query("SELECT count() FROM {}".format(table))) == n
        node.query("DROP TABLE {} SYNC".format(table))
    assert lists[10] > 0, lists
    assert lists[60] - lists[10] <= 2, lists
    assert lists == {10: 5, 60: 5}, lists


def test_ref_and_manifest_requests_per_insert_and_merge():
    """The ref, manifest and catalog requests of one `INSERT` and of one merge.

    Both write one manifest and three ref-log creates (precommit, publish under the temporary name, move) and read
    nothing from the ref store and the catalog. An extra read, a checkpoint overwrite or a second manifest create
    changes a count. The node is the only client, no background GC round runs, and both statements are synchronous.
    """
    node = cluster.instances["node"]
    node.query("DROP TABLE IF EXISTS t_ref_req SYNC")
    node.query(
        "CREATE TABLE t_ref_req (a UInt64) ENGINE = MergeTree ORDER BY a "
        "SETTINGS storage_policy = 'cas_s3_requests', max_bytes_to_merge_at_max_space_in_pool = 1"
    )
    # The first insert creates the namespace; the measured ones do not.
    node.query("INSERT INTO t_ref_req SELECT number FROM numbers(10)")

    def statement_requests(statement):
        before = cas_publication_events(node)
        node.query(statement)
        delta = event_delta(before, cas_publication_events(node))
        return {name: delta[name] for name in ("ref_put", "ref_cas", "ref_get", "other_get", "manifest_put", "manifest_get")}

    insert = statement_requests("INSERT INTO t_ref_req SELECT number FROM numbers(10)")
    assert insert == {
        "ref_put": 3, "ref_cas": 0, "ref_get": 0, "other_get": 0, "manifest_put": 1, "manifest_get": 0,
    }, insert
    assert int(node.query("SELECT count() FROM system.parts WHERE table = 't_ref_req' AND active")) == 2

    merge = statement_requests("OPTIMIZE TABLE t_ref_req FINAL")
    assert int(node.query("SELECT count() FROM system.parts WHERE table = 't_ref_req' AND active")) == 1
    # One `GET` per source part: the writer does not fill the manifest decode cache, so the merge reads both.
    assert merge == {
        "ref_put": 3, "ref_cas": 0, "ref_get": 0, "other_get": 0, "manifest_put": 1, "manifest_get": 2,
    }, merge

    node.query("DROP TABLE t_ref_req SYNC")


def test_cas_s3_packed_parts():
    node = cluster.instances["node"]

    node.query("DROP TABLE IF EXISTS cas_packed SYNC")
    node.query(
        """
        CREATE TABLE cas_packed (
            id UInt64,
            value UInt64
        ) ENGINE = MergeTree()
        ORDER BY id
        SETTINGS storage_policy = '{}', min_bytes_for_full_part_storage = '1G'
        """.format(
            STORAGE_POLICY
        )
    )

    node.query(
        "INSERT INTO cas_packed SELECT number, number % 100 FROM numbers({})".format(
            NUM_ROWS
        )
    )
    node.query(
        "INSERT INTO cas_packed SELECT number + {0}, number % 100 FROM numbers({0})".format(
            NUM_ROWS
        )
    )

    assert (
        node.query(
            "SELECT uniqExact(part_storage_type), any(part_storage_type) "
            "FROM system.parts WHERE database = currentDatabase() "
            "AND table = 'cas_packed' AND active"
        ).strip()
        == "1\tPacked"
    )

    node.query("OPTIMIZE TABLE cas_packed FINAL")

    assert (
        node.query(
            "SELECT uniqExact(part_storage_type), any(part_storage_type) "
            "FROM system.parts WHERE database = currentDatabase() "
            "AND table = 'cas_packed' AND active"
        ).strip()
        == "1\tPacked"
    )

    node.restart_clickhouse()

    expected_sum = NUM_ROWS * (2 * NUM_ROWS - 1)
    assert int(node.query("SELECT count() FROM cas_packed")) == 2 * NUM_ROWS
    assert int(node.query("SELECT sum(id) FROM cas_packed")) == expected_sum
    assert (
        node.query(
            "SELECT uniqExact(part_storage_type), any(part_storage_type) "
            "FROM system.parts WHERE database = currentDatabase() "
            "AND table = 'cas_packed' AND active"
        ).strip()
        == "1\tPacked"
    )

    node.query("DROP TABLE cas_packed SYNC")


def test_mutations_and_patch_parts_survive_restart():
    # A mutated part and a patch part are ordinary content-addressed parts published as refs. After a
    # restart the active set must be rediscovered from the refs in S3, so the post-mutation /
    # post-lightweight-delete state must survive (CAS M7).
    node = cluster.instances["node"]

    node.query("DROP TABLE IF EXISTS cas_mut SYNC")
    node.query(
        """
        CREATE TABLE cas_mut (
            id Int64,
            v UInt64,
            s String
        ) ENGINE = MergeTree()
        ORDER BY id
        SETTINGS storage_policy = '{}', enable_block_number_column = 1, enable_block_offset_column = 1
        """.format(
            STORAGE_POLICY
        )
    )

    node.query(
        "INSERT INTO cas_mut SELECT number, number * 10, toString(number) FROM numbers({})".format(
            NUM_ROWS
        )
    )

    # Heavy mutation: UPDATE one column (id/s carry forward by reference on the content-addressed disk).
    node.query(
        "ALTER TABLE cas_mut UPDATE v = v + 1 WHERE id % 2 = 0 SETTINGS mutations_sync = 2"
    )
    # Heavy mutation: DELETE.
    node.query("ALTER TABLE cas_mut DELETE WHERE id % 100 = 0 SETTINGS mutations_sync = 2")
    # Data-ALTER (column type change). Via a storage policy there is no inline-disk CustomType in
    # settings_changes, so this works on the content-addressed disk (see backlog B53).
    node.query("ALTER TABLE cas_mut MODIFY COLUMN v Int64 SETTINGS mutations_sync = 2")
    # Patch part: a forced lightweight-update DELETE (throws if unsupported, so success == patch path).
    node.query(
        "DELETE FROM cas_mut WHERE id % 7 = 0 "
        "SETTINGS enable_lightweight_update = 1, lightweight_delete_mode = 'lightweight_update_force', lightweight_deletes_sync = 2"
    )

    count_before = int(node.query("SELECT count() FROM cas_mut"))
    sum_before = int(node.query("SELECT sum(v) FROM cas_mut"))
    digest_before = node.query("SELECT sum(cityHash64(id, v, s)) FROM cas_mut").strip()

    # Persistence: rediscover the active set (incl. the mutated and patch parts) from S3 refs.
    node.restart_clickhouse()

    assert int(node.query("SELECT count() FROM cas_mut")) == count_before
    assert int(node.query("SELECT sum(v) FROM cas_mut")) == sum_before
    assert node.query("SELECT sum(cityHash64(id, v, s)) FROM cas_mut").strip() == digest_before

    node.query("DROP TABLE cas_mut SYNC")
    assert (
        node.query(
            "SELECT count() FROM system.tables WHERE database = currentDatabase() AND name = 'cas_mut'"
        ).strip()
        == "0"
    )


def test_missing_blob_is_reported():
    """A part file whose blob the store lost fails the query and leaves one `BlobRead` row naming the blob.

    The test deletes the object in the store behind the disk's back; a store that loses an acknowledged object is
    what the row is for. The disk has no filesystem cache, so the next `SELECT` goes to the store.
    """
    node = cluster.instances["node"]
    node.query("DROP TABLE IF EXISTS t_blob_lost SYNC")
    node.query(
        "CREATE TABLE t_blob_lost (id UInt64, data String) ENGINE = MergeTree ORDER BY id "
        "SETTINGS storage_policy = 'cas_s3_blob_lost', min_bytes_for_wide_part = 0, min_rows_for_wide_part = 0"
    )
    try:
        node.query("INSERT INTO t_blob_lost SELECT number, randomPrintableASCII(100) FROM numbers(20000)")
        assert int(node.query("SELECT count() FROM t_blob_lost WHERE cityHash64(data) != 0")) == 20000

        node.query("SYSTEM FLUSH LOGS cas_log")
        # A `BlobWrite` row carries only the hash; the manifest row lists the blob of each file.
        blob_hash = node.query(
            "SELECT files.blob_hash[indexOf(files.name, 'data.bin')] FROM system.cas_log "
            "WHERE disk_name = 'disk_cas_s3_blob_lost' AND event_type = 'ManifestWrite' AND has(files.name, 'data.bin')"
        ).strip()
        assert blob_hash.startswith("ch128:"), blob_hash
        digest = blob_hash.split(":")[1]

        client = cluster.rustfs_client
        stored = [
            obj.object_name
            for obj in client.list_objects(cluster.rustfs_bucket, prefix="cas_blob_lost/", recursive=True)
            if obj.object_name.endswith(digest)
        ]
        assert len(stored) == 1, (digest, stored)
        client.remove_object(cluster.rustfs_bucket, stored[0])

        absent_before = int(
            node.query("SELECT value FROM system.events WHERE event = 'CASBlobReadAbsent'").strip() or 0
        )
        error = node.query_and_get_error("SELECT sum(cityHash64(data)) FROM t_blob_lost")
        assert "NoSuchKey" in error or "does not exist" in error, error

        node.query("SYSTEM FLUSH LOGS cas_log")
        rows = node.query(
            "SELECT blob_hash, object_key, error FROM system.cas_log "
            "WHERE disk_name = 'disk_cas_s3_blob_lost' AND event_type = 'BlobRead' "
            "AND status = 'Failed' AND reason = 'ObjectAbsent' FORMAT TSV"
        ).strip().split("\n")
        assert len(rows) == 1, rows
        row_hash, row_key = rows[0].split("\t")[:2]
        assert row_hash == blob_hash, (rows, blob_hash)
        assert stored[0].endswith(row_key), (row_key, stored)
        absent_after = int(node.query("SELECT value FROM system.events WHERE event = 'CASBlobReadAbsent'"))
        assert absent_after - absent_before >= 1, (absent_before, absent_after)
    finally:
        node.query("DROP TABLE IF EXISTS t_blob_lost SYNC")
