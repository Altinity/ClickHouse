#!/usr/bin/env bash
# Tags: no-fasttest

# A constant subgroup can span more constant-only pages than one local read window.
# Every overlapping page header still has to be checked. An Offset Index hole past the
# first window must fail the same way as decode, including a hole that would otherwise
# return the neighbouring page's constant.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

WORKING_DIR="${CLICKHOUSE_USER_FILES_UNIQUE}"
mkdir -p "${WORKING_DIR}"
DATA_FILE="${WORKING_DIR}/pages.parquet"
HOLE_FILE="${WORKING_DIR}/hole.parquet"
SHIFT_FILE="${WORKING_DIR}/shift.parquet"

${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${DATA_FILE}', Parquet)
  SELECT if(number < 80000, 7, 8)::Int64 AS a
  FROM numbers(120000)
  SETTINGS engine_file_truncate_on_insert = 1, output_format_parquet_row_group_size = 120000,
           output_format_parquet_data_page_size = 1, output_format_parquet_batch_size = 100,
           output_format_parquet_compression_method = 'none', output_format_parquet_write_bloom_filter = 0,
           output_format_parquet_max_dictionary_size = 0
"

STRUCTURE="a Int64"
BASE="max_threads = 1, input_format_parquet_verify_checksums = 0"
TIER2="${BASE}, input_format_parquet_use_column_index_for_constant_columns = 1"

echo "-- valid file, the constant-subchunk path returns the same sum"
${CLICKHOUSE_CLIENT} -q "SELECT sum(a), countIf(a = 7), countIf(a = 8) FROM file('${DATA_FILE}', Parquet, '${STRUCTURE}') SETTINGS ${TIER2}"

cp "${DATA_FILE}" "${HOLE_FILE}"
cp "${DATA_FILE}" "${SHIFT_FILE}"

python3 -I - "${HOLE_FILE}" "${SHIFT_FILE}" <<'PY'
import struct
import sys

CT_STOP, CT_TRUE, CT_FALSE = 0, 1, 2
CT_I8, CT_I16, CT_I32, CT_I64 = 3, 4, 5, 6
CT_DOUBLE, CT_BINARY, CT_LIST, CT_SET, CT_MAP, CT_STRUCT = 7, 8, 9, 10, 11, 12

class Cur:
    def __init__(self, buf, pos):
        self.buf = buf
        self.pos = pos

    def u8(self):
        b = self.buf[self.pos]
        self.pos += 1
        return b

    def varint(self):
        shift = 0
        n = 0
        while True:
            b = self.u8()
            n |= (b & 0x7F) << shift
            if b < 0x80:
                return n
            shift += 7

    def zigzag(self):
        n = self.varint()
        return (n >> 1) ^ -(n & 1)

def skip(cur, ctype):
    if ctype in (CT_TRUE, CT_FALSE):
        return
    if ctype == CT_I8:
        cur.pos += 1
        return
    if ctype in (CT_I16, CT_I32, CT_I64):
        cur.zigzag()
        return
    if ctype == CT_DOUBLE:
        cur.pos += 8
        return
    if ctype == CT_BINARY:
        n = cur.varint()
        cur.pos += n
        return
    if ctype in (CT_LIST, CT_SET):
        header = cur.u8()
        size = header >> 4
        etype = header & 0x0F
        if size == 15:
            size = cur.varint()
        for _ in range(size):
            skip(cur, etype)
        return
    if ctype == CT_MAP:
        size = cur.varint()
        if size:
            types = cur.u8()
            for _ in range(size):
                skip(cur, types >> 4)
                skip(cur, types & 0x0F)
        return
    if ctype == CT_STRUCT:
        read_struct(cur, None)
        return
    raise RuntimeError(f"unknown compact type {ctype}")

def read_struct(cur, visit):
    last = 0
    while True:
        header = cur.u8()
        if header == CT_STOP:
            return
        ctype = header & 0x0F
        delta = header >> 4
        fid = cur.zigzag() if delta == 0 else last + delta
        last = fid
        if visit is not None and visit(cur, fid, ctype):
            continue
        skip(cur, ctype)

def list_size(cur):
    header = cur.u8()
    size = header >> 4
    etype = header & 0x0F
    if size == 15:
        size = cur.varint()
    return size, etype

def encode_zigzag(n):
    zz = (n << 1) ^ (n >> 63)
    out = bytearray()
    while True:
        b = zz & 0x7F
        zz >>= 7
        if zz:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)

