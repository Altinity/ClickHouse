"""
Smoke tests for the `<roles_mapping>` stage in TokenAccessStorage.

The mapping rewrites incoming group identifiers (e.g. Entra security-group object IDs)
to ClickHouse role names BEFORE `roles_filter` and `roles_transform` run. The processor
under test is `jwt_static_key` with HS256 so tokens can be crafted inline without an IdP.

Run:
    pytest tests/integration/test_token_roles_mapping/test.py -v
"""

import jwt
import pytest

from helpers.cluster import ClickHouseCluster

SECRET = "roles_mapping_test_secret"

GUID_ADMIN = "8a1b2c3d-4e5f-6789-abcd-ef0123456789"
GUID_ANALYST = "9f8e7d6c-5b4a-3210-fedc-ba0987654321"
GUID_UNMAPPED = "11111111-2222-3333-4444-555555555555"

cluster = ClickHouseCluster(__file__)
node = cluster.add_instance(
    "node",
    main_configs=["configs/validators.xml"],
    user_configs=["configs/users.xml"],
    stay_alive=True,
)


@pytest.fixture(scope="module", autouse=True)
def started_cluster():
    try:
        cluster.start()
        node.query("DROP ROLE IF EXISTS ch_admin")
        node.query("DROP ROLE IF EXISTS ch_analyst")
        node.query("CREATE ROLE ch_admin")
        node.query("CREATE ROLE ch_analyst")
        yield cluster
    finally:
        cluster.shutdown()


def make_jwt(sub, groups):
    return jwt.encode({"sub": sub, "groups": groups}, SECRET, algorithm="HS256")


def query_with_token(token, sql):
    resp = node.http_request(
        "",
        method="POST",
        data=sql,
        headers={"Authorization": f"Bearer {token}"},
    )
    resp.raise_for_status()
    return resp.text


def current_roles(sub, groups):
    token = make_jwt(sub, groups)
    raw = query_with_token(
        token,
        "SELECT role_name FROM system.current_roles ORDER BY role_name FORMAT TabSeparated",
    )
    return [line for line in raw.splitlines() if line]


def test_mapped_guid_grants_mapped_role():
    """A GUID listed in <roles_mapping> resolves to the mapped ClickHouse role."""
    assert current_roles("alice", [GUID_ADMIN]) == ["ch_admin"]


def test_multiple_guids_grant_multiple_roles():
    assert current_roles("bob", [GUID_ADMIN, GUID_ANALYST]) == ["ch_admin", "ch_analyst"]


def test_unmapped_guid_is_dropped_by_filter():
    """An unmapped GUID passes through `roles_mapping` unchanged and is then rejected by
    `roles_filter` (^ch_[a-z_]+$ doesn't match a raw GUID), so only the mapped role survives."""
    assert current_roles("charlie", [GUID_ADMIN, GUID_UNMAPPED]) == ["ch_admin"]


def test_only_unmapped_guids_yield_no_roles():
    """No GUID is in the mapping and the filter rejects all of them: no roles are granted,
    but authentication itself still succeeds and the user is created from the token."""
    assert current_roles("dave", [GUID_UNMAPPED]) == []
    token = make_jwt("dave", [GUID_UNMAPPED])
    assert query_with_token(token, "SELECT currentUser() FORMAT TabSeparated").strip() == "dave"


def test_mapped_roles_belong_to_session():
    """Mapped roles are given to the session of the token, not stored in the user: a login with another token
    of the same user does not change them, `SET ROLE` narrows them within the session, and a named session
    can't be reused with a token that gives other roles."""
    session = {"session_id": "test_mapped_roles_belong_to_session"}
    both_token = make_jwt("erin", [GUID_ADMIN, GUID_ANALYST])
    analyst_token = make_jwt("erin", [GUID_ANALYST])
    roles_query = "SELECT role_name FROM system.current_roles ORDER BY role_name FORMAT TabSeparated"

    def query_in_session(sql):
        resp = node.http_request(
            "", method="POST", params=session, data=sql, headers={"Authorization": f"Bearer {both_token}"}
        )
        resp.raise_for_status()
        return resp.text.split()

    assert query_in_session(roles_query) == ["ch_admin", "ch_analyst"]
    assert current_roles("erin", [GUID_ANALYST]) == ["ch_analyst"]
    assert query_in_session(roles_query) == ["ch_admin", "ch_analyst"]

    query_in_session("SET ROLE ch_analyst")
    assert query_in_session(roles_query) == ["ch_analyst"]
    query_in_session("SET ROLE DEFAULT")
    assert query_in_session(roles_query) == ["ch_admin", "ch_analyst"]

    resp = node.http_request(
        "", method="POST", data="SET ROLE ch_admin", headers={"Authorization": f"Bearer {analyst_token}"}
    )
    assert "SET_NON_GRANTED_ROLE" in resp.text

    assert query_with_token(analyst_token, "SHOW GRANTS FORMAT TabSeparated").strip() == "GRANT ch_analyst TO erin"
    assert node.query("SHOW GRANTS FOR erin") == ""

    resp = node.http_request(
        "", method="POST", params=session, data="SELECT 1", headers={"Authorization": f"Bearer {analyst_token}"}
    )
    assert "ACCESS_DENIED" in resp.text


def test_async_insert_uses_roles_of_session():
    """Mapped roles are not stored in the user, so the flush of an async insert must get them from the session."""
    node.query("DROP TABLE IF EXISTS async_insert_roles")
    node.query("CREATE TABLE async_insert_roles (id UInt64) ENGINE = MergeTree ORDER BY id")
    node.query("GRANT INSERT ON async_insert_roles TO ch_admin")

    def async_insert(groups, value):
        return node.http_request(
            "",
            method="POST",
            params={"async_insert": 1, "wait_for_async_insert": 1},
            data=f"INSERT INTO async_insert_roles FORMAT JSONEachRow {{\"id\": {value}}}",
            headers={"Authorization": f"Bearer {make_jwt('frank', groups)}"},
        )

    try:
        resp = async_insert([GUID_ADMIN], 1)
        assert resp.status_code == 200, resp.text

        # Another session of the same user does not get the role.
        assert "ACCESS_DENIED" in async_insert([GUID_ANALYST], 2).text

        assert node.query("SELECT id FROM async_insert_roles ORDER BY id") == "1\n"
    finally:
        node.query("REVOKE INSERT ON async_insert_roles FROM ch_admin")
        node.query("DROP TABLE async_insert_roles")
