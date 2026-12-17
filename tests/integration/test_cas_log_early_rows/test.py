import re
import time

import pytest
from helpers.cluster import ClickHouseCluster

cluster = ClickHouseCluster(__file__)

DISK = "disk_cas_early"
TABLE = "t_early"
LOG_CREATED = "Creating system.cas_log from cas_log"
# How long to wait for an expected row to reach `system.cas_log`.
ROW_WAIT_SECONDS = 60


@pytest.fixture(scope="module", autouse=True)
def start_cluster():
    cluster.add_instance(
        "node1",
        main_configs=["configs/storage_conf.xml", "configs/quiet_system_logs.xml"],
        with_rustfs=True,
        stay_alive=True,
    )
    try:
        cluster.start()
        yield cluster
    finally:
        cluster.shutdown()


def _rows(node, query):
    return [line.split("\t") for line in node.query(query).strip().split("\n") if line]


def _flushed_rows(node, query, timeout=ROW_WAIT_SECONDS):
    """Rows of `query` after `SYSTEM FLUSH LOGS cas_log`. Repeats the flush and the read while empty, for up to
    `timeout` seconds, because a row can still be on its way to the queue when the flush starts."""
    deadline = time.monotonic() + timeout
    while True:
        node.query("SYSTEM FLUSH LOGS cas_log")
        rows = _rows(node, query)
        if rows or time.monotonic() >= deadline:
            return rows
        time.sleep(0.5)


def _log_created_times(node):
    """Times of the server-log lines written when `system.cas_log` is created, formatted as `event_time_microseconds`."""
    # `grep_in_log` greps every rotated log file, so each line may carry a `<file>:` prefix.
    times = set()
    for line in node.grep_in_log(LOG_CREATED).strip().split("\n"):
        match = re.search(r"(\d{4})\.(\d\d)\.(\d\d) (\d\d:\d\d:\d\d\.\d+)", line)
        if LOG_CREATED in line and match:
            times.add(f"{match[1]}-{match[2]}-{match[3]} {match[4]}")
    return sorted(times)


def _count_in_log(node, pattern):
    """Number of server-log lines containing `pattern`, over every rotated file. Fails if the search itself fails."""
    # `grep_in_log` ends in `|| true`, so an empty result there cannot tell "no match" from a failed search.
    # `zgrep` exits 1 for no match and 2 for an error.
    out = node.exec_in_container(
        [
            "bash",
            "-c",
            f'out=$(zgrep -a -c -h "{pattern}" /var/log/clickhouse-server/clickhouse-server.log*); '
            'rc=$?; [ "$rc" -le 1 ] || exit "$rc"; echo "$out"',
        ]
    )
    return sum(int(line) for line in out.split())


def _build_starts(node, epoch, table_uuid):
    """`build_start` rows of one table in one epoch as {build id: event time}, after one flush."""
    # `token` holds the build id; `ref_name` is `<namespace>/<ref>`.
    return {
        build_id: event_time
        for build_id, event_time in _flushed_rows(
            node,
            "SELECT token, toString(event_time_microseconds) FROM system.cas_log "
            f"WHERE disk_name = '{DISK}' AND detail['epoch'] = '{epoch}' AND event_type = 'build_start' "
            f"AND position(ref_name, '{table_uuid}') > 0",
            timeout=0,
        )
    }


def _observe_boot(node, claim_filter):
    """What one boot left: its writer epoch, its `mount_claim` rows matching `claim_filter`, the renewer's
    adoption of the slot it claimed, and the `build_start` of an insert."""
    epoch = int(
        node.query(
            f"SELECT writer_epoch FROM system.cas_mounts WHERE disk = '{DISK}' AND server_root_id = 'node1'"
        ).strip()
    )
    claims = _flushed_rows(
        node,
        "SELECT toString(event_time_microseconds) FROM system.cas_log "
        f"WHERE disk_name = '{DISK}' AND event_type = 'mount_claim' AND {claim_filter} "
        "ORDER BY event_time_microseconds",
    )
    # The renewer adopts the slot the claim wrote and names its body, so this row carries the boot's epoch.
    adoptions = _flushed_rows(
        node,
        "SELECT toString(event_time_microseconds) FROM system.cas_log "
        f"WHERE disk_name = '{DISK}' AND event_type = 'mount_claim' AND outcome = 'adopt' "
        f"AND detail['holder_epoch'] = '{epoch}' ORDER BY event_time_microseconds",
    )
    table_uuid = node.query(
        f"SELECT uuid FROM system.tables WHERE database = currentDatabase() AND name = '{TABLE}'"
    ).strip()
    known_builds = set(_build_starts(node, epoch, table_uuid))
    node.query(f"INSERT INTO {TABLE} VALUES (1)")
    deadline = time.monotonic() + ROW_WAIT_SECONDS
    while True:
        new_builds = {
            build_id: event_time
            for build_id, event_time in _build_starts(node, epoch, table_uuid).items()
            if build_id not in known_builds
        }
        if new_builds or time.monotonic() >= deadline:
            break
        time.sleep(0.5)
    return {
        "epoch": epoch,
        "claims": [row[0] for row in claims],
        "adoptions": [row[0] for row in adoptions],
        "insert_build_start": min(new_builds.values()) if new_builds else None,
        "log_created": _log_created_times(node),
    }


def test_mount_rows_emitted_before_system_logs_are_kept(start_cluster):
    node = cluster.instances["node1"]
    node.query(f"CREATE TABLE {TABLE} (a UInt64) ENGINE = MergeTree ORDER BY a SETTINGS storage_policy = 'cas_early'")

    # The disk mounts before the system logs exist, on the first boot and again after a graceful restart, whose
    # clean release lets the claim take the slot at once. Both boots are observed before any assertion.
    # A `mint` row carries no epoch; the pool is fresh, so its only minting claim is the first boot's.
    first = _observe_boot(node, "outcome = 'mint' AND reason = 'fresh mount slot minted'")
    node.restart_clickhouse()
    # The second boot's claim takes over the first boot's slot, so it names that epoch as the holder.
    second = _observe_boot(
        node,
        "outcome = 'reclaim' AND position(reason, 'clean farewell') > 0 "
        f"AND detail['holder_epoch'] = '{first['epoch']}'",
    )
    observations = {"first": first, "second": second}

    assert len(first["claims"]) == 1, observations
    assert len(second["claims"]) == 1, observations
    assert second["epoch"] > first["epoch"], observations
    # The claim of each boot is followed by the adoption that names that boot's epoch, before `system.cas_log` exists.
    assert len(first["adoptions"]) == 1, observations
    assert len(second["adoptions"]) == 1, observations
    assert len(second["log_created"]) == 2, observations
    assert first["claims"][0] <= first["adoptions"][0] < second["log_created"][0], observations
    assert second["claims"][0] <= second["adoptions"][0] < second["log_created"][1], observations
    assert first["insert_build_start"] is not None and first["claims"][0] < first["insert_build_start"], observations
    assert second["insert_build_start"] is not None and second["claims"][0] < second["insert_build_start"], observations

    # The positive control proves the search finds lines in the rotated files; the negative then means no match.
    assert _count_in_log(node, LOG_CREATED) >= 2, observations
    assert _count_in_log(node, "differ from those read at the first CAS mount") == 0, observations
