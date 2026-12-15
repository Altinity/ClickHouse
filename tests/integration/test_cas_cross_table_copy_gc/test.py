"""
Statements that copy parts between tables without reading the data, run while GC rounds are running.

Every test re-inserts content that was just dropped (so its blobs carry GC rows), runs one statement
that adds a reference in another table and removes the source, and keeps GC rounds going from a
background thread. The value of a test is its oracle at the end, not a guaranteed interleaving:

* every surviving table reads back the recorded `count()` and `sum(cityHash64(*))`;
* `CHECK TABLE` passes;
* `SYSTEM CAS FSCK` and `clickhouse disks ... cas-fsck` report no dangling reference or other hard finding;
* the server logs, from the start of the test's workload, hold no `LOGICAL_ERROR`, `CORRUPTED_DATA` or missing blob.

The expected value is computed from the generating query alone, without any CAS table, and both the source and
the destination are compared to it.

A statement may legally fail with `NO_REPLICA_HAS_PART` when its source cannot be confirmed. It is retried a
bounded number of times and the refusals are counted; a statement that succeeded must leave every row readable.
That retry path was never taken in any recorded run, so it is not exercised.

`test_fetch_paused_before_confirm_then_source_dropped` is the only test that places an event at a chosen
point: it parks the receiver of a fetch before the confirm, drops the source and runs GC rounds on the source.

`test_gc_rebuild_round_on_two_servers` runs `SYSTEM CAS GC REBUILD FORCE` on the shared pool while one server inserts.
"""

import json
import re
import shlex
import threading
import time

import pytest

from helpers.cluster import ClickHouseCluster

cluster = ClickHouseCluster(__file__)

POLICY = "cas_shared"
DISK = "disk_cas_shared"
RO_DISK = "disk_cas_ro"

ROWS = 20000
MAX_ITERATIONS = 50
LOOP_SECONDS = 60
RETRIES = 5
DRAIN_MAX_ROUNDS = 200
DRAIN_QUIET_ROUNDS = 2

SCHEMA = (
    "(p UInt8, id UInt64, v UInt64, s String) ENGINE = MergeTree PARTITION BY p ORDER BY id "
    "SETTINGS storage_policy = '{}'".format(POLICY)
)

# Fields of the `SYSTEM CAS GC RUN` row that count as work done by a round.
GC_WORK_FIELDS = (
    "blobs_deleted",
    "manifests_deleted",
    "blobs_condemned",
    "blobs_scheduled_for_deletion",
    "blob_deletes_answered",
    "blobs_in_pipeline",
)

# The hard findings of `SYSTEM CAS FSCK`: every term of the report's `clean` that the row carries.
FSCK_HARD_FINDINGS = (
    "dangling",
    "stale_edge",
    "corrupted_runs",
    "chain_broken",
    "lifeless_keys",
    "intent_malformed",
    "intent_unread",
    "pending_without_intent",
)

BAD_LOG_PATTERN = r"LOGICAL_ERROR|Logical error|CORRUPTED_DATA|[Bb]lob.* is missing|is missing.*[Bb]lob"

_seed_counter = [1000]
_seed_lock = threading.Lock()


def next_seed():
    with _seed_lock:
        _seed_counter[0] += 1
        return _seed_counter[0]


@pytest.fixture(scope="module", autouse=True)
def start_cluster():
    cluster.add_instance(
        "node1",
        main_configs=["configs/storage_conf.xml", "configs/server_root_id_node1.xml"],
        macros={"replica": "node1"},
        with_rustfs=True,
        with_zookeeper=True,
        stay_alive=True,
    )
    cluster.add_instance(
        "node2",
        main_configs=["configs/storage_conf.xml", "configs/server_root_id_node2.xml"],
        macros={"replica": "node2"},
        with_rustfs=True,
        with_zookeeper=True,
        stay_alive=True,
    )
    try:
        cluster.start()
        yield cluster
    finally:
        cluster.shutdown()


