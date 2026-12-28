#!/usr/bin/env python3

"""A replication fetch or a part move blocked in a write to its destination disk must stop on
`SYSTEM STOP FETCHES`, `SYSTEM STOP MOVES` and server shutdown.

The destination is a plain S3 disk behind `broken_s3`: every write under its key prefix is answered with
`SlowDown` and the disk retries for far longer than any deadline here, so the operation can only end
because the stop reaches the retry loop of the S3 client.
"""

import logging
import os
import time

import pytest

from helpers.cluster import ClickHouseCluster
from helpers.mock_servers import start_s3_mock

FETCH_PREFIX = "/root/data/fetch/"
MOVE_PREFIX = "/root/data/move_s3/"
PLAIN_PREFIX = "/root/data/move_plain/"

# The stop is noticed before the next retry, so it takes at most the longest backoff plus the
# time to unwind. The retry budget of the disks is far beyond both deadlines.
STOP_DEADLINE_SECONDS = 20
SHUTDOWN_DEADLINE_SECONDS = 30

# Moves of a TTL rule start by themselves this long after the insert; the fault is armed first.
MOVE_TTL_SECONDS = 5

cluster = ClickHouseCluster(__file__)
source = cluster.add_instance(
    "source",
    main_configs=["configs/source_storage.xml"],
    with_zookeeper=True,
    macros={"shard": "s1", "replica": "source"},
)
receiver = cluster.add_instance(
    "receiver",
    main_configs=["configs/receiver_storage.xml"],
    with_minio=True,
    with_zookeeper=True,
    stay_alive=True,
    macros={"shard": "s1", "replica": "receiver"},
)
# Its config is installed after the mock is up: a `plain_rewritable` disk lists its bucket at startup.
mover = cluster.add_instance("mover", with_minio=True, stay_alive=True)

CONFIG_DIR = os.path.join(os.path.dirname(os.path.realpath(__file__)), "configs")


@pytest.fixture(scope="module")
def init_broken_s3():
    try:
        cluster.start()
        control = start_s3_mock(cluster, "broken_s3", "8083")
        mover.stop_clickhouse()
        mover.copy_file_to_container(
            os.path.join(CONFIG_DIR, "mover_storage.xml"),
            "/etc/clickhouse-server/config.d/mover_storage.xml",
        )
        mover.start_clickhouse()
        yield control
    finally:
        cluster.shutdown()


@pytest.fixture(scope="function")
def broken_s3(init_broken_s3):
    init_broken_s3.reset()
    yield init_broken_s3
    init_broken_s3.reset()


def wait_until(probe, timeout, describe=None, interval=0.1, since=None):
    """Polls `probe` until it returns a true value, within `timeout` wall-clock seconds from `since`
    (default: now). Returns the elapsed seconds. A probe that returns true after the deadline fails
    too, so a slow probe cannot stretch the bound. `describe()` is added to the error.
    """
    started = time.monotonic() if since is None else since
    while True:
        done = probe()
        elapsed = time.monotonic() - started
        if elapsed > timeout or (not done and elapsed >= timeout):
            detail = "" if describe is None else ": " + str(describe())
            state = "was true only after" if done else "not true within"
            raise AssertionError(
                f"{state} {timeout} s (elapsed {elapsed:.1f} s){detail}"
            )
        if done:
            return elapsed
        time.sleep(min(interval, timeout - elapsed))


def fault_writes(broken_s3, name, prefix, **kwargs):
    """Answers every write under `prefix` with `SlowDown`."""
    broken_s3.setup_key_rule(
        name, prefix, target="put", action="slow_down", action_args=[503], **kwargs
    )


def wait_for_failed_write_and_retry(broken_s3, name, retried_urls=1):
    """The case is only meaningful if a write failed and was sent again."""
    wait_until(
        lambda: broken_s3.key_rule_stats(name)["retried_urls"] >= retried_urls,
        60,
        lambda: broken_s3.key_rule_stats(name),
    )
    stats = broken_s3.key_rule_stats(name)
    assert stats["hits"] >= 2 and stats["max_hits_per_url"] >= 2, stats
    return stats


def log_count(node, text):
    """Lines with `text` in the server log; reads the file, so it opens no query on the node."""
    return int(node.count_in_log(text))


