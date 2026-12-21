import lib

RULE = "CasServerRootListErrors"
FAULT = "503 on server-root LIST"
FIRE_BOUND = 120
RESOLVE_BOUND = 120
EXTRA = {"CasGcRoundsFailed"}


def inject():
    lib.proxy(503, ["GET"], "prefix=pool/gc/server-roots")


def recover():
    lib.reset()
