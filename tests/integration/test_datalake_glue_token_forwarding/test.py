import json
import logging
import os
import time
import uuid
from contextlib import contextmanager

import jwt
import pytest
from pyiceberg.catalog import load_catalog
from pyiceberg.partitioning import PartitionField, PartitionSpec
from pyiceberg.schema import Schema
from pyiceberg.transforms import IdentityTransform
from pyiceberg.types import LongType, NestedField, StringType

from helpers.cluster import ClickHouseCluster
from helpers.config_cluster import minio_access_key, minio_secret_key
from helpers.export_partition_helpers import make_rmt, wait_for_export_status
from helpers.mock_servers import start_mock_servers

SECRET = "glue_token_forwarding_secret"
BASE_URL = "http://glue:3000"
ROLE_ARN = "arn:aws:iam::123456789012:role/data-lake-reader"
STS_CONTAINER = "sts"
WAREHOUSE_ENDPOINT = "http://minio1:9001/warehouse-glue"

DATABASE_SETTINGS = {
    "catalog_type": "glue",
    "warehouse": "test",
    "region": "us-east-1",
    "aws_role_arn": ROLE_ARN,
    "aws_sts_endpoint": f"http://{STS_CONTAINER}:80",
    "oauth_forward_user_token": "1",
}


def make_token(user):
    return jwt.encode({"sub": user}, SECRET, algorithm="HS256")


@pytest.fixture(scope="module")
def started_cluster():
    # The tests register Iceberg tables in the mock Glue (moto) with `pyiceberg`, which signs its requests with the
    # credentials it finds in the environment. Moto accepts any non-empty ones.
    os.environ["AWS_ACCESS_KEY_ID"] = "testing"
    os.environ["AWS_SECRET_ACCESS_KEY"] = "testing"
    cluster = ClickHouseCluster(__file__)
    try:
        cluster.add_instance(
            "node1",
            main_configs=["configs/token_forwarding.xml"],
            user_configs=["configs/users.xml"],
            stay_alive=True,
            with_glue_catalog=True,
            with_zookeeper=True,
            keeper_required_feature_flags=["multi_read"],
        )

        sts = cluster.add_instance(
            name=STS_CONTAINER,
            hostname=STS_CONTAINER,
            image="altinityinfra/python-bottle",
            tag=os.environ.get("DOCKER_PYTHON_BOTTLE_TAG", "latest"),
            stay_alive=True,
        )
        sts.stop_clickhouse(kill=True)

        logging.info("Starting cluster...")
        cluster.start()
        start_mock_servers(
            cluster,
            os.path.join(os.path.dirname(__file__), "s3_mocks"),
            [("mock_sts.py", STS_CONTAINER, "80")],
        )

        node = cluster.instances["node1"]
        node.query("CREATE ROLE IF NOT EXISTS token_users")
        node.query("GRANT SHOW, SELECT, INSERT, ALTER EXPORT PARTITION, ALTER EXPORT PART ON *.* TO token_users")

        yield cluster
    finally:
        cluster.shutdown()


def sts_log(started_cluster, path):
    output = started_cluster.exec_in_container(
        started_cluster.get_container_id(STS_CONTAINER),
        [
            "python3",
            "-c",
            "import urllib.request;"
            f"print(urllib.request.urlopen('http://localhost:80/{path}').read().decode())",
        ],
    )
    return json.loads(output)


def sts_requests(started_cluster):
    """`AssumeRoleWithWebIdentity` requests: one per user session."""
    return sts_log(started_cluster, "_requests")


def sts_assume_role_requests(started_cluster):
    """`AssumeRole` requests: made by ClickHouse itself, signed with the base credentials of the database."""
    return sts_log(started_cluster, "_assume_role_requests")


@pytest.fixture(autouse=True)
def clean_sts_log(started_cluster):
    started_cluster.exec_in_container(
        started_cluster.get_container_id(STS_CONTAINER),
        [
            "python3",
            "-c",
            "import urllib.request; urllib.request.urlopen('http://localhost:80/_reset').read()",
        ],
    )


def create_database_query(name, **overrides):
    settings = {**DATABASE_SETTINGS, **overrides}
    return (
        f"DROP DATABASE IF EXISTS {name}; "
        f"CREATE DATABASE {name} ENGINE = DataLakeCatalog('{BASE_URL}') "
        f"SETTINGS {','.join(k + '=' + repr(v) for k, v in settings.items())}"
    )


def create_database(node, name):
    node.query(create_database_query(name), settings={"allow_database_glue_catalog": 1})


