import lib

RULE = "CasGcRoundsFailed"
FAULT = "503 on server-root LIST until a round fails"
FIRE_BOUND = 160
RESOLVE_BOUND = 690
EXTRA = {"CasServerRootListErrors", "CasGcSuccessStale", "CasRequestGaveUp"}


def inject():
    lib.proxy(503, ["GET"], "prefix=pool/gc/server-roots")


def recover():
    lib.reset()