def content(seed, p=1):
    return (
        "SELECT {p}, number, cityHash64(number, {seed}), toString(cityHash64(number, {seed}, 7)) "
        "FROM numbers({rows})".format(p=p, seed=seed, rows=ROWS)
    )


def expected_digest(seed, p=1):
    """`(count, sum(cityHash64(*)))` of the generated rows, computed without any table."""
    out = cluster.instances["node1"].query(
        "SELECT count(), sum(cityHash64(*)) FROM ({})".format(content(seed, p))
    ).strip()
    count, total = out.split("\t")
    return int(count), int(total)


def digest(node, table):
    out = node.query("SELECT count(), sum(cityHash64(*)) FROM {}".format(table)).strip()
    count, total = out.split("\t")
    return int(count), int(total)


def gc_round(node):
    """One synchronous round on the shared pool; returns the result row as a dict."""
    out = node.query("SYSTEM CAS GC RUN {}".format(DISK), settings={"default_format": "JSONEachRow"}).strip()
    return json.loads(out)


def gc_rounds(nodes, count):
    for _ in range(count):
        for node in nodes:
            gc_round(node)


class GcLoop(threading.Thread):
    """Runs rounds on every node until stopped, like a background scheduler with a short period."""

    def __init__(self, nodes):
        super().__init__(daemon=True)
        self.nodes = nodes
        self.stopping = threading.Event()
        self.rounds = 0
        self.errors = []

    def run(self):
        while not self.stopping.is_set():
            for node in self.nodes:
                try:
                    gc_round(node)
                    self.rounds += 1
                except Exception as e:  # a failed round is recorded, the test oracle decides
                    self.errors.append(str(e)[:300])
            self.stopping.wait(0.05)

    def finish(self):
        self.stopping.set()
        self.join(120)
        assert not self.is_alive(), "the GC loop did not stop"


def drain_gc(nodes):
    """Rounds on every node until the leader reports no work twice in a row; returns the rounds run.

    The background scheduler is paused meanwhile. Manual and scheduled rounds share one deferral counter and
    the ninth round folds. When the scheduler's period is a little shorter than this loop's, the scheduler
    wins every fold and every manual round here reports `TooFewChanges`: the drain never sees a quiet round.
    """
    for node in nodes:
        node.query("SYSTEM CAS GC STOP {}".format(DISK))
    try:
        quiet = 0
        for rounds in range(1, DRAIN_MAX_ROUNDS + 1):
            for node in nodes:
                row = gc_round(node)
                if row["status"] != "Ok":
                    continue
                if sum(int(row[f]) for f in GC_WORK_FIELDS) == 0:
                    quiet += 1
                else:
                    quiet = 0
                if quiet >= DRAIN_QUIET_ROUNDS:
                    return rounds
        raise AssertionError("GC did not drain in {} rounds".format(DRAIN_MAX_ROUNDS))
    finally:
        for node in nodes:
            node.query("SYSTEM CAS GC START {}".format(DISK))


class Stats:
    def __init__(self, label):
        self.label = label
        self.iterations = 0
        self.succeeded = 0
        self.refused = 0
        self.gave_up = 0

    def __str__(self):
        return "{}: iterations={} statements_succeeded={} refused_and_retried={} gave_up_after_retries={}".format(
            self.label, self.iterations, self.succeeded, self.refused, self.gave_up
        )


def run_statement(node, sql, stats, undo=None):
    """Runs a statement, retrying a bounded number of times while it is refused with NO_REPLICA_HAS_PART."""
    for _ in range(RETRIES + 1):
        try:
            node.query(sql)
            stats.succeeded += 1
            return True
        except Exception as e:
            err = str(e)
        if "NO_REPLICA_HAS_PART" not in err and "Code: 234" not in err:
            raise AssertionError("{} failed with an unexpected error: {}".format(sql, err))
        stats.refused += 1
        if undo:
            undo()
    stats.gave_up += 1
    return False


