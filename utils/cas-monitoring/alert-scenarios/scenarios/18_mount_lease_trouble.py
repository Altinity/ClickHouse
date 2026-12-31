import time

import lib

RULE = "CasMountLeaseTrouble"
FAULT = "pause a follower until fenced, then return 503 on its remount"
FIRE_BOUND = 300
RESOLVE_BOUND = 690
EXTRA = {"CasServerDown", "CasMountsFencedByGC", "CasWritesPaused", "CasServerRootCasErrors", "CasRequestGaveUp"}


def inject():
    victim, member = lib.choose_member()
    lib.docker("pause", victim)
    try:
        lib.wait_for_member(member, "Fenced")
        # Let GC write the fence. Block only the new epoch needed for the follower to remount.
        lib.proxy(503, ["PUT"], f"/server-roots/{member}/epoch")
    finally:
        lib.docker("unpause", victim)
    while not lib.proxy_hits():
        time.sleep(1)


def recover():
    lib.reset()
