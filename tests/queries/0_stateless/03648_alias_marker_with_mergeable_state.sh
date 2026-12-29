#!/usr/bin/env bash

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

# The assertions below grep the plan header lines, which only the flat plan prints unindented.
CLICKHOUSE_CLIENT="$CLICKHOUSE_CLIENT --explain_query_plan_default=legacy"

echo "---- stage: with_mergeable_state (setting=enable_alias_marker=1) ----"
$CLICKHOUSE_CLIENT --stage with_mergeable_state --multiquery 2>&1 <<'EOF' | sed -n '/^Header:/,/^  [^ ]/p' | sed '$d'
SET enable_alias_marker=1;
EXPLAIN header=1
SELECT sum(__aliasMarker(number*2-3,'foo')) AS x
FROM numbers(10);
EOF

echo "---- stage: complete ----"
$CLICKHOUSE_CLIENT --stage complete --query \
  "EXPLAIN header=1 SELECT sum(__aliasMarker(number*2-3,'foo')) AS x FROM numbers(10)" \
  2>&1 | sed -n '/^Header:/,/^  [^ ]/p' | sed '$d'

echo "---- stage: fetch_columns ----"
$CLICKHOUSE_CLIENT --stage fetch_columns --query \
  "EXPLAIN header=1 SELECT sum(__aliasMarker(number*2-3,'foo')) AS x FROM numbers(10)" \
  2>&1 | sed -n '/^Header:/,/^  [^ ]/p' | sed '$d'

echo "---- stage: with_mergeable_state ----"
$CLICKHOUSE_CLIENT --stage with_mergeable_state --query \
  "EXPLAIN header=1 SELECT sum(__aliasMarker(number*2-3,'foo')) AS x FROM numbers(10)" \
  2>&1 | sed -n '/^Header:/,/^  [^ ]/p' | sed '$d'

echo "---- stage: with_mergeable_state_after_aggregation ----"
$CLICKHOUSE_CLIENT --stage with_mergeable_state_after_aggregation --query \
  "EXPLAIN header=1 SELECT sum(__aliasMarker(number*2-3,'foo')) AS x FROM numbers(10)" \
  2>&1 | sed -n '/^Header:/,/^  [^ ]/p' | sed '$d'

echo "---- stage: with_mergeable_state_after_aggregation_and_limit ----"
$CLICKHOUSE_CLIENT --stage with_mergeable_state_after_aggregation_and_limit --query \
  "EXPLAIN header=1 SELECT sum(__aliasMarker(number*2-3,'foo')) AS x FROM numbers(10) GROUP BY intDiv(number,10) AS y ORDER BY y LIMIT 10" \
  2>&1 | sed -n '/^Header:/,/^  [^ ]/p' | sed '$d'
