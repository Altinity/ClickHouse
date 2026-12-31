import time

import lib

RULE = "CasStoreErrorRatioHigh"
FAULT = "503 on blob GET while queries keep reading, so over 5% of store requests fail"
FIRE_BOUND = 180
RESOLVE_BOUND = 150
EXTRA = set()


def inject():
    lib.proxy(503, ["GET"], "/blobs/")
    deadline = time.monotonic() + FIRE_BOUND - 30
    while RULE not in lib.alerts()[1] and time.monotonic() < deadline:
        try:
            lib.sql("ch1", "SELECT sum(length(payload)) FROM t SETTINGS use_uncompressed_cache = 0", timeout=30)
        except (RuntimeError, OSError):
            pass


def recover():
    lib.reset()