def wait_for_new_log_line(node, text, baseline):
    """Waits for a `text` line beyond the `baseline` count: lines of earlier cases match too."""
    wait_until(
        lambda: log_count(node, text) > baseline,
        20,
        lambda: f"no new `{text}` line in the log of {node.name}",
    )


def count(node, query):
    return int(node.query(query).strip() or 0)


def create_replicated_pair(table):
    path = f"/clickhouse/tables/{{shard}}/{table}"
    for node in (source, receiver):
        node.query(f"""
            CREATE TABLE {table} (p UInt8, k UInt64, s String)
            ENGINE = ReplicatedMergeTree('{path}', '{{replica}}')
            PARTITION BY p ORDER BY k
            SETTINGS storage_policy = 'fetch_target', min_bytes_for_wide_part = 0
            """)


def drop_tables(node, *tables):
    for table in tables:
        node.query(f"SYSTEM STOP FETCHES {table}", ignore_error=True)
        node.query(f"SYSTEM STOP MOVES {table}", ignore_error=True)
        node.query(f"DROP TABLE IF EXISTS {table} SYNC")


def fetches_of(table):
    return count(
        receiver,
        f"SELECT count() FROM system.replicated_fetches "
        f"WHERE database = currentDatabase() AND table = '{table}'",
    )


def test_stop_fetches_cancels_fetch_blocked_in_a_write(broken_s3):
    table = "fetch_stop"
    create_replicated_pair(table)
    try:
        fault_writes(broken_s3, "fetch", FETCH_PREFIX)
        source.query(
            f"INSERT INTO {table} SELECT 1, number, repeat('x', 100) FROM numbers(20000)"
        )

        wait_until(lambda: fetches_of(table) == 1, 60, lambda: fetches_of(table))
        wait_for_failed_write_and_retry(broken_s3, "fetch")
        assert fetches_of(table) == 1, "the fetch ended before the stop"

        cancelled = "Fetching of part was cancelled"
        cancelled_before = log_count(receiver, cancelled)
        started = time.monotonic()
        receiver.query(f"SYSTEM STOP FETCHES {table}")
        wait_until(
            lambda: fetches_of(table) == 0,
            STOP_DEADLINE_SECONDS,
            lambda: broken_s3.key_rule_stats("fetch"),
            since=started,
        )
        logging.info(
            "fetch left system.replicated_fetches after %.1f s",
            time.monotonic() - started,
        )
        wait_for_new_log_line(receiver, cancelled, cancelled_before)

        assert count(receiver, f"SELECT count() FROM {table}") == 0

        broken_s3.remove_key_rule("fetch")
        receiver.query(f"SYSTEM START FETCHES {table}")
        wait_until(
            lambda: count(receiver, f"SELECT count() FROM {table}") == 20000,
            60,
            lambda: receiver.query(
                f"SELECT last_exception FROM system.replication_queue WHERE table = '{table}'"
            ),
        )
    finally:
        broken_s3.reset()
        drop_tables(receiver, table)
        drop_tables(source, table)


def test_kill_query_stops_fetch_partition_blocked_in_writes(broken_s3):
    """Control: a fetch run by a query is a child of the query's group and has always stopped on
    `KILL QUERY`."""
    table = "fetch_partition_src"
    destination = "fetch_partition_dst"
    create_replicated_pair(table)
    receiver.query(f"""
        CREATE TABLE {destination} (p UInt8, k UInt64, s String)
        ENGINE = ReplicatedMergeTree('/clickhouse/tables/{{shard}}/{destination}', '{{replica}}')
        PARTITION BY p ORDER BY k
        SETTINGS storage_policy = 'fetch_target', min_bytes_for_wide_part = 0
        """)
    try:
        source.query(f"SYSTEM STOP MERGES {table}")
        receiver.query(f"SYSTEM STOP FETCHES {table}")
        for offset in (0, 20000):
            source.query(
                f"INSERT INTO {table} SELECT 1, number + {offset}, repeat('x', 100) FROM numbers(20000)"
            )
        fault_writes(broken_s3, "fetch", FETCH_PREFIX)

        query_id = "fetch_partition_to_kill"
        request = receiver.get_query_request(
            f"ALTER TABLE {destination} FETCH PARTITION 1 FROM '/clickhouse/tables/s1/{table}'",
            query_id=query_id,
        )
        wait_until(
            lambda: fetches_of(destination) == 2, 60, lambda: fetches_of(destination)
        )
        wait_for_failed_write_and_retry(broken_s3, "fetch", retried_urls=2)
        # A fetch writes one file at a time, so two retried URLs belong to two fetches, and these
        # are of two different parts.
        assert (
            count(
                receiver,
                f"SELECT uniqExact(result_part_name) FROM system.replicated_fetches "
                f"WHERE table = '{destination}'",
            )
            == 2
        )

        started = time.monotonic()
        receiver.query(f"KILL QUERY WHERE query_id = '{query_id}'")
        wait_until(
            lambda: fetches_of(destination) == 0,
            STOP_DEADLINE_SECONDS,
            lambda: broken_s3.key_rule_stats("fetch"),
            since=started,
        )
        logging.info("both fetches left after %.1f s", time.monotonic() - started)
        _, error = request.get_answer_and_error()
        assert error, "the query was expected to be cancelled"
        assert (
            count(
                receiver,
                f"SELECT count() FROM system.detached_parts WHERE table = '{destination}'",
            )
            == 0
        )
    finally:
        broken_s3.reset()
        drop_tables(receiver, table, destination)
        drop_tables(source, table)


