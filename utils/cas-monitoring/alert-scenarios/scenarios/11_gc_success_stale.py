import lib

RULE = "CasGcSuccessStale"
FAULT = "stop GC on all servers"
FIRE_BOUND = 180
RESOLVE_BOUND = 240
EXTRA = {"CasGcStopped", "CasGcStoppedEverywhere", "CasNoGcLeader"}


def inject():
    lib.gc("STOP")


def recover():
    lib.gc("START")
