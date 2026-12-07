#!/usr/bin/env bash
# Tags: no-fasttest, no-replicated-database
# Tag no-replicated-database: IcebergLocal is non-replicated.

# A data file with one row has equal lower and upper bounds for every column, so the reader can take the
# value of a column from the bound instead of reading it from the file (`allow_experimental_iceberg_read_optimization`).
# The bound is a value of the type of the file, while the column has the type of the current schema.
# The result must not depend on that optimization:
#
# - A promotion of the file type (int -> long) gives the value.
# - A promotion that changes the representation (date -> timestamp) gives the same value as reading the file.
#   It used to fail with BAD_GET, because the optimization built a timestamp column from the days of the date.
# - A type change that Iceberg does not allow (long -> struct) is rejected with ICEBERG_SPECIFICATION_VIOLATION
#   in every case. The optimization used to fail with BAD_GET or TYPE_MISMATCH, depending on the query settings.
#
# See 04890_iceberg_metadata_spec_violation_no_abort, which has the same schema change as the third case.

CURDIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CURDIR"/../shell_config.sh

# Writes a new metadata version where the column `p` has another type.
# $1 - table path, $2 - JSON for the new type of `p`, $3 - new last-column-id
change_p_type()
{
    python3 - "$1/metadata" "$2" "$3" <<'PY'
import copy, json, os, re, sys

metadata_dir, new_type, last_column_id = sys.argv[1], json.loads(sys.argv[2]), int(sys.argv[3])
versions = [int(m.group(1)) for m in (re.match(r"^v(\d+)\.metadata\.json$", f) for f in os.listdir(metadata_dir)) if m]
latest = max(versions)
with open(os.path.join(metadata_dir, f"v{latest}.metadata.json")) as fh:
    metadata = json.load(fh)

schema = copy.deepcopy(metadata["schemas"][0])
schema["schema-id"] = 1
for field in schema["fields"]:
    if field["name"] == "p":
        field["type"] = new_type
metadata["schemas"].append(schema)
metadata["current-schema-id"] = 1
metadata["last-column-id"] = last_column_id
metadata["last-updated-ms"] = metadata.get("last-updated-ms", 0) + 60000

tmp_file = os.path.join(metadata_dir, ".tmp_next")
with open(tmp_file, "w") as fh:
    json.dump(metadata, fh)
os.rename(tmp_file, os.path.join(metadata_dir, f"v{latest + 1}.metadata.json"))
PY
}

# --- A promotion of the file type keeps the value ------------------------------

TABLE1="t1_${CLICKHOUSE_DATABASE}_${RANDOM}"
PATH1="${USER_FILES_PATH}/${TABLE1}/"
rm -rf "${PATH1}" 2>/dev/null

${CLICKHOUSE_CLIENT} --query "CREATE TABLE ${TABLE1} (c0 Int32, p Int32) ENGINE = IcebergLocal('${PATH1}')"
${CLICKHOUSE_CLIENT} --allow_insert_into_iceberg=1 --async_insert=0 --query "INSERT INTO ${TABLE1} VALUES (1, 42)"
change_p_type "${PATH1}" '"long"' 3

for OPTIMIZATION in 1 0
do
    ${CLICKHOUSE_CLIENT} --iceberg_metadata_staleness_ms=0 --query "SELECT c0, p, toTypeName(p) FROM ${TABLE1} SETTINGS allow_experimental_iceberg_read_optimization = ${OPTIMIZATION}"
done

${CLICKHOUSE_CLIENT} --query "DROP TABLE IF EXISTS ${TABLE1}"
rm -rf "${PATH1}" 2>/dev/null

# --- A promotion that changes the representation of the value ------------------

TABLE2="t2_${CLICKHOUSE_DATABASE}_${RANDOM}"
PATH2="${USER_FILES_PATH}/${TABLE2}/"
rm -rf "${PATH2}" 2>/dev/null

${CLICKHOUSE_CLIENT} --query "CREATE TABLE ${TABLE2} (c0 Int32, p Date32) ENGINE = IcebergLocal('${PATH2}')"
${CLICKHOUSE_CLIENT} --allow_insert_into_iceberg=1 --async_insert=0 --query "INSERT INTO ${TABLE2} VALUES (1, '2020-01-02')"
change_p_type "${PATH2}" '"timestamp"' 3

for OPTIMIZATION in 1 0
do
    ${CLICKHOUSE_CLIENT} --iceberg_metadata_staleness_ms=0 --query "SELECT c0, p FROM ${TABLE2} SETTINGS allow_experimental_iceberg_read_optimization = ${OPTIMIZATION}"
done

${CLICKHOUSE_CLIENT} --query "DROP TABLE IF EXISTS ${TABLE2}"
rm -rf "${PATH2}" 2>/dev/null

# --- A type change that is not a promotion is rejected -------------------------

TABLE3="t3_${CLICKHOUSE_DATABASE}_${RANDOM}"
PATH3="${USER_FILES_PATH}/${TABLE3}/"
rm -rf "${PATH3}" 2>/dev/null

${CLICKHOUSE_CLIENT} --query "CREATE TABLE ${TABLE3} (c0 Int32, p Int64) ENGINE = IcebergLocal('${PATH3}')"
${CLICKHOUSE_CLIENT} --allow_insert_into_iceberg=1 --async_insert=0 --query "INSERT INTO ${TABLE3} VALUES (1, 42)"
${CLICKHOUSE_CLIENT} --query "SELECT count() FROM ${TABLE3}"
change_p_type "${PATH3}" '{"type": "struct", "fields": [{"id": 5, "name": "a", "required": false, "type": "long"}]}' 5

for SETTINGS in \
    "allow_experimental_iceberg_read_optimization = 1" \
    "allow_experimental_iceberg_read_optimization = 0" \
    "object_storage_cluster = 'parallel_replicas'"
do
    ${CLICKHOUSE_CLIENT} --iceberg_metadata_staleness_ms=0 --query "SELECT * FROM ${TABLE3} SETTINGS ${SETTINGS}" 2>&1 \
        | grep -q -F "ICEBERG_SPECIFICATION_VIOLATION" && echo "rejected" || echo "NOT REJECTED: ${SETTINGS}"
done

# The last setting must really spread the read: the cluster runs a secondary query for the read, which is where the
# reader fails when the initiator did not stop earlier.
QUERY_ID3="${TABLE3}_cluster"
${CLICKHOUSE_CLIENT} --iceberg_metadata_staleness_ms=0 --query_id "${QUERY_ID3}" --query "SELECT * FROM ${TABLE3} SETTINGS object_storage_cluster = 'parallel_replicas'" >/dev/null 2>&1
${CLICKHOUSE_CLIENT} --query "SYSTEM FLUSH LOGS query_log"
${CLICKHOUSE_CLIENT} --query "SELECT count() > 0 FROM system.query_log WHERE event_date >= yesterday() AND initial_query_id = '${QUERY_ID3}' AND NOT is_initial_query"

${CLICKHOUSE_CLIENT} --query "DROP TABLE IF EXISTS ${TABLE3}"
rm -rf "${PATH3}" 2>/dev/null
