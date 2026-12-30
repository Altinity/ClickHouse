#!/usr/bin/env bash
# Tags: no-fasttest

# PREWHERE forms a deferred constant String before delivery. A dictionary-encoded
# chunk without size_statistics is charged at 20 bytes/row until that formation
# reconciles the charge. The PREWHERE read and the decode read must both pass the
# same memory cap.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

WORKING_DIR="${CLICKHOUSE_USER_FILES_UNIQUE}"
mkdir -p "${WORKING_DIR}"
SRC_FILE="${WORKING_DIR}/const_stats.parquet"
DATA_FILE="${WORKING_DIR}/const_nostats.parquet"

${CLICKHOUSE_CLIENT} -q "
  INSERT INTO FUNCTION file('${SRC_FILE}', Parquet)
  SELECT repeat('z', 4096) AS s
  FROM numbers(400000)
  SETTINGS engine_file_truncate_on_insert = 1,
           output_format_parquet_row_group_size = 10000,
           output_format_parquet_compression_method = 'none',
           output_format_parquet_write_bloom_filter = 0
"

python3 - "${SRC_FILE}" "${DATA_FILE}" <<'PY'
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
        value = self.buf[self.pos]
        self.pos += 1
        return value

    def varint(self):
        shift = 0
        value = 0
        while True:
            byte = self.u8()
            value |= (byte & 0x7F) << shift
            if byte < 0x80:
                return value
            shift += 7

    def zigzag(self):
        value = self.varint()
        return (value >> 1) ^ -(value & 1)


def write_varint(out, value):
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            return


def write_zigzag(out, value):
    write_varint(out, (value << 1) ^ (value >> 63))


def skip_value(cur, ctype):
    if ctype in (CT_TRUE, CT_FALSE):
        return
    if ctype in (CT_I8, CT_I16, CT_I32, CT_I64):
        cur.zigzag()
        return
    if ctype == CT_DOUBLE:
        cur.pos += 8
        return
    if ctype == CT_BINARY:
        length = cur.varint()
        cur.pos += length
        return
    if ctype in (CT_LIST, CT_SET):
        size_type = cur.u8()
        size = size_type >> 4
        element_type = size_type & 0x0F
        if size == 15:
            size = cur.varint()
        for _ in range(size):
            skip_value(cur, element_type)
        return
    if ctype == CT_MAP:
        size = cur.varint()
        if size == 0:
            return
        key_value = cur.u8()
        for _ in range(size):
            skip_value(cur, key_value >> 4)
            skip_value(cur, key_value & 0x0F)
        return
    if ctype == CT_STRUCT:
        read_struct(cur, lambda *_args: False)
        return
    raise RuntimeError("unsupported thrift type %d" % ctype)


def read_struct(cur, callback):
    last = 0
    while True:
        header = cur.u8()
        if header == CT_STOP:
            return
        delta = header >> 4
        ctype = header & 0x0F
        field_id = last + delta if delta else cur.zigzag()
        last = field_id
        if not callback(cur, field_id, ctype):
            skip_value(cur, ctype)


def copy_value(cur, out, ctype):
    start = cur.pos
    skip_value(cur, ctype)
    out.extend(cur.buf[start:cur.pos])


def write_field_header(out, last, field_id, ctype):
    delta = field_id - last
    if 0 < delta <= 15:
        out.append((delta << 4) | ctype)
    else:
        out.append(ctype)
        write_zigzag(out, field_id)
    return field_id


def rewrite_struct(src, start, skip_field, nested):
    cur = Cur(src, start)
    out = bytearray()
    last = 0

    def on_field(cur, field_id, ctype):
        nonlocal last
        if skip_field is not None and field_id == skip_field:
            skip_value(cur, ctype)
            return True
        child = nested.get(field_id)
        if child is not None:
            if ctype != CT_STRUCT and ctype != CT_LIST:
                raise RuntimeError("unexpected nested type %d for field %d" % (ctype, field_id))
            nested_start = cur.pos
            skip_value(cur, ctype)
            rewritten = child(src, nested_start, cur.pos)
            last = write_field_header(out, last, field_id, ctype)
            out.extend(rewritten)
            return True
        last = write_field_header(out, last, field_id, ctype)
        copy_value(cur, out, ctype)
        return True

    read_struct(cur, on_field)
    out.append(CT_STOP)
    return out


