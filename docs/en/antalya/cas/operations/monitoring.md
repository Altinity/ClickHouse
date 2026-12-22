---
description: 'Set up monitoring for content-addressed storage (CAS): system tables, key metrics, every alert rule of the monitoring kit, pool statistics and GC health.'
sidebar_label: 'Monitoring'
sidebar_position: 2
slug: /antalya/cas/operations/monitoring
title: 'CAS Monitoring and Alerts'
doc_type: 'guide'
---

# CAS monitoring and alerts {#monitoring}

This page lists what to scrape, what to watch and what each alert rule means. For the daily checks, see [health](/antalya/cas/operations/health). For incident tooling, see [debugging](/antalya/cas/operations/debugging). For symptoms, see [troubleshooting](/antalya/cas/operations/troubleshooting).

| I want to | Go to |
|---|---|
| Install dashboards and alert rules | [The monitoring kit](#kit) |
| Turn on the Prometheus endpoint or the log tables | [Set up](#set-up) |
| Know which metrics to watch | [Key metrics](#key-metrics) |
| Know what an alert means and what to do | [Alert rules](#alert-rules) |
| Read the size, garbage and deduplication figures | [Pool statistics](#pool-statistics) |

## The monitoring kit {#kit}

The kit is in the source repository, in `utils/cas-monitoring/`. The server packages do not install it: take it from a checkout of the version you run.

- `dashboards/`: three Grafana dashboards for the ClickHouse datasource and three for Prometheus (overview, `GC` and garbage, incident).
- `alerts/`: two rule files, `cas-alerts-prometheus.yml` for the server's own endpoint and `cas-alerts-operator.yml` for the Kubernetes operator's exporter, with `promtool` tests.
- Installation, scoping to a pool and the rule tests are in `utils/cas-monitoring/README.md`.

## Set up {#set-up}

### Enable the Prometheus endpoint {#enable-prometheus}

The shipped `config.xml` has the `<prometheus>` section commented out. Add it to a file in `config.d/`:

```xml
<clickhouse>
    <prometheus>
        <endpoint>/metrics</endpoint>
        <port>9363</port>
        <metrics>true</metrics>
        <events>true</events>
        <asynchronous_metrics>true</asynchronous_metrics>
    </prometheus>
</clickhouse>
```

Scrape `http://<host>:9363/metrics`. Dimensional metrics such as `ClickHouseDimensionalMetrics_cas_requests_total` are exposed by default.

- Check that the output has `ClickHouseAsyncMetrics_CASDiskIsLive_cas`. It exists in every disk state, so it proves the asynchronous metrics are on.
- Give each scrape target a label for its pool, for example `job="cas-pool-a"`. The metric names do not name the pool.
- The disk names `my-disk` and `my_disk` give the same metric name. Use distinct names.

### Metric names {#metric-names}

The Prometheus name is built from the metric kind and the name in the tables:

| Kind | Prometheus name |
|---|---|
| Profile event | `ClickHouseProfileEvents_<event>` |
| Current metric | `ClickHouseMetrics_<metric>` |
| Asynchronous metric | `ClickHouseAsyncMetrics_<metric>_<disk>` |
| Dimensional metric | `ClickHouseDimensionalMetrics_<metric>` |

Every character outside `[a-zA-Z0-9_:]` becomes `_`: the disk `my-disk` gives `..._my_disk`. The Kubernetes operator's exporter uses `chi_clickhouse_metric_<metric>` and `chi_clickhouse_event_<event>`. It reads `system.metrics`, `system.asynchronous_metrics`, `system.events` and `system.errors`, so it has no `cas_requests_total` and no histograms. Set `system_events_show_zero_values = 1` in the profile of the exporter's user: otherwise a zero event is not exported and `increase` rules miss the first burst after a start.

### Enable the log tables {#enable-logs}

`system.cas_log` and `system.cas_gc_log` need these sections in the server config. The shipped `config.xml` has them. A minimal config does not, and queries on the tables fail with `UNKNOWN_TABLE`. Save the sections as a file, for example `/etc/clickhouse-server/config.d/cas_logs.xml`. Restart the server after you add them.

```xml
<clickhouse>
    <cas_log>
        <database>system</database>
        <table>cas_log</table>
        <partition_by>toYYYYMM(event_date)</partition_by>
        <flush_interval_milliseconds>7500</flush_interval_milliseconds>
    </cas_log>
    <cas_gc_log>
        <database>system</database>
        <table>cas_gc_log</table>
        <partition_by>toYYYYMM(event_date)</partition_by>
        <flush_interval_milliseconds>7500</flush_interval_milliseconds>
    </cas_gc_log>
</clickhouse>
```

Rows are best effort: a full queue drops them with a warning, and a row appears only after the flush interval. A missing row does not prove that nothing happened.

## The system tables {#system-tables}

| Table | One row per | Use it for |
|---|---|---|
| [`system.cas_disks`](/operations/system-tables/cas_disks) | CAS disk of this server. From memory | Disk state and why, write admission, lease renewal, wedged namespaces |
| [`system.cas_pool_members`](/operations/system-tables/cas_pool_members) | Mount lease in the pool. Read live from the bucket on every query | Who is in the pool, lease and epoch of each |
| [`system.cas_gc`](/operations/system-tables/cas_gc) | CAS disk of this server. From memory | Whether this server leads `GC`, last success, [pool statistics](#pool-statistics) |
| [`system.cas_gc_log`](/operations/system-tables/cas_gc_log) | `GC` round attempt (`RoundStart`, `RoundFinish`) and phase reached (`PhaseFinish`) | Round outcomes, duration, where a round's requests went |
| [`system.cas_log`](/operations/system-tables/cas_log) | Writer or `GC` decision | Forensics for one part, blob or round. It records retried lease renewals and retried or failed blob `HEAD` requests (`BlobProbe`), not every store retry. Use the request metrics for the error rate |

Rules for a monitor that polls these tables:

- Read `system.cas_disks` for all disks in one query. Alert on `state != 'Live'`, on `is_read_only` where the disk should write, and on `write_admission_remaining_milliseconds` = `0`.
- Read `system.cas_pool_members` one disk per query (`WHERE disk_name = '<disk>'`). A query over all disks fails when one pool is unreachable.
- `state` in the CAS tables and `system.cas_log.status` are `Enum8`: compare them only with their values (`!=` with another string is an exception). `system.cas_gc_log.status`, `system.cas_gc.last_round_status` (nullable) and the `status` of `SYSTEM CAS` results are strings: an unknown value matches no row and raises no error. `system.cas_gc` statistics and `statistics_time` are nullable: compare statistics of one `statistics_generation`, because servers see a new generation at different times.
- `GC` rows in `system.cas_log` carry the candidate `gc_round_number`, and a failed attempt can share it with a later one. Join on `gc_round_attempt_id` with the `RoundFinish` row of `system.cas_gc_log` where `gc_generation` is set to keep the attempt that committed.

## Key metrics {#key-metrics}

First look: the CAS counters of this server that are above `0`. Take two samples to see which still grow.

```sql
SELECT event, value FROM system.events WHERE event LIKE 'CAS%' AND value > 0 ORDER BY event;
```

A short list for a first pass. The full list of CAS events and metrics is in [Antalya profile events and metrics](/antalya/metrics-and-events). Alert names are in [alert rules](#alert-rules). Metrics marked (async) are asynchronous metrics `<metric>_<disk>`.

| Metric | Healthy | Nonzero or high means |
|---|---|---|
| `CASDiskIsLive` (async) | `1` | The disk is not `Live`: writes paused, pool identity lost or replaced, startup, shutdown or a forget. `state` in `system.cas_disks` names it. Exists in every state |
| `CASDiskWritesPaused` (async) | `0` | The server refuses writes. Absent in other states, so use `CASDiskIsLive` |
| `CASWriteAdmissionRemainingSeconds` (async) | well above `0` | Seconds of lease left before writes stop. Absent on a read-only disk or with an unknown lease clock |
| `CASMountWritePauses` | `0`, or rare | The server paused writes. A pause that ends between two observations is not counted |
| `CASAdmissionRefusedReads`, `CASAdmissionRefusedWrites` | `0`, or a short burst | Reads or writes of table refs were refused with code 210 for lack of lease time. A write refused at the manifest upload counts in `CASRequestGaveUp` and `CASRetryLater` instead |
| `CASMountsFencedByGC` | `0` | `GC` fenced an expired mount. Check `system.cas_pool_members` for a member that should have unmounted cleanly |
| `CASGCIsLeader` (async) | `1` on one server | Sum over the pool is not `1` |
| `CASGCIsStopped` (async) | `0` | `GC` is stopped on this server |
| `CASGCLastSuccessAgeSeconds` (async) | small on the leader | Absent until the server's first round as leader. Only the leader keeps it small |
| `CASGCRoundRunningSeconds` (async) | below your longest round | A growing value is a round stuck in a request or a phase |
| `CASGCRoundsFailed` | `0`, or rare | A round ended `Failed`. A steady rate needs action: read `last_error` in `system.cas_gc` |
| `CASGCRoundsCancelled` | follows `SYSTEM CAS GC STOP` and shutdown | A rate without these is a finding |
| `CASRequestReissue` | follows store trouble and write contention | The request engine retried a request. A retry that succeeds raises only this |
| `CASRequestGaveUp` | `0` | A write ended without a proven outcome, or was refused before any request was sent. It also counts background work, so it can be far above the number of failed statements. It does not count the deletes of `GC`: for them read `CASGCRoundsFailed`. First check: the failed statements, [failed insert](/antalya/cas/operations/health#failed-insert) |
| `CASBlobPublishGaveUp` | `0` | A data blob upload failed after at least one attempt: the `INSERT`, merge or mutation failed. Not counted in `CASRequestGaveUp`. First check: the exception in `system.query_log` |
| `CASRequestConnectFailureHint` | `0` | Failed write attempts whose transport error names a failed connection. The server cannot open connections to the store: [bad state A](/antalya/cas/operations/health#writes-paused), step 2 |
| `CASRefAppendWedged` | `0` | A ref log append ran out of retries after an uncertain `PUT`. Ref log progress of that namespace can stall |
| `CASRefNeedsRecovery` | `0` | A ref log lane refuses writes until durable replay completes. Check the server log for recovery warnings. `namespaces_wedged` in `system.cas_disks` counts unresolved appends only and can be `0` while recovery is required |
| `CASNamespacesWedged` (async) | `0` | Namespaces with stopped ref appends |
| `CASGCIntentCreatesUnconfirmed` | `0` | A deletion intent create did not confirm. The blob stays a candidate. Sustained growth means store errors |
| `CASGCIntentTokenRejected`, `CASBlobReuseTokenRejected`, `CASGCIntentStandingAnomaly`, `CASGCUndecodableBlobBody`, `CASBlobPublishDigestMismatch`, `CASRefCheckpointNotAdvanced`, `CASRefRollbackBestEffortDropFailed` | `0` | An integrity or safety event. `GC` deletes nothing for the blob involved, and the server log names it. Meanings: [Antalya events](/antalya/metrics-and-events#cas) |
| `CASFsckRunsFailed` | `0` | A `SYSTEM CAS FSCK` run ended with an exception. Run it again and read the exception |
| `cas_requests_total` (dimensional) | follows traffic | A rising `error` or `conflict` rate: see [reading `cas_requests_total`](#reading-cas-requests-total) |

Counter notes that hold for every `system.events` counter:

- A counter that never increased can be absent from `system.events`. Query with `system_events_show_zero_values = 1` to tell "never happened" from "not shown".
- A restart resets `system.events`. For a total across restarts, sum the per-second deltas in `system.metric_log`.

### Reading `cas_requests_total` {#reading-cas-requests-total}

One count is one attempt of a storage call. A retry by the request engine is another attempt. Group by `object`, `request` and `outcome` to see which call fails:

```sql
SELECT labels['object'] AS object, labels['request'] AS request, labels['outcome'] AS outcome, value
FROM system.dimensional_metrics
WHERE metric = 'cas_requests_total' AND labels['outcome'] IN ('error', 'conflict')
ORDER BY value DESC;
```

[Requests by object, request and outcome](/antalya/metrics-and-events#cas-requests-total) lists the labels.

| `outcome` | Requests | Normal? |
|---|---|---|
| `ok` | all | Yes |
| `exists` | `put` | Yes: a create found the key present |
| `miss` | `head`, `get`, `delete` | Yes: CAS probes for objects that may be absent. A steady rate is no sign of loss |
| `conflict` | `compare_and_swap`, `delete` | Yes at a low rate. A rising rate means contention |
| `error` | all | Not as a steady rate. It counts every attempt that threw, including attempts a later retry completed |

What it does not count: reads of part data, staging uploads, capability checks and sentinel reads, and retries inside the storage client. `S3ReadRequestsCount` and `S3WriteRequestsCount` count HTTP calls including SDK retries, so the two families differ. Neither equals the provider's billed requests: use the provider's usage report for cost. A conditional batch delete of blobs counts as one `delete_batch` request.

`S3ReadRequestsErrors` and `S3WriteRequestsErrors` do not count an answer that a CAS request declares as expected (a missing key, a failed own condition). A missing bucket normally counts; a `HEAD` that expects a missing key excludes every `404`, because its answer has no body that tells a missing bucket from a missing key. The exact list is on [Antalya events](/antalya/metrics-and-events#cas-requests-total).

**The first burst.** A cell appears at its first count, so a pool with no error has no `error` cell, and the first burst creates it at its final value. `rate` and `increase` miss it. Some rules count a missing cell as `0` to catch it: see the section "First burst" of `utils/cas-monitoring/README.md`.

To find the cause, read `system.errors` (codes such as `S3_ERROR` or `NETWORK_ERROR`) and the `error` column of `system.blob_storage_log`. Neither says which CAS call failed: the labels do. Some rows of `system.errors` are normal on a healthy pool: [messages that look like errors but are normal](/antalya/cas/operations/troubleshooting#normal-noise). A `Delete` row of `system.blob_storage_log` for a CAS blob has `data_size = 18446744073709551615` (size not known): do not sum it.

### Mount renewal and remount counters {#mount-renewal-remount-counters}

These events are process-global. Compare deltas over the incident window and match them with `server_root_id` in `system.cas_log`.

| Event | Counts |
|---|---|
| `CASMountLeasesLost` | One per `Live` to `TransientNotLive` recovery generation. Several per hour on one host is flapping |
| `CASMountRemountsFailed` | One per whole remount attempt that did not restore `Live` |
| `CASMountRenewalDeadlineExceeded` | One per bounded renewal (startup, remount, member removal) stopped because too little confirmed lease was left. A mount's own background renewal never counts here |

```sql
SELECT event, value
FROM system.events
WHERE event IN ('CASMountRenewalDeadlineExceeded', 'CASMountLeasesLost', 'CASMountRemountsFailed')
SETTINGS system_events_show_zero_values = 1;
```

`system.cas_log` records only nontrivial renewals: a `MountLeaseRenew` row after a retry or a settling read, or a terminal `Conflict` or `Failed`. Every whole remount attempt writes one `MountRemount` row. A first-attempt success writes no row. The `reason` values are in [debugging](/antalya/cas/operations/debugging#trace-renewal-remount).

## Alert rules {#alert-rules}

The two rule files in `utils/cas-monitoring/alerts/` hold the rules below. Each rule has a `runbook_url` to the section named in "First action". `Both` means both files. The operator file groups pool rules by `namespace` and `chi`.

**Edit the rules before you load them.** Unedited rules stay silent (a wrong disk name) or fire wrongly (a wrong pool size). The values are listed at the top of each file:

1. The disk suffix `_cas` of every per-disk metric: your disk name.
2. The pool size `3` in `CasPoolMemberMissing`: the number of writable servers in the pool.
3. The blob header `256` in `CasGarbageShareHigh`: the `blob_header_len` of the pool.
4. The dropped-table threshold `50` in `CasNamespaceBacklogGrowing`: set it for the drop rate of your pool.
5. The job name `clickhouse` in `CasServerDown`: your scrape job.
6. The `runbook_url` paths: your docs URL. Drop `docs/en` and `.md`, put your docs site root in front, keep the anchor: `docs/en/antalya/cas/operations/health.md#writes-paused` becomes `https://<docs-site>/antalya/cas/operations/health#writes-paused`.

Then load them as the section "Load the rules" of `utils/cas-monitoring/README.md` says.

**First step of an incident: list the alerts of the last hours, not only of this moment.** An alert that fired and ended is not in `/api/v1/alerts`, and it is often the one that names the cause. In Prometheus:

```promql
max_over_time(ALERTS{alertname=~"Cas.*", alertstate="firing"}[3h])
```

With `alertstate="pending"` the same query also shows conditions that did not last long enough to fire: an early sign.

Scope and timing:

- **Scrape and evaluate every 15 s.** The rule groups set `interval: 15s`, which overrides the global `evaluation_interval`. With a 60 s scrape an `increase(...[1m])` window holds one sample, so `CasConnectFailures` cannot fire. With a slower scrape one failed sample can fire `CasWritesPaused` and `CasServerDown`.
- **Scope the pool rules to one pool.** Metric names do not name the pool, so one healthy pool can hide a stalled one. If several pools share one Prometheus, load one copy of these rules per pool. Built-in file: add a label that selects the pool, for example `job="cas-pool-a"`, to every selector. Operator file: `namespace` and `chi` name an installation, not a pool. With one pool per shard, add a `hostname` matcher for the servers of the pool.
- **Several CAS disks:** copy and rename only the rules whose metric name ends in the disk name, and the `CASNamespacesWedged` term of `CasRefAppendStuck`. Other rules on profile events, on `cas_requests_total` or on `up` are per server: keep one copy.
- **Thresholds assume** `cas_gc_interval_sec` 60 and `cas_mount_lease_ttl_ms` 40000.
- **Silent when scrapes are lost.** Rules that describe the servers that report stay silent if every scrape is lost. Alert on `up` first: `CasServerDown` does it.
- In `/api/v1/alerts`, `activeAt` is when the condition began. The alert fires `for` later.

### Writes and members {#writes-paused-alert}

| Alert | Severity | Fires when | `for` | First action |
|---|---|---|---|---|
| `CasWritesPaused` | page | `CASDiskIsLive` is `0`, or `CASDiskWritesPaused` is `1`, on a server | 30 s | [Writes paused](/antalya/cas/operations/health#writes-paused) |
| `CasWritesPausedRepeatedly` | warning | `CASMountWritePauses` grows by 3 or more in 10 min | 0 | [Writes paused](/antalya/cas/operations/health#writes-paused) |
| `CasMountLeaseTrouble` | page | A lease was lost, a remount failed or a bounded renewal ran out of lease, in 10 min | 0 | [Remount flow](/antalya/cas/operations/troubleshooting#mount-renewal-remount-flow) |
| `CasRefAppendStuck` | page | `CASRefAppendWedged` or `CASRefNeedsRecovery` grew in 10 min, or `CASNamespacesWedged` is above `0` | 0 | [Commit errors](/antalya/cas/operations/troubleshooting#cas-commit-errors) |
| `CasMountsFencedByGC` | page | `GC` fenced a mount in the last 5 min | 0 | [Server gone](/antalya/cas/operations/health#member-gone) |
| `CasServerDown` | page | A target is down: `up{job="clickhouse"} == 0` (built-in file), or `fetch_errors` is `1` (operator file) | 30 s | [Server gone](/antalya/cas/operations/health#member-gone) |
| `CasPoolMemberMissing` | warning | Fewer than 3 live pool members on the newest statistics generation | 1 min | [Check 5](/antalya/cas/operations/health#check-members) |

Notes:

- `CasWritesPaused` fires only for a pause of 30 s or more.
- A shorter pause that ends in a renewal is normal after a short store failure, yet `INSERT` queries fail with code 210 during it.
- `CasWritesPausedRepeatedly` counts pauses: one long pause can count several times, a pause that ends between two observations is not counted, and the alert clears when fewer than 3 counts remain in the window. Repeated short pauses can also fire `CasRequestGaveUp` or `CasServerRootCasErrors`.
- `CasWritesPaused` has no series when a server is down or the server cannot read the disk state, and it misses a live read-only disk. For servers that must write, also check that `CASWriteAdmissionRemainingSeconds` exists and is above `0` on every target, and read `is_read_only` in SQL.
- With `CasServerDown` and the operator exporter, the exporter's `fetch_errors` stands in for `up`. With the sample scrape config (job `clickhouse_chi`) replace the rule with `up{job="clickhouse_chi"} == 0`.

### Store requests {#store-requests-alerts}

| Alert | Severity | Fires when | `for` | First action |
|---|---|---|---|---|
| `CasServerRootListErrors` | page | 5 or more failed `server_root` list attempts in 1 min. Built-in file only | 0 | [Reading `cas_requests_total`](#reading-cas-requests-total) |
| `CasServerRootCasErrors` | page | 2 or more failed server root conditional writes in 2 min. Built-in file only | 0 | [Reading `cas_requests_total`](#reading-cas-requests-total) |
| `CasOtherGetErrors` | warning | 5 or more failed `other` `get` attempts in 1 min. Built-in file only | 0 | [Reading `cas_requests_total`](#reading-cas-requests-total) |
| `CasConnectFailures` | page | `CASRequestConnectFailureHint` grew by more than 2 in 1 min | 0 | [Key metrics](#key-metrics), then [writes paused](/antalya/cas/operations/health#writes-paused), step 2 |
| `CasRequestGaveUp` | page | `CASRequestGaveUp` grew in 5 min | 1 min | [Key metrics](#key-metrics), then [failed insert](/antalya/cas/operations/health#failed-insert) |
| `CasBlobPublishGaveUp` | page | `CASBlobPublishGaveUp` grew in 5 min | 1 min | [Key metrics](#key-metrics), then [slow writes](/antalya/cas/operations/troubleshooting#slow-writes) |
| `CasStoreErrorRatioHigh` | ticket | Over 5 % of the server's S3 requests failed or were throttled in 5 min, with at least 100 requests and at least 10 failures in the last minute | 1 min | [Store throttling](/antalya/cas/operations/health#store-throttling) |
| `CasStoreErrorShare` | page | Over 25 % failed or throttled in 2 min, with more than 20 requests. Operator file only | 1 min | [Store throttling](/antalya/cas/operations/health#store-throttling) |
| `CasInsertsRejected` | warning | `RejectedInserts` grew in 10 min: a MergeTree table refused an `INSERT` with `TOO_MANY_PARTS` (code 252) | 0 | [Too many parts](/antalya/cas/operations/troubleshooting#inserts-too-many-parts) |

Notes:

- `CasRequestGaveUp` and `CasBlobPublishGaveUp` count different failures. Keep both.
- The S3 counters behind `CasStoreErrorRatioHigh` and `CasStoreErrorShare` are server-wide, not only CAS. The 5 % and the two guards are starting values: tune them. The rule does not see a short brownout that burst traffic dilutes in the 5 min window.
- `CasInsertsRejected` counts a server-wide counter. It is not a CAS problem by itself, but many very small inserts on a CAS disk can make one part and one manifest per partition touched.

### `GC` {#gc-alerts}

| Alert | Severity | Fires when | `for` | First action |
|---|---|---|---|---|
| `CasNoGcLeader` | page | No server reports leadership | 3 min | [`GC` not running](/antalya/cas/operations/health#gc-not-running) |
| `CasGcSchedulerMissing` | ticket | No server reports a `GC` scheduler (`CASGCIsStopped` has no series) | 5 min | [`GC` not running](/antalya/cas/operations/health#gc-not-running) |
| `CasGcNoFirstSuccess` | warning | A leader exists but no server reports a good round | 10 min | [Check 4](/antalya/cas/operations/health#check-gc-rounds) |
| `CasGcStopped` | ticket | `GC` is stopped on a server | 2 min | [`GC` not running](/antalya/cas/operations/health#gc-not-running) |
| `CasGcStoppedEverywhere` | page | `GC` is stopped on every reporting server | 1 min | [`GC` not running](/antalya/cas/operations/health#gc-not-running) |
| `CasGcSuccessStale` | warning | The smallest age of the last good round is above 120 s | 0 | [`GC` not running](/antalya/cas/operations/health#gc-not-running) |
| `CasGcRoundsFailed` | warning | `CASGCRoundsFailed` grew in 10 min | 0 | [Check 4](/antalya/cas/operations/health#check-gc-rounds) |
| `CasGcRoundSlow` | warning | The last good round of a leader took over 60 s | 0 | [What one round did](/antalya/cas/operations/debugging#gc-round-detail) |
| `CasGcRoundRunningTooLong` | page | A round has run over 900 s | 2 min | [What one round did](/antalya/cas/operations/debugging#gc-round-detail) |

Notes:

- **Evaluate `CasNoGcLeader` and `CasGcSuccessStale` over the whole pool, not per server.** Only the leader's age stays small. A server that led once reports an age that grows without bound after it loses leadership.
- **`for` of `CasNoGcLeader`** is 3 × `cas_gc_interval_sec`. After a leader stops, another server takes over in 1 to 2 minutes, so a shorter gap is harmless.
- **`CasGcSuccessStale`** uses 120 s (two default intervals). Derive yours: `cas_gc_interval_sec` plus your longest healthy round (`CASGCLastSuccessfulRoundDurationSeconds`).
- **A lost scrape is not seen by these rules.** `CasNoGcLeader`, `CasGcStopped` and `CasGcSuccessStale` have no `absent` branch: if every scrape fails, they stay silent. If only the leader's scrape fails, `CasNoGcLeader` fires after 3 min and `CasGcSuccessStale` can fire from a former leader's age. Alert on `up` (`CasServerDown`) and check it first.
- **After a restart of every server** the age series is absent until the first good round: `CasGcNoFirstSuccess` covers it after 10 min.
- **`GC` disabled** (`cas_gc_enabled = false`) on every server: no server reports the metrics and the rules without an `absent` branch stay silent. For a pool that must run `GC`, keep `CasGcSchedulerMissing` and `CasGcNoFirstSuccess`, scoped to the pool. Remove both for a pool without `GC`.
- **`CasGcStoppedEverywhere`** takes the minimum over the series it sees: a lost scrape of the only server that still runs `GC` can fire it, and a single-server pool fires both stop rules. In the built-in file the minimum spans every pool of the Prometheus: scope it with a label.
- **A stopped server can hide a leaderless pool.** `SYSTEM CAS GC RUN` on a stopped server can take the lease, and `CASGCIsLeader` stays `1` while `CASGCIsStopped` is `1`. `CasGcStopped` still fires.
- **Failed blob deletes:** alert on `phase_metrics['delete_chunk_jobs_failed'] > 0` in `DeleteScheduledBlobs` `PhaseFinish` rows of `system.cas_gc_log`, or on `blob_delete_failures > 0` in `RoundFinish` rows for failed `HEAD`, deletes and enqueue refusals together.

### `FSCK` {#fsck-alerts}

`FSCK` runs only when someone starts it: the rules are silent and the `CASFsck*` metrics are absent until the first scan. Schedule a scan to feed them, for example a cron job that runs `clickhouse-client --query "SYSTEM CAS FSCK <disk>"` on one server. A scan lists the whole pool: run it rarely. The rules read the newest scan of any server; select one disk in a multi-disk pool.

| Alert | Severity | Fires when | First action |
|---|---|---|---|
| `CasFsckProblem` | page | The newest scan found missing blobs, missing or mismatched manifests, broken ref chains or corrupted `GC` runs | [`FSCK` output](/antalya/cas/operations/debugging#output-fsck) |
| `CasFsckIncomplete` | ticket | The newest scan failed or was partial | [`FSCK` output](/antalya/cas/operations/debugging#output-fsck) |
| `CasFsckRunFailed` | ticket | `CASFsckRunsFailed` grew in 10 min | [`SYSTEM CAS FSCK`](/antalya/cas/operations/debugging#sql-fsck) |

### Pool statistics {#pool-statistics-alerts}

These rules have severity `ticket`. The thresholds of the garbage and backlog rules are starting values: tune them. None fires on the age of the statistics alone, because a quiet pool publishes no new ones. First look, on each server:

```sql
SELECT disk_name, is_leader, statistics_generation, statistics_time, blobs_referenced, manifests_owned,
       namespaces_removing, namespaces_stuck_removing, blobs_condemned_oldest_age_rounds
FROM system.cas_gc;
```

| Alert | Fires when | `for` | First action |
|---|---|---|---|
| `CasPoolStatisticsMissing` | A server leads `GC` and no server shows pool statistics | 30 min | [Pool statistics](#pool-statistics) |
| `CasPoolBlobSumsUnknown` | The newest statistics are shown and a blob figure has no value | 1 h | [Unknown sums](#pool-statistics-unknown-sums) |
| `CasPoolManifestSumsUnknown` | The same for a manifest figure | 1 h | [Unknown sums](#pool-statistics-unknown-sums) |
| `CasNamespaceBacklogGrowing` | Over 50 dropped tables wait, and more than 10 min earlier | 15 min | [The backlog grows](/antalya/cas/operations/troubleshooting#dropped-tables-growing) |
| `CasNamespaceRemovalStuck` | A namespace has stayed `Removing` for at least 10 rounds without cleanup evidence | 15 min | [Stuck removal](/antalya/cas/operations/troubleshooting#stuck-removal) |
| `CasGarbageShareHigh` | Garbage is over half of garbage plus live data, and over 1 GiB | 6 h | [Check 3](/antalya/cas/operations/health#check-garbage) |
| `CasOldestGarbageAgeHigh` | The oldest condemned blob without a deletion intent has waited over 120 rounds | 15 min | [Check 3](/antalya/cas/operations/health#check-garbage) |

- `CasPoolStatisticsMissing`: a failed statistics step makes the leader log `CAS GC pool statistics: ... failed` and show none, while the round succeeds and the `GC` rules stay silent. A follower that keeps an older generation keeps the rule silent: compare `statistics_generation` across servers.
- `CasNamespaceBacklogGrowing` stays silent for a bulk drop that `GC` works off, and for a count that stays high without growing. A stuck row fires `CasNamespaceRemovalStuck`.
- The unknown-sums rules wait an hour: a sum stays unknown until one `SYSTEM CAS GC REBUILD FORCE` has run.
- `CasGarbageShareHigh` takes the blob header as `256`: change it if the pool uses another `blob_header_len`.
- `CasOldestGarbageAgeHigh` counts rounds, so a longer `cas_gc_interval_sec` stretches the time. An intent that `GC` cannot confirm (`CASGCIntentCreatesUnconfirmed`) or a suppressed fold (`CASGCFoldsSuppressed`) leaves older candidates waiting.

## Pool statistics {#pool-statistics}

Pool-wide figures, as asynchronous metrics `<metric>_<disk>` and as columns of [`system.cas_gc`](/operations/system-tables/cas_gc). `<disk>` is the CAS disk; a cache disk over it gets no metrics. The `GC` leader counts them while it folds (applies new ref log records to the reference counts) and writes them next to the fold seal. Another server shows them at its next `GC` tick after it reads both.

A figure that is not known has no metric and is `NULL` in `system.cas_gc`. It is never `0`. A server shows nothing when:

- No fold has run on the pool yet, or this server has not read the adopted fold. After a restart the first scheduler tick reads it.
- The adopted fold has no readable statistics. After an upgrade: see [upgrade](/antalya/cas/operations/upgrade).
- The disk holds no pool (after `SYSTEM CAS FORGET`, a shutdown, an identity loss or a replacement). The statistics, `CASGCLastSuccessfulRoundDurationSeconds`, `CASNamespacesWedged` and `CASFsck*` then disappear. `CASNamespacesWedged` returns at mount, the statistics when the server adopts a fold, the round duration after this server leads a good round, and `CASFsck*` after the next `SYSTEM CAS FSCK`.
- The statistics object could not be written or does not match the adopted fold. A server whose read failed keeps its older values: `CASPoolStatisticsGeneration` and `CASPoolStatisticsAgeSeconds` show how old.

### How fresh the statistics are {#pool-statistics-freshness}

- Rounds refresh the statistics. While `GC` is stopped on every server, or its rounds fail before they commit, they freeze, and `CASPoolBlobsCondemned` can read `0` with garbage in the bucket. `SYSTEM CAS FSCK` measures the bucket: [reading the unreferenced counters](/antalya/cas/reference/statements#fsck-unreferenced).
- Servers can differ for a while. Equal `CASPoolStatisticsGeneration` means the same fold: compare it before you compare numbers.
- A round that defers its fold writes nothing: the values stay.
- A blob whose last reference ends in a round gets its deletion intent in that round and loses its body in the next round at the earliest.

### Counts of the pool {#pool-statistics-counts}

All figures describe the last adopted fold and are absent when the server shows no statistics. The eight figures of the byte sums are running sums stored in the fold seal: they survive a restart and a change of leader, and a new pool starts them at `0`.

| Metrics | Count |
|---|---|
| `CASPoolNamespacesLive`, `...Creating`, `...Removing` | Namespaces in the catalog by state |
| `CASPoolNamespacesStuckRemoving` | Namespaces `Removing` for at least 10 `GC` rounds without cleanup evidence. 10 is built in, not a setting |
| `CASPoolNamespacesRemovingOldestAgeRounds` | Rounds since the oldest `Removing` namespace was dropped. Absent when none is `Removing` or its drop round is unknown. See [dropped tables waiting](/antalya/cas/operations/troubleshooting#dropped-tables-waiting) |
| `CASPoolNamespacesHeld` | Namespaces whose ref log the fold did not read to its end |
| `CASPoolServerRootsLive`, `CASPoolServerRootsFenced` | Mount leases `GC` counts as live and as fenced. A dead member counts as live until `GC` has observed it long enough |
| `CASPoolRefLogObjects` | Ref log objects listed and not yet deleted |
| `CASPoolBlobsCondemned`, `CASPoolBlobsCondemnedStoredBytes` | Blobs in the deletion pipeline (candidates, pending, standing rows) and their stored bytes, header included. Standing rows add no bytes: their body is gone |
| `CASPoolBlobsCondemnedOldestAgeRounds` | Rounds since the oldest candidate (no confirmed deletion intent) was condemned. Growing means the queue is stuck. Absent with no candidate |
| Blob sums: `CASPoolBlobsReferenced`, `CASPoolBlobReferences`, `CASPoolBlobsReferencedPayloadBytes`, `CASPoolBlobReferencesPayloadBytes` | Blobs with a surviving reference (once each), references (a blob listed twice counts twice), and payload bytes of both. Header excluded |
| Manifest sums: `CASPoolManifestsOwned`, `CASPoolManifestsOwnedStoredBytes`, `CASPoolInlineFiles`, `CASPoolInlinePayloadBytes` | Manifests of committed or unfinished parts and their stored size, and the files stored inline in them |
| `CASPoolStatisticsGeneration`, `CASPoolStatisticsAgeSeconds` | `GC` generation of the fold, and seconds since the leader wrote the statistics |

- Deduplication by count is `CASPoolBlobReferences / CASPoolBlobsReferenced`. By bytes it is `CASPoolBlobReferencesPayloadBytes / CASPoolBlobsReferencedPayloadBytes`.
- Stored bytes of the referenced blobs: `CASPoolBlobsReferencedPayloadBytes + CASPoolBlobsReferenced * blob_header_len`. `blob_header_len` is a pool constant, 256 bytes unless the pool was created with another value. The sum counts a referenced blob whose body is missing: `SYSTEM CAS FSCK` measures the bucket.
- Disks that mount one pool show the same figures. Do not add them across disks.
- The manifest sums can read low by one part's share when the manifest of an unfinished part was lost after it was written, reappeared, and its removal was then folded. The blob sums stay right. A rebuild corrects it.

### Unknown sums {#pool-statistics-unknown-sums}

`NULL` and no metric mean unknown, never `0`. The eight sums form two groups; one can be unknown while the other is known. First look, on the leader:

```sql
SELECT event_time, phase_metrics['is_blob_sums_known'] AS blob_sums_known, phase_metrics['is_manifest_sums_known'] AS manifest_sums_known
FROM system.cas_gc_log
WHERE disk_name = 'cas' AND event_type = 'PhaseFinish' AND phase = 'WritePoolStatistics'
ORDER BY event_time_microseconds DESC
LIMIT 5;
```

- Blob sums: `blobs_referenced`, `blob_references`, `blobs_referenced_payload_bytes`, `blob_references_payload_bytes`.
- Manifest sums: `manifests_owned`, `manifests_owned_stored_bytes`, `inline_files`, `inline_payload_bytes`.

`is_blob_sums_known` and `is_manifest_sums_known` ([phase metrics](/operations/system-tables/cas_gc_log#phase-metrics)) are `1` when the group is known.

When a group turns unknown, the `GC` leader logs one WARNING with the cause, for example:

```text
CAS GC: the blob sums of the pool are unknown from generation 41 on, cause `size_doubt`; `SYSTEM CAS GC REBUILD FORCE` restores them
```

When the group is known again, it logs `CAS GC: the blob sums of the pool are known again from generation 42 on`.

| Cause | Group | What happened |
|---|---|---|
| `parent_seal_without_sums` | Either | The seal the fold continued from has no value (an older server wrote it). Expect it from the first fold after an upgrade |
| `size_doubt` | Blob | No size, or two sizes, for a blob whose references changed, or an overflow. The two byte sums are `NULL`, the counts stay known |
| `matched_retirement` | Manifest | The orphan manifest sweep deleted a manifest the fold still counted. `retirements_matched` in the `ReduceBlobReferences` row is above `0` |
| `seal_over_cap` | Both | The seal exceeded the 256 MiB limit of a fold seal, so it was written without figures |
| `step_failed` | Either | A statistics step threw. The earlier WARNING `CAS GC pool statistics: ... failed, the statistics of this fold are unknown` has the exception |
| `arithmetic` | Either | A figure overflowed, fell below `0` or broke an invariant (referenced blobs above references, or distinct payload bytes above reference payload bytes). Both figures of the pair are `NULL` |

**Before a planned rebuild, let regular rounds run until, on the leader, `blobs_condemned_oldest_age_rounds` is `NULL` and `blobs_condemned` is a number.** If both are `NULL`, the server has no statistics: wait. A rebuild drops the rows of condemned candidates, and their bodies stay in the bucket as garbage ([what a rebuild does](#pool-statistics-rebuild)).

**What to do:** run `SYSTEM CAS GC REBUILD FORCE <disk>` on the leader. It recounts all eight sums in the next round. After the `RoundFinish` row with `trigger = 'Rebuild'` in `system.cas_gc_log`, check that they are not `NULL`: with `seal_over_cap` the new seal drops them again, and a failed statistics step leaves them unknown. A sum stays unknown across later folds until a rebuild.

#### What a rebuild does {#pool-statistics-rebuild}

The rebuild runs as the next `GC` round with `trigger = 'Rebuild'`: [`SYSTEM CAS GC REBUILD`](/antalya/cas/reference/statements#sql-gc-rebuild).

- It recounts the eight sums from the committed and unfinished parts and writes them into its seal. The next regular round continues from them. No regular round runs until it ends.
- It condemns and deletes nothing. It drops every condemned row, and the orphan manifest sweep and the intent sweep start again.
- A `candidate` (a condemned blob without a deletion intent) loses its row. Its body stays until a later part references the blob and its references drop to zero again. Candidates exist when `cas_gc_round_intent_create_budget` caps the creates or an intent create did not confirm.
- The rebuild compares each known sum with the adopted seal and logs one WARNING per figure that differs: the running sum had drifted, and the rebuild corrected it. This holds on an equal cut: the same ref logs live, each ending at the same last folded reference. Report a drift larger than one part's share, with both values and the log lines.

### Round duration, wedged namespaces and `FSCK` {#pool-statistics-wedged}

- `CASGCLastSuccessfulRoundDurationSeconds`: duration of the last round this server led that ended `Ok` or `TooFewChanges`. A pool has no duration: read it on the server with `CASGCIsLeader` = `1`. Absent until this server has led such a round.
- `CASNamespacesWedged`: namespaces whose ref appends are stopped until an uncertain write resolves (`namespaces_wedged` in `system.cas_disks`). Absent when the disk does not hold its pool.

#### The last `FSCK` {#pool-statistics-fsck}

`SYSTEM CAS FSCK` only reads. You can run it while `GC` rounds fail or the store refuses deletes, and it then shows how many blob bytes are in the bucket now.

The server that runs `SYSTEM CAS FSCK` keeps some numbers of the last scan in memory and shows them as metrics. They are absent until it runs one, lost at a restart, and never shown by other servers. A scan that fails with an exception keeps the previous numbers and raises `CASFsckRunsFailed`. A scan stopped by `KILL QUERY` or `max_execution_time` keeps them and raises nothing. Each metric is `CASFsck` plus a field of the result in PascalCase, with `gc` written `GC`: `CASFsckAgeSeconds`, `CASFsckStatus` (`Ok` = 1, `Failed` = 5), `CASFsckIsPartial`, the hard findings `CASFsckBlobsMissing`, `CASFsckManifestsMissingOrMismatched`, `CASFsckNamespacesChainBroken` and `CASFsckGCRunsCorrupted`, and `CASFsckBlobsUnaccounted`, `CASFsckBlobsUnreferenced`, `CASFsckBlobsListedStoredBytes`. The fields are in [`SYSTEM CAS FSCK` output](/antalya/cas/reference/statements#output-fsck).

### Size, garbage and deduplication {#size-garbage-dedup}

Each question has a panel on the overview and `GC` dashboards, a figure in `system.cas_gc` and a metric. The figures are as of the last adopted fold: compare `statistics_time` with `now`. Select one disk per pool.

| Question | Panel | Figure | What to know |
|---|---|---|---|
| How many bytes does the pool hold? | `Live data` | `blobs_referenced_payload_bytes + blobs_referenced * blob_header_len` | Approximate: the panels assume a header of 256 (variable `header_len`). It counts a referenced blob whose body is missing and leaves out garbage, manifests, ref logs and `GC` state |
| How much is garbage? | `Garbage %`, `Garbage`, `Garbage age` | `blobs_condemned_stored_bytes / (blobs_condemned_stored_bytes + live bytes)` | A lower bound: blobs that no part references but `GC` has not condemned yet are not counted. The share rises when a large table is dropped and falls as `GC` deletes |
| How much does deduplication save? | `Refs/byte`, `Deduplication: referenced and stored payload bytes` | `blob_references_payload_bytes / blobs_referenced_payload_bytes` | Exact for the fold. It includes sharing between replicas of one table: three replicas that reference the same blobs give `3` with no content deduplication |
| How much is inline? How big are manifests? | `Inline stock`, `Manifests: count and mean size` | `inline_payload_bytes`, `inline_files`, `manifests_owned_stored_bytes / manifests_owned` | Stocks of what is held now. Manifests of committed and unfinished parts |
| How fast is garbage reclaimed? | `Reclaimed bytes per second` | event `CASBlobsDeletedBytes` | Payload bytes, header not counted. `Garbage arrival (estimate)` is an estimate |

One query for all of them. Replace `256` if the pool was created with another `blob_header_len`.

```sql
SELECT
    disk_name,
    statistics_time,
    blobs_referenced_payload_bytes + blobs_referenced * 256 AS live_stored_bytes,
    blobs_condemned_stored_bytes AS garbage_stored_bytes,
    garbage_stored_bytes / nullIf(garbage_stored_bytes + live_stored_bytes, 0) AS garbage_share,
    blob_references_payload_bytes / nullIf(blobs_referenced_payload_bytes, 0) AS deduplication_by_bytes,
    blob_references_payload_bytes - blobs_referenced_payload_bytes AS deduplication_saved_bytes,
    blob_references / nullIf(blobs_referenced, 0) AS deduplication_by_count,
    inline_files,
    inline_payload_bytes,
    manifests_owned_stored_bytes / nullIf(manifests_owned, 0) AS mean_manifest_bytes
FROM system.cas_gc
WHERE statistics_generation IS NOT NULL;
```

## Reading `GC` health from `cas_gc_log` {#gc-health}

Round statuses over the last day, per disk:

```sql
SELECT disk_name, status, count() AS rounds, avg(duration_microseconds) AS avg_microseconds
FROM system.cas_gc_log
WHERE event_type = 'RoundFinish' AND event_time > now() - INTERVAL 1 DAY
GROUP BY disk_name, status
ORDER BY disk_name, rounds DESC;
```

| Status | Meaning |
|---|---|
| `Ok` | A round with work, done |
| `TooFewChanges` | Too few changed namespaces to fold and no deletion due: a cheap round |
| `NotLeader` | Normal on followers |
| `Cancelled` | Normal while `GC` stops |
| `Failed` | Investigate repeated rows on the leader: the `error` column says why. A transient code that repeats still needs attention: the underlying condition has not gone away. See [statuses](/operations/system-tables/cas_gc_log#statuses) |

- Page on no successful round across the pool for longer than your limit. Use repeated `Failed` rows for diagnosis, and do not alert on one `error_code`.
- `anomalies` in the `RoundFinish` row counts fold clamps that were surfaced and survived. A value that persists across rounds is worth a look.
- Every finished round except `NotLeader` and `TooFewChanges` writes one `Information` line to the server log: `GC round finished: gc_round_number=42 status=Ok trigger=Scheduled duration_microseconds=815000 blobs_deleted=12 blobs_newly_condemned=30 error_code=0 keys_listed=1043`. `keys_listed` is `ref_keys_listed` of the `PlanFold` row, and `0` when that phase did not report it.
- A round that deletes nothing although rows are `pending` or `standing` is carrying them (the next fold decides), or has `is_deletion_suppressed = 1`. If its parent check failed, the `ReduceBlobReferences` row has `is_parent_unconfirmed = 1`, the log has a WARNING with that name, and `CASGCFoldsSuppressed` counts the pass.
- `blobs_pending_delete` of the `RoundFinish` row is the backlog of blobs waiting for deletion. A value that grows means `GC` does not keep up. An equal value over many rounds can hide turnover: compare `blob_deletes_answered`, `blob_delete_failures`, `is_deletion_suppressed` and `namespaces_held` of the same rounds.

Which phase dominates round duration or the `LIST` budget:

```sql
SELECT phase, count() AS rows,
       quantile(0.99)(duration_microseconds) AS p99_microseconds,
       sum(ProfileEvents['S3ListObjects']) AS lists
FROM system.cas_gc_log
WHERE event_type = 'PhaseFinish' AND disk_name = 'cas'
GROUP BY phase
ORDER BY p99_microseconds DESC;
```

A slow round with a low used share of `GC` reads, or a high wasted rate, points at `cas_gc_io_concurrency` (`1` reads one request at a time) or at walks that stop early. The panels `GC read-ahead: used, inline, wasted per second` and `GC read-ahead: used share` show it.

All pages: [overview](/antalya/cas).
