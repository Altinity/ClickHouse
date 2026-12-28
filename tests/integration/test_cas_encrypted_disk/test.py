import pytest

from helpers.cluster import ClickHouseCluster

cluster = ClickHouseCluster(__file__)
node = cluster.add_instance(
    "node",
    main_configs=["configs/storage.xml"],
    with_rustfs=True,
)

TABLE = "encrypted_cas_insert"
INSERT = f"INSERT INTO {TABLE} SELECT number, toString(number) FROM numbers(1000)"


@pytest.fixture(scope="module", autouse=True)
def start_cluster():
    try:
        cluster.start()
        yield cluster
    finally:
        cluster.shutdown()


@pytest.fixture(autouse=True)
def cleanup_table(start_cluster):
    try:
        yield
    finally:
        node.query(f"DROP TABLE IF EXISTS {TABLE} SYNC")


def create_table(policy):
    node.query(
        f"""
        CREATE TABLE {TABLE} (id UInt64, data String)
        ENGINE = MergeTree
        ORDER BY id
        SETTINGS storage_policy = '{policy}',
                 min_bytes_for_wide_part = 0,
                 min_rows_for_wide_part = 0,
                 min_bytes_for_full_part_storage = 0,
                 min_rows_for_full_part_storage = 0,
                 min_level_for_full_part_storage = 0
        """
    )


def test_create_table_on_inline_encrypted_cas_disk_is_rejected():
    error = node.query_and_get_error(
        f"""
        CREATE TABLE {TABLE} (id UInt64, data String)
        ENGINE = MergeTree
        ORDER BY id
        SETTINGS disk = disk(
            type = encrypted,
            disk = disk(
                type = object_storage,
                object_storage_type = s3,
                metadata_type = cas,
                cas_server_root_id = 'itest-cas-encrypted-inline',
                endpoint = 'http://rustfs1:11121/test/cas_encrypted_inline/',
                access_key_id = 'clickhouse',
                secret_access_key = 'clickhouse'
            ),
            key = '1234567812345678',
            path = 'encrypted/'
        )
        """
    )

    assert "NOT_IMPLEMENTED" in error, error
    assert "Encrypted disk cannot wrap a content-addressed disk" in error, error
    assert (
        node.query(
            f"SELECT count() FROM system.tables "
            f"WHERE database = currentDatabase() AND name = '{TABLE}'"
        )
        == "0\n"
    )


@pytest.mark.parametrize("policy", ["cas", "s3_encrypted"])
def test_insert_into_supported_disk(policy):
    create_table(policy)

    node.query(INSERT)

    assert node.query(
        f"SELECT count(), sum(id), countIf(data != toString(id)) FROM {TABLE}"
    ) == "1000\t499500\t0\n"
    assert node.query(
        f"SELECT DISTINCT disk_name FROM system.parts "
        f"WHERE database = currentDatabase() AND table = '{TABLE}' AND active"
    ) == f"disk_{policy}\n"
