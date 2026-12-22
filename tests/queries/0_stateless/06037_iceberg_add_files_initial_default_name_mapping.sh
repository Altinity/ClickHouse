#!/usr/bin/env bash
# Tags: no-fasttest
# Tag no-fasttest: Iceberg is not in fast test

# A file without Iceberg field ids registered by `add_files` is read through the name mapping of the table. A field added
# later with an `initial-default` reads as that default in such a file: also a member added to a struct, and also when the
# file has a column that the name mapping does not list.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

BASE="${CLICKHOUSE_USER_FILES}/lakehouses/${CLICKHOUSE_TEST_UNIQUE_NAME}"
rm -rf "${BASE}"
mkdir -p "${BASE}"
trap 'rm -rf "${BASE}"' EXIT

SETTINGS="--allow_experimental_insert_into_iceberg 1 --allow_experimental_iceberg_add_files 1"

# Writes the Parquet file $2 without field ids under the table at $1, with the rows of the JSON $3 and the schema named $4.
write_parquet()
{
    python3 - "$@" <<'PY'
import json, os, sys
import pyarrow as pa, pyarrow.parquet as pq
table, name, rows, schema = sys.argv[1], sys.argv[2], json.loads(sys.argv[3]), sys.argv[4]
schemas = {
    "nested": pa.schema([("a", pa.int32()), ("s", pa.struct([("x", pa.int32())]))]),
    "extra": pa.schema([("a", pa.int32()), ("b", pa.string()), ("x", pa.int32())]),
}
os.makedirs(os.path.join(table, "data"), exist_ok=True)
pq.write_table(pa.Table.from_pylist(rows, schema=schemas[schema]), os.path.join(table, "data", name))
PY
}

# Adds the next metadata version of the table at $1, with a field with an `initial-default` added the way iceberg-java adds it,
# also to the name mapping: to the struct `s` ($2 = nested) or at the top level ($2 = extra).
add_field()
{
    python3 - "$@" <<'PY'
import copy, json, os, re, sys
table, mode = sys.argv[1], sys.argv[2]
metadata_dir = os.path.join(table, "metadata")
versions = {int(m.group(1)): f for f in os.listdir(metadata_dir) if (m := re.fullmatch(r"v(\d+)\.metadata\.json", f))}
latest = max(versions)
with open(os.path.join(metadata_dir, versions[latest])) as f:
    metadata = json.load(f)
schema = copy.deepcopy(next(s for s in metadata["schemas"] if s["schema-id"] == metadata["current-schema-id"]))
field_id = metadata["last-column-id"] + 1
mapping = json.loads(metadata["properties"]["schema.name-mapping.default"])
if mode == "nested":
    next(f for f in schema["fields"] if f["name"] == "s")["type"]["fields"].append(
        {"id": field_id, "name": "y", "required": False, "type": "int", "initial-default": 7, "write-default": 7})
    entry = next(e for e in mapping if "s" in e["names"])
    entry.setdefault("fields", []).append({"field-id": field_id, "names": ["y"]})
else:
    schema["fields"].append({"id": field_id, "name": "c", "required": False, "type": "int", "initial-default": 5, "write-default": 5})
    mapping.append({"field-id": field_id, "names": ["c"]})
schema["schema-id"] = max(s["schema-id"] for s in metadata["schemas"]) + 1
metadata["schemas"].append(schema)
metadata["current-schema-id"] = schema["schema-id"]
metadata["last-column-id"] = field_id
metadata["last-updated-ms"] += 1
metadata["properties"]["schema.name-mapping.default"] = json.dumps(mapping)
with open(os.path.join(metadata_dir, f"v{latest + 1}.metadata.json"), "w") as f:
    json.dump(metadata, f)
PY
}

# A member added to a struct.
NESTED="${BASE}/nested"
${CLICKHOUSE_CLIENT} ${SETTINGS} -q "
    CREATE TABLE nested (a Nullable(Int32), s Tuple(x Nullable(Int32))) ENGINE = IcebergLocal('${NESTED}')"
write_parquet "${NESTED}" import.parquet '[{"a": 1, "s": {"x": 10}}, {"a": 2, "s": {"x": 20}}]' nested
${CLICKHOUSE_CLIENT} ${SETTINGS} -q "ALTER TABLE nested EXECUTE add_files('${NESTED}/data/import.parquet') FORMAT Null"
add_field "${NESTED}" nested
${CLICKHOUSE_CLIENT} -q "
    SELECT 'struct member';
    SELECT a, s.x, s.y FROM icebergLocal('${NESTED}') ORDER BY a;"

# A file with a column that the name mapping does not list.
EXTRA="${BASE}/extra"
${CLICKHOUSE_CLIENT} ${SETTINGS} -q "
    CREATE TABLE extra (a Nullable(Int32), b Nullable(String)) ENGINE = IcebergLocal('${EXTRA}')"
write_parquet "${EXTRA}" import.parquet '[{"a": 1, "b": "x", "x": 100}, {"a": 2, "b": "y", "x": 200}]' extra
${CLICKHOUSE_CLIENT} ${SETTINGS} -q "ALTER TABLE extra EXECUTE add_files('${EXTRA}/data/import.parquet') FORMAT Null"
add_field "${EXTRA}" extra
${CLICKHOUSE_CLIENT} -q "
    SELECT 'unlisted column';
    SELECT * FROM icebergLocal('${EXTRA}') ORDER BY a;"

${CLICKHOUSE_CLIENT} -q "DROP TABLE nested; DROP TABLE extra;"
