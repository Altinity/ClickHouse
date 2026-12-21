import lib

RULE = "CasMountsFencedByGC"
FAULT = "kill a GC follower"
FIRE_BOUND = 300
RESOLVE_BOUND = 390
EXTRA = {"CasServerDown", "CasPoolMemberMissing"}


def inject():
    global victim
    victim = lib.follower()
    lib.docker("kill", victim)


def recover():
    lib.docker("start", victim)
