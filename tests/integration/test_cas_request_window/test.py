"""One CAS metadata request gets its own window, not a deadline shared with the previous one.

Pinned values (configs/storage_conf.xml, configs/drop_cooldown.xml):
  attempt envelope 2000 ms, cas_request_window_ms 5000 (more than two envelopes),
  slow_ms 7000 (more than the window), trickle interval 250 ms (shorter than the 500 ms
  connect_timeout_ms, so the socket never idles that long),
  database_catalog_drop_error_cooldown_sec 600 (a failed removal is not requeued while a test
  checks it).

The kill tests run on `node_stop` (configs/storage_conf_stop.xml): attempt timeout 8000 ms, so a
request parked for the kill handshake is not abandoned by its attempt timeout first. A plain `DROP TABLE`
there is removed at once (configs/drop_delay.xml). It runs with Keeper and transactions enabled
(configs/transactions.xml), and uploads a part's blobs one at a time (configs/blob_upload_serial.xml).

The upload tests stop a part body that `max_remote_write_network_bandwidth` paces, on `disk_cas_stop` (local
staging) and `disk_cas_stop_s3` (S3 staging). `node_guard` (configs/guard.xml) paces every body by a server-wide
limit, pins its mount lease and waits 30 s for connections at shutdown; only the upload guard tests run there.

The GC tests run on `node_gc` (configs/storage_conf_gc.xml): the same timing and a one-hour GC interval.
A manual round never takes the GC lease from another process, and a restart leaves the lease with the
previous one, so this server is never restarted.

Each test drops the tables it leaves and scopes its fault rules and trace to its own pool, so the module
passes in any order and when repeated.

The cut-upload tests (from `CUT_PREFIX` on) run a reduced parameter set by default; `CAS_CUT_FULL_MATRIX=1` selects
all listed variants (`matrix`). Both sets were run locally.
"""

import datetime
import hashlib
import hmac
import io
import json
import logging
import os
import re
import shlex
import subprocess
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from xml.etree import ElementTree

import pytest

from helpers.cas_paced_body import (
    DEFAULT_RATE_BYTES_PER_S, arm_paced_body, control_call, now_mono_ms, paced_requests, record_of, release_pace,
    resume_paced_on_exit, wait_body_gate, wait_body_paused, wait_complete, wait_cut, wait_upstream_ok)
from helpers.cluster import ClickHouseCluster

cluster = ClickHouseCluster(__file__)

POLICY = "cas_window"
SLOW_MS = 7000
WINDOW_S = 5
WINDOW_PREFIX = "/test/cas_request_window/"
CATALOG = WINDOW_PREFIX + "cas/ref_catalog"
STOP_POLICY = "cas_stop"
STOP_PREFIX = "/test/cas_request_stop/"
STOP_CATALOG = STOP_PREFIX + "cas/ref_catalog"
# `cas_attempt_timeout_ms` of `configs/storage_conf_stop.xml`: a parked request's socket gives up after it.
STOP_ATTEMPT_TIMEOUT_S = 8
# The store behind the proxy, which the servers can read directly.
STORE_URL = "http://rustfs1:11121"
GC_DISK = "disk_cas_gc"
# Without slashes, so it also matches a listing's URL-encoded `prefix` parameter.
GC_POOL = "cas_request_gc"


def _wait_until(probe, timeout, describe=None):
    """Polls `probe` until it returns a true value. On a timeout the error carries `describe()`, when given."""
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        result = probe()
        if result:
            return result
        time.sleep(0.2)
    raise AssertionError("condition did not become true within {}s{}".format(
        timeout, "" if describe is None else ": " + str(describe())))


# `clickhouse disks --save-logs` creates `$HOME/.disks-file-history`; the home of the container's user may not exist.
HOME_ENV = {"HOME": "/tmp"}


@pytest.fixture(scope="module")
def node():
    cluster.add_instance(
        "node",
        main_configs=["configs/storage_conf.xml", "configs/drop_cooldown.xml"],
        with_rustfs=True,
        env_variables=HOME_ENV,
    )
    # `stay_alive` lets a test restart the server, which drops its cached ref tables.
    cluster.add_instance("node_stop", main_configs=["configs/storage_conf_stop.xml", "configs/drop_delay.xml",
                                                    "configs/transactions.xml", "configs/blob_upload_serial.xml"],
                         with_rustfs=True, with_zookeeper=True, stay_alive=True, env_variables=HOME_ENV)
    cluster.add_instance("node_gc", main_configs=["configs/storage_conf_gc.xml"], with_rustfs=True, env_variables=HOME_ENV)
    cluster.add_instance("node_guard", main_configs=["configs/guard.xml"], with_rustfs=True, stay_alive=True,
                         env_variables=HOME_ENV)
    # The source of the fetches into `node_cut`: its tables are on the local disk, so a part is sent as bytes.
    cluster.add_instance("node_src", macros={"shard": "01", "replica": "node_src"}, with_zookeeper=True)
    cluster.add_instance("node_cut", main_configs=["configs/storage_conf_cut.xml", "configs/drop_delay.xml"],
                         with_rustfs=True, with_zookeeper=True, stay_alive=True, env_variables=HOME_ENV)
    cluster.base_cmd.extend(["--file", os.path.join(os.path.dirname(__file__), "docker_compose_proxy.yml")])
    try:
        cluster.start()
        binding = subprocess.check_output(cluster.base_cmd + ["port", "s3proxy", "8474"], text=True).strip()
        cluster.proxy_url = "http://{}".format(binding)
        _wait_until(lambda: control_call(cluster.proxy_url, "/healthz"), timeout=30)
        yield cluster.instances["node"]
    finally:
        cluster.shutdown()


@pytest.fixture(scope="module")
def node_stop(node):
    return cluster.instances["node_stop"]


@pytest.fixture(scope="module")
def node_gc(node):
    return cluster.instances["node_gc"]


@pytest.fixture(scope="module")
def node_guard(node):
    return cluster.instances["node_guard"]


@pytest.fixture(scope="module")
def node_src(node):
    return cluster.instances["node_src"]


@pytest.fixture(scope="module")
def node_cut(node):
    """Keeper, a local-staging and an S3-staging CAS policy on pools of their own behind the proxy, and no other
    writer to those pools. Body requests may last 300 s, longer than the paced duration of the largest body."""
    return cluster.instances["node_cut"]


def _drop_all_tables(instance):
    for name in instance.query("SELECT table FROM system.detached_tables WHERE database = 'default'").split():
        instance.query("ATTACH TABLE default.`{}`".format(name))
    for name in instance.query("SELECT name FROM system.tables WHERE database = 'default'").split():
        instance.query("DROP TABLE default.`{}` SYNC".format(name))


@pytest.fixture(autouse=True)
def clean_state(request, node, node_stop, node_gc, node_guard, node_cut, node_src):
    control_call(cluster.proxy_url, "/config", {"reset": True})
    first_line = node_cut.count_log_lines() + 1
    yield
    control_call(cluster.proxy_url, "/config", {"reset": True})
    # A statement of `in_thread` that a failed case left running ends once the proxy is reset; the drop must not race it.
    for thread in RUNNING_STATEMENTS:
        thread.join(120)
    RUNNING_STATEMENTS.clear()
    for instance in (node, node_stop, node_gc, node_guard, node_cut, node_src):
        _drop_all_tables(instance)
    record_log_anomalies(node_cut, request.node.name, first_line)


def _arm(**config):
    control_call(cluster.proxy_url, "/config", dict(rate=1.0, trace=True, **config))


def _stats():
    return control_call(cluster.proxy_url, "/stats")


def _create(node, name):
    node.query(
        "CREATE TABLE {} (id UInt64, payload String) ENGINE = MergeTree ORDER BY id "
        "SETTINGS storage_policy = '{}'".format(name, POLICY)
    )


def test_long_body_with_a_lost_response_commits(node):
    _create(node, "long_body")
    _arm(
        modes=["slow_then_drop"], methods=["PUT"], path_substring=[WINDOW_PREFIX, "/blobs/"], remaining_faults=1,
        slow_ms=SLOW_MS, trace_path_substring=[WINDOW_PREFIX, "/blobs/"],
    )
    # A random body, so no earlier run stored it and the `PUT` is not skipped.
    node.query("INSERT INTO long_body SELECT number, randomPrintableASCII(16) FROM numbers(1000)", timeout=60)

    stats = _stats()
    dropped = stats["drop_after_forward"]
    assert len(dropped) == 1, dropped
    key = dropped[0]["path"]
    assert dropped[0]["upstream_status"] == 200, dropped
    trace = stats["trace"]
    puts = [i for i, r in enumerate(trace) if r["method"] == "PUT" and r["path"] == key]
    # The HEAD proves the landed body, so it is never sent again.
    assert len(puts) == 1, trace
    assert any(r["method"] == "HEAD" and r["path"] == key and r["status"] == 200 for r in trace[puts[0] + 1:]), trace
    assert node.query("SELECT count() FROM long_body").strip() == "1000"


def _remount_attempts(node):
    node.query("SYSTEM FLUSH LOGS cas_log")
    return int(node.query("SELECT count() FROM system.cas_log WHERE event_type = 'MountRemount'").strip())


def _window_disk_mount(node):
    """Writer epoch and renewal state of the disk of `POLICY`. A `MountRemount` row is written when an attempt
    ends, so a remount still in flight shows only here, as `RemountCall`."""
    epoch, state = node.query(
        "SELECT writer_epoch, lease_renewal_state FROM system.cas_disks WHERE disk_name IN "
        "(SELECT arrayJoin(disks) FROM system.storage_policies WHERE policy_name = '{}') FORMAT TSV".format(POLICY)
    ).strip().split("\t")
    return epoch, state


def test_slow_catalog_read_then_drop(node):
    # GC is off for this disk. A remount also reads the catalog, so the test checks that none started.
    _create(node, "slow_catalog")
    node.query("INSERT INTO slow_catalog VALUES (1, 'x')")
    remounts_before = _remount_attempts(node)
    mount_before = _window_disk_mount(node)
    retries_before = node.count_in_log("Will retry later").strip()
    _arm(
        modes=["trickle"], methods=["GET"], path_substring=CATALOG, remaining_faults=1,
        slow_ms=SLOW_MS, trace_path_substring=CATALOG,
    )
    drop_started_ms = time.monotonic() * 1000.0
    drop = node.get_query_request("DROP TABLE slow_catalog SYNC", timeout=90)

    def settled():
        trace = _stats()["trace"]
        return all(r["status"] is not None for r in trace) and all(
            r["outcome"] is not None for r in trace if r["fault"] == "trickle")

    # A failed removal is requeued only after the 600 s cooldown and logs "Will retry later".
    _wait_until(lambda: (drop.process.poll() is not None
                         or node.count_in_log("Will retry later").strip() != retries_before) and settled(), timeout=60)
    trace = sorted(_stats()["trace"], key=lambda r: r["t_mono_ms"])
    assert _remount_attempts(node) == remounts_before
    mount_after = _window_disk_mount(node)
    assert mount_after[0] == mount_before[0] and mount_after[1] != "RemountCall", (mount_before, mount_after)

    slowed = trace[0]
    assert slowed["fault"] == "trickle" and slowed["method"] == "GET" and slowed["status"] == 200, trace
    first_put = next((i for i, r in enumerate(trace) if r["method"] == "PUT" and r["status"] == 200), None)
    assert first_put is not None, trace
    assert slowed["outcome"] == "delivered", trace
    assert slowed["t_last_piece_mono_ms"] - slowed["t_mono_ms"] > WINDOW_S * 1000, trace
    assert slowed["t_mono_ms"] >= drop_started_ms, (drop_started_ms, trace)
    # The removal reads the catalog twice before its write; another attempt of the slowed read would
    # add a GET here.
    prefix = trace[:first_put + 1]
    assert len(prefix) == 3, trace
    assert prefix[1]["method"] == "GET" and prefix[1]["status"] == 200, trace
    assert prefix[1]["t_mono_ms"] > slowed["t_last_piece_mono_ms"], trace
    assert node.count_in_log("Will retry later").strip() == retries_before
    drop.get_answer()


def test_failing_catalog_read_gives_up_at_its_window(node):
    """Every catalog request answers 503. The `CREATE TABLE` fails in its first catalog read, which gives up at its
    request window: every attempt of that read is a `GET` sent within the window from the first one, and nothing is
    sent after it. One operation only, so this does not show that a later operation gets a window of its own."""
    _arm(modes=["503"], methods=["GET", "PUT", "HEAD"], path_substring=CATALOG, trace_path_substring=CATALOG)
    error = node.query_and_get_error("CREATE TABLE failing (id UInt64) ENGINE = MergeTree ORDER BY id "
                                     "SETTINGS storage_policy = '{}'".format(POLICY))
    assert re.search(r"read of '[^']*ref_catalog': gave up at the policy deadline after (\d+|zero|one or more) "
                     r"attempt\(s\)", error), error

    # The slack covers scheduling only. Waiting it out on the proxy's clock lets a late attempt show up.
    first_ms = _stats()["trace"][0]["t_mono_ms"]
    window_end_ms = first_ms + WINDOW_S * 1000 + 500
    _wait_until(lambda: _stats()["now_mono_ms"] > window_end_ms, timeout=2 * WINDOW_S)
    trace = _stats()["trace"]
    assert len(trace) > 1 and all(r["method"] == "GET" and r["status"] == 503 for r in trace), trace
    assert not [r for r in trace if r["t_mono_ms"] > window_end_ms], trace


def _rule(method, path_substring, action, count=1, body_substring=None):
    return {"method": method, "path_substring": path_substring, "action": action, "count": count,
            "body_substring": body_substring}


def _arm_rules(rules, prefix=STOP_PREFIX):
    control_call(cluster.proxy_url, "/config",
             {"rules": rules, "trace": True, "trace_path_substring": prefix, "trace_bodies": True})


def _create_sql(name, policy=STOP_POLICY):
    return "CREATE TABLE {} (id UInt64, payload String) ENGINE = MergeTree ORDER BY id " \
           "SETTINGS storage_policy = '{}'".format(name, policy)


def _stop_and_release(node, query_id, path_substring, respond="forward", kill=True):
    """Parked request, stop, `is_cancelled`, release: nothing the stopped query does after the release
    can predate the stop. Returns the release time on the proxy's clock."""
    parked = _wait_until(
        lambda: [p for p in control_call(cluster.proxy_url, "/parked")["parked"] if path_substring in p["path"]], timeout=60)
    assert len(parked) == 1, parked
    # The release must reach the parked request before its socket times out, or the stopped query sees a timeout
    # instead of the released answer. Killed and polled over HTTP: a client start per query is slow in a sanitizer
    # build.
    if kill:
        node.http_query("KILL QUERY WHERE query_id = '{}' ASYNC".format(query_id))
    # `ASYNC` returns before the query is marked cancelled.
    _wait_until(lambda: node.http_query(
        "SELECT is_cancelled FROM system.processes WHERE query_id = '{}'".format(query_id)).strip() == "1",
        timeout=STOP_ATTEMPT_TIMEOUT_S - 1)
    control_call(cluster.proxy_url, "/release", {"id": parked[0]["id"], "respond": respond})
    released = [r for r in _stats()["trace"] if r["t_release_mono_ms"] is not None]
    assert len(released) == 1, released
    return released[0]["t_release_mono_ms"]


def _catalog_puts(trace, prefix=STOP_PREFIX):
    catalog = prefix + "cas/ref_catalog"
    return [r for r in trace if r["method"] == "PUT" and r["path"].partition("?")[0] == catalog]


def _remaining_counts():
    return [r["count"] for r in _stats()["rules"]]


def _events(node, event):
    return int(node.query("SELECT sum(value) FROM system.events WHERE event = '{}'".format(event)).strip())


def _stop_settings(stop):
    return {"max_execution_time": 3, "timeout_overflow_mode": "throw"} if stop == "timeout" else None


def _catalog_entries(record):
    """The namespace entries of a traced catalog `PUT`, parsed from its body."""
    entries = (json.loads(line) for line in (record["body"] or "").splitlines())
    return [e for e in entries if e.get("kind") == "entry"]


def _namespace_of(trace, life, prefix=STOP_PREFIX):
    namespaces = {e["ns"] for r in _catalog_puts(trace, prefix) for e in _catalog_entries(r) if e["life"] == life}
    assert len(namespaces) == 1, (life, namespaces)
    return namespaces.pop()


def _life_of(trace, uuid, prefix=STOP_PREFIX):
    """The namespace life that the catalog writes in `trace` give the table with `uuid`. A temporary table's
    namespace carries the UUID URL-encoded."""
    forms = (uuid, uuid.replace("-", "%2D"))
    lives = {e["life"] for r in _catalog_puts(trace, prefix) for e in _catalog_entries(r)
             if any(f in e["ns"] for f in forms)}
    assert len(lives) == 1, (uuid, lives)
    return lives.pop()


def _table_uuid(node, name):
    return node.query("SELECT uuid FROM system.tables WHERE database = 'default' AND name = '{}'".format(name)).strip()


def _create_with_life(node, name):
    """Creates `name` on `STOP_POLICY` and returns its namespace life."""
    _arm_rules([])
    seen = len(_stats()["trace"])
    node.query(_create_sql(name))
    return _life_of(_stats()["trace"][seen:], _table_uuid(node, name))


def _stored_lines(node, path):
    """The text lines of the compressed object at `path`, read from the store past the proxy."""
    return node.http_query(
        "SELECT line FROM s3('{}{}', 'clickhouse', 'clickhouse', 'LineAsString', 'line String', 'zstd') "
        "FORMAT TSVRaw".format(STORE_URL, path.split("?")[0])).splitlines()


def _landed_log_records(trace, life):
    return [r for r in trace if r["method"] == "PUT" and r["status"] == 200
            and "cas/ns/stream/{}/_log/".format(life) in r["path"]]


def _log_ops(node, record):
    """The operations of a landed ref-log record."""
    return [json.loads(line) for line in _stored_lines(node, record["path"]) if line.startswith('{"op"')]


def _removal_records(node, trace, life):
    """The landed ref-log records of `life` in `trace` that carry the terminal `remove_namespace` operation and
    follow a landed catalog write that moved `life` to `Removing`."""
    marked = [r["t_mono_ms"] for r in _catalog_puts(trace)
              if r["status"] == 200 and _removing_body(life) in (r["body"] or "")]
    if not marked:
        return []
    return [r for r in _landed_log_records(trace, life) if r["t_mono_ms"] > marked[0]
            and any(op["op"] == "remove_namespace" for op in _log_ops(node, r))]


def _brief(trace):
    """`trace` without request bodies, for an assertion message."""
    return [(r["method"], r["path"], r["status"], r["rule"]) for r in trace]


def _removing_body(life):
    """A substring of exactly the catalog writes that name `life` as `Removing`."""
    return '"state":"removing","life":"{}"'.format(life)


@pytest.mark.parametrize("stop", ["kill", "timeout"])
def test_stop_after_accepted_conflicts_permits_next_put(node_stop, stop):
    """Three `PUT`s of a catalog write meet 412; the read before the fourth is parked while the query stops and then
    succeeds. An accepted conflict is an answer, not a failure, so the fourth `PUT` is sent and lands."""
    rules = []
    for action in ("forward", "forward", "hold"):
        rules += [_rule("PUT", STOP_CATALOG, "412"), _rule("GET", STOP_CATALOG, action)]
    _arm_rules(rules)
    query_id = "accepted_conflicts_" + stop
    request = node_stop.get_query_request(
        _create_sql(query_id), query_id=query_id, settings=_stop_settings(stop), timeout=120)
    released_ms = _stop_and_release(node_stop, query_id, STOP_CATALOG, kill=(stop == "kill"))
    _wait_until(lambda: request.process.poll() is not None, timeout=60)
    trace = _stats()["trace"]
    puts = _catalog_puts(trace)
    assert [r["status"] for r in puts[:4]] == [412, 412, 412, 200], trace
    assert puts[3]["t_mono_ms"] > released_ms, trace
    assert _remaining_counts() == [0] * 6
    # Whether the stopped `CREATE` still reports its stop after the catalog write is outside CAS.
    _, error = request.get_answer_and_error()
    if request.process.returncode != 0:
        assert re.search(r"Code: {}\b".format(394 if stop == "kill" else 159), error), error


@pytest.mark.parametrize("stop", ["kill", "timeout"])
def test_failed_read_after_a_lost_race_and_stop_starts_no_further_put(node_stop, stop):
    """A catalog write meets 412, and the next catalog read is parked while the query stops, then answered with 503.
    No further `PUT` is sent. A write decided on the lane's cached catalog has its 412 settled by that read, and the
    call ends with the conflict the read could not resolve. A write decided on a fresh read is retried at once without
    settling, so the parked read is the one before the next attempt, and the call ends with that read's error: the
    query's own stop."""

    def lose_race_then_fail_the_read(suffix):
        control_call(cluster.proxy_url, "/config", {"reset": True})
        _arm_rules([_rule("PUT", STOP_CATALOG, "412"), _rule("GET", STOP_CATALOG, "hold"),
                    _rule("PUT", STOP_CATALOG, "412", count=1000)])
        query_id = "failed_read_{}_{}".format(suffix, stop)
        request = node_stop.get_query_request(
            _create_sql(query_id), query_id=query_id, settings=_stop_settings(stop), timeout=120)
        released_ms = _stop_and_release(node_stop, query_id, STOP_CATALOG, respond="503", kill=(stop == "kill"))
        _wait_until(lambda: request.process.poll() is not None, timeout=60)
        trace = _stats()["trace"]
        assert [r["status"] for r in _catalog_puts(trace)] == [412], trace
        assert not [r for r in _catalog_puts(trace) if r["t_mono_ms"] > released_ms], trace
        assert _remaining_counts() == [0, 0, 1000]
        return request.get_error()

    # A table created without faults leaves the lane holding the catalog it wrote.
    control_call(cluster.proxy_url, "/config", {"reset": True})
    node_stop.query(_create_sql("failed_read_warm_" + stop), timeout=120)
    error = lose_race_then_fail_the_read("cached")
    # `ABORTED`: the conflict the settling read could not resolve.
    assert re.search(r"Code: 236\b", error) and "conflict" in error, error

    # That conflict observed nothing, so the lane keeps no catalog and the next write starts from a read.
    error = lose_race_then_fail_the_read("fresh")
    assert re.search(r"Code: {}\b".format(394 if stop == "kill" else 159), error), error


def test_kill_after_ambiguous_create_keeps_unresolved_exit(node_stop):
    _arm_rules([_rule("PUT", STOP_CATALOG, "503"), _rule("GET", STOP_CATALOG, "hold")])
    query_id = "ambiguous_create"
    request = node_stop.get_query_request(_create_sql("ambiguous_create"), query_id=query_id, timeout=120)
    _stop_and_release(node_stop, query_id, STOP_CATALOG)
    _wait_until(lambda: request.process.poll() is not None or len(_catalog_puts(_stats()["trace"])) > 1, timeout=60)
    trace = _stats()["trace"]
    assert [r["status"] for r in _catalog_puts(trace)] == [503], trace
    error = request.get_error()
    # The pause before the next decision vetoes it and returns the unresolved send.
    assert re.search(r"Code: 210\b", error) and "the write is unresolved (sent" in error, error
    assert _remaining_counts() == [0, 0]

    # Control: a live owner decides again after each ambiguous attempt until one lands.
    control_call(cluster.proxy_url, "/config", {"reset": True})
    _arm_rules([_rule("PUT", STOP_CATALOG, "503", count=8)])
    node_stop.query(_create_sql("ambiguous_create_live"), timeout=120)
    statuses = [r["status"] for r in _catalog_puts(_stats()["trace"])]
    assert statuses[:9] == [503] * 8 + [200], statuses
    assert _remaining_counts() == [0]
    assert node_stop.query("EXISTS TABLE ambiguous_create_live").strip() == "1"


