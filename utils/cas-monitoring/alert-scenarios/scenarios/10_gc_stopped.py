import lib

RULE = "CasGcStopped"
FAULT = "stop GC on a follower"
FIRE_BOUND = 170
RESOLVE_BOUND = 90
EXTRA = set()


def inject():
    lib.sql(lib.follower(), "SYSTEM CAS GC STOP cas")


def recover():
    lib.gc("START")
