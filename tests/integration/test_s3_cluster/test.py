import csv
import logging
import os
import shutil
import threading
import time
import urllib.error
import urllib.request
import uuid

import pytest

from helpers.client import QueryRuntimeException
from helpers.cluster import ClickHouseCluster
from helpers.config_cluster import minio_access_key, minio_secret_key
from helpers.mock_servers import start_mock_servers
from helpers.test_tools import TSV
from helpers.utility import random_string

logging.getLogger().setLevel(logging.INFO)
logging.getLogger().addHandler(logging.StreamHandler())

SCRIPT_DIR = os.path.dirname(os.path.realpath(__file__))

# Base CSV files committed to git. Immutable on disk, safe to read concurrently.
S3_BASE_FILES = [
    "data/clickhouse/part1.csv",
    "data/clickhouse/part123.csv",
    "data/database/part2.csv",
    "data/database/partition675.csv",
    "data/graceful/part0.csv",
    "data/graceful/part1.csv",
    "data/graceful/part2.csv",
    "data/graceful/part3.csv",
    "data/graceful/part4.csv",
    "data/graceful/part5.csv",
    "data/graceful/part6.csv",
    "data/graceful/part7.csv",
    "data/graceful/part8.csv",
    "data/graceful/part9.csv",
    "data/graceful/partA.csv",
    "data/graceful/partB.csv",
    "data/graceful/partC.csv",
    "data/graceful/partD.csv",
    "data/graceful/partE.csv",
    "data/graceful/partF.csv",
]


def _generated_host_dir():
    """Per-xdist-worker host directory for the dynamically generated CSV files.

    Concurrent xdist workers running this module (especially under
    `--dist=each`, used by the targeted/flaky integration jobs) all execute
    this fixture in parallel. Their MinIO containers are isolated by
    `ClickHouseCluster` (it appends `PYTEST_XDIST_WORKER` to `project_name`),
    but the host filesystem path is not. With a shared host directory, one
    worker's teardown (`shutil.rmtree(...)`) deletes files while another
    worker is still uploading them, producing setup-phase
    `FileNotFoundError` on `data/generated/file_*.csv` and failing every
    test in the module via fixture error.

    The MinIO bucket key for tests stays `data/generated/file_N.csv` (each
    worker uploads to its own MinIO instance); only the host write/read path
    is scoped per worker.
    """
    worker_id = os.environ.get("PYTEST_XDIST_WORKER", "")
    suffix = f"_{worker_id}" if worker_id else ""
    return os.path.join(SCRIPT_DIR, f"data/generated{suffix}")


def create_buckets_s3(cluster):
    minio = cluster.minio_client

    host_dir = _generated_host_dir()
    os.makedirs(host_dir, exist_ok=True)

    files_to_upload = []  # list of (bucket_object_key, host_file_path)

    # Base files: committed in git, read from the shared SCRIPT_DIR location.
    for relative_path in S3_BASE_FILES:
        files_to_upload.append(
            (relative_path, os.path.join(SCRIPT_DIR, relative_path))
        )

    # Generated files: written into a per-worker host directory but uploaded
    # to MinIO under the canonical `data/generated/` prefix that tests query.
    for file_number in range(100):
        bucket_object_key = f"data/generated/file_{file_number}.csv"
        host_path = os.path.join(host_dir, f"file_{file_number}.csv")
        with open(host_path, "w+", encoding="utf-8") as f:
            # a String, b UInt64
            data = []

            # Make all files a bit different
            for number in range(100 + file_number):
                data.append(
                    ["str_" + str(number + file_number) * 10, number + file_number]
                )

            writer = csv.writer(f)
            writer.writerows(data)
        files_to_upload.append((bucket_object_key, host_path))

    for bucket_object_key, host_path in files_to_upload:
        minio.fput_object(
            bucket_name=cluster.minio_bucket,
            object_name=bucket_object_key,
            file_path=host_path,
        )
    for obj in minio.list_objects(cluster.minio_bucket, recursive=True):
        print(obj.object_name)


def run_s3_mocks(started_cluster):
    script_dir = os.path.join(os.path.dirname(__file__), "s3_mocks")
    start_mock_servers(
        started_cluster,
        script_dir,
        [
            ("s3_mock.py", "resolver", "8080"),
        ],
    )


@pytest.fixture(scope="module")
def started_cluster():
    cluster = None
    try:
        cluster = ClickHouseCluster(__file__)
        cluster.add_instance(
            "s0_0_0",
            main_configs=["configs/cluster.xml", "configs/named_collections.xml"],
            user_configs=["configs/users.xml"],
            macros={"replica": "node1", "shard": "shard1"},
            with_minio=True,
            with_zookeeper=True,
            stay_alive=True,
        )
        cluster.add_instance(
            "s0_0_1",
            main_configs=["configs/cluster.xml", "configs/named_collections.xml"],
            user_configs=["configs/users.xml"],
            macros={"replica": "replica2", "shard": "shard1"},
            with_zookeeper=True,
            stay_alive=True,
        )
        cluster.add_instance(
            "s0_1_0",
            main_configs=["configs/cluster.xml", "configs/named_collections.xml"],
            user_configs=["configs/users.xml"],
            macros={"replica": "replica1", "shard": "shard2"},
            with_zookeeper=True,
            stay_alive=True,
        )
        cluster.add_instance(
            "c2.s0_0_0",
            main_configs=["configs/cluster.xml", "configs/named_collections.xml", "configs/hidden_clusters.xml"],
            user_configs=["configs/users.xml"],
            macros={"replica": "replica1", "shard": "shard1"},
            with_zookeeper=True,
            stay_alive=True,
        )
        cluster.add_instance(
            "c2.s0_0_1",
            main_configs=["configs/cluster.xml", "configs/named_collections.xml", "configs/hidden_clusters.xml"],
            user_configs=["configs/users.xml"],
            # Must be unique per instance: the database disk prefix is .../test-{shard}|{replica}
            macros={"replica": "replica2_c2", "shard": "shard1"},
            with_zookeeper=True,
            stay_alive=True,
        )

        logging.info("Starting cluster...")
        cluster.start()
        logging.info("Cluster started")

        create_buckets_s3(cluster)

        run_s3_mocks(cluster)

        yield cluster
    finally:
        # Only this worker's directory; never touches other workers' data.
        shutil.rmtree(_generated_host_dir(), ignore_errors=True)
        if cluster is not None:
            cluster.shutdown()


def test_select_all(started_cluster):
    node = started_cluster.instances["s0_0_0"]
    pure_s3 = node.query(
        f"""
    SELECT * from s3(
        'http://minio1:9001/root/data/{{clickhouse,database}}/*',
        'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
    ORDER BY (name, value, polygon)"""
    )
    # print(pure_s3)
    s3_distributed = node.query(
        f"""
    SELECT * from s3Cluster(
        'cluster_simple',
        'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') ORDER BY (name, value, polygon)"""
    )
    # print(s3_distributed)

    assert TSV(pure_s3) == TSV(s3_distributed)


def test_count(started_cluster):
    node = started_cluster.instances["s0_0_0"]
    pure_s3 = node.query(
        f"""
    SELECT count(*) from s3(
        'http://minio1:9001/root/data/{{clickhouse,database}}/*',
        'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')"""
    )
    # print(pure_s3)
    s3_distributed = node.query(
        f"""
    SELECT count(*) from s3Cluster(
        'cluster_simple', 'http://minio1:9001/root/data/{{clickhouse,database}}/*',
        'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')"""
    )
    # print(s3_distributed)

    assert TSV(pure_s3) == TSV(s3_distributed)


def test_count_macro(started_cluster):
    node = started_cluster.instances["s0_0_0"]

    s3_macro = node.query(
        f"""
    SELECT count(*) from s3Cluster(
        '{{default_cluster_macro}}', 'http://minio1:9001/root/data/{{clickhouse,database}}/*',
        'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')"""
    )
    # print(s3_distributed)
    s3_distributed = node.query(
        f"""
    SELECT count(*) from s3Cluster(
        'cluster_simple', 'http://minio1:9001/root/data/{{clickhouse,database}}/*',
        'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')"""
    )
    # print(s3_distributed)

    assert TSV(s3_macro) == TSV(s3_distributed)


def test_union_all(started_cluster):
    node = started_cluster.instances["s0_0_0"]
    pure_s3 = node.query(
        f"""
    SELECT * FROM
    (
        SELECT * from s3(
            'http://minio1:9001/root/data/{{clickhouse,database}}/*',
            'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
        UNION ALL
        SELECT * from s3(
            'http://minio1:9001/root/data/{{clickhouse,database}}/*',
            'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
    )
    ORDER BY (name, value, polygon)
    """
    )
    # print(pure_s3)
    s3_distributed = node.query(
        f"""
    SELECT * FROM
    (
        SELECT * from s3Cluster(
            'cluster_simple',
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
        UNION ALL
        SELECT * from s3Cluster(
            'cluster_simple',
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
    )
    ORDER BY (name, value, polygon)
    """
    )
    # print(s3_distributed)

    assert TSV(pure_s3) == TSV(s3_distributed)


def test_wrong_cluster(started_cluster):
    node = started_cluster.instances["s0_0_0"]
    error = node.query_and_get_error(
        f"""
    SELECT count(*) from s3Cluster(
        'non_existent_cluster',
        'http://minio1:9001/root/data/{{clickhouse,database}}/*',
        'minio', '{minio_secret_key}', 'CSV', 'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
    UNION ALL
    SELECT count(*) from s3Cluster(
        'non_existent_cluster',
        'http://minio1:9001/root/data/{{clickhouse,database}}/*',
        'minio', '{minio_secret_key}', 'CSV', 'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
    """
    )

    assert "not found" in error

    error = node.query_and_get_error(
        f"""
    SELECT count(*) from s3(
        'http://minio1:9001/root/data/{{clickhouse,database}}/*',
        'minio', '{minio_secret_key}', 'CSV', 'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
    UNION ALL
    SELECT count(*) from s3(
        'http://minio1:9001/root/data/{{clickhouse,database}}/*',
        'minio', '{minio_secret_key}', 'CSV', 'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
    SETTINGS object_storage_cluster = 'non_existing_cluster'
    """
    )

    assert "not found" in error


def test_object_storage_cluster_fallback_to_local_if_empty(started_cluster):
    node = started_cluster.instances["s0_0_0"]

    pure_s3 = node.query(
        f"""
    SELECT count(*) from s3(
        'http://minio1:9001/root/data/{{clickhouse,database}}/*',
        'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')"""
    )

    fallback_s3 = node.query(
        f"""
    SELECT count(*) from s3(
        'http://minio1:9001/root/data/{{clickhouse,database}}/*',
        'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
    SETTINGS object_storage_cluster = 'non_existing_cluster', object_storage_cluster_fallback_to_local_if_empty = 1
    """
    )

    assert TSV(pure_s3) == TSV(fallback_s3)

    pure_sum = node.query(
        f"""
    SELECT sum(value) from s3(
        'http://minio1:9001/root/data/{{clickhouse,database}}/*',
        'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')"""
    )

    fallback_sum = node.query(
        f"""
    SELECT sum(value) from s3(
        'http://minio1:9001/root/data/{{clickhouse,database}}/*',
        'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
    SETTINGS object_storage_cluster = 'non_existing_cluster', object_storage_cluster_fallback_to_local_if_empty = 1
    """
    )

    assert TSV(pure_sum) == TSV(fallback_sum)

    # Asymmetric OSC: cluster name exists only on the remote initiator nodes (hidden_clusters.xml).
    # Initiator must send plain s3() with object_storage_cluster as a query setting (not s3Cluster),
    # so the remote can resolve the swarm even though the local node does not know that cluster.
    query_id = uuid.uuid4().hex
    result = node.query(
        f"""
        SELECT * from s3(
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') ORDER BY (name, value, polygon)
        SETTINGS
            object_storage_remote_initiator=1,
            object_storage_cluster='hidden_cluster_with_username_and_password',
            object_storage_remote_initiator_cluster='cluster_with_dots',
            object_storage_cluster_fallback_to_local_if_empty=1
        """,
        query_id=query_id,
    )

    assert result is not None

    node.query("SYSTEM FLUSH LOGS ON CLUSTER 'cluster_all'")
    queries = node.query(
        f"""
        SELECT count()
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
            FORMAT TSV
        """
    ).splitlines()

    # initial node + remote initiator + 2 subqueries on replicas
    assert queries == ["4"]

    pure_count = node.query(
        f"""
    SELECT count(*) from s3(
        'http://minio1:9001/root/data/{{clickhouse,database}}/*',
        'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')"""
    )

    query_id = uuid.uuid4().hex
    remote_initiator_count = node.query(
        f"""
    SELECT count(*) from s3(
        'http://minio1:9001/root/data/{{clickhouse,database}}/*',
        'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
    SETTINGS
        object_storage_remote_initiator=1,
        object_storage_cluster='non_existing_cluster',
        object_storage_remote_initiator_cluster='cluster_with_dots_and_user',
        object_storage_cluster_fallback_to_local_if_empty=1
    """,
        query_id=query_id,
    )

    assert TSV(pure_count) == TSV(remote_initiator_count)

    node.query("SYSTEM FLUSH LOGS ON CLUSTER 'cluster_all'")
    queries = node.query(
        f"""
        SELECT count()
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
            FORMAT TSV
        """
    ).splitlines()

    # initial node + remote initiator.
    # object_storage_cluster is not exist on remote initiator, so it will not be able to run subqueries on replicas.
    assert queries == ["2"]

    query_id = uuid.uuid4().hex
    result = node.query(
        f"""
        SELECT * from s3(
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') ORDER BY (name, value, polygon)
        SETTINGS
            object_storage_remote_initiator=1,
            object_storage_cluster='non_existing_cluster',
            object_storage_remote_initiator_cluster='cluster_with_dots',
            object_storage_cluster_fallback_to_local_if_empty=1
        """,
        query_id=query_id,
    )

    assert result is not None

    node.query("SYSTEM FLUSH LOGS ON CLUSTER 'cluster_all'")
    queries = node.query(
        f"""
        SELECT count()
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
            FORMAT TSV
        """
    ).splitlines()

    # initial node + remote initiator.
    assert queries == ["2"]

    # Without fallback, unknown OSC + RI-cluster still errors on remote (table function).
    error = node.query_and_get_error(
        f"""
        SELECT count(*) from s3(
            'http://minio1:9001/root/data/{{clickhouse,database}}/*',
            'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
        SETTINGS
            object_storage_remote_initiator=1,
            object_storage_cluster='non_existing_cluster',
            object_storage_remote_initiator_cluster='cluster_with_dots'
        """
    )
    assert "not found" in error or "CLUSTER_DOESNT_EXIST" in error or "doesn't exist" in error.lower()

    # A missing remote-initiator cluster must not be masked by local OSC fallback.
    error = node.query_and_get_error(
        f"""
        SELECT count(*) from s3(
            'http://minio1:9001/root/data/{{clickhouse,database}}/*',
            'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
        SETTINGS
            object_storage_remote_initiator=1,
            object_storage_cluster='cluster_remote',
            object_storage_remote_initiator_cluster='non_existing_remote_initiator_cluster',
            object_storage_cluster_fallback_to_local_if_empty=1
        """
    )
    assert "not found" in error or "CLUSTER_DOESNT_EXIST" in error or "doesn't exist" in error.lower()

    # Empty OSC + RI without RI-cluster must keep BAD_ARGUMENTS even with fallback enabled.
    error = node.query_and_get_error(
        f"""
        SELECT count(*) from s3(
            'http://minio1:9001/root/data/{{clickhouse,database}}/*',
            'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
        SETTINGS
            object_storage_remote_initiator=1,
            object_storage_cluster_fallback_to_local_if_empty=1
        """
    )
    assert "BAD_ARGUMENTS" in error or "object_storage_remote_initiator" in error

    # Case 1 for ENGINE: unknown OSC in table SETTINGS + fallback -> local.
    node.query("DROP TABLE IF EXISTS engine_osc_fallback")
    node.query(
        f"""
        CREATE TABLE engine_osc_fallback
            (name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64))))
            ENGINE=S3('http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV')
            SETTINGS object_storage_cluster='non_existing_cluster'
        """
    )
    error = node.query_and_get_error("SELECT count(*) FROM engine_osc_fallback")
    assert "not found" in error or "CLUSTER_DOESNT_EXIST" in error or "doesn't exist" in error.lower()

    engine_fallback_count = node.query(
        """
        SELECT count(*) FROM engine_osc_fallback
        SETTINGS object_storage_cluster_fallback_to_local_if_empty=1
        """
    )
    assert TSV(pure_count) == TSV(engine_fallback_count)

    # Case 2 for ENGINE: unknown OSC + RI without RI-cluster + fallback -> local.
    engine_case2_count = node.query(
        """
        SELECT count(*) FROM engine_osc_fallback
        SETTINGS
            object_storage_remote_initiator=1,
            object_storage_cluster_fallback_to_local_if_empty=1
        """
    )
    assert TSV(pure_count) == TSV(engine_case2_count)

    # ENGINE empty OSC + RI without RI-cluster + fallback must keep BAD_ARGUMENTS.
    node.query("DROP TABLE IF EXISTS engine_no_osc_ri")
    node.query(
        f"""
        CREATE TABLE engine_no_osc_ri
            (name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64))))
            ENGINE=S3('http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV')
        """
    )
    error = node.query_and_get_error(
        """
        SELECT count(*) FROM engine_no_osc_ri
        SETTINGS
            object_storage_remote_initiator=1,
            object_storage_cluster_fallback_to_local_if_empty=1
        """
    )
    assert "BAD_ARGUMENTS" in error or "object_storage_remote_initiator" in error
    node.query("DROP TABLE IF EXISTS engine_no_osc_ri")

    # Case 3-like for ENGINE: unknown OSC + RI-cluster + fallback -> pure send, remote local.
    query_id = uuid.uuid4().hex
    engine_case3_count = node.query(
        """
        SELECT count(*) FROM engine_osc_fallback
        SETTINGS
            object_storage_remote_initiator=1,
            object_storage_remote_initiator_cluster='cluster_with_dots',
            object_storage_cluster_fallback_to_local_if_empty=1
        """,
        query_id=query_id,
    )
    assert TSV(pure_count) == TSV(engine_case3_count)

    node.query("SYSTEM FLUSH LOGS ON CLUSTER 'cluster_all'")
    queries = node.query(
        f"""
        SELECT count()
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
            FORMAT TSV
        """
    ).splitlines()
    # initial node + remote initiator (remote cannot distribute: OSC unknown, fallback local)
    assert queries == ["2"]

    # Without fallback, ENGINE unknown OSC + RI-cluster still errors on remote.
    error = node.query_and_get_error(
        """
        SELECT count(*) FROM engine_osc_fallback
        SETTINGS
            object_storage_remote_initiator=1,
            object_storage_remote_initiator_cluster='cluster_with_dots'
        """
    )
    assert "not found" in error or "CLUSTER_DOESNT_EXIST" in error or "doesn't exist" in error.lower()

    node.query("DROP TABLE IF EXISTS engine_osc_fallback")


