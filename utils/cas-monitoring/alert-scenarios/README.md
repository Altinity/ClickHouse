# CAS alert scenarios

This manual Docker Compose test checks the [Prometheus rules](../alerts/cas-alerts-prometheus.yml) on a local CAS pool. Each rule has one scenario, except the rules named in `PROMTOOL_ONLY` in [the runner](harness/run_scenarios.py), which only have promtool tests: `CasWritesPausedRepeatedly`, `CasInsertsRejected`, `CasIntegrityEvent` and the seven pool-statistics rules. The runner injects a fault, observes the target firing, repairs the fault and checks that the target clears. It runs outside CI. The stand has no operator exporter, so the [operator rules](../alerts/cas-alerts-operator.yml) have separate [promtool tests](../alerts/tests).

## Run

From this directory, with `CASALERT_BIN` set to the absolute path of an executable ClickHouse binary with CAS support, run

```bash
./run.sh
```

The runner mounts that binary into the stock `clickhouse/clickhouse-server:25.8` image for the servers and Keeper. Alternatively, leave `CASALERT_BIN` unset and set `CASALERT_IMAGE` to a compatible server image including its tag. The image must support CAS and contain Keeper and `wget`.

- Use Linux, Python 3.9 or newer (standard library), Docker and the Compose plugin with `--wait`, JSON config output and `down` with service names. Tested with Docker Compose 5.0.2. Allow about 6 GiB of free memory per pool. The default memory limit per server is `4g` (`CASALERT_MEM`).
- Compose pulls the images named in [docker-compose.yml](docker-compose.yml) on first use. All object storage is local. No cloud account is used.
- Reserve project `casalert` for this test. Each run deletes the project's test containers, networks and volumes before starting and on exit. Use `./run.sh down` after an interrupted run.
- One pool uses loopback ports `24201`–`24205` for three HTTP endpoints, Prometheus and proxy control. Each additional pool adds five consecutive ports. Keep the ports free. A second concurrent run is refused while another holds `results/.lock`.
- Pass rule names or file stems to select tests, for example `./run.sh CasServerDown 10_gc_stopped`. Set `CASALERT_JOBS` to run independent pools in parallel (default 1, maximum 10).
- Scenarios marked `LONG` are skipped unless `CASALERT_LONG=1` is set. Selecting one by name without the variable is an error. `CasGcRoundRunningTooLong` is the only one: it needs a GC round over 15 minutes and takes about half an hour.

Each completed scenario appends one line to `results/<id>.jsonl`. The table shows seconds from the start of injection and seconds from the start of recovery, plus every other alert seen firing. The runner returns a nonzero exit code on failure. The file `results/<id>.done` records the exit code and total seconds. The default ID is a timestamp. Use a new `CASALERT_RUN_ID` for a named run.

## What the runner checks

Three servers share Keeper and a CAS disk backed by RustFS through an HTTP proxy. Prometheus scrapes every 5 seconds and evaluates the rule groups every 15 seconds (their own `interval`). The shipped file is mounted read-only and all `for` durations apply. Timings of earlier runs were measured before the groups set `interval: 15s`, when evaluation ran every 5 seconds. The test disk uses a 20-second `cas_request_window_ms` to bound retries. The GC interval and mount lease keep their defaults.

Each scenario gets new data volumes and a new Prometheus database. This keeps errors in a 10-minute window from affecting the next test. The runner waits for three scrape targets, three live disks and no firing alerts. A small insert gives GC data to process. The runner waits for one leader and two minutes of scrape history for the `offset` expressions. Only `CasGcNoFirstSuccess` starts before the first round, while the disks are healthy and an election is due.

The health wait is limited to 240 seconds by default (`CASALERT_HEALTHY_BOUND`). A timeout records `FAIL precondition` and the active alerts. The runner checks `/api/v1/alerts` every second during both phases, including blocking commands. Any undeclared firing alert fails the scenario. Recovery requires the target to be absent on all instances, including pending alerts. Declared companions can remain active when the test ends. A process timeout protects the rest of the run if a worker hangs.

## Timing and scenarios

The default runs with ten pools took 16 min 54 s and 17 min 20 s. Allow about 2 hours 55 minutes for the default serial run, estimated by adding the individual times. With cached images, setup and reset usually take about 2½ minutes per case, including two minutes of scrape history. The first-round case needs no history.

Times below are observed seconds. The limits are the maximum seconds to fire and to clear, respectively. Timing depends on the next scrape, GC round and retry. A dash means no measurement or no allowed companion. Stop and start GC with `SYSTEM CAS GC STOP cas` and `SYSTEM CAS GC START cas`.

