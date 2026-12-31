import lib

RULE = "CasConnectFailures"
FAULT = "stop the proxy until connection attempts fail"
FIRE_BOUND = 90
RESOLVE_BOUND = 130
EXTRA = {
    "CasServerRootCasErrors",
    "CasServerRootListErrors",
    "CasOtherGetErrors",
    "CasGcRoundsFailed",
    "CasRequestGaveUp",
    "CasWritesPaused",
    "CasMountLeaseTrouble",
}


def inject():
    lib.docker("stop", "s3proxy")


def recover():
    lib.docker("start", "s3proxy")
