#!/usr/bin/env bash
# Tags: no-fasttest, no-parallel, no-replicated-database, no-shared-merge-tree, no-random-settings, no-random-merge-tree-settings
# Both CAS publication failpoints are global to the server.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh
set -eo pipefail

# shellcheck source=./06184_cas_projection_publish_failure.lib
. "$CUR_DIR"/06184_cas_projection_publish_failure.lib
run_matrix MergeTree