| Rule | Fault and recovery | Fire (s) | Clear (s) | Limits (s) | Allowed companions |
|---|---|---:|---:|---:|---|
| [`CasWritesPaused`](scenarios/01_writes_paused.py) | Return 503 on mount renewal for one server, then allow writes. | 52–62 | 10 | 150 / 150 | `CasMountLeaseTrouble`, `CasMountsFencedByGC`, `CasPoolMemberMissing`, `CasRequestGaveUp`, `CasServerRootCasErrors`, `CasWritesPausedRepeatedly` |
| [`CasServerRootListErrors`](scenarios/02_server_root_list_errors.py) | Return 503 on server-root LIST, then allow it. | 50–56 | 60 | 120 / 120 | `CasGcRoundsFailed` |
| [`CasServerRootCasErrors`](scenarios/03_server_root_cas_errors.py) | Return 503 on a mount write until two attempts fail, then allow writes. | 7–16 | 120–125 | 90 / 180 | `CasMountLeaseTrouble`, `CasRequestGaveUp`, `CasWritesPaused`, `CasWritesPausedRepeatedly` |
| [`CasOtherGetErrors`](scenarios/04_other_get_errors.py) | Return 503 on ref catalog GET during `SYSTEM CAS FSCK`, then allow reads and scan again. | 5–9 | 57–61 | 100 / 120 | `CasFsckRunFailed`, `CasGcRoundsFailed`, `CasRequestGaveUp` |
| [`CasConnectFailures`](scenarios/05_connect_failures.py) | Stop the proxy and start it again. | 19–20 | 60 | 90 / 130 | `CasGcRoundsFailed`, `CasMountLeaseTrouble`, `CasOtherGetErrors`, `CasRequestGaveUp`, `CasServerRootCasErrors`, `CasServerRootListErrors`, `CasWritesPaused` |
| [`CasRequestGaveUp`](scenarios/06_request_gave_up.py) | Block ref-log writes and read-back with 503 during an insert, then allow requests and insert again. | 73–76 | 234–235 | 180 / 390 | `CasGcRoundsFailed`, `CasGcSuccessStale`, `CasRefAppendStuck` |
| [`CasNoGcLeader`](scenarios/07_no_gc_leader.py) | Stop GC on all servers, then start it everywhere. | 187–188 | 65 | 240 / 240 | `CasGcStopped`, `CasGcStoppedEverywhere`, `CasGcSuccessStale` |
| [`CasGcSchedulerMissing`](scenarios/08_gc_scheduler_missing.py) | Stop all three servers, then start them. | 315 | 5–10 | 420 / 180 | `CasPoolMemberMissing`, `CasServerDown`, `CasWritesPaused` |
| [`CasGcNoFirstSuccess`](scenarios/09_gc_no_first_success.py) | Return 503 on server-root LIST before the first round, then allow it. | 648–653 | 40–45 | 720 / 200 | `CasGcRoundsFailed`, `CasRequestGaveUp`, `CasServerRootListErrors` |
| [`CasGcStopped`](scenarios/10_gc_stopped.py) | Stop GC on a follower, then start GC. | 124–125 | 5 | 170 / 90 | — |
| [`CasGcSuccessStale`](scenarios/11_gc_success_stale.py) | Stop GC everywhere until the last success gets stale, then start it. | 110–111 | 65 | 180 / 240 | `CasGcStopped`, `CasGcStoppedEverywhere`, `CasNoGcLeader` |
| [`CasGcRoundsFailed`](scenarios/12_gc_rounds_failed.py) | Return 503 on server-root LIST until a round fails, then allow it. | 59–61 | 596 | 160 / 690 | `CasGcSuccessStale`, `CasRequestGaveUp`, `CasServerRootListErrors` |
| [`CasGcRoundSlow`](scenarios/13_gc_round_slow.py) | Add 3 seconds to store calls except mount traffic, then remove the delay. | 116–118 | 60 | 420 / 300 | `CasGcRoundsFailed`, `CasGcSuccessStale`, `CasOtherGetErrors`, `CasRequestGaveUp`, `CasServerRootListErrors`, `CasStoreErrorRatioHigh` |
| [`CasGcRoundRunningTooLong`](scenarios/14_gc_round_running_too_long.py) | Long, `CASALERT_LONG=1`. Stop GC, create 600 tables with 2 inserts each, add 3 seconds to store calls except mount traffic, start GC. The first round stays in progress over 15 minutes. Remove the delay. | 1155 | 55 | 3000 / 600 | `CasGcRoundSlow`, `CasGcRoundsFailed`, `CasGcStopped`, `CasGcStoppedEverywhere`, `CasGcSuccessStale`, `CasOtherGetErrors`, `CasRequestGaveUp`, `CasServerRootListErrors`, `CasStoreErrorRatioHigh` |
| [`CasServerDown`](scenarios/15_server_down.py) | Kill a follower and start it again. | 33–35 | 55–59 | 100 / 120 | `CasMountsFencedByGC`, `CasPoolMemberMissing` |
| [`CasPoolMemberMissing`](scenarios/16_pool_member_missing.py) | Kill a follower, insert after fencing, then restart it and insert after remount. | 230 | 60–64 | 360 / 240 | `CasMountsFencedByGC`, `CasServerDown` |
| [`CasMountsFencedByGC`](scenarios/17_mounts_fenced_by_gc.py) | Kill a follower and restart it once GC fences it. | 104–110 | 295 | 300 / 390 | `CasPoolMemberMissing`, `CasServerDown` |
| [`CasMountLeaseTrouble`](scenarios/18_mount_lease_trouble.py) | Pause a follower until fenced. Resume it with 503 on the new epoch, then allow remount. | 108–114 | 491–601 | 300 / 690 | `CasMountsFencedByGC`, `CasRequestGaveUp`, `CasServerDown`, `CasServerRootCasErrors`, `CasWritesPaused` |
| [`CasRefAppendStuck`](scenarios/19_ref_append_stuck.py) | Return 503 on ref-log writes and read-back during an insert, then allow requests and insert again. | 17–18 | 595 | 150 / 690 | `CasGcRoundsFailed`, `CasGcSuccessStale`, `CasRequestGaveUp` |
| [`CasFsckProblem`](scenarios/20_fsck_problem.py) | Remove a blob and run `SYSTEM CAS FSCK`. Restore it and scan again. | 4–9 | 5–10 | 90 / 100 | `CasFsckIncomplete` |
| [`CasFsckIncomplete`](scenarios/21_fsck_incomplete.py) | Remove a manifest and run `SYSTEM CAS FSCK`. Restore it and scan again. | 6–8 | 5 | 90 / 100 | `CasFsckProblem` |
| [`CasGcStoppedEverywhere`](scenarios/22_gc_stopped_everywhere.py) | Stop GC on all servers, then start it everywhere. | 66–70 | 5 | 110 / 90 | `CasGcSuccessStale` |
| [`CasFsckRunFailed`](scenarios/23_fsck_run_failed.py) | Return 503 on the blob listing so `SYSTEM CAS FSCK` throws. Allow the listing and scan again. | 15–19 | 595–596 | 90 / 690 | — |
| [`CasBlobPublishGaveUp`](scenarios/24_blob_publish_gave_up.py) | Return 503 on blob `PUT` during an insert until the upload gives up and the insert fails, then allow requests and insert again. | 73–77 | 235 | 180 / 390 | — |
| [`CasStoreErrorRatioHigh`](scenarios/25_store_error_ratio_high.py) | Return 503 on blob GET while a query loop reads the test table, so over 5% of store requests fail. Allow requests. | 78–80 | 44–48 | 180 / 150 | — |
| [`CasBlobMissing`](scenarios/26_blob_missing.py) | Remove a blob and read the part. Restore it. | 7 | 600 | 90 / 690 | — |

