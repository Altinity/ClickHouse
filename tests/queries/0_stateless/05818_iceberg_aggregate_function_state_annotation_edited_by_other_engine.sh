#!/usr/bin/env bash
# Tags: no-fasttest
# ClickHouse type annotations of Iceberg fields whose metadata another engine changed.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

set -euo pipefail

SETTING="allow_aggregate_function_states_in_open_formats"
TABLE="t_${CLICKHOUSE_DATABASE}_${RANDOM}_edited"

cleanup()
{
    for suffix in partition rollback tuple nested state; do
        ${CLICKHOUSE_CLIENT} --query "DROP TABLE IF EXISTS ${TABLE}_${suffix}"
        rm -rf "${USER_FILES_PATH}/${TABLE}_${suffix}/"
    done
}
trap cleanup EXIT

CLIENT="${CLICKHOUSE_CLIENT} --allow_insert_into_iceberg=1 --iceberg_metadata_staleness_ms=0 --session_timezone=UTC"

# Writes the next metadata version of the table at $1 after running the python code $2 on its `metadata`.
edit_metadata()
{
    python3 - "$1metadata" "$2" <<'EOF'
import copy, glob, json, re, sys
directory, edit = sys.argv[1], sys.argv[2]
version = max(int(re.search(r'/v(\d+)\.metadata\.json$', f).group(1)) for f in glob.glob(directory + '/v*.metadata.json'))
with open(f'{directory}/v{version}.metadata.json') as f:
    metadata = json.load(f)
exec(edit)
with open(f'{directory}/v{version + 1}.metadata.json', 'w') as f:
    json.dump(metadata, f)
EOF
}

echo "-- annotation added to a partition source field"
# Iceberg partition values of an annotated `DateTime64(3)` field are microseconds and must not be read at scale 3.
TABLE_PATH="${USER_FILES_PATH}/${TABLE}_partition/"
${CLIENT} --query "
    CREATE TABLE ${TABLE}_partition (k UInt32, x DateTime64(6, 'UTC'))
    ENGINE = IcebergLocal('${TABLE_PATH}')
    PARTITION BY x"
${CLIENT} --query "INSERT INTO ${TABLE}_partition VALUES (1, '2026-01-01 00:00:00.123')"
edit_metadata "${TABLE_PATH}" "metadata.setdefault('properties', {})['clickhouse.type.2.0'] = \"SimpleAggregateFunction(max, DateTime64(3, 'UTC'))\""
${CLIENT} --${SETTING}=1 --query "SELECT x, toTypeName(x) FROM icebergLocal('${TABLE_PATH}')"
${CLIENT} --${SETTING}=1 --query "SELECT count() FROM icebergLocal('${TABLE_PATH}') WHERE x = toDateTime64('2026-01-01 00:00:00.123', 3, 'UTC')"
${CLIENT} --${SETTING}=1 --query "SELECT count() FROM icebergLocal('${TABLE_PATH}') WHERE x != toDateTime64('2026-01-01 00:00:00.123', 3, 'UTC')"

echo "-- current schema rolled back to a lower schema"
# A schema added after the rollback must not record an annotation that became stale after the field was evolved.
TABLE_PATH="${USER_FILES_PATH}/${TABLE}_rollback/"
${CLIENT} --query "
    CREATE TABLE ${TABLE}_rollback (k Int32, x SimpleAggregateFunction(max, Int32))
    ENGINE = IcebergLocal('${TABLE_PATH}')
    SETTINGS ${SETTING} = 1"
${CLIENT} --query "ALTER TABLE ${TABLE}_rollback ADD COLUMN y Nullable(Int32)"
${CLIENT} --query "ALTER TABLE ${TABLE}_rollback ADD COLUMN z Nullable(Int32)"
# `x` promoted to `long` in schemas 1 and 2, its annotation cleared in schema 2, and the current schema rolled back to 1.
edit_metadata "${TABLE_PATH}" "
for schema in metadata['schemas']:
    if schema['schema-id'] > 0:
        next(field for field in schema['fields'] if field['id'] == 2)['type'] = 'long'
metadata['properties']['clickhouse.type.2.2'] = ''
metadata['current-schema-id'] = 1"
${CLIENT} --query "ALTER TABLE ${TABLE}_rollback ADD COLUMN w Nullable(Int32)"
${CLIENT} --query "DESCRIBE TABLE ${TABLE}_rollback" | cut -f1,2