def test_ambiguous_join(started_cluster):
    node = started_cluster.instances["s0_0_0"]
    result = node.query(
        f"""
    SELECT l.name, r.value from s3Cluster(
        'cluster_simple',
        'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') as l
    JOIN s3Cluster(
        'cluster_simple',
        'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') as r
    ON l.name = r.name
    """
    )
    assert "AMBIGUOUS_COLUMN_NAME" not in result

    result = node.query(
        f"""
    SELECT l.name, r.value from s3(
        'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') as l
    JOIN s3(
        'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') as r
    ON l.name = r.name
    SETTINGS object_storage_cluster = 'cluster_simple'
    """
    )
    assert "AMBIGUOUS_COLUMN_NAME" not in result


def test_skip_unavailable_shards(started_cluster):
    node = started_cluster.instances["s0_0_0"]
    result = node.query(
        f"""
    SELECT count(*) from s3Cluster(
        'cluster_non_existent_port',
        'http://minio1:9001/root/data/clickhouse/part1.csv',
        'minio', '{minio_secret_key}', 'CSV', 'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
    SETTINGS skip_unavailable_shards = 1
    """
    )

    assert result == "10\n"

    result = node.query(
        f"""
    SELECT count(*) from s3(
        'http://minio1:9001/root/data/clickhouse/part1.csv',
        'minio', '{minio_secret_key}', 'CSV', 'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
    SETTINGS skip_unavailable_shards = 1, object_storage_cluster = 'cluster_non_existent_port'
    """
    )

    assert result == "10\n"


def test_unset_skip_unavailable_shards(started_cluster):
    # Although skip_unavailable_shards is not set, cluster table functions should always skip unavailable shards.
    node = started_cluster.instances["s0_0_0"]
    result = node.query(
        f"""
    SELECT count(*) from s3Cluster(
        'cluster_non_existent_port',
        'http://minio1:9001/root/data/clickhouse/part1.csv',
        'minio', '{minio_secret_key}', 'CSV', 'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
    """
    )

    assert result == "10\n"

    result = node.query(
        f"""
    SELECT count(*) from s3(
        'http://minio1:9001/root/data/clickhouse/part1.csv',
        'minio', '{minio_secret_key}', 'CSV', 'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
    SETTINGS object_storage_cluster = 'cluster_non_existent_port'
    """
    )

    assert result == "10\n"


def test_distributed_insert_select_with_replicated(started_cluster):
    first_replica_first_shard = started_cluster.instances["s0_0_0"]
    second_replica_first_shard = started_cluster.instances["s0_0_1"]

    first_replica_first_shard.query(
        """DROP TABLE IF EXISTS insert_select_replicated_local ON CLUSTER 'first_shard' SYNC;"""
    )

    first_replica_first_shard.query(
        """
    CREATE TABLE insert_select_replicated_local ON CLUSTER 'first_shard' (a String, b UInt64)
    ENGINE=ReplicatedMergeTree('/clickhouse/tables/{shard}/insert_select_with_replicated', '{replica}')
    ORDER BY (a, b);
        """
    )

    for replica in [first_replica_first_shard, second_replica_first_shard]:
        replica.query(
            """
            SYSTEM STOP FETCHES;
            """
        )
        replica.query(
            """
            SYSTEM STOP MERGES;
            """
        )

    first_replica_first_shard.query(
        f"""
    INSERT INTO insert_select_replicated_local SELECT * FROM s3Cluster(
        'first_shard',
        'http://minio1:9001/root/data/generated/*.csv', 'minio', '{minio_secret_key}', 'CSV','a String, b UInt64'
    ) SETTINGS parallel_distributed_insert_select=1;
        """
    )

    for replica in [first_replica_first_shard, second_replica_first_shard]:
        replica.query(
            """
            SYSTEM FLUSH LOGS;
            """
        )

    assert (
        int(
            second_replica_first_shard.query(
                """SELECT count(*) FROM system.query_log WHERE not is_initial_query and query ilike '%s3Cluster%';"""
            ).strip()
        )
        != 0
    )

    # Check whether we inserted at least something
    assert (
        int(
            second_replica_first_shard.query(
                """SELECT count(*) FROM insert_select_replicated_local;"""
            ).strip()
        )
        != 0
    )

    first_replica_first_shard.query(
        """DROP TABLE IF EXISTS insert_select_replicated_local ON CLUSTER 'first_shard' SYNC;"""
    )


def test_parallel_distributed_insert_select_with_schema_inference(started_cluster):
    node = started_cluster.instances["s0_0_0"]

    node.query(
        """DROP TABLE IF EXISTS parallel_insert_select ON CLUSTER 'first_shard' SYNC;"""
    )

    node.query(
        """
    CREATE TABLE parallel_insert_select ON CLUSTER 'first_shard' (a String, b UInt64)
    ENGINE=ReplicatedMergeTree('/clickhouse/tables/{shard}/test_parallel_distributed_insert_select_with_schema_inference', '{replica}')
    ORDER BY (a, b);
        """
    )

    node.query(
        f"""
    INSERT INTO parallel_insert_select SELECT * FROM s3Cluster(
        'first_shard',
        'http://minio1:9001/root/data/generated/*.csv', 'minio', '{minio_secret_key}', 'CSV'
    ) SETTINGS parallel_distributed_insert_select=1, use_structure_from_insertion_table_in_table_functions=0;
        """
    )

    node.query("SYSTEM SYNC REPLICA parallel_insert_select")

    actual_count = int(
        node.query(
            f"SELECT count() FROM s3('http://minio1:9001/root/data/generated/*.csv', 'minio', '{minio_secret_key}', 'CSV','a String, b UInt64')"
        )
    )

    count = int(node.query("SELECT count() FROM parallel_insert_select"))
    assert count == actual_count


def test_cluster_with_header(started_cluster):
    node = started_cluster.instances["s0_0_0"]
    assert (
        node.query(
            "SELECT * from s3('http://resolver:8080/bucket/key.csv', headers(MyCustomHeader = 'SomeValue'))"
        )
        == "SomeValue\n"
    )
    assert (
        node.query(
            "SELECT * from s3('http://resolver:8080/bucket/key.csv', headers(MyCustomHeader = 'SomeValue'), 'CSV')"
        )
        == "SomeValue\n"
    )
    assert (
        node.query(
            "SELECT * from s3Cluster('cluster_simple', 'http://resolver:8080/bucket/key.csv', headers(MyCustomHeader = 'SomeValue'))"
        )
        == "SomeValue\n"
    )
    assert (
        node.query(
            "SELECT * from s3Cluster('cluster_simple', 'http://resolver:8080/bucket/key.csv', headers(MyCustomHeader = 'SomeValue'), 'CSV')"
        )
        == "SomeValue\n"
    )


def test_cluster_with_named_collection(started_cluster):
    node = started_cluster.instances["s0_0_0"]

    pure_s3 = node.query("""SELECT * from s3(test_s3) ORDER BY (c1, c2, c3)""")

    s3_cluster = node.query(
        """SELECT * from s3Cluster(cluster_simple, test_s3) ORDER BY (c1, c2, c3)"""
    )

    assert TSV(pure_s3) == TSV(s3_cluster)

    s3_cluster = node.query(
        """SELECT * from s3Cluster(cluster_simple, test_s3, structure='auto') ORDER BY (c1, c2, c3)"""
    )

    assert TSV(pure_s3) == TSV(s3_cluster)


def test_cluster_format_detection(started_cluster):
    node = started_cluster.instances["s0_0_0"]

    expected_desc_result = node.query(
        f"desc s3('http://minio1:9001/root/data/generated/*', 'minio', '{minio_secret_key}', 'CSV')"
    )

    desc_result = node.query(
        f"desc s3('http://minio1:9001/root/data/generated/*', 'minio', '{minio_secret_key}')"
    )

    assert expected_desc_result == desc_result

    expected_result = node.query(
        f"SELECT * FROM s3('http://minio1:9001/root/data/generated/*', 'minio', '{minio_secret_key}', 'CSV', 'a String, b UInt64') order by a, b"
    )

    result = node.query(
        f"SELECT * FROM s3Cluster(cluster_simple, 'http://minio1:9001/root/data/generated/*', 'minio', '{minio_secret_key}') order by c1, c2"
    )

    assert result == expected_result

    result = node.query(
        f"SELECT * FROM s3Cluster(cluster_simple, 'http://minio1:9001/root/data/generated/*', 'minio', '{minio_secret_key}', auto, 'a String, b UInt64') order by a, b"
    )

    assert result == expected_result

    result = node.query(
        f"SELECT * FROM s3('http://minio1:9001/root/data/generated/*', 'minio', '{minio_secret_key}') order by c1, c2 SETTINGS object_storage_cluster = 'cluster_simple'"
    )

    assert result == expected_result

    result = node.query(
        f"SELECT * FROM s3('http://minio1:9001/root/data/generated/*', 'minio', '{minio_secret_key}', auto, 'a String, b UInt64') order by a, b SETTINGS object_storage_cluster = 'cluster_simple'"
    )

    assert result == expected_result


