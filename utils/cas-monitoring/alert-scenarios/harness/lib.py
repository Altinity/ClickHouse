"""Operations on a single isolated CAS pool. Each scenario runs in its own process."""

import concurrent.futures
import json
import subprocess
import time
import urllib.error
import urllib.parse
import urllib.request

SERVERS = ("ch1", "ch2", "ch3")
slot = 0
client = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def http(port, path, data=None, timeout=5):
    url = f"http://127.0.0.1:{24200 + 5 * slot + port}{path}"
    with client.open(url, data=data, timeout=timeout) as response:
        return response.read().decode()


def sql(server, query, timeout=60, expected_error=None):
    try:
        result = http(1 + SERVERS.index(server), "/?wait_end_of_query=1", query.encode(), timeout)
    except urllib.error.HTTPError as error:
        detail = error.read().decode()[:500]
        if expected_error and expected_error in detail and "DB::Exception" in detail:
            return detail
        raise RuntimeError(f"{server}: {detail}") from error
    if expected_error:
        raise RuntimeError(f"{query} unexpectedly succeeded")
    return result


def query(expr):
    return json.loads(http(4, "/api/v1/query?" + urllib.parse.urlencode({"query": expr})))["data"]["result"]


def instances(expr):
    return {row["metric"]["instance"] for row in query(expr)}


def leader():
    (current,) = instances("ClickHouseAsyncMetrics_CASGCIsLeader_cas == 1")
    return current


def follower():
    current = leader()
    return next(s for s in SERVERS if s != current)


def choose_member():
    # Keep ch1 available for membership queries and writes to the test table.
    current = leader()
    victim = next(s for s in ("ch2", "ch3") if s != current)
    return victim, "node" + victim[-1]


def wait_for_member(member, state):
    statement = f"SELECT state FROM system.cas_pool_members WHERE server_root_id = '{member}'"
    while sql("ch1", statement).strip() != state:
        time.sleep(2)


def alerts():
    active = set()
    firing = set()
    for alert in json.loads(http(4, "/api/v1/alerts"))["data"]["alerts"]:
        name = alert["labels"]["alertname"]
        active.add(name)
        if alert["state"] == "firing":
            firing.add(name)
    return active, firing


def proxy(mode, methods, path, exclude=None, delay_s=None):
    config = dict(mode=mode, methods=methods, path=path, exclude=exclude)
    if delay_s is not None:
        config["delay_s"] = delay_s
    http(5, "/config", json.dumps(config).encode())


def proxy_hits():
    return json.loads(http(5, "/stats"))["hits"]


def reset():
    stats = json.loads(http(5, "/stats"))
    http(5, "/config", b"{}")
    if not stats["hits"]:
        raise RuntimeError(f"no requests matched {stats['fault']}")


def docker(action, service, *args):
    prefix = f"w{slot}-" if slot else ""
    command = ["docker", action, f"casalert-{prefix}{service}", *args]
    return subprocess.check_output(command, text=True, timeout=60)


def mc(*args):
    return docker("exec", "mc", "/usr/bin/mc", *args)


def gc(action):
    for server in SERVERS:
        sql(server, f"SYSTEM CAS GC {action} cas")


def seed():
    sql("ch1", "CREATE TABLE t (id UInt64, payload String) ENGINE=MergeTree ORDER BY id SETTINGS storage_policy='cas'")
    insert()


def backlog(tables, inserts):
    """Insert many small parts, so one GC round has a long list of ref-log changes to read."""

    def fill(i):
        sql(
            "ch1",
            f"CREATE TABLE b{i} (id UInt64, payload String) ENGINE=MergeTree ORDER BY id SETTINGS storage_policy='cas'",
        )
        for _ in range(inserts):
            sql("ch1", f"INSERT INTO b{i} SELECT number, randomPrintableASCII(300) FROM numbers(300)")

    with concurrent.futures.ThreadPoolExecutor(8) as pool:
        list(pool.map(fill, range(tables)))


def insert(expected_error=None):
    return sql(
        "ch1", "INSERT INTO t SELECT number, randomPrintableASCII(300) FROM numbers(300)", expected_error=expected_error
    )


def fsck():
    return sql("ch1", "SYSTEM CAS FSCK cas", timeout=90).split("\t")[1]


def clean_scan():
    status = fsck()
    if status != "Ok":
        raise RuntimeError(f"FSCK returned {status}")


def remove_object(prefix):
    location = f"store/test/pool/{prefix}/"
    (key,) = mc("find", location).splitlines()
    if not key.startswith(location):
        raise ValueError(f"unexpected key {key}")
    mc("cp", key, "/saved-object")
    mc("rm", key)
    return key


def restore_object(key):
    mc("cp", "/saved-object", key)
    clean_scan()