def create_tiered_table(table, policy="tiered"):
    mover.query(f"""
        CREATE TABLE {table} (d DateTime, k UInt64, s String)
        ENGINE = MergeTree ORDER BY k
        TTL d + INTERVAL {MOVE_TTL_SECONDS} SECOND TO VOLUME 'cold'
        SETTINGS storage_policy = '{policy}', min_bytes_for_wide_part = 0
        """)


def insert_into_tiered_table(table, rows=20000):
    mover.query(
        f"INSERT INTO {table} SELECT now(), number, repeat('x', 100) FROM numbers({rows})"
    )


def moves_of(table):
    return count(
        mover,
        f"SELECT count() FROM system.moves "
        f"WHERE database = currentDatabase() AND table = '{table}'",
    )


def disks_of_active_parts(table):
    return mover.query(
        f"SELECT groupArray(disk_name) FROM system.parts "
        f"WHERE database = currentDatabase() AND table = '{table}' AND active"
    ).strip()


def drop_tiered_table(table):
    drop_tables(mover, table)


def test_stop_moves_cancels_move_blocked_in_a_write(broken_s3):
    table = "move_stop"
    create_tiered_table(table)
    try:
        fault_writes(broken_s3, "move", MOVE_PREFIX)
        insert_into_tiered_table(table)

        wait_until(
            lambda: moves_of(table) == 1, 120, lambda: disks_of_active_parts(table)
        )
        wait_for_failed_write_and_retry(broken_s3, "move")
        assert moves_of(table) == 1, "the move ended before the stop"

        cancelled = "Cancelled moving parts"
        cancelled_before = log_count(mover, cancelled)
        started = time.monotonic()
        mover.query(f"SYSTEM STOP MOVES {table}")
        wait_until(
            lambda: moves_of(table) == 0,
            STOP_DEADLINE_SECONDS,
            lambda: broken_s3.key_rule_stats("move"),
            since=started,
        )
        logging.info("move left system.moves after %.1f s", time.monotonic() - started)
        wait_for_new_log_line(mover, cancelled, cancelled_before)

        assert disks_of_active_parts(table) == "['default']"
        assert count(mover, f"SELECT count() FROM {table}") == 20000

        broken_s3.remove_key_rule("move")
        mover.query(f"SYSTEM START MOVES {table}")
        wait_until(
            lambda: disks_of_active_parts(table) == "['move_s3']",
            120,
            lambda: disks_of_active_parts(table),
        )
        assert count(mover, f"SELECT count() FROM {table}") == 20000
    finally:
        broken_s3.reset()
        drop_tiered_table(table)


