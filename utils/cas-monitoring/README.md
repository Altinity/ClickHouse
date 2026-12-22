# CAS monitoring: Grafana dashboards and Prometheus alert rules

Dashboards and alert rules for the content-addressed storage (CAS) disk. What each metric and each alert means is in [`docs/en/antalya/cas/operations/monitoring.md`](../../docs/en/antalya/cas/operations/monitoring.md). This file covers installation and use of the kit.

```
dashboards/sql/    3 dashboards, ClickHouse datasource (system tables)
dashboards/prom/   3 dashboards, Prometheus datasource (operator metric names)
alerts/            cas-alerts-prometheus.yml, cas-alerts-operator.yml
alerts/tests/      promtool unit tests
alert-scenarios/   Docker Compose fault-injection test of the Prometheus rules
scrape-config-example.yml   renames built-in endpoint series to operator names
```

Requirements:

- Grafana 12.2.0 and the Altinity ClickHouse plugin `vertamedia-clickhouse-datasource` 3.4.11 (older versions are untested), for the dashboards.
- Prometheus, and `promtool` 3.x for the rule tests.
- A scrape every 15 s, for the rules (see [Alert rules](#alert-rules)).

## Dashboards

**Set `header_len` and `gc_interval_sec` to your pool's values. Set `system_events_show_zero_values = 1` for the exporter user (Prometheus set). Select one disk per pool.**

Import each JSON file: Grafana, Dashboards, New, Import. Or provision the directories as file providers. Each file has a fixed `uid`, so a second import replaces the first.

| Dashboard | Answers |
|---|---|
| Overview | Is the pool healthy now: disks live, writes paused, write time left, `GC` leaders, `GC` stopped, last good round, `fsck` findings, store error rate. How big is the pool: `Live data`, `Garbage %`, `Refs/byte`, `Drops`, growth per day. State per server and trends |
| GC and garbage | Does `GC` run, how long are rounds, did rounds fail, how much garbage waits and how fast it is reclaimed, pool bytes by class, deduplication, inline stock, manifest size, cache rates |
| Incident and requests | Object-store errors and latency, lease losses, write pauses, fences, remounts. The SQL set also finds one part, table, blob or query |

| Set | Datasource | Variables to set |
|---|---|---|
| `sql/` | Altinity ClickHouse plugin, pointed at one server of the cluster | `ds`, `cluster`, `disk`, `host`; `header_len` (overview, `GC`), `gc_interval_sec` (overview); `ns`, `part`, `blob`, `qid`, `etype`, `cstatus` (incident, to find one object) |
| `prom/` | Prometheus | `datasource`, `namespace`, `chi`, `hostname`, `disk`; `header_len` (overview, `GC`), `gc_interval_sec` (overview) |

Setup notes:

- `header_len` (default `256`, hidden) and `gc_interval_sec` (default `60`) are text boxes: change them under Variables in the dashboard settings. No table or metric exposes `blob_header_len` or `cas_gc_interval_sec`. `header_len` turns payload bytes into stored bytes (`Live data`, `Garbage %`, growth). `gc_interval_sec` turns an age in rounds into seconds (`Drop age`). A pool with other values reads wrong until you change them.
- SQL set: `cluster` must name a cluster that lists every CAS server as a replica (panels use `clusterAllReplicas`). The SQL user needs `SELECT` on `system.cas_*`, `system.asynchronous_metrics`, `system.asynchronous_metric_log`, `system.metric_log`, `system.part_log`, `system.tables`, `system.clusters` and `system.one`. The incident dashboard also reads `system.dimensional_metrics`, `system.errors`, `system.parts` and `system.query_log`. `system.query_log` holds query text: grant it only to roles that may see it. Without a grant the matching panels fail and the rest keeps working.
- SQL set, `Pool members that can hold GC back` and `Pool members by state` read `system.cas_pool_members`, which lists the bucket on every query. Each refresh costs store requests and runs on the datasource's server only. Refresh at 1 minute or slower.
- SQL set, history queries ship generation samples from every server to the initiator. On a large cluster keep the refresh at 1 minute or slower.
- SQL set, history panels match statistics to a generation by host, disk and second. `SYSTEM RELOAD ASYNCHRONOUS METRICS` in the same second as a scheduled update can pair a figure with the wrong generation. Totals have a gap where a selected disk has no statistics.
- Prometheus set expects the Kubernetes operator exporter's names: `chi_clickhouse_metric_*`, `chi_clickhouse_event_*`, labels `chi`, `namespace`, `hostname`. Set `system_events_show_zero_values = 1` in the profile of the user the exporter connects as. Without it a zero event is hidden and the first burst after a start is invisible to `increase` and `rate`. The `disk` variable is the disk name with every character outside `[a-zA-Z0-9_:]` replaced by `_`.
- To use the server's own `/metrics` endpoint with the Prometheus set, rename the series on scrape: see `scrape-config-example.yml`.
- The operator exporter does not export `system.dimensional_metrics` or histograms. `cas_requests_total` and latency percentiles exist only on the server's own endpoint.
- Prometheus 3 shows an info icon on panels that apply `rate` or `increase` to `chi_clickhouse_event_*`. These series are counters: ignore it.
- The pool statistics need the `statistics_*` columns of `system.cas_gc`. A server without them fails a SQL panel through `clusterAllReplicas` with an unknown-column error.
- Several disks on one pool show the same figures. The SQL panels add the selected disks up: select one disk per pool. The Prometheus panels aggregate per pool (`namespace`, `chi`): pick one of each to see one pool. `All` matches every series that carries the label.
- Legends follow the panel width: a panel up to half the width lists the last value of each series under the plot, and a full-width panel with four or more series has a table on the right.
- The `Server restarts` annotation is approximate. The Prometheus set marks each scrape at which `Uptime` is under 120 s, so one start gives several marks. The SQL set misses a restart that has no earlier sample in the range.
- On the SQL overview, some tiles read a column of another tile's query: `≠1 leader` feeds `Last GC`, `GC failed`, `Garbage age`, `Live data`, `Garbage %`, `Refs/byte`, `Drop rounds`, `Drops`, `Drop age` and `Unknown sums`; `Fsck finds` feeds `Last fsck`, `Fsck result` and `Fsck scan`; `Safety` feeds `Refused`, `Store err` and `Throttled`. Keep the source tiles in the first row.

### Empty and unknown values

A stat tile never shows a missing or unknown figure as a green `0`. It shows one of these texts on blue. A measured value, `0` included, keeps the thresholds of the tile.

| Text | Meaning |
|---|---|
| `no value` | No series or row matches: servers are not scraped, no server reports the metric, or the filter matches nothing |
| `no rows in the last hour` | A one-hour SQL tile found no row in its log: the log is off or was truncated, or the selected servers wrote nothing |
| `unknown` | The figure is unknown: no statistics, unknown sums, a selected disk without statistics, or a missing input of a ratio |
| `no fsck result yet` | No server holds a scan result. A restart clears it |
| `no recorded success` | `Last GC`: no server has led a good round since it started, or `GC` is disabled |
| `leader duration unavailable` | `Round` (Prometheus): no server leads `GC`, or the leader has not finished a good round since it started |
| `no blob writes or no data` | `Reused share`: no blob was uploaded or reused in the window, or no data for the selected servers |
| `no writes or no data` | `Inline share of written bytes`: nothing was written in the window, or no data |
| `no requests or no data` | SQL `Store err`: no S3 request in the last hour, or no `system.metric_log` row |
| `range under 6 h, or no data at one end` | Growth per day needs a range of 6 hours or more and a known value in its first and last 15 minutes |
| `none waiting, or unknown` | `Garbage age`: no candidate waits, or the statistics are missing |
| `none waiting` | `Drop rounds` and `Drop age`: `Drops` is `0` |

Tables and time series that are empty when healthy say `none in this range` or similar. Their descriptions say when the same text can also mean that the range reaches past the log's retention or that a server is not scraped.

## Where a panel or rule leads

The panel descriptions and the rule `runbook_url` fields link these cases:

| You see | Case |
|---|---|
| `Pool members by state` lists many `Terminated` or `Fenced` members; `GC` rounds grow; `CasMountsFencedByGC` fires for servers that are not yours | [many departed members](../../docs/en/antalya/cas/operations/troubleshooting.md#many-departed-members) |
| `Drops` grows while the age stays small; `CasNamespaceBacklogGrowing` | [the backlog grows](../../docs/en/antalya/cas/operations/troubleshooting.md#dropped-tables-growing) |
| `Delayed and rejected INSERTs per second`; `CasInsertsRejected` | [too many parts](../../docs/en/antalya/cas/operations/troubleshooting.md#inserts-too-many-parts) |
| `Live data` and the bucket stay high after merges or mutations | [outdated parts](../../docs/en/antalya/cas/operations/troubleshooting.md#outdated-parts-hold-bytes) |
| `Down` (Prometheus) or `No answer` (SQL), or `Not live`, above `0` after a hard kill; `CasServerDown` | [the restart wait](../../docs/en/antalya/cas/operations/health.md#restart-wait) |

## Alert rules

| File | Scrape source | Metric names |
|---|---|---|
| `alerts/cas-alerts-prometheus.yml` | server's built-in endpoint | `ClickHouseAsyncMetrics_*`, `ClickHouseProfileEvents_*`, `ClickHouseDimensionalMetrics_*`; label `instance` |
| `alerts/cas-alerts-operator.yml` | Kubernetes operator exporter | `chi_clickhouse_metric_*`, `chi_clickhouse_event_*`; label `hostname` |

Every rule has a `summary`, a `description` (what it means and what to check first) and a `runbook_url`, a docs path from the repository root. Replace the paths with your docs URL: drop `docs/en` and `.md`, put your docs site root in front, keep the anchor. `docs/en/antalya/cas/operations/health.md#writes-paused` becomes `https://<docs-site>/antalya/cas/operations/health#writes-paused`. The meaning and first action of each rule are in the [alert rule tables](../../docs/en/antalya/cas/operations/monitoring.md#alert-rules).

**Edit the rules before you load them.** Unedited rules stay silent (a wrong disk name) or fire wrongly (a wrong pool size). Change the placeholders listed at the top of each file:

- **Disk name.** Per-disk metrics end in `_cas`. Replace it with your disk name. Characters outside `[a-zA-Z0-9_:]` become `_`.
- **Pool size.** `CasPoolMemberMissing` uses `3`: set the number of writable servers in the pool.
- **Blob header.** `CasGarbageShareHigh` uses `256` for `blob_header_len`.
- **Backlog.** `CasNamespaceBacklogGrowing` uses `50` dropped tables. Set it for the drop rate of your pool.
- **Pools.** `cas-alerts-operator.yml` groups by `namespace` and `chi`, so one copy judges each installation on its own. If an installation has several pools (one per shard), a healthy pool can hide a stalled one: load one copy per pool and add a `hostname` matcher for its servers. `CasGcSchedulerMissing` always needs a matcher for one pool. In `cas-alerts-prometheus.yml` add `job` or `instance` matchers if several pools share one Prometheus.
- **Several CAS disks.** Copy and rename only the rules whose metric name ends in the disk name: `CasWritesPaused`, the `GC` rules except `CasGcRoundsFailed` (a profile event: one copy per server), `CasPoolMemberMissing`, the pool statistics rules, `CasFsckProblem`, `CasFsckIncomplete`, and the `CASNamespacesWedged` term of `CasRefAppendStuck`. Rules on profile events, on `cas_requests_total` (no disk label) or on `up` are per server: keep one copy.
- **Scrape and evaluate every 15 s.** The rule groups set `interval: 15s`, which overrides the global `evaluation_interval`. Keep it when you copy the rules. A 60 s scrape or a 1 m evaluation makes the one-minute windows miss bursts: with a 60 s scrape `CasConnectFailures` cannot fire. With a slower scrape one failed sample can fire `CasWritesPaused` and `CasServerDown`.
- **Silent when scrapes are lost.** Rules that describe the servers that report stay silent if every scrape is lost. Alert on `up` first: `CasServerDown` does it.
- **Thresholds** assume `cas_gc_interval_sec` 60 and `cas_mount_lease_ttl_ms` 40000. `CasNoGcLeader` uses `for: 3m`, 3 times `cas_gc_interval_sec`: scale it with the interval. `CasGcSuccessStale` uses `120` s, two default intervals: derive yours from the interval plus your longest healthy round (`CASGCLastSuccessfulRoundDurationSeconds`).
- **`CasServerDown`** in `cas-alerts-prometheus.yml` expects the scrape job `clickhouse`: change it to yours. With `scrape-config-example.yml` (job `clickhouse_chi`) use `cas-alerts-operator.yml` and replace its `CasServerDown` with `up{job="clickhouse_chi"} == 0`.
- **Pools that must run `GC`:** keep `CasGcSchedulerMissing` and `CasGcNoFirstSuccess`. Remove both for a pool that runs without `GC`.
- **`FSCK` rules** (`CasFsckProblem`, `CasFsckIncomplete`, `CasFsckRunFailed`) stay silent until someone runs `SYSTEM CAS FSCK`. Schedule a scan, for example a cron job on one server. A scan lists the whole pool: run it rarely.

In `/api/v1/alerts`, `activeAt` is when the condition began. The alert fires `for` later.

### Load the rules

First edit the placeholders (above). Then point Prometheus at one of the files, check the config, reload, and confirm the rules are loaded.

```yaml
# prometheus.yml
rule_files:
  - /etc/prometheus/rules/cas-alerts-prometheus.yml   # or cas-alerts-operator.yml, not both
```

```bash
promtool check config prometheus.yml
kill -HUP "$(pidof prometheus)"        # or: curl -X POST http://prometheus:9090/-/reload (needs --web.enable-lifecycle)
curl -s http://prometheus:9090/api/v1/rules | grep -c CasWritesPaused   # non-zero: the rules are loaded
```

### Check the rules

Use `promtool` 3.x: two fixtures depend on Prometheus 3 range selectors, which exclude a sample on the left boundary. Run from the repository root:

```bash
promtool check rules utils/cas-monitoring/alerts/cas-alerts-prometheus.yml utils/cas-monitoring/alerts/cas-alerts-operator.yml
cd utils/cas-monitoring/alerts/tests
promtool test rules cas-alerts-prometheus.test.yml cas-alerts-operator.test.yml cas-alerts-scoped.test.yml cas-dashboard-panels.test.yml
```

Every rule of both files has a `promtool` test. The rules of `cas-alerts-prometheus.yml` are also run against injected faults by the [alert scenarios](alert-scenarios/README.md).

`cas-dashboard-panels.test.yml` runs the expressions of the Prometheus panels `Unknown sums` (overview, panel 44) and `Garbage arrival (estimate)` (`GC`, panel 38), pasted with the Grafana variables replaced. Nothing checks that the pasted text still equals the JSON: re-extract it after a change to either panel. From `utils/cas-monitoring`:

```bash
jq -r '.. | objects | select(.id == 44 and has("targets")) | .targets[0].expr' dashboards/prom/cas-prom-overview.json \
  | sed -E 's/\$(namespace|chi|disk)\b/.+/g; s/\$hostname\b/.+/g; s/\$__rate_interval/5m/g'
```

### First burst

A cell appears at its first count, so a pool with no error has no `error` cell, and the first burst creates it at its final value. `rate` and `increase` need two samples and miss it: five errors between two scrapes give `absent, 5, 5`. `or vector(0)` turns a missing cell into zero for a dashboard but cannot recover the burst, and it hides a target that is down: monitor `up` separately.

The rules in this table compare each cell with its value some time ago and count a missing cell as 0, so a first burst counts and a lone error does not:

```promql
sum by (instance) (X - (X offset 1m or 0 * X)) >= 5 and on (instance) (up offset 1m == 1)
```

| Rule | `X` | Window and threshold |
|---|---|---|
| `CasServerRootListErrors` | `ClickHouseDimensionalMetrics_cas_requests_total{object="server_root",request="list",outcome="error"}` | 5 in 1 min |
| `CasOtherGetErrors` | `ClickHouseDimensionalMetrics_cas_requests_total{object="other",request="get",outcome="error"}` | 5 in 1 min |
| `CasServerRootCasErrors` | `ClickHouseDimensionalMetrics_cas_requests_total{object="server_root",request="compare_and_swap",outcome="error"}` | 2 in 2 min (`offset 2m`) |

`CasServerRootCasErrors` needs two errors because one failed attempt that a retry or read-back settles is normal under store load. A restart hides errors for the restart time plus the window. A single failed renewal still shows in `CASWriteAdmissionRemainingSeconds`.


## Panel notes

Notes for panels whose description is too long for a tooltip. A tile shows `unknown`, never `0`, when its figure is unknown. "As old as the newest fold" means that the figure is as of the latest adopted `GC` fold. The tile `Stats age` (Prometheus) or the column `stats age` of `Garbage now: bytes, blobs, age` (SQL) shows how old.

| Panel (set) | Note |
|---|---|
| `No pool` (Prometheus) | Counts hosts that lack every selected disk. The exact state is in `system.cas_disks`. A server that waits for its old lease at start has no mounted pool yet: [restart wait](../../docs/en/antalya/cas/operations/health.md#restart-wait). One tile per pool |
| `Down` (Prometheus) | Red above `0`. The `up` term counts only targets with the labels `namespace`, `chi` and `hostname`, as in `scrape-config-example.yml`. With the operator exporter the `fetch_errors` term covers each server. See [server gone](../../docs/en/antalya/cas/operations/health.md#member-gone) |
| `Fsck finds` (Prometheus) | `no fsck result yet`: no scan since the servers started. A failed or partial scan with no findings shows in `Fsck result` and `Fsck scan`. Per disk the server with the newest scan decides, and the tile adds the disks up |
| `Live data` (both) | Referenced blobs, outdated parts included (compare `system.parts` where `active = 0`). Garbage and manifests are not counted. A referenced blob whose body is missing is counted. Can stay several times the active size after merges or mutations: [outdated parts](../../docs/en/antalya/cas/operations/troubleshooting.md#outdated-parts-hold-bytes). As old as the newest fold. SQL: disks of one pool add up; select one |
| `Garbage %` (both) | Approximate and a lower bound: blobs that no part references but `GC` has not condemned yet are not counted. It rises when a large table is dropped and falls as `GC` deletes. For the bucket itself run `SYSTEM CAS FSCK`. `unknown` while the sums are unknown: [unknown sums](../../docs/en/antalya/cas/operations/monitoring.md#pool-statistics-unknown-sums). As old as the newest fold |
| `Refs/byte` (both) | Includes sharing between replicas of one table: three replicas that reference the same blobs read `3` with no content deduplication. Bytes saved = reference payload bytes minus distinct payload bytes (panel `Deduplication: referenced and stored payload bytes`). As old as the newest fold |
| `Drops`, `Drop rounds` (both) | A count that keeps growing while `Drop rounds` stays small is the signal: `CasNamespaceBacklogGrowing`, [the backlog grows](../../docs/en/antalya/cas/operations/troubleshooting.md#dropped-tables-growing). A small age with a growing count means drops arrive faster or rounds got longer, not that `GC` stalled. `none waiting` when `Drops` is `0` |
| `Garbage age` (both) | Rounds since the oldest candidate without a confirmed deletion intent was condemned. Grows when `GC` cannot confirm intents (`CASGCIntentCreatesUnconfirmed`) or folds are suppressed (`CASGCFoldsSuppressed`). Rounds are not seconds: rounds times `cas_gc_interval_sec` estimates the wait. Orange at 5 rounds, red at 120. `CasOldestGarbageAgeHigh` fires above 120 for 15 minutes |
| `Unknown sums` (both) | Read the WARNING of the `GC` leader for the cause, and the fix in [unknown sums](../../docs/en/antalya/cas/operations/monitoring.md#pool-statistics-unknown-sums) (drain condemned candidates before `SYSTEM CAS GC REBUILD FORCE`). Prometheus: `no statistics` for a disk that is live on a selected server while no selected server shows statistics (read-only disk, `GC` disabled, or the selection leaves out the reporting server) |
| `Live data growth per day`, `Growth/day` (both) | Approximate: it uses `header_len`, and a rebuild writes absolute sums, so the series can step at a rebuild. Negative when data was dropped. Select one disk per pool. Each minute counts as an endpoint only if a server at the newest generation has both measurements |
| `Garbage now: bytes, blobs, age` (SQL) | `stats age` is the age of the newest fold any server shows. `oldest server age` and `oldest server` name the server with the oldest figures, so a server that stopped adopting folds does not hide behind fresh ones |
| `Pool members by state` (SQL) | Reads the pool on every query: refresh at 1 minute or slower and do not wrap it in `clusterAllReplicas`. `GC` reads every mount lease object each round, so hundreds of `Terminated` or `Fenced` members lengthen the round: [many departed members](../../docs/en/antalya/cas/operations/troubleshooting.md#many-departed-members). Fails during an outage |
| `Failed or throttled share of S3 requests (5 min)` (both) | Server-wide, not only CAS. Check the store status, then the object-store panels of the incident dashboard. Points with fewer than 100 requests in the window are not drawn. The alert also needs 10 such requests in the last minute |
| `Delayed and rejected INSERTs per second` (both) | Server-wide, all MergeTree tables. Many very small inserts on a CAS disk make one part and one manifest per partition touched: [too many parts](../../docs/en/antalya/cas/operations/troubleshooting.md#inserts-too-many-parts). Alert: `CasInsertsRejected` |
| `Most parts in one partition` (both) | Inserts are delayed at the table setting `parts_to_delay_insert` and rejected at `parts_to_throw_insert`, unless the average part size is above a nonzero `max_avg_part_size_for_too_many_parts`. A nonzero query or profile setting of the same name overrides the table value. Read the table values from `system.tables.engine_full`, not from `system.merge_tree_settings` (the server default) |
| `Garbage arrival (estimate)` (both) | The statistics change once per fold, so the line moves in steps. `CASBlobsDeletedBytes` counts deletions of every CAS disk of the selected servers, so with several CAS disks the estimate includes disks that are not selected. Prometheus: one line per installation (`namespace`, `chi`): select one disk of every pool whose deletions the selected servers count |
| `Pool inventory (latest GC statistics)` (SQL) | `dedup_by_count` = references per referenced blob. `dedup_by_bytes` = reference payload bytes over distinct payload bytes. `live_stored` = referenced payload bytes + `blobs_referenced` x `header_len` (approximate). `garbage_share` = condemned bytes / (condemned bytes + `live_stored`). `oldest_removing_age_rounds`: rounds since the oldest dropped table was dropped |
| `CAS requests per second by object kind` (Prometheus, incident) | Reads the server's own endpoint (`ClickHouseDimensionalMetrics_cas_requests_total`): empty with the operator exporter and with `scrape-config-example.yml`. Its series carry `instance`, not `namespace`, `chi` and `hostname`, so they add up over every scraped server whatever the filters. Rates can miss the first burst of each label combination: check `system.dimensional_metrics` |
| Counter tiles (Prometheus overview): `Lease lost`, `Remount fail`, `Disks lost`, `Exclusive`, `GC` safety events | `no value` when no server exports the counter, for example without `system_events_show_zero_values = 1` |
| `S3 requests, errors and throttling per second`, `Throttling and object-store errors per second`, `Throttling, errors and CAS retries per second` | Server-wide. Which answers count as errors is in [requests by object, request and outcome](../../docs/en/antalya/metrics_and_events.md#cas-requests-total): an expected `404`, `412` or `409` of a CAS request is not an error |
