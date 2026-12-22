import lib

RULE = "CasWritesPaused"
FAULT = "503 on mount renewal for ch2"
FIRE_BOUND = 150
RESOLVE_BOUND = 150
EXTRA = {
    "CasServerRootCasErrors",
    "CasRequestGaveUp",
    "CasMountLeaseTrouble",
    "CasMountsFencedByGC",
    "CasPoolMemberMissing",
    "CasWritesPausedRepeatedly",
}


def inject():
    lib.proxy(503, ["PUT"], "/server-roots/node2/mount")


def recover():
    lib.reset()
