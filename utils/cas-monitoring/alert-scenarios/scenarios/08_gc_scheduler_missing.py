import lib

RULE = "CasGcSchedulerMissing"
FAULT = "stop all servers"
FIRE_BOUND = 420
RESOLVE_BOUND = 180
EXTRA = {"CasServerDown", "CasPoolMemberMissing", "CasWritesPaused"}


def inject():
    for server in lib.SERVERS:
        lib.docker("stop", server)


def recover():
    for server in lib.SERVERS:
        lib.docker("start", server)
