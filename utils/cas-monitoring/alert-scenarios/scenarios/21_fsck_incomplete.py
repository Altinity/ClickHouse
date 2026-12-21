import lib

RULE = "CasFsckIncomplete"
FAULT = "remove a referenced manifest and scan the pool"
FIRE_BOUND = 90
RESOLVE_BOUND = 100
EXTRA = {"CasFsckProblem"}


def inject():
    global key
    key = lib.remove_object("cas/manifests")
    if lib.fsck() != "Failed":
        raise RuntimeError("expected a failed FSCK report")


def recover():
    lib.restore_object(key)
