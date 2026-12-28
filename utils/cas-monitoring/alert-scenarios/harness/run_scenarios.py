"""Run each fault in a disposable Compose pool and sample the real Prometheus rules."""

import concurrent.futures
import fcntl
import importlib.util
import json
import multiprocessing
import os
from pathlib import Path
import queue
import re
import sys
import threading
import time

import lib
import stand

RESULTS = Path("results")
HEALTHY_BOUND = int(os.getenv("CASALERT_HEALTHY_BOUND", "240"))
JOBS = int(os.getenv("CASALERT_JOBS", "1"))
LONG = os.getenv("CASALERT_LONG") == "1"


def log(message):
    print(time.strftime("%H:%M:%S"), message, flush=True)


def load(path):
    spec = importlib.util.spec_from_file_location(path.stem, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# Covered by the promtool tests in ../alerts/tests only: the stand cannot produce their conditions in a scenario's time.
PROMTOOL_ONLY = {
    "CasWritesPausedRepeatedly",
    "CasInsertsRejected",
    "CasPoolBlobSumsUnknown",
    "CasPoolManifestSumsUnknown",
    "CasPoolStatisticsMissing",
    "CasNamespaceBacklogGrowing",
    "CasNamespaceRemovalStuck",
    "CasGarbageShareHigh",
    "CasOldestGarbageAgeHigh",
    # The stand injects request failures and outages, not the corrupted bytes and tokens that raise these events.
    "CasIntegrityEvent",
}


def scenarios(selected):
    rules = Path("../alerts/cas-alerts-prometheus.yml").read_text()
    all_names = re.findall(r"^\s*-\s*alert:\s*(\w+)", rules, re.M)
    if not PROMTOOL_ONLY <= set(all_names):
        raise ValueError(f"PROMTOOL_ONLY names rules that do not exist: {sorted(PROMTOOL_ONLY - set(all_names))}")
    names = [n for n in all_names if n not in PROMTOOL_ONLY]
    modules = [load(p) for p in sorted(Path("scenarios").glob("[0-9]*.py"))]
    if sorted(names) != sorted(m.RULE for m in modules) or len(names) != len(set(names)):
        raise ValueError(f"expected exactly one scenario per alert: {names}, got {[m.RULE for m in modules]}")
    for m in modules:
        if not m.EXTRA <= set(all_names) - {m.RULE}:
            raise ValueError(f"invalid companion in {m.RULE}")
    unknown = set(selected) - set(names) - {m.__name__ for m in modules}
    if unknown:
        raise ValueError(f"unknown scenarios: {sorted(unknown)}")
    chosen = [m for m in modules if not selected or m.RULE in selected or m.__name__ in selected]
    long_cases = [m for m in chosen if getattr(m, "LONG", False)]
    if selected and long_cases and not LONG:
        raise ValueError(f"{[m.RULE for m in long_cases]} is long: set CASALERT_LONG=1")
    return [m for m in chosen if LONG or not getattr(m, "LONG", False)]


def precondition(m, row):
    deadline = time.monotonic() + HEALTHY_BOUND
    while True:
        active, firing = lib.alerts()
        row["active"] = sorted(active)
        problems = []
        for expression in ('up{job="clickhouse"} == 1', "ClickHouseAsyncMetrics_CASDiskIsLive_cas == 1"):
            missing = set(lib.SERVERS) - lib.instances(expression)
            if missing:
                problems.append(f"{expression} missing on {sorted(missing)}")
        if firing:
            problems.append(f"firing {sorted(firing)}")
        if getattr(m, "BEFORE_FIRST_GC", False):
            if lib.query("ClickHouseAsyncMetrics_CASGCLastSuccessAgeSeconds_cas"):
                raise RuntimeError("missed the first GC round")
        else:
            if len(lib.instances("ClickHouseAsyncMetrics_CASGCIsLeader_cas == 1")) != 1:
                problems.append("expected one GC leader")
            if not lib.query("ClickHouseAsyncMetrics_CASPoolServerRootsLive_cas == 3"):
                problems.append("waiting for three live roots")
            if lib.instances('up{job="clickhouse"} offset 2m == 1') != set(lib.SERVERS):
                problems.append("waiting for two minutes of scrape history")
        if time.monotonic() >= deadline:
            raise TimeoutError(f"{problems}, active alerts {sorted(active)}")
        if not problems:
            return
        time.sleep(min(2, max(0, deadline - time.monotonic())))


def phase(m, row, action, bound):
    """Keep sampling during blocking SQL and Docker calls, including recovery."""
    injecting = action == m.inject
    errors = []

    def invoke():
        try:
            action()
        except Exception as error:
            errors.append(error)

    log(f"{m.RULE} {action.__name__} (bound {bound}s)")
    worker = threading.Thread(target=invoke, daemon=True)
    start = time.monotonic()
    worker.start()
    while True:
        completed = not worker.is_alive()
        active, firing = lib.alerts()
        elapsed = time.monotonic() - start
        row["active"] = sorted(active)
        row["extra"] = sorted(set(row["extra"]) | (firing - {m.RULE}))
        if completed and errors:
            raise RuntimeError(f"{action.__name__}: {errors[0]}") from errors[0]
        if elapsed > bound:
            raise TimeoutError(f"{action.__name__} exceeded {bound}s, active {sorted(active)}")
        if injecting:
            if m.RULE in firing and row["fired_s"] is None:
                row["fired_s"] = round(elapsed)
            if completed and row["fired_s"] is not None:
                return
        else:
            for name in firing:
                row["last_firing_after_recovery_s"][name] = round(elapsed)
            if completed and m.RULE not in active:
                row["resolved_s"] = round(elapsed)
                return
        time.sleep(1)


def exercise(path, slot, row, pipe):
    lib.slot = slot
    m = load(path)
    try:
        if not getattr(m, "BEFORE_FIRST_GC", False):
            lib.seed()
        start = time.monotonic()
        precondition(m, row)
        row["wait_s"] = round(time.monotonic() - start)
        row["status"] = "FAIL"
        phase(m, row, m.inject, m.FIRE_BOUND)
        phase(m, row, m.recover, m.RESOLVE_BOUND)
        if set(row["extra"]) <= m.EXTRA:
            row["status"] = "PASS"
    except Exception as error:
        row["notes"].append(repr(error))
    unexpected = set(row["extra"]) - m.EXTRA
    if unexpected:
        row["notes"].append(f"undeclared firing alerts {sorted(unexpected)}")
    pipe.send(row)


def run_one(model, m, slot):
    row = dict(
        rule=m.RULE,
        status="FAIL precondition",
        fired_s=None,
        resolved_s=None,
        extra=[],
        last_firing_after_recovery_s={},
        notes=[],
    )
    if hasattr(m, "NOT_REPRODUCIBLE"):
        row.update(status="not reproducible here", notes=[m.NOT_REPRODUCIBLE])
        return row
    config = stand.project(model, [slot])
    log(f"{m.RULE} starting pool {slot}: {m.FAULT}")
    start = time.monotonic()
    try:
        stand.down(config)
        stand.up(config)
        context = multiprocessing.get_context("spawn")
        reader, writer = context.Pipe(False)
        with reader, writer:
            child = context.Process(target=exercise, args=(Path(m.__file__), slot, row, writer))
            child.start()
            writer.close()
            child.join(HEALTHY_BOUND + m.FIRE_BOUND + m.RESOLVE_BOUND + 90)
            if child.is_alive():
                child.kill()
                child.join()
                row.update(status="FAIL", notes=["scenario watchdog timed out"])
            elif child.exitcode:
                row.update(status="FAIL", notes=[f"worker exited {child.exitcode}"])
            else:
                row = reader.recv()
    except Exception as error:
        row["notes"].append(repr(error))
    row["elapsed_s"] = round(time.monotonic() - start)
    return row


def print_table(rows):
    table = [["Rule", "Fired after s", "Resolved after s", "Extra alerts", "Result"]]
    for r in rows:
        times = [str(r[k]) if r[k] is not None else "-" for k in ("fired_s", "resolved_s")]
        table.append([r["rule"], *times, ",".join(r["extra"]) or "-", r["status"]])
    widths = [max(map(len, column)) for column in zip(*table)]
    for line in table:
        print("  ".join(value.ljust(width) for value, width in zip(line, widths)))
    for r in rows:
        for note in r["notes"]:
            print(r["rule"], note)


def run_suite(args, output):
    if not os.getenv("CASALERT_BIN") and not os.getenv("CASALERT_IMAGE"):
        raise ValueError("set CASALERT_BIN or CASALERT_IMAGE")
    if not 1 <= JOBS <= stand.MAX_JOBS:
        raise ValueError(f"CASALERT_JOBS must be 1..{stand.MAX_JOBS}")
    modules = scenarios(args)
    model = stand.template()
    all_pools = stand.project(model, range(stand.MAX_JOBS))
    slots = queue.Queue()
    for slot in range(JOBS):
        slots.put(slot)

    def run(m):
        slot = slots.get()
        try:
            return run_one(model, m, slot)
        finally:
            slots.put(slot)

    rows = {}
    stand.down(all_pools)
    try:
        # Start the long windows first so shorter cases can finish alongside them.
        order = sorted(modules, key=lambda m: -m.FIRE_BOUND - m.RESOLVE_BOUND) if JOBS > 1 else modules
        with concurrent.futures.ThreadPoolExecutor(JOBS) as pool:
            for future in concurrent.futures.as_completed([pool.submit(run, m) for m in order]):
                row = future.result()
                print(json.dumps(row), file=output, flush=True)
                log(f"{row['rule']} {row['status']} {row['notes']}")
                rows[row["rule"]] = row
        print_table([rows[m.RULE] for m in modules])
    finally:
        stand.down(all_pools)
    return int(any(r["status"].startswith("FAIL") for r in rows.values()))


def main(args):
    RESULTS.mkdir(exist_ok=True)
    with (RESULTS / ".lock").open("w") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            print("another run holds results/.lock", file=sys.stderr)
            return 1
        if args == ["down"]:
            stand.down(stand.project(stand.template(), range(stand.MAX_JOBS)))
            return 0
        stamp = os.getenv("CASALERT_RUN_ID") or time.strftime("run-%Y%m%dT%H%M%S")
        if not re.fullmatch(r"[a-zA-Z0-9_-]+", stamp):
            raise ValueError("invalid run id")
        start = time.monotonic()
        rc = 2
        with (RESULTS / f"{stamp}.jsonl").open("x") as output:
            try:
                rc = run_suite(args, output)
            except Exception as error:
                print(f"Suite failed: {error}", file=sys.stderr)
            finally:
                total = round(time.monotonic() - start)
                print(f"Total {total}s")
                (RESULTS / f"{stamp}.done").write_text(f"rc={rc} total_s={total}\n")
        return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
