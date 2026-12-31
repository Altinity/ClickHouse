import lib

RULE = "CasBlobPublishGaveUp"
FAULT = "503 on blob PUT during an insert until the upload gives up"
FIRE_BOUND = 180
RESOLVE_BOUND = 390
EXTRA = set()


def inject():
    lib.proxy(503, ["PUT"], "/blobs/")
    lib.insert(expected_error="remained ambiguous")


def recover():
    lib.reset()
    lib.insert()