def test_cluster_default_expression(started_cluster):
    node = started_cluster.instances["s0_0_0"]

    node.query(
        f"insert into function s3('http://minio1:9001/root/data/data1', 'minio', '{minio_secret_key}', JSONEachRow) select 1 as id settings s3_truncate_on_insert=1"
    )
    node.query(
        f"insert into function s3('http://minio1:9001/root/data/data2', 'minio', '{minio_secret_key}', JSONEachRow) select * from numbers(0) settings s3_truncate_on_insert=1"
    )
    node.query(
        f"insert into function s3('http://minio1:9001/root/data/data3', 'minio', '{minio_secret_key}', JSONEachRow) select 2 as id settings s3_truncate_on_insert=1"
    )

    expected_result = node.query(
        f"SELECT * FROM s3('http://minio1:9001/root/data/data{{1,2,3}}', 'minio', '{minio_secret_key}', 'JSONEachRow', 'id UInt32, date Date DEFAULT 18262') order by id"
    )

    result = node.query(
        f"SELECT * FROM s3Cluster(cluster_simple, 'http://minio1:9001/root/data/data{{1,2,3}}', 'minio', '{minio_secret_key}', 'JSONEachRow', 'id UInt32, date Date DEFAULT 18262') order by id"
    )

    assert result == expected_result

    result = node.query(
        f"SELECT * FROM s3Cluster(cluster_simple, 'http://minio1:9001/root/data/data{{1,2,3}}', 'minio', '{minio_secret_key}', 'auto', 'id UInt32, date Date DEFAULT 18262') order by id"
    )

    assert result == expected_result

    result = node.query(
        f"SELECT * FROM s3Cluster(cluster_simple, 'http://minio1:9001/root/data/data{{1,2,3}}', 'minio', '{minio_secret_key}', 'JSONEachRow', 'id UInt32, date Date DEFAULT 18262', 'auto') order by id"
    )

    assert result == expected_result

    result = node.query(
        f"SELECT * FROM s3Cluster(cluster_simple, 'http://minio1:9001/root/data/data{{1,2,3}}', 'minio', '{minio_secret_key}', 'auto', 'id UInt32, date Date DEFAULT 18262', 'auto') order by id"
    )

    assert result == expected_result

    result = node.query(
        "SELECT * FROM s3Cluster(cluster_simple, test_s3_with_default) order by id"
    )

    assert result == expected_result

    result = node.query(
        f"SELECT * FROM s3('http://minio1:9001/root/data/data{{1,2,3}}', 'minio', '{minio_secret_key}', 'JSONEachRow', 'id UInt32, date Date DEFAULT 18262') order by id SETTINGS object_storage_cluster = 'cluster_simple'"
    )

    assert result == expected_result

    result = node.query(
        f"SELECT * FROM s3('http://minio1:9001/root/data/data{{1,2,3}}', 'minio', '{minio_secret_key}', 'auto', 'id UInt32, date Date DEFAULT 18262') order by id SETTINGS object_storage_cluster = 'cluster_simple'"
    )

    assert result == expected_result

    result = node.query(
        f"SELECT * FROM s3('http://minio1:9001/root/data/data{{1,2,3}}', 'minio', '{minio_secret_key}', 'JSONEachRow', 'id UInt32, date Date DEFAULT 18262', 'auto') order by id SETTINGS object_storage_cluster = 'cluster_simple'"
    )

    assert result == expected_result

    result = node.query(
        f"SELECT * FROM s3('http://minio1:9001/root/data/data{{1,2,3}}', 'minio', '{minio_secret_key}', 'auto', 'id UInt32, date Date DEFAULT 18262', 'auto') order by id SETTINGS object_storage_cluster = 'cluster_simple'"
    )

    assert result == expected_result

    result = node.query(
        "SELECT * FROM s3(test_s3_with_default) order by id SETTINGS object_storage_cluster = 'cluster_simple'"
    )

    assert result == expected_result


def test_distributed_s3_table_engine(started_cluster):
    node = started_cluster.instances["s0_0_0"]

    resp_def = node.query(
        f"""
        SELECT * from s3Cluster(
            'cluster_simple',
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') ORDER BY (name, value, polygon)
        """
    )

    node.query("DROP TABLE IF EXISTS single_node");
    node.query(
        f"""
        CREATE TABLE single_node
            (name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64))))
            ENGINE=S3('http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV')
        """
    )
    query_id_engine_single_node = str(uuid.uuid4())
    resp_engine_single_node = node.query(
        """
        SELECT * FROM single_node ORDER BY (name, value, polygon)
        """,
        query_id = query_id_engine_single_node
    )
    assert resp_def == resp_engine_single_node

    node.query("DROP TABLE IF EXISTS distributed");
    node.query(
       f"""
        CREATE TABLE distributed
            (name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64))))
            ENGINE=S3('http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV')
            SETTINGS object_storage_cluster='cluster_simple'
        """
    )
    query_id_engine_distributed = str(uuid.uuid4())
    resp_engine_distributed = node.query(
        """
        SELECT * FROM distributed ORDER BY (name, value, polygon)
        """,
        query_id = query_id_engine_distributed
    )
    assert resp_def == resp_engine_distributed

    node.query("SYSTEM FLUSH LOGS ON CLUSTER 'cluster_simple'")

    hosts_engine_single_node = node.query(
        f"""
        SELECT uniq(hostname)
            FROM clusterAllReplicas('cluster_simple', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id_engine_single_node}'
        """
    )
    assert int(hosts_engine_single_node) == 1
    hosts_engine_distributed = node.query(
        f"""
        SELECT uniq(hostname)
            FROM clusterAllReplicas('cluster_simple', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id_engine_distributed}'
        """
    )
    assert int(hosts_engine_distributed) == 3


def test_cluster_hosts_limit(started_cluster):
    node = started_cluster.instances["s0_0_0"]

    query_id_def = str(uuid.uuid4())
    resp_def = node.query(
        f"""
        SELECT * from s3Cluster(
            'cluster_simple',
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') ORDER BY (name, value, polygon)
        """,
        query_id = query_id_def
    )

    #  object_storage_max_nodes is greater than number of hosts in cluster
    query_id_4_hosts = str(uuid.uuid4())
    resp_4_hosts = node.query(
        f"""
        SELECT * from s3Cluster(
            'cluster_simple',
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') ORDER BY (name, value, polygon)
            SETTINGS object_storage_max_nodes=4
        """,
        query_id = query_id_4_hosts
    )
    assert resp_def == resp_4_hosts

    #  object_storage_max_nodes is equal number of hosts in cluster
    query_id_3_hosts = str(uuid.uuid4())
    resp_3_hosts = node.query(
        f"""
        SELECT * from s3Cluster(
            'cluster_simple',
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') ORDER BY (name, value, polygon)
            SETTINGS object_storage_max_nodes=3
        """,
        query_id = query_id_3_hosts
    )
    assert resp_def == resp_3_hosts

    #  object_storage_max_nodes is less than number of hosts in cluster
    query_id_2_hosts = str(uuid.uuid4())
    resp_2_hosts = node.query(
        f"""
        SELECT * from s3Cluster(
            'cluster_simple',
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') ORDER BY (name, value, polygon)
            SETTINGS object_storage_max_nodes=2
        """,
        query_id = query_id_2_hosts
    )
    assert resp_def == resp_2_hosts

    node.query("SYSTEM FLUSH LOGS ON CLUSTER 'cluster_simple'")

    hosts_def = node.query(
        f"""
        SELECT uniq(hostname)
            FROM clusterAllReplicas('cluster_simple', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id_def}' AND query_id!='{query_id_def}'
        """
    )
    assert int(hosts_def) == 3

    hosts_4 = node.query(
        f"""
        SELECT uniq(hostname)
            FROM clusterAllReplicas('cluster_simple', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id_4_hosts}' AND query_id!='{query_id_4_hosts}'
        """
    )
    assert int(hosts_4) == 3

    hosts_3 = node.query(
        f"""
        SELECT uniq(hostname)
            FROM clusterAllReplicas('cluster_simple', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id_3_hosts}' AND query_id!='{query_id_3_hosts}'
        """
    )
    assert int(hosts_3) == 3

    hosts_2 = node.query(
        f"""
        SELECT uniq(hostname)
            FROM clusterAllReplicas('cluster_simple', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id_2_hosts}' AND query_id!='{query_id_2_hosts}'
        """
    )
    assert int(hosts_2) == 2


def test_object_storage_remote_initiator(started_cluster):
    node = started_cluster.instances["s0_0_0"]

    # Simple cluster
    query_id = uuid.uuid4().hex
    result = node.query(
        f"""
        SELECT * from s3Cluster(
            'cluster_remote',
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') ORDER BY (name, value, polygon)
        SETTINGS object_storage_remote_initiator=1
        """,
        query_id = query_id,
    )

    assert result is not None

    node.query("SYSTEM FLUSH LOGS ON CLUSTER 'cluster_all'")
    queries = node.query(
        f"""
        SELECT count()
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
            FORMAT TSV
        """
    ).splitlines()

    # initial node + remote initiator + 2 subqueries on replicas
    assert queries == ["4"]

    # Cluster with dots in the host names
    query_id = uuid.uuid4().hex
    result = node.query(
        f"""
        SELECT * from s3Cluster(
            'cluster_with_dots',
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') ORDER BY (name, value, polygon)
        SETTINGS object_storage_remote_initiator=1
        """,
        query_id = query_id,
    )

    assert result is not None

    node.query("SYSTEM FLUSH LOGS ON CLUSTER 'cluster_all'")
    queries = node.query(
        f"""
        SELECT count()
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
            FORMAT TSV
        """
    ).splitlines()

    # initial node + remote initiator + 2 subqueries on replicas
    assert queries == ["4"]

    users = node.query(
        f"""
        SELECT DISTINCT hostname, user
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
            ORDER BY ALL
            FORMAT TSV
        """
    ).splitlines()

    assert users == ["c2.s0_0_0\tdefault",
                     "c2.s0_0_1\tdefault",
                     "s0_0_0\tdefault"]

    # Cluster with user and password
    query_id = uuid.uuid4().hex
    result = node.query(
        f"""
        SELECT * from s3Cluster(
            'cluster_with_username_and_password',
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') ORDER BY (name, value, polygon)
        SETTINGS object_storage_remote_initiator=1
        """,
        query_id = query_id,
    )

    assert result is not None

    node.query("SYSTEM FLUSH LOGS ON CLUSTER 'cluster_all'")
    queries = node.query(
        f"""
        SELECT count()
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
            FORMAT TSV
        """
    ).splitlines()

    # initial node + remote initiator + 2 subqueries on replicas
    assert queries == ["4"]

    users = node.query(
        f"""
        SELECT DISTINCT hostname, user
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
            ORDER BY ALL
            FORMAT TSV
        """
    ).splitlines()

    assert users == ["s0_0_0\tdefault",
                     "s0_0_1\tfoo",
                     "s0_1_0\tfoo"]

    # Cluster with secret
    query_id = uuid.uuid4().hex
    result = node.query_and_get_error(
        f"""
        SELECT * from s3Cluster(
            'cluster_with_secret',
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') ORDER BY (name, value, polygon)
        SETTINGS object_storage_remote_initiator=1
        """,
        query_id = query_id,
    )

    assert "Can't convert query to remote when cluster uses secret" in result

    # Different cluster for remote initiator and query execution
    # with `hidden_cluster_with_username_and_password` existed only in `cluster_with_dots` nodes
    query_id = uuid.uuid4().hex

    result = node.query(
        f"""
        SELECT * from s3(
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') ORDER BY (name, value, polygon)
        SETTINGS
            object_storage_remote_initiator=1,
            object_storage_cluster='hidden_cluster_with_username_and_password',
            object_storage_remote_initiator_cluster='cluster_with_dots'
        """,
        query_id = query_id,
    )

    assert result is not None

    node.query("SYSTEM FLUSH LOGS ON CLUSTER 'cluster_all'")
    queries = node.query(
        f"""
        SELECT count()
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
            FORMAT TSV
        """
    ).splitlines()

    # initial node + remote initiator + 2 subqueries on replicas
    assert queries == ["4"]

    users = node.query(
        f"""
        SELECT DISTINCT hostname, user
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
            ORDER BY ALL
            FORMAT TSV
        """
    ).splitlines()

    # Random host from 'cluster_with_dots' for remote query
    assert users[0] in ["c2.s0_0_0\tdefault", "c2.s0_0_1\tdefault"]
    assert users[1:] == ["s0_0_0\tdefault",
                     "s0_0_1\tfoo",
                     "s0_1_0\tfoo"]


def test_object_storage_remote_initiator_with_object_storage_cluster_only(started_cluster):
    """Alternative syntax with object_storage_cluster + remote_initiator, without remote_initiator_cluster.

    Must default the initiator cluster to object_storage_cluster and send a clustered request,
    not throw BAD_ARGUMENTS or fall back to a local read.
    """
    node = started_cluster.instances["s0_0_0"]

    query_id = uuid.uuid4().hex
    result = node.query(
        f"""
        SELECT * from s3(
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') ORDER BY (name, value, polygon)
        SETTINGS
            object_storage_remote_initiator=1,
            object_storage_cluster='cluster_remote'
        """,
        query_id=query_id,
    )

    assert result is not None

    node.query("SYSTEM FLUSH LOGS ON CLUSTER 'cluster_all'")
    queries = node.query(
        f"""
        SELECT count()
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
            FORMAT TSV
        """
    ).splitlines()

    # initial node + remote initiator + 2 subqueries on replicas
    assert queries == ["4"]

    # Same config must not fall back locally when fallback setting is enabled.
    query_id = uuid.uuid4().hex
    result = node.query(
        f"""
        SELECT * from s3(
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') ORDER BY (name, value, polygon)
        SETTINGS
            object_storage_remote_initiator=1,
            object_storage_cluster='cluster_remote',
            object_storage_cluster_fallback_to_local_if_empty=1
        """,
        query_id=query_id,
    )

    assert result is not None

    node.query("SYSTEM FLUSH LOGS ON CLUSTER 'cluster_all'")
    queries = node.query(
        f"""
        SELECT count()
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
            FORMAT TSV
        """
    ).splitlines()

    assert queries == ["4"]


def test_remote_hedged(started_cluster):
    node = started_cluster.instances["s0_0_0"]
    pure_s3 = node.query(
        f"""
    SELECT * from s3(
        'http://minio1:9001/root/data/{{clickhouse,database}}/*',
        'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
    ORDER BY (name, value, polygon)
    LIMIT 1
        """
    )
    s3_distributed = node.query(
        f"""
    SELECT * from remote('s0_0_1', s3Cluster(
        'cluster_simple',
        'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))'))
    ORDER BY (name, value, polygon)
    LIMIT 1
    SETTINGS use_hedged_requests=True
        """
    )

    assert TSV(pure_s3) == TSV(s3_distributed)


def test_remote_no_hedged(started_cluster):
    node = started_cluster.instances["s0_0_0"]
    pure_s3 = node.query(
        f"""
    SELECT * from s3(
        'http://minio1:9001/root/data/{{clickhouse,database}}/*',
        'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
    ORDER BY (name, value, polygon)
    LIMIT 1
        """
    )
    s3_distributed = node.query(
        f"""
    SELECT * from remote('s0_0_1', s3Cluster(
        'cluster_simple',
        'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
        'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))'))
    ORDER BY (name, value, polygon)
    LIMIT 1
    SETTINGS use_hedged_requests=False
        """
    )

    assert TSV(pure_s3) == TSV(s3_distributed)


def test_global_join_executes_on_shards(started_cluster):
    node = started_cluster.instances["s0_0_0"]

    node.query("DROP TABLE IF EXISTS join_table SYNC")
    node.query(
        """
        CREATE TABLE join_table (
            id UInt32,
            name String
        ) ENGINE=Memory()
        """
    )

    query = f"""
        SELECT t1.name, t2.name FROM
            s3Cluster('cluster_simple',
                'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
                'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') AS t1
        JOIN join_table AS t2 ON t1.value = t2.id
    """

    global_pipeline = node.query(
        f"EXPLAIN PIPELINE {query} SETTINGS object_storage_cluster_join_mode='global'"
    )
    assert "JoiningTransform" not in global_pipeline

    allow_pipeline = node.query(
        f"EXPLAIN PIPELINE {query} SETTINGS object_storage_cluster_join_mode='allow'"
    )
    assert "JoiningTransform" in allow_pipeline

    for join_kind in ("RIGHT", "FULL"):
        outer_join_query = query.replace("JOIN join_table", f"{join_kind} JOIN join_table")
        outer_join_pipeline = node.query(
            f"EXPLAIN PIPELINE {outer_join_query} SETTINGS object_storage_cluster_join_mode='global'"
        )
        assert "JoiningTransform" in outer_join_pipeline