def test_killed_leader_with_chunk_in_flight_leaves_a_usable_lane(node_stop):
    """A killed ref-log leader whose chunk `PUT` fails settles it by a read that meets a 404. The S3 client
    reports that 404 as the leader's stop, so the lane may need one recovery; a concurrent insert into the
    table still commits and later inserts work. Whether the concurrent insert shares the leader's chunk is
    not observable here."""
    life = _create_with_life(node_stop, "ref_batch")
    wedged_before = _events(node_stop, "CASRefAppendWedged")
    _arm_rules([_rule("PUT", [STOP_PREFIX, "cas/ns/stream/{}/_log/".format(life)], "hold")])
    # A synchronous insert appends from the query's own thread, so the kill reaches the chunk's leader.
    sync = {"async_insert": 0}
    leader = node_stop.get_query_request("INSERT INTO ref_batch VALUES (1, 'leader')", query_id="ref_batch_leader",
                                         settings=sync, timeout=120)
    _wait_until(lambda: control_call(cluster.proxy_url, "/parked")["parked"], timeout=60)
    neighbor = node_stop.get_query_request("INSERT INTO ref_batch VALUES (2, 'neighbor')", settings=sync, timeout=120)
    # The release answers 503 without forwarding, so the chunk's settling read meets a 404.
    released_ms = _stop_and_release(node_stop, "ref_batch_leader", "/_log/", respond="503")
    neighbor.get_answer()
    _wait_until(lambda: leader.process.poll() is not None, timeout=60)
    trace = _stats()["trace"]
    held = next(r for r in trace if r["rule"] == "hold")
    assert held["status"] == 503, trace
    assert [r for r in trace if r["method"] == "GET" and r["path"] == held["path"] and r["status"] == 404
            and r["t_mono_ms"] > released_ms], trace
    assert _events(node_stop, "CASRefAppendWedged") <= wedged_before + 1, trace
    assert _remaining_counts() == [0]
    assert node_stop.query("SELECT count() FROM ref_batch WHERE id = 2").strip() == "1"
    node_stop.query("INSERT INTO ref_batch VALUES (3, 'after')", settings=sync)
    assert node_stop.query("SELECT count() FROM ref_batch WHERE id = 3").strip() == "1"


def test_atomic_sync_drop_kill_releases_only_waiter(node_stop):
    """Killing `DROP TABLE ... SYNC` in an `Atomic` database stops only the waiting query. The background
    removal keeps its parked catalog request and completes in the same attempt."""
    life = _create_with_life(node_stop, "atomic_sync_drop")
    node_stop.query("INSERT INTO atomic_sync_drop VALUES (1, 'x')")
    uuid = _table_uuid(node_stop, "atomic_sync_drop")
    retries_before = node_stop.count_in_log("Will retry later").strip()
    _arm_rules([_rule("PUT", STOP_CATALOG, "hold", body_substring=_removing_body(life))])
    seen = len(_stats()["trace"])
    query_id = "atomic_sync_drop"
    request = node_stop.get_query_request("DROP TABLE atomic_sync_drop SYNC", query_id=query_id, timeout=120)
    parked = _wait_until(lambda: control_call(cluster.proxy_url, "/parked")["parked"], timeout=60)
    assert len(parked) == 1, parked
    # Over HTTP: the parked write must still be parked when the kill returns.
    node_stop.http_query("KILL QUERY WHERE query_id = '{}' SYNC".format(query_id))
    _wait_until(lambda: request.process.poll() is not None, timeout=30)
    error = request.get_error()
    assert re.search(r"Code: 394\b", error), error
    assert control_call(cluster.proxy_url, "/parked")["parked"] == parked

    control_call(cluster.proxy_url, "/release", {"id": parked[0]["id"], "respond": "forward"})
    _wait_until(lambda: node_stop.query(
        "SELECT count() FROM system.dropped_tables WHERE uuid = '{}'".format(uuid)).strip() == "0", timeout=60)
    _wait_until(lambda: _removal_records(node_stop, _stats()["trace"][seen:], life), timeout=60)
    trace = _stats()["trace"][seen:]
    assert [r["status"] for r in _catalog_puts(trace)] == [200], _brief(trace)
    assert _remaining_counts() == [0]
    assert node_stop.count_in_log("Will retry later").strip() == retries_before


def _active_parts(node, name):
    return node.query("SELECT name FROM system.parts WHERE table = '{}' AND active ORDER BY name".format(name))


def _detach_cold(node, name):
    """Creates a one-part table of two rows, detaches it permanently and restarts the server so its ref table is not
    cached. Returns the table's namespace life and its active parts before the detach."""
    life = _create_with_life(node, name)
    node.query("INSERT INTO {} VALUES (1, 'a'), (2, 'b')".format(name))
    parts = _active_parts(node, name)
    node.query("DETACH TABLE {} PERMANENTLY".format(name))
    node.restart_clickhouse()
    control_call(cluster.proxy_url, "/config", {"reset": True})
    return life, parts


def _assert_reattached(node, name, parts):
    """Every part of `_detach_cold`'s table is active again, and none was detached as broken."""
    assert _active_parts(node, name) == parts
    assert node.query("SELECT count() FROM {}".format(name)).strip() == "2"
    assert _broken_on_start(node, name) == "0"


def _cold_attach_with_parked_walk(node, name, respond, settings=None):
    """Runs `ATTACH TABLE` on `_detach_cold`'s table with the first `_log/` GET of its namespace life parked, stops
    the query and releases the GET with `respond`. Returns the request, the life's id, the release time and the
    active parts before the detach."""
    life, parts = _detach_cold(node, name)
    _arm_rules([_rule("GET", [STOP_PREFIX, "cas/ns/stream/{}/_log/".format(life)], "hold")])
    request = node.get_query_request("ATTACH TABLE {}".format(name), query_id=name, settings=settings, timeout=120)
    released_ms = _stop_and_release(node, name, "/_log/", respond=respond, kill=settings is None)
    _wait_until(lambda: request.process.poll() is not None, timeout=60)
    return request, life, released_ms, parts


def _broken_on_start(node, name):
    return node.query(
        "SELECT count() FROM system.detached_parts WHERE table = '{}' AND reason = 'broken-on-start'".format(name)).strip()


def test_killed_cold_attach_keeps_parts_active(node_stop):
    """A stopped `ATTACH TABLE` whose cold ref walk reads a healthy store, then a second `ATTACH` if the
    stop ended the first one: every part is active. When the first `ATTACH` fails, it fails in the ref walk
    before any part loads, so the `broken-on-start` check then covers only the second `ATTACH`."""
    request, _, _, parts = _cold_attach_with_parked_walk(node_stop, "cold_attach", respond="forward")
    _, error = request.get_answer_and_error()
    if request.process.returncode != 0:
        assert re.search(r"Code: 394\b", error), error
        node_stop.query("ATTACH TABLE cold_attach")
    _assert_reattached(node_stop, "cold_attach", parts)
    assert _remaining_counts() == [0]


def test_kill_during_cold_ref_walk(node_stop):
    """An `ATTACH TABLE` whose query timed out while its cold ref walk failed ends without another walk; a
    second query recovers the data. The timeout's 159 is a transient code, so only the owner check keeps
    recovery from walking again."""
    request, life, released_ms, parts = _cold_attach_with_parked_walk(
        node_stop, "cold_walk", respond="503", settings={"max_execution_time": 3, "timeout_overflow_mode": "throw"})
    error = request.get_error()
    assert re.search(r"Code: 159\b", error), error
    trace = _stats()["trace"]
    assert not [r for r in trace if life in r["path"] and r["t_mono_ms"] > released_ms], trace
    node_stop.query("ATTACH TABLE cold_walk")
    _assert_reattached(node_stop, "cold_walk", parts)


def test_kill_in_recovery_backoff_keeps_the_store_error(node_stop):
    """A cold `ATTACH TABLE` whose ref walk failed on store errors while the query was live, killed in the backoff
    before the next walk: no other walk starts, and the query ends with the walk's own retryable `NETWORK_ERROR`, not
    with its stop. A second `ATTACH` loads every part, and none is detached as broken."""
    name = "backoff_kill"
    life, parts = _detach_cold(node_stop, name)
    # Every read of the life's log fails, so the walk fails once its request window passes.
    _arm_rules([_rule("GET", [STOP_PREFIX, "cas/ns/stream/{}/_log/".format(life)], "503", count=1000)])

    def recovery_retries():
        return int(node_stop.http_query(
            "SELECT sum(value) FROM system.events WHERE event = 'CASRefRecoveryRetries'").strip() or 0)

    retries_before = recovery_retries()
    request = node_stop.get_query_request("ATTACH TABLE {}".format(name), query_id=name, timeout=120)
    # Counted right before the backoff, which lasts a second before the next walk. Polled and killed over HTTP:
    # starting a client per poll or for the kill can take most of that second in a sanitizer build.
    end = time.monotonic() + 60
    while recovery_retries() == retries_before:
        assert time.monotonic() < end and request.process.poll() is None, "the walk did not fail"
        time.sleep(0.02)
    life_gets_at_kill = len([r for r in _stats()["trace"] if life in r["path"]])
    node_stop.http_query("KILL QUERY WHERE query_id = '{}' ASYNC".format(name))
    _wait_until(lambda: request.process.poll() is not None, timeout=60)
    error = request.get_error()
    # The walk's own give-up on the life's log, not a retry-later of another request.
    assert re.search(r"Code: 210\b", error) and re.search(r"_log/.*gave up at the \w+ deadline", error, re.DOTALL), error
    assert len([r for r in _stats()["trace"] if life in r["path"]]) == life_gets_at_kill, "another walk started"

    control_call(cluster.proxy_url, "/config", {"reset": True})
    node_stop.query("ATTACH TABLE {}".format(name))
    _assert_reattached(node_stop, name, parts)


def _blob_puts_after(trace, released_ms):
    return [r for r in trace if r["method"] == "PUT" and "/blobs/" in r["path"] and r["t_mono_ms"] > released_ms]


def test_kill_while_blob_head_is_parked_publishes_nothing(node_stop):
    """A query killed while the `HEAD` of its part's only blob, a new body, is parked: the `HEAD` is released and
    answers 404, which the S3 client reports as the query's stop, so the upload ends with 394 before any publication
    of that blob. No blob publication starts after the release, no part is committed, and the next insert succeeds.
    An outcome test: the check before a publication is not reached here; the unit tests cover it."""
    node_stop.query("CREATE TABLE blob_head_kill {}".format(ONE_BLOB_TABLE))
    _arm_rules([_rule("HEAD", [STOP_PREFIX, "/blobs/"], "hold")])
    request, query_id = _blob_fixture_insert(node_stop, "blob_head_kill", ONE_BLOB_INSERT)
    released_ms = _stop_and_release(node_stop, query_id, "/blobs/")
    _wait_until(lambda: request.process.poll() is not None, timeout=60)
    trace = _stats()["trace"]
    held = next(r for r in trace if r["rule"] == "hold")
    assert held["status"] == 404, trace
    assert not [r for r in trace if r["method"] == "PUT" and r["path"] == held["path"]], trace
    assert not _blob_puts_after(trace, released_ms), trace
    error = request.get_error()
    assert re.search(r"Code: 394\b", error), error
    assert _remaining_counts() == [0]
    assert node_stop.query("SELECT count() FROM blob_head_kill").strip() == "0"

    node_stop.query("INSERT INTO blob_head_kill VALUES (1, 'next')")
    assert node_stop.query("SELECT count() FROM blob_head_kill").strip() == "1"


def _blob_requests(trace, method):
    return [r for r in trace if r["method"] == method and "/blobs/" in r["path"]]


# One blob per part: a packed part keeps every file in `data.packed`.
ONE_BLOB_TABLE = "(id UInt64, payload String) ENGINE = MergeTree ORDER BY id " \
                 "SETTINGS storage_policy = '{}', min_bytes_for_full_part_storage = '1G'".format(STOP_POLICY)
ONE_BLOB_INSERT = "INSERT INTO {} SELECT number, randomPrintableASCII(100) FROM numbers(10000)"
# Two new blobs per part: the `Wide` column bodies are random. Uncompressed fixed-length values make the marks and
# the index the same in every part, so after the first part they are reused and only answer a `HEAD`. The second
# argument of `randomPrintableASCII` keeps the two calls distinct: one call would give both columns one body.
TWO_BLOB_TABLE = "(a String CODEC(NONE), b String CODEC(NONE)) ENGINE = MergeTree ORDER BY tuple() " \
                 "SETTINGS storage_policy = '{}', min_bytes_for_wide_part = 0, min_rows_for_wide_part = 0, " \
                 "min_bytes_for_full_part_storage = 0".format(STOP_POLICY)
TWO_BLOB_INSERT = "INSERT INTO {} SELECT randomPrintableASCII(100, 1), randomPrintableASCII(100, 2) FROM numbers(10000)"


def _checked_blob_fixture(node, name, table, insert, new_blobs):
    """Creates `name`, after checking on two other tables of the same shape that an insert of `insert` publishes
    exactly `new_blobs` blobs and reuses every other one. The first of them stores the reusable bodies."""
    for suffix in ("_warm", "_control"):
        node.query("CREATE TABLE {}{} {}".format(name, suffix, table))
    _arm_rules([])
    node.query(insert.format(name + "_warm"), settings={"async_insert": 0})
    seen = len(_stats()["trace"])
    node.query(insert.format(name + "_control"), settings={"async_insert": 0})
    trace = _stats()["trace"][seen:]
    puts = sorted({r["path"] for r in _blob_requests(trace, "PUT")})
    missing = sorted({r["path"] for r in _blob_requests(trace, "HEAD") if r["status"] == 404})
    assert len(puts) == new_blobs and puts == missing, \
        "the fixture of {} publishes {} blob(s), not {}: PUT {}, HEAD 404 {}".format(name, len(puts), new_blobs, puts, missing)
    node.query("CREATE TABLE {} {}".format(name, table))
    control_call(cluster.proxy_url, "/config", {"reset": True})


def _blob_fixture_insert(node, name, insert):
    query_id = name + "_insert"
    request = node.get_query_request(insert.format(name), query_id=query_id, settings={"async_insert": 0}, timeout=120)
    return request, query_id


def test_kill_during_last_blob_upload_commits_the_part(node_stop):
    """The insert's part has one blob. A query killed while its `PUT` is parked: the `PUT` is released and lands, and
    adoption, promotion and the part rename are no safe points and meet no failure, so the part is committed. No blob
    publication starts after the release."""
    name = "blob_last_put_kill"
    _checked_blob_fixture(node_stop, name, ONE_BLOB_TABLE, ONE_BLOB_INSERT, new_blobs=1)
    _arm_rules([_rule("PUT", [STOP_PREFIX, "/blobs/"], "hold")])
    request, query_id = _blob_fixture_insert(node_stop, name, ONE_BLOB_INSERT)
    released_ms = _stop_and_release(node_stop, query_id, "/blobs/")
    _wait_until(lambda: request.process.poll() is not None, timeout=60)
    trace = _stats()["trace"]
    puts = _blob_requests(trace, "PUT")
    assert [(r["rule"], r["status"]) for r in puts] == [("hold", 200)], trace
    assert not _blob_puts_after(trace, released_ms), trace
    _, error = request.get_answer_and_error()
    # The query may still report its kill once the part is committed.
    if request.process.returncode != 0:
        assert re.search(r"Code: 394\b", error), error
    assert node_stop.query("SELECT count() FROM {}".format(name)).strip() == "10000"
    assert _remaining_counts() == [0]

    node_stop.query("INSERT INTO {} VALUES (100000, 'next')".format(name))
    assert node_stop.query("SELECT count() FROM {} WHERE id = 100000".format(name)).strip() == "1"


def test_kill_during_first_blob_upload_publishes_no_later_blob(node_stop):
    """The insert's part has two new blobs, published one after another. A query killed while the first `PUT` is
    parked: the `PUT` is released and lands, then the second blob's `HEAD` answers 404, which the S3 client reports as
    the query's stop. The second blob is not published, the insert ends with 394 and commits nothing."""
    name = "blob_first_put_kill"
    _checked_blob_fixture(node_stop, name, TWO_BLOB_TABLE, TWO_BLOB_INSERT, new_blobs=2)
    _arm_rules([_rule("PUT", [STOP_PREFIX, "/blobs/"], "hold")])
    request, query_id = _blob_fixture_insert(node_stop, name, TWO_BLOB_INSERT)
    released_ms = _stop_and_release(node_stop, query_id, "/blobs/")
    _wait_until(lambda: request.process.poll() is not None, timeout=60)
    trace = _stats()["trace"]
    held = next(r for r in trace if r["rule"] == "hold")
    assert held["status"] == 200, trace
    later_misses = [r for r in _blob_requests(trace, "HEAD")
                    if r["t_mono_ms"] > released_ms and r["path"] != held["path"] and r["status"] == 404]
    assert len(later_misses) == 1, trace
    assert not [r for r in _blob_requests(trace, "PUT") if r["path"] == later_misses[0]["path"]], trace
    assert not _blob_puts_after(trace, released_ms), trace
    error = request.get_error()
    assert re.search(r"Code: 394\b", error), error
    assert node_stop.query("SELECT count() FROM {}".format(name)).strip() == "0"
    assert _remaining_counts() == [0]

    node_stop.query("INSERT INTO {} VALUES ('next', 'next')".format(name))
    assert node_stop.query("SELECT count() FROM {}".format(name)).strip() == "1"


LIFE_LOG = re.compile(r"cas/ns/stream/([0-9a-f]+)/_log/")


def _written_manifests(node, trace):
    """The text lines of each part manifest that landed in `trace`, by namespace and manifest identity."""
    manifests = {}
    for r in trace:
        if r["method"] == "PUT" and r["status"] == 200 and "/cas/manifests/" in r["path"]:
            lines = _stored_lines(node, r["path"])
            header = json.loads(lines[1])
            manifests[(header["namespace"], header["epoch"], header["build"], header["ord"])] = lines
    return manifests


def _committed_installs(node, trace, life):
    """`(part, manifest identity, record)` for each committed binding that a landed ref-log record of `life` in
    `trace` installs. A precommit binding is not one."""
    return [(op["new_ref"], (op["new_epoch"], op["new_build"], op["new_ord"]), r)
            for r in _landed_log_records(trace, life) for op in _log_ops(node, r)
            if op.get("new_kind") == "committed"]


def _prepare_merge(node_stop, name, *, fast_cleanup=False):
    # Keep startup from running another merge or deleting its inputs before we inspect them.
    _arm_rules([])
    sql = (_create_sql(name) + ", merge_selector_algorithm = 'Manual', old_parts_lifetime = 3600, "
           "min_bytes_for_full_part_storage = 0, min_bytes_for_wide_part = 0")
    if fast_cleanup:
        sql += (", temporary_directories_lifetime = 1, merge_tree_clear_old_temporary_directories_interval_seconds = 1, "
                "cleanup_delay_period = 1, max_cleanup_delay_period = 1, cleanup_delay_period_random_add = 0")
    node_stop.query(sql)
    life = _life_of(_stats()["trace"], _table_uuid(node_stop, name))
    for values in ("(1, 'a'), (2, 'b')", "(3, 'c'), (4, 'd')"):
        node_stop.query(f"INSERT INTO {name} SETTINGS async_insert = 0 VALUES {values}")
    sources = _active_parts(node_stop, name).splitlines()
    assert len(sources) == 2
    _assert_merge_rows(node_stop, name, sources)
    target = node_stop.query(
        f"SELECT concat('all_', toString(min(min_block_number)), '_', toString(max(max_block_number)), '_1') "
        f"FROM system.parts WHERE database = 'default' AND table = '{name}' AND active"
    ).strip()
    return life, sources, target


def _assert_merge_rows(node_stop, name, parts):
    assert _active_parts(node_stop, name).splitlines() == parts
    assert node_stop.query(f"SELECT id, payload FROM {name} ORDER BY id") == "1\ta\n2\tb\n3\tc\n4\td\n"


def _arm_merge_reply_loss(life, *, allow_recovery):
    # Forward precommit and promote. Lose the reply to the next ref-log PUT.
    # For a crash, also hide the outcome from every retry and settling read.
    path = [STOP_PREFIX, f"cas/ns/stream/{life}/_log/"]
    _arm(reset=True, modes=["drop_after_forward"], methods=["PUT"] if allow_recovery else ["PUT", "GET", "HEAD"],
         path_substring=path, trace_path_substring=path, remaining_faults=1 if allow_recovery else None,
         rules=[_rule("PUT", path, "forward", count=2)])


def _owner_transition(node, record):
    op, = [op for op in _log_ops(node, record) if op["op"] == "owner_transition"]
    return op


def _remaining_bindings(node, records, allowed_refs):
    """Replay newly created bindings. A removal must consume the exact version installed earlier."""
    live = set()
    fields = ("kind", "ref", "epoch", "build", "ord")
    for record in records:
        for op in _log_ops(node, record):
            if op["op"] != "owner_transition":
                continue
            if "old_ref" in op:
                live.remove(tuple(op["old_" + k] for k in fields))
            if "new_ref" in op:
                ref = op["new_ref"]
                assert ref in allowed_refs, op
                binding = tuple(op["new_" + k] for k in fields)
                assert binding not in live, op
                live.add(binding)
    return live


def _check_merge_publication(node, records):
    precommit, promote = (_owner_transition(node, record) for record in records)
    assert "old_kind" not in precommit and precommit["new_kind"] == promote["old_kind"] == "precommit"
    assert promote["new_kind"] == "committed" and promote["new_ref"].startswith("tmp_merge_")
    for field in ("ref", "epoch", "build", "ord"):
        assert precommit["new_" + field] == promote["old_" + field] == promote["new_" + field]
    return promote


def _check_lost_merge_transition(node, life, stats):
    # Verify the records in RustFS directly. Counting requests alone cannot
    # distinguish a move from a compensating drop, or catch a misplaced fault.
    landed = _landed_log_records(stats["trace"], life)
    assert len(landed) == 2, _brief(stats["trace"])
    promote = _check_merge_publication(node, landed)
    lost = [r for r in stats["drop_after_forward"] if r["method"] == "PUT" and r["upstream_status"] == 200]
    assert len(lost) == 1, stats["drop_after_forward"]
    op = _owner_transition(node, lost[0])
    for field in ("kind", "ref", "epoch", "build", "ord"):
        assert promote["new_" + field] == op["old_" + field]
    return promote["new_ref"], op


def test_crash_after_merge_move_without_reply(node, node_stop):
    name = "merge_move_lost_reply"
    life, sources, target = _prepare_merge(node_stop, name)
    optimize = f"OPTIMIZE TABLE {name} FINAL SETTINGS optimize_throw_if_noop = 1"
    _arm_merge_reply_loss(life, allow_recovery=False)
    request = node_stop.get_query_request(optimize, timeout=120)
    stopped = False
    try:
        _wait_until(lambda: any(r["method"] == "PUT" and r["upstream_status"] == 200
                                for r in _stats()["drop_after_forward"]), timeout=60)
        assert request.process.poll() is None
        stopped = node_stop.stop_clickhouse(kill=True)
        assert stopped
        stats = _stats()
    finally:
        control_call(cluster.proxy_url, "/config", {"reset": True})
        if stopped:
            try:
                request.get_error()
            finally:
                node_stop.start_clickhouse(start_wait_sec=180)
        else:
            request.get_answer_and_error()

    temp, move = _check_lost_merge_transition(node, life, stats)
    assert temp == f"tmp_merge_{target}"
    assert move["new_kind"] == "committed" and move["new_ref"] == target
    for field in ("epoch", "build", "ord"):
        assert move["old_" + field] == move["new_" + field]
    unacknowledged = [r for r in stats["trace"] if r["rule"] != "forward"]
    assert unacknowledged and all(r["fault"] == "drop_after_forward" for r in unacknowledged), _brief(stats["trace"])
    _assert_merge_rows(node_stop, name, [target])
    # Startup schedules loading of outdated parts in the background.
    _wait_until(lambda: part_names(node_stop, name) == sorted(sources + [target]), timeout=60,
                describe=lambda: part_names(node_stop, name))
    assert _broken_on_start(node_stop, name) == "0"

    # A subsequent merge must consume the recovered result exactly once.
    node_stop.query(f"INSERT INTO {name} SETTINGS async_insert = 0 VALUES (5, 'e')")
    node_stop.query(optimize)
    assert len(_active_parts(node_stop, name).splitlines()) == 1
    assert node_stop.query(f"SELECT id, payload FROM {name} ORDER BY id") == "1\ta\n2\tb\n3\tc\n4\td\n5\te\n"


