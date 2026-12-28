import lib

RULE = "CasFsckRunFailed"
FAULT = "503 on the blob listing during FSCK, so the run throws"
FIRE_BOUND = 90
RESOLVE_BOUND = 690
EXTRA = set()


def inject():
    lib.proxy(503, ["GET"], "prefix=pool/blobs/")
    lib.sql("ch1", "SYSTEM CAS FSCK cas", timeout=90, expected_error="DB::Exception")


def recover():
    lib.reset()
    lib.clean_scan()