@pytest.mark.parametrize("join_mode", ["local", "global"])
@pytest.mark.parametrize("allow_experimental_analyzer", [0, 1])
def test_joins(started_cluster, join_mode, allow_experimental_analyzer):
    node = started_cluster.instances["s0_0_0"]

    # Table join_table only exists on the node 's0_0_0'.
    node.query("DROP TABLE IF EXISTS join_table SYNC")
    node.query(
        """
        CREATE TABLE IF NOT EXISTS join_table (
            id UInt32,
            name String
        ) ENGINE=MergeTree()
        ORDER BY id;
        """
    )

    node.query(
        f"""
        INSERT INTO join_table
        SELECT value, concat(name, '_jt') FROM s3Cluster('cluster_simple',
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))');
        """
    )

    result1 = node.query(
        f"""
        SELECT t1.name, t2.name FROM
            s3Cluster('cluster_simple',
                'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
                'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') AS t1
        JOIN
            join_table AS t2
        ON t1.value = t2.id
        ORDER BY t1.name
        SETTINGS object_storage_cluster_join_mode='{join_mode}', allow_experimental_analyzer={allow_experimental_analyzer};
        """
    )

    res = list(map(str.split, result1.splitlines()))
    assert len(res) == 25

    for line in res:
        if len(line) == 2:
            assert line[1] == f"{line[0]}_jt"
        else:
            assert line == ["_jt"] # for empty name

    result2 = node.query(
        f"""
        SELECT t1.name, t2.name FROM
            join_table AS t2
        JOIN
            s3Cluster('cluster_simple',
                'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
                'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') AS t1
        ON t1.value = t2.id
        ORDER BY t1.name
        SETTINGS object_storage_cluster_join_mode='{join_mode}', allow_experimental_analyzer={allow_experimental_analyzer};
        """
    )

    assert result1 == result2

    # With WHERE clause with remote column only
    result3 = node.query(
        f"""
        SELECT t1.name, t2.name FROM
            s3Cluster('cluster_simple',
                'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
                'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') AS t1
        JOIN
            join_table AS t2
        ON t1.value = t2.id
        WHERE (t1.value % 2)
        ORDER BY t1.name
        SETTINGS object_storage_cluster_join_mode='{join_mode}', allow_experimental_analyzer={allow_experimental_analyzer};
        """
    )

    res = list(map(str.split, result3.splitlines()))
    assert len(res) == 8

    # With WHERE clause with local column only
    result4 = node.query(
        f"""
        SELECT t1.name, t2.name FROM
            s3Cluster('cluster_simple',
                'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
                'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') AS t1
        JOIN
            join_table AS t2
        ON t1.value = t2.id
        WHERE (t2.id % 2)
        ORDER BY t1.name
        SETTINGS object_storage_cluster_join_mode='{join_mode}', allow_experimental_analyzer={allow_experimental_analyzer};
        """
    )

    assert result3 == result4

    # With WHERE clause with local and remote columns
    result5 = node.query(
        f"""
        SELECT t1.name, t2.name FROM
            s3Cluster('cluster_simple',
                'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
                'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') AS t1
        JOIN
            join_table AS t2
        ON t1.value = t2.id
        WHERE (t1.value % 2) AND ((t2.id % 3) == 2)
        ORDER BY t1.name
        SETTINGS object_storage_cluster_join_mode='{join_mode}', allow_experimental_analyzer={allow_experimental_analyzer};
        """
    )

    res = list(map(str.split, result5.splitlines()))
    assert len(res) == 6

    # With WHERE clause with global subquery
    result6 = node.query(
        f"""
        SELECT name FROM
            s3Cluster('cluster_simple',
                'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
                'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
        WHERE value IN (SELECT id FROM join_table)
        ORDER BY name
        SETTINGS object_storage_cluster_join_mode='{join_mode}', allow_experimental_analyzer={allow_experimental_analyzer};
        """
    )
    res = list(map(str.split, result6.splitlines()))
    assert len(res) == 25

    # With WHERE clause with global subquery
    result6 = node.query(
        f"""
        SELECT name FROM
            s3Cluster('cluster_simple',
                'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
                'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
        WHERE value GLOBAL IN (SELECT id FROM join_table)
        ORDER BY name
        SETTINGS object_storage_cluster_join_mode='{join_mode}', allow_experimental_analyzer={allow_experimental_analyzer};
        """
    )
    res = list(map(str.split, result6.splitlines()))
    assert len(res) == 25

    # With WHERE clause without columns in condition
    result7 = node.query(
        f"""
        SELECT count() FROM
            s3Cluster('cluster_simple',
                'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
                'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') AS t1
        JOIN
            join_table AS t2
        ON 1
        GROUP BY ALL
        SETTINGS object_storage_cluster_join_mode='{join_mode}', allow_experimental_analyzer={allow_experimental_analyzer};
        """
    )
    assert result7.strip() == "625"

    # With WHERE clause without columns in condition and with local column in SELECT
    result8 = node.query(
        f"""
        SELECT count(), t2.id FROM
            s3Cluster('cluster_simple',
                'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
                'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') AS t1
        JOIN
            join_table AS t2
        ON 1
        GROUP BY ALL
        SETTINGS object_storage_cluster_join_mode='{join_mode}', allow_experimental_analyzer={allow_experimental_analyzer};
        """
    )
    res = list(map(str.split, result8.splitlines()))
    assert len(res) == 25


@pytest.mark.parametrize("allow_experimental_analyzer", [0, 1])
@pytest.mark.parametrize("use_partition_strategy", [False, True])
def test_hive_partitioning(started_cluster, allow_experimental_analyzer, use_partition_strategy):
    node = started_cluster.instances["s0_0_0"]

    data_path = f"root/data/hive_{allow_experimental_analyzer}/{random_string(6)}"

    if use_partition_strategy:
        node.query(
            f"""
            INSERT
                INTO FUNCTION s3(
                        'http://minio1:9001/{data_path}',
                        'minio',
                        '{minio_secret_key}',
                        format='Parquet',
                        partition_strategy='hive',
                        structure='key Int32, value Int32')
                    PARTITION BY key
                SELECT number+1 as key, number+1 as value
                FROM system.numbers
                LIMIT 4
            """
        )
    else:
        for i in range(1, 5):
            node.query(
                f"""
                INSERT
                    INTO FUNCTION s3('http://minio1:9001/{data_path}/key={i}/data.parquet', 'minio', '{minio_secret_key}', 'Parquet', 'key Int32, value Int32')
                    SELECT {i}, {i}
                """
            )

    # With use_partition_strategy=1 and use_hive_partitioning=0 we have no 'key' column
    if not use_partition_strategy:
        query_id_full = str(uuid.uuid4())
        result = node.query(
            f"""
            SELECT count()
                FROM s3('http://minio1:9001/{data_path}/key=**.parquet', 'minio', '{minio_secret_key}', 'Parquet', 'key Int32, value Int32')
                WHERE key <= 2
                FORMAT TSV
                SETTINGS enable_filesystem_cache = 0, use_query_cache = 0, use_cache_for_count_from_files = 0, use_hive_partitioning = 0, allow_experimental_analyzer={allow_experimental_analyzer}
            """,
            query_id=query_id_full,
        )
        result = int(result)
        assert result == 2

    query_id_optimized = str(uuid.uuid4())
    result = node.query(
        f"""
        SELECT count()
            FROM s3('http://minio1:9001/{data_path}/key=**.parquet', 'minio', '{minio_secret_key}', 'Parquet', 'key Int32, value Int32')
            WHERE key <= 2
            FORMAT TSV
            SETTINGS enable_filesystem_cache = 0, use_query_cache = 0, use_cache_for_count_from_files = 0, use_hive_partitioning = 1, allow_experimental_analyzer={allow_experimental_analyzer}
        """,
        query_id=query_id_optimized,
    )
    result = int(result)
    assert result == 2

    if not use_partition_strategy:
        query_id_cluster_full = str(uuid.uuid4())
        result = node.query(
            f"""
            SELECT count()
                FROM s3Cluster(cluster_simple, 'http://minio1:9001/{data_path}/key=**.parquet', 'minio', '{minio_secret_key}', 'Parquet', 'key Int32, value Int32')
                WHERE key <= 2
                FORMAT TSV
                SETTINGS enable_filesystem_cache = 0, use_query_cache = 0, use_cache_for_count_from_files = 0, use_hive_partitioning = 0, allow_experimental_analyzer={allow_experimental_analyzer}
            """,
            query_id=query_id_cluster_full,
        )
        result = int(result)
        assert result == 2

    query_id_cluster_optimized = str(uuid.uuid4())
    result = node.query(
        f"""
        SELECT count()
            FROM s3Cluster(cluster_simple, 'http://minio1:9001/{data_path}/key=**.parquet', 'minio', '{minio_secret_key}', 'Parquet', 'key Int32, value Int32')
            WHERE key <= 2
            FORMAT TSV
            SETTINGS enable_filesystem_cache = 0, use_query_cache = 0, use_cache_for_count_from_files = 0, use_hive_partitioning = 1, allow_experimental_analyzer={allow_experimental_analyzer}
        """,
        query_id=query_id_cluster_optimized,
    )
    result = int(result)
    assert result == 2

    node.query("SYSTEM FLUSH LOGS ON CLUSTER 'cluster_simple'")

    event = "EngineFileLikeReadFiles"

    if not use_partition_strategy:
        full_traffic = node.query(
            f"""
            SELECT sum(ProfileEvents['{event}'])
                FROM clusterAllReplicas(cluster_simple, system.query_log)
                WHERE type='QueryFinish' AND initial_query_id='{query_id_full}'
                FORMAT TSV
            """
        )
        full_traffic = int(full_traffic)
        assert full_traffic == 4

    optimized_traffic = node.query(
        f"""
        SELECT sum(ProfileEvents['{event}'])
            FROM clusterAllReplicas(cluster_simple, system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id_optimized}'
            FORMAT TSV
        """
    )
    optimized_traffic = int(optimized_traffic)
    assert optimized_traffic == 2

    if not use_partition_strategy:
        cluster_full_traffic = node.query(
            f"""
            SELECT sum(ProfileEvents['{event}'])
                FROM clusterAllReplicas(cluster_simple, system.query_log)
                WHERE type='QueryFinish' AND initial_query_id='{query_id_cluster_full}'
                FORMAT TSV
            """
        )
        cluster_full_traffic = int(cluster_full_traffic)
        assert cluster_full_traffic == full_traffic

    cluster_optimized_traffic = node.query(
        f"""
        SELECT sum(ProfileEvents['{event}'])
            FROM clusterAllReplicas(cluster_simple, system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id_cluster_optimized}'
            FORMAT TSV
        """
    )
    cluster_optimized_traffic = int(cluster_optimized_traffic)
    assert cluster_optimized_traffic == optimized_traffic

def test_iceberg_s3_cluster_read_task_failpoint(started_cluster):
    """INSERT INTO <table> SELECT FROM icebergS3Cluster fails and does not hang.
    Reproduces the scenario from https://github.com/ClickHouse/ClickHouse/issues/98165
    """
    node = started_cluster.instances["s0_0_0"]
    run_id = uuid.uuid4().hex[:8]
    iceberg_table = f"iceberg_src_{run_id}"
    dst_table = f"local_dst_{run_id}"
    iceberg_url = f"http://minio1:9001/root/{iceberg_table}/"

    # Create and populate the source Iceberg table before enabling the failpoint.
    node.query(
        f"""
        CREATE TABLE {iceberg_table} (id Int64, data String)
        ENGINE = IcebergS3('{iceberg_url}', '{minio_access_key}', '{minio_secret_key}')
        """
    )
    node.query(
        f"INSERT INTO {iceberg_table} SELECT number AS id, randomString(10) AS data FROM numbers(50)",
        settings={"allow_insert_into_iceberg": 1},
    )

    # Local destination table — we only care that the query fails, not the data.
    node.query(
        f"""
        CREATE TABLE {dst_table} (id UInt64, data String)
        ENGINE = MergeTree() ORDER BY id
        """
    )

    all_node_names = ["s0_0_0", "s0_0_1", "s0_1_0"]
    try:
        for name in all_node_names:
            started_cluster.instances[name].query(
                "SYSTEM ENABLE FAILPOINT storage_cluster_read_sleep"
            )

        # The failpoint sleeps 10s uninterruptibly before max_execution_time can
        # fire, so the server's legitimate abort lands well after 5s. The client
        # timeout must outlast that abort (plus sanitizer/runner slowdown), not
        # the 5s execution limit, otherwise a slow runner raises a false
        # "Client timed out!".
        _, error = node.query_and_get_answer_with_error(
            f"""
            INSERT INTO {dst_table}
            SELECT * FROM icebergS3Cluster(
                'cluster_simple',
                '{iceberg_url}',
                '{minio_access_key}', '{minio_secret_key}')
            SETTINGS max_execution_time = 5
            """,
            timeout=120,
        )

        assert error, (
            "Expected a timeout error but the query succeeded. "
            "The `storage_cluster_read_sleep` failpoint should have caused the query "
            "to hang inside ReadTaskIterator::next() on every worker, "
            "and `max_execution_time` should have aborted it."
        )
        assert "Timeout" in error or "timeout" in error.lower(), (
            f"Expected a timeout-related error, got: {error}"
        )
    finally:
        for name in all_node_names:
            started_cluster.instances[name].query(
                "SYSTEM DISABLE FAILPOINT storage_cluster_read_sleep"
            )
        node.query(f"DROP TABLE IF EXISTS {dst_table}")
        node.query(f"DROP TABLE IF EXISTS {iceberg_table}")


