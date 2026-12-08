import logging
import time
import uuid
from contextlib import contextmanager

import jwt
import pytest
import requests

from helpers.cluster import ClickHouseCluster
from helpers.config_cluster import minio_access_key, minio_secret_key
from helpers.export_partition_helpers import make_rmt, wait_for_export_status

SECRET = "datalake_token_forwarding_secret"
BASE_URL = "http://rest:8181/v1"
CATALOG_NAME = "demo"
DATABASE_SETTINGS = {
    "catalog_type": "rest",
    "warehouse": "demo",
    "storage_endpoint": "http://minio1:9001/warehouse-rest",
    "catalog_credential": "service:principal",
    "oauth_forward_user_token": 1,
}


def make_token(user):
    return jwt.encode({"sub": user}, SECRET, algorithm="HS256")


@pytest.fixture(scope="module")
def started_cluster():
    cluster = ClickHouseCluster(__file__)
    try:
        cluster.add_instance(
            "node1",
            main_configs=["configs/token_forwarding.xml"],
            user_configs=["configs/users.xml"],
            stay_alive=True,
            with_iceberg_catalog=True,
            with_zookeeper=True,
            keeper_required_feature_flags=["multi_read"],
            extra_parameters={
                "docker_compose_file_name": "docker_compose_iceberg_rest_catalog.yml"
            },
        )
        logging.info("Starting cluster...")
        cluster.start()

        node = cluster.instances["node1"]
        node.query("CREATE ROLE IF NOT EXISTS token_users")
        node.query("GRANT CHECK, DROP TABLE, INSERT, SELECT, SHOW, ALTER EXPORT PARTITION, ALTER EXPORT PART ON *.* TO token_users")
        node.query("GRANT S3 ON *.* TO token_users")

        yield cluster
    finally:
        cluster.shutdown()


def catalog_local_url(started_cluster):
    return f"http://localhost:{started_cluster.iceberg_rest_catalog_port}/v1"


def create_namespace(started_cluster, namespace):
    response = requests.post(
        f"{catalog_local_url(started_cluster)}/namespaces",
        json={"namespace": [namespace], "properties": {}},
        timeout=30,
    )
    assert response.status_code in (200, 409), response.text


def query_with_token(node, token, sql, **kwargs):
    response = node.http_request(
        "",
        method="POST",
        data=sql,
        headers={"Authorization": f"Bearer {token}"},
        **kwargs,
    )
    response.raise_for_status()
    return response.text


def create_database(node, storage_credentials=False, without_settings=(), extra_settings=None):
    arguments = f"'{BASE_URL}'"
    if storage_credentials:
        arguments += f", '{minio_access_key}', '{minio_secret_key}'"
    settings = {k: v for k, v in DATABASE_SETTINGS.items() if k not in without_settings}
    settings.update(extra_settings or {})
    node.query(f"DROP DATABASE IF EXISTS {CATALOG_NAME}")
    node.query(
        f"SET allow_experimental_database_iceberg=true;"
        f"CREATE DATABASE {CATALOG_NAME} ENGINE = DataLakeCatalog({arguments}) "
        f"SETTINGS {','.join(k + '=' + repr(v) for k, v in settings.items())}"
    )


def create_table_in_catalog(started_cluster, namespace, table):
    response = requests.post(
        f"{catalog_local_url(started_cluster)}/namespaces/{namespace}/tables",
        json={
            "name": table,
            "location": f"s3://warehouse-rest/{table}",
            "schema": {
                "type": "struct",
                "schema-id": 0,
                "fields": [{"id": 1, "name": "x", "required": False, "type": "string"}],
            },
        },
        timeout=30,
    )
    assert response.status_code in (200, 409), response.text


def catalog_tables(started_cluster, namespace):
    response = requests.get(
        f"{catalog_local_url(started_cluster)}/namespaces/{namespace}/tables", timeout=30
    )
    response.raise_for_status()
    return {identifier["name"] for identifier in response.json()["identifiers"]}


def profile_event(node, query_id, event):
    node.query("SYSTEM FLUSH LOGS")
    return int(
        node.query(
            f"SELECT sum(ProfileEvents['{event}']) FROM system.query_log "
            f"WHERE query_id = '{query_id}' AND type = 'QueryFinish'"
        ).strip()
    )


def test_password_user_is_denied(started_cluster):
    node = started_cluster.instances["node1"]
    create_database(node)

    response = node.http_request(
        "",
        method="POST",
        data=f"SELECT * FROM {CATALOG_NAME}.`nonexistent.table`",
        params={"user": "passworduser", "password": "passworduser_password"},
    )
    assert "CATALOG_USER_TOKEN_NOT_AVAILABLE" in response.text, response.text


def test_native_protocol_forwards_jwt(started_cluster):
    node = started_cluster.instances["node1"]
    create_database(node)

    node.exec_in_container(
        ["clickhouse", "client", "--jwt", make_token("alice"), "--query", f"CHECK DATABASE {CATALOG_NAME}"]
    )