@pytest.mark.parametrize("next_writer", ["insert", "optimize"])
@pytest.mark.parametrize("transition", ["promote", "move"])
def test_next_writer_replays_unapplied_merge_transition(node_stop, transition, next_writer):
    """RustFS never sees the failed PUTs. ClickHouse has already sent them and must resolve that exact attempt."""
    name = f"merge_unapplied_{transition}_{next_writer}"
    life, sources, target = _prepare_merge(node_stop, name, fast_cleanup=next_writer == "optimize")
    # Keep cleanup from resolving the failed append before the immediate retry.
    node_stop.query(f"SYSTEM STOP CLEANUP {name}")
    temporary = f"tmp_merge_{target}"
    optimize = f"OPTIMIZE TABLE {name} FINAL SETTINGS optimize_throw_if_noop = 1"
    path = [STOP_PREFIX, f"cas/ns/stream/{life}/_log/"]
    forwarded = 1 if transition == "promote" else 2
    wedged = _events(node_stop, "CASRefAppendWedged")
    unwedged = _events(node_stop, "CASRefAppendUnwedged")
    _arm(reset=True, modes=["503"], methods=["PUT"], path_substring=path, trace_path_substring=path,
         trace_bodies=True, rules=[_rule("PUT", path, "forward", count=forwarded)])
    error = node_stop.query_and_get_error(optimize, timeout=120)
    assert "outcome is unknown" in error and "gave up after a request was sent" in error, error
    assert _events(node_stop, "CASRefAppendWedged") == wedged + 1
    _assert_merge_rows(node_stop, name, sources)

    trace = _stats()["trace"]
    landed = _landed_log_records(trace, life)
    assert len(landed) == forwarded, _brief(trace)
    rejected = [r for r in trace if r["method"] == "PUT" and r["rule"] != "forward"]
    assert rejected and all(r["fault"] == "503" and r["status"] == 503 for r in rejected), _brief(trace)
    key = rejected[0]["path"]
    assert any(r["method"] == "GET" and r["path"] == key and r["status"] == 404 for r in trace), _brief(trace)

    # Retry the exact merge before any other write can clear the way, or let an independent INSERT resolve it.
    control_call(cluster.proxy_url, "/config", {"rate": 0})
    if next_writer == "insert":
        node_stop.query(f"INSERT INTO {name} SETTINGS async_insert = 0 VALUES (5, 'e')", timeout=120)
    else:
        request = node_stop.get_query_request(optimize, timeout=120)
        _, retry_error = request.get_answer_and_error()
        if request.process.returncode:
            _assert_merge_rows(node_stop, name, sources)
            if transition == "promote":
                # Replay published the old temporary manifest under the same deterministic merge name.
                conflict = f"promote: ref '{temporary}' already names a different committed manifest"
                assert "Code: 210." in retry_error and conflict in retry_error, retry_error
                assert _events(node_stop, "CASRefAppendUnwedged") == unwedged + 1

                def cleaned():
                    records = _landed_log_records(_stats()["trace"], life)
                    return not _remaining_bindings(node_stop, records, {temporary})
            else:
                # Merge selection refused the range before any CAS write. Wait through Deleting as well.
                blocked = "outdated part in a gap between two active parts"
                assert "Code: 388." in retry_error and blocked in retry_error, retry_error
                assert _events(node_stop, "CASRefAppendUnwedged") == unwedged
                state = (f"SELECT _state FROM system.parts WHERE database = 'default' AND table = '{name}' "
                         f"AND name = '{target}'")
                assert node_stop.query(state) == "Outdated\n"

                def cleaned():
                    return not node_stop.query(state)

            node_stop.query(f"SYSTEM START CLEANUP {name}")
            _wait_until(cleaned, timeout=60, describe=lambda: _brief(_stats()["trace"]))
            _assert_merge_rows(node_stop, name, sources)
            node_stop.query(optimize, timeout=120)

    assert _events(node_stop, "CASRefAppendUnwedged") == unwedged + 1
    recovery = _landed_log_records(_stats()["trace"][len(trace):], life)
    assert recovery, _brief(_stats()["trace"])
    replay = recovery[0]
    assert replay["path"] == key and replay["body"] and all(
        r["path"] == key and r["body"] == replay["body"] for r in rejected
    ), _brief(trace + recovery)
    promote = _check_merge_publication(node_stop, (landed + [replay])[:2])
    assert promote["new_ref"] == temporary, promote
    if transition == "move":
        move = _owner_transition(node_stop, replay)
        assert move["old_ref"] == temporary and move["new_ref"] == target
        assert move["old_kind"] == move["new_kind"] == "committed"
        for field in ("epoch", "build", "ord"):
            assert move["old_" + field] == move["new_" + field] == promote["new_" + field]

    if next_writer == "optimize":
        _assert_merge_rows(node_stop, name, [target])
        live = _remaining_bindings(node_stop, landed + recovery, {temporary, target})
        assert [(kind, ref) for kind, ref, *_ in live] == [("committed", target)], live
        return

    # Replaying a ref-log transaction does not commit the failed MergeTree transaction in memory.
    active = set(part_names(node_stop, name, active_only=True))
    inserted, = active - set(sources)
    assert active == set(sources) | {inserted} and inserted != target
    rows = f"SELECT id, payload FROM {name} ORDER BY id"
    expected = "1\ta\n2\tb\n3\tc\n4\td\n5\te\n"
    assert node_stop.query(rows) == expected
    node_stop.restart_clickhouse()
    expected_parts = {target, inserted} if transition == "move" else active
    assert set(part_names(node_stop, name, active_only=True)) == expected_parts
    assert node_stop.query(rows) == expected
    assert _broken_on_start(node_stop, name) == "0"

    # By the end of recovery, only a replayed temporary publication should have been removed.
    # A replayed move already consumed that name.
    later = _landed_log_records(_stats()["trace"][len(trace):], life)[1:]
    changes = [op for record in later for op in _log_ops(node_stop, record)
               if op.get("old_ref") in (temporary, target) or op.get("new_ref") in (temporary, target)]
    if transition == "promote":
        drop, = changes
        assert drop["old_ref"] == temporary and drop["old_kind"] == "committed" and "new_ref" not in drop, drop
        for field in ("epoch", "build", "ord"):
            assert drop["old_" + field] == promote["new_" + field]
    else:
        assert not changes, changes
    node_stop.query(optimize, timeout=120)
    assert len(part_names(node_stop, name, active_only=True)) == 1
    assert node_stop.query(rows) == expected


@pytest.mark.parametrize("allow_recovery", [True, False], ids=["settled", "unresolved"])
def test_merge_rollback_recovers_a_lost_drop_reply(node_stop, allow_recovery):
    """A lost reply to the rollback of a published merge must not hide the original error or lose its inputs."""
    name = "merge_rollback_lost_reply"
    life, sources, target = _prepare_merge(node_stop, name)
    optimize = f"OPTIMIZE TABLE {name} FINAL SETTINGS optimize_throw_if_noop = 1"
    failed_drops = "CASRefRollbackBestEffortDropFailed"
    before = _events(node_stop, failed_drops)
    wedged = _events(node_stop, "CASRefAppendWedged")
    _arm_merge_reply_loss(life, allow_recovery=allow_recovery)
    node_stop.query("SYSTEM ENABLE FAILPOINT cas_fail_after_part_promote")
    try:
        error = node_stop.query_and_get_error(optimize, timeout=120)
    finally:
        node_stop.query("SYSTEM DISABLE FAILPOINT cas_fail_after_part_promote")

    assert re.search(r"Code: 710\b", error) and "FAULT_INJECTED" in error, error
    stats = _stats()
    temporary, op = _check_lost_merge_transition(node_stop, life, stats)
    assert temporary == f"tmp_merge_{target}", op
    assert not any(key.startswith("new_") for key in op), op
    manifest = "{old_epoch}:{old_build}:{old_ord}".format(**op)
    assert f"cas_fail_after_part_promote manifest={manifest} for " in error and f"/{temporary}" in error, error

    lost, = [r for r in stats["drop_after_forward"] if r["method"] == "PUT" and r["upstream_status"] == 200]
    attempts = [r for r in stats["trace"] if r["path"] == lost["path"]]
    assert attempts[0]["method"] == "PUT" and attempts[0]["fault"] == "drop_after_forward", _brief(attempts)
    reads = [r for r in attempts[1:] if r["method"] == "GET"]
    if allow_recovery:
        assert len(stats["drop_after_forward"]) == 1
        assert any(r["status"] in (200, 206) for r in reads), _brief(attempts)
        assert _events(node_stop, failed_drops) == before
        assert _events(node_stop, "CASRefAppendWedged") == wedged
    else:
        # Hide even a successful settling read until the rollback gives up. Its error must only be logged and counted.
        assert reads and all(r["fault"] == "drop_after_forward" for r in attempts), _brief(attempts)
        assert any(r["path"] == lost["path"] and r["method"] == "GET" and r["upstream_status"] in (200, 206)
                   for r in stats["drop_after_forward"]), stats["drop_after_forward"]
        assert _events(node_stop, failed_drops) == before + 1
        assert _events(node_stop, "CASRefAppendWedged") == wedged + 1
    _assert_merge_rows(node_stop, name, sources)

    control_call(cluster.proxy_url, "/config", {"reset": True})
    _arm_rules([])
    node_stop.restart_clickhouse()
    _assert_merge_rows(node_stop, name, sources)
    # A second drop on startup would mask a failure to replay the original compensation.
    recovery = _landed_log_records(_stats()["trace"], life)
    assert not [change for r in recovery for change in _log_ops(node_stop, r)
                if change.get("old_ref") in (temporary, target) or change.get("new_ref") in (temporary, target)]
    node_stop.query(optimize, timeout=120)
    _assert_merge_rows(node_stop, name, [target])
    retry = _committed_installs(node_stop, _stats()["trace"], life)
    assert [ref for ref, _, _ in retry] == [temporary, target], retry
    assert retry[0][1] == retry[1][1] != (op["old_epoch"], op["old_build"], op["old_ord"])


@pytest.mark.parametrize("operation", ["detach_part", "detach_partition", "drop_partition", "truncate"])
def test_failed_empty_part_publication_preserves_sources(node_stop, operation):
    """Stop before promoting a cover. The detached copies and earlier temporary
    covers are durable, but the original rows must still be visible exactly once."""
    node = node_stop
    name = "cover_" + operation
    _arm_rules([])
    node.query(
        f"CREATE TABLE {name} (id UInt64, payload String) ENGINE = MergeTree PARTITION BY intDiv(id, 10) "
        f"ORDER BY id SETTINGS storage_policy = '{STOP_POLICY}', merge_selector_algorithm = 'Manual', "
        "min_bytes_for_full_part_storage = 0, min_bytes_for_wide_part = 0, remove_empty_parts = 0"
    )
    life = _life_of(_stats()["trace"], _table_uuid(node, name))
    for i in (11, 12, 21):
        node.query(f"INSERT INTO {name} VALUES ({i}, 'row{i}')", settings={"async_insert": 0})
    table = f"database = 'default' AND table = '{name}'"
    active = (f"SELECT name, min_block_number, max_block_number, rows FROM system.parts "
              f"WHERE {table} AND active ORDER BY name")
    detached = f"SELECT name FROM system.detached_parts WHERE {table} ORDER BY name"
    rows = f"SELECT id, payload FROM {name} ORDER BY id"
    sources = node.query(active).splitlines()
    original = "11\trow11\n12\trow12\n21\trow21\n"
    assert node.query(rows) == original
    first, second, neighbor = node.query(f"SELECT _part FROM {name} ORDER BY id").splitlines()
    assert [line.split("\t")[0] for line in sources] == [first, second, neighbor]
    targets = [first] if operation == "detach_part" else [first, second]
    if operation == "truncate":
        targets.append(neighbor)
    clones = targets if operation.startswith("detach") else []
    sql = {
        "detach_part": f"ALTER TABLE {name} DETACH PART '{first}'",
        "detach_partition": f"ALTER TABLE {name} DETACH PARTITION 1",
        "drop_partition": f"ALTER TABLE {name} DROP PARTITION 1",
        "truncate": f"TRUNCATE TABLE {name}",
    }[operation]
    covers = {part: part.removesuffix("_0") + "_1" for part in targets}
    # Each clone and each empty part first precommits, then promotes. Hold the
    # clone's promote for the concurrent ATTACH, or the second cover's precommit.
    single = operation == "detach_part"
    forwarded = 1 if single else 2 * (len(clones) + 1)
    path = [STOP_PREFIX, f"cas/ns/stream/{life}/_log/"]
    seen = len(_stats()["trace"])
    _arm_rules([_rule("PUT", path, "forward", count=forwarded), _rule("PUT", path, "hold")])
    fault = "cas_fail_before_part_promote"
    request = node.get_query_request(sql, timeout=120)
    try:
        parked, = _wait_until(lambda: control_call(cluster.proxy_url, "/parked")["parked"], timeout=60)
        if single:
            # The temporary directory holder makes ATTACH skip the clone until DETACH releases it.
            node.http_query(f"ALTER TABLE {name} ATTACH PART '{first}'", method="POST", timeout=5)
            assert node.http_query(rows, timeout=5) == original
        node.http_query(f"SYSTEM ENABLE FAILPOINT {fault}", method="POST", timeout=5)
        assert control_call(cluster.proxy_url, "/parked")["parked"] == [parked]
        control_call(cluster.proxy_url, "/release", {"id": parked["id"], "respond": "forward"})
        error = request.get_error()
        trace = _stats()["trace"][seen:]
    finally:
        control_call(cluster.proxy_url, "/config", {"reset": True})
        node.query(f"SYSTEM DISABLE FAILPOINT {fault}")
        if request.process.poll() is None:
            request.get_answer_and_error()

    failed = f"tmp_empty_{covers[first if single else second]}"
    assert "FAULT_INJECTED" in error and fault in error and f"/{failed}" in error, error
    held, = [r for r in _landed_log_records(trace, life) if r["rule"] == "hold"]
    op = _owner_transition(node, held)
    if single:
        assert op["new_kind"] == "committed" and op["new_ref"] == f"detached/{first}", op
    else:
        assert op["new_kind"] == "precommit" and op["new_ref"] == failed, op
    installed = [ref for ref, _, _ in _committed_installs(node, trace, life)]
    assert installed == [f"detached/{part}" for part in clones] + ([] if single else [f"tmp_empty_{covers[first]}"])

    def check_sources():
        assert node.query(active).splitlines() == sources
        assert node.query(detached).splitlines() == clones
        assert node.query(rows) == original

    check_sources()
    records = _landed_log_records(trace, life)
    allowed = {*installed, failed}
    live = _remaining_bindings(node, records, allowed)
    assert all(kind == "committed" and ref != failed for kind, ref, *_ in live), live

    _arm_rules([])
    start = len(_stats()["trace"])
    node.restart_clickhouse()
    check_sources()
    # A successful retry must not be what eventually removes the temporary covers.
    records += _landed_log_records(_stats()["trace"][start:], life)
    live = _remaining_bindings(node, records, allowed)
    assert sorted((kind, ref) for kind, ref, *_ in live) == [("committed", f"detached/{part}") for part in clones], live

    # For DETACH the copies survived. Cover the originals without cloning them a second time.
    node.query(sql.replace("DETACH", "DROP"))
    expected = []
    for line in sources:
        part, low, high, _ = line.split("\t")
        expected.append(f"{covers[part]}\t{low}\t{high}\t0" if part in covers else line)

    def check_covers():
        assert node.query(active).splitlines() == expected
        assert node.query(detached).splitlines() == clones
        assert node.query(rows) == "".join(line for part, line in zip((first, second, neighbor), original.splitlines(True))
                                          if part not in covers)

    check_covers()
    node.restart_clickhouse()
    check_covers()
    if clones:
        node.query(sql.replace("DETACH", "ATTACH"))
        assert node.query(detached) == ""
        assert node.query(rows) == original


@pytest.mark.parametrize("failure", ["retry", "rollback", "outage"])
def test_drop_detached_partition_retries_only_the_failed_removal(node_stop, failure):
    """A transient failure permits an internal retry. A longer one can require rollback.
    Even if rollback also fails, a later DROP must finish removing the detached parts."""
    node = node_stop
    name = "drop_detached_retry"
    _arm_rules([])
    node.query(f"CREATE TABLE {name} (id UInt64, payload String) ENGINE = MergeTree "
               "PARTITION BY intDiv(id, 10) ORDER BY id "
               f"SETTINGS storage_policy = '{STOP_POLICY}', merge_selector_algorithm = 'Manual', "
               "min_bytes_for_full_part_storage = 0, min_bytes_for_wide_part = 0, "
               "old_parts_lifetime = 0, remove_empty_parts = 1, cleanup_delay_period = 1, "
               "max_cleanup_delay_period = 1, cleanup_delay_period_random_add = 0")
    for i in (1, 2, 3, 10):
        node.query(f"INSERT INTO {name} SETTINGS async_insert = 0 VALUES ({i}, 'shared')")
    *sources, neighbor = node.query(f"SELECT _part FROM {name} ORDER BY id").splitlines()
    assert len(set(sources)) == 3
    node.query(f"ALTER TABLE {name} DETACH PARTITION 0")
    where = f"database = 'default' AND table = '{name}'"
    archived = f"SELECT name FROM system.detached_parts WHERE {where} ORDER BY name"
    assert node.query(archived).splitlines() == sorted(sources)
    _wait_until(lambda: node.query(f"SELECT name, _state FROM system.parts WHERE {where}") == f"{neighbor}\tActive\n",
                timeout=60)

    setup = _stats()["trace"]
    life = _life_of(setup, _table_uuid(node, name))
    path = [STOP_PREFIX, f"cas/ns/stream/{life}/_log/"]
    # Let the three renames and one drop land. Reject the next PUT at the proxy
    # and identify the operation independently from the stored retry below.
    drop = f"ALTER TABLE {name} DROP DETACHED PARTITION 0 SETTINGS allow_drop_detached = 1"
    forwarded = _rule("PUT", path, "forward", count=4)
    if failure == "outage":
        # While the pending append cannot be resolved, even a compensating rename can fail before its own PUT.
        _arm(reset=True, modes=["503"], methods=["PUT"], path_substring=path,
             trace_path_substring=path, trace_bodies=True, rules=[forwarded])
        try:
            error = node.query_and_get_error(drop, timeout=120)
            # Exclude any recovery writes that may start as soon as the outage ends.
            trace = _stats()["trace"]
        finally:
            control_call(cluster.proxy_url, "/config", {"rate": 0})
        assert "outcome is unknown" in error, error
    elif failure == "rollback":
        # The window in storage_conf_stop.xml is 19 s. A retry needs two
        # 9 s envelopes. Hold only this PUT past the 1 s slack so the
        # original call fails. Let the next writer settle that append during rollback.
        wedged = _events(node, "CASRefAppendWedged")
        _arm_rules([forwarded, _rule("PUT", path, "hold")])
        request = node.get_query_request(drop, timeout=120)
        try:
            held, = _wait_until(lambda: control_call(cluster.proxy_url, "/parked")["parked"], timeout=60)
            _wait_until(lambda: now_mono_ms(cluster.proxy_url) - held["t_mono_ms"] > 1500, timeout=5)
        finally:
            for pending in control_call(cluster.proxy_url, "/parked")["parked"]:
                control_call(cluster.proxy_url, "/release", {"id": pending["id"], "respond": "503"})
            error = request.get_error()
        assert "outcome is unknown" in error, error
        assert _events(node, "CASRefAppendWedged") == wedged + 1
    else:
        _arm_rules([forwarded, _rule("PUT", path, "503")])
        node.query(drop, timeout=90)

    if failure != "outage":
        trace = _stats()["trace"][len(setup):]
    puts = [r for r in trace if r["method"] == "PUT" and path[1] in r["path"]]
    records = _landed_log_records(puts, life)
    assert len(records) >= 4 and puts[:4] == records[:4], _brief(puts)
    moved = set()
    for record in records[:3]:
        op = _owner_transition(node, record)
        assert op["old_ref"] in {f"detached/{part}" for part in sources}
        assert op["new_ref"] == op["old_ref"].replace("detached/", "detached/deleting_")
        moved.add(op["new_ref"])
    first = _cleanup_drop(node, records[3])
    assert len(moved) == 3 and first in moved
    if failure == "outage":
        assert len(records) == 4 and len(puts) > 4 and all(r["status"] == 503 for r in puts[4:]), _brief(puts)
        # Recovery may finish before or during restart. Only the state after the retry is required.
        before = node.query(archived).splitlines()
        node.restart_clickhouse()
        after = node.query(archived).splitlines()
        node.query(drop)
        retried = node.query(archived).splitlines()
        assert node.query(f"SELECT _part, id, payload FROM {name}") == f"{neighbor}\t10\tshared\n"
        assert not retried, (moved - {first}, before, after, retried)
        return

    assert len(records) == 6 and puts[-2:] == records[-2:], _brief(puts)
    rejected = puts[4:-2]
    retried = records[4]
    assert rejected and retried["body"], _brief(puts)
    assert all(r["status"] == 503 and r["path"] == retried["path"] and r["body"] == retried["body"]
               for r in rejected), _brief(puts)
    removed = [first, _cleanup_drop(node, retried)]
    assert len(set(removed)) == 2 and set(removed) <= moved
    last, = moved - set(removed)
    if failure == "rollback":
        undo = _owner_transition(node, records[5])
        assert undo["old_ref"] == last
        assert undo["new_ref"] == last.replace("detached/deleting_", "detached/")
        expected = [undo["new_ref"].removeprefix("detached/")]
    else:
        assert _cleanup_drop(node, records[5]) == last
        expected = []
    assert node.query(archived).splitlines() == expected
    node.restart_clickhouse()
    assert node.query(archived).splitlines() == expected
    node.query(drop)
    assert node.query(archived) == ""
    assert node.query(f"SELECT _part, id, payload FROM {name}") == f"{neighbor}\t10\tshared\n"