def query_with_token(node, token, sql, **kwargs):
    response = node.http_request(
        "", method="POST", data=sql, headers={"Authorization": f"Bearer {token}"}, **kwargs
    )
    response.raise_for_status()
    return response.text


def test_user_tokens_are_exchanged_into_separate_sts_sessions(started_cluster):
    node = started_cluster.instances["node1"]
    db = f"glue_{uuid.uuid4().hex[:8]}"
    create_database(node, db)

    token = make_token("alice")
    query_with_token(node, token, f"SHOW TABLES FROM {db}")

    query_with_token(node, make_token("bob"), f"SHOW TABLES FROM {db}")
    sessions = sts_requests(started_cluster)
    assert sorted(request["role_session_name"] for request in sessions) == ["alice", "bob"]
    assert {request["web_identity_token"] for request in sessions} == {token, make_token("bob")}
    assert all(request["role_arn"] == ROLE_ARN for request in sessions)


def test_rejected_token_does_not_fall_back(started_cluster):
    node = started_cluster.instances["node1"]
    db = f"glue_{uuid.uuid4().hex[:8]}"
    create_database(node, db)

    response = node.http_request(
        "",
        method="POST",
        data=f"SHOW TABLES FROM {db}",
        headers={"Authorization": f"Bearer {make_token('rejected')}"},
    )
    assert response.status_code != 200
    assert "Could not assume role" in response.text, response.text
    assert "InvalidIdentityToken" in response.text, response.text

    assert len(sts_requests(started_cluster)) == 1


def test_sts_endpoint_checked_against_remote_host_filter(started_cluster):
    node = started_cluster.instances["node1"]
    error = node.query_and_get_error(
        create_database_query(
            f"glue_{uuid.uuid4().hex[:8]}", aws_sts_endpoint="http://not_allowed:80"
        ),
        settings={"allow_database_glue_catalog": 1},
    )
    assert "UNACCEPTABLE_URL" in error, error


def connect_catalog(started_cluster):
    return load_catalog(
        "glue_test",
        **{
            "type": "glue",
            "glue.endpoint": f"http://localhost:{started_cluster.glue_catalog_port}",
            "glue.region": "us-east-1",
            "s3.endpoint": f"http://{started_cluster.minio_ip}:{started_cluster.minio_port}",
            "s3.access-key-id": minio_access_key,
            "s3.secret-access-key": minio_secret_key,
        },
    )


def create_iceberg_table(catalog, namespace, table):
    catalog.create_namespace((namespace,))
    catalog.create_table(
        identifier=f"{namespace}.{table}",
        schema=Schema(
            NestedField(field_id=1, name="id", field_type=LongType(), required=True),
            NestedField(field_id=2, name="region", field_type=StringType(), required=True),
        ),
        location=f"s3://warehouse-glue/data/{table}",
        partition_spec=PartitionSpec(
            PartitionField(source_id=2, field_id=1000, transform=IdentityTransform(), name="region")
        ),
        properties={
            "write.metadata.compression-codec": "none",
            "write.format.default": "parquet",
            "format-version": "2",
        },
    )


def export_fixture(started_cluster, node, **database_overrides):
    """A forwarding Glue database, an Iceberg table registered in it and a replicated source table."""
    suffix = uuid.uuid4().hex[:8]
    database, namespace, table, source = f"glue_{suffix}", f"ns_{suffix}", f"tbl_{suffix}", f"rmt_{suffix}"

    create_iceberg_table(connect_catalog(started_cluster), namespace, table)
    node.query(
        create_database_query(
            database,
            storage_endpoint=WAREHOUSE_ENDPOINT,
            # `oauth_background_service_identity` is on by default. These are the base credentials with which
            # ClickHouse itself assumes `aws_role_arn` for background work that has no user session.
            aws_access_key_id=minio_access_key,
            aws_secret_access_key=minio_secret_key,
            **database_overrides,
        ),
        settings={"allow_database_glue_catalog": 1},
    )

    make_rmt(node, source, "id Int64, region String", "region", order_by="id")
    node.query(f"INSERT INTO {source} VALUES (1, 'EU'), (2, 'EU'), (3, 'EU')")
    partition_id = node.query(
        f"SELECT DISTINCT partition_id FROM system.parts WHERE table = '{source}' AND active"
    ).strip()
    return database, namespace, table, source, partition_id


EXPORT_SETTINGS = {"allow_insert_into_iceberg": 1, "write_full_path_in_iceberg_metadata": 1}

