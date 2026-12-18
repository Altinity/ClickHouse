# CAS monitoring: Grafana dashboards and Prometheus alert rules

Dashboards and alert rules for the content-addressed storage (CAS) disk. Metric meanings are in
[`docs/en/antalya/cas/operations/monitoring.md`](../../docs/en/antalya/cas/operations/monitoring.md).

```
dashboards/sql/    3 dashboards, ClickHouse datasource (system tables)
dashboards/prom/   3 dashboards, Prometheus datasource (operator metric names)
alerts/            cas-alerts-prometheus.yml, cas-alerts-operator.yml
alerts/tests/      promtool unit tests
alert-scenarios/  Docker Compose fault-injection test of the Prometheus rules
scrape-config-example.yml   renames built-in endpoint series to operator names
```

## Dashboards

Import each JSON file: Grafana, Dashboards, New, Import. Or provision the directories as file providers.
Each file has a fixed `uid`, so a second import replaces the first.

| Set | Datasource | Variables to set |
|---|---|---|
| `sql/` | Altinity ClickHouse plugin (`vertamedia-clickhouse-datasource`), pointed at one server of the cluster | `ds`, `cluster`, `disk`, `host`, `header_len`, `gc_interval_sec` |
| `prom/` | Prometheus | `datasource`, `namespace`, `chi`, `hostname`, `disk`, `header_len`, `gc_interval_sec` |

- `header_len` and `gc_interval_sec` are text boxes with defaults `256` and `60`. No table or metric exposes `blob_header_len` (a pool constant, 256 unless the pool was created with another value) or `cas_gc_interval_sec`. `header_len` turns referenced payload bytes into stored bytes (`Live data (stored)`, `Garbage share`, the stacked bytes panel, growth). `gc_interval_sec` turns an age in rounds into seconds (`Dropped tables waiting, oldest (about s)`, together with the last round length of the leader). Only the overview dashboards have `gc_interval_sec`. A pool with other values reads wrong until you change them.
- The pool size, garbage and deduplication panels read the newest GC statistics. Disks that mount one pool show the same figures and the panels add them up: select one disk per pool. A figure that is unknown (`NULL` or no metric, for example after an upgrade until `SYSTEM CAS GC REBUILD FORCE`) shows "no value", never 0. The tile `Pool statistics: unknown sums` says which group is unknown.
- `prom/` panels aggregate per pool: every sum, minimum and maximum groups by `namespace` and `chi`, so two clusters on one Prometheus never add up. A stat tile shows one value per pool, titled `namespace/chi`; time series legends start with it. Pick one `namespace` and `chi` to see one pool.
- `cluster` must name a cluster that lists every CAS server as a replica: panels use `clusterAllReplicas`.
- The SQL user needs `SELECT` on `system.cas_*`, `system.asynchronous_metrics`, `system.asynchronous_metric_log`, `system.metric_log`, `system.part_log`, `system.tables`, `system.clusters` and `system.one` (the variables). The incident dashboard also reads `system.dimensional_metrics`, `system.errors` and `system.query_log`. `system.query_log` holds query text: grant it only to roles that may see it. Without a grant the matching panels fail and the rest keeps working.
- `Pool members that can hold GC back` reads `system.cas_pool_members`, which lists the object store on every query. It runs on the datasource's server only. Refresh at 1 minute or slower.
- `prom/` expects the Kubernetes operator exporter's names: `chi_clickhouse_metric_*`, `chi_clickhouse_event_*`, labels `chi`, `namespace`, `hostname`. Set `system_events_show_zero_values = 1` in the profile of the user the exporter connects as. Without it, `system.events` hides events whose count is 0, so the first burst after a server start is invisible to `increase` and `rate`. The `disk` variable is the disk name with every character outside `[a-zA-Z0-9_:]` replaced by `_`.
- To use the server's own `/metrics` endpoint with `prom/`, rename the series on scrape: see `scrape-config-example.yml`.
- The operator exporter does not export `system.dimensional_metrics` or histograms. `cas_requests_total` and latency percentiles exist only on the server's own endpoint. The SQL incident dashboard shows the request outcomes from the system tables.
- The panel `CAS requests per second, by object kind` on the Prometheus incident dashboard reads the server's own endpoint (`ClickHouseDimensionalMetrics_cas_requests_total`). It stays empty with the operator exporter and with `scrape-config-example.yml`, which keeps only the `chi_clickhouse_*` series.

