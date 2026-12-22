#!/usr/bin/env bash
# Tags: no-fasttest

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

USER_FILES_PATH=$($CLICKHOUSE_CLIENT_BINARY --query "select _path,_file from file('nonexist.txt', 'CSV', 'val1 char')" 2>&1 | grep Exception | awk '{gsub("/nonexist.txt","",$9); print $9}')
WORKING_DIR="${USER_FILES_PATH}/${CLICKHOUSE_TEST_UNIQUE_NAME}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/short_before_long.parquet"

# The anti-fragmentation guard of `input_format_parquet_read_alignment_bytes` must measure the fragment that the
# cut actually leaves. Here a short column chunk (5015 bytes) is followed by a long one (320015 bytes) that spans
# several multiples of the stride 65536. The last multiple inside the pair is far after the end of the short
# chunk, but the cut leaves only the short chunk before the long one, so with `input_format_parquet_read_alignment_min_bytes`
# of 32768 the cut must be skipped: otherwise the short chunk is read as a separate tiny request.
python3 - "${DATA_FILE}" <<'EOF'
import struct
import sys

ROWS = 40000
SHORT_OFFSET = 58000   # the short chunk is [58000, 63015), before the multiple 65536
GAP = 100              # the long chunk starts after the short one, 100 bytes later

def varint(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)

def zigzag(n):
    return varint((n << 1) ^ (n >> 63))

# Thrift compact protocol: a struct is a list of (field id, type, encoded value) in the order of ids.
I32, I64, BINARY, LIST, STRUCT = 5, 6, 8, 9, 12

def struct_(fields):
    out = bytearray()
    last = 0
    for fid, ftype, value in sorted(fields, key=lambda f: f[0]):
        out.append(((fid - last) << 4) | ftype)  # all ids here are consecutive or within 15
        out += value
        last = fid
    out.append(0)
    return bytes(out)

def i32(n): return zigzag(n)
def i64(n): return zigzag(n)
def string(s): return varint(len(s)) + s.encode()
def small_list(elem_type, items):
    assert len(items) < 15
    return bytes([(len(items) << 4) | elem_type]) + b"".join(items)

def make_chunk(values):
    header = struct_([
        (1, I32, i32(0)),                      # DATA_PAGE
        (2, I32, i32(len(values))),            # uncompressed_page_size
        (3, I32, i32(len(values))),            # compressed_page_size
        (5, STRUCT, struct_([
            (1, I32, i32(ROWS)),               # num_values
            (2, I32, i32(0)),                  # PLAIN
            (3, I32, i32(3)),                  # RLE
            (4, I32, i32(3)),                  # RLE
        ])),
    ])
    return header + values

short_chunk = make_chunk(b"\x55" * (ROWS // 8))           # BOOLEAN, bit-packed: 20000 values are true
long_chunk = make_chunk(struct.pack("<%dq" % ROWS, *range(ROWS)))
long_offset = SHORT_OFFSET + len(short_chunk) + GAP

schema = [
    struct_([(4, BINARY, string("schema")), (5, I32, i32(2))]),
    struct_([(1, I32, i32(0)), (3, I32, i32(0)), (4, BINARY, string("s"))]),  # BOOLEAN, REQUIRED
    struct_([(1, I32, i32(2)), (3, I32, i32(0)), (4, BINARY, string("l"))]),  # INT64, REQUIRED
]

def column_chunk(ptype, name, chunk, offset):
    meta = struct_([
        (1, I32, i32(ptype)),
        (2, LIST, small_list(I32, [i32(0)])),                         # encodings: PLAIN
        (3, LIST, small_list(BINARY, [string(name)])),                # path_in_schema
        (4, I32, i32(0)),                                             # UNCOMPRESSED
        (5, I64, i64(ROWS)),                                          # num_values
        (6, I64, i64(len(chunk))),                                    # total_uncompressed_size
        (7, I64, i64(len(chunk))),                                    # total_compressed_size
        (9, I64, i64(offset)),                                        # data_page_offset
    ])
    return struct_([(2, I64, i64(offset)), (3, STRUCT, meta)])

row_group = struct_([
    (1, LIST, bytes([0x20 | STRUCT]) + column_chunk(0, "s", short_chunk, SHORT_OFFSET) + column_chunk(2, "l", long_chunk, long_offset)),
    (2, I64, i64(len(short_chunk) + len(long_chunk))),
    (3, I64, i64(ROWS)),
])
file_metadata = struct_([
    (1, I32, i32(1)),
    (2, LIST, bytes([0x30 | STRUCT]) + b"".join(schema)),
    (3, I64, i64(ROWS)),
    (4, LIST, small_list(STRUCT, [row_group])),
    (6, BINARY, string("test")),
])

with open(sys.argv[1], "wb") as f:
    f.write(b"PAR1")
    f.write(b"\0" * (SHORT_OFFSET - 4))
    f.write(short_chunk)
    f.write(b"\0" * GAP)
    f.write(long_chunk)
    f.write(file_metadata + struct.pack("<I", len(file_metadata)) + b"PAR1")
EOF

STRIDE=65536
COMMON="input_format_parquet_use_native_reader_v3 = 1, input_format_parquet_local_file_min_bytes_for_seek = 1048576, max_threads = 1, input_format_parquet_read_alignment_bytes = ${STRIDE}"

run()
{
    ${CLICKHOUSE_CLIENT} --send_logs_level=test -q "
      SELECT sum(toUInt8(s)), sum(l) FROM file('${DATA_FILE}', Parquet)
      SETTINGS ${COMMON}, $1
    " 2> "${WORKING_DIR}/log"
}

# The number of read tasks that are made of a single range and are shorter than $1 bytes.
count_short_tasks()
{
    awk -v limit="$1" '
      /ParquetPrefetcher.*Read task: / {
        match($0, /length=[0-9]+/);  length_ = substr($0, RSTART + 7, RLENGTH - 7) + 0;
        match($0, /ranges=[0-9]+/);  ranges = substr($0, RSTART + 7, RLENGTH - 7) + 0;
        if (ranges == 1 && length_ < limit)
          short_ += 1;
      }
      END { print short_ + 0 }' "${WORKING_DIR}/log"
}

echo "-- the minimum is 1: the pair is cut, the short chunk is a separate task"
run "input_format_parquet_read_alignment_min_bytes = 1"
[ "$(count_short_tasks 32768)" -gt 0 ] && echo "ok" || echo "fail"

echo "-- the minimum is 32768: the cut would leave only the short chunk, it is skipped"
run "input_format_parquet_read_alignment_min_bytes = 32768"
[ "$(count_short_tasks 32768)" -eq 0 ] && echo "ok" || echo "fail"

rm -rf "${WORKING_DIR}"
