#!/usr/bin/env bash

# Extracts every fenced `sql` block of the CAS runbook and system-table pages and analyses each SELECT against
# the real system tables, so a renamed column, a removed table or an unknown profile event in a page fails here.
# Analysis only: `EXPLAIN QUERY TREE` resolves tables and columns and runs nothing, and no CAS disk is needed.
# Statements that change state (SYSTEM, BACKUP, RESTORE, ALTER, CREATE, DROP, INSERT) are counted and not run.
# Checks tables, columns and the quoted `CAS*` profile events of `system.events` queries.
# Not covered: CAS log event names, reasons, results and other `Enum8` literals inside `IN (...)` are not checked at analysis time.

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

DOCS="$CUR_DIR/../../../docs/en"

PAGES=(
    antalya/cas/quick-start.md
    antalya/cas/two-servers.md
    antalya/cas/deployment.md
    antalya/cas/configuration.md
    antalya/cas/operations/backup.md
    antalya/cas/operations/capacity.md
    antalya/cas/operations/debugging.md
    antalya/cas/operations/health.md
    antalya/cas/operations/migration.md
    antalya/cas/operations/monitoring.md
    antalya/cas/operations/servers.md
    antalya/cas/operations/troubleshooting.md
    antalya/cas/operations/upgrade.md
    antalya/cas/reference/statements.md
    antalya/metrics_and_events.md
    operations/system-tables/cas_disks.md
    operations/system-tables/cas_gc.md
    operations/system-tables/cas_gc_log.md
    operations/system-tables/cas_log.md
    operations/system-tables/cas_pool_members.md
)

# Statements of a page that cannot be analysed, as "<page>|<first line>|<reason>". An entry that matches no
# statement fails the test.
SKIP=(
    "antalya/cas/two-servers.md|SELECT count() AS objects, formatReadableSize(sum(_size)) AS size|reads the bucket through s3(), so the analysis would connect to the store"
    "antalya/cas/operations/health.md|SELECT hostName() AS host, disk_name, state, is_read_only, write_admission_remaining_milliseconds > 0 AS can_write|clusterAllReplicas() needs a cluster of the server config; the same columns are analysed in the one-server block above it"
    "antalya/cas/operations/health.md|SELECT hostName() AS host, state, is_leader, last_success_time, blobs_condemned_oldest_age_rounds|clusterAllReplicas() needs a cluster of the server config; the same columns are analysed in the one-server block above it"
)

WORK="${CLICKHOUSE_TMP}/${CLICKHOUSE_TEST_UNIQUE_NAME}"
rm -rf "$WORK"
mkdir -p "$WORK"

# System log tables are created on the first flush; without a CAS disk `cas_log`, `cas_gc_log` and `blob_storage_log`
# have no other trigger. The pages query exactly these six log tables.
${CLICKHOUSE_CLIENT} -q "SYSTEM FLUSH LOGS cas_log, cas_gc_log, blob_storage_log, asynchronous_metric_log, query_log, text_log"

# Tables the examples of the pages query (`FROM events`, and `bk` with its restored copy on the backup page): user
# tables in the test's own database.
for table in events bk bk_restored
do
    ${CLICKHOUSE_CLIENT} -q "CREATE TABLE $table (event_date Date, event_id UInt64, payload String) ENGINE = MergeTree ORDER BY event_id"
done

# One file per statement: <page index>_<fence line>_<statement index>.sql. A statement ends at a line that ends
# with `;` or at the end of the fence.
for i in "${!PAGES[@]}"
do
    page="${PAGES[$i]}"
    if [ ! -f "$DOCS/$page" ]
    then
        echo "MISSING PAGE $page"
        continue
    fi
    awk -v dir="$WORK" -v idx="$i" '
        function flush() { if (buf != "") { close(file); buf = ""; n++ } }
        /^[[:space:]]*```sql[[:space:]]*$/ { infence = 1; n = 0; start = NR; next }
        /^[[:space:]]*```[[:space:]]*$/ { if (infence) { flush(); infence = 0 } next }
        infence {
            file = sprintf("%s/%02d_%05d_%03d.sql", dir, idx, start, n)
            print >> file
            buf = buf $0
            if ($0 ~ /;[ \t]*$/) flush()
        }
    ' "$DOCS/$page"
