import time

import lib

RULE = "CasGcRoundRunningTooLong"
FAULT = "delay store requests except mount traffic by 3 s while GC reads a long backlog of ref-log changes"
LONG = True
FIRE_BOUND = 3000
RESOLVE_BOUND = 600
EXTRA = {
    "CasGcRoundSlow",
    "CasGcRoundsFailed",
    "CasGcStopped",
    "CasGcStoppedEverywhere",
    "CasGcSuccessStale",
    "CasOtherGetErrors",
    "CasRequestGaveUp",
    "CasServerRootListErrors",
    "CasStoreErrorRatioHigh",
}


def inject():
    lib.gc("STOP")
    lib.backlog(tables=600, inserts=2)
    lib.proxy("slow", ["GET", "PUT", "HEAD", "POST"], "", exclude="/mount", delay_s=3)
    lib.gc("START")


def recover():
    lib.reset()
    # The long round must end by itself: a Failed or Cancelled round would mean another rule fired.
    deadline = time.monotonic() + 300
    while time.monotonic() < deadline:
        for server in lib.SERVERS:
            lib.sql(server, "SYSTEM FLUSH LOGS")
        rows = lib.sql(
            "ch1",
            "SELECT server_root_id, status, round(duration_microseconds / 1e6) "
            "FROM clusterAllReplicas('cas_alert', system.cas_gc_log) "
            "WHERE event_type = 'RoundFinish' AND duration_microseconds > 900e6",
        )
        if rows.strip():
            print("long round:", rows.strip().replace("\t", " "), flush=True)
            if "\tOk\t" not in rows:
                raise RuntimeError(f"the long round did not end Ok: {rows}")
            return
        time.sleep(2)
    raise RuntimeError("no finished GC round over 900 s")
