#!/usr/bin/env python3
"""Add 10 to Offset Index `first_row_index` values without changing the encoded length.

Used by the constant-subchunk Offset Index hole tests. The walker is self-contained because
`python3 -I` does not add this directory to `sys.path`.
"""

import argparse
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


def patch(path, start_page, shift_rest, expect_starts):
    data, spans = page_spans(path)
    assert len(spans) > start_page, (path, len(spans), start_page)
    if expect_starts is not None:
        actual = [value for _, _, value in spans[: len(expect_starts)]]
        assert actual == expect_starts, (actual, expect_starts)
    last = len(spans) if shift_rest else start_page + 1
    for page_idx in range(start_page, last):
        start, end, value = spans[page_idx]
        encoded = encode_zigzag(value + 10)
        assert end - start == len(encoded), (page_idx, value, end - start, len(encoded))
        data[start:end] = encoded
    open(path, "wb").write(data)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("file")
    parser.add_argument("start_page", type=int)
    parser.add_argument("--shift-rest", action="store_true")
    parser.add_argument("--expect-starts", default=None)
    args = parser.parse_args()
    expect_starts = None
    if args.expect_starts is not None:
        expect_starts = [int(part) for part in args.expect_starts.split(",")]
    patch(args.file, args.start_page, args.shift_rest, expect_starts)


if __name__ == "__main__":
    sys.exit(main())
