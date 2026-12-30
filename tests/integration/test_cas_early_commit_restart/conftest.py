import pytest

from helpers.cluster import ClickHouseCluster


@pytest.fixture(scope="module")
def node(request):
    cluster = ClickHouseCluster(request.module.__file__)
    instance = cluster.add_instance(
        "node1",
        main_configs=["configs/storage_conf.xml", "configs/server_root_id_node1.xml"],
        with_rustfs=True,
        with_zookeeper=True,
        with_remote_database_disk=False,
    )
    try:
        cluster.start()
        yield instance
    finally:
        cluster.shutdown()