def test_no_forwarding_without_the_server_setting(started_cluster):
    node = started_cluster.instances["node1"]

    create_database(node)

    node.replace_in_config(
        "/etc/clickhouse-server/config.d/token_forwarding.xml",
        "<enable_token_forwarding>1</enable_token_forwarding>",
        "<enable_token_forwarding>0</enable_token_forwarding>",
    )
    node.query("SYSTEM RELOAD CONFIG")
    try:
        response = node.http_request(
            "",
            method="POST",
            data=f"SELECT * FROM {CATALOG_NAME}.`nonexistent.table`",
            headers={"Authorization": f"Bearer {make_token('alice')}"},
        )
        assert "CATALOG_USER_TOKEN_NOT_AVAILABLE" in response.text, response.text
    finally:
        node.replace_in_config(
            "/etc/clickhouse-server/config.d/token_forwarding.xml",
            "<enable_token_forwarding>0</enable_token_forwarding>",
            "<enable_token_forwarding>1</enable_token_forwarding>",
        )
        node.query("SYSTEM RELOAD CONFIG")


def write_fixture(started_cluster, node):
    namespace = f"ns_{uuid.uuid4().hex[:8]}"
    table = f"t_{uuid.uuid4().hex[:8]}"
    create_namespace(started_cluster, namespace)
    create_table_in_catalog(started_cluster, namespace, table)
    create_database(node, storage_credentials=True)
    return namespace, table


def test_async_insert_retains_the_querying_user_token(started_cluster):
    node = started_cluster.instances["node1"]
    namespace, table = write_fixture(started_cluster, node)
    token = make_token("writer")
    query_id = f"insert-{uuid.uuid4()}"
    query_with_token(
        node,
        token,
        f"INSERT INTO {CATALOG_NAME}.`{namespace}.{table}` VALUES ('written by the token user')",
        params={
            "query_id": query_id,
            "allow_insert_into_iceberg": 1,
            "write_full_path_in_iceberg_metadata": 1,
            "async_insert": 1,
            "wait_for_async_insert": 0,
            "async_insert_use_adaptive_busy_timeout": 0,
            "async_insert_busy_timeout_ms": 60000,
        },
    )

    node.query("SYSTEM FLUSH ASYNC INSERT QUEUE")
    assert profile_event(node, query_id, "AsyncInsertQuery") == 1
    assert (
        query_with_token(node, token, f"SELECT x FROM {CATALOG_NAME}.`{namespace}.{table}`").strip()
        == "written by the token user"
    )


def test_drop_table_reaches_the_catalog_as_the_querying_user(started_cluster):
    node = started_cluster.instances["node1"]
    namespace, table = write_fixture(started_cluster, node)

    query_id = f"drop-{uuid.uuid4()}"
    query_with_token(
        node,
        make_token("dropper"),
        f"DROP TABLE {CATALOG_NAME}.`{namespace}.{table}`",
        params={"query_id": query_id},
    )

    assert table not in catalog_tables(started_cluster, namespace)
    assert profile_event(node, query_id, "DataLakeRestCatalogAuthTokenRetrieve") == 0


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



def export_fixture(started_cluster, node, background_service_identity=True, without_settings=()):
    """An Iceberg table registered in the forwarding catalog and a replicated source table."""
    namespace, table = write_fixture(started_cluster, node)
    create_database(
        node,
        storage_credentials=True,
        without_settings=without_settings,
        # The default is on, so only the opposite has to be requested.
        extra_settings=None if background_service_identity else {"oauth_background_service_identity": 0},
    )

    source = f"rmt_{uuid.uuid4().hex[:8]}"
    make_rmt(node, source, "x Nullable(String)", "tuple()")
    node.query(f"INSERT INTO {source} VALUES ('a'), ('b'), ('c')")
    partition_id = node.query(
        f"SELECT DISTINCT partition_id FROM system.parts WHERE table = '{source}' AND active"
    ).strip()
    return namespace, table, source, partition_id


def event_value(node, event):
    return int(node.query(f"SELECT value FROM system.events WHERE event = '{event}'").strip() or 0)


def test_export_partition_uses_the_catalog_credential_in_the_background(started_cluster):
    node = started_cluster.instances["node1"]
    namespace, table, source, partition_id = export_fixture(started_cluster, node)
    destination = f"{CATALOG_NAME}.`{namespace}.{table}`"
    token = make_token("exporter")
    service_tokens_before = event_value(node, "DataLakeRestCatalogAuthTokenRetrieve")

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

    assert query_with_token(node, token, f"SELECT count() FROM {destination}").strip() == "3"

    # The service token is minted from `catalog_credential`, which only the background tasks and the
    # `ALTER`-time check of them use: the user queries above forward the JWT instead.
    assert event_value(node, "DataLakeRestCatalogAuthTokenRetrieve") > service_tokens_before


def export_rejected(node, source, partition_id, destination):
    response = node.http_request(
        "",
        method="POST",
        data=f"ALTER TABLE {source} EXPORT PARTITION ID '{partition_id}' TO TABLE {destination}",
        headers={"Authorization": f"Bearer {make_token('exporter')}"},
        params=EXPORT_SETTINGS,
    )
    assert response.status_code != 200
    return response.text


