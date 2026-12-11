import os

import pytest

from helpers.cluster import ClickHouseCluster

# Tests that `SYSTEM RELOAD CONFIG` accepts the same forms of `object_storage_identity_cache_size` as the startup,
# including a size with a suffix such as `32Mi`, both when it resizes the cache and when it creates it after a
# reload to 0.

cluster = ClickHouseCluster(__file__)
node = cluster.add_instance("node", main_configs=["configs/size_32mi.xml"])

SCRIPT_DIR = os.path.dirname(os.path.realpath(__file__))
CONFIG_DIR = os.path.join(SCRIPT_DIR, "configs")

SERVER_SETTING_QUERY = """
SELECT value, changeable_without_restart
FROM system.server_settings
WHERE name = 'object_storage_identity_cache_size'
"""


@pytest.fixture(scope="module")
def start_cluster():
    try:
        cluster.start()
        yield cluster
    finally:
        cluster.shutdown()


def reload_with(config_name):
    node.copy_file_to_container(
        os.path.join(CONFIG_DIR, config_name),
        "/etc/clickhouse-server/config.d/size_32mi.xml",
    )
    node.query("SYSTEM RELOAD CONFIG")


def test_reload_accepts_size_suffix(start_cluster):
    assert node.query(SERVER_SETTING_QUERY) == "33554432\tYes\n"

    # A reload to 0 drops the cache.
    reload_with("size_0.xml")
    assert node.query(SERVER_SETTING_QUERY) == "0\tYes\n"

    # A reload with a suffix creates the cache again.
    reload_with("size_16mi.xml")
    assert node.query(SERVER_SETTING_QUERY) == "16777216\tYes\n"

    # A reload with a suffix resizes the existing cache.
    reload_with("size_32mi.xml")
    assert node.query(SERVER_SETTING_QUERY) == "33554432\tYes\n"
