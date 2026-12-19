#!/usr/bin/env bash

# `ATTACH PARTITION` of a detached part whose name has the legacy max level `4294967295`
# must give the attached part a name with its new level, and a later merge must succeed.
# https://github.com/Altinity/ClickHouse/issues/3109

set -euo pipefail

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

workdir=$(mktemp -d "${CLICKHOUSE_TMP}/attach_legacy_max_level.XXXXXX")
trap 'rm -rf "$workdir"' EXIT

detached_dir=$($CLICKHOUSE_LOCAL --path "$workdir" --multiquery --query "
CREATE DATABASE d ENGINE = Atomic;
CREATE TABLE d.t (id Int32, v String) ENGINE = MergeTree PARTITION BY tuple() ORDER BY id;
INSERT INTO d.t SELECT number, toString(number) FROM numbers(1000);
ALTER TABLE d.t DETACH PART 'all_1_1_0';
SELECT concat(data_paths[1], 'detached') FROM system.tables WHERE database = 'd' AND name = 't';
" < /dev/null)

mv "$detached_dir/all_1_1_0" "$detached_dir/all_1_1_4294967295"

$CLICKHOUSE_LOCAL --path "$workdir" --multiquery --query "
SELECT name FROM system.detached_parts WHERE database = 'd' AND table = 't';
ALTER TABLE d.t ATTACH PARTITION tuple();
SELECT name, level FROM system.parts WHERE database = 'd' AND table = 't' AND active ORDER BY name;
INSERT INTO d.t SELECT number, toString(number) FROM numbers(1000, 1000);
OPTIMIZE TABLE d.t FINAL;
SELECT name, level FROM system.parts WHERE database = 'd' AND table = 't' AND active ORDER BY name;
SELECT count(), sum(id) FROM d.t;
" < /dev/null