def test_export_partition_requires_the_service_identity_privilege(started_cluster):
    node = started_cluster.instances["node1"]
    namespace, table, source, partition_id = export_fixture(started_cluster, node)

    # The user may export and the database has a service identity, but the user may not use it.
    error = export_rejected(node, source, partition_id, f"{CATALOG_NAME}.`{namespace}.{table}`")
    assert_privilege_error(error)
    assert node.query(f"SELECT count() FROM system.partition_exports WHERE source_table = '{source}'").strip() == "0"


def test_export_part_uses_the_catalog_credential_in_the_background(started_cluster):
    node = started_cluster.instances["node1"]
    namespace, table, source, _ = export_fixture(started_cluster, node)
    destination = f"{CATALOG_NAME}.`{namespace}.{table}`"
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


def test_export_part_requires_the_service_identity_privilege(started_cluster):
    node = started_cluster.instances["node1"]
    namespace, table, source, _ = export_fixture(started_cluster, node)
    destination = f"{CATALOG_NAME}.`{namespace}.{table}`"

    error = rejected_with_token(
        node,
        f"ALTER TABLE {source} EXPORT PART '{first_part(node, source)}' TO TABLE {destination}",
        EXPORT_PART_SETTINGS,
    )
    assert_privilege_error(error)
    assert query_with_token(node, make_token("exporter"), f"SELECT count() FROM {destination}").strip() == "0"


def test_export_partition_is_rejected_when_the_database_turns_it_off(started_cluster):
    node = started_cluster.instances["node1"]
    # `catalog_credential` is set, but the database turned off `oauth_background_service_identity`.
    namespace, table, source, partition_id = export_fixture(started_cluster, node, background_service_identity=False)

    # Refused while the initiator is waiting, instead of being accepted and then failing every few seconds in the background.
    error = export_rejected(node, source, partition_id, f"{CATALOG_NAME}.`{namespace}.{table}`")
    assert "oauth_background_service_identity = 1" in error, error
    assert node.query(f"SELECT count() FROM system.partition_exports WHERE source_table = '{source}'").strip() == "0"


def test_export_part_is_rejected_when_the_database_turns_it_off(started_cluster):
    node = started_cluster.instances["node1"]
    namespace, table, source, _ = export_fixture(started_cluster, node, background_service_identity=False)
    destination = f"{CATALOG_NAME}.`{namespace}.{table}`"

    # Refused while the initiator is waiting, like `EXPORT PARTITION`, instead of being accepted and then failing in the
    # background with `CATALOG_USER_TOKEN_NOT_AVAILABLE`.
    error = rejected_with_token(
        node,
        f"ALTER TABLE {source} EXPORT PART '{first_part(node, source)}' TO TABLE {destination}",
        EXPORT_PART_SETTINGS,
    )
    assert "CATALOG_USER_TOKEN_NOT_AVAILABLE" in error and "oauth_background_service_identity = 1" in error, error
    assert query_with_token(node, make_token("exporter"), f"SELECT count() FROM {destination}").strip() == "0"


def test_export_partition_is_rejected_without_a_catalog_credential(started_cluster):
    node = started_cluster.instances["node1"]
    # Passthrough forwarding without `catalog_credential` is a valid database, but it has no service identity.
    namespace, table, source, partition_id = export_fixture(
        started_cluster, node, without_settings=("catalog_credential",)
    )

    error = export_rejected(node, source, partition_id, f"{CATALOG_NAME}.`{namespace}.{table}`")
    assert "has no service identity for background work" in error, error
    assert node.query(f"SELECT count() FROM system.partition_exports WHERE source_table = '{source}'").strip() == "0"


def test_background_service_identity_requires_a_catalog_credential(started_cluster):
    node = started_cluster.instances["node1"]

    error = node.query_and_get_error(
        f"SET allow_experimental_database_iceberg=true;"
        f"CREATE DATABASE {CATALOG_NAME}_no_credential ENGINE = DataLakeCatalog('{BASE_URL}') "
        f"SETTINGS catalog_type = 'rest', warehouse = 'demo', oauth_forward_user_token = 1, "
        f"oauth_background_service_identity = 1"
    )
    assert "`oauth_background_service_identity` requires a non-empty `catalog_credential`" in error, error


def test_background_service_identity_requires_token_forwarding(started_cluster):
    node = started_cluster.instances["node1"]

    error = node.query_and_get_error(
        f"SET allow_experimental_database_iceberg=true;"
        f"CREATE DATABASE {CATALOG_NAME}_no_forwarding ENGINE = DataLakeCatalog('{BASE_URL}') "
        f"SETTINGS catalog_type = 'rest', warehouse = 'demo', catalog_credential = 'service:principal', "
        f"oauth_background_service_identity = 1"
    )
    assert "`oauth_background_service_identity` has no effect without `oauth_forward_user_token = 1`" in error, error