| Dashboard | Answers |
|---|---|
| Overview | Is the pool healthy now: disks live, writes paused, write time left, GC leaders, GC stopped, last good GC round, GC round running now, fsck findings, store error rate. How big is the pool: live data, garbage share, deduplication by bytes, dropped tables waiting, oldest garbage, whether the sums are known, growth per day. State per server and trends. |
| GC and garbage | Does GC run, how long are rounds, did rounds fail, how much garbage waits, how fast it is reclaimed and arrives, pool bytes by class, deduplication by bytes, inline stock, manifest size, cache rates. |
| Incident and requests | Object-store errors and latency, lease losses, write pauses, fences, remounts. SQL set also finds one part, table, blob or query. |

A panel that is empty when healthy says so in its description.

## Where a panel or rule leads

The panel descriptions and the rule `runbook_url` fields link these cases in [`troubleshooting.md`](../../docs/en/antalya/cas/operations/troubleshooting.md) and [`health.md`](../../docs/en/antalya/cas/operations/health.md):

| You see | Case |
|---|---|
| `Pool members by state` lists many `Terminated` or `Fenced` members; GC rounds grow; `CasMountsFencedByGC` fires for servers that are not yours | [many departed members](../../docs/en/antalya/cas/operations/troubleshooting.md#many-departed-members) |
| `Dropped tables waiting (count)` grows while the age stays small; `CasNamespaceBacklogGrowing` | [the backlog grows](../../docs/en/antalya/cas/operations/troubleshooting.md#dropped-tables-growing) |
| `Delayed and rejected INSERTs per second`; `CasInsertsRejected` | [too many parts](../../docs/en/antalya/cas/operations/troubleshooting.md#inserts-too-many-parts) |
| `Live data (stored)` and the bucket stay high after merges or mutations | [outdated parts](../../docs/en/antalya/cas/operations/troubleshooting.md#outdated-parts-hold-bytes) |
| `Servers not scraped` or `Disks not live` above 0 after a hard kill; `CasServerDown` | [the restart wait](../../docs/en/antalya/cas/operations/health.md#restart-wait) |

## Alert rules

| File | Scrape source | Metric names |
|---|---|---|
| `alerts/cas-alerts-prometheus.yml` | server's built-in endpoint | `ClickHouseAsyncMetrics_*`, `ClickHouseProfileEvents_*`, `ClickHouseDimensionalMetrics_*`; label `instance` |
| `alerts/cas-alerts-operator.yml` | Kubernetes operator exporter | `chi_clickhouse_metric_*`, `chi_clickhouse_event_*`; label `hostname` |

Before use, change the placeholders listed at the top of each file:

- Disk name: per-disk metrics end in `_cas`. Replace it with your disk name. Characters outside `[a-zA-Z0-9_:]` become `_`.
- Pool size: `CasPoolMemberMissing` uses `3`.
- Blob header: `CasGarbageShareHigh` uses `256` for `blob_header_len`.
- Pools: `cas-alerts-operator.yml` groups by `namespace` and `chi`, so one copy judges each pool on its own. `CasGcSchedulerMissing` is the exception (`absent` is true only when no pool exports the metric): add a `chi` or `namespace` matcher to it. In `cas-alerts-prometheus.yml` add `job` or `instance` matchers if several pools share one Prometheus.
- Thresholds assume a 15 s scrape, `cas_gc_interval_sec` 60 and `cas_mount_lease_ttl_ms` 40000. `CasNoGcLeader` uses `for: 3m` = 3 x `cas_gc_interval_sec`: after a leader stops, another server takes over only after two observations of the frozen lease at least one interval apart. Scale `for` with the interval.
- Several CAS disks: copy once per disk, and rename the copies, only the rules whose metric name ends in the disk name: `CasWritesPaused`, the GC rules (`CasNoGcLeader`, `CasGcSchedulerMissing`, `CasGcNoFirstSuccess`, `CasGcStopped`, `CasGcStoppedEverywhere`, `CasGcSuccessStale`, `CasGcRoundSlow`, `CasGcRoundRunningTooLong`), `CasPoolMemberMissing`, the pool-statistics rules (`CasPoolBlobSumsUnknown`, `CasPoolManifestSumsUnknown`, `CasGarbageShareHigh`, `CasOldestGarbageAgeHigh`), `CasNamespaceBacklogGrowing`, `CasFsckProblem`, `CasFsckIncomplete`, and the `CASNamespacesWedged` term of `CasRefAppendStuck`. Rules on profile events, `cas_requests_total` (no disk label) or `up` are per server: keep one copy.
- Pools that must run GC: keep `CasGcSchedulerMissing` and `CasGcNoFirstSuccess`. Without GC data the other GC rules are silent. Remove both rules for a pool that runs without GC.
- `CasServerDown` in `cas-alerts-prometheus.yml` expects the scrape job `clickhouse`. With `scrape-config-example.yml` (job `clickhouse_chi`) use `cas-alerts-operator.yml` and replace its `CasServerDown` with `up{job="clickhouse_chi"} == 0`: the operator rule needs the operator exporter's `chi_clickhouse_metric_fetch_errors{fetch_type="system_metrics"}`.
- `CasRequestGaveUp` and `CasBlobPublishGaveUp` count different failures. The first counts engine writes, such as ref-log and mount writes, that ended without a proven outcome or were refused before sending. The second counts a data blob upload that ended with an exception after at least one failed attempt: the `INSERT`, merge or mutation fails, and `CASRequestGaveUp` stays flat. Keep both.
- `CasWritesPaused` fires only for a pause of 30 s or more. `CasWritesPausedRepeatedly` (warning) counts pauses on the profile event `CASMountWritePauses` and fires at 3 or more in 10 minutes, so pauses shorter than 30 s are not lost. It stays true for 10 minutes after the last pause.
- `CasStoreErrorRatioHigh` (ticket) fires when over 5% of a server's S3 requests fail or are throttled over 5 minutes, with at least 100 requests in the window and at least 10 failures in the last minute, for 1 minute. It clears about a minute after the failures stop. The counters are server-wide: they include every S3 use of the server, not only CAS. Both rule files subtract the expected `404` answers of the blob `HEAD` that precedes each new CAS blob: exactly in the Prometheus file (`cas_requests_total` head misses), approximately in the operator file (`CASBlobsWritten` minus `CASBlobsWrittenOverIntent`). The 5% threshold and the two guards were calibrated on recorded runs against a local S3 emulator; a real store may need other values. It does not see a short brownout that burst traffic dilutes in the 5 minute window. `cas-alerts-operator.yml` also has `CasStoreErrorShare` (page): over 25% of requests fail or are throttled over 2 minutes, with more than 20 requests, for 1 minute.
- `CasNamespaceBacklogGrowing` (ticket) fires when more than 50 dropped tables wait for GC and the count is higher than 30 minutes ago, for 10 minutes. The age tile stays small in that case. Set 50 for the drop rate of your pool. The rule reads the newest statistics generation. See [the backlog case](../../docs/en/antalya/cas/operations/troubleshooting.md#dropped-tables-growing).
- `CasInsertsRejected` (warning) fires when `RejectedInserts` rose in 10 minutes: a MergeTree table refused `INSERT` blocks with `TOO_MANY_PARTS`. The counter is server-wide, not CAS only. The `INSERT pressure` row of the overview dashboards shows `DelayedInserts`, the earlier sign, and the parts per partition. See [the `TOO_MANY_PARTS` case](../../docs/en/antalya/cas/operations/troubleshooting.md#inserts-too-many-parts).
- `CasFsckProblem`, `CasFsckIncomplete` and `CasFsckRunFailed` stay silent until someone runs `SYSTEM CAS FSCK`: the server runs no scan by itself, and the `CASFsck*` metrics are absent until the first scan. To get these rules a signal, schedule a scan, for example a cron job that runs `clickhouse-client --query "SYSTEM CAS FSCK <disk>"` on one server. A scan reads and lists the whole pool: run it rarely.
- The four pool-statistics rules (`CasPoolBlobSumsUnknown`, `CasPoolManifestSumsUnknown`, `CasGarbageShareHigh`, `CasOldestGarbageAgeHigh`) are `ticket` rules. The two unknown-sums rules wait an hour: the figures stay unknown after an upgrade until one `SYSTEM CAS GC REBUILD FORCE`. The two garbage rules use thresholds that no run on a real pool has checked (share over a half and 1 GiB for 6 hours; 120 rounds for 15 minutes): tune them.
- Do not alert on `CASPoolStatisticsAgeSeconds` alone. It also grows on a quiet pool, where GC has nothing to fold. Use the GC-stopped rules (`CasGcStopped`, `CasGcStoppedEverywhere`, `CasGcSuccessStale`).
- Fsck rules and tiles read the newest scan of any server: each server keeps only its own last scan, and the built-in endpoint cannot match scans per disk. Select one disk in a multi-disk pool.

Every rule has a `summary`, a `description` (what it means and what to check first) and a `runbook_url`: a docs path from the repository root. Replace the paths with your docs URL.

In `/api/v1/alerts`, `activeAt` is when the condition began. The alert fires `for:` later, so `activeAt` is earlier than the firing time.

## Load the rules

Point Prometheus at the files, check the config, reload, and confirm the rules are loaded.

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

## Check the rules

```bash
promtool check rules alerts/cas-alerts-prometheus.yml alerts/cas-alerts-operator.yml
cd alerts/tests
promtool test rules cas-alerts-prometheus.test.yml cas-alerts-operator.test.yml cas-alerts-scoped.test.yml
```

The rules of `cas-alerts-prometheus.yml` are also run against injected faults by the [alert scenarios](alert-scenarios/README.md).

Rules that only have synthetic tests (no real fault run triggered them):

- `cas-alerts-prometheus.yml`: `CasPoolBlobSumsUnknown`, `CasPoolManifestSumsUnknown`, `CasGarbageShareHigh`, `CasOldestGarbageAgeHigh`, `CasNamespaceBacklogGrowing` and `CasInsertsRejected`. The alert scenarios fire and clear every other rule of this file. `CasGcRoundRunningTooLong` needs the opt-in long scenario (`CASALERT_LONG=1`, about half an hour).
- `cas-alerts-prometheus.yml`, single cases: an error cell that appears already at 5 or more for `CasServerRootListErrors` and `CasOtherGetErrors`, and the two-errors-in-2-minutes form of `CasServerRootCasErrors`. The scenarios do not tell whether a rule fired on a first burst or on growth.
- `cas-alerts-operator.yml`: every rule except those fired in the manual run described next. The scenarios scrape the server's own Prometheus endpoint, not the operator's exporter. A separate manual run with the operator's metrics exporter (version 0.28.0, run outside Kubernetes) confirmed that every metric name the rules and the operator-format dashboards read exists, and fired and cleared `CasServerDown`, `CasGcStoppedEverywhere`, `CasGcStopped`, `CasGcSuccessStale`, `CasNoGcLeader`, `CasFsckRunFailed` and `CasGcRoundsFailed`. No run used a real Kubernetes cluster.

Rules without a promtool test: `CasWritesPaused`, `CasConnectFailures`, `CasRequestGaveUp`, `CasMountsFencedByGC`, `CasRefAppendStuck` and `CasGcSuccessStale` in both files, and `CasServerDown` in `cas-alerts-prometheus.yml`. The alert scenarios fire and clear the `cas-alerts-prometheus.yml` rules among them.

`CasNoGcLeader` is unit-tested for a healthy start-up, a 2 minute hand-over, a lasting loss and absent data, and was replayed on recorded runs.
