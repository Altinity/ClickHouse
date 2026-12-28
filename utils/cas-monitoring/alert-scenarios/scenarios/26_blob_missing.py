import lib

RULE = "CasBlobMissing"
FAULT = "remove a referenced blob and read the part"
FIRE_BOUND = 90
RESOLVE_BOUND = 690
EXTRA = set()

READ = "SELECT sum(length(payload)) FROM t SETTINGS use_uncompressed_cache = 0"


def inject():
    global key
    key = lib.remove_object("blobs")
    lib.sql("ch1", READ, expected_error="DB::Exception")


def recover():
    lib.restore_object(key)
    lib.sql("ch1", READ)
