#!/usr/bin/env bash
# Failed settings check with trailing external table data must not crash the server.

CURDIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CURDIR"/../shell_config.sh

user="user_${CLICKHOUSE_DATABASE}"
$CLICKHOUSE_CLIENT -q "CREATE USER $user SETTINGS readonly = 2"
# The second query runs on the same connection, so it is answered only if the server survived the first one.
echo 1 | $CLICKHOUSE_CLIENT --user "$user" --readonly 1 -n --ignore-error -q "SELECT * FROM _data; SELECT 1" --external --file=- --types=UInt64 2>&1 | grep -c 'READONLY'
$CLICKHOUSE_CLIENT -q "DROP USER $user"