echo "-- annotated Tuple made optional"
# Files written with a schema that annotates a required `Tuple` field stay readable after the field is made optional
# in a new schema that only inherits the annotation.
TABLE_PATH="${USER_FILES_PATH}/${TABLE}_tuple/"
${CLIENT} --query "
    CREATE TABLE ${TABLE}_tuple (t Tuple(x AggregateFunction(uniq, UInt64)))
    ENGINE = IcebergLocal('${TABLE_PATH}')
    SETTINGS ${SETTING} = 1"
${CLIENT} --query "INSERT INTO ${TABLE}_tuple SELECT tuple(uniqState(toUInt64(number))) FROM numbers(5)"
edit_metadata "${TABLE_PATH}" "
schema = copy.deepcopy(next(s for s in metadata['schemas'] if s['schema-id'] == metadata['current-schema-id']))
schema['schema-id'] = 1
next(field for field in schema['fields'] if field['id'] == 1)['required'] = False
metadata['schemas'].append(schema)
metadata['current-schema-id'] = 1"
${CLIENT} --query "DESCRIBE TABLE ${TABLE}_tuple" | cut -f1,2
${CLIENT} --query "SELECT uniqMerge(t.x) FROM ${TABLE}_tuple"

echo "-- annotated nested structs made optional"
# The same for a list element, a map value and a struct member that are annotated structs.
TABLE_PATH="${USER_FILES_PATH}/${TABLE}_nested/"
${CLIENT} --query "
    CREATE TABLE ${TABLE}_nested (
        a Array(Tuple(x AggregateFunction(uniq, UInt64))),
        m Map(String, Tuple(x AggregateFunction(uniq, UInt64))),
        t Tuple(n Tuple(x AggregateFunction(uniq, UInt64))))
    ENGINE = IcebergLocal('${TABLE_PATH}')
    SETTINGS ${SETTING} = 1"
${CLIENT} --query "
    INSERT INTO ${TABLE}_nested
    SELECT [tuple(uniqState(toUInt64(number)))], map('k', tuple(uniqState(toUInt64(number)))), tuple(tuple(uniqState(toUInt64(number))))
    FROM numbers(5)"
edit_metadata "${TABLE_PATH}" "
schema = copy.deepcopy(next(s for s in metadata['schemas'] if s['schema-id'] == metadata['current-schema-id']))
schema['schema-id'] = 1
fields = {field['name']: field for field in schema['fields']}
fields['a']['type']['element-required'] = False
fields['m']['type']['value-required'] = False
fields['t']['type']['fields'][0]['required'] = False
metadata['schemas'].append(schema)
metadata['current-schema-id'] = 1"
${CLIENT} --query "DESCRIBE TABLE ${TABLE}_nested" | cut -f1,2
${CLIENT} --query "SELECT uniqMerge(e.x) FROM ${TABLE}_nested ARRAY JOIN a AS e"
${CLIENT} --query "SELECT uniqMerge(m['k'].x) FROM ${TABLE}_nested"
${CLIENT} --query "SELECT uniqMerge(t.n.x) FROM ${TABLE}_nested"

echo "-- annotated states made optional"
# The same for states themselves, which can't be inside `Nullable`, at the top level and nested.
TABLE_PATH="${USER_FILES_PATH}/${TABLE}_state/"
${CLIENT} --query "
    CREATE TABLE ${TABLE}_state (
        u AggregateFunction(uniq, UInt64),
        t Tuple(x AggregateFunction(uniq, UInt64)),
        a Array(AggregateFunction(uniq, UInt64)),
        m Map(String, AggregateFunction(uniq, UInt64)))
    ENGINE = IcebergLocal('${TABLE_PATH}')
    SETTINGS ${SETTING} = 1"
${CLIENT} --query "
    INSERT INTO ${TABLE}_state
    SELECT uniqState(toUInt64(number)), tuple(uniqState(toUInt64(number))), [uniqState(toUInt64(number))], map('k', uniqState(toUInt64(number)))
    FROM numbers(5)"
edit_metadata "${TABLE_PATH}" "
schema = copy.deepcopy(next(s for s in metadata['schemas'] if s['schema-id'] == metadata['current-schema-id']))
schema['schema-id'] = 1
fields = {field['name']: field for field in schema['fields']}
fields['u']['required'] = False
fields['t']['type']['fields'][0]['required'] = False
fields['a']['type']['element-required'] = False
fields['m']['type']['value-required'] = False
metadata['schemas'].append(schema)
metadata['current-schema-id'] = 1"
${CLIENT} --query "DESCRIBE TABLE ${TABLE}_state" | cut -f1,2
${CLIENT} --query "SELECT uniqMerge(u), uniqMerge(t.x), uniqMerge(m['k']) FROM ${TABLE}_state"
${CLIENT} --query "SELECT uniqMerge(e) FROM ${TABLE}_state ARRAY JOIN a AS e"
