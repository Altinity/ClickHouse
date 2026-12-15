import lib

RULE = "CasGcStoppedEverywhere"
FAULT = "stop GC on all servers"
FIRE_BOUND = 110
RESOLVE_BOUND = 90
EXTRA = {"CasGcSuccessStale"}


def inject():
    lib.gc("STOP")


def recover():
    lib.gc("START")