def test_cancel_restore_after_first_part_publish(node_stop):
    """Cancel after the first temporary part was published, before the last task starts."""
    node = node_stop
    source, target = "partial_restore_source", "partial_restore_target"
    node.query(
        f"CREATE TABLE {source} (id UInt32, payload String) ENGINE = MergeTree PARTITION BY id "
        f"ORDER BY id SETTINGS storage_policy = '{STOP_POLICY}'"
    )
    node.query(f"INSERT INTO {source} SETTINGS async_insert = 0 VALUES (1, 'a'), (2, 'b'), (3, 'c')")
    sources = part_names(node, source, active_only=True)
    assert len(sources) == 3
    backup = f"S3('{STORE_URL}/test/backups/{_table_uuid(node, source)}', 'clickhouse', 'clickhouse')"
    node.query(f"BACKUP TABLE {source} TO {backup}")
    _arm_rules([])
    node.query(f"CREATE TABLE {target} AS {source}")
    query_id = _table_uuid(node, target)
    life = _life_of(_stats()["trace"], query_id)
    log_path = f"cas/ns/stream/{life}/_log/"
    restore = f"RESTORE TABLE {source} AS {target} FROM {backup}"

    # With one RESTORE worker the first two records add and promote the first
    # part. Hold the next precommit, which can still belong to the first
    # part if RESTORE updates its metadata before starting the next task.
    path = [STOP_PREFIX, log_path]
    _arm_rules([_rule("PUT", path, "forward", count=2), _rule("PUT", path, "hold")])
    start = len(_stats()["trace"])
    request = node.get_query_request(f"{restore} SETTINGS id = '{query_id}'", query_id=query_id, timeout=120)
    try:
        _wait_until(lambda: control_call(cluster.proxy_url, "/parked")["parked"], timeout=60)
        parked = _stats()["trace"][start:]
        puts = [r for r in parked if r["method"] == "PUT" and log_path in r["path"]]
        assert [(r["rule"], r["status"]) for r in puts] == [
            ("forward", 200), ("forward", 200), ("hold", None)
        ], _brief(puts)
        _stop_and_release(node, query_id, log_path)
    finally:
        for pending in control_call(cluster.proxy_url, "/parked")["parked"]:
            control_call(cluster.proxy_url, "/release", {"id": pending["id"]})
        error = request.get_error()

    assert "QUERY_WAS_CANCELLED" in error, error
    assert node.query(f"SELECT status FROM system.backups WHERE id = '{query_id}'") == "RESTORE_CANCELLED\n"
    # Decode the successful PUTs from the pre-kill snapshot directly from
    # RustFS. The parked request cannot have contributed to this snapshot.
    (first, identity, _), = _committed_installs(node, parked, life)
    assert any(first.startswith(f"tmp_restore_{part}-") for part in sources), first
    cancelled_trace = _stats()["trace"][start:]
    records = _landed_log_records(cancelled_trace, life)
    assert records[2]["path"] == puts[2]["path"] and records[2]["rule"] == "hold", _brief(records)
    second = _owner_transition(node, records[2])
    assert second["new_kind"] == "precommit" and "old_kind" not in second, second
    assert any(second["new_ref"].startswith(f"tmp_restore_{part}-") for part in sources), second

    # TemporaryFileOnDisk can itself see QUERY_WAS_CANCELLED while probing
    # the directory. The held precommit can still replace the first
    # manifest when writing invalidated_system_columns.txt. Only that
    # temporary name may remain, with no outstanding precommit.
    cancelled_installs = _committed_installs(node, cancelled_trace, life)
    assert all(ref == first for ref, _, _ in cancelled_installs), cancelled_installs
    versions = [mid for _, mid, _ in cancelled_installs]
    assert versions[0] == identity and len(versions) <= 2, versions
    prior = {first, second["new_ref"]}
    live = _remaining_bindings(node, records, prior)
    assert live <= {("committed", first, *versions[-1])}, live
    assert part_names(node, target) == []
    assert node.query(f"SELECT count() FROM {target}") == "0\n"

    retry = len(_stats()["trace"])
    node.query(restore)
    restored = part_names(node, target, active_only=True)
    assert len(restored) == 3
    retry_trace = _stats()["trace"][retry:]
    installs = _committed_installs(node, retry_trace, life)
    temporary = {ref: mid for ref, mid, _ in installs if ref.startswith("tmp_restore_")}
    final = [(ref, mid) for ref, mid, _ in installs if not ref.startswith("tmp_restore_")]
    assert len(temporary) == 3 and sorted(ref for ref, _ in final) == restored, installs
    assert sorted(temporary.values()) == sorted(mid for _, mid in final)
    assert set(versions).isdisjoint(temporary.values()) and prior.isdisjoint(temporary)
    allowed = prior | set(temporary) | set(restored)
    committed = {("committed", ref, *mid) for ref, mid in final}
    after_retry = _remaining_bindings(node, records + _landed_log_records(retry_trace, life), allowed)
    assert committed <= after_retry <= committed | live, after_retry

    def check_result():
        assert part_names(node, target, active_only=True) == restored
        assert node.query(f"SELECT id, payload FROM {target} ORDER BY id") == "1\ta\n2\tb\n3\tc\n"
        assert node.query(f"CHECK TABLE {target} SETTINGS check_query_single_value_result = 1") == "1\n"

    check_result()
    # A restart must clean up even the earlier attempt's distinct UUID.
    node.restart_clickhouse()
    check_result()
    recovered = _landed_log_records(_stats()["trace"][start:], life)
    assert _remaining_bindings(node, recovered, allowed) == committed


def test_cold_attach_after_manifest_loss(node_stop):
    """Reject a partial ATTACH until the missing or mismatched manifest is repaired."""
    node = node_stop
    name = "cold_manifest_loss"
    _arm_rules([])
    node.query(
        f"CREATE TABLE {name} (id UInt32, payload String) ENGINE = MergeTree PARTITION BY id "
        f"ORDER BY id SETTINGS storage_policy = '{STOP_POLICY}', max_suspicious_broken_parts = 0"
    )
    uuid = _table_uuid(node, name)
    assert uuid
    node.query(f"INSERT INTO {name} SETTINGS async_insert = 0 VALUES (1, 'a'), (2, 'b')")
    parts = part_names(node, name, active_only=True)
    assert len(parts) == 2

    trace = _stats()["trace"]
    life = _life_of(trace, uuid)
    namespace = _namespace_of(trace, life)
    keys = {}
    for record in trace:
        if record["method"] != "PUT" or record["status"] != 200 or "/cas/manifests/" not in record["path"]:
            continue
        header = json.loads(_stored_lines(node, record["path"])[1])
        if header["namespace"] == namespace:
            path = urllib.parse.unquote(urllib.parse.urlsplit(record["path"]).path)
            assert path.startswith(STOP_PREFIX + "cas/manifests/") and uuid in path
            keys[(header["epoch"], header["build"], header["ord"])] = path.removeprefix("/test/")
    committed = {ref: mid for ref, mid, _ in _committed_installs(node, trace, life) if ref in parts}
    first, second = (committed[part] for part in parts)
    key, other_key = keys[first], keys[second]
    assert key != other_key
    manifest = ":".join(map(str, first))

    client, bucket = cluster.rustfs_client, cluster.rustfs_bucket

    def read_bytes(object_key):
        response = client.get_object(bucket, object_key)
        try:
            return response.read()
        finally:
            response.close()
            response.release_conn()

    def write_bytes(data):
        client.put_object(bucket, key, io.BytesIO(data), len(data))

    def assert_refused(reason, detail):
        error = node.query_and_get_error(f"ATTACH TABLE {name}", timeout=90)
        # Loading a broken part can report the failing probe itself or the table-wide limit.
        assert detail in error or "TOO_MANY_UNEXPECTED_DATA_PARTS" in error, error
        assert node.query(f"EXISTS TABLE {name}") == "0\n"
        node.query("SYSTEM FLUSH LOGS cas_log")
        assert int(node.query(
            "SELECT count() FROM system.cas_log WHERE disk_name = 'disk_cas_stop' "
            f"AND position(namespace, '{uuid}') > 0 AND manifest_id = '{manifest}' "
            f"AND event_type = 'ManifestRead' AND status = 'Failed' AND reason = '{reason}'"
        )) > 0

    original, other = read_bytes(key), read_bytes(other_key)
    node.query(f"DETACH TABLE {name} PERMANENTLY")
    node.restart_clickhouse()  # Evict the decoded manifests and part directory views.
    start = len(_stats()["trace"])
    # Simulate external loss in the disposable RustFS fixture only. Replacing
    # a manifest in place is not a normal CAS operation. GC is off on this disk.
    try:
        client.remove_object(bucket, key)
        assert_refused("ObjectAbsent", "INV-NO-DANGLE")
        write_bytes(other)
        assert_refused("ManifestIdMismatch", "refMatchesBody")
    finally:
        write_bytes(original)

    node.query(f"ATTACH TABLE {name}")
    assert part_names(node, name, active_only=True) == parts
    assert node.query(f"SELECT id, payload FROM {name} ORDER BY id") == "1\ta\n2\tb\n"
    assert _broken_on_start(node, name) == "0"
    assert node.query(f"CHECK TABLE {name} SETTINGS check_query_single_value_result = 1") == "1\n"
    # A new writer epoch can seal the previous one. Recovery must leave
    # the part bindings unchanged, even while a manifest cannot be read.
    records = _landed_log_records(_stats()["trace"][start:], life)
    assert not [op for record in records for op in _log_ops(node, record) if op["op"] == "owner_transition"]


def _cleanup_payloads(node, trace, life, parts, prefix=STOP_PREFIX):
    """Identify the blob backing payload.bin for each requested committed ref."""
    namespace = _namespace_of(trace, life, prefix)
    manifests = _written_manifests(node, trace)
    payloads = {}
    for ref, identity, _ in _committed_installs(node, trace, life):
        if ref in parts:
            lines = manifests[(namespace,) + identity]
            entry, = (json.loads(line) for line in lines if line.startswith('{"path":"payload.bin",'))
            assert entry["place"] == "blob", entry
            payloads[ref] = (entry["algo"], entry["digest"])
    return payloads


def _cleanup_drop(node, record):
    op, = _log_ops(node, record)
    assert op["op"] == "owner_transition" and op["old_kind"] == "committed" and "new_ref" not in op, op
    return op["old_ref"]


def _gc_round(node):
    row = json.loads(node.http_query(f"SYSTEM CAS GC RUN {GC_DISK}",
                                     params={"default_format": "JSONEachRow"}, method="POST"))
    assert row["status"] in ("Ok", "TooFewChanges"), row
    return row


@pytest.mark.parametrize("recovery", ["restart", "gc"])
def test_partial_source_cleanup_preserves_shared_blob(node_stop, node_gc, recovery):
    """Cleanup of the second source fails after the first source is gone. Both sources and the
    active part share a column blob. Retrying the removal must leave the merged rows readable."""
    if recovery == "gc":
        node, policy, prefix = node_gc, "cas_gc", f"/test/{GC_POOL}/"
    else:
        node, policy, prefix = node_stop, STOP_POLICY, STOP_PREFIX
    name = "partial_cleanup"
    _arm_rules([], prefix)
    # One part per iteration keeps the two drops in separate ref-log records.
    node.query(_create_sql(name, policy) + ", merge_selector_algorithm = 'Manual', "
               "min_bytes_for_full_part_storage = 0, min_bytes_for_wide_part = 0, "
               "old_parts_lifetime = 0, simultaneous_parts_removal_limit = 1, cleanup_delay_period = 1, "
               "max_cleanup_delay_period = 1, cleanup_delay_period_random_add = 0")
    node.query(f"SYSTEM STOP CLEANUP {name}")
    for _ in range(2):
        node.query(f"INSERT INTO {name} VALUES (1, 'one'), (2, 'two')",
                   settings={"async_insert": 0, "insert_deduplicate": 0})
    sources = set(part_names(node, name, active_only=True))
    assert len(sources) == 2, sources
    node.query(f"OPTIMIZE TABLE {name} FINAL DEDUPLICATE SETTINGS optimize_throw_if_noop = 1")
    result, = part_names(node, name, active_only=True)
    assert result not in sources
    states = f"SELECT name, _state FROM system.parts WHERE database = 'default' AND table = '{name}'"
    assert set(node.query(states).splitlines()) == {f"{s}\tOutdated" for s in sources} | {f"{result}\tActive"}
    trace = _stats()["trace"]
    life = _life_of(trace, _table_uuid(node, name), prefix)
    payloads = _cleanup_payloads(node, trace, life, sources | {result}, prefix)
    assert set(payloads) == sources | {result} and len(set(payloads.values())) == 1, payloads

    def check_result():
        assert part_names(node, name, active_only=True) == [result]
        assert node.query(f"SELECT id, payload FROM {name} ORDER BY id") == "1\tone\n2\ttwo\n"

    check_result()
    if recovery == "gc":
        # Account for all three owners before either source disappears.
        _wait_until(lambda: _gc_round(node)["status"] == "Ok", timeout=60)
        algo, digest = payloads[result]
        key = f"{prefix}blobs/{algo}/{digest[:2]}/{digest}"
        status, original = store_request("GET", key)
        assert status == 200 and original, (key, status)

    path = [prefix, f"cas/ns/stream/{life}/_log/"]
    seen = len(_stats()["trace"])
    _arm_rules([_rule("PUT", path, "forward"), _rule("PUT", path, "hold"), _rule("PUT", path, "503", count=1000)], prefix)
    node.query(f"SYSTEM START CLEANUP {name}")
    parked, = _wait_until(lambda: control_call(cluster.proxy_url, "/parked")["parked"], timeout=60)
    # Stop the next cleanup iteration while the current one can still exhaust its retry window.
    try:
        node.query(f"SYSTEM STOP CLEANUP {name}", timeout=STOP_ATTEMPT_TIMEOUT_S - 1)
    finally:
        control_call(cluster.proxy_url, "/release", {"id": parked["id"], "respond": "503"})
    remaining, = _wait_until(lambda: node.query(
        f"SELECT name FROM system.parts WHERE database = 'default' AND table = '{name}' "
        "AND _state = 'Outdated' AND removal_state LIKE '%rolled back%'").split(), timeout=60)
    trace = _stats()["trace"][seen:]
    first, = _landed_log_records(trace, life)
    removed = _cleanup_drop(node, first)
    assert removed != remaining and {removed, remaining} == sources
    assert set(part_names(node, name)) == {result, remaining}
    rejected = [r for r in trace if r["path"] == parked["path"] and r["method"] == "PUT"]
    assert rejected and all(r["status"] == 503 for r in rejected), _brief(trace)
    check_result()

    _arm_rules([], prefix)
    node.query(f"SYSTEM START CLEANUP {name}")
    # Request _state explicitly: the default system.parts view can hide a source still in Deleting.
    _wait_until(lambda: node.query(states) == f"{result}\tActive\n", timeout=60)
    _, second = _landed_log_records(_stats()["trace"][seen:], life)
    assert second["path"] == parked["path"] and _cleanup_drop(node, second) == remaining
    assert second["body"] and all(r["body"] == second["body"] for r in rejected)
    check_result()
    if recovery == "gc":
        # A deferred round measures no backlog. Wait for a fold and for the obsolete manifests to disappear.
        def drained():
            row = _gc_round(node)
            if row["status"] != "Ok" or int(row["blobs_pending_delete"]):
                return False
            summary = fsck(node, GC_DISK)
            assert summary["status"] == "Ok" and missing_objects(summary) == 0, summary
            return summary["manifests_unreferenced"] == "0" and summary["intents_listed"] == "0"

        _wait_until(drained, timeout=120, describe=lambda: fsck(node, GC_DISK))
        assert store_request("GET", key) == (200, original)
    else:
        node.restart_clickhouse()
    check_result()
    assert node.query(states) == f"{result}\tActive\n"


@pytest.mark.parametrize("detached", [False, True], ids=["active", "detached"])
def test_drop_one_part_by_name_preserves_neighbor(node_stop, detached):
    node = node_stop
    name = "drop_one_by_name"
    _arm_rules([])
    node.query(_create_sql(name) + ", merge_selector_algorithm = 'Manual', "
               "min_bytes_for_full_part_storage = 0, min_bytes_for_wide_part = 0, "
               "old_parts_lifetime = 0, remove_empty_parts = 1, cleanup_delay_period = 1, "
               "max_cleanup_delay_period = 1, cleanup_delay_period_random_add = 0")
    for i in (1, 2):
        node.query(f"INSERT INTO {name} VALUES ({i}, 'shared')", settings={"async_insert": 0})
    victim, neighbor = node.query(f"SELECT _part FROM {name} ORDER BY id").splitlines()
    assert victim != neighbor
    table = f"database = 'default' AND table = '{name}'"
    archives = f"SELECT name FROM system.detached_parts WHERE {table} ORDER BY name"
    states = f"SELECT name, _state FROM system.parts WHERE {table}"
    rows = f"SELECT id, payload FROM {name} ORDER BY id"
    if detached:
        for part in (victim, neighbor):
            node.query(f"ALTER TABLE {name} DETACH PART '{part}'")
        assert node.query(archives).splitlines() == sorted([victim, neighbor])

    # Compare the manifests that own the files at the time of DROP, including
    # the detached copies. Different IDs distinguish the rows sharing payload.bin.
    trace = _stats()["trace"]
    life = _life_of(trace, _table_uuid(node, name))
    refs = {f"detached/{part}" if detached else part for part in (victim, neighbor)}
    payloads = _cleanup_payloads(node, trace, life, refs)
    assert set(payloads) == refs and len(set(payloads.values())) == 1, payloads
    if detached:
        node.query(f"ALTER TABLE {name} DROP DETACHED PART '{victim}' SETTINGS allow_drop_detached = 1")
    else:
        node.query(f"ALTER TABLE {name} DROP PART '{victim}'")

    # DROP and DETACH can create empty covering parts. Wait for the originals
    # and their covers to disappear so neither can mask a stale ref on restart.
    expected = "" if detached else f"{neighbor}\tActive\n"
    _wait_until(lambda: node.query(states) == expected, timeout=60, describe=lambda: node.query(states))

    def check_neighbor():
        assert node.query(states) == expected
        assert node.query(archives).splitlines() == ([neighbor] if detached else [])
        assert node.query(rows) == ("" if detached else "2\tshared\n")

    check_neighbor()
    node.restart_clickhouse()
    check_neighbor()
    if detached:
        node.query(f"ALTER TABLE {name} ATTACH PART '{neighbor}'")
        assert node.query(archives) == ""
        assert node.query(rows) == "2\tshared\n"


def _lives_with_a_committed_part(node, seen):
    """The namespace lives for which the proxy trace after `seen` has both a part manifest and the ref-log record
    that commits it."""
    trace = _stats()["trace"]
    window = trace[seen:]
    manifests = _written_manifests(node, window)
    lives = {m.group(1) for r in window for m in [LIFE_LOG.search(r["path"])] if m}
    return [life for life in lives
            if any((_namespace_of(trace, life),) + identity in manifests
                   for _, identity, _ in _committed_installs(node, window, life))]


def _killed_after_first_committed_part(node, query_id, sql, settings):
    """Runs `sql`, which creates a table and writes one part per second into it, and kills it once a part is
    committed, so the query owns committed CAS work when it stops. Merges are stopped meanwhile. Returns the request
    after the query ended, the life of that part's namespace, which the caller attributes, and the length of the
    proxy trace when the kill was sent."""
    node.query("SYSTEM STOP MERGES")
    try:
        _arm_rules([])
        seen = len(_stats()["trace"])
        request = node.get_query_request(sql, query_id=query_id, settings=settings, timeout=120)
        lives = _wait_until(lambda: _lives_with_a_committed_part(node, seen), timeout=60)
        killed_at = len(_stats()["trace"])
        node.query("KILL QUERY WHERE query_id = '{}' SYNC".format(query_id))
        _wait_until(lambda: request.process.poll() is not None, timeout=60)
    finally:
        node.query("SYSTEM START MERGES")
    return request, lives[0], killed_at


ONE_PART_PER_SECOND = {"max_block_size": 1, "max_insert_block_size": 1, "min_insert_block_size_rows": 0,
                       "min_insert_block_size_bytes": 0, "async_insert": 0}


ROLLED_BACK_CSN = 2**64 - 1


@pytest.mark.parametrize("lost_reply", ["keeper", "ref_log"])
def test_explicit_commit_recovers_creation_csn(node_stop, lost_reply):
    """Losing the Keeper decision and losing the CAS metadata acknowledgement are different failures."""
    node = node_stop
    name = f"explicit_commit_{lost_reply}"
    life = _create_with_life(node, name)
    namespace = _namespace_of(_stats()["trace"], life)
    session = {"session_id": name}
    node.http_query(None, data="BEGIN TRANSACTION", params=session)
    node.http_query(None, data=f"INSERT INTO {name} SETTINGS async_insert = 0 VALUES (1, 'first')", params=session)
    version = f"SELECT name, creation_csn FROM system.parts WHERE database = 'default' AND table = '{name}' AND active"
    part, unknown = node.query(version).strip().split("\t")
    assert unknown == "0"
    rows = f"SELECT id, payload FROM {name}"
    # Ordinary reads can see an active part before COMMIT. Read through a separate transaction snapshot.
    snapshot = {"implicit_transaction": 1}
    assert not node.query(rows, settings=snapshot)

    path = [STOP_PREFIX, f"cas/ns/stream/{life}/_log/"]
    if lost_reply == "keeper":
        # The CSN znode already exists. Ask the client to report the uncertainty instead of waiting for recovery.
        seen = len(_stats()["trace"])
        fault = "transaction_force_unknown_state_after_commit"
        node.query(f"SYSTEM ENABLE FAILPOINT {fault}")
        try:
            error = node.http_query_and_get_error(
                None, data="COMMIT", params={**session, "wait_changes_become_visible_after_commit_mode": "async"})
            assert "UNKNOWN_STATUS_OF_TRANSACTION" in error and "forced unknown state after commit" in error, error
        finally:
            node.query(f"SYSTEM DISABLE FAILPOINT {fault}")
    else:
        # Forward the scratch and merged precommits, then lose the reply to the repoint. Check its contents below.
        _arm(reset=True, modes=["drop_after_forward"], methods=["PUT"], path_substring=path,
             trace_path_substring=STOP_PREFIX, remaining_faults=1, rules=[_rule("PUT", path, "forward", count=2)])
        seen = 0
        node.http_query(None, data="COMMIT", params=session)

    _wait_until(lambda: node.query(rows, settings=snapshot) == "1\tfirst\n", timeout=60)
    committed = _wait_until(lambda: node.query(version + " AND creation_csn != 0").strip(), timeout=60,
                            describe=lambda: node.query(version))
    stored_part, csn = committed.split("\t")
    assert stored_part == part and 32 < int(csn) < ROLLED_BACK_CSN  # Above Tx::MaxReservedCSN.
    stats = _stats()
    trace = stats["trace"][seen:]
    if lost_reply == "keeper":
        record, = [r for ref, _, r in _committed_installs(node, trace, life) if ref == part]
    else:
        record, = stats["drop_after_forward"]
        assert record["method"] == "PUT" and record["upstream_status"] == 200, record
    ops = _log_ops(node, record)
    assert any(op.get("old_kind") == "committed" and op["old_ref"] == part for op in ops), ops
    install, = [op for op in ops if op.get("new_kind") == "committed" and op["new_ref"] == part]
    identity = (namespace, install["new_epoch"], install["new_build"], install["new_ord"])
    assert f"creation_csn: {csn}" in _written_manifests(node, trace)[identity]
    # After SIGKILL this node has to reclaim the mount leases of both CAS disks.
    node.restart_clickhouse(stop_start_wait_sec=180, kill=True)
    assert node.query(version) == f"{part}\t{csn}\n"
    assert node.query(rows, settings=snapshot) == "1\tfirst\n"


def _rolled_back_installs(node, trace, life, part):
    """The landed ref-log records of `life` in `trace` that commit `part` to a manifest, also written in `trace`,
    whose `txn_version.txt` carries the rolled-back creation CSN."""
    namespace = _namespace_of(_stats()["trace"], life)
    manifests = _written_manifests(node, trace)
    return [record for ref, identity, record in _committed_installs(node, trace, life)
            if ref == part and "creation_csn: {}".format(ROLLED_BACK_CSN) in manifests.get((namespace,) + identity, [])]


