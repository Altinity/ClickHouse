import lib

RULE = "CasPoolMemberMissing"
FAULT = "kill a follower and insert after GC fences it"
FIRE_BOUND = 360
RESOLVE_BOUND = 240
EXTRA = {"CasServerDown", "CasMountsFencedByGC"}


def inject():
    global victim, member
    victim, member = lib.choose_member()
    lib.docker("kill", victim)
    lib.wait_for_member(member, "Fenced")
    # Idle rounds can skip publishing pool statistics. Give the next round a change to process.
    lib.insert()


def recover():
    lib.docker("start", victim)
    lib.wait_for_member(member, "Live")
    lib.insert()