def test_object_storage_remote_initiator_without_cluster_function(started_cluster):
    node = started_cluster.instances["s0_0_0"]

    # Remove initiator without cluster request
    # Query executed on random node of object_storage_remote_initiator_cluster
    query_id = uuid.uuid4().hex

    result = node.query(
        f"""
        SELECT * from s3(
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') ORDER BY (name, value, polygon)
        SETTINGS
            object_storage_remote_initiator=1,
            object_storage_remote_initiator_cluster='cluster_with_dots'
        """,
        query_id = query_id,
    )

    assert result is not None

    node.query("SYSTEM FLUSH LOGS ON CLUSTER 'cluster_all'")
    queries = node.query(
        f"""
        SELECT count()
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
            FORMAT TSV
        """
    ).splitlines()

    # initial node + remote initiator
    assert queries == ["2"]

    users = node.query(
        f"""
        SELECT DISTINCT hostname, user
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
            ORDER BY ALL
            FORMAT TSV
        """
    ).splitlines()

    # Random host from 'cluster_with_dots' for remote query
    assert users[0] in ["c2.s0_0_0\tdefault", "c2.s0_0_1\tdefault"]
    assert users[1:] == ["s0_0_0\tdefault"]

    # ENGINE table without object_storage_cluster must also take the pure remote path.
    node.query("DROP TABLE IF EXISTS engine_remote_initiator_no_cluster")
    node.query(
        f"""
        CREATE TABLE engine_remote_initiator_no_cluster
            (name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64))))
            ENGINE=S3('http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV')
        """
    )

    query_id = uuid.uuid4().hex
    result = node.query(
        """
        SELECT * FROM engine_remote_initiator_no_cluster ORDER BY (name, value, polygon)
        SETTINGS
            object_storage_remote_initiator=1,
            object_storage_remote_initiator_cluster='cluster_with_dots'
        """,
        query_id=query_id,
    )

    assert result is not None

    node.query("SYSTEM FLUSH LOGS ON CLUSTER 'cluster_all'")
    queries = node.query(
        f"""
        SELECT count()
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
            FORMAT TSV
        """
    ).splitlines()

    # initial node + remote initiator
    assert queries == ["2"]

    node.query("DROP TABLE IF EXISTS engine_remote_initiator_no_cluster")

    # Remove initiator without cluster request
    # but with `object_storage_cluster` specified for user on remote cluster
    query_id = uuid.uuid4().hex

    result = node.query(
        f"""
        SELECT * from s3(
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))') ORDER BY (name, value, polygon)
        SETTINGS
            object_storage_remote_initiator=1,
            object_storage_remote_initiator_cluster='cluster_with_dots_and_user'
        """,
        query_id = query_id,
    )

    assert result is not None

    node.query("SYSTEM FLUSH LOGS ON CLUSTER 'cluster_all'")
    queries = node.query(
        f"""
        SELECT count()
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
            FORMAT TSV
        """
    ).splitlines()

    # initial node + remote initiator + 2 subqueries on replicas
    assert queries == ["4"]

    users = node.query(
        f"""
        SELECT DISTINCT hostname, user
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
            ORDER BY ALL
            FORMAT TSV
        """
    ).splitlines()

    # Random host from 'cluster_with_dots' for remote query
    assert users[0] in ["c2.s0_0_0\tbiz", "c2.s0_0_1\tbiz"]
    assert users[1:] == ["s0_0_0\tdefault",
                     "s0_0_1\tfoo",
                     "s0_1_0\tfoo"]


def test_object_storage_remote_initiator_aggregation(started_cluster):
    node = started_cluster.instances["s0_0_0"]

    # Remove initiator without cluster request
    # Check that aggregation works on nodes
    query_id = uuid.uuid4().hex

    result = node.query(
        f"""
        SELECT sum(value) from s3(
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
        SETTINGS
            object_storage_remote_initiator=1,
            object_storage_remote_initiator_cluster='cluster_with_dots_and_user'
        """,
        query_id = query_id,
    )

    assert result == "67802152770\n"

    node.query("SYSTEM FLUSH LOGS ON CLUSTER 'cluster_all'")
    result_rows = node.query(
        f"""
        SELECT sum(result_rows)
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
                AND is_initial_query = 0
            ORDER BY ALL
            FORMAT TSV
        """
    ).splitlines()

    # Data processed on cluster 'hidden_cluster_with_username_and_password'.
    # Cluster contains two nodes, each returns one row.
    assert result_rows == ["2"]

    # Remove initiator without cluster request
    # Check that aggregation works on nodes
    query_id = uuid.uuid4().hex

    result = node.query(
        f"""
        SELECT value % 2 as bit, sum(value) from s3(
            'http://minio1:9001/root/data/{{clickhouse,database}}/*', 'minio', '{minio_secret_key}', 'CSV',
            'name String, value UInt32, polygon Array(Array(Tuple(Float64, Float64)))')
        GROUP BY bit
        ORDER BY bit
        SETTINGS
            object_storage_remote_initiator=1,
            object_storage_remote_initiator_cluster='cluster_with_dots_and_user'
        """,
        query_id = query_id,
    )

    assert result == "0\t41117771522\n1\t26684381248\n"

    node.query("SYSTEM FLUSH LOGS ON CLUSTER 'cluster_all'")
    result_rows = node.query(
        f"""
        SELECT sum(result_rows)
            FROM clusterAllReplicas('cluster_all', system.query_log)
            WHERE type='QueryFinish' AND initial_query_id='{query_id}'
                AND is_initial_query = 0
            ORDER BY ALL
            FORMAT TSV
        """
    ).splitlines()

    # Data processed on cluster 'hidden_cluster_with_username_and_password'.
    # Cluster contains two nodes, each returns up to two rows, at least two rows totaly.
    result_rows = int(result_rows[0])
    assert result_rows >= 2 and result_rows <= 4


def test_hive_partitioning_with_where_condition(started_cluster):
    node = started_cluster.instances["s0_0_0"]
    test_id = uuid.uuid4().hex[:8]

    for i in range(1, 5):
        node.query(
            f"""
            INSERT INTO FUNCTION s3('http://minio1:9001/root/hive/{test_id}/date=2000-01-0{i}/data.csv',
                'minio','{minio_secret_key}','CSVWithNames','d UInt64')
            SELECT number FROM numbers(10)
            SETTINGS s3_truncate_on_insert=1
            """)

    # Direct query
    result = node.query(
        f"""
        SELECT count() FROM s3('http://minio1:9001/root/hive/{test_id}/date=*/data.csv',
            'minio','{minio_secret_key}','CSVWithNames','d UInt64')
        WHERE date='2000-01-02'
        SETTINGS use_hive_partitioning=1
        """
    )
    assert result.strip() == "10"

    result = node.query(
        f"""
        SELECT count() FROM s3Cluster('cluster_simple', 'http://minio1:9001/root/hive/{test_id}/date=*/data.csv',
            'minio','{minio_secret_key}','CSVWithNames','d UInt64')
        WHERE date='2000-01-02'
        SETTINGS use_hive_partitioning=1
        """
    )
    assert result.strip() == "10"


def test_graceful_shutdown(started_cluster):
    node = started_cluster.instances["s0_0_0"]
    node_to_shutdown = started_cluster.instances["s0_1_0"]

    expected = TSV("64\tBar\t8\n56\tFoo\t8\n")

    num_lock = threading.Lock()
    errors = 0

    def query_cycle():
        nonlocal errors
        try:
            i = 0
            while i < 10:
                i += 1
                # Query time 3-4 seconds
                # Processing single object 1-2 seconds
                result = node.query(f"""
                    SELECT sum(value),name,sum(sleep(1)+1) as sleep FROM s3Cluster(
                        'cluster_simple',
                        'http://minio1:9001/root/data/graceful/*', 'minio', '{minio_secret_key}', 'CSV',
                        'value UInt32, name String')
                    GROUP BY name
                    ORDER BY name
                    SETTINGS max_threads=2
                    """)
                with num_lock:
                    if TSV(result) != expected:
                        errors += 1
                    if errors >= 1:
                        break
        except QueryRuntimeException:
            with num_lock:
                errors += 1

    threads = []

    for _ in range(10):
        thread = threading.Thread(target=query_cycle)
        thread.start()
        threads.append(thread)
        time.sleep(0.2)

    time.sleep(3)

    node_to_shutdown.query("SYSTEM STOP SWARM MODE")

    # Drain in-flight objects started before STOP SWARM. Query time is 3-4s
    # normally; TSan is several times slower, so 3s is not enough.
    time.sleep(15)

    node_to_shutdown.stop_clickhouse(kill=True)

    for thread in threads:
        thread.join()

    node_to_shutdown.start_clickhouse()

    assert errors == 0


def test_stop_swarm_mode_does_not_admit_new_task(started_cluster):
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_1_0"]
    failpoint = "swarm_mode_before_task_request"
    result = {}

    expected = initiator.query(
        f"""
        SELECT count()
        FROM s3(
            'http://minio1:9001/root/data/graceful/*',
            'minio',
            '{minio_secret_key}',
            'CSV',
            'value UInt32, name String')
        """
    )
    task_requests_before = int(
        worker.query(
            "SELECT value FROM system.events "
            "WHERE event = 'ReadTaskRequestsSent' "
            "SETTINGS system_events_show_zero_values = 1"
        )
    )

    worker.query("SYSTEM START SWARM MODE")
    worker.query(f"SYSTEM ENABLE FAILPOINT {failpoint}")

    def run_query():
        try:
            result["value"] = initiator.query(
                f"""
                SELECT count()
                FROM s3Cluster(
                    'cluster_simple',
                    'http://minio1:9001/root/data/graceful/*',
                    'minio',
                    '{minio_secret_key}',
                    'CSV',
                    'value UInt32, name String')
                """
            )
        except QueryRuntimeException as ex:
            result["error"] = str(ex)

    query_thread = threading.Thread(target=run_query)
    query_thread.start()

    try:
        worker.query(f"SYSTEM WAIT FAILPOINT {failpoint} PAUSE")
        worker.query("SYSTEM STOP SWARM MODE")
        worker.query(f"SYSTEM DISABLE FAILPOINT {failpoint}")

        query_thread.join(timeout=30)
        assert not query_thread.is_alive()
        assert "error" not in result
        assert result["value"] == expected

        task_requests_after = int(
            worker.query(
                "SELECT value FROM system.events "
                "WHERE event = 'ReadTaskRequestsSent' "
                "SETTINGS system_events_show_zero_values = 1"
            )
        )
        assert task_requests_after == task_requests_before
    finally:
        worker.query(f"SYSTEM DISABLE FAILPOINT {failpoint}")
        worker.query("SYSTEM START SWARM MODE")
        query_thread.join(timeout=30)


GRACEFUL_S3_ARGS = (
    "'http://minio1:9001/root/data/graceful/*', "
    f"'minio', '{minio_secret_key}', 'CSV', 'value UInt32, name String'"
)


def _graceful_count_sql(cluster_name, extra_select="count()"):
    return f"SELECT {extra_select} FROM s3Cluster('{cluster_name}', {GRACEFUL_S3_ARGS})"


def _graceful_expected_count(initiator):
    return initiator.query(f"SELECT count() FROM s3({GRACEFUL_S3_ARGS})")


def _start_query_thread(initiator, sql, result, settings=None):
    def run_query():
        try:
            result["value"] = initiator.query(sql, timeout=120, settings=settings)
        except QueryRuntimeException as ex:
            result["error"] = str(ex)

    thread = threading.Thread(target=run_query)
    thread.start()
    return thread


def _restore_swarm_node(node):
    node.start_clickhouse()
    node.query("SYSTEM START SWARM MODE")


def _disable_failpoint(node, failpoint):
    node.query(f"SYSTEM DISABLE FAILPOINT {failpoint}")


def _wait_until(predicate, timeout_sec, message):
    deadline = time.time() + timeout_sec
    while time.time() < deadline:
        if predicate():
            return
        time.sleep(0.2)
    raise AssertionError(message)


HOLD_AFTER_READ_TASK = "object_storage_cluster_pause_after_read_task"


def _secondary_queries_finished(nodes):
    return all(
        int(
            node.query(
                "SELECT count() FROM system.processes WHERE is_initial_query = 0"
            )
        )
        == 0
        for node in nodes
    )


def _wait_secondary_queries_finished(nodes, message):
    _wait_until(lambda: _secondary_queries_finished(nodes), 60, message)


def _restore_if_stopped(node):
    if node.get_process_pid("clickhouse") is None:
        _restore_swarm_node(node)


def _release_paused_worker(worker, failpoint):
    if worker.get_process_pid("clickhouse") is None:
        _restore_swarm_node(worker)
    else:
        _disable_failpoint(worker, failpoint)


def _text_log_count(node, pattern):
    node.query("SYSTEM FLUSH LOGS")
    return int(
        node.query(
            "SELECT count() FROM system.text_log "
            f"WHERE message LIKE '{pattern}'"
        )
    )


def _slow_simple_select():
    return f"""
        SELECT value, name, sleep(1)
        FROM s3Cluster('cluster_simple', {GRACEFUL_S3_ARGS})
        SETTINGS max_threads = 3, max_block_size = 1, lock_object_storage_task_distribution_ms = 0
    """


def _kill_worker_after_it_holds_a_file(
    worker, query_thread, finished_nodes, wait_message, before_kill=None
):
    """Wait until `worker` holds a file and `finished_nodes` have finished, then kill it."""
    try:
        worker.query(f"SYSTEM WAIT FAILPOINT {HOLD_AFTER_READ_TASK} PAUSE", timeout=60)
        _wait_secondary_queries_finished(finished_nodes, wait_message)
        if before_kill is not None:
            before_kill()
        worker.stop_clickhouse(kill=True)
        query_thread.join(timeout=90)
        assert not query_thread.is_alive()
    finally:
        _release_paused_worker(worker, HOLD_AFTER_READ_TASK)
        query_thread.join(timeout=30)


def _cleanup_graceful_retry(
    query_thread, initiator, initiator_failpoints, workers, worker_failpoint, extra_restore=()
):
    for failpoint in initiator_failpoints:
        initiator.query(f"SYSTEM DISABLE FAILPOINT {failpoint}")
    for worker in workers:
        _release_paused_worker(worker, worker_failpoint)
    for node in extra_restore:
        _restore_if_stopped(node)
    query_thread.join(timeout=30)


def _pause_then_kill_worker(initiator, worker, failpoint, sql, settings=None):
    """Park the initiator at `failpoint`, kill `worker`, then let the query finish."""
    result = {}
    initiator.query(f"SYSTEM ENABLE FAILPOINT {failpoint}")
    query_thread = _start_query_thread(initiator, sql, result, settings=settings)
    try:
        initiator.query(f"SYSTEM WAIT FAILPOINT {failpoint} PAUSE", timeout=60)
        # Give the worker time to write a header or task request that the paused
        # initiator has not read yet. Killing now resets the socket instead of
        # closing it cleanly.
        time.sleep(1)
        worker.stop_clickhouse(kill=True)
        # Let the reset reach the initiator before the paused send or receive resumes.
        time.sleep(1)
        _disable_failpoint(initiator, failpoint)
        query_thread.join(timeout=60)
        assert not query_thread.is_alive()
        return result
    finally:
        _disable_failpoint(initiator, failpoint)
        _restore_if_stopped(worker)
        query_thread.join(timeout=30)


@pytest.mark.parametrize(
    "settings",
    [
        None,
        {
            "async_socket_for_remote": 0,
            "async_query_sending_for_remote": 0,
        },
    ],
    ids=["async", "sync"],
)
def test_graceful_shutdown_receive_reset_before_data(started_cluster, settings):
    """Kill a worker while the initiator is paused before reading any packet.

    The unread header or task request makes the close a `NETWORK_ERROR` reset.
    No data block has been processed, so the query must still return the full count.
    The same window is checked on the asynchronous and synchronous remote read paths.
    """
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    expected = _graceful_expected_count(initiator)
    result = _pause_then_kill_worker(
        initiator,
        worker,
        "remote_query_executor_receive_pause",
        _graceful_count_sql("cluster_remote"),
        settings=settings,
    )
    assert "error" not in result, result.get("error")
    assert result["value"] == expected