def test_killed_implicit_transaction_insert_rolls_back(node_stop):
    """An `INSERT` in an implicit transaction killed after the transaction registered a part it created: the
    transaction rolls back and persists that part's rolled-back version. A ref-log record that lands after the kill
    and before the query ends commits the registered part to a manifest whose `txn_version.txt` carries the
    rolled-back creation CSN. Only the row inserted before remains, the server keeps running, and the next
    transactional insert succeeds."""
    name = "txn_kill"
    life = _create_with_life(node_stop, name)
    try:
        node_stop.query("SYSTEM STOP MERGES")
        node_stop.query("INSERT INTO {} VALUES (1000, 'first')".format(name))
        fatal_before = int(node_stop.count_in_log("<Fatal>").strip())
        query_id = "txn_kill_insert"
        request = node_stop.get_query_request(
            "INSERT INTO {} SELECT number, 'x' FROM numbers(30) WHERE sleepEachRow(1) = 0".format(name),
            query_id=query_id, settings=dict(ONE_PART_PER_SECOND, implicit_transaction=1), timeout=120)
        # A part of an uncommitted transaction is active with an unknown CSN once the transaction registered it.
        registered = _wait_until(lambda: node_stop.query(
            "SELECT name FROM system.parts WHERE table = '{}' AND active AND creation_csn = 0 LIMIT 1".format(name)).strip(),
            timeout=60)
        killed_at = len(_stats()["trace"])
        node_stop.query("KILL QUERY WHERE query_id = '{}' SYNC".format(query_id))
        _wait_until(lambda: request.process.poll() is not None, timeout=60)
        ended_at = len(_stats()["trace"])
        # A merge of transactional parts is not supported on a CAS disk.
        node_stop.query("SYSTEM STOP MERGES {}".format(name))
        error = request.get_error()
        assert re.search(r"Code: 394\b", error), error
        window = _stats()["trace"][killed_at:ended_at]
        assert _rolled_back_installs(node_stop, window, life, registered), (registered, window)
        # The cleanup may already have removed the rolled-back part.
        csn = node_stop.query(
            "SELECT creation_csn FROM system.parts WHERE table = '{}' AND name = '{}'".format(name, registered)).strip()
        assert csn in ("", str(ROLLED_BACK_CSN)), (registered, csn)
        assert node_stop.query("SELECT count() FROM {}".format(name)).strip() == "1"
        assert int(node_stop.count_in_log("<Fatal>").strip()) == fatal_before

        node_stop.query("INSERT INTO {} VALUES (100, 'next')".format(name),
                        settings={"implicit_transaction": 1, "async_insert": 0})
        assert node_stop.query("SELECT count() FROM {}".format(name)).strip() == "2"
    finally:
        # Its transactional parts must not meet a merge in a later test, and a server-wide `START MERGES` lifts
        # the table's own stop.
        try:
            node_stop.query("DROP TABLE IF EXISTS {} SYNC".format(name))
        finally:
            node_stop.query("SYSTEM START MERGES")


def _holder_errors(node):
    return int(node.count_in_log("<Error> TemporaryTableHolder").strip())


def _temporary_table_dropped(node, uuid):
    """The storage of the temporary table with `uuid` finished dropping its data."""
    return node.count_in_log("({}): dropAllData: done.".format(uuid)).strip() == "1"


def test_killed_temporary_table_query_is_dropped_at_disconnect(node_stop):
    """A `CREATE TEMPORARY TABLE ... AS SELECT` on a CAS disk killed after it committed a part fails with 394 and
    leaves the table in its session. The table is dropped when the client disconnects: its namespace moves to
    `Removing` in the catalog, its ref log ends with the terminal record, its storage finishes dropping, and the
    server keeps running."""
    fatal_before = int(node_stop.count_in_log("<Fatal>").strip())
    holder_errors_before = _holder_errors(node_stop)
    request, life, killed_at = _killed_after_first_committed_part(
        node_stop, "temporary_kill",
        "CREATE TEMPORARY TABLE temporary_kill (id UInt64, payload String) ENGINE = MergeTree ORDER BY id "
        "SETTINGS storage_policy = '{}' AS SELECT number, 'x' FROM numbers(30) WHERE sleepEachRow(1) = 0".format(STOP_POLICY),
        ONE_PART_PER_SECOND)
    error = request.get_error()
    assert re.search(r"Code: 394\b", error), error
    namespace = _namespace_of(_stats()["trace"], life)
    temporary = re.search(r"/_temporary_and_external_tables/_tmp_([0-9a-f%D]+)@cas@$", namespace)
    assert temporary, namespace
    uuid = temporary.group(1).replace("%2D", "-")
    _wait_until(lambda: _removal_records(node_stop, _stats()["trace"][killed_at:], life), timeout=60)
    _wait_until(lambda: _temporary_table_dropped(node_stop, uuid), timeout=60)
    # A failed drop is logged by the holder and leaves the table attached.
    assert _holder_errors(node_stop) == holder_errors_before
    assert int(node_stop.count_in_log("<Fatal>").strip()) == fatal_before
    assert node_stop.query("SELECT 1").strip() == "1"


def test_killed_replace_of_a_temporary_table_drops_the_replaced_table(node_stop):
    """`REPLACE TEMPORARY TABLE` on a CAS disk killed while it fills the new table, after it committed a part. The
    query ends with 394 and the session keeps the new table. The replaced table is dropped: its namespace moves to
    `Removing` in the catalog, its ref log ends with the terminal record, its storage finishes dropping, and the
    server keeps running. GC erases the catalog row later; it is off on this disk."""
    session = {"session_id": "replace_temporary_kill"}
    table = "(id UInt64, payload String) ENGINE = MergeTree ORDER BY id SETTINGS storage_policy = '{}'".format(STOP_POLICY)

    def session_query(sql, **params):
        return node_stop.http_query(sql, params=dict(session, **params), method="POST")

    def table_uuid():
        return session_query("SELECT uuid FROM system.tables WHERE is_temporary AND name = 'replace_kill'").strip()

    try:
        _arm_rules([])
        session_query("CREATE TEMPORARY TABLE replace_kill {}".format(table))
        node_stop.query("SYSTEM STOP MERGES")
        session_query("INSERT INTO replace_kill VALUES (1, 'x')")
        replaced_uuid = table_uuid()
        replaced_life = _life_of(_stats()["trace"], replaced_uuid)
        fatal_before = int(node_stop.count_in_log("<Fatal>").strip())
        holder_errors_before = _holder_errors(node_stop)

        query_id = "replace_temporary_kill"
        seen = len(_stats()["trace"])
        outcome = {}

        def replace():
            outcome["answer"], outcome["error"] = node_stop.http_query_and_get_answer_with_error(
                "REPLACE TEMPORARY TABLE replace_kill {} AS SELECT number, 'y' FROM numbers(30) WHERE sleepEachRow(1) = 0"
                .format(table), params=dict(session, query_id=query_id, wait_end_of_query=1, **ONE_PART_PER_SECOND),
                method="POST", timeout=120)

        thread = threading.Thread(target=replace)
        thread.start()
        try:
            # The fill starts after the session swapped in the new table, so a part of another life is the fill's.
            _wait_until(
                lambda: [life for life in _lives_with_a_committed_part(node_stop, seen) if life != replaced_life],
                timeout=60)
            killed_at = len(_stats()["trace"])
            node_stop.query("KILL QUERY WHERE query_id = '{}' SYNC".format(query_id))
        finally:
            thread.join(timeout=120)
        assert not thread.is_alive(), "the killed REPLACE did not return"
        assert re.search(r"Code: 394\b", outcome["error"] or ""), outcome

        _wait_until(lambda: _removal_records(node_stop, _stats()["trace"][killed_at:], replaced_life), timeout=60)
        _wait_until(lambda: _temporary_table_dropped(node_stop, replaced_uuid), timeout=60)
        assert _holder_errors(node_stop) == holder_errors_before
        new_uuid = table_uuid()
        assert new_uuid and new_uuid != replaced_uuid, (replaced_uuid, new_uuid)
        assert int(node_stop.count_in_log("<Fatal>").strip()) == fatal_before
        assert node_stop.query("SELECT 1").strip() == "1"
    finally:
        node_stop.query("SYSTEM START MERGES")
        # Dropped now rather than when the session expires or the server stops, during a later test.
        session_query("DROP TEMPORARY TABLE IF EXISTS replace_kill")


def test_manual_gc_kill_preserves_owner_code(node_gc):
    """A killed `SYSTEM CAS GC RUN` whose drain's first catalog `GET` is parked returns 394 and sends no
    request of that round after the release. Mount renewals and `gc/hb` pulses continue and are not counted."""
    node_gc.query("CREATE TABLE gc_kill (id UInt64) ENGINE = MergeTree ORDER BY id SETTINGS storage_policy = 'cas_gc'")
    node_gc.query("INSERT INTO gc_kill VALUES (1)")
    # The first round adopts a generation; only then does a round's drain read the catalog.
    _gc_round(node_gc)
    catalog = GC_POOL + "/cas/ref_catalog"
    control_call(cluster.proxy_url, "/config",
             {"rules": [_rule("GET", catalog, "hold")], "trace": True, "trace_path_substring": GC_POOL})
    query_id = "manual_gc_kill"
    request = node_gc.get_query_request("SYSTEM CAS GC RUN {}".format(GC_DISK), query_id=query_id, timeout=120)
    released_ms = _stop_and_release(node_gc, query_id, catalog)
    _wait_until(lambda: request.process.poll() is not None, timeout=60)
    error = request.get_error()
    assert re.search(r"Code: 394\b", error), error
    late = [r for r in _stats()["trace"] if r["t_mono_ms"] > released_ms
            and not r["path"].endswith("/mount") and "/gc/hb" not in r["path"]]
    assert not late, late
    assert _remaining_counts() == [0]


def test_shutdown_hands_atomic_drop_to_restart(node_stop):
    """Server shutdown stops the background removal of a dropped table after its `Live -> Removing` write and
    before the terminal ref-log record, so the dropped metadata survives the exit and the removal finishes
    after restart. One SIGTERM to the exact server PID: a second one, or SIGKILL, would end the process
    without the orderly shutdown under test."""
    name = "shutdown_drop"
    life = _create_with_life(node_stop, name)
    node_stop.query("INSERT INTO {} VALUES (1, 'x')".format(name))
    life_log = "cas/ns/stream/{}/_log/".format(life)
    uuid = _table_uuid(node_stop, name)
    # The database disk may be remote, so the dropped metadata is followed through the log, not the local filesystem.
    metadata_removed = "Removing metadata .*{}.sql of dropped table".format(uuid)
    removed_before = int(node_stop.count_in_log(metadata_removed).strip())
    stopped_before = int(node_stop.count_in_log("removal stopped by server shutdown").strip())
    shutting_down_before = int(node_stop.count_in_log("Waiting for current connections to close").strip())
    fatal_before = int(node_stop.count_in_log("<Fatal>").strip())
    # Taken before the hold, so only the kill and the log poll run before the parked `PUT`'s attempt timeout.
    pid = server_pid(node_stop)

    control_call(cluster.proxy_url, "/config", {"reset": True})
    # Only this table's `Live -> Removing` write names its life as `Removing`.
    _arm_rules([_rule("PUT", STOP_CATALOG, "hold", body_substring=_removing_body(life))])
    node_stop.query("DROP TABLE {}".format(name))
    parked = _wait_until(lambda: control_call(cluster.proxy_url, "/parked")["parked"], timeout=60)
    assert len(parked) == 1, parked
    node_stop.exec_in_container(["bash", "-c", "kill -15 {}".format(pid)], user="root")
    # Logged right after `IsServerShuttingDown` is set, so the removal resumes under shutdown.
    _wait_until(lambda: int(node_stop.count_in_log("Waiting for current connections to close").strip())
                > shutting_down_before, timeout=30)
    control_call(cluster.proxy_url, "/release", {"id": parked[0]["id"], "respond": "forward"})
    released_ms = [r for r in _stats()["trace"] if r["t_release_mono_ms"] is not None][0]["t_release_mono_ms"]
    _wait_until(lambda: not _server_alive(node_stop, pid), timeout=60)

    trace = _stats()["trace"]
    held = next(r for r in trace if r["rule"] == "hold")
    assert held["path"].startswith(STOP_CATALOG) and held["status"] == 200, trace
    assert _removing_body(life) in held["body"], held
    assert [r for r in trace if r["method"] == "PUT" and life_log in r["path"] and r["status"] == 200
            and r["t_mono_ms"] < held["t_mono_ms"]], trace
    assert not [r for r in trace if r["method"] == "PUT" and life_log in r["path"] and r["t_mono_ms"] > released_ms], trace
    assert int(node_stop.count_in_log(metadata_removed).strip()) == removed_before
    assert int(node_stop.count_in_log("removal stopped by server shutdown").strip()) > stopped_before
    # A crash during shutdown also ends the process; an orderly exit logs nothing fatal.
    assert int(node_stop.count_in_log("<Fatal>").strip()) == fatal_before

    restarted_ms = _stats()["trace"][-1]["t_mono_ms"]
    node_stop.start_clickhouse()
    # Only metadata that survived the exit can be found and removed by the restarted server.
    _wait_until(lambda: int(node_stop.count_in_log(metadata_removed).strip()) > removed_before, timeout=60)
    assert node_stop.query("SELECT count() FROM system.dropped_tables WHERE uuid = '{}'".format(uuid)).strip() == "0"

    def appended_through_terminal():
        appended = [r for r in _stats()["trace"]
                    if r["t_mono_ms"] > restarted_ms and r["method"] == "PUT" and life_log in r["path"]]
        terminal = [r for r in appended if r["status"] == 200 and _log_ops(node_stop, r)[-1]["op"] == "remove_namespace"]
        return appended if terminal else None

    # The retried removal may seal the previous writer epoch first.
    appended = _wait_until(appended_through_terminal, timeout=60)
    assert all(r["status"] == 200 for r in appended), _brief(appended)


# A fresh incompressible body per insert, so the store holds no copy to reuse. At `PACED_LIMIT` it needs 120 s.
BODY_BYTES = 60_000_000
PACED_LIMIT = 500_000
PACED_INSERT = "INSERT INTO {} SELECT 1, randomString(60000000)"
# Above the one-second burst of the throttler and far below half of the body.
PROGRESS_BYTES = 4_000_000
STOP_BOUND_S = 20
# A stop that is not honoured waits for the rest of the body, about 100 s at `PACED_LIMIT`.
UNSTOPPED_WAIT_S = 300
GUARD_POLICY = "cas_guard"
GUARD_DISK = "disk_cas_guard"
# `configs/guard.xml`.
SERVER_LIMIT = 1_000_000
GUARD_LEASE_TTL_S = 10
GUARD_RENEW_PERIOD_S = 2


def _paced(settings=None):
    return dict({"max_remote_write_network_bandwidth": PACED_LIMIT, "async_insert": 0}, **(settings or {}))


def _query_throttled_bytes(node, query_id):
    """The bytes that the query's own write limit let through so far. None while the query has no row in
    `system.processes`: before the server registered it and after it ended."""
    value = node.http_query("SELECT ProfileEvents['QueryRemoteWriteThrottlerBytes'] FROM system.processes "
                            "WHERE query_id = '{}'".format(query_id)).strip()
    return int(value) if value else None


def _wait_body_going_out(node, request, query_id, baseline, timeout=180):
    """Waits until the query's limit let `PROGRESS_BYTES` through beyond `baseline`, with most of the body left to
    send. Returns the byte count then."""
    end = time.monotonic() + timeout
    last = None
    while True:
        # No row before the server registers the query, and none after it ended.
        sent = _query_throttled_bytes(node, query_id)
        if sent is not None:
            last = sent
            if sent >= baseline + PROGRESS_BYTES:
                break
        assert request.process.poll() is None, \
            "the query ended before its body went out paced: {} bytes over the limit when last seen".format(last)
        assert time.monotonic() < end, "{} bytes over the limit after {} s".format(last, timeout)
        time.sleep(0.2)
    assert sent - baseline <= BODY_BYTES // 2, (baseline, sent)
    return sent


def _kill_and_time(node, request, query_id):
    """Kills the query and returns the seconds from before the kill to the query's end."""
    started = time.monotonic()
    node.http_query("KILL QUERY WHERE query_id = '{}' SYNC".format(query_id), timeout=UNSTOPPED_WAIT_S)
    _wait_until(lambda: request.process.poll() is not None, timeout=UNSTOPPED_WAIT_S)
    return time.monotonic() - started


@pytest.mark.parametrize("stop", ["kill", "timeout"])
@pytest.mark.parametrize("staging", ["local", "s3"])
def test_upload_is_stopped_in_flight(node_stop, staging, stop):
    """A query stopped while its part body goes out paced by its write limit ends within `STOP_BOUND_S`: from before
    `KILL QUERY`, or from the `max_execution_time` deadline. No part is committed, and the same insert without a limit
    then succeeds. With S3 staging the body goes out while the part file is written."""
    name = "paced_{}_{}".format(staging, stop)
    node_stop.query("CREATE TABLE {} (id UInt64, payload String) ENGINE = MergeTree ORDER BY id "
                    "SETTINGS storage_policy = '{}'".format(name, STOP_POLICY if staging == "local" else "cas_stop_s3"))
    query_id = name + "_insert"
    # The gate passes about 8 s after the upload starts. At the deadline at most 30.5 MB went out, so the rest of
    # the body still needs about 59 s.
    timeout = {"max_execution_time": 60, "timeout_overflow_mode": "throw"} if stop == "timeout" else {}
    submitted = time.monotonic()
    request = node_stop.get_query_request(PACED_INSERT.format(name), query_id=query_id, settings=_paced(timeout),
                                          timeout=UNSTOPPED_WAIT_S + 60)
    sent = _wait_body_going_out(node_stop, request, query_id, baseline=0)
    gated = time.monotonic() - submitted
    if stop == "kill":
        elapsed = _kill_and_time(node_stop, request, query_id)
        code = 394
    else:
        deadline = submitted + timeout["max_execution_time"]
        assert time.monotonic() < deadline, "the gate passed {:.1f} s after submission, past the {} s deadline".format(
            gated, timeout["max_execution_time"])
        _wait_until(lambda: request.process.poll() is not None, timeout=UNSTOPPED_WAIT_S)
        elapsed = time.monotonic() - deadline
        code = 159
    logging.info("%s: %d bytes paced at the gate %.1f s after submission, ended %.1f s after the stop",
                 name, sent, gated, elapsed)
    assert elapsed <= STOP_BOUND_S, "ended {:.1f} s after the stop".format(elapsed)
    error = request.get_error()
    assert re.search(r"Code: {}\b".format(code), error), error
    assert node_stop.query("SELECT count() FROM {}".format(name)).strip() == "0"

    node_stop.query(PACED_INSERT.format(name), settings={"async_insert": 0}, timeout=120)
    assert node_stop.query("SELECT count() FROM {}".format(name)).strip() == "1"


def _server_throttled_bytes(node):
    return _events(node, "RemoteWriteThrottlerBytes")


def _guard_mount(node):
    rows = node.query("SELECT writer_epoch, lease_renewal_number FROM system.cas_pool_members WHERE disk_name = '{}' "
                      "AND server_root_id = 'itest-cas-guard'".format(GUARD_DISK)).strip().splitlines()
    assert len(rows) == 1, rows
    return tuple(int(v) for v in rows[0].split("\t"))


def test_limit_applies_and_the_mount_stays_live(node_guard):
    """Mount renewals pass no bytes through the server-wide limit. Concurrent inserts of distinct bodies under that
    limit take at least 90% of the time that their bytes, less one second of burst and one send quantum, need at the
    limit. While they upload for more than one lease period the mount renews in the same epoch."""
    bodies, body_bytes = 3, 8_000_000
    idle_baseline = _server_throttled_bytes(node_guard)
    idle_mount = _guard_mount(node_guard)
    # Three renewal periods with no upload: the renewals in them must leave the counter where it was.
    time.sleep(3 * GUARD_RENEW_PERIOD_S)
    renewed = _guard_mount(node_guard)
    assert renewed[0] == idle_mount[0] and renewed[1] > idle_mount[1], (idle_mount, renewed)
    # Holds while no other test leaves merging tables on `node_guard`.
    assert _server_throttled_bytes(node_guard) == idle_baseline, (idle_baseline, _server_throttled_bytes(node_guard))
    node_guard.query("CREATE TABLE server_limit (id UInt64, payload String) ENGINE = MergeTree ORDER BY id "
                     "SETTINGS storage_policy = '{}'".format(GUARD_POLICY))
    baseline = _server_throttled_bytes(node_guard)
    started = time.monotonic()
    requests = [node_guard.get_query_request(
        "INSERT INTO server_limit SELECT {}, randomString({})".format(i, body_bytes),
        settings={"async_insert": 0}, timeout=300) for i in range(bodies)]
    _wait_until(lambda: _server_throttled_bytes(node_guard) >= baseline + PROGRESS_BYTES // 2, timeout=120,
                describe=lambda: "{} bytes over the limit".format(_server_throttled_bytes(node_guard) - baseline))

    samples = [(time.monotonic(), _guard_mount(node_guard))]
    while samples[-1][0] - samples[0][0] <= GUARD_LEASE_TTL_S:
        # Three renewal periods between samples, so each sample follows at least one renewal even if one is slow.
        time.sleep(3 * GUARD_RENEW_PERIOD_S)
        mount = _guard_mount(node_guard)
        assert any(r.process.poll() is None for r in requests), \
            "the uploads ended {:.1f} s into the sampling".format(time.monotonic() - samples[0][0])
        samples.append((time.monotonic(), mount))
    logging.info("mount samples: %s", samples)
    epochs = {mount[0] for _, mount in samples}
    assert len(epochs) == 1, samples
    sequences = [mount[1] for _, mount in samples]
    assert all(later > earlier for earlier, later in zip(sequences, sequences[1:])), samples

    for request in requests:
        request.get_answer()
    wall = time.monotonic() - started
    # The burst cap is applied after a call's amount is taken off, so the first call after an idle spell passes one
    # quantum, at least 32 KiB, free.
    # 10% slack: a socket charges the larger of the send size and 32 KiB per call, so the free amount varies.
    bound = 0.9 * (bodies * body_bytes - SERVER_LIMIT - 32 * 1024) / SERVER_LIMIT
    logging.info("%d bytes under %d B/s: %.1f s, bound %.1f s", bodies * body_bytes, SERVER_LIMIT, wall, bound)
    assert wall >= bound, (wall, bound)
    assert node_guard.query("SELECT count() FROM server_limit").strip() == str(bodies)


def test_killed_transaction_rolls_back_during_a_paced_upload(node_stop):
    """An `INSERT` in an implicit transaction writes a tiny first part and a large second one, and is killed while the
    second part's body goes out paced: it ends within `STOP_BOUND_S`, and the transaction rolls back the first part.
    A ref-log record that lands after the kill commits that part with the rolled-back creation CSN."""
    name = "txn_paced_kill"
    life = _create_with_life(node_stop, name)
    try:
        node_stop.query("SYSTEM STOP MERGES")
        node_stop.query("INSERT INTO {} VALUES (1000, 'first')".format(name))
        fatal_before = int(node_stop.count_in_log("<Fatal>").strip())
        query_id = "txn_paced_kill_insert"
        request = node_stop.get_query_request(
            "INSERT INTO {} SELECT number, if(number = 0, 'x', randomString({})) FROM numbers(2)".format(name, BODY_BYTES),
            # One thread, so the tiny part is written and committed before the large one is built.
            query_id=query_id, settings=_paced(dict(ONE_PART_PER_SECOND, implicit_transaction=1, max_threads=1,
                                                    max_insert_threads=1)),
            timeout=UNSTOPPED_WAIT_S + 60)
        registered = _wait_until(lambda: node_stop.query(
            "SELECT name FROM system.parts WHERE table = '{}' AND active AND creation_csn = 0 LIMIT 1".format(name)).strip(),
            timeout=60)
        baseline = _query_throttled_bytes(node_stop, query_id)
        assert baseline is not None, "the query ended with its first part"
        sent = _wait_body_going_out(node_stop, request, query_id, baseline)
        killed_at = len(_stats()["trace"])
        elapsed = _kill_and_time(node_stop, request, query_id)
        ended_at = len(_stats()["trace"])
        logging.info("%s: %d bytes paced past %d at the gate, ended %.1f s after the kill", name, sent, baseline, elapsed)
        assert elapsed <= STOP_BOUND_S, "ended {:.1f} s after the kill".format(elapsed)
        # A merge of transactional parts is not supported on a CAS disk.
        node_stop.query("SYSTEM STOP MERGES {}".format(name))
        error = request.get_error()
        assert re.search(r"Code: 394\b", error), error
        window = _stats()["trace"][killed_at:ended_at]
        assert _rolled_back_installs(node_stop, window, life, registered), (registered, _brief(window))
        # The cleanup may already have removed the rolled-back part.
        csn = node_stop.query(
            "SELECT creation_csn FROM system.parts WHERE table = '{}' AND name = '{}'".format(name, registered)).strip()
        assert csn in ("", str(ROLLED_BACK_CSN)), (registered, csn)
        assert node_stop.query("SELECT count() FROM {}".format(name)).strip() == "1"
        assert int(node_stop.count_in_log("<Fatal>").strip()) == fatal_before

        node_stop.query("INSERT INTO {} VALUES (100, 'next')".format(name),
                        settings={"implicit_transaction": 1, "async_insert": 0})
        assert node_stop.query("SELECT count() FROM {}".format(name)).strip() == "2"
    finally:
        try:
            node_stop.query("DROP TABLE IF EXISTS {} SYNC".format(name))
        finally:
            node_stop.query("SYSTEM START MERGES")