def condemn_content(nodes, seed, rounds):
    """Insert content, drop it and let `rounds` GC rounds see it, so a re-insert meets blobs with GC rows."""
    node = nodes[0]
    node.query("CREATE TABLE w_{} {}".format(seed, SCHEMA))
    node.query("INSERT INTO w_{} {}".format(seed, content(seed)))
    node.query("DROP TABLE w_{} SYNC".format(seed))
    gc_rounds(nodes, rounds)


SERVER_LOG = "/var/log/clickhouse-server/clickhouse-server.log"


def log_offsets(nodes):
    """Current byte size of every node's server log: the start of what a test's workload may be blamed for."""
    return {
        node.name: int(node.exec_in_container(["bash", "-c", "stat -c %s {}".format(SERVER_LOG)]).strip())
        for node in nodes
    }


def pool_check(nodes, offsets):
    """The pool-level oracle: fsck through SQL and through the offline tool, and the server logs since `offsets`."""
    for node in nodes:
        row = json.loads(node.query("SYSTEM CAS FSCK {}".format(DISK), settings={"default_format": "JSONEachRow"}).strip())
        bad = {k: row[k] for k in FSCK_HARD_FINDINGS if int(row[k]) != 0}
        assert not bad, "SYSTEM CAS FSCK on {} has hard findings: {}".format(node.name, bad)

        offline = node.exec_in_container(
            [
                "bash",
                "-c",
                "/usr/bin/clickhouse disks -C /etc/clickhouse-server/config.xml "
                "--disk {} --save-logs --query {}".format(RO_DISK, shlex.quote("cas-fsck")),
            ]
        )
        dangling = re.search(r"dangling=(\d+)", offline)
        assert dangling, "no `dangling=` in the offline cas-fsck output: {}".format(offline)
        assert int(dangling.group(1)) == 0, offline

        size = int(node.exec_in_container(["bash", "-c", "stat -c %s {}".format(SERVER_LOG)]).strip())
        assert size >= offsets[node.name], "the server log of {} was rotated during the test".format(node.name)
        found = node.exec_in_container(
            [
                "bash",
                "-c",
                "tail -c +{} {} | grep -a -E {} | head -20 || true".format(
                    offsets[node.name] + 1, SERVER_LOG, shlex.quote(BAD_LOG_PATTERN)
                ),
            ]
        )
        assert not found.strip(), "server log of {} holds bad lines:\n{}".format(node.name, found)


