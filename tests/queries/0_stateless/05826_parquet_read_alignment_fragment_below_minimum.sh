#!/usr/bin/env bash
# Tags: no-fasttest

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

USER_FILES_PATH=$($CLICKHOUSE_CLIENT_BINARY --query "select _path,_file from file('nonexist.txt', 'CSV', 'val1 char')" 2>&1 | grep Exception | awk '{gsub("/nonexist.txt","",$9); print $9}')
WORKING_DIR="${USER_FILES_PATH}/${CLICKHOUSE_TEST_UNIQUE_NAME}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/fragment_below_minimum.parquet"

# The anti-fragmentation guard of `input_format_parquet_read_alignment_bytes` must not let a cut leave a read task
# that is smaller than `input_format_parquet_read_alignment_min_bytes`. The guard measures the bytes before the cut,
# but a read task can take only the ranges within `4 * input_format_parquet_local_file_min_bytes_for_seek` bytes of the
# range that starts it. Here the seek threshold is 64 KiB, so such a task takes about 5 column chunks (about 300 KiB),
# while the guard, walking back from the cut, measures more than the minimum of 512 KiB.
#
# The stride is 1 MiB. The file has 12 column chunks of about 60 KB each, contiguous, and the last of them crosses the
# boundary. The columns are stored in the reverse order of the file, so the reader requests the chunk that crosses the
# boundary first, and the ranges before it are not read yet when the cut is decided.
python3 - "${DATA_FILE}" <<'EOF'
import struct
import sys

ROWS = 512
COLUMNS = 12
CHUNK_SIZE = 60 * 1024
STRIDE = 1024 * 1024
START = STRIDE - 680 * 1024  # the file before the first chunk is zeros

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
BYTE_ARRAY = 6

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

def make_chunk():
    # PLAIN BYTE_ARRAY: each value is a 4-byte length and the bytes. The chunk is about CHUNK_SIZE bytes.
    value_len = (CHUNK_SIZE - 30) // ROWS - 4
    values = b"".join(struct.pack("<I", value_len) + b"x" * value_len for _ in range(ROWS))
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

chunk = make_chunk()
chunk_len = len(chunk)
offsets = [0] * COLUMNS
pos = START
for i in reversed(range(COLUMNS)):
    offsets[i] = pos
    pos += chunk_len

names = ["s%d" % i for i in range(COLUMNS)]
schema = [struct_([(4, BINARY, string("schema")), (5, I32, i32(COLUMNS))])]
for name in names:
    schema.append(struct_([(1, I32, i32(BYTE_ARRAY)), (3, I32, i32(0)), (4, BINARY, string(name))]))  # REQUIRED

def column_chunk(i):
    meta = struct_([
        (1, I32, i32(BYTE_ARRAY)),
        (2, LIST, small_list(I32, [i32(0)])),                         # encodings: PLAIN
        (3, LIST, small_list(BINARY, [string(names[i])])),            # path_in_schema
        (4, I32, i32(0)),                                             # UNCOMPRESSED
        (5, I64, i64(ROWS)),                                          # num_values
        (6, I64, i64(chunk_len)),                                     # total_uncompressed_size
        (7, I64, i64(chunk_len)),                                     # total_compressed_size
        (9, I64, i64(offsets[i])),                                    # data_page_offset
    ])
    return struct_([(2, I64, i64(offsets[i])), (3, STRUCT, meta)])

row_group = struct_([
    (1, LIST, small_list(STRUCT, [column_chunk(i) for i in range(COLUMNS)])),
    (2, I64, i64(COLUMNS * chunk_len)),
    (3, I64, i64(ROWS)),
])
file_metadata = struct_([
    (1, I32, i32(1)),
    (2, LIST, small_list(STRUCT, schema)),
    (3, I64, i64(ROWS)),
    (4, LIST, small_list(STRUCT, [row_group])),
    (6, BINARY, string("test")),
])

with open(sys.argv[1], "wb") as f:
    f.write(b"PAR1")
    f.write(b"\0" * (START - 4))
    # The chunks are written in the order of the file offsets: the column COLUMNS - 1 is the first one.
    for i in reversed(range(COLUMNS)):
        f.write(chunk)
    f.write(file_metadata + struct.pack("<I", len(file_metadata)) + b"PAR1")
EOF

STRIDE=1048576
# A read task that ends in the last 64 KiB before the boundary, shorter than the minimum, is a fragment that the cut
# left in front of the boundary.
MIN=524288
COMMON="input_format_parquet_use_native_reader_v3 = 1, max_threads = 1, input_format_parquet_local_file_min_bytes_for_seek = 65536"

run()
{
    ${CLICKHOUSE_CLIENT} --send_logs_level=test -q "
      SELECT sum(cityHash64(*))
      FROM file('${DATA_FILE}', Parquet)
      SETTINGS ${COMMON}, $2
    " 2> "${WORKING_DIR}/$1.log"
}

# Prints the number of read tasks that end in the last 64 KiB before the boundary and are shorter than MIN.
count_fragments()
{
    awk -v stride="${STRIDE}" -v min_part="${MIN}" '
      /ParquetPrefetcher.*Read task: / {
        match($0, /offset=[0-9]+/);  offset = substr($0, RSTART + 7, RLENGTH - 7) + 0;
        match($0, /length=[0-9]+/);  length_ = substr($0, RSTART + 7, RLENGTH - 7) + 0;
        end = offset + length_;
        if (end > stride - 65536 && end <= stride && length_ < min_part)
          fragments += 1;
      }
      END { print fragments + 0 }' "${WORKING_DIR}/$1.log"
}

echo "-- read alignment off"
run off "input_format_parquet_read_alignment_bytes = 0"

echo "-- aligned, the minimum is 1: the cut is made and leaves a fragment"
run control "input_format_parquet_read_alignment_bytes = ${STRIDE}, input_format_parquet_read_alignment_min_bytes = 1"
[ "$(count_fragments control)" -gt 0 ] && echo "ok" || echo "fail: the layout does not produce a fragment"

echo "-- aligned, the minimum is 512 KiB: no cut leaves a fragment shorter than the minimum"
run guarded "input_format_parquet_read_alignment_bytes = ${STRIDE}, input_format_parquet_read_alignment_min_bytes = ${MIN}"
[ "$(count_fragments guarded)" -eq 0 ] && echo "ok" || echo "fail: fragments=$(count_fragments guarded)"

rm -rf "${WORKING_DIR}"