def _server_alive(node, pid):
    state = node.exec_in_container(["bash", "-c", "ps -o stat= -p {} || true".format(pid)], user="root").strip()
    return bool(state) and not state.startswith("Z")


def server_pid(instance):
    """The PID the running server logged at its start: the server process itself. `get_process_pid` returns the
    first match of `pgrep`, which can be the watchdog that supervises the server."""
    line = instance.exec_in_container(["bash", "-c", "grep -a 'Application: Starting ClickHouse' "
                                                     "/var/log/clickhouse-server/clickhouse-server.log | tail -n 1"])
    pid = int(line.rsplit("PID ", 1)[1].strip())
    assert _server_alive(instance, pid), line
    return pid


def sigterm_orderly(instance, exit_deadline_s=30, after_exit=None):
    """One SIGTERM to the exact server PID: the server must exit by itself within `exit_deadline_s` and log the
    orderly shutdown (a forced exit can lose its own line, so the two success lines carry the check). A second
    signal, or SIGKILL, would end the process without the shutdown under test, so the process is killed only when
    the check failed. `after_exit(seconds)` runs between the exit and the check of the log. Returns the seconds from the
    signal to the exit. The caller starts the server again."""
    # The success line only: the warning about remaining connections starts with the same words.
    closed = "Application: Closed connections\\.$"
    forced = "Will shutdown forcefully"
    storages = "Shut down storages\\."
    markers = (closed, forced, storages, "<Fatal>", "LOGICAL_ERROR")
    before = {line: int(instance.count_in_log(line).strip()) for line in markers}
    pid = server_pid(instance)
    signalled = time.monotonic()
    try:
        instance.exec_in_container(["bash", "-c", "kill -15 {}".format(pid)], user="root")
        # The deadline runs from the signal, the exec that sends it included, and a probe that succeeds after it fails.
        _wait_until(lambda: not _server_alive(instance, pid), timeout=max(0.0, exit_deadline_s - (time.monotonic() - signalled)),
                    describe=lambda: "{} still alive {:.1f} s after the signal".format(pid, time.monotonic() - signalled))
        exited = time.monotonic() - signalled
        assert exited <= exit_deadline_s, "the server exited {:.1f} s after the signal, over {} s".format(exited, exit_deadline_s)
        if after_exit is not None:
            after_exit(exited)
        delta = {line: int(instance.count_in_log(line).strip()) - count for line, count in before.items()}
        assert delta == {closed: 1, forced: 0, storages: 1, "<Fatal>": 0, "LOGICAL_ERROR": 0}, delta
    finally:
        if _server_alive(instance, pid):
            instance.exec_in_container(["bash", "-c", "kill -9 {}".format(pid)], user="root")
    return exited


def test_sigterm_during_insert_upload_is_orderly(node_guard):
    """SIGTERM while a paced body goes out: shutdown kills the query, its upload stops, and the server closes its
    connections within `shutdown_wait_unfinished` (30 s, well below the body's remaining time), shuts its storages
    down and exits without the forced exit. One SIGTERM to the exact server PID: a second one, or SIGKILL, would end
    the process without the orderly shutdown under test."""
    node_guard.query("CREATE TABLE sigterm_upload (id UInt64, payload String) ENGINE = MergeTree ORDER BY id "
                     "SETTINGS storage_policy = '{}'".format(GUARD_POLICY))
    query_id = "sigterm_upload_insert"
    request = node_guard.get_query_request(PACED_INSERT.format("sigterm_upload"), query_id=query_id,
                                           settings=_paced(), timeout=UNSTOPPED_WAIT_S)
    try:
        sent = _wait_body_going_out(node_guard, request, query_id, baseline=0)
        exited = sigterm_orderly(node_guard, exit_deadline_s=120,
                                 after_exit=lambda _: _wait_until(lambda: request.process.poll() is not None, timeout=60))
        logging.info("sigterm: %d bytes paced at the gate, server exited %.1f s after the signal", sent, exited)
    finally:
        node_guard.start_clickhouse()
    assert node_guard.query("SELECT 1").strip() == "1"


# The paced-body tooling (`helpers/cas_paced_body.py`) and the pools of `node_cut` (`configs/storage_conf_cut.xml`).
# Where a data body goes: local staging uploads it to `blobs/` at the disk commit of the part; S3 staging uploads it to
# `staging/` while the file is written. Arming on these prefixes keeps leases, ref logs and manifests out of reach.
CUT_PREFIX = {"local": "/test/cas_request_cut/blobs/", "s3": "/test/cas_request_cut_s3/staging/",
              "local_mp": "/test/cas_request_cut_mp/blobs/", "s3_mp": "/test/cas_request_cut_s3_mp/staging/"}
CUT_POLICY = {"local": "cas_cut", "s3": "cas_cut_s3", "local_mp": "cas_cut_mp", "s3_mp": "cas_cut_s3_mp"}
# A body of a cut case: incompressible, over the claim bound `CUT_MIN_BODY`, and over what the kernels of both ends queue
# for a sender (about 2.3 MB were measured on loopback): a sender that is stopped must still have bytes to withhold, or
# the proxy sees the whole body. At the default pace (256 KiB/s) it is in flight for 32 s, far longer than the few
# seconds from the gate to the signal.
CUT_BODY = 8 << 20
CUT_MIN_BODY = 1 << 20
# The merge selector takes equal parts only once there are enough of them.
SEED_PARTS = 6
SEED_PART = CUT_BODY // SEED_PARTS
# A no-signal control proves that a paced body completes and no timeout is taken for a cut, so its body is small and
# its pace is fast enough to finish in seconds, slow enough to be seen at the gate.
CONTROL_BODY = 2 << 20
CONTROL_SEED_PART = CONTROL_BODY // SEED_PARTS
CONTROL_RATE = 512 << 10
CONTROL_PAUSE = 256 << 10
NO_SIGNAL_TIMEOUT_S = 60
# The multipart cases use the `*_mp` disks, whose part size is the smallest the object store accepts: a body over two
# parts is multipart and the claim bound is a full part (parts go out in parallel and the last one is shorter).
CUT_PART = 5 << 20
MULTIPART_BODY = 12 << 20
MULTIPART_SEED_PART = MULTIPART_BODY // SEED_PARTS

FULL_MATRIX = os.environ.get("CAS_CUT_FULL_MATRIX") == "1"


def matrix(default, full):
    """The parameter list of a cut-upload test: `default` in CI, `full` when `CAS_CUT_FULL_MATRIX=1`."""
    return full if FULL_MATRIX else default


def create_large_body_table(instance, name, staging, replicated=False):
    """A table whose data is one incompressible `String` column in a `Wide` part, so that a part of
    `insert_large_body` has one body of its own."""
    engine = "ReplicatedMergeTree('/clickhouse/tables/{}', '{{replica}}')".format(name) if replicated else "MergeTree"
    instance.query(
        "CREATE TABLE {} (id UInt64, payload String CODEC(NONE)) ENGINE = {} ORDER BY id "
        "SETTINGS storage_policy = '{}', min_bytes_for_wide_part = 0, min_rows_for_wide_part = 0, "
        "min_bytes_for_full_part_storage = 0".format(name, engine, CUT_POLICY[staging]))


def insert_large_body(instance, name, row_id, size=CUT_BODY):
    """One part holding one row with `size` random bytes."""
    instance.query("INSERT INTO {} SELECT {}, randomString({})".format(name, row_id, size),
                   settings={"async_insert": 0}, timeout=120)


def seed_mergeable_parts(instance, name, parts=SEED_PARTS, size=SEED_PART):
    """Stops merges of `name` and inserts `parts` equal parts, so that the merge selector takes all of them at once
    after `SYSTEM START MERGES`. The merged column body is `parts * size` bytes."""
    instance.query("SYSTEM STOP MERGES {}".format(name))
    for row_id in range(1, parts + 1):
        insert_large_body(instance, name, row_id, size=size)


def payload_digest(instance, name):
    return instance.query("SELECT count(), sum(cityHash64(id, payload)) FROM {}".format(name)).strip()


def _s3_url(pool, key):
    return "http://s3proxy:11121/test/{}/{}".format(pool, key)


def _s3_function(pool, key):
    return "s3('{}', 'clickhouse', 'clickhouse', 'RawBLOB', 'x String')".format(_s3_url(pool, key))


# The self-tests only need some bytes at the gate; the paced read of a sender that writes at full speed is slow to start.
SELFTEST_GATE_BYTES = 64 << 10


def test_proxy_paces_one_body(node_cut):
    """The proxy claims one matching body and then disarms: a second matching upload passes at once, while the claimed
    body is still being read at the armed rate. The order is read from the proxy's own records."""
    size = 1 << 20
    claimed_size = 8 << 20
    rate = 256 << 10
    control_call(cluster.proxy_url, "/config", {"trace": True, "trace_path_substring": "/test/selftest_paced/bystander"})
    request_id = arm_paced_body(cluster.proxy_url, "/test/selftest_paced/", 512 << 10, rate_bytes_per_s=rate)
    request = node_cut.get_query_request(
        "INSERT INTO FUNCTION {} SELECT randomString({}) SETTINGS s3_truncate_on_insert = 1".format(
            _s3_function("selftest_paced", "claimed.bin"), claimed_size),
        timeout=120)
    record = wait_body_gate(cluster.proxy_url, request_id, min_received=SELFTEST_GATE_BYTES, min_left_s=20)
    assert record["method"] == "PUT" and record["key"] == "/test/selftest_paced/claimed.bin", record
    assert record["content_length"] == claimed_size and record["upload_id"] is None, record

    # The bystander matches the armed prefix and size: it passes only if the mode disarmed after the claim.
    node_cut.query("INSERT INTO FUNCTION {} SELECT randomString({}) SETTINGS s3_truncate_on_insert = 1".format(
        _s3_function("selftest_paced", "bystander.bin"), size))

    def bystander_done():
        stats = _stats()
        done = [r for r in stats["trace"] if r["method"] == "PUT" and r["path"] == "/test/selftest_paced/bystander.bin"
                and r["t_done_mono_ms"] is not None]
        return (done, stats) if done else None

    bystander, stats = _wait_until(bystander_done, timeout=60)
    assert len(bystander) == 1 and bystander[0]["status"] == 200, bystander
    assert not [e for e in stats["paced_trace"] if e["event"] == "ended"], stats["paced_trace"]
    assert {e["request_id"] for e in stats["paced_trace"]} == {request_id}, stats["paced_trace"]

    release_pace(cluster.proxy_url, record)
    ended = wait_complete(cluster.proxy_url, record, timeout_s=60)
    assert bystander[0]["t_done_mono_ms"] < ended["t_ended_mono_ms"], \
        "the bystander finished only after the claimed body: {} {}".format(bystander, ended)
    request.get_answer()
    for key, expected in (("claimed.bin", claimed_size), ("bystander.bin", size)):
        assert node_cut.query("SELECT length(x) FROM {}".format(_s3_function("selftest_paced", key))).strip() == str(expected)
    assert len({e["request_id"] for e in _stats()["paced_trace"]}) == 1


def test_proxy_holds_a_get_after_its_headers(node_cut):
    """`hold_get` sends the headers of the first `GET`, waits for the release and then sends half of the body."""
    size = 1 << 20
    node_cut.query("INSERT INTO FUNCTION {} SELECT randomString({}) SETTINGS s3_truncate_on_insert = 1".format(
        _s3_function("selftest_get", "o.bin"), size))
    control_call(cluster.proxy_url, "/config", {"hold_get": {"prefix": "/test/selftest_get/"}})
    request = node_cut.get_query_request(
        "SELECT length(x) FROM {} SETTINGS s3_max_get_rps = 0, s3_retry_attempts = 1".format(
            _s3_function("selftest_get", "o.bin")), timeout=60)
    held = _wait_until(lambda: next((h for h in _stats()["held_gets"] if h["state"] == "waiting"), None), timeout=30)
    # The first `GET` may be a ranged read, so its body can be shorter than the object.
    assert held["key"] == "/test/selftest_get/o.bin" and 0 < held["content_length"] <= size, held
    assert held["t_release_mono_ms"] is None, held
    control_call(cluster.proxy_url, "/release_get", {"id": held["id"]})
    released = _wait_until(lambda: next((h for h in _stats()["held_gets"] if h["state"] == "truncated"), None), timeout=30)
    assert released["t_release_mono_ms"] >= held["t_headers_mono_ms"], released
    # The client may serve the query from another read or retry this one: the mode disarmed itself.
    _wait_until(lambda: request.process.poll() is not None, timeout=60)


def test_proxy_fails_one_abort(node_cut):
    """`fail_abort` answers the first `DELETE ?uploadId=` of the key with 503 and forwards the second."""
    key = "/test/selftest_abort/k.bin"
    control_call(cluster.proxy_url, "/config", {"fail_abort": {"key": key, "upload_id": "u1", "remaining": 1}})
    url = "http://s3proxy:11121{}?uploadId=u1".format(key)
    statuses = [node_cut.exec_in_container(
        ["curl", "-s", "-o", "/dev/null", "-w", "%{http_code}", "-X", "DELETE", url]).strip() for _ in range(2)]
    other = node_cut.exec_in_container(
        ["curl", "-s", "-o", "/dev/null", "-w", "%{http_code}", "-X", "DELETE", url.replace("u1", "u2")]).strip()
    assert statuses[0] == "503" and statuses[1] != "503" and other != "503", (statuses, other)
    trace = _stats()["abort_trace"]
    assert [(r["upload_id"], r["injected"], r["status"]) for r in trace] == [("u1", True, 503), ("u1", False, int(statuses[1]))], trace


# A client for the cut self-tests, run next to the proxy: it sends one large `PUT` as fast as the connection takes it.
# `fin` and `rst` wait for a line on stdin and then end the process, like a server that stops its upload: the kernel
# closes the socket with a FIN queued behind the bytes it still holds, or with an RST that drops them. `complete`
# sends the whole body.
PUT_CLIENT = r"""
import os, socket, struct, sys, threading
mode, size, key = sys.argv[1], int(sys.argv[2]), sys.argv[3]
sock = socket.create_connection(("127.0.0.1", 11121))
sock.sendall(("PUT %s HTTP/1.1\r\nHost: s3proxy:11121\r\nContent-Length: %d\r\n\r\n" % (key, size)).encode())
print("connected", flush=True)
body = b"x" * size
if mode == "complete":
    sock.sendall(body)
    print("sent", flush=True)
    print(sock.recv(4096).split(b"\r\n")[0].decode(), flush=True)
else:
    threading.Thread(target=lambda: sock.sendall(body), daemon=True).start()
    sys.stdin.readline()
    if mode == "rst":
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    os._exit(0)
"""
# Over what the kernels of both ends queue for a sender (about 2.3 MB were measured), so that the sender is still
# writing when it ends.
SELFTEST_CUT_SIZE = 8 << 20


def start_put_client(mode, key):
    return subprocess.Popen(
        cluster.base_cmd + ["exec", "-T", "s3proxy", "python3", "-c", PUT_CLIENT, mode, str(SELFTEST_CUT_SIZE), "/test/selftest_cut/" + key],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)


def close_put_client(client):
    client.stdin.write("close\n")
    client.stdin.flush()
    client.wait(timeout=30)


@pytest.mark.parametrize("mode", matrix(["fin"], ["fin", "rst"]))
def test_proxy_sees_a_cut_body(node_cut, mode):
    """A sender that ends its process mid-body is seen as `peer_eof` (FIN) or `peer_reset` (RST) with fewer bytes than
    `Content-Length`, promptly after `release_pace`. Without the release the queued bytes drain at the paced rate first
    (measured once with a 24 MiB body: 60 s after a FIN, so the tests always release)."""
    request_id = arm_paced_body(cluster.proxy_url, "/test/selftest_cut/", 1 << 20)
    client = start_put_client(mode, "{}.bin".format(mode))
    try:
        assert client.stdout.readline().strip() == "connected"
        record = wait_body_gate(cluster.proxy_url, request_id, min_received=SELFTEST_GATE_BYTES)
        before_close = now_mono_ms(cluster.proxy_url)
        close_put_client(client)
        release_pace(cluster.proxy_url, record)
        ended = wait_cut(cluster.proxy_url, record, 30, not_before_mono_ms=before_close)
    finally:
        if client.poll() is None:
            client.kill()
    assert record_of(cluster.proxy_url, record)["forwarded"] is False, "a short body must not be forwarded: {}".format(
        record_of(cluster.proxy_url, record))
    delay = (ended["t_ended_mono_ms"] - before_close) / 1000.0
    expected = "peer_eof" if mode == "fin" else "peer_reset"
    record_measurement("selftest_cut_" + mode, delay_s=round(delay, 1), outcome=ended["outcome"],
                       received=ended["received"], received_at_close=record["received"])
    assert ended["outcome"] == expected, ended
    assert delay < 15, "a released pace must see the close quickly: {}".format(ended)


def test_proxy_sees_a_complete_body_after_release(node_cut):
    """The reverse control: a sender that is not cut finishes the body at full speed after `release_pace`, and
    `wait_cut` rejects it while `wait_complete` accepts it."""
    request_id = arm_paced_body(cluster.proxy_url, "/test/selftest_cut/", 1 << 20)
    client = start_put_client("complete", "complete.bin")
    try:
        assert client.stdout.readline().strip() == "connected"
        record = wait_body_gate(cluster.proxy_url, request_id, min_received=SELFTEST_GATE_BYTES)
        release_pace(cluster.proxy_url, record)
        with pytest.raises(AssertionError, match="not cut"):
            wait_cut(cluster.proxy_url, record, 30)
        wait_complete(cluster.proxy_url, record, 5)
        _wait_until(lambda: record_of(cluster.proxy_url, record)["forwarded"], timeout=10)
    finally:
        client.kill()


def test_wait_cut_rejects_a_cut_before_the_signal(node_cut):
    request_id = arm_paced_body(cluster.proxy_url, "/test/selftest_cut/", 1 << 20)
    client = start_put_client("rst", "early.bin")
    try:
        assert client.stdout.readline().strip() == "connected"
        record = wait_body_gate(cluster.proxy_url, request_id, min_received=SELFTEST_GATE_BYTES)
        close_put_client(client)
        after_close = now_mono_ms(cluster.proxy_url)
        release_pace(cluster.proxy_url, record)
        with pytest.raises(AssertionError, match="before the signal"):
            wait_cut(cluster.proxy_url, record, 30, not_before_mono_ms=after_close + 1000)
    finally:
        if client.poll() is None:
            client.kill()


def test_wait_cut_bounds_the_time_from_the_signal_statement(node_cut):
    """The deadline counts from the clock read before the signal statement, not from when the wait starts."""
    request_id = arm_paced_body(cluster.proxy_url, "/test/selftest_cut/", 1 << 20)
    client = start_put_client("rst", "late.bin")
    try:
        assert client.stdout.readline().strip() == "connected"
        record = wait_body_gate(cluster.proxy_url, request_id, min_received=SELFTEST_GATE_BYTES)
        before_close = now_mono_ms(cluster.proxy_url)
        close_put_client(client)
        release_pace(cluster.proxy_url, record)
        wait_cut(cluster.proxy_url, record, 30, not_before_mono_ms=before_close, signal_mono_ms=before_close)
        with pytest.raises(AssertionError, match="after the signal statement was issued"):
            wait_cut(cluster.proxy_url, record, 30, signal_mono_ms=before_close - 60 * 1000)
    finally:
        if client.poll() is None:
            client.kill()


def test_paced_body_claims_only_the_bodies_it_is_armed_for(node_cut):
    """A lower bound of 0 is refused. Under the armed prefix a small `PUT`, a large `PUT` with a query (`?tagging`) and
    a large `PUT` with `x-amz-copy-source` are not claimed; the control is that a plain large `PUT` is."""
    with pytest.raises(AssertionError):
        arm_paced_body(cluster.proxy_url, "/test/selftest_claim/", 0)
    with pytest.raises(urllib.error.HTTPError):
        control_call(cluster.proxy_url, "/config", {"paced_body": {"prefix": "/test/selftest_claim/", "min_content_length": 0}})
    arm_paced_body(cluster.proxy_url, "/test/selftest_claim/", 1 << 20, rate_bytes_per_s=1 << 20)
    node_cut.query("INSERT INTO FUNCTION {} SELECT randomString(1000) SETTINGS s3_truncate_on_insert = 1".format(
        _s3_function("selftest_claim", "small.bin")))
    node_cut.exec_in_container(["bash", "-c", "head -c 2000000 /dev/zero > /tmp/claim_body.bin"])

    def put(path, *headers):
        # Unsigned: the store refuses it, which does not matter; the proxy decides on the request line and headers.
        node_cut.exec_in_container(["curl", "-s", "--max-time", "60", "-o", "/dev/null", "-X", "PUT", "--data-binary", "@/tmp/claim_body.bin",
                                    *[a for h in headers for a in ("-H", h)], "http://s3proxy:11121/test/selftest_claim/" + path])

    put("tagged.bin?tagging")
    put("copied.bin", "x-amz-copy-source: /test/selftest_claim/small.bin")
    assert _stats()["paced_trace"] == []
    put("plain.bin")
    claimed = _wait_until(lambda: [r for r in paced_requests(cluster.proxy_url) if r["key"] == "/test/selftest_claim/plain.bin"],
                          timeout=30)
    assert claimed[0]["content_length"] == 2000000, claimed


@pytest.mark.parametrize("staging", matrix(["local"], ["local", "s3"]))
def test_merge_without_a_stop_completes_paced(node_cut, staging):
    """No-signal control of a merge: the paced body is neither cut nor timed out, the merge commits and the data is
    the sources' data."""
    name = "ctl_merge_" + staging
    create_large_body_table(node_cut, name, staging)
    merge, record, sources, digest = start_paced_merge(
        node_cut, name, staging, part_size=CONTROL_SEED_PART, rate_bytes_per_s=CONTROL_RATE, pause_after_bytes=CONTROL_PAUSE)
    with resume_paced_on_exit(cluster.proxy_url, record):
        assert merges_of(node_cut, name) == 1
    wait_complete(cluster.proxy_url, record, NO_SIGNAL_TIMEOUT_S)
    wait_upstream_ok(cluster.proxy_url, record, NO_SIGNAL_TIMEOUT_S)
    _wait_until(lambda: part_names(node_cut, name, active_only=True) == [merge], timeout=NO_SIGNAL_TIMEOUT_S)
    assert payload_digest(node_cut, name) == digest