def finish(nodes, survivors, stats, gc_loop, offsets):
    """The oracle after the workload: drain GC, re-read every survivor, check the pool, drop everything."""
    gc_loop.finish()
    rounds = drain_gc(nodes)
    wrong = []
    for node, table, expected in survivors:
        if digest(node, table) != expected:
            wrong.append((table, expected, digest(node, table)))
        check = node.query("CHECK TABLE {}".format(table), settings={"check_query_single_value_result": 1}).strip()
        if check != "1":
            wrong.append((table, "CHECK TABLE", check))
    assert not wrong, "tables that read back differently after the workload: {}".format(wrong)
    pool_check(nodes, offsets)
    for node, table, _ in survivors:
        node.query("DROP TABLE IF EXISTS {} SYNC".format(table))
    drain_gc(nodes)
    pool_check(nodes, offsets)
    print(
        "{} survivors_checked={} background_rounds={} background_round_errors={} drain_rounds={}".format(
            stats, len(survivors), gc_loop.rounds, len(gc_loop.errors), rounds
        )
    )
    assert stats.iterations > 0
    # Half of the iterations the test reached: refusals are legal but must stay the exception.
    minimum = max(1, stats.iterations // 2)
    assert stats.succeeded >= minimum, "only {} statements succeeded in {} iterations".format(
        stats.succeeded, stats.iterations
    )
    assert not gc_loop.errors, gc_loop.errors[:3]


def run_workload(label, iteration):
    """Calls `iteration(i, stats, survivors)` for up to MAX_ITERATIONS or LOOP_SECONDS, under a GC loop."""
    nodes = [cluster.instances["node1"], cluster.instances["node2"]]
    stats = Stats(label)
    survivors = []
    offsets = log_offsets(nodes)
    gc_loop = GcLoop(nodes)
    gc_loop.start()
    deadline = time.time() + LOOP_SECONDS
    try:
        for i in range(MAX_ITERATIONS):
            if time.time() > deadline:
                break
            iteration(nodes, i, stats, survivors)
            stats.iterations += 1
    except BaseException:
        gc_loop.stopping.set()
        raise
    finish(nodes, survivors, stats, gc_loop, offsets)


def offset_rounds(i):
    """Different offsets between the re-insert and the statement: 0 to 5 synchronous rounds."""
    return i % 6


def new_pair(node, seed, dst_rows_seed=None):
    src, dst = "src_{}".format(seed), "dst_{}".format(seed)
    node.query("CREATE TABLE {} {}".format(src, SCHEMA))
    node.query("CREATE TABLE {} {}".format(dst, SCHEMA))
    node.query("INSERT INTO {} {}".format(src, content(seed)))
    if dst_rows_seed is not None:
        node.query("INSERT INTO {} {}".format(dst, content(dst_rows_seed)))
    return src, dst


def copy_iteration(statement, preload_destination=False):
    def iteration(nodes, i, stats, survivors):
        node = nodes[0]
        seed = next_seed()
        condemn_content(nodes, seed, offset_rounds(i))
        dst_seed = next_seed() if preload_destination else None
        src, dst = new_pair(node, seed, dst_seed)
        expected = expected_digest(seed)
        assert digest(node, src) == expected, "the insert into the source wrote different rows"
        gc_rounds(nodes, offset_rounds(i + 1))
        done = run_statement(node, statement.format(src=src, dst=dst), stats)
        if done:
            node.query("DROP TABLE {} SYNC".format(src))
            assert digest(node, dst) == expected, "{} lost data".format(statement.format(src=src, dst=dst))
            survivors.append((node, dst, expected))
        else:
            assert digest(node, src) == expected, "the source lost data after a refused statement"
            node.query("DROP TABLE {} SYNC".format(src))
            node.query("DROP TABLE {} SYNC".format(dst))

    return iteration


def test_move_partition_to_table():
    run_workload("MOVE PARTITION TO TABLE", copy_iteration("ALTER TABLE {src} MOVE PARTITION 1 TO TABLE {dst}"))


def test_attach_partition_from_then_drop_source():
    run_workload("ATTACH PARTITION FROM + DROP source", copy_iteration("ALTER TABLE {dst} ATTACH PARTITION 1 FROM {src}"))


def test_replace_partition_from_then_drop_source():
    run_workload(
        "REPLACE PARTITION FROM + DROP source",
        copy_iteration("ALTER TABLE {dst} REPLACE PARTITION 1 FROM {src}", preload_destination=True),
    )


def test_clone_as_then_drop_source():
    def iteration(nodes, i, stats, survivors):
        node = nodes[0]
        seed = next_seed()
        condemn_content(nodes, seed, offset_rounds(i))
        src = "src_{}".format(seed)
        dst = "dst_{}".format(seed)
        node.query("CREATE TABLE {} {}".format(src, SCHEMA))
        node.query("INSERT INTO {} {}".format(src, content(seed)))
        expected = expected_digest(seed)
        assert digest(node, src) == expected, "the insert into the source wrote different rows"
        gc_rounds(nodes, offset_rounds(i + 1))
        done = run_statement(
            node,
            "CREATE TABLE {} CLONE AS {}".format(dst, src),
            stats,
            undo=lambda: node.query("DROP TABLE IF EXISTS {} SYNC".format(dst)),
        )
        if done:
            node.query("DROP TABLE {} SYNC".format(src))
            assert digest(node, dst) == expected, "CLONE AS then DROP of the source lost data"
            survivors.append((node, dst, expected))
        else:
            assert digest(node, src) == expected, "the source lost data after a refused CLONE AS"
            node.query("DROP TABLE {} SYNC".format(src))

    run_workload("CREATE TABLE ... CLONE AS + DROP source", iteration)


def test_rename_table_changing_the_namespace():
    node1 = cluster.instances["node1"]
    node1.query(
        "CREATE DATABASE IF NOT EXISTS ord ENGINE = Ordinary", settings={"allow_deprecated_database_ordinary": 1}
    )

    def iteration(nodes, i, stats, survivors):
        node = nodes[0]
        seed = next_seed()
        condemn_content(nodes, seed, offset_rounds(i))
        src, dst = "ord.src_{}".format(seed), "ord.dst_{}".format(seed)
        node.query("CREATE TABLE {} {}".format(src, SCHEMA))
        node.query("INSERT INTO {} {}".format(src, content(seed)))
        expected = expected_digest(seed)
        assert digest(node, src) == expected, "the insert into the source wrote different rows"
        gc_rounds(nodes, offset_rounds(i + 1))
        # A refused rename is retried as the same statement: the move is re-drivable.
        done = run_statement(node, "RENAME TABLE {} TO {}".format(src, dst), stats)
        if done:
            assert digest(node, dst) == expected, "RENAME TABLE lost data"
            survivors.append((node, dst, expected))
        else:
            node.query("DROP TABLE IF EXISTS {} SYNC".format(src))

    try:
        run_workload("RENAME TABLE (Ordinary database, namespace changes)", iteration)
    finally:
        node1.query("DROP DATABASE IF EXISTS ord SYNC")


def active_parts(node, table):
    return node.query(
        "SELECT name FROM system.parts WHERE database = currentDatabase() AND table = '{}' AND active "
        "ORDER BY name".format(table)
    ).split()


def create_replicated_pair(name):
    for node in (cluster.instances["node1"], cluster.instances["node2"]):
        node.query(
            "CREATE TABLE {} (p UInt8, id UInt64, v UInt64, s String) "
            "ENGINE = ReplicatedMergeTree('/clickhouse/tables/xcopy/{}', '{{replica}}') "
            "PARTITION BY p ORDER BY id SETTINGS storage_policy = '{}'".format(name, name, POLICY)
        )


def poll_until(predicate, what, timeout=120):
    """Bounded polling: the deadline only turns a hang into a failure, it orders nothing."""
    deadline = time.time() + timeout
    while not predicate():
        assert time.time() < deadline, "timed out waiting for {}".format(what)
        time.sleep(0.5)


def test_fetch_paused_before_confirm_then_source_dropped():
    """The fetch by relink is parked before its confirm; the source table is dropped and GC runs on the source.

    The source can no longer confirm, so the fetch may be refused or succeed. A refused fetch commits no rows;
    a fetch that commits reads back in full.
    """
    node1 = cluster.instances["node1"]
    node2 = cluster.instances["node2"]
    nodes = [node1, node2]
    offsets = log_offsets(nodes)
    seed = next_seed()
    table = "paused_{}".format(seed)
    expected = expected_digest(seed)
    create_replicated_pair(table)
    node2.query("SYSTEM STOP FETCHES {}".format(table))
    node1.query("INSERT INTO {} {}".format(table, content(seed)))
    assert digest(node1, table) == expected
    part = active_parts(node1, table)
    assert part

    node2.query("SYSTEM ENABLE FAILPOINT cas_relink_receiver_pause_before_confirm")
    released = False
    try:
        node2.query("SYSTEM START FETCHES {}".format(table))
        node2.query("SYSTEM WAIT FAILPOINT cas_relink_receiver_pause_before_confirm PAUSE", timeout=120)

        node1.query("DROP TABLE {} SYNC".format(table))
        # Rounds for longer than the condemn grace of the pool, so an unprotected body would be deleted.
        deadline = time.time() + 6
        while time.time() < deadline:
            gc_round(node1)
        node2.query("SYSTEM DISABLE FAILPOINT cas_relink_receiver_pause_before_confirm")
        released = True
    finally:
        if not released:
            node2.query("SYSTEM DISABLE FAILPOINT cas_relink_receiver_pause_before_confirm")

    refusal = re.compile(r"did not prove it still holds the manifest")

    def refused():
        log = node2.exec_in_container(["bash", "-c", "tail -c +{} {} || true".format(offsets["node2"] + 1, SERVER_LOG)])
        return refusal.search(log) is not None

    def active_rows():
        return int(
            node2.query(
                "SELECT sum(rows) FROM system.parts WHERE database = currentDatabase() AND table = '{}' AND active".format(
                    table
                )
            ).strip()
        )

    # The fetch ends in one of two ways: it commits the part with its rows, or the source refuses to confirm.
    poll_until(lambda: refused() or active_rows() > 0, "the paused fetch to commit or be refused")
    was_refused = refused()
    print("paused fetch: refused by the source = {}".format(was_refused))
    if was_refused:
        # The part-check thread may then replace the lost part with an empty part of the same name.
        assert active_rows() == 0, "a refused fetch committed rows: {}".format(active_parts(node2, table))
        assert int(node2.query("SELECT count() FROM {}".format(table)).strip()) == 0
        node2.query("SYSTEM FLUSH LOGS")
        downloaded = node2.query(
            "SELECT count() FROM system.part_log WHERE database = currentDatabase() AND table = '{}' "
            "AND event_type = 'DownloadPart' AND rows > 0".format(table)
        ).strip()
        assert downloaded == "0", "a refused fetch logged a downloaded part with rows"
    else:
        assert digest(node2, table) == expected, "the fetched part is committed but does not read back in full"
        check = node2.query("CHECK TABLE {}".format(table), settings={"check_query_single_value_result": 1}).strip()
        assert check == "1", check
    node2.query("DROP TABLE {} SYNC".format(table))
    drain_gc(nodes)
    pool_check(nodes, offsets)


def test_fetch_by_relink_then_drop_on_the_first_replica():
    node1 = cluster.instances["node1"]
    node2 = cluster.instances["node2"]

    def create_both(name):
        for node in (node1, node2):
            node.query(
                "CREATE TABLE {} (p UInt8, id UInt64, v UInt64, s String) "
                "ENGINE = ReplicatedMergeTree('/clickhouse/tables/xcopy/{}', '{{replica}}') "
                "PARTITION BY p ORDER BY id SETTINGS storage_policy = '{}'".format(name, name, POLICY)
            )

    def iteration(nodes, i, stats, survivors):
        seed = next_seed()
        # Content that is dropped on both replicas, so its blobs carry GC rows.
        first = "ra_{}".format(seed)
        create_both(first)
        node1.query("INSERT INTO {} {}".format(first, content(seed)))
        node2.query("SYSTEM SYNC REPLICA {}".format(first))
        node1.query("DROP TABLE {} SYNC".format(first))
        node2.query("DROP TABLE {} SYNC".format(first))
        gc_rounds(nodes, offset_rounds(i))

        # The re-insert on node1 is fetched by node2 by relink, then node1's table goes away.
        second = "rb_{}".format(seed)
        create_both(second)
        node2.query("SYSTEM STOP FETCHES {}".format(second))
        node1.query("INSERT INTO {} {}".format(second, content(seed)))
        expected = expected_digest(seed)
        assert digest(node1, second) == expected, "the insert on the first replica wrote different rows"
        part = active_parts(node1, second)
        assert part, "the insert on the first replica made no part"
        gc_rounds(nodes, offset_rounds(i + 1))
        node2.query("SYSTEM START FETCHES {}".format(second))
        node2.query("SYSTEM SYNC REPLICA {}".format(second))
        assert active_parts(node2, second) == part, "the second replica does not hold the part of the first"
        node1.query("DROP TABLE {} SYNC".format(second))
        assert digest(node2, second) == expected, "the fetched part lost data after the drop on the first replica"
        survivors.append((node2, second, expected))
        stats.succeeded += 1

    run_workload("fetch by relink + DROP on the first replica", iteration)


def gc_rows(node):
    """`(is_leader, gc_id, leader_gc_id)` of `node` in `system.cas_gc` for the shared disk."""
    out = node.query(
        "SELECT is_leader, gc_id, leader_gc_id FROM system.cas_gc WHERE disk_name = '{}'".format(DISK)
    ).rstrip("\n")
    is_leader, gc_id, leader_gc_id = out.split("\t")
    return int(is_leader), gc_id, leader_gc_id


def leader_and_follower(nodes):
    """The server that holds the GC lease and the other one, once both name the same owner."""
    found = []

    def settled():
        rows = [gc_rows(node) for node in nodes]
        leaders = [i for i, row in enumerate(rows) if row[0] == 1 and row[1] == rows[1 - i][2]]
        if len(leaders) != 1:
            return False
        found[:] = [nodes[leaders[0]], nodes[1 - leaders[0]], rows[leaders[0]][1]]
        return True

    poll_until(settled, "one server holds the GC lease and the other names it", timeout=20)
    return found


PART_LOG_MARGIN_MS = 20
OVERLAP_SEARCH_SEC = 18
ROUND_WAIT_SEC = 8


class InsertLoop(threading.Thread):
    """Inserts one batch of known content after another into `table` until stopped."""

    def __init__(self, node, table, first_seed, pause=0.1):
        super().__init__(daemon=True)
        self.node = node
        self.table = table
        self.pause = pause
        self.next_seed = first_seed
        self.seeds = []
        self.errors = []
        self.stopping = threading.Event()

    def run(self):
        while not self.stopping.is_set():
            seed = self.next_seed
            self.next_seed += 1
            try:
                self.node.query("INSERT INTO {} {}".format(self.table, content(seed)))
                self.seeds.append(seed)
            except Exception as e:
                self.errors.append(str(e)[:300])
            self.stopping.wait(self.pause)

    def finish(self):
        self.stopping.set()
        self.join(60)
        assert not self.is_alive(), "the insert loop did not stop"


def oracle(seeds):
    """`(count, sum(cityHash64(*)))` of the content of `seeds`; the sum wraps as `UInt64` does."""
    count = total = 0
    for seed in seeds:
        c, t = expected_digest(seed)
        count += c
        total = (total + t) % (1 << 64)
    return count, total


def rebuild_replay_interval(leader, since):
    """`(status, error, started, finished)` of the first `Rebuild` round the leader logged after `since`, or `None`.

    `started` and `finished` bound the `ReplayOwners` phase of that round: its `PhaseFinish` row minus its duration, and
    the row. The phase reads the refs and the manifests of every table. A round without that row has no interval.
    """
    leader.query("SYSTEM FLUSH LOGS")
    out = leader.query(
        "SELECT toString(f.status), f.error, "
        "toString(p.event_time_microseconds - toIntervalMicrosecond(p.duration_microseconds)), "
        "toString(p.event_time_microseconds) "
        "FROM system.cas_gc_log AS s INNER JOIN system.cas_gc_log AS f USING (gc_round_attempt_id) "
        "INNER JOIN system.cas_gc_log AS p USING (gc_round_attempt_id) "
        "WHERE s.disk_name = '{0}' AND f.disk_name = '{0}' AND p.disk_name = '{0}' AND s.trigger = 'Rebuild' "
        "AND s.event_type = 'RoundStart' AND f.event_type = 'RoundFinish' AND p.event_type = 'PhaseFinish' "
        "AND p.phase = 'ReplayOwners' AND s.event_time_microseconds >= '{1}' "
        "ORDER BY s.event_time_microseconds LIMIT 1".format(DISK, since)
    ).strip()
    return out.split("\t") if out else None


def parts_published_inside(node, table, started, finished, margin_ms=PART_LOG_MARGIN_MS):
    """Parts of `table` that `node` published strictly inside `(started + margin, finished - margin)`, by `system.part_log`.

    The margin keeps out a part committed just before `started`, whose log time is taken after its commit.
    """
    node.query("SYSTEM FLUSH LOGS")
    return int(
        node.query(
            "SELECT count() FROM system.part_log WHERE table = '{0}' AND event_type = 'NewPart' "
            "AND event_time_microseconds > toDateTime64('{1}', 6) + toIntervalMillisecond({3}) "
            "AND event_time_microseconds < toDateTime64('{2}', 6) - toIntervalMillisecond({3})".format(
                table, started, finished, margin_ms
            )
        ).strip()
    )


def test_gc_rebuild_round_on_two_servers():
    """The rebuild runs as a round of the lease holder while the other server inserts.

    The follower refuses the command and names the leader. The leader answers `Queued` and logs a `Rebuild` round with
    status `Ok`. The rebuild is repeated until the follower published a part strictly inside the `ReplayOwners` phase
    of a round, by `system.cas_gc_log` and `system.part_log`. Afterwards every table reads back its oracle, a regular
    round reclaims the blobs of a dropped table, and fsck through SQL and through the read-only disk is `Ok`.

    The repeat loop starts no round after `OVERLAP_SEARCH_SEC`, and a round is awaited for at most `ROUND_WAIT_SEC`, so
    the loop takes at most `OVERLAP_SEARCH_SEC + ROUND_WAIT_SEC` plus the queries of one iteration: under 30 s.
    """
    started = time.time()
    nodes = [cluster.instances["node1"], cluster.instances["node2"]]
    offsets = log_offsets(nodes)
    seed = next_seed() * 1000
    for node in nodes:
        node.query("CREATE TABLE rb_kept {}".format(SCHEMA))
        node.query("INSERT INTO rb_kept {}".format(content(seed)))
    leader, follower, leader_gc_id = leader_and_follower(nodes)
    leader.query("CREATE TABLE rb_dropped {}".format(SCHEMA))
    leader.query("INSERT INTO rb_dropped {}".format(content(seed + 1)))

    error = follower.query_and_get_error("SYSTEM CAS GC REBUILD FORCE {}".format(DISK))
    assert "the GC lease is held by {}".format(leader_gc_id) in error, error

    inserts = InsertLoop(follower, "rb_kept", seed + 2, pause=0)
    inserts.start()
    overlaps = []
    search_until = time.time() + OVERLAP_SEARCH_SEC
    try:
        while not overlaps and time.time() < search_until:
            since = leader.query("SELECT now64(6)").strip()
            queued = leader.query("SYSTEM CAS GC REBUILD FORCE {}".format(DISK)).strip().split("\t")
            assert queued == [DISK, leader_gc_id, "Queued", "1"], queued
            rounds = []

            def rebuild_finished():
                round_row = rebuild_replay_interval(leader, since)
                rounds[:] = [round_row] if round_row else []
                return bool(rounds)

            poll_until(rebuild_finished, "the queued rebuild round finishes", timeout=ROUND_WAIT_SEC)
            status, round_error, replay_started, replay_finished = rounds[0]
            assert (status, round_error) == ("Ok", ""), rounds[0]
            if parts_published_inside(follower, "rb_kept", replay_started, replay_finished):
                overlaps.append((replay_started, replay_finished))
    finally:
        inserts.finish()
    assert not inserts.errors, inserts.errors[:3]
    assert overlaps, "no insert of the follower published a part while a rebuild round replayed the tables"

    assert digest(leader, "rb_kept") == oracle([seed])
    assert digest(follower, "rb_kept") == oracle([seed] + inserts.seeds)

    for node in nodes:
        node.query("SYSTEM CAS GC STOP {}".format(DISK))
    try:
        leader.query("DROP TABLE rb_dropped SYNC")
        reclaimed = []

        def a_round_deleted_blobs():
            for node in nodes:
                row = gc_round(node)
                if row["status"] == "Ok" and int(row["blobs_deleted"]) > 0:
                    reclaimed.append(row)
            return bool(reclaimed)

        poll_until(a_round_deleted_blobs, "a regular round deletes the blobs of the dropped table", timeout=20)
    finally:
        for node in nodes:
            node.query("SYSTEM CAS GC START {}".format(DISK))

    assert digest(leader, "rb_kept") == oracle([seed])
    assert digest(follower, "rb_kept") == oracle([seed] + inserts.seeds)
    pool_check(nodes, offsets)
    for node in nodes:
        node.query("DROP TABLE rb_kept SYNC")
    print("rebuild test took {:.1f} s".format(time.time() - started))