The long scenario ran alone on one pool: 22 min 42 s in total. Its fire time counts from the start of injection and includes about 2 minutes to create the tables. The round that triggered the alert ended `Ok` after 1076 s in `system.cas_gc_log`, once the delay was removed. The `CasGcStopped` companions are allowed because the scenario stops GC while it builds the backlog; they did not fire in that run.

A missing blob or manifest gives a completed `Failed` report. This fires both FSCK rules even when the scan covered the whole pool. A store exception can prevent the scan from publishing any report.

## What the scenarios do not cover

- Single cases of the Prometheus rules: an error cell that appears already at 5 or more for `CasServerRootListErrors` and `CasOtherGetErrors`, and the two-errors-in-2-minutes form of `CasServerRootCasErrors`. The scenarios do not tell whether a rule fired on a first burst or on growth.
- The [operator rules](../alerts/cas-alerts-operator.yml). The scenarios scrape the server's own Prometheus endpoint, not the operator's exporter. A separate manual run with the operator's metrics exporter (version 0.28.0, run outside Kubernetes) confirmed that every metric name the rules and the operator-format dashboards read exists, and fired and cleared `CasServerDown`, `CasGcStoppedEverywhere`, `CasGcStopped`, `CasGcSuccessStale`, `CasNoGcLeader`, `CasFsckRunFailed` and `CasGcRoundsFailed`. No run used a real Kubernetes cluster.

Every rule of both files has a promtool test. In `cas-alerts-operator.yml` the tests with two pools use the same `chi` in two namespaces and different statistics generations, so a rule that groups by `chi` alone or compares generations across pools fails them. `CasNoGcLeader` is unit-tested for a healthy start-up, a 2 minute hand-over, a lasting loss and absent data.

## Add a scenario

1. Add a numbered Python file in `scenarios/`. Use [the server test](scenarios/15_server_down.py) as a small example. Set `RULE` to the exact alert name, describe the fault in `FAULT`, set `FIRE_BOUND` and `RESOLVE_BOUND` in seconds, and declare the other alerts allowed to fire in `EXTRA`. Use `set()` for none. The runner rejects unknown companions and missing or duplicate scenarios.
2. Implement `inject` and `recover` with [the helpers](harness/lib.py). Leave the fault in place until recovery. The harness watches Prometheus during both calls and includes their time in the bounds. Use only operations available to an operator. Set `LONG = True` for a scenario that needs more than about ten minutes. Use `NOT_REPRODUCIBLE` with a specific reason and zero bounds only for a rule that no operator action can fire.
3. Run the new rule by name, check the companions and recovery, then run the suite twice and update the table. A proxy fault that matched no requests fails the test.
