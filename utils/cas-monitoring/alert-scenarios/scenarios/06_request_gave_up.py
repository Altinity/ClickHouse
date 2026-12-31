import lib

RULE = "CasRequestGaveUp"
FAULT = "503 on ref-log write and read-back until retries run out"
FIRE_BOUND = 180
RESOLVE_BOUND = 390
EXTRA = {"CasRefAppendStuck", "CasGcRoundsFailed", "CasGcSuccessStale"}


def inject():
    lib.proxy(503, ["GET", "PUT", "HEAD"], "/_log/")
    lib.insert(expected_error="CAS ref-log")


def recover():
    lib.reset()
    lib.insert()