def test_mutation_without_a_stop_completes_paced(node_cut):
    """No-signal control of a mutation (local staging): the paced body of the rewritten column completes, the
    mutation finishes and the data is the mutated data."""
    name = "ctl_mutation"
    create_large_body_table(node_cut, name, "local")
    source, result_part, record, original, mutated = start_paced_mutation(
        node_cut, name, size=CONTROL_BODY, rate_bytes_per_s=CONTROL_RATE, pause_after_bytes=CONTROL_PAUSE)
    with resume_paced_on_exit(cluster.proxy_url, record):
        assert merges_of(node_cut, name) == 1
    wait_complete(cluster.proxy_url, record, NO_SIGNAL_TIMEOUT_S)
    wait_upstream_ok(cluster.proxy_url, record, NO_SIGNAL_TIMEOUT_S)
    _wait_until(lambda: node_cut.query("SELECT is_done FROM system.mutations WHERE table = '{}'".format(name)).strip() == "1",
                timeout=NO_SIGNAL_TIMEOUT_S)
    assert payload_digest(node_cut, name) == mutated


CUT_DISK = {"local": "disk_cas_cut", "s3": "disk_cas_cut_s3", "local_mp": "disk_cas_cut_mp", "s3_mp": "disk_cas_cut_s3_mp"}
# An upper bound: a stopped body is cut within about a second.
CUT_DEADLINE_S = 10
# The cases whose signal is a synchronous statement (`DROP TABLE ... SYNC`, `DETACH TABLE ... SYNC`,
# `KILL QUERY ... SYNC`) free the pace only after the statement has returned. That takes 5 to 6 s on the development
# machine, so the bound leaves room for a runner that is twice as slow. The other cases cut within 1 s locally and
# keep `CUT_DEADLINE_S`.
SYNC_CUT_DEADLINE_S = 20
RO_DISKS_CONFIG = "/etc/clickhouse-server/cut_ro_disks.xml"


def list_disk_dir(instance, disk, path):
    """Entries of `path` as the pool's read-only window lists them: a part's files are refs, not files of a local
    directory. An absent directory lists as empty; any other error fails the test."""
    return list_disk_dir_or_absent(instance, disk, path) or []


def list_disk_dir_or_absent(instance, disk, path):
    """Like `list_disk_dir`, but None for an absent directory, so that "absent" and "present and empty" differ."""
    instance.copy_file_to_container(os.path.join(os.path.dirname(__file__), "configs", "cut_ro_disks.xml"), RO_DISKS_CONFIG)
    out = instance.exec_in_container(
        ["bash", "-c", "clickhouse disks -C {} --disk {} --save-logs --query {} 2>&1; true".format(
            RO_DISKS_CONFIG, shlex.quote(disk + "_ro"), shlex.quote("list '{}'".format(path)))])
    if "Code: 107" in out or "Code: 479" in out:
        return None
    assert "Code:" not in out, out
    return out.split()


def fsck(instance, disk):
    """`SYSTEM CAS FSCK <disk>` as a dict of column -> value."""
    out = instance.exec_in_container(
        ["bash", "-c", "clickhouse client --format TSVWithNames --query {}".format(shlex.quote("SYSTEM CAS FSCK '{}'".format(disk)))]
    ).splitlines()
    summary = dict(zip(out[0].split("\t"), out[1].split("\t")))
    assert "blobs_missing" in summary, out
    return summary


def missing_objects(summary):
    """Blobs and manifest bodies a committed ref names and the pool does not hold."""
    return int(summary["blobs_missing"]) + int(summary["manifests_missing_or_mismatched"])


def table_namespace(instance, name):
    data_path = instance.query("SELECT arrayJoin(data_paths) FROM system.tables WHERE database = 'default' AND name = '{}'".format(name)).strip()
    first = data_path.splitlines()[0]
    return first[first.index("store/"):]


def part_names(instance, name, active_only=False):
    return instance.query("SELECT name FROM system.parts WHERE database = 'default' AND table = '{}'{} ORDER BY name".format(
        name, " AND active" if active_only else "")).split()


def assert_namespace_holds_only_parts(instance, name, staging, namespace):
    """The table's directory lists the parts the table knows (any state) and nothing else; `detached/` and `moving/`
    are empty. The listing has a positive control: it must show the active parts."""
    disk = CUT_DISK[staging]
    entries = list_disk_dir(instance, disk, namespace)
    known = set(part_names(instance, name))
    assert set(part_names(instance, name, active_only=True)) <= set(entries), ("the listing does not show the active parts", entries)
    extra = {e for e in set(entries) - known - {"detached", "moving", "format_version.txt"} if not re.fullmatch(r"mutation_\d+\.txt", e)}
    assert not extra, ("extra entries in the table namespace", sorted(extra), entries)
    for sub in ("detached", "moving"):
        assert list_disk_dir(instance, disk, namespace + sub) == [], sub
    assert instance.query("SELECT count() FROM system.detached_parts WHERE database = 'default' AND table = '{}'".format(name)).strip() == "0"
    assert missing_objects(fsck(instance, disk)) == 0


def merges_of(instance, name):
    return int(instance.query("SELECT count() FROM system.merges WHERE database = 'default' AND table = '{}'".format(name)))


def timed_cut(instance, name, record, signal, rows=merges_of, deadline_s=CUT_DEADLINE_S):
    """Runs `signal`, which may return a waiter for a statement that is still running (waited for, so the stop flag is
    set), then releases the pace, requires the body to be cut within the deadline and the task to leave
    its system table (`rows` counts the table's rows there, merges by default). Returns the seconds from the signal to
    the cut (proxy clock) and to the row leaving that table, the outcome and the bytes received."""
    t_proxy = now_mono_ms(cluster.proxy_url)
    t_signal = time.monotonic()
    waiter = signal()
    statement = waiter(STATEMENT_RETURN_S) if callable(waiter) else None
    release_pace(cluster.proxy_url, record)
    ended = wait_cut(cluster.proxy_url, record, deadline_s, not_before_mono_ms=t_proxy, signal_mono_ms=t_proxy)
    _wait_until(lambda: rows(instance, name) == 0, timeout=deadline_s)
    result = ((ended["t_ended_mono_ms"] - t_proxy) / 1000.0, time.monotonic() - t_signal, ended["outcome"], ended["received"])
    record_measurement(name, cut_s=round(result[0], 1), row_gone_s=round(result[1], 1), outcome=result[2], received=result[3],
                       statement_s=None if statement is None else round(statement[0], 1))
    return result


def record_measurement(case, **values):
    """Logs a measurement for the reader of a run."""
    logging.info("MEASURED %s %s", case, values)


def part_blocks(part):
    """(min block, max block) of a part name such as `all_0_4_1`."""
    fields = part.split("_")
    return int(fields[1]), int(fields[2])


def start_paced_merge(instance, name, staging, part_size=SEED_PART, min_body=CUT_MIN_BODY,
                      rate_bytes_per_s=DEFAULT_RATE_BYTES_PER_S, min_left_s=5, *, pause_after_bytes=None):
    """Seeds mergeable parts, arms the proxy, starts the merge and waits at the gate, or at the pause when
    `pause_after_bytes` is set (the caller must resume it). Returns the result part name,
    the gate record, the source part names and the data digest. The selector may leave the newest part out of the
    range (a replicated table does), so the range is read from `system.merges` and checked against the sources."""
    seed_mergeable_parts(instance, name, size=part_size)
    sources = part_names(instance, name, active_only=True)
    digest = payload_digest(instance, name)
    request_id = arm_paced_body(cluster.proxy_url, CUT_PREFIX[staging], min_body, rate_bytes_per_s,
                                pause_after_bytes=pause_after_bytes)
    instance.query("SYSTEM START MERGES {}".format(name))
    merge = _wait_until(lambda: instance.query("SELECT result_part_name FROM system.merges WHERE table = '{}'".format(name)).strip(),
                        timeout=60)
    if pause_after_bytes is None:
        record = wait_body_gate(cluster.proxy_url, request_id, min_left_s=min_left_s)
    else:
        record = wait_body_paused(cluster.proxy_url, request_id, pause_after_bytes)
    assert merges_of(instance, name) == 1
    first, last = part_blocks(merge)
    lowest = min(part_blocks(source)[0] for source in sources)
    highest = max(part_blocks(source)[1] for source in sources)
    assert lowest <= first and last <= highest, (merge, sources)
    assert last > first, merge
    if not instance.query("SELECT engine FROM system.tables WHERE database = 'default' AND name = '{}'".format(name)).startswith("Replicated"):
        # A plain table merges every source: the result is deterministic.
        assert merge == "all_{}_{}_1".format(lowest, highest), (merge, sources)
    return merge, record, sources, digest


def merge_result_active(instance, name, merge):
    """A part that covers `merge` is active: the merge completed, or was followed by a wider one."""
    first, last = part_blocks(merge)
    return int(instance.query("SELECT count() FROM system.parts WHERE database = 'default' AND table = '{}' AND active "
                              "AND min_block_number <= {} AND max_block_number >= {}".format(name, first, last))) == 1


def queue_entry(instance, name):
    return instance.query("SELECT node_name, num_tries FROM system.replication_queue WHERE database = 'default' AND table = '{}' "
                          "AND type = 'MERGE_PARTS'".format(name)).strip()


@pytest.mark.parametrize("engine, staging", matrix(
    [("mergetree", "local"), ("replicated", "s3")],
    [("mergetree", "local"), ("mergetree", "s3"), ("replicated", "local"), ("replicated", "s3")]))
def test_stop_merges_cuts_the_merge_upload(node_cut, engine, staging):
    name = "stop_{}_{}".format(engine, staging)
    replicated = engine == "replicated"
    create_large_body_table(node_cut, name, staging, replicated)
    merge, record, sources, digest = start_paced_merge(node_cut, name, staging)
    queue = queue_entry(node_cut, name) if replicated else None
    assert not replicated or queue, "no MERGE_PARTS entry while the merge runs"
    timed_cut(node_cut, name, record, lambda: node_cut.query("SYSTEM STOP MERGES {}".format(name)))
    # While the stop holds: no merge starts, the queue entry is the same and was not tried again.
    assert_quiet(node_cut, name)
    assert part_names(node_cut, name, active_only=True) == sources
    assert payload_digest(node_cut, name) == digest
    if replicated:
        assert queue_entry(node_cut, name) == queue, (queue, queue_entry(node_cut, name))
        record_measurement("stop_" + engine + "_" + staging + "_queue", before=queue, held=queue_entry(node_cut, name))
    namespace = table_namespace(node_cut, name)
    assert_namespace_holds_only_parts(node_cut, name, staging, namespace)
    node_cut.query("SYSTEM START MERGES {}".format(name))
    _wait_until(lambda: merge_result_active(node_cut, name, merge), timeout=120, describe=lambda: part_names(node_cut, name))
    assert payload_digest(node_cut, name) == digest
    assert_namespace_holds_only_parts(node_cut, name, staging, namespace)


MUTATION_SQL = "ALTER TABLE {} UPDATE payload = reverse(payload) WHERE 1"
MUTATED_DIGEST_SQL = "SELECT count(), sum(cityHash64(id, reverse(payload))) FROM {}"
# How long a stopped task must stay unselected. The full matrix keeps the 10 s that match the idle sleep of a
# background assignee; the default set waits half of it.
QUIET_S = 10 if FULL_MATRIX else 5
# A statement that waits for the cut task: measured at 0.2 to 0.6 s, so this bound has a wide margin.
STATEMENT_RETURN_S = 60


def start_paced_mutation(instance, name, staging="local", size=CUT_BODY, rate_bytes_per_s=DEFAULT_RATE_BYTES_PER_S,
                         min_left_s=5, *, pause_after_bytes=None):
    """One part with one large body, a mutation that rewrites it, the proxy armed, the mutation at the gate, or at
    the pause when `pause_after_bytes` is set (the caller must resume it). Returns
    the part name, the gate record, the digest of the original data and the digest the mutation produces."""
    insert_large_body(instance, name, 1, size=size)
    source = part_names(instance, name, active_only=True)
    assert len(source) == 1, source
    original = payload_digest(instance, name)
    mutated = instance.query(MUTATED_DIGEST_SQL.format(name)).strip()
    request_id = arm_paced_body(cluster.proxy_url, CUT_PREFIX[staging], CUT_MIN_BODY, rate_bytes_per_s,
                                pause_after_bytes=pause_after_bytes)
    instance.query(MUTATION_SQL.format(name), settings={"mutations_sync": 0})
    probe = "SELECT result_part_name FROM system.merges WHERE database = 'default' AND table = '{}' AND is_mutation".format(name)
    result_part = _wait_until(lambda: instance.query(probe).strip(), timeout=60)
    assert result_part.startswith(source[0] + "_"), (source, result_part)
    if pause_after_bytes is None:
        record = wait_body_gate(cluster.proxy_url, request_id, min_left_s=min_left_s)
    else:
        record = wait_body_paused(cluster.proxy_url, request_id, pause_after_bytes)
    assert merges_of(instance, name) == 1
    return source[0], result_part, record, original, mutated


def assert_quiet(instance, name, rows=merges_of):
    """No task of the table starts while the stop or the kill holds. `rows` counts the table's rows in the system
    table of the task."""
    for _ in range(2 * QUIET_S):
        assert rows(instance, name) == 0
        time.sleep(0.5)


# Threads of `in_thread`; `clean_state` joins them before the tables are dropped.
RUNNING_STATEMENTS = []


def in_thread(statement):
    """Runs `statement` in a thread. Returns a function that waits for it and returns the seconds it took."""
    outcome = {}

    def run():
        begin = time.monotonic()
        try:
            statement()
        except Exception as error:  # reported by the waiter, in the test's thread
            outcome["error"] = error
        outcome["seconds"] = time.monotonic() - begin

    thread = threading.Thread(target=run, daemon=True)
    RUNNING_STATEMENTS.append(thread)
    thread.start()

    def wait(timeout_s):
        thread.join(timeout_s)
        assert not thread.is_alive(), "the statement did not return within {} s".format(timeout_s)
        assert "error" not in outcome, outcome["error"]
        return (outcome["seconds"],)

    return wait


def mutation_rows(instance, name):
    return int(instance.query("SELECT count() FROM system.mutations WHERE database = 'default' AND table = '{}'".format(name)))


def test_stop_then_start_resumes_a_registered_mutation(node_cut):
    name = "stop_mutation_local"
    create_large_body_table(node_cut, name, "local")
    source, result_part, record, original, mutated = start_paced_mutation(node_cut, name)
    timed_cut(node_cut, name, record, lambda: node_cut.query("SYSTEM STOP MERGES {}".format(name)))
    assert_quiet(node_cut, name)
    assert part_names(node_cut, name, active_only=True) == [source]
    assert payload_digest(node_cut, name) == original
    assert node_cut.query("SELECT is_done FROM system.mutations WHERE table = '{}'".format(name)).strip() == "0"
    namespace = table_namespace(node_cut, name)
    assert_namespace_holds_only_parts(node_cut, name, "local", namespace)
    node_cut.query("SYSTEM START MERGES {}".format(name))
    _wait_until(lambda: node_cut.query("SELECT is_done FROM system.mutations WHERE table = '{}'".format(name)).strip() == "1",
                timeout=120)
    assert part_names(node_cut, name, active_only=True) == [result_part]
    assert payload_digest(node_cut, name) == mutated
    assert_namespace_holds_only_parts(node_cut, name, "local", namespace)


@pytest.mark.parametrize("engine, staging", matrix(
    [("replicated", "local")],
    [("mergetree", "local"), ("replicated", "local"), ("mergetree", "s3"), ("replicated", "s3")]))
def test_kill_mutation_cuts_the_upload(node_cut, engine, staging):
    name = "kill_mutation_{}_{}".format(engine, staging)
    replicated = engine == "replicated"
    create_large_body_table(node_cut, name, staging, replicated)
    source, result_part, record, original, mutated = start_paced_mutation(node_cut, name, staging)
    kill = "KILL MUTATION WHERE database = 'default' AND table = '{}'".format(name)
    timed_cut(node_cut, name, record, lambda: node_cut.query(kill))
    _wait_until(lambda: mutation_rows(node_cut, name) == 0, timeout=60)
    if replicated:
        # The entry that survives the kill runs once more with no command left, which shows as a merge row, so the
        # quiet period starts when it has left the queue.
        _wait_until(lambda: node_cut.query("SELECT count() FROM system.replication_queue WHERE database = 'default' "
                                           "AND table = '{}' AND type = 'MUTATE_PART'".format(name)).strip() == "0", timeout=60,
                    describe=lambda: node_cut.query("SELECT * FROM system.replication_queue WHERE table = '{}' FORMAT Vertical".format(name)))
    assert_quiet(node_cut, name)
    active = part_names(node_cut, name, active_only=True)
    # A replicated entry that survives the kill runs again with no command left and may leave the part one data
    # version higher with the same data: the digest is the check, the name is recorded.
    assert active == [source] or (replicated and len(active) == 1 and active[0].startswith(source + "_")), active
    record_measurement(name + "_part", source=source, active=active)
    assert payload_digest(node_cut, name) == original
    assert_namespace_holds_only_parts(node_cut, name, staging, table_namespace(node_cut, name))


def store_request(method, key, query=""):
    """A hand-signed (SigV4) request sent to the object store directly, not through the proxy. `key` is a proxy path
    such as `/test/<pool>/blobs/<name>`. Returns `(status, body)`; an error status is returned, not raised."""
    bucket, _, object_key = key.lstrip("/").partition("/")
    host = "{}:{}".format(cluster.rustfs_ip, cluster.rustfs_port)
    now = datetime.datetime.now(datetime.timezone.utc)
    amz_date, date = now.strftime("%Y%m%dT%H%M%SZ"), now.strftime("%Y%m%d")
    payload_hash = hashlib.sha256(b"").hexdigest()
    path = "/" + bucket + ("/" + urllib.parse.quote(object_key, safe="/-_.~") if object_key and not query else "")
    headers = "host:{}\nx-amz-content-sha256:{}\nx-amz-date:{}\n".format(host, payload_hash, amz_date)
    signed = "host;x-amz-content-sha256;x-amz-date"
    canonical = "\n".join([method, path, query, headers, signed, payload_hash])
    scope = "{}/us-east-1/s3/aws4_request".format(date)
    to_sign = "\n".join(["AWS4-HMAC-SHA256", amz_date, scope, hashlib.sha256(canonical.encode()).hexdigest()])

    def mac(key_bytes, message):
        return hmac.new(key_bytes, message.encode(), hashlib.sha256).digest()

    signing_key = mac(mac(mac(mac(("AWS4" + cluster.rustfs_secret_key).encode(), date), "us-east-1"), "s3"), "aws4_request")
    request = urllib.request.Request("http://{}{}{}".format(host, path, "?" + query if query else ""), method=method, headers={
        "x-amz-date": amz_date, "x-amz-content-sha256": payload_hash,
        "Authorization": "AWS4-HMAC-SHA256 Credential={}/{}, SignedHeaders={}, Signature={}".format(
            cluster.rustfs_access_key, scope, signed, hmac.new(signing_key, to_sign.encode(), hashlib.sha256).hexdigest())})
    try:
        with urllib.request.urlopen(request, timeout=20) as response:
            return response.status, response.read()
    except urllib.error.HTTPError as error:
        return error.code, error.read()


def open_multipart_uploads(key):
    """`(key, upload id)` of every multipart upload the store lists for `key` (a proxy path), by a signed
    `ListMultipartUploads`. An error status fails the test."""
    bucket, _, object_key = key.lstrip("/").partition("/")
    status, body = store_request("GET", "/" + bucket, "prefix={}&uploads=".format(urllib.parse.quote(object_key, safe="-_.~")))
    assert status == 200, "ListMultipartUploads answered {}: {}".format(status, body[:300])
    uploads = []
    for upload in ElementTree.fromstring(body).iter():
        if upload.tag.rpartition("}")[2] == "Upload":
            fields = {child.tag.rpartition("}")[2]: child.text for child in upload}
            uploads.append((fields["Key"], fields["UploadId"]))
    return uploads


def arm_failed_abort(record):
    """The proxy answers the first abort of the claimed multipart upload with 503 and forwards the retry. The listing
    must show the upload now: that is the control for the listing that later shows it gone."""
    assert record["upload_id"], "the claimed body is not a part of a multipart upload: {}".format(record)
    object_key = record["key"].partition("/")[2].partition("/")[2]
    assert (object_key, record["upload_id"]) in open_multipart_uploads(record["key"]), record
    control_call(cluster.proxy_url, "/config", {"fail_abort": {"key": record["key"], "upload_id": record["upload_id"], "remaining": 1}})


def assert_abort_retried_and_gone(record):
    """The abort `DELETE` of the upload failed once (injected 503) and succeeded on retry, and the store no longer
    lists the upload."""
    def attempts():
        trace = [r for r in _stats()["abort_trace"] if r["key"] == record["key"] and r["upload_id"] == record["upload_id"]]
        # The proxy records a `DELETE` before it forwards it, so the retry's status is set a moment later.
        return trace if len(trace) >= 2 and trace[1]["status"] is not None else None

    trace = _wait_until(attempts, timeout=30, describe=lambda: _stats()["abort_trace"])
    assert [(r["injected"], r["status"]) for r in trace][0] == (True, 503), trace
    assert not trace[1]["injected"] and 200 <= trace[1]["status"] < 300, trace
    _wait_until(lambda: not open_multipart_uploads(record["key"]), timeout=30, describe=lambda: open_multipart_uploads(record["key"]))
    assert not any(upload_id == record["upload_id"] for _, upload_id in open_multipart_uploads(record["key"]))


def test_killed_insert_retries_the_multipart_abort(node_cut):
    name = "abort_insert"
    create_large_body_table(node_cut, name, "local_mp")
    insert_large_body(node_cut, name, 0, size=1 << 20)
    digest = payload_digest(node_cut, name)
    sources = part_names(node_cut, name, active_only=True)
    request_id = arm_paced_body(cluster.proxy_url, CUT_PREFIX["local_mp"], CUT_PART)
    query_id = name + "_insert"
    request = node_cut.get_query_request(
        "INSERT INTO {} SELECT 1, randomString({})".format(name, MULTIPART_BODY), query_id=query_id,
        settings={"async_insert": 0}, timeout=NO_SIGNAL_TIMEOUT_S)
    record = wait_body_gate(cluster.proxy_url, request_id, min_received=SELFTEST_GATE_BYTES)
    assert node_cut.query("SELECT count() FROM system.processes WHERE query_id = '{}'".format(query_id)).strip() == "1"
    arm_failed_abort(record)
    t_proxy = now_mono_ms(cluster.proxy_url)
    node_cut.http_query("KILL QUERY WHERE query_id = '{}' SYNC".format(query_id), timeout=STATEMENT_RETURN_S)
    release_pace(cluster.proxy_url, record)
    wait_cut(cluster.proxy_url, record, SYNC_CUT_DEADLINE_S, not_before_mono_ms=t_proxy, signal_mono_ms=t_proxy)
    assert_abort_retried_and_gone(record)
    _wait_until(lambda: request.process.poll() is not None, timeout=60)
    assert part_names(node_cut, name, active_only=True) == sources
    assert payload_digest(node_cut, name) == digest


def test_stopped_merge_retries_the_multipart_abort(node_cut):
    name = "abort_merge"
    create_large_body_table(node_cut, name, "s3_mp")
    # The merged body is over two parts of the `*_mp` disk, so it goes out as a multipart upload.
    merge, record, sources, digest = start_paced_merge(node_cut, name, "s3_mp", part_size=MULTIPART_SEED_PART, min_body=CUT_PART)
    arm_failed_abort(record)
    timed_cut(node_cut, name, record, lambda: node_cut.query("SYSTEM STOP MERGES {}".format(name)))
    assert_abort_retried_and_gone(record)
    assert part_names(node_cut, name, active_only=True) == sources
    assert payload_digest(node_cut, name) == digest


def queue_state(instance, name, result_part):
    """The one queue entry that creates `result_part`, as a dict of the columns that a failure changes."""
    rows = instance.query(
        "SELECT is_currently_executing, num_tries, num_postponed, last_exception, postpone_reason FROM system.replication_queue "
        "WHERE database = 'default' AND table = '{}' AND type = 'MERGE_PARTS' AND new_part_name = '{}' FORMAT JSONEachRow".format(
            name, result_part)).splitlines()
    assert len(rows) == 1, rows
    return json.loads(rows[0])


