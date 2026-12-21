import lib

RULE = "CasOtherGetErrors"
FAULT = "503 on ref catalog GET during FSCK"
FIRE_BOUND = 100
RESOLVE_BOUND = 120
EXTRA = {"CasRequestGaveUp", "CasGcRoundsFailed", "CasFsckRunFailed"}


def inject():
    lib.proxy(503, ["GET"], "/cas/ref_catalog")
    lib.sql("ch1", "SYSTEM CAS FSCK cas", expected_error="pool/cas/ref_catalog")


def recover():
    lib.reset()
    lib.clean_scan()