EXPORT_PART_SETTINGS = {**EXPORT_SETTINGS, "allow_experimental_export_merge_tree_part": 1}


@contextmanager
def service_identity_grant(node):
    """The privilege that lets a user export through the service identity of a catalog that forwards user tokens."""
    node.query("GRANT USE SERVICE IDENTITY ON *.* TO token_users")
    try:
        yield
    finally:
        node.query("REVOKE USE SERVICE IDENTITY ON *.* FROM token_users")


def first_part(node, source):
    return node.query(f"SELECT name FROM system.parts WHERE table = '{source}' AND active ORDER BY name LIMIT 1").strip()


def wait_for_row_count(node, token, destination, expected, timeout=120):
    deadline = time.time() + timeout
    count = None
    while time.time() < deadline:
        count = int(query_with_token(node, token, f"SELECT count() FROM {destination}").strip())
        if count == expected:
            return
        time.sleep(1)
    raise TimeoutError(f"{destination} has {count} rows after {timeout}s, expected {expected}")


def rejected_with_token(node, sql, params):
    response = node.http_request(
        "", method="POST", data=sql, headers={"Authorization": f"Bearer {make_token('exporter')}"}, params=params
    )
    assert response.status_code != 200
    return response.text


def assert_privilege_error(error):
    assert "ACCESS_DENIED" in error and "USE SERVICE IDENTITY" in error, error



def test_export_partition_uses_the_service_identity_in_the_background(started_cluster):
    node = started_cluster.instances["node1"]
    database, namespace, table, source, partition_id = export_fixture(started_cluster, node)
    destination = f"{database}.`{namespace}.{table}`"
    token = make_token("exporter")

    with service_identity_grant(node):
        query_with_token(
            node,
            token,
            f"ALTER TABLE {source} EXPORT PARTITION ID '{partition_id}' TO TABLE {destination}",
            params=EXPORT_SETTINGS,
        )

    # The background tasks have no user session, so without a service identity they fail with
    # `CATALOG_USER_TOKEN_NOT_AVAILABLE` and the export never completes.
    wait_for_export_status(node, source, None, partition_id, timeout=120)

    assert connect_catalog(started_cluster).load_table(f"{namespace}.{table}").current_snapshot() is not None
    assert query_with_token(node, token, f"SELECT count() FROM {destination}").strip() == "3"

    # The initiator was exchanged for its own STS session, only while the `ALTER` was waiting for it.
    assert {request["role_session_name"] for request in sts_requests(started_cluster)} == {"exporter"}

    # The background work assumed the role with the base credentials of the database, not with a user token.
    service_requests = sts_assume_role_requests(started_cluster)
    assert service_requests, "The background export did not assume the role with the service identity"
    assert all(request["role_arn"] == ROLE_ARN for request in service_requests)
    assert all(request["signer_access_key"] == minio_access_key for request in service_requests)


def test_export_partition_is_rejected_when_the_service_identity_is_unusable(started_cluster):
    node = started_cluster.instances["node1"]
    # The mock STS refuses to let the service identity assume the role for this session name.
    database, namespace, table, source, partition_id = export_fixture(
        started_cluster, node, aws_role_session_name="rejected"
    )

    # The user may use the identity, so the request gets as far as checking that the identity works.
    with service_identity_grant(node):
        response = node.http_request(
            "",
            method="POST",
            data=f"ALTER TABLE {source} EXPORT PARTITION ID '{partition_id}' TO TABLE {database}.`{namespace}.{table}`",
            headers={"Authorization": f"Bearer {make_token('exporter')}"},
            params=EXPORT_SETTINGS,
        )

    # Refused while the initiator is waiting, instead of being accepted and then failing every few seconds in the background.
    assert response.status_code != 200
    assert "Could not obtain the service credentials" in response.text, response.text
    assert node.query(f"SELECT count() FROM system.partition_exports WHERE source_table = '{source}'").strip() == "0"


def test_export_partition_requires_the_service_identity_privilege(started_cluster):
    node = started_cluster.instances["node1"]
    database, namespace, table, source, partition_id = export_fixture(started_cluster, node)

    # The user may export and the database has a service identity, but the user may not use it.
    error = rejected_with_token(
        node,
        f"ALTER TABLE {source} EXPORT PARTITION ID '{partition_id}' TO TABLE {database}.`{namespace}.{table}`",
        EXPORT_SETTINGS,
    )
    assert_privilege_error(error)
    assert node.query(f"SELECT count() FROM system.partition_exports WHERE source_table = '{source}'").strip() == "0"


