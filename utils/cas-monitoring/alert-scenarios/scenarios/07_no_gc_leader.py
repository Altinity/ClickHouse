import lib

RULE = "CasNoGcLeader"
FAULT = "stop GC on all servers"
FIRE_BOUND = 240
RESOLVE_BOUND = 240
EXTRA = {"CasGcStopped", "CasGcStoppedEverywhere", "CasGcSuccessStale"}


def inject():
    lib.gc("STOP")


def recover():
    lib.gc("START")