def test_merge_stopped_during_a_failing_read_ends_aborted(node_cut):
    """A source read that is held after its headers and then truncated fails while the merge is already stopped. The
    cancellation must win over the read error. The check that carries this is `last_exception`: it must be empty or
    the cancellation. `num_tries` unchanged is only the no-backoff half and holds with the read error too.

    What the trace does not prove: that the held `GET` is a read of this merge. The proxy is armed after the table is
    filled and its digest read, and nothing else reads that prefix then, so the first `GET` under `blobs/` after
    `SYSTEM START MERGES` can only be the merge's; the key is not mapped to a source part."""
    name = "read_order"
    create_large_body_table(node_cut, name, "local", replicated=True)
    seed_mergeable_parts(node_cut, name)
    sources = part_names(node_cut, name, active_only=True)
    digest = payload_digest(node_cut, name)
    control_call(cluster.proxy_url, "/config", {"hold_get": {"prefix": CUT_PREFIX["local"]}})
    node_cut.query("SYSTEM START MERGES {}".format(name))
    held = _wait_until(lambda: next((h for h in _stats()["held_gets"] if h["state"] == "waiting"), None), timeout=60)
    assert held["key"].startswith(CUT_PREFIX["local"]), held
    result_part = _wait_until(lambda: node_cut.query("SELECT result_part_name FROM system.merges WHERE table = '{}'".format(name)).strip(),
                              timeout=60)
    assert merges_of(node_cut, name) == 1
    before = queue_state(node_cut, name, result_part)
    assert before["is_currently_executing"] == 1, before
    node_cut.query("SYSTEM STOP MERGES {}".format(name))
    control_call(cluster.proxy_url, "/release_get", {"id": held["id"]})
    _wait_until(lambda: merges_of(node_cut, name) == 0, timeout=CUT_DEADLINE_S)
    # The entry records the outcome of the attempt when the executing flag drops.
    after = _wait_until(lambda: (lambda state: state if state["is_currently_executing"] == 0 else None)(queue_state(node_cut, name, result_part)),
                        timeout=CUT_DEADLINE_S)
    record_measurement("read_order_queue", before=before, after=after, held=held)
    assert after["last_exception"] == "" or "Cancelled merging parts" in after["last_exception"], str(after)[:400]
    assert after["num_tries"] == before["num_tries"], (before, after)
    assert part_names(node_cut, name, active_only=True) == sources
    assert payload_digest(node_cut, name) == digest


@pytest.mark.parametrize("staging", matrix(["local"], ["local", "s3"]))
def test_drop_table_cuts_the_merge_upload(node_cut, staging):
    name = "drop_" + staging
    create_large_body_table(node_cut, name, staging)
    merge, record, sources, digest = start_paced_merge(node_cut, name, staging)
    namespace = table_namespace(node_cut, name)
    timed_cut(node_cut, name, record, lambda: in_thread(lambda: node_cut.query("DROP TABLE {} SYNC".format(name))), deadline_s=SYNC_CUT_DEADLINE_S)
    assert_dropped_and_clean(node_cut, name, staging, namespace)


def test_detach_table_cuts_the_merge_upload(node_cut):
    name = "detach_replicated_local"
    create_large_body_table(node_cut, name, "local", replicated=True)
    merge, record, sources, digest = start_paced_merge(node_cut, name, "local")
    namespace = table_namespace(node_cut, name)
    timed_cut(node_cut, name, record, lambda: in_thread(lambda: node_cut.query("DETACH TABLE {} SYNC".format(name))), deadline_s=SYNC_CUT_DEADLINE_S)
    assert node_cut.query("SELECT count() FROM system.tables WHERE database = 'default' AND name = '{}'".format(name)).strip() == "0"
    node_cut.query("ATTACH TABLE {}".format(name))
    assert payload_digest(node_cut, name) == digest
    _wait_until(lambda: merge_result_active(node_cut, name, merge), timeout=180, describe=lambda: part_names(node_cut, name))
    assert payload_digest(node_cut, name) == digest
    assert_namespace_holds_only_parts(node_cut, name, "local", namespace)


@pytest.mark.parametrize("task, staging", matrix(
    [("merge", "local"), ("mutation", "s3")],
    [("merge", "local"), ("merge", "s3"), ("mutation", "local"), ("mutation", "s3")]))
def test_sigterm_during_a_background_task_upload_is_orderly(node_cut, task, staging):
    """One SIGTERM to the exact server PID while a background merge or mutation sends its paced body, with no client
    connected. The process must exit by itself within 30 s; the task finishes after the restart."""
    name = "sigterm_{}_{}".format(task, staging)
    create_large_body_table(node_cut, name, staging)
    if task == "merge":
        target, record, _, digest = start_paced_merge(node_cut, name, staging)
        expected_digest = digest
    else:
        source, target, record, digest, expected_digest = start_paced_mutation(node_cut, name, staging)
    sigterm_and_restart(node_cut, "sigterm_{}_{}".format(task, staging), record)
    if task == "merge":
        _wait_until(lambda: merge_result_active(node_cut, name, target), timeout=180, describe=lambda: part_names(node_cut, name))
        assert payload_digest(node_cut, name) == expected_digest
    else:
        _wait_until(lambda: node_cut.query("SELECT is_done FROM system.mutations WHERE table = '{}'".format(name)).strip() == "1",
                    timeout=180)
        assert part_names(node_cut, name, active_only=True) == [target]
        assert payload_digest(node_cut, name) == expected_digest


# Fetches and moves onto the pool. A fetch is a byte fetch from `node_src` (local disk, so the sender offers no relink)
# into a replica on a CAS pool; a move is a TTL move from the local volume to the CAS volume of `cas_move`. Nothing
# paces either one except the proxy.
MOVE_POLICY = {"local": "cas_move", "s3": "cas_move_s3"}
# The cold volumes do not take a part at insert (`perform_ttl_move_on_insert` 0), so rows that are already expired
# still land on the local volume and only the move task takes them away.
MOVE_TTL_S = 3
WIDE_SETTINGS = "min_bytes_for_wide_part = 0, min_rows_for_wide_part = 0, min_bytes_for_full_part_storage = 0"


def fetches_of(instance, name):
    return int(instance.query("SELECT count() FROM system.replicated_fetches WHERE database = 'default' AND table = '{}'".format(name)))


def moves_of(instance, name):
    return int(instance.query("SELECT count() FROM system.moves WHERE database = 'default' AND table = '{}'".format(name)))


def assert_cas_namespace(instance, staging, namespace, parts):
    """The table's directory on the pool lists exactly `parts` (the part refs, in any state) and nothing else, so no
    `tmp-fetch_` ref is left; `detached/` and `moving/` are empty and the pool has no dangling blob. A call with the
    part present is the positive control of the listing."""
    disk = CUT_DISK[staging]
    entries = list_disk_dir(instance, disk, namespace)
    listed = sorted(set(entries) - {"detached", "moving", "format_version.txt"})
    assert listed == sorted(parts), ("the table namespace lists other entries than the parts", listed, entries)
    for sub in ("detached", "moving"):
        assert list_disk_dir(instance, disk, namespace + sub) == [], sub
    assert missing_objects(fsck(instance, disk)) == 0


def start_paced_fetch(source, receiver, name, staging, size=CUT_BODY, rate_bytes_per_s=DEFAULT_RATE_BYTES_PER_S,
                      *, pause_after_bytes=None):
    """A replica on the `staging` pool of `receiver` with fetches stopped, one large part inserted on `source`, the
    proxy armed and fetches started. The caller must resume a paused PUT even if the visibility check fails."""
    ddl = ("CREATE TABLE {} (id UInt64, payload String CODEC(NONE)) ENGINE = ReplicatedMergeTree('/clickhouse/tables/{}', "
           "'{{replica}}') ORDER BY id SETTINGS {}")
    source.query(ddl.format(name, name, WIDE_SETTINGS))
    receiver.query(ddl.format(name, name, WIDE_SETTINGS + ", storage_policy = '{}'".format(CUT_POLICY[staging])))
    receiver.query("SYSTEM STOP FETCHES {}".format(name))
    insert_large_body(source, name, 1, size=size)
    (part,) = part_names(source, name, active_only=True)
    digest = payload_digest(source, name)
    request_id = arm_paced_body(cluster.proxy_url, CUT_PREFIX[staging], CUT_MIN_BODY, rate_bytes_per_s,
                                pause_after_bytes=pause_after_bytes)
    receiver.query("SYSTEM START FETCHES {}".format(name))
    if pause_after_bytes is not None:
        return part, wait_body_paused(cluster.proxy_url, request_id, pause_after_bytes), digest
    _wait_until(lambda: fetches_of(receiver, name) == 1, timeout=60, describe=lambda: part_names(receiver, name))
    record = wait_body_gate(cluster.proxy_url, request_id)
    assert fetches_of(receiver, name) == 1
    return part, record, digest


def assert_fetch_completes(source, receiver, name, staging, part, digest):
    _wait_until(lambda: part_names(receiver, name, active_only=True) == [part], timeout=120,
                describe=lambda: part_names(receiver, name))
    assert payload_digest(receiver, name) == digest
    assert payload_digest(source, name) == digest
    assert_cas_namespace(receiver, staging, table_namespace(receiver, name), [part])


@pytest.mark.parametrize("staging", matrix(["s3"], ["local", "s3"]))
def test_fetch_without_a_stop_completes_paced(node_cut, node_src, staging):
    """No-signal control of a fetch: the paced body is neither cut nor timed out and the part arrives whole."""
    name = "ctl_fetch_" + staging
    part, record, digest = start_paced_fetch(
        node_src, node_cut, name, staging, size=CONTROL_BODY, rate_bytes_per_s=CONTROL_RATE, pause_after_bytes=CONTROL_PAUSE)
    # Keep the PUT incomplete throughout the listing, including the time to start clickhouse disks.
    with resume_paced_on_exit(cluster.proxy_url, record):
        assert fetches_of(node_cut, name) == 1
        in_flight = list_disk_dir(node_cut, CUT_DISK[staging], table_namespace(node_cut, name))
        # Even an empty table has `format_version.txt`, so a missing directory must fail this check.
        # A part appears only once its ref is published. Neither `tmp-fetch_*` nor the final name should appear yet.
        assert in_flight == ["format_version.txt"], in_flight
    wait_complete(cluster.proxy_url, record, NO_SIGNAL_TIMEOUT_S)
    wait_upstream_ok(cluster.proxy_url, record, NO_SIGNAL_TIMEOUT_S)
    assert_fetch_completes(node_src, node_cut, name, staging, part, digest)


FETCH_LIMIT_BODY = 6 << 20
FETCH_LIMIT = 1 << 20
# The throttler lets one second of the limit through at once, and the bound keeps a margin under the rest.
FETCH_LIMIT_MIN_S = 0.8 * (FETCH_LIMIT_BODY - FETCH_LIMIT) / FETCH_LIMIT


def timed_byte_fetch(source, receiver, name, staging, source_settings="", receiver_settings=""):
    """One `FETCH_LIMIT_BODY` part fetched as bytes into the `staging` pool of `receiver`, not paced by the proxy.
    Returns the seconds the fetch took by the receiver's `system.part_log`, so the time of the client, of the
    replication queue and of the polling here is not in it."""
    ddl = ("CREATE TABLE {} (id UInt64, payload String CODEC(NONE)) ENGINE = ReplicatedMergeTree('/clickhouse/tables/{}', "
           "'{{replica}}') ORDER BY id SETTINGS {}")
    source.query(ddl.format(name, name, WIDE_SETTINGS + source_settings))
    receiver.query(ddl.format(name, name, WIDE_SETTINGS + ", storage_policy = '{}'".format(CUT_POLICY[staging])
                              + receiver_settings))
    receiver.query("SYSTEM STOP FETCHES {}".format(name))
    insert_large_body(source, name, 1, size=FETCH_LIMIT_BODY)
    part = part_names(source, name, active_only=True)[0]
    digest = payload_digest(source, name)
    receiver.query("SYSTEM START FETCHES {}".format(name))
    _wait_until(lambda: part_names(receiver, name, active_only=True) == [part], timeout=60,
                describe=lambda: part_names(receiver, name))
    assert payload_digest(receiver, name) == digest
    assert_cas_namespace(receiver, staging, table_namespace(receiver, name), [part])
    receiver.query("SYSTEM FLUSH LOGS part_log")
    durations = receiver.query(
        "SELECT duration_ms FROM system.part_log WHERE table_uuid = '{}' "
        "AND event_type = 'DownloadPart' AND part_name = '{}' AND error = 0".format(_table_uuid(receiver, name), part)).split()
    assert len(durations) == 1, durations
    return int(durations[0]) / 1000.0


@pytest.mark.parametrize("limit, staging", matrix(
    [("fetches", "local"), ("sends", "s3")],
    [("fetches", "local"), ("fetches", "s3"), ("sends", "local"), ("sends", "s3")]))
def test_replication_bandwidth_limit_paces_a_byte_fetch(node_cut, node_src, limit, staging):
    """`max_replicated_fetches_network_bandwidth` of the receiving table and `max_replicated_sends_network_bandwidth`
    of the sending one pace a byte fetch into a CAS pool. The same fetch without the limit is the control."""
    name = "limit_{}_{}".format(limit, staging)
    setting = ", max_replicated_{}_network_bandwidth = {}".format(limit, FETCH_LIMIT)
    free_s = timed_byte_fetch(node_src, node_cut, name + "_free", staging)
    limited_s = timed_byte_fetch(
        node_src, node_cut, name, staging,
        source_settings=setting if limit == "sends" else "", receiver_settings=setting if limit == "fetches" else "")
    record_measurement(name, free_s=round(free_s, 1), limited_s=round(limited_s, 1))
    assert free_s < FETCH_LIMIT_MIN_S, "the control fetch is as slow as a paced one"
    assert limited_s >= FETCH_LIMIT_MIN_S


@pytest.mark.parametrize("staging", ["local", "s3"])
def test_stop_fetches_cuts_the_fetch_upload(node_cut, node_src, staging):
    name = "stop_fetch_" + staging
    part, record, digest = start_paced_fetch(node_src, node_cut, name, staging)
    timed_cut(node_cut, name, record, lambda: node_cut.query("SYSTEM STOP FETCHES {}".format(name)), rows=fetches_of)
    # While the stop holds: no fetch starts and no part appears.
    assert_quiet(node_cut, name, fetches_of)
    assert part_names(node_cut, name) == []
    assert part_names(node_src, name, active_only=True) == [part]
    assert payload_digest(node_src, name) == digest
    namespace = table_namespace(node_cut, name)
    assert_cas_namespace(node_cut, staging, namespace, [])
    node_cut.query("SYSTEM START FETCHES {}".format(name))
    assert_fetch_completes(node_src, node_cut, name, staging, part, digest)


@pytest.mark.parametrize("staging", matrix(["local"], ["local", "s3"]))
def test_drop_table_cuts_the_fetch_upload(node_cut, node_src, staging):
    name = "drop_fetch_" + staging
    part, record, digest = start_paced_fetch(node_src, node_cut, name, staging)
    namespace = table_namespace(node_cut, name)
    timed_cut(node_cut, name, record, lambda: in_thread(lambda: node_cut.query("DROP TABLE {} SYNC".format(name))), rows=fetches_of, deadline_s=SYNC_CUT_DEADLINE_S)
    assert_dropped_and_clean(node_cut, name, staging, namespace)
    assert part_names(node_src, name, active_only=True) == [part]
    assert payload_digest(node_src, name) == digest


def assert_dropped_and_clean(instance, name, staging, namespace):
    """The table is gone, the pool has no dangling blob and the table's namespace on it is absent or empty."""
    assert instance.query("SELECT count() FROM system.tables WHERE database = 'default' AND name = '{}'".format(name)).strip() == "0"
    assert missing_objects(fsck(instance, CUT_DISK[staging])) == 0
    entries = list_disk_dir_or_absent(instance, CUT_DISK[staging], namespace)
    record_measurement("drop_" + name + "_namespace_after", entries=entries)
    assert entries in (None, []), "the dropped table's namespace still lists {}".format(entries)


def seed_ttl_move(instance, name, staging, size=CUT_BODY):
    """A table whose one large part sits on the local volume with its move TTL expired and moves stopped, so that
    `SYSTEM START MOVES` is what starts the move."""
    instance.query(
        "CREATE TABLE {} (id UInt64, payload String CODEC(NONE), d DateTime) ENGINE = MergeTree ORDER BY id "
        "TTL d + toIntervalSecond({}) TO VOLUME 'cold' SETTINGS storage_policy = '{}', {}".format(
            name, MOVE_TTL_S, MOVE_POLICY[staging], WIDE_SETTINGS))
    instance.query("SYSTEM STOP MOVES {}".format(name))
    instance.query("INSERT INTO {} SELECT 1, randomString({}), now() - toIntervalHour(1)".format(name, size),
                   settings={"async_insert": 0}, timeout=120)
    assert part_disks(instance, name) == ["default"]


def part_disks(instance, name):
    return instance.query("SELECT disk_name FROM system.parts WHERE database = 'default' AND table = '{}' AND active".format(name)).split()


def start_paced_move(instance, name, staging, size=CUT_BODY, rate_bytes_per_s=DEFAULT_RATE_BYTES_PER_S, min_left_s=5,
                     *, pause_after_bytes=None):
    """Returns the part name, the gate record and the data digest of a move that is going out at the gate, or paused
    at `pause_after_bytes` (the caller must resume it)."""
    seed_ttl_move(instance, name, staging, size=size)
    part = part_names(instance, name, active_only=True)[0]
    digest = payload_digest(instance, name)
    request_id = arm_paced_body(cluster.proxy_url, CUT_PREFIX[staging], CUT_MIN_BODY, rate_bytes_per_s,
                                pause_after_bytes=pause_after_bytes)
    instance.query("SYSTEM START MOVES {}".format(name))
    _wait_until(lambda: moves_of(instance, name) == 1, timeout=60, describe=lambda: part_disks(instance, name))
    if pause_after_bytes is None:
        record = wait_body_gate(cluster.proxy_url, request_id, min_left_s=min_left_s)
    else:
        record = wait_body_paused(cluster.proxy_url, request_id, pause_after_bytes)
    assert moves_of(instance, name) == 1
    return part, record, digest


def assert_move_completes(instance, name, staging, part, digest):
    _wait_until(lambda: part_disks(instance, name) == [CUT_DISK[staging]], timeout=120, describe=lambda: part_disks(instance, name))
    assert part_names(instance, name, active_only=True) == [part]
    assert payload_digest(instance, name) == digest
    assert_cas_namespace(instance, staging, table_namespace(instance, name), [part])


@pytest.mark.parametrize("staging", matrix(["s3"], ["local", "s3"]))
def test_move_without_a_stop_completes_paced(node_cut, staging):
    """No-signal control of a policy move: the paced body is neither cut nor timed out and the part is on the pool."""
    name = "ctl_move_" + staging
    part, record, digest = start_paced_move(
        node_cut, name, staging, size=CONTROL_BODY, rate_bytes_per_s=CONTROL_RATE, pause_after_bytes=CONTROL_PAUSE)
    with resume_paced_on_exit(cluster.proxy_url, record):
        assert moves_of(node_cut, name) == 1
    wait_complete(cluster.proxy_url, record, NO_SIGNAL_TIMEOUT_S)
    wait_upstream_ok(cluster.proxy_url, record, NO_SIGNAL_TIMEOUT_S)
    assert_move_completes(node_cut, name, staging, part, digest)


@pytest.mark.parametrize("staging", ["local", "s3"])
def test_stop_moves_cuts_the_move_upload(node_cut, staging):
    name = "stop_move_" + staging
    part, record, digest = start_paced_move(node_cut, name, staging)
    timed_cut(node_cut, name, record, lambda: node_cut.query("SYSTEM STOP MOVES {}".format(name)), rows=moves_of)
    assert_quiet(node_cut, name, moves_of)
    assert part_disks(node_cut, name) == ["default"]
    assert part_names(node_cut, name, active_only=True) == [part]
    assert payload_digest(node_cut, name) == digest
    assert_cas_namespace(node_cut, staging, table_namespace(node_cut, name), [])
    # The TTL rule selects the part again once moves are allowed.
    node_cut.query("SYSTEM START MOVES {}".format(name))
    assert_move_completes(node_cut, name, staging, part, digest)


@pytest.mark.parametrize("staging", matrix(["s3"], ["local", "s3"]))
def test_drop_table_cuts_the_move_upload(node_cut, staging):
    name = "drop_move_" + staging
    part, record, digest = start_paced_move(node_cut, name, staging)
    namespace = table_namespace(node_cut, name)
    timed_cut(node_cut, name, record, lambda: in_thread(lambda: node_cut.query("DROP TABLE {} SYNC".format(name))), rows=moves_of, deadline_s=SYNC_CUT_DEADLINE_S)
    assert_dropped_and_clean(node_cut, name, staging, namespace)


def sigterm_and_restart(instance, case, record):
    """`sigterm_orderly` while the claimed body `record` is going out, with no client connected. The pace is released
    after the exit: the dead process closed the connection whatever the product did, so this checks that the body did
    not complete, not how fast it was cut. The server is started again before the function returns."""
    t_proxy = now_mono_ms(cluster.proxy_url)

    def body_did_not_complete(exited):
        release_pace(cluster.proxy_url, record)
        wait_cut(cluster.proxy_url, record, CUT_DEADLINE_S, not_before_mono_ms=t_proxy)
        ended = record_of(cluster.proxy_url, record)
        record_measurement(case, exit_s=round(exited, 1), cut_s=round((ended["t_ended_mono_ms"] - t_proxy) / 1000.0, 1),
                           outcome=ended["outcome"])

    try:
        sigterm_orderly(instance, after_exit=body_did_not_complete)
    finally:
        instance.start_clickhouse()


@pytest.mark.parametrize("staging", matrix(["local"], ["local", "s3"]))
def test_sigterm_during_a_fetch_upload_is_orderly(node_cut, node_src, staging):
    """The fetch is a queue entry, so it runs again after the restart and the part arrives whole."""
    name = "sigterm_fetch_" + staging
    part, record, digest = start_paced_fetch(node_src, node_cut, name, staging)
    sigterm_and_restart(node_cut, "sigterm_fetch_" + staging, record)
    assert_fetch_completes(node_src, node_cut, name, staging, part, digest)


@pytest.mark.parametrize("staging", matrix(["s3"], ["local", "s3"]))
def test_sigterm_during_a_move_upload_is_orderly(node_cut, staging):
    """The expired TTL selects the part again after the restart, and it ends on the pool."""
    name = "sigterm_move_" + staging
    part, record, digest = start_paced_move(node_cut, name, staging)
    sigterm_and_restart(node_cut, "sigterm_move_" + staging, record)
    assert_move_completes(node_cut, name, staging, part, digest)


def record_log_anomalies(instance, case, first_line):
    """Records the distinct `<Error>` and `<Fatal>` messages and every `LOGICAL_ERROR` that `instance` logged since
    `first_line`, for the reader of a run: a passed test can still log them."""
    lines = instance.exec_in_container(
        ["bash", "-c", "tail -n +{} /var/log/clickhouse-server/clickhouse-server.log | grep -a '<Error>\\|<Fatal>\\|LOGICAL_ERROR' || true".format(first_line)])
    distinct = {}
    for line in lines.splitlines():
        # Drop the timestamp, thread and query id: what is left is the logger and the message.
        key = re.sub(r"^\S+ \S+ \[ \d+ \] \{[^}]*\} ", "", line)[:300]
        distinct[key] = distinct.get(key, 0) + 1
    if distinct:
        record_measurement("log_anomalies:" + case, messages=sorted(distinct.items(), key=lambda kv: -kv[1])[:20])