def test_kill_query_stops_synchronous_alter_move_blocked_in_a_write(broken_s3):
    """Control: a synchronous `ALTER ... MOVE` is a child of the query's group."""
    table = "move_kill"
    mover.query(f"""
        CREATE TABLE {table} (k UInt64, s String)
        ENGINE = MergeTree ORDER BY k
        SETTINGS storage_policy = 'tiered', min_bytes_for_wide_part = 0
        """)
    try:
        mover.query(
            f"INSERT INTO {table} SELECT number, repeat('x', 100) FROM numbers(20000)"
        )
        fault_writes(broken_s3, "move", MOVE_PREFIX)

        query_id = "alter_move_to_kill"
        part = mover.query(
            f"SELECT name FROM system.parts WHERE database = currentDatabase() AND table = '{table}' AND active"
        ).strip()
        request = mover.get_query_request(
            f"ALTER TABLE {table} MOVE PART '{part}' TO DISK 'move_s3'",
            query_id=query_id,
        )
        wait_until(
            lambda: moves_of(table) == 1, 60, lambda: disks_of_active_parts(table)
        )
        wait_for_failed_write_and_retry(broken_s3, "move")

        started = time.monotonic()
        mover.query(f"KILL QUERY WHERE query_id = '{query_id}'")
        wait_until(
            lambda: moves_of(table) == 0,
            STOP_DEADLINE_SECONDS,
            lambda: broken_s3.key_rule_stats("move"),
            since=started,
        )
        logging.info("move left system.moves after %.1f s", time.monotonic() - started)
        _, error = request.get_answer_and_error()
        assert error, "the query was expected to be cancelled"
        assert disks_of_active_parts(table) == "['default']"
    finally:
        broken_s3.reset()
        drop_tiered_table(table)


def directories_of_plain_disk():
    """The directory paths that the plain disk's metadata objects name."""
    return mover.query(
        "SELECT line FROM s3('http://minio1:9001/root/data/move_plain/__meta/**', 'minio', "
        "'ClickHouse_Minio_P@ssw0rd', 'LineAsString') ORDER BY line "
        "SETTINGS s3_throw_on_zero_files_match = 0"
    ).split()


def clone_directory(directories):
    return [d for d in directories if d.endswith("/moving/all_1_1_0/")]


def test_cleanup_of_cut_clone_is_not_cut_on_plain_rewritable_disk(broken_s3):
    """The clone of a cut move is removed with a directory rewrite and a delete. A failed rewrite
    must be retried although the move is already cancelled, or the directory stays and the next
    attempt of the move finds it."""
    table = "move_plain"
    create_tiered_table(table, policy="tiered_plain")
    try:
        broken_s3.setup_key_rule(
            "data",
            PLAIN_PREFIX,
            target="put",
            excludes="/__meta/",
            action="slow_down",
            action_args=[503],
        )
        insert_into_tiered_table(table)

        wait_until(
            lambda: moves_of(table) == 1, 120, lambda: disks_of_active_parts(table)
        )
        wait_for_failed_write_and_retry(broken_s3, "data")
        assert len(clone_directory(directories_of_plain_disk())) == 1

        # The next directory write is the cleanup's, as no other operation writes to this disk.
        broken_s3.setup_key_rule(
            "directory",
            PLAIN_PREFIX,
            target="put",
            contains="/__meta/",
            count=1,
            action="slow_down",
            action_args=[503],
        )
        cancelled = "Cancelled moving parts"
        cancelled_before = log_count(mover, cancelled)
        started = time.monotonic()
        mover.query(f"SYSTEM STOP MOVES {table}")
        wait_until(
            lambda: moves_of(table) == 0,
            STOP_DEADLINE_SECONDS,
            lambda: broken_s3.key_rule_stats("data"),
            since=started,
        )
        logging.info("move left system.moves after %.1f s", time.monotonic() - started)
        wait_for_new_log_line(mover, cancelled, cancelled_before)

        directory_stats = broken_s3.key_rule_stats("directory")
        assert (
            directory_stats["hits"] == 1 and directory_stats["seen"] >= 2
        ), directory_stats
        assert clone_directory(directories_of_plain_disk()) == []
        assert disks_of_active_parts(table) == "['default']"

        broken_s3.reset()
        mover.query(f"SYSTEM START MOVES {table}")
        wait_until(
            lambda: disks_of_active_parts(table) == "['move_plain']",
            120,
            lambda: disks_of_active_parts(table),
        )
        assert count(mover, f"SELECT count() FROM {table}") == 20000
    finally:
        broken_s3.reset()
        drop_tiered_table(table)


def server_is_alive(node, pid):
    state = node.exec_in_container(
        ["bash", "-c", f"ps -o stat= -p {pid} || true"], user="root"
    ).strip()
    return state != "" and not state.startswith("Z")


