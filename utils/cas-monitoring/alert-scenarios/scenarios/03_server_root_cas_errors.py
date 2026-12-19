import lib

RULE = "CasServerRootCasErrors"
FAULT = "503 on mount renewal for ch2"
FIRE_BOUND = 90
RESOLVE_BOUND = 180
EXTRA = {"CasWritesPaused", "CasWritesPausedRepeatedly", "CasMountLeaseTrouble", "CasRequestGaveUp"}


def inject():
    lib.proxy(503, ["PUT"], "/server-roots/node2/mount")


def recover():
    lib.reset()