def page_spans(path):
    data = bytearray(open(path, "rb").read())
    assert data[:4] == b"PAR1" and data[-4:] == b"PAR1"
    footer_len = struct.unpack_from("<I", data, len(data) - 8)[0]
    footer_start = len(data) - 8 - footer_len
    offset_index_offset = None

    def on_column(cur, fid, ctype):
        nonlocal offset_index_offset
        if fid == 4 and ctype == CT_I64:
            offset_index_offset = cur.zigzag()
            return True
        return False

    def on_row_group(cur, fid, ctype):
        if fid != 1 or ctype != CT_LIST:
            return False
        cols, etype = list_size(cur)
        assert etype == CT_STRUCT
        for _ in range(cols):
            read_struct(cur, on_column)
        return True

    def on_file(cur, fid, ctype):
        if fid != 4 or ctype != CT_LIST:
            return False
        groups, etype = list_size(cur)
        assert etype == CT_STRUCT and groups == 1
        read_struct(cur, on_row_group)
        return True

    read_struct(Cur(data, footer_start), on_file)
    assert offset_index_offset is not None
    spans = []

    def on_page(cur, fid, ctype):
        if fid == 3 and ctype == CT_I64:
            start = cur.pos
            value = cur.zigzag()
            spans.append((start, cur.pos, value))
            return True
        return False

    def on_offset_index(cur, fid, ctype):
        if fid != 1 or ctype != CT_LIST:
            return False
        pages, etype = list_size(cur)
        assert etype == CT_STRUCT
        for _ in range(pages):
            read_struct(cur, on_page)
        return True

    read_struct(Cur(data, offset_index_offset), on_offset_index)
    return data, spans

def patch(path, start_page, shift_rest):
    data, spans = page_spans(path)
    assert len(spans) > start_page, (path, len(spans), start_page)
    last = len(spans) if shift_rest else start_page + 1
    for page_idx in range(start_page, last):
        start, end, value = spans[page_idx]
        encoded = encode_zigzag(value + 10)
        assert end - start == len(encoded), (page_idx, value, end - start, len(encoded))
        data[start:end] = encoded
    open(path, "wb").write(data)

# Page 400 starts at row 40000, inside the constant run of 7 and past the first local
# header window. The shifted file also moves every later page, so only the preceding
# page's claimed span disagrees with its header.
patch(sys.argv[1], 400, False)
patch(sys.argv[2], 800, True)
PY

expect_mismatch()
{
    ${CLICKHOUSE_CLIENT} -q "SELECT sum(a) FROM file('$1', Parquet, '${STRUCTURE}') SETTINGS $2" 2>&1 \
        | grep -o -m1 "doesn't match offset index" || echo "missing error"
}

echo "-- hole past the first header window, decode path"
expect_mismatch "${HOLE_FILE}" "${BASE}, input_format_parquet_use_column_index_for_constant_columns = 0"

echo "-- hole past the first header window, constant-subchunk path"
expect_mismatch "${HOLE_FILE}" "${TIER2}"

echo "-- shifted hole that would return the wrong constant, decode path"
expect_mismatch "${SHIFT_FILE}" "${BASE}, input_format_parquet_max_block_size = 80010, input_format_parquet_use_column_index_for_constant_columns = 0"

echo "-- shifted hole that would return the wrong constant, constant-subchunk path"
expect_mismatch "${SHIFT_FILE}" "${TIER2}, input_format_parquet_max_block_size = 80010"

rm -rf "${WORKING_DIR}"