def server_pid(node):
    """The PID the running server logged at its start: the server process itself. `get_process_pid`
    returns the first match of `pgrep`, which can be the watchdog that supervises the server.
    """
    line = node.exec_in_container(
        [
            "bash",
            "-c",
            "grep -a 'Application: Starting ClickHouse' "
            "/var/log/clickhouse-server/clickhouse-server.log | tail -n 1",
        ]
    )
    pid = int(line.rsplit("PID ", 1)[1].strip())
    assert server_is_alive(node, pid), line
    return pid


def sigterm_and_expect_orderly_shutdown(node):
    """One SIGTERM to the exact server PID, with no client connected: the server must exit by itself
    within the deadline, through the orderly shutdown. The caller starts it again."""
    closed = "Application: Closed connections\\.$"
    forced = "Will shutdown forcefully"
    storages = "Shut down storages\\."
    markers = (closed, forced, storages, "<Fatal>", "LOGICAL_ERROR")
    before = {m: log_count(node, m) for m in markers}
    pid = server_pid(node)
    try:
        # Taken before the command: the exec itself takes time that counts against the server.
        signalled = time.monotonic()
        # One signal: a second one would end the process without the orderly shutdown.
        node.exec_in_container(["bash", "-c", f"kill -15 {pid}"], user="root")
        exited_after = wait_until(
            lambda: not server_is_alive(node, pid),
            SHUTDOWN_DEADLINE_SECONDS,
            lambda: f"{pid} still alive",
            since=signalled,
        )
        assert exited_after <= SHUTDOWN_DEADLINE_SECONDS, exited_after
        logging.info("server exited %.1f s after SIGTERM", exited_after)

        delta = {m: log_count(node, m) - before[m] for m in markers}
        assert delta == {
            closed: 1,
            forced: 0,
            storages: 1,
            "<Fatal>": 0,
            "LOGICAL_ERROR": 0,
        }, delta
    finally:
        if server_is_alive(node, pid):
            node.exec_in_container(["bash", "-c", f"kill -9 {pid}"], user="root")


def test_sigterm_cancels_move_blocked_in_a_write(broken_s3):
    """With no client connected, one SIGTERM ends the server although a move is retrying a write."""
    table = "move_sigterm"
    create_tiered_table(table)
    body_failed = False
    try:
        fault_writes(broken_s3, "move", MOVE_PREFIX)
        insert_into_tiered_table(table)
        wait_until(
            lambda: moves_of(table) == 1, 120, lambda: disks_of_active_parts(table)
        )
        wait_for_failed_write_and_retry(broken_s3, "move")

        sigterm_and_expect_orderly_shutdown(mover)
    except BaseException:
        body_failed = True
        raise
    finally:
        broken_s3.reset()
        mover.start_clickhouse()
        try:
            wait_until(
                lambda: disks_of_active_parts(table) == "['move_s3']",
                120,
                lambda: disks_of_active_parts(table),
            )
            assert count(mover, f"SELECT count() FROM {table}") == 20000
        except Exception:
            # A failed wait must not replace the exception of the test body.
            if not body_failed:
                raise
            logging.exception("the restart check failed after the test body failed")
        finally:
            drop_tiered_table(table)


def test_sigterm_cancels_fetch_blocked_in_a_write(broken_s3):
    """With no client connected, one SIGTERM ends the server although a fetch is retrying a write; the
    fetch is a queue entry, so it completes after the restart."""
    table = "fetch_sigterm"
    create_replicated_pair(table)
    body_failed = False
    try:
        fault_writes(broken_s3, "fetch", FETCH_PREFIX)
        source.query(
            f"INSERT INTO {table} SELECT 1, number, repeat('x', 100) FROM numbers(20000)"
        )
        wait_until(lambda: fetches_of(table) == 1, 60, lambda: fetches_of(table))
        wait_for_failed_write_and_retry(broken_s3, "fetch")

        sigterm_and_expect_orderly_shutdown(receiver)
    except BaseException:
        body_failed = True
        raise
    finally:
        broken_s3.reset()
        receiver.start_clickhouse()
        try:
            wait_until(
                lambda: count(receiver, f"SELECT count() FROM {table}") == 20000,
                120,
                lambda: receiver.query(
                    f"SELECT last_exception FROM system.replication_queue WHERE table = '{table}'"
                ),
            )
        except Exception:
            # A failed wait must not replace the exception of the test body.
            if not body_failed:
                raise
            logging.exception("the restart check failed after the test body failed")
        finally:
            drop_tables(receiver, table)
            drop_tables(source, table)