def test_graceful_shutdown_kill_while_sending_query(started_cluster):
    """Kill a worker after the connection is up and before the query is sent."""
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    expected = _graceful_expected_count(initiator)
    result = _pause_then_kill_worker(
        initiator,
        worker,
        "remote_query_executor_send_query_pause",
        _graceful_count_sql("cluster_remote"),
    )
    assert "error" not in result, result.get("error")
    assert result["value"] == expected


def test_graceful_shutdown_kill_while_sending_read_task_response(started_cluster):
    """Kill a worker after it asked for a task and before the initiator writes the response.

    Both remote workers are parked on the send pause, so neither has received a file yet.
    """
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    expected = _graceful_expected_count(initiator)
    result = _pause_then_kill_worker(
        initiator,
        worker,
        "cluster_function_read_task_response_send_pause",
        _graceful_count_sql("cluster_remote"),
    )
    assert "error" not in result, result.get("error")
    assert result["value"] == expected


def _worker_query_running(worker):
    value = worker.query(
        "SELECT count() FROM system.processes WHERE query LIKE '%graceful%'"
    ).strip()
    return bool(value) and int(value) > 0


def _worker_read_rows(worker):
    value = worker.query(
        "SELECT sum(read_rows) FROM system.processes WHERE query LIKE '%graceful%'"
    ).strip()
    return int(value) if value else 0


def _streamed_result_rows(result):
    text = result.get("partial") or result.get("value") or ""
    rows = []
    for line in text.splitlines():
        if not line.strip() or "DB::Exception" in line or line.startswith("Code:"):
            continue
        rows.append(line)
    return rows


def _start_http_stream(node, sql, result):
    """Read the query over HTTP so the test can see rows before the query finishes."""

    def run_query():
        url = f"http://{node.ip_address}:8123/"
        request = urllib.request.Request(url, data=sql.encode("utf-8"), method="POST")
        chunks = []
        try:
            with urllib.request.urlopen(request, timeout=120) as response:
                while True:
                    # One byte at a time: the whole result is smaller than a typical
                    # read size, and a larger read waits until the query finishes.
                    chunk = response.read(1)
                    if not chunk:
                        break
                    chunks.append(chunk)
                    result["partial"] = b"".join(chunks).decode("utf-8", errors="replace")
            body = result.get("partial", "")
            if "DB::Exception" in body:
                result["error"] = body
            else:
                result["value"] = body
        except urllib.error.HTTPError as ex:
            body = ex.read().decode("utf-8", errors="replace")
            result["partial"] = b"".join(chunks).decode("utf-8", errors="replace")
            result["error"] = body or str(ex)
        except Exception as ex:
            result["partial"] = b"".join(chunks).decode("utf-8", errors="replace")
            result["error"] = str(ex)

    thread = threading.Thread(target=run_query)
    thread.start()
    return thread


def _slow_remote_select():
    return f"""
        SELECT value, name, sleep(1)
        FROM s3Cluster('cluster_remote', {GRACEFUL_S3_ARGS})
        SETTINGS max_threads = 1, max_block_size = 1
    """


def test_graceful_shutdown_kill_after_data_fails_query(started_cluster):
    """A kill after the client has already received a result row must fail the query.

    Rescheduling would hide a partial result, so this unsuccessful case is the contract.
    `cluster_remote` has two workers. The other worker is stopped from taking tasks, so
    every returned row comes from the worker that is then killed.
    """
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    other = started_cluster.instances["s0_1_0"]
    result = {}
    other.query("SYSTEM STOP SWARM MODE")
    query_thread = _start_http_stream(initiator, _slow_remote_select(), result)
    try:
        _wait_until(
            lambda: len(_streamed_result_rows(result)) > 0 and _worker_query_running(worker),
            30,
            "client never received a result row from the active worker",
        )
        assert _worker_query_running(worker), "worker finished before the kill"
        worker.stop_clickhouse(kill=True)
        query_thread.join(timeout=60)
        assert not query_thread.is_alive()
        assert "error" in result, result
    finally:
        _restore_if_stopped(worker)
        other.query("SYSTEM START SWARM MODE")
        query_thread.join(timeout=30)


def test_graceful_shutdown_kill_before_first_result_row(started_cluster):
    """Kill the only active worker after it started reading and before the client got a row.

    `read_rows` can advance while `sleep` still holds the first result block. A kill in
    that window must not finish as a silent incomplete success.
    """
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    other = started_cluster.instances["s0_1_0"]
    expected = int(_graceful_expected_count(initiator))
    result = {}
    other.query("SYSTEM STOP SWARM MODE")
    query_thread = _start_http_stream(initiator, _slow_remote_select(), result)
    try:
        _wait_until(
            lambda: _worker_read_rows(worker) > 0 and len(_streamed_result_rows(result)) == 0,
            30,
            "worker never started reading before the first result row",
        )
        assert len(_streamed_result_rows(result)) == 0, result
        worker.stop_clickhouse(kill=True)
        query_thread.join(timeout=60)
        assert not query_thread.is_alive()
        if "error" in result:
            return
        assert len(_streamed_result_rows(result)) == expected, result
    finally:
        _restore_if_stopped(worker)
        other.query("SYSTEM START SWARM MODE")
        query_thread.join(timeout=30)


def test_graceful_shutdown_kill_resends_unread_files_to_finished_node(started_cluster):
    """Unread files of a killed worker are read by a new subquery on the node that already finished.

    `s0_0_1` pauses after it has taken a file and before it returns a row. `s0_1_0` finishes
    its own files and ends its secondary query. Killing `s0_0_1` must not fail the query:
    the initiator sends the unread files to `s0_1_0` in a new secondary query.
    """
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    other = started_cluster.instances["s0_1_0"]
    expected = int(_graceful_expected_count(initiator))
    result = {}
    worker.query(f"SYSTEM ENABLE FAILPOINT {HOLD_AFTER_READ_TASK}")
    # The paused worker still looks active, so the other worker must not wait for its files.
    query = _slow_remote_select() + " , lock_object_storage_task_distribution_ms = 0"
    query_thread = _start_http_stream(initiator, query, result)

    def assert_result_still_incomplete():
        assert len(_streamed_result_rows(result)) < expected, result

    _kill_worker_after_it_holds_a_file(
        worker,
        query_thread,
        [other],
        "the other worker never finished its secondary query",
        before_kill=assert_result_still_incomplete,
    )
    assert "error" not in result, result
    assert len(_streamed_result_rows(result)) == expected, result


def _paused_replica_report_readers(initiator):
    value = initiator.query(
        "SELECT count() FROM system.stack_trace "
        "WHERE arrayExists("
        "x -> addressToSymbol(x) LIKE '%notifyPauseAndWaitForResume%', trace) "
        "SETTINGS allow_introspection_functions = 1"
    ).strip()
    return int(value) if value else 0


def test_graceful_shutdown_concurrent_replica_reports_retry_once(started_cluster):
    """Two readers that report completion together must start only one retry subquery.

    `s0_0_1` pauses after it has taken a file. `s0_1_0` finishes and its initiator reader
    pauses after the finish report. Killing `s0_0_1` makes the second reader report the loss
    and pause at the same point. Both readers are then released together. Only one of them
    may open the retry subquery, and the query must still return every row.
    """
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    other = started_cluster.instances["s0_1_0"]
    expected = int(_graceful_expected_count(initiator))
    worker_failpoint = HOLD_AFTER_READ_TASK
    report_failpoint = "remote_query_executor_pause_after_replica_report"
    result = {}
    worker.query(f"SYSTEM ENABLE FAILPOINT {worker_failpoint}")
    initiator.query(f"SYSTEM ENABLE FAILPOINT {report_failpoint}")
    # Two pipeline threads are required: the first reader pauses inside the report, and the
    # second reader must still be able to observe the kill and pause at the same failpoint.
    query = (
        _slow_remote_select()
        + " , lock_object_storage_task_distribution_ms = 0, max_threads = 2"
    )
    query_thread = _start_http_stream(initiator, query, result)
    try:
        worker.query(f"SYSTEM WAIT FAILPOINT {worker_failpoint} PAUSE", timeout=60)
        _wait_secondary_queries_finished(
            [other], "the other worker never finished its secondary query"
        )
        initiator.query(f"SYSTEM WAIT FAILPOINT {report_failpoint} PAUSE", timeout=60)
        assert len(_streamed_result_rows(result)) < expected, result
        worker.stop_clickhouse(kill=True)
        _wait_until(
            lambda: _paused_replica_report_readers(initiator) >= 2,
            30,
            "both replica readers never paused after their completion reports",
        )
        # Disable, rather than notify: the retry subquery reports completion too, and a still
        # enabled pause would stop that second report after both readers have already resumed.
        initiator.query(f"SYSTEM DISABLE FAILPOINT {report_failpoint}")
        query_thread.join(timeout=90)
        assert not query_thread.is_alive()
        assert "error" not in result, result
        assert len(_streamed_result_rows(result)) == expected, result
    finally:
        _cleanup_graceful_retry(
            query_thread, initiator, [report_failpoint], [worker], worker_failpoint
        )


def test_graceful_shutdown_retry_unavailable_candidate_uses_live_replica(started_cluster):
    """A retry replica that died before reconnect must not hide a live finished replica.

    `cluster_simple` has three replicas. `s0_0_1` pauses after it has taken a file.
    The other replicas finish. Killing `s0_0_1` makes the initiator claim a retry replica
    and pause before reconnecting. If that claimed replica is not the initiator, it is
    killed before the reconnect. The initiator must then read the unread files on the
    remaining live replica and return every row.
    """
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    other = started_cluster.instances["s0_1_0"]
    replica_nodes = [initiator, worker, other]
    expected = int(_graceful_expected_count(initiator))
    worker_failpoint = HOLD_AFTER_READ_TASK
    claim_failpoint = "remote_query_executor_pause_after_retry_claim"
    result = {}
    killed = []
    worker.query(f"SYSTEM ENABLE FAILPOINT {worker_failpoint}")
    initiator.query(f"SYSTEM ENABLE FAILPOINT {claim_failpoint}")
    query = _slow_simple_select()
    query_thread = _start_http_stream(initiator, query, result)
    try:
        worker.query(f"SYSTEM WAIT FAILPOINT {worker_failpoint} PAUSE", timeout=60)
        _wait_secondary_queries_finished(
            [other, initiator],
            "finished replicas never ended their secondary queries",
        )
        worker.stop_clickhouse(kill=True)
        killed.append(worker)
        initiator.query(f"SYSTEM WAIT FAILPOINT {claim_failpoint} PAUSE", timeout=60)
        initiator.query("SYSTEM FLUSH LOGS")
        claimed = initiator.query(
            "SELECT extract(message, 'replica ([0-9]+)') FROM system.text_log "
            "WHERE logger_name = 'StorageClusterTaskDistributor' "
            "AND message LIKE 'Retrying unread files on replica%' "
            "ORDER BY event_time_microseconds DESC LIMIT 1"
        ).strip()
        assert claimed != "", "retry claim was not logged"
        claimed_replica = int(claimed)
        assert claimed_replica < len(replica_nodes), claimed
        claimed_node = replica_nodes[claimed_replica]
        # The initiator has to stay up to finish the query. Any other claimed replica
        # can die before the reconnect, and the live finished replica must take over.
        if claimed_node is not initiator:
            claimed_node.stop_clickhouse(kill=True)
            killed.append(claimed_node)
        initiator.query(f"SYSTEM DISABLE FAILPOINT {claim_failpoint}")
        query_thread.join(timeout=90)
        assert not query_thread.is_alive()
        assert "error" not in result, result
        assert len(_streamed_result_rows(result)) == expected, result
    finally:
        _cleanup_graceful_retry(
            query_thread,
            initiator,
            [claim_failpoint],
            [worker],
            worker_failpoint,
            extra_restore=[node for node in killed if node is not worker],
        )


def test_graceful_shutdown_retry_loss_before_data_does_not_replay_finished_files(started_cluster):
    """A retry that loses its connection before returning data must not reread finished files.

    `s0_0_1` pauses after it has taken a file. The other replicas finish and keep the files
    they already returned. Killing `s0_0_1` starts a retry on one of those finished replicas.
    Dropping that retry connection before the retry returns a row reschedules the replica.
    Only files taken by the retry may be read again. The query must return every row once.
    """
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    other = started_cluster.instances["s0_1_0"]
    expected = int(_graceful_expected_count(initiator))
    worker_failpoint = HOLD_AFTER_READ_TASK
    claim_failpoint = "remote_query_executor_pause_after_retry_claim"
    drop_failpoint = "remote_query_executor_lose_connection_before_data"
    result = {}
    worker.query(f"SYSTEM ENABLE FAILPOINT {worker_failpoint}")
    initiator.query(f"SYSTEM ENABLE FAILPOINT {claim_failpoint}")
    query = _slow_simple_select()
    query_thread = _start_http_stream(initiator, query, result)
    try:
        worker.query(f"SYSTEM WAIT FAILPOINT {worker_failpoint} PAUSE", timeout=60)
        _wait_secondary_queries_finished(
            [other, initiator],
            "finished replicas never ended their secondary queries",
        )
        worker.stop_clickhouse(kill=True)
        initiator.query(f"SYSTEM WAIT FAILPOINT {claim_failpoint} PAUSE", timeout=60)
        initiator.query(f"SYSTEM ENABLE FAILPOINT {drop_failpoint}")
        initiator.query(f"SYSTEM DISABLE FAILPOINT {claim_failpoint}")
        query_thread.join(timeout=90)
        assert not query_thread.is_alive()
        assert "error" not in result, result
        rows = _streamed_result_rows(result)
        dropped = _text_log_count(
            initiator, "%Dropping retry connection before data%"
        )
        assert dropped > 0, "retry connection was not dropped before data"
        assert len(rows) == expected, result
        assert len(set(rows)) == expected, result
    finally:
        _cleanup_graceful_retry(
            query_thread,
            initiator,
            [claim_failpoint, drop_failpoint],
            [worker],
            worker_failpoint,
        )


def test_graceful_shutdown_query_after_middle_node_is_gone(started_cluster):
    """A new query after the middle cluster node is killed must still return every row.

    `cluster_simple` enumerates `s0_0_1` between `s0_0_0` and `s0_1_0`, so skipping
    the dead node must not drop files assigned to the remaining replica.
    """
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    expected = _graceful_expected_count(initiator)
    try:
        worker.query("SYSTEM STOP SWARM MODE")
        worker.stop_clickhouse(kill=True)
        result = initiator.query(_graceful_count_sql("cluster_simple"), timeout=60)
        assert result == expected
    finally:
        _restore_if_stopped(worker)


