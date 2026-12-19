#!/usr/bin/env bash
# Tags: no-fasttest

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

USER_FILES_PATH=$($CLICKHOUSE_CLIENT_BINARY --query "select _path,_file from file('nonexist.txt', 'CSV', 'val1 char')" 2>&1 | grep Exception | awk '{gsub("/nonexist.txt","",$9); print $9}')
WORKING_DIR="${USER_FILES_PATH}/${CLICKHOUSE_TEST_UNIQUE_NAME}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/overlapping.parquet"

# The column chunks of a Parquet file are not supposed to overlap, but the reader does not check it. Many columns
# whose chunks are the same bytes give many identical ranges that all cross a multiple of
# `input_format_parquet_read_alignment_bytes` and start less than `input_format_parquet_read_alignment_min_bytes`
# before it. The decision to cut the coalescing must stay fast for them: its cost must not grow exponentially with
# the number of such ranges.
python3 - "${DATA_FILE}" <<'EOF'
import struct
import sys

COLUMNS = 48
ROWS = 40000  # 320000 bytes: the chunk starts at offset 4 and crosses the multiple 262144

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
def list_(elem_type, items):
    assert len(items) >= 15
    return bytes([0xF0 | elem_type]) + varint(len(items)) + b"".join(items)
def small_list(elem_type, items):
    assert len(items) < 15
    return bytes([(len(items) << 4) | elem_type]) + b"".join(items)

values = struct.pack("<%dq" % ROWS, *range(ROWS))
page_header = struct_([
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
chunk = page_header + values
chunk_offset = 4

names = ["c%d" % i for i in range(COLUMNS)]
schema = [struct_([(4, BINARY, string("schema")), (5, I32, i32(COLUMNS))])]
for name in names:
    schema.append(struct_([(1, I32, i32(2)), (3, I32, i32(0)), (4, BINARY, string(name))]))  # INT64, REQUIRED

def column_chunk(name):
    meta = struct_([
        (1, I32, i32(2)),                                             # INT64
        (2, LIST, small_list(I32, [i32(0)])),                         # encodings: PLAIN
        (3, LIST, small_list(BINARY, [string(name)])),                # path_in_schema
        (4, I32, i32(0)),                                             # UNCOMPRESSED
        (5, I64, i64(ROWS)),                                          # num_values
        (6, I64, i64(len(chunk))),                                    # total_uncompressed_size
        (7, I64, i64(len(chunk))),                                    # total_compressed_size
        (9, I64, i64(chunk_offset)),                                  # data_page_offset: the same for all columns
    ])
    return struct_([(2, I64, i64(chunk_offset)), (3, STRUCT, meta)])

row_group = struct_([
    (1, LIST, list_(STRUCT, [column_chunk(name) for name in names])),
    (2, I64, i64(len(chunk))),
    (3, I64, i64(ROWS)),
])
file_metadata = struct_([
    (1, I32, i32(1)),
    (2, LIST, list_(STRUCT, schema)),
    (3, I64, i64(ROWS)),
    (4, LIST, small_list(STRUCT, [row_group])),
    (6, BINARY, string("test")),
])

with open(sys.argv[1], "wb") as f:
    f.write(b"PAR1" + chunk + file_metadata + struct.pack("<I", len(file_metadata)) + b"PAR1")
EOF

# Reading all the columns registers one range for each of them.
QUERY="SELECT sum(cityHash64(*)) FROM file('${DATA_FILE}', Parquet)"
COMMON="input_format_parquet_use_native_reader_v3 = 1, input_format_parquet_local_file_min_bytes_for_seek = 1048576, max_threads = 4"

echo "-- read alignment off"
${CLICKHOUSE_CLIENT} -q "${QUERY} SETTINGS ${COMMON}, input_format_parquet_read_alignment_bytes = 0"
echo "-- aligned, the minimum is equal to the stride"
${CLICKHOUSE_CLIENT} -q "${QUERY} SETTINGS ${COMMON}, input_format_parquet_read_alignment_bytes = 262144, input_format_parquet_read_alignment_min_bytes = 262144"
echo "-- aligned, the minimum is 1"
${CLICKHOUSE_CLIENT} -q "${QUERY} SETTINGS ${COMMON}, input_format_parquet_read_alignment_bytes = 262144, input_format_parquet_read_alignment_min_bytes = 1"

rm -rf "${WORKING_DIR}"