def test_export_part_uses_the_service_identity_in_the_background(started_cluster):
    node = started_cluster.instances["node1"]
    database, namespace, table, source, _ = export_fixture(started_cluster, node)
    destination = f"{database}.`{namespace}.{table}`"
    token = make_token("exporter")

    # Unlike `EXPORT PARTITION`, a single part is committed to the catalog by its own background task.
    with service_identity_grant(node):
        query_with_token(
            node,
            token,
            f"ALTER TABLE {source} EXPORT PART '{first_part(node, source)}' TO TABLE {destination}",
            params=EXPORT_PART_SETTINGS,
        )

    wait_for_row_count(node, token, destination, 3)
    assert connect_catalog(started_cluster).load_table(f"{namespace}.{table}").current_snapshot() is not None


def test_export_part_requires_the_service_identity_privilege(started_cluster):
    node = started_cluster.instances["node1"]
    database, namespace, table, source, _ = export_fixture(started_cluster, node)
    destination = f"{database}.`{namespace}.{table}`"

    error = rejected_with_token(
        node,
        f"ALTER TABLE {source} EXPORT PART '{first_part(node, source)}' TO TABLE {destination}",
        EXPORT_PART_SETTINGS,
    )
    assert_privilege_error(error)
    assert query_with_token(node, make_token("exporter"), f"SELECT count() FROM {destination}").strip() == "0"


def test_export_partition_is_rejected_when_the_database_turns_it_off(started_cluster):
    node = started_cluster.instances["node1"]
    suffix = uuid.uuid4().hex[:8]
    database, namespace, table, source = f"glue_{suffix}", f"ns_{suffix}", f"tbl_{suffix}", f"rmt_{suffix}"

    create_iceberg_table(connect_catalog(started_cluster), namespace, table)
    # A forwarding database that turned off `oauth_background_service_identity`: no service identity for background work.
    node.query(
        create_database_query(database, storage_endpoint=WAREHOUSE_ENDPOINT, oauth_background_service_identity="0"),
        settings={"allow_database_glue_catalog": 1},
    )
    make_rmt(node, source, "id Int64, region String", "region", order_by="id")
    node.query(f"INSERT INTO {source} VALUES (1, 'EU')")
    partition_id = node.query(
        f"SELECT DISTINCT partition_id FROM system.parts WHERE table = '{source}' AND active"
    ).strip()

    response = node.http_request(
        "",
        method="POST",
        data=f"ALTER TABLE {source} EXPORT PARTITION ID '{partition_id}' TO TABLE {database}.`{namespace}.{table}`",
        headers={"Authorization": f"Bearer {make_token('exporter')}"},
        params=EXPORT_SETTINGS,
    )

    assert response.status_code != 200
    assert "oauth_background_service_identity = 1" in response.text, response.text
    assert node.query(f"SELECT count() FROM system.partition_exports WHERE source_table = '{source}'").strip() == "0"

    # `EXPORT PART` is refused the same way, instead of being accepted and then failing in the background.
    error = rejected_with_token(
        node,
        f"ALTER TABLE {source} EXPORT PART '{first_part(node, source)}' TO TABLE {database}.`{namespace}.{table}`",
        EXPORT_PART_SETTINGS,
    )
    assert "CATALOG_USER_TOKEN_NOT_AVAILABLE" in error and "oauth_background_service_identity = 1" in error, error
    # The service credentials were never needed, so no `AssumeRole` call was made.
    assert sts_assume_role_requests(started_cluster) == []


def test_static_keys_with_forwarding_are_rejected_when_the_database_turns_it_off(started_cluster):
    node = started_cluster.instances["node1"]

    error = node.query_and_get_error(
        create_database_query(
            f"glue_{uuid.uuid4().hex[:8]}",
            aws_access_key_id=minio_access_key,
            aws_secret_access_key=minio_secret_key,
            oauth_background_service_identity="0",
        ),
        settings={"allow_database_glue_catalog": 1},
    )
    assert "when `oauth_background_service_identity = 0`" in error, error


def test_background_service_identity_requires_token_forwarding(started_cluster):
    node = started_cluster.instances["node1"]

    error = node.query_and_get_error(
        create_database_query(
            f"glue_{uuid.uuid4().hex[:8]}", oauth_forward_user_token="0", oauth_background_service_identity="1"
        ),
        settings={"allow_database_glue_catalog": 1},
    )
    assert "`oauth_background_service_identity` has no effect without `oauth_forward_user_token = 1`" in error, error
