import lib

RULE = "CasRefAppendStuck"
FAULT = "503 on ref-log write and read-back during an insert"
FIRE_BOUND = 150
RESOLVE_BOUND = 690
EXTRA = {"CasRequestGaveUp", "CasGcRoundsFailed", "CasGcSuccessStale"}


def inject():
    lib.proxy(503, ["GET", "PUT", "HEAD"], "/_log/")
    lib.insert(expected_error="CAS ref-log")


def recover():
    lib.reset()
    lib.insert()
