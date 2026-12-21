#!/usr/bin/env bash
# Tags: no-fasttest, no-replicated-database
# Tag no-replicated-database: IcebergLocal is non-replicated.

# Iceberg column bounds are decoded with the type the data file was written with. When the
# current schema gives the column another type, the read must not fill it with that bound
# as a constant. If every requested column is constant and the row count is cached, the
# reader skips the file and the schema-evolution check, so a primitive column changed to a
# struct raised `BAD_GET` instead of `ICEBERG_SPECIFICATION_VIOLATION`.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

SETTINGS="--allow_experimental_iceberg_read_optimization=1 --use_cache_for_count_from_files=1 --iceberg_metadata_staleness_ms=0"

# Writes one row with `p = value`, caches the row count of the data file, then commits a new
# schema in which `p` has `new_type` (Iceberg JSON).
prepare()
{
    local table=$1 path=$2 ddl_type=$3 value=$4 new_type=$5

    rm -rf "${path}"
    ${CLICKHOUSE_CLIENT} --query "CREATE TABLE ${table} (c0 Int32, p ${ddl_type}) ENGINE = IcebergLocal('${path}')"
    ${CLICKHOUSE_CLIENT} --allow_insert_into_iceberg=1 --async_insert=0 --query "INSERT INTO ${table} VALUES (1, ${value})"

    # The count cache ignores entries registered in the same second the file was modified.
    find "${path}data" -type f -exec touch -d '-10 seconds' {} +
    ${CLICKHOUSE_CLIENT} ${SETTINGS} --optimize_trivial_count_query=0 --query "SELECT count() FROM ${table}"

    local latest
    latest=$(ls "${path}metadata/" | grep -E '^v[0-9]+\.metadata\.json$' | sort -t v -k2 -n | tail -1)
    python3 - "${path}metadata" "${latest}" "${new_type}" <<'PY'
import copy, json, os, re, sys

metadata_dir, latest_file, new_type = sys.argv[1], sys.argv[2], json.loads(sys.argv[3])
with open(os.path.join(metadata_dir, latest_file)) as fh:
    metadata = json.load(fh)

schema = copy.deepcopy(metadata["schemas"][0])
schema["schema-id"] = 1
for field in schema["fields"]:
    if field["name"] == "p":
        field["type"] = new_type
metadata["schemas"].append(schema)
metadata["current-schema-id"] = 1
metadata["last-column-id"] = max(metadata["last-column-id"], 5)
metadata["last-updated-ms"] = metadata.get("last-updated-ms", 0) + 60000

version = int(re.match(r"v(\d+)\.metadata\.json", latest_file).group(1)) + 1
tmp_file = os.path.join(metadata_dir, ".tmp_next")
with open(tmp_file, "w") as fh:
    json.dump(metadata, fh)
os.rename(tmp_file, os.path.join(metadata_dir, f"v{version}.metadata.json"))
PY
}

# A primitive column changed to a struct violates the spec and must be rejected as such.
TABLE1="t1_${CLICKHOUSE_DATABASE}_${RANDOM}"
PATH1="${USER_FILES_PATH}/${TABLE1}/"
prepare "${TABLE1}" "${PATH1}" "Int64" "42" '{"type": "struct", "fields": [{"id": 5, "name": "a", "required": false, "type": "long"}]}'
${CLICKHOUSE_CLIENT} ${SETTINGS} --query "SELECT * FROM ${TABLE1}" 2>&1 \
    | grep -o -m1 -E "ICEBERG_SPECIFICATION_VIOLATION|BAD_GET" || echo "NO ERROR"
${CLICKHOUSE_CLIENT} --query "DROP TABLE ${TABLE1}"
rm -rf "${PATH1}"

# An allowed promotion still reads the value.
TABLE2="t2_${CLICKHOUSE_DATABASE}_${RANDOM}"
PATH2="${USER_FILES_PATH}/${TABLE2}/"
prepare "${TABLE2}" "${PATH2}" "Int32" "7" '"long"'
${CLICKHOUSE_CLIENT} ${SETTINGS} --query "SELECT *, toTypeName(p) FROM ${TABLE2}"
${CLICKHOUSE_CLIENT} --query "DROP TABLE ${TABLE2}"
rm -rf "${PATH2}"