def rewrite_list_of_structs(src, start, end, rewrite_item):
    cur = Cur(src, start)
    size_type = cur.u8()
    size = size_type >> 4
    element_type = size_type & 0x0F
    if size == 15:
        size = cur.varint()
    if element_type != CT_STRUCT:
        raise RuntimeError("expected a list of structs")
    items = []
    for _ in range(size):
        item_start = cur.pos
        skip_value(cur, CT_STRUCT)
        items.append(rewrite_item(src, item_start, cur.pos))
    if cur.pos != end:
        raise RuntimeError("list rewrite did not consume the list")
    out = bytearray()
    if size < 15:
        out.append((size << 4) | element_type)
    else:
        out.append(0xF0 | element_type)
        write_varint(out, size)
    for item in items:
        out.extend(item)
    return out


def rewrite_column_metadata(src, start, _end):
    return rewrite_struct(src, start, 16, {})


def rewrite_column_chunk(src, start, _end):
    return rewrite_struct(src, start, None, {3: rewrite_column_metadata})


def rewrite_row_group_columns(src, start, end):
    return rewrite_list_of_structs(src, start, end, rewrite_column_chunk)


def rewrite_row_group(src, start, _end):
    return rewrite_struct(src, start, None, {1: rewrite_row_group_columns})


def rewrite_row_groups(src, start, end):
    return rewrite_list_of_structs(src, start, end, rewrite_row_group)


def rewrite_footer(src, start, _end):
    return rewrite_struct(src, start, None, {4: rewrite_row_groups})


src_path, dst_path = sys.argv[1], sys.argv[2]
data = open(src_path, "rb").read()
if data[:4] != b"PAR1" or data[-4:] != b"PAR1":
    raise RuntimeError("not a parquet file")
footer_len = struct.unpack("<I", data[-8:-4])[0]
footer_start = len(data) - 8 - footer_len
footer = rewrite_footer(data, footer_start, footer_start + footer_len)
open(dst_path, "wb").write(data[:footer_start] + footer + struct.pack("<I", len(footer)) + b"PAR1")
PY

read_sum()
{
    local query_id="$1"
    local extra_settings="$2"
    ${CLICKHOUSE_CLIENT} --query_id="${query_id}" -q "
      SELECT count(), sum(length(s)) FROM file('${DATA_FILE}', Parquet, 's String')
      PREWHERE s != ''
      SETTINGS
        max_threads = 8,
        input_format_parquet_max_block_size = 1000,
        input_format_parquet_prefer_block_bytes = 1000000000,
        max_memory_usage = 280000000,
        input_format_parquet_memory_high_watermark = 30000000,
        input_format_parquet_memory_low_watermark = 15000000,
        ${extra_settings}
    "
}

echo "-- decode and constant PREWHERE both pass the same memory cap"
decode_qid="${CLICKHOUSE_TEST_UNIQUE_NAME}_decode"
const_qid="${CLICKHOUSE_TEST_UNIQUE_NAME}_const"
decode_sum=$(read_sum "$decode_qid" "input_format_parquet_verify_checksums = 1")
const_sum=$(read_sum "$const_qid" "input_format_parquet_verify_checksums = 0, input_format_parquet_use_constant_column_optimization = 1")
if [ "$decode_sum" != "$const_sum" ]; then
    echo "constant PREWHERE returned $const_sum, decode returned $decode_sum"
    exit 1
fi
echo "$decode_sum"
echo "$const_sum"

${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS query_log"
echo "-- constant PREWHERE used whole-chunk constants"
${CLICKHOUSE_CLIENT} -q "
  SELECT ProfileEvents['ParquetConstantColumnChunks'] > 0
  FROM system.query_log
  WHERE event_date >= yesterday() AND event_time >= now() - 600
    AND query_id = '${const_qid}' AND type = 'QueryFinish' AND current_database = currentDatabase()
"
