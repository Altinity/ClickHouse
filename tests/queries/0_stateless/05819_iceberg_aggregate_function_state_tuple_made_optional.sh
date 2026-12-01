#!/usr/bin/env bash
# Tags: no-fasttest
# Files written with a schema that annotates a required `Tuple` field stay readable after another engine
# makes the field optional in a new schema that only inherits the annotation.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

set -euo pipefail

TABLE="t_${CLICKHOUSE_DATABASE}_${RANDOM}_tuple_optional"
TABLE_PATH="${USER_FILES_PATH}/${TABLE}/"

cleanup()
{
    ${CLICKHOUSE_CLIENT} --query "DROP TABLE IF EXISTS ${TABLE}"
    rm -rf "${TABLE_PATH}"
}
trap cleanup EXIT

CLIENT="${CLICKHOUSE_CLIENT} --allow_insert_into_iceberg=1 --iceberg_metadata_staleness_ms=0"

${CLIENT} --query "
    CREATE TABLE ${TABLE} (t Tuple(x AggregateFunction(uniq, UInt64)))
    ENGINE = IcebergLocal('${TABLE_PATH}')
    SETTINGS allow_aggregate_function_states_in_open_formats = 1"
${CLIENT} --query "INSERT INTO ${TABLE} SELECT tuple(uniqState(toUInt64(number))) FROM numbers(5)"

# Another engine made `t` optional in schema 1 and left `clickhouse.type.1.0` as it is.
LATEST=$(ls "${TABLE_PATH}metadata/" | grep -E '^v[0-9]+\.metadata\.json$' | sort -t v -k2 -n | tail -1)
python3 - "${TABLE_PATH}metadata" "${LATEST}" <<'PY'
import copy, json, os, re, sys
metadata_dir, latest_file = sys.argv[1], sys.argv[2]
with open(os.path.join(metadata_dir, latest_file)) as f:
    metadata = json.load(f)
schema = copy.deepcopy(next(s for s in metadata["schemas"] if s["schema-id"] == metadata["current-schema-id"]))
schema["schema-id"] = 1
next(field for field in schema["fields"] if field["id"] == 1)["required"] = False
metadata["schemas"].append(schema)
metadata["current-schema-id"] = 1
version = int(re.match(r"v(\d+)\.metadata\.json", latest_file).group(1)) + 1
with open(os.path.join(metadata_dir, f"v{version}.metadata.json"), "w") as f:
    json.dump(metadata, f)
PY

${CLIENT} --query "DESCRIBE TABLE ${TABLE}" | cut -f1,2
${CLIENT} --query "SELECT uniqMerge(t.x) FROM ${TABLE}"
