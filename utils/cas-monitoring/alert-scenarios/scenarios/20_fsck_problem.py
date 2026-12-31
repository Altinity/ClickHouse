import lib

RULE = "CasFsckProblem"
FAULT = "remove a referenced blob and scan the pool"
FIRE_BOUND = 90
RESOLVE_BOUND = 100
EXTRA = {"CasFsckIncomplete"}


def inject():
    global key
    key = lib.remove_object("blobs")
    if lib.fsck() != "Failed":
        raise RuntimeError("expected a failed FSCK report")


def recover():
    lib.restore_object(key)