def test_graceful_shutdown_two_level_group_by_matches_local_read(started_cluster):
    """A healthy swarm aggregation must match a local two-level GROUP BY.

    The initiator streams remote buckets instead of holding the whole remote result.
    """
    initiator = started_cluster.instances["s0_0_0"]
    group_by = f"""
        SELECT name, value % 4 AS bucket, count()
        FROM {{source}}
        GROUP BY name, bucket
        ORDER BY name, bucket
    """
    expected = initiator.query(
        group_by.format(source=f"s3({GRACEFUL_S3_ARGS})")
        + """
        SETTINGS group_by_two_level_threshold = 1, group_by_two_level_threshold_bytes = 1
        """
    )
    result = initiator.query(
        group_by.format(source=f"s3Cluster('cluster_simple', {GRACEFUL_S3_ARGS})")
        + """
        SETTINGS distributed_aggregation_memory_efficient = 1,
            group_by_two_level_threshold = 1,
            group_by_two_level_threshold_bytes = 1
        """
    )
    assert result == expected


def test_graceful_shutdown_spilled_totals_keeps_aggregation_info(started_cluster):
    """A spilled swarm bucket must keep aggregation metadata for WITH TOTALS.

    `WITH TOTALS` leaves the merge unfinalized. If the holder spills a bucket and
    rebuilds it from columns only, `TotalsHavingTransform` raises `LOGICAL_ERROR`
    when the overflow row is enabled. The query must match a local read.
    """
    initiator = started_cluster.instances["s0_0_0"]
    group_by = """
        SELECT name, count()
        FROM {source}
        GROUP BY name WITH TOTALS
        ORDER BY name
    """
    settings = """
        SETTINGS distributed_aggregation_memory_efficient = 1,
            group_by_two_level_threshold = 1,
            group_by_two_level_threshold_bytes = 1,
            max_rows_to_group_by = 1,
            group_by_overflow_mode = 'any',
            totals_mode = 'after_having_auto',
            max_bytes_before_external_group_by = 1
    """
    pipeline = initiator.query(
        "EXPLAIN PIPELINE "
        + group_by.format(source=f"s3Cluster('cluster_simple', {GRACEFUL_S3_ARGS})")
        + settings
    )
    assert "MergingRepeatedAggregationBucketsTransform" in pipeline
    expected = initiator.query(
        group_by.format(source=f"s3({GRACEFUL_S3_ARGS})") + settings
    )
    result = initiator.query(
        group_by.format(source=f"s3Cluster('cluster_simple', {GRACEFUL_S3_ARGS})") + settings
    )
    assert result == expected


def test_graceful_shutdown_spill_counts_aggregate_state_arenas(started_cluster):
    """Spill must count aggregate-state arenas held by the swarm bucket holder.

    A swarm memory-efficient merge stays unfinalized until the holder emits a
    bucket. `mergeBlocks` then keeps the state payload in foreign arenas, and
    `ColumnAggregateFunction.allocatedBytes` omits those arenas. A `groupArray`
    query whose arena bytes exceed the spill threshold must still match a local
    read, and the initiator memory must stay near the spill threshold.
    """
    initiator = started_cluster.instances["s0_0_0"]
    object_key = f"data/graceful_arena_{uuid.uuid4().hex}.csv"
    path = f"http://minio1:9001/root/{object_key}"
    initiator.query(
        f"""
        INSERT INTO FUNCTION s3('{path}', 'minio', '{minio_secret_key}', 'CSV', 'k UInt32, s String')
        SELECT number % 4000, repeat('x', 500)
        FROM numbers(200000)
        SETTINGS s3_truncate_on_insert = 1
        """
    )
    args = f"'{path}', 'minio', '{minio_secret_key}', 'CSV', 'k UInt32, s String'"
    group_by = """
        SELECT count(), sum(array_size)
        FROM
        (
            SELECT k, length(groupArray(s)) AS array_size
            FROM {source}
            GROUP BY k
        )
    """
    settings = """
        SETTINGS distributed_aggregation_memory_efficient = 1,
            group_by_two_level_threshold = 1,
            group_by_two_level_threshold_bytes = 1,
            max_bytes_before_external_group_by = 2000000
    """
    pipeline = initiator.query(
        "EXPLAIN PIPELINE "
        + group_by.format(source=f"s3Cluster('cluster_simple', {args})")
        + settings
    )
    assert "MergingRepeatedAggregationBucketsTransform" in pipeline
    expected = initiator.query(
        group_by.format(source=f"s3({args})")
        + """
        SETTINGS distributed_aggregation_memory_efficient = 1,
            group_by_two_level_threshold = 1,
            group_by_two_level_threshold_bytes = 1
        """
    )
    query_id = "graceful_arena_" + uuid.uuid4().hex
    result = initiator.query(
        group_by.format(source=f"s3Cluster('cluster_simple', {args})") + settings,
        query_id=query_id,
    )
    assert result == expected
    initiator.query("SYSTEM FLUSH LOGS")
    memory_usage = int(
        initiator.query(
            f"""
            SELECT memory_usage
            FROM system.query_log
            WHERE query_id = '{query_id}' AND type = 'QueryFinish' AND is_initial_query
            """
        )
    )
    # The held `groupArray` payload is about 100 MB. Counting those arenas makes
    # the holder spill, and the initiator peak stays far below that payload.
    assert memory_usage < 40000000, memory_usage



def test_graceful_shutdown_retry_two_level_group_by_streams_restarted_buckets(started_cluster):
    """A retry that restarts two-level buckets must not hold that pass until EOF.

    The surviving replicas finish their original streams first, so the grouping
    transform has already advanced its bucket cursors. Killing the holder sends
    the unread files to one of those replicas, and the new subquery numbers
    buckets from the start again. Those restarted buckets must reach the
    spillable holder while the retry is still running. The query uses a large
    `groupArray` payload and a low spill threshold, and the initiator peak must
    stay far below that payload.
    """
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    other = started_cluster.instances["s0_1_0"]
    object_prefix = f"data/graceful_retry_arena_{uuid.uuid4().hex}"
    # Sixteen files keep the stable distributor from handing every file to one
    # replica before `s0_0_1` asks. Four files were taken that way, and the
    # worker never paused after a read task.
    for part in range(16):
        path = f"http://minio1:9001/root/{object_prefix}_{part}.csv"
        initiator.query(
            f"""
            INSERT INTO FUNCTION s3('{path}', 'minio', '{minio_secret_key}', 'CSV', 'k UInt32, s String')
            SELECT number % 4000, repeat('x', 500)
            FROM numbers({part}, 12500)
            SETTINGS s3_truncate_on_insert = 1
            """
        )
    args = (
        f"'http://minio1:9001/root/{object_prefix}_*.csv', "
        f"'minio', '{minio_secret_key}', 'CSV', 'k UInt32, s String'"
    )
    group_by = """
        SELECT count(), sum(array_size)
        FROM
        (
            SELECT k, length(groupArray(s)) AS array_size
            FROM {source}
            GROUP BY k
        )
    """
    settings = """
        SETTINGS max_threads = 2,
            lock_object_storage_task_distribution_ms = 0,
            distributed_aggregation_memory_efficient = 1,
            group_by_two_level_threshold = 1,
            group_by_two_level_threshold_bytes = 1,
            max_bytes_before_external_group_by = 2000000
    """
    expected = initiator.query(
        group_by.format(source=f"s3({args})")
        + """
        SETTINGS distributed_aggregation_memory_efficient = 1,
            group_by_two_level_threshold = 1,
            group_by_two_level_threshold_bytes = 1
        """
    )
    hold_failpoint = HOLD_AFTER_READ_TASK
    query_id = "graceful_retry_arena_" + uuid.uuid4().hex
    # `cluster_remote` leaves the initiator out of the read, so the surviving
    # worker is the replica that finishes the first bucket pass.
    query = group_by.format(source=f"s3Cluster('cluster_remote', {args})") + settings
    result = {}

    def run_query():
        try:
            result["value"] = initiator.query(query, query_id=query_id, timeout=180)
        except Exception as ex:
            result["error"] = str(ex)

    worker.query(f"SYSTEM ENABLE FAILPOINT {hold_failpoint}")
    query_thread = threading.Thread(target=run_query)
    query_thread.start()
    try:
        worker.query(f"SYSTEM WAIT FAILPOINT {hold_failpoint} PAUSE", timeout=60)
        # The survivor can finish on its own server while the initiator is still
        # blocked behind the held replica. Waiting on the initiator finish report
        # deadlocks that pipeline for a large `groupArray` payload.
        _wait_secondary_queries_finished(
            [other],
            "the surviving worker never finished its secondary query",
        )
        worker.stop_clickhouse(kill=True)
        query_thread.join(timeout=180)
        assert not query_thread.is_alive()
        assert "error" not in result, result
        assert result.get("value") == expected, result
        initiator.query("SYSTEM FLUSH LOGS")
        memory_usage = int(
            initiator.query(
                f"""
                SELECT memory_usage
                FROM system.query_log
                WHERE query_id = '{query_id}' AND type = 'QueryFinish' AND is_initial_query
                """
            )
        )
        # The unread retry payload is tens of megabytes of `groupArray` states.
        # Streaming those restarted buckets lets the holder spill them.
        assert memory_usage < 40000000, memory_usage
    finally:
        _cleanup_graceful_retry(query_thread, initiator, [], [worker], hold_failpoint)


def test_graceful_shutdown_retry_two_level_group_by_keeps_bucket_stream(started_cluster):
    """A retry subquery must not restart two-level buckets on the same remote source.

    `s0_0_1` pauses after it has taken a file. The other replicas finish their own files,
    and the initiator can merge buckets from those finished streams. Killing `s0_0_1`
    sends the unread files to a replica that already finished. That replica's new
    subquery numbers buckets from the start again. The query must still return the
    same groups as a local read.
    """
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    other = started_cluster.instances["s0_1_0"]
    failpoint = HOLD_AFTER_READ_TASK
    group_by = f"""
        SELECT name, value % 4 AS bucket, count()
        FROM {{source}}
        GROUP BY name, bucket
        ORDER BY name, bucket
    """
    expected = initiator.query(
        group_by.format(source=f"s3({GRACEFUL_S3_ARGS})")
        + """
        SETTINGS group_by_two_level_threshold = 1, group_by_two_level_threshold_bytes = 1
        """
    )
    query = (
        group_by.format(source=f"s3Cluster('cluster_simple', {GRACEFUL_S3_ARGS})")
        + """
        SETTINGS max_threads = 3,
            lock_object_storage_task_distribution_ms = 0,
            distributed_aggregation_memory_efficient = 1,
            group_by_two_level_threshold = 1,
            group_by_two_level_threshold_bytes = 1
        """
    )
    result = {}
    worker.query(f"SYSTEM ENABLE FAILPOINT {failpoint}")
    query_thread = _start_query_thread(initiator, query, result)
    _kill_worker_after_it_holds_a_file(
        worker,
        query_thread,
        [other],
        "the other worker never finished its secondary query",
    )
    assert "error" not in result, result
    assert result.get("value") == expected, result


def test_graceful_shutdown_cancel_during_retry_start(started_cluster):
    """Cancelling a swarm query while the unread-file retry starts must not crash the initiator.

    `s0_0_1` pauses after it has taken a file. The other replicas finish, and killing
    `s0_0_1` makes the initiator claim a retry replica and pause before it replaces the
    finished connection. The query is cancelled in that window. After the reader resumes,
    it must observe the cancellation and leave the initiator able to answer queries.
    """
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    other = started_cluster.instances["s0_1_0"]
    worker_failpoint = HOLD_AFTER_READ_TASK
    claim_failpoint = "remote_query_executor_pause_after_retry_claim"
    query_id = uuid.uuid4().hex
    result = {}
    worker.query(f"SYSTEM ENABLE FAILPOINT {worker_failpoint}")
    initiator.query(f"SYSTEM ENABLE FAILPOINT {claim_failpoint}")
    query = _slow_simple_select()

    def run_query():
        url = f"http://{initiator.ip_address}:8123/?query_id={query_id}"
        request = urllib.request.Request(url, data=query.encode("utf-8"), method="POST")
        try:
            with urllib.request.urlopen(request, timeout=120) as response:
                result["value"] = response.read().decode("utf-8", errors="replace")
        except urllib.error.HTTPError as ex:
            result["error"] = ex.read().decode("utf-8", errors="replace") or str(ex)
        except Exception as ex:
            result["error"] = str(ex)

    query_thread = threading.Thread(target=run_query)
    query_thread.start()
    try:
        worker.query(f"SYSTEM WAIT FAILPOINT {worker_failpoint} PAUSE", timeout=60)
        _wait_secondary_queries_finished(
            [other, initiator],
            "finished replicas never ended their secondary queries",
        )
        worker.stop_clickhouse(kill=True)
        initiator.query(f"SYSTEM WAIT FAILPOINT {claim_failpoint} PAUSE", timeout=60)
        initiator.query(f"KILL QUERY WHERE query_id = '{query_id}' ASYNC")
        initiator.query(f"SYSTEM DISABLE FAILPOINT {claim_failpoint}")
        query_thread.join(timeout=90)
        assert not query_thread.is_alive()
        assert initiator.query("SELECT 1") == "1\n"
        assert (
            int(
                initiator.query(
                    f"SELECT count() FROM system.processes WHERE query_id = '{query_id}'"
                )
            )
            == 0
        )
    finally:
        _cleanup_graceful_retry(
            query_thread, initiator, [claim_failpoint], [worker], worker_failpoint
        )


def test_graceful_shutdown_stop_without_drain_then_kill(started_cluster):
    """`SYSTEM STOP SWARM MODE` does not wait for in-flight files.

    Killing immediately after stop, while a slow query is still reading, is expected
    to fail. The operator has to drain before the kill.
    """
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    other = started_cluster.instances["s0_1_0"]
    result = {}
    other.query("SYSTEM STOP SWARM MODE")
    query_thread = _start_http_stream(initiator, _slow_remote_select(), result)
    try:
        _wait_until(
            lambda: len(_streamed_result_rows(result)) > 0 and _worker_query_running(worker),
            30,
            "client never received a result row from the active worker",
        )
        worker.query("SYSTEM STOP SWARM MODE")
        assert _worker_query_running(worker), "worker finished before the kill"
        worker.stop_clickhouse(kill=True)
        query_thread.join(timeout=60)
        assert not query_thread.is_alive()
        assert "error" in result, result
    finally:
        _restore_if_stopped(worker)
        other.query("SYSTEM START SWARM MODE")
        query_thread.join(timeout=30)


def test_graceful_shutdown_ignored_worker_exception_does_not_succeed_incomplete(started_cluster):
    """An ignored worker exception must not finish a swarm read with files unread.

    `throwIf(value = 0)` fails the replica that reads that file before it returns a row.
    With `skip_unavailable_shards_mode = unavailable_or_exception_before_processing`,
    the initiator ignores that exception. The query must fail instead of returning a
    successful incomplete result.
    """
    initiator = started_cluster.instances["s0_0_0"]
    query = f"""
        SELECT value, name
        FROM s3Cluster('cluster_simple', {GRACEFUL_S3_ARGS})
        WHERE throwIf(value = 0, 'audit worker failure')
        SETTINGS skip_unavailable_shards = 1,
            skip_unavailable_shards_mode = 'unavailable_or_exception_before_processing',
            max_threads = 3
    """
    error = ""
    value = ""
    try:
        value = initiator.query(query, timeout=60)
    except QueryRuntimeException as ex:
        error = str(ex)
    assert error, f"query succeeded with an incomplete result: {value!r}"
    assert (
        "Cannot read all data" in error
        or "CANNOT_READ_ALL_DATA" in error
        or "audit worker failure" in error
    ), error
    assert initiator.query("SELECT 1") == "1\n"


