import lib

RULE = "CasGcRoundSlow"
FAULT = "delay store requests except mount traffic by 3 s"
FIRE_BOUND = 420
RESOLVE_BOUND = 300
EXTRA = {
    "CasGcSuccessStale",
    "CasOtherGetErrors",
    "CasServerRootListErrors",
    "CasRequestGaveUp",
    "CasGcRoundsFailed",
    "CasStoreErrorRatioHigh",
}


def inject():
    lib.proxy("slow", ["GET", "PUT", "HEAD", "POST"], "", exclude="/mount")


def recover():
    lib.reset()
