#!/usr/bin/env bash
# Tags: zookeeper, no-fasttest, no-parallel, no-replicated-database, no-shared-merge-tree, no-random-settings, no-random-merge-tree-settings
# Both CAS publication failpoints are global to the server.
# One replica must retry locally instead of fetching a ready part from a peer.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh
set -eo pipefail

# shellcheck source=./06184_cas_projection_publish_failure.lib
. "$CUR_DIR"/06184_cas_projection_publish_failure.lib
run_matrix ReplicatedMergeTree
