import json
import time

import pytest

from helpers.cluster import ClickHouseCluster

cluster = ClickHouseCluster(__file__)

EVENTS = (
    "CASAdoptedBlobs",
    "CASAdoptedBytesServerSide",
    "CASAdoptedBytesThroughServer",
    "CASBlobBodyPutAvoided",
    "S3UploadPartCopy",
    "ReadBufferFromS3Bytes",
)
ROWS = 400000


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


def events(node):
    rows = node.query(
        "SELECT event, value FROM system.events WHERE event IN ({}) FORMAT TSV".format(
            ", ".join("'{}'".format(e) for e in EVENTS)
        )
    )
    values = {e: 0 for e in EVENTS}
    for row in rows.splitlines():
        name, value = row.split("\t")
        values[name] = int(value)
    return values


def delta(before, after):
    return {e: after[e] - before[e] for e in EVENTS}


def create_table(node, name, policy):
    node.query(f"DROP TABLE IF EXISTS {name} SYNC")
    node.query(
        f"""
        CREATE TABLE {name} (id UInt64, ts Date DEFAULT toDate('2026-01-15'), a UInt64, s String)
        ENGINE = MergeTree PARTITION BY toYYYYMM(ts) ORDER BY id
        SETTINGS storage_policy = '{policy}', old_parts_lifetime = 1, min_bytes_for_wide_part = 0
        """
    )
    node.query(
        f"INSERT INTO {name} (id, a, s) SELECT number, rand64(), randomPrintableASCII(200) FROM numbers({ROWS})"
    )
    node.query(f"OPTIMIZE TABLE {name} FINAL")


def fingerprint(node, name):
    return node.query(
        f"SELECT count(), sum(id), sum(a), sum(cityHash64(s)) FROM {name}"
    )


def move(node, name, disk):
    before = events(node)
    node.query(f"ALTER TABLE {name} MOVE PARTITION 202601 TO DISK '{disk}'")
    return delta(before, events(node))


def assert_clean_fsck(node, disk):
    out = node.query(f"SYSTEM CAS FSCK {disk}", settings={"default_format": "JSONEachRow"})
    for line in out.splitlines():
        row = json.loads(line)
        for key, value in row.items():
            if key.startswith("FSCK_HARD_FINDINGS"):
                assert not value, f"{key}={value}"


def plain_objects(prefix):
    return list(cluster.rustfs_client.list_objects("test", prefix=prefix, recursive=True))


def test_move_adopts_blobs_and_keeps_data():
    node = cluster.instances["node"]
    create_table(node, "adopt_on", "plain_then_adopt")
    expected = fingerprint(node, "adopt_on")

    d = move(node, "adopt_on", "disk_cas_adopt")

    assert fingerprint(node, "adopt_on") == expected
    assert d["CASAdoptedBlobs"] > 0
    assert d["S3UploadPartCopy"] > 0
    assert d["CASAdoptedBytesServerSide"] > 0
    assert d["CASAdoptedBytesServerSide"] > d["CASAdoptedBytesThroughServer"]
    assert node.query(
        "SELECT disk_name FROM system.parts WHERE table = 'adopt_on' AND active GROUP BY disk_name"
    ) == "disk_cas_adopt\n"
    assert node.query("CHECK TABLE adopt_on SETTINGS check_query_single_value_result = 1") == "1\n"
    assert_clean_fsck(node, "disk_cas_adopt")


def test_source_objects_are_removed_after_move():
    node = cluster.instances["node"]
    create_table(node, "adopt_cleanup", "plain_then_adopt")
    move(node, "adopt_cleanup", "disk_cas_adopt")
    node.query("DROP TABLE adopt_cleanup SYNC")
    deadline = time.time() + 60
    while time.time() < deadline:
        node.query("SYSTEM FLUSH LOGS")
        if not [o for o in plain_objects("plain_data/") if o.size and o.size > 1024 * 1024]:
            return
        time.sleep(1)
    pytest.fail("large source objects are still present under plain_data/")


def test_identical_content_is_deduplicated_on_second_move():
    node = cluster.instances["node"]
    create_table(node, "dedup_a", "plain_then_adopt")
    node.query(
        "CREATE TABLE dedup_b AS dedup_a ENGINE = MergeTree PARTITION BY toYYYYMM(ts) ORDER BY id "
        "SETTINGS storage_policy = 'plain_then_adopt', min_bytes_for_wide_part = 0"
    )
    node.query("INSERT INTO dedup_b SELECT * FROM dedup_a")
    node.query("OPTIMIZE TABLE dedup_b FINAL")
    first = move(node, "dedup_a", "disk_cas_adopt")
    assert first["S3UploadPartCopy"] > 0

    second = move(node, "dedup_b", "disk_cas_adopt")
    assert second["S3UploadPartCopy"] == 0
    assert second["CASBlobBodyPutAvoided"] > 0
    assert node.query("CHECK TABLE dedup_b SETTINGS check_query_single_value_result = 1") == "1\n"


def test_setting_off_streams_the_part():
    node = cluster.instances["node"]
    create_table(node, "adopt_off", "plain_then_off")
    expected = fingerprint(node, "adopt_off")
    d = move(node, "adopt_off", "disk_cas_off")
    assert fingerprint(node, "adopt_off") == expected
    assert d["CASAdoptedBlobs"] == 0
    assert d["S3UploadPartCopy"] == 0
    assert node.query("CHECK TABLE adopt_off SETTINGS check_query_single_value_result = 1") == "1\n"


def test_non_cityhash_pool_streams_the_part():
    node = cluster.instances["node"]
    create_table(node, "adopt_xxh3", "plain_then_xxh3")
    expected = fingerprint(node, "adopt_xxh3")
    d = move(node, "adopt_xxh3", "disk_cas_xxh3")
    assert fingerprint(node, "adopt_xxh3") == expected
    assert d["CASAdoptedBlobs"] == 0
    assert node.query("CHECK TABLE adopt_xxh3 SETTINGS check_query_single_value_result = 1") == "1\n"


def test_mutation_and_merge_after_move():
    node = cluster.instances["node"]
    create_table(node, "adopt_mut", "plain_then_adopt")
    move(node, "adopt_mut", "disk_cas_adopt")
    node.query("ALTER TABLE adopt_mut UPDATE a = a + 1 WHERE 1 SETTINGS mutations_sync = 2")
    node.query("INSERT INTO adopt_mut (id, a, s) VALUES (1000000, 1, 'x')")
    node.query("OPTIMIZE TABLE adopt_mut FINAL")
    assert node.query("SELECT count() FROM adopt_mut") == f"{ROWS + 1}\n"
    assert node.query("CHECK TABLE adopt_mut SETTINGS check_query_single_value_result = 1") == "1\n"
    assert_clean_fsck(node, "disk_cas_adopt")
