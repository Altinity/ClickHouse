import lib

RULE = "CasGcNoFirstSuccess"
FAULT = "503 on server-root LIST before the first GC round"
FIRE_BOUND = 720
RESOLVE_BOUND = 200
EXTRA = {"CasServerRootListErrors", "CasGcRoundsFailed", "CasRequestGaveUp"}
BEFORE_FIRST_GC = True


def inject():
    lib.proxy(503, ["GET"], "prefix=pool/gc/server-roots")


def recover():
    lib.reset()