def test_graceful_shutdown_accumulating_group_by_skips_bucket_holder(started_cluster):
    """Without the memory-efficient merge, swarm aggregation uses the accumulating merge.

    That merge keeps every chunk until the inputs finish, so a retry can append another
    bucket pass without `MergingRepeatedAggregationBucketsTransform`.
    """
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    other = started_cluster.instances["s0_1_0"]
    failpoint = HOLD_AFTER_READ_TASK
    group_by = """
        SELECT name, count()
        FROM {source}
        GROUP BY name
        ORDER BY name
    """
    settings = """
        SETTINGS distributed_aggregation_memory_efficient = 0,
            group_by_two_level_threshold = 1,
            group_by_two_level_threshold_bytes = 1
    """
    pipeline = initiator.query(
        "EXPLAIN PIPELINE "
        + group_by.format(source=f"s3Cluster('cluster_simple', {GRACEFUL_S3_ARGS})")
        + settings
    )
    assert "MergingAggregatedTransform" in pipeline
    assert "MergingRepeatedAggregationBucketsTransform" not in pipeline
    expected = initiator.query(group_by.format(source=f"s3({GRACEFUL_S3_ARGS})") + settings)
    healthy = initiator.query(
        group_by.format(source=f"s3Cluster('cluster_simple', {GRACEFUL_S3_ARGS})") + settings
    )
    assert healthy == expected

    query = (
        group_by.format(source=f"s3Cluster('cluster_simple', {GRACEFUL_S3_ARGS})")
        + settings
        + ", max_threads = 3, lock_object_storage_task_distribution_ms = 0"
    )
    result = {}
    worker.query(f"SYSTEM ENABLE FAILPOINT {failpoint}")
    query_thread = _start_query_thread(initiator, query, result)
    _kill_worker_after_it_holds_a_file(
        worker,
        query_thread,
        [other],
        "the other worker never finished its secondary query",
    )
    assert "error" not in result, result
    assert result.get("value") == expected, result


def test_graceful_shutdown_retry_send_failure_uses_next_replica(started_cluster):
    """A retry whose query send fails must be abandoned so another finished replica can read.

    `cluster_simple` has three replicas. `s0_0_1` pauses after it has taken a file.
    The other replicas finish. Killing `s0_0_1` claims a retry replica. The first retry
    send then fails with a transport error. The initiator must abandon that replica and
    read the unread files on the remaining finished replica.
    """
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    other = started_cluster.instances["s0_1_0"]
    expected = initiator.query(f"SELECT count() FROM s3({GRACEFUL_S3_ARGS})")
    worker_failpoint = HOLD_AFTER_READ_TASK
    send_failpoint = "remote_query_executor_fail_retry_send"
    query = f"""
        SELECT count() FROM s3Cluster('cluster_simple', {GRACEFUL_S3_ARGS})
        SETTINGS max_threads = 3, lock_object_storage_task_distribution_ms = 0
    """
    result = {}
    worker.query(f"SYSTEM ENABLE FAILPOINT {worker_failpoint}")
    initiator.query(f"SYSTEM ENABLE FAILPOINT {send_failpoint}")
    query_thread = _start_query_thread(initiator, query, result)
    try:
        worker.query(f"SYSTEM WAIT FAILPOINT {worker_failpoint} PAUSE", timeout=60)
        _wait_secondary_queries_finished(
            [other, initiator],
            "finished replicas never ended their secondary queries",
        )
        worker.stop_clickhouse(kill=True)
        query_thread.join(timeout=90)
        assert not query_thread.is_alive()
        assert "error" not in result, result
        assert result.get("value") == expected, result
        failed_sends = _text_log_count(
            initiator, "%Failed to send the retry query to replica%"
        )
        assert failed_sends > 0, "retry send failure was not handled"
        started_retries = _text_log_count(
            initiator, "%Started a new secondary query on replica%"
        )
        assert started_retries > 0, "no replica started the retry after the failed send"
    finally:
        _cleanup_graceful_retry(
            query_thread, initiator, [send_failpoint], [worker], worker_failpoint
        )


def test_graceful_shutdown_cancel_after_retry_send_failure(started_cluster):
    """Cancelling after a failed retry send must not start the next retry replica.

    `cluster_simple` has three replicas. `s0_0_1` pauses after it has taken a file.
    The other replicas finish. Killing `s0_0_1` claims a retry replica, and that
    send fails. The initiator then pauses before claiming the next replica. A
    cancel in that window must latch, and the query must stop without starting
    another secondary query.
    """
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    other = started_cluster.instances["s0_1_0"]
    worker_failpoint = HOLD_AFTER_READ_TASK
    send_failpoint = "remote_query_executor_fail_retry_send"
    pause_failpoint = "remote_query_executor_pause_after_retry_send_failure"
    query_id = uuid.uuid4().hex
    result = {}
    worker.query(f"SYSTEM ENABLE FAILPOINT {worker_failpoint}")
    initiator.query(f"SYSTEM ENABLE FAILPOINT {send_failpoint}")
    initiator.query(f"SYSTEM ENABLE FAILPOINT {pause_failpoint}")
    query = _slow_simple_select()

    def run_query():
        url = f"http://{initiator.ip_address}:8123/?query_id={query_id}"
        request = urllib.request.Request(url, data=query.encode("utf-8"), method="POST")
        try:
            with urllib.request.urlopen(request, timeout=120) as response:
                result["value"] = response.read().decode("utf-8", errors="replace")
        except urllib.error.HTTPError as ex:
            result["error"] = ex.read().decode("utf-8", errors="replace") or str(ex)
        except Exception as ex:
            result["error"] = str(ex)

    query_thread = threading.Thread(target=run_query)
    query_thread.start()
    try:
        worker.query(f"SYSTEM WAIT FAILPOINT {worker_failpoint} PAUSE", timeout=60)
        _wait_secondary_queries_finished(
            [other, initiator],
            "finished replicas never ended their secondary queries",
        )
        worker.stop_clickhouse(kill=True)
        initiator.query(f"SYSTEM WAIT FAILPOINT {pause_failpoint} PAUSE", timeout=60)
        initiator.query("SYSTEM FLUSH LOGS")
        started_before = int(
            initiator.query(
                f"""
                SELECT count()
                FROM system.text_log
                WHERE query_id = '{query_id}'
                  AND message LIKE '%Started a new secondary query on replica%'
                """
            )
        )
        initiator.query(f"KILL QUERY WHERE query_id = '{query_id}' ASYNC")
        # `KILL QUERY ... ASYNC` returns before cancellation reaches the paused reader.
        _wait_until(
            lambda: int(
                initiator.query(
                    f"""
                    SELECT count()
                    FROM system.processes
                    WHERE query_id = '{query_id}' AND NOT is_cancelled
                    """
                )
            )
            == 0,
            30,
            "the query was not cancelled while the retry reader was paused",
        )
        initiator.query(f"SYSTEM DISABLE FAILPOINT {pause_failpoint}")
        query_thread.join(timeout=90)
        assert not query_thread.is_alive()
        assert initiator.query("SELECT 1") == "1\n"
        assert (
            int(
                initiator.query(
                    f"SELECT count() FROM system.processes WHERE query_id = '{query_id}'"
                )
            )
            == 0
        )
        initiator.query("SYSTEM FLUSH LOGS")
        started_after = int(
            initiator.query(
                f"""
                SELECT count()
                FROM system.text_log
                WHERE query_id = '{query_id}'
                  AND message LIKE '%Started a new secondary query on replica%'
                """
            )
        )
        assert started_after == started_before, (started_before, started_after, result)
    finally:
        _cleanup_graceful_retry(
            query_thread,
            initiator,
            [send_failpoint, pause_failpoint],
            [worker],
            worker_failpoint,
        )


def test_graceful_shutdown_last_retry_send_failure_fails_closed(started_cluster):
    """A failed retry send on the last remaining replica must fail with unread files.

    `cluster_remote` has two workers and the query reads one file. One worker pauses
    after it takes that file. The other worker finishes. Killing the holder claims
    the survivor for the retry. The retry send then fails. The query must fail with
    `Cannot read all data`, not `All replicas were marked as lost`.
    """
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    other = started_cluster.instances["s0_1_0"]
    workers = [worker, other]
    file_args = (
        "'http://minio1:9001/root/data/graceful/part0.csv', "
        f"'minio', '{minio_secret_key}', 'CSV', 'value UInt32, name String'"
    )
    expected = initiator.query(f"SELECT count() FROM s3({file_args})")
    send_failpoint = "remote_query_executor_fail_retry_send"
    query = f"""
        SELECT count() FROM s3Cluster('cluster_remote', {file_args})
        SETTINGS max_threads = 2, lock_object_storage_task_distribution_ms = 0
    """
    result = {}
    for node in workers:
        node.query(f"SYSTEM ENABLE FAILPOINT {HOLD_AFTER_READ_TASK}")
    initiator.query(f"SYSTEM ENABLE FAILPOINT {send_failpoint}")
    query_thread = _start_query_thread(initiator, query, result)
    try:
        _wait_until(
            lambda: any(
                node.get_process_pid("clickhouse") is not None
                and not _secondary_queries_finished([node])
                for node in workers
            ),
            60,
            "no worker took the file",
        )
        holders = [
            node
            for node in workers
            if node.get_process_pid("clickhouse") is not None
            and not _secondary_queries_finished([node])
        ]
        assert len(holders) == 1, holders
        killed = holders[0]
        survivor = other if killed is worker else worker
        _wait_secondary_queries_finished(
            [survivor], "the idle replica never finished before the loss"
        )
        killed.stop_clickhouse(kill=True)
        survivor.query(f"SYSTEM DISABLE FAILPOINT {HOLD_AFTER_READ_TASK}")
        query_thread.join(timeout=90)
        assert not query_thread.is_alive()
        error = result.get("error", "")
        assert error, result
        assert result.get("value") != expected, result
        assert "Cannot read all data" in error, error
        assert "All replicas were marked as lost" not in error, error
    finally:
        _cleanup_graceful_retry(
            query_thread, initiator, [send_failpoint], workers, HOLD_AFTER_READ_TASK
        )


def test_graceful_shutdown_last_replica_loss_with_unread_files_fails_closed(started_cluster):
    """Losing the last replica while iterator files remain must fail with unread files.

    `cluster_remote` has two workers and the query reads the graceful glob. Both
    workers pause after they take a file, so the iterator still has unread files.
    Killing both workers leaves no replica to hash those files onto. The query
    must fail with `Cannot read all data`, not `LOGICAL_ERROR`.
    """
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    other = started_cluster.instances["s0_1_0"]
    workers = [worker, other]
    expected = _graceful_expected_count(initiator)
    query = f"""
        SELECT count() FROM s3Cluster('cluster_remote', {GRACEFUL_S3_ARGS})
        SETTINGS max_threads = 2, lock_object_storage_task_distribution_ms = 0
    """
    result = {}
    for node in workers:
        node.query(f"SYSTEM ENABLE FAILPOINT {HOLD_AFTER_READ_TASK}")
    query_thread = _start_query_thread(initiator, query, result)
    try:
        for node in workers:
            node.query(f"SYSTEM WAIT FAILPOINT {HOLD_AFTER_READ_TASK} PAUSE", timeout=60)
        worker.stop_clickhouse(kill=True)
        other.stop_clickhouse(kill=True)
        query_thread.join(timeout=90)
        assert not query_thread.is_alive()
        error = result.get("error", "")
        assert error, result
        assert result.get("value") != expected, result
        assert "Cannot read all data" in error, error
        assert "LOGICAL_ERROR" not in error, error
        assert "No active replicas" not in error, error
    finally:
        _cleanup_graceful_retry(query_thread, initiator, [], workers, HOLD_AFTER_READ_TASK)


def test_graceful_shutdown_zero_file_replica_finishes_after_loss(started_cluster):
    """A replica that received no file must still retry unread files after a later loss.

    `cluster_remote` has two workers and the query reads one file. One worker pauses
    after it takes that file. The other worker receives no task and reaches
    `EndOfStream`. The initiator pauses before reporting that finish. Killing the
    worker that holds the file reschedules it. Only then is the idle replica reported
    finished. That replica took no file on the original pass, so it must still be
    claimed for the retry and the query must return the file.
    """
    initiator = started_cluster.instances["s0_0_0"]
    worker = started_cluster.instances["s0_0_1"]
    other = started_cluster.instances["s0_1_0"]
    workers = [worker, other]
    hold_failpoint = HOLD_AFTER_READ_TASK
    finish_failpoint = "remote_query_executor_pause_before_replica_finish"
    file_args = (
        "'http://minio1:9001/root/data/graceful/part0.csv', "
        f"'minio', '{minio_secret_key}', 'CSV', 'value UInt32, name String'"
    )
    expected = initiator.query(f"SELECT count() FROM s3({file_args})")
    query = f"""
        SELECT count() FROM s3Cluster('cluster_remote', {file_args})
        SETTINGS max_threads = 2, lock_object_storage_task_distribution_ms = 0
    """
    result = {}
    for node in workers:
        node.query(f"SYSTEM ENABLE FAILPOINT {hold_failpoint}")
    initiator.query(f"SYSTEM ENABLE FAILPOINT {finish_failpoint}")
    query_thread = _start_query_thread(initiator, query, result)
    try:
        initiator.query(f"SYSTEM WAIT FAILPOINT {finish_failpoint} PAUSE", timeout=60)
        holders = [
            node
            for node in workers
            if node.get_process_pid("clickhouse") is not None
            and not _secondary_queries_finished([node])
        ]
        assert len(holders) == 1, holders
        killed = holders[0]
        survivor = other if killed is worker else worker
        rescheduled_before = _text_log_count(
            initiator, "%tasks are returned to queue%"
        )
        killed.stop_clickhouse(kill=True)

        def lost_replica_rescheduled():
            return (
                _text_log_count(initiator, "%tasks are returned to queue%")
                > rescheduled_before
            )

        _wait_until(
            lost_replica_rescheduled,
            60,
            "initiator never rescheduled the lost replica",
        )
        # The retry runs on the surviving worker. Leaving the hold failpoint enabled
        # would pause that worker again after it takes the rescheduled file.
        survivor.query(f"SYSTEM DISABLE FAILPOINT {hold_failpoint}")
        initiator.query(f"SYSTEM DISABLE FAILPOINT {finish_failpoint}")
        query_thread.join(timeout=90)
        assert not query_thread.is_alive()
        assert "error" not in result, result
        assert result.get("value") == expected, result
    finally:
        _cleanup_graceful_retry(
            query_thread, initiator, [finish_failpoint], workers, hold_failpoint
        )