done

# Some fences of health.md are indented under list items; the extraction must still find them.
indented_found=0
for i in "${!PAGES[@]}"
do
    if [ "${PAGES[$i]}" = "antalya/cas/operations/health.md" ]
    then
        grep -q 'AS lease_ms' "$WORK"/$(printf '%02d' "$i")_*.sql 2>/dev/null && indented_found=1
    fi
done

analysed=0
not_run=0
declare -A failed
declare -A skip_used
for i in "${!PAGES[@]}"
do
    failed[$i]=0
done

for f in "$WORK"/*.sql
do
    [ -e "$f" ] || continue
    grep -q -v -E '^\s*(--|$)' "$f" || continue
    idx=$((10#$(basename "$f" | cut -d_ -f1)))
    page="${PAGES[$idx]}"
    # Placeholders such as <part_name> become a plain literal. A trailing `;` is dropped.
    stmt=$(sed -E "s/<[a-z_][^<>'\"]*>/x/g; s/;[ \t]*\$//" "$f")
    first=$(grep -v -E '^\s*(--|$)' "$f" | head -n 1 | sed -E 's/^\s+//')
    keyword=$(echo "$first" | awk '{print toupper($1)}')

    skipped=0
    for entry in "${SKIP[@]}"
    do
        if [ "${entry%%|*}" = "$page" ] && [ "$(echo "$entry" | cut -d'|' -f2)" = "$first" ]
        then
            skip_used["$entry"]=1
            skipped=1
        fi
    done
    [ $skipped = 1 ] && continue

    case "$keyword" in
        SELECT|WITH)
            analysed=$((analysed + 1))
            params=()
            while read -r name
            do
                [ -n "$name" ] && params+=("--param_${name}=2020-01-01 00:00:00")
            done < <(grep -o -E '\{[a-z_]+:DateTime\}' <<< "$stmt" | sed -E 's/[{}]//g; s/:.*//' | sort -u)
            if ! err=$(${CLICKHOUSE_CLIENT} --enable_analyzer=1 "${params[@]}" -q "EXPLAIN QUERY TREE $stmt" 2>&1 >/dev/null)
            then
                failed[$idx]=$((failed[$idx] + 1))
                echo "FAIL $page: $first"
                echo "$err" | head -n 1
            fi
            # An event name in a query over `system.events` must exist: `IN (...)` does not fail the analysis.
            if grep -q 'system\.events' <<< "$stmt"
            then
                for name in $(grep -o -E "'CAS[A-Za-z0-9]+'" <<< "$stmt" | tr -d "'" | sort -u)
                do
                    known=$(${CLICKHOUSE_CLIENT} -q "SELECT count() FROM system.events WHERE event = '$name' SETTINGS system_events_show_zero_values = 1")
                    if [ "$known" != "1" ]
                    then
                        failed[$idx]=$((failed[$idx] + 1))
                        echo "FAIL $page: unknown event $name"
                    fi
                done
            fi
            ;;
        SYSTEM|BACKUP|RESTORE|ALTER|CREATE|DROP|INSERT)
            not_run=$((not_run + 1))
            ;;
        *)
            echo "FAIL $page: statement kind not handled by the test: $first"
            failed[$idx]=$((failed[$idx] + 1))
            ;;
    esac
done

for entry in "${SKIP[@]}"
do
    [ -n "${skip_used[$entry]:-}" ] || echo "STALE SKIP $entry"
done

for i in "${!PAGES[@]}"
do
    echo "${PAGES[$i]}: failed ${failed[$i]}"
done
echo "analysed >= 30: $([ $analysed -ge 30 ] && echo 1 || echo 0)"
echo "not run >= 10: $([ $not_run -ge 10 ] && echo 1 || echo 0)"
echo "indented fence extracted: $indented_found"

for table in events bk bk_restored
do
    ${CLICKHOUSE_CLIENT} -q "DROP TABLE $table"
done
rm -rf "$WORK"
