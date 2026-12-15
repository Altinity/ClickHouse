import lib

RULE = "CasServerDown"
FAULT = "kill a GC follower"
FIRE_BOUND = 100
RESOLVE_BOUND = 120
EXTRA = {"CasPoolMemberMissing", "CasMountsFencedByGC"}


def inject():
    global victim
    victim = lib.follower()
    lib.docker("kill", victim)


def recover():
    lib.docker("start", victim)
