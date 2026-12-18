---
description: 'System table containing per-round records of the content-addressed (CAS) MergeTree garbage collector.'
sidebar_label: 'cas_gc_log'
sidebar_position: 30
slug: /operations/system-tables/cas_gc_log
title: 'system.cas_gc_log'
doc_type: 'reference'
---

## Description {#description}

The `system.cas_gc_log` table contains per-round records of the
content-addressed (CAS) MergeTree garbage collector. For every garbage-collection round it stores a
`Start` row and a `Finish` row (like `system.part_log` stores events per data part), with the counts
of objects marked and deleted, the round duration, the outcome, and a per-round `ProfileEvents`
delta.

Between them it also stores one `Phase` row per GC phase the round reached, each carrying that
phase's own duration, its `ProfileEvents` delta, and its phase-specific counts. All rows of one round
share a `round_id`. See [Per-phase rows](#per-phase-rows).

Rounds are emitted both by the background GC scheduler (`trigger = 'Scheduled'`) and by the
synchronous [`SYSTEM CAS GC RUN`](/sql-reference/statements/system#system-cas-gc-run)
command (`trigger = 'Manual'`).

The table is created only if the `cas_gc_log` server setting is
specified (it is enabled by default in the shipped `config.xml`).

Rows of a round that runs before the log starts wait in the log's queue. When the log starts, they enter its
normal flush cycle and are written at the next flush: after `flush_interval_milliseconds`, at the size threshold, or
on `SYSTEM FLUSH LOGS`. The queue takes its settings from the `cas_gc_log` section as read when it is first created,
and keeps them until restart. The first GC scheduler of a CAS disk creates it, or the log itself if none did. It holds at most `max_size_rows` rows. Rows above that are dropped.
The number of dropped rows is written to the server log when the queue is next drained, so not at all if the log
never starts. A server whose system logs never start keeps the rows in memory until it exits and never writes
them. `clickhouse-disks` and `clickhouse-local` keep no rows emitted before their logs start.

## Columns {#columns}

- `hostname` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — Host name of the server executing the round.
- `event_date` ([Date](/sql-reference/data-types/date)) — Event date.
- `event_time` ([DateTime](/sql-reference/data-types/datetime)) — Event time.
- `event_time_microseconds` ([DateTime64(6)](/sql-reference/data-types/datetime64)) — Event time with microseconds precision.
- `event_type` ([Enum8](/sql-reference/data-types/enum)) — `Start` or `Finish` of a GC round, or one `Phase` of it.
- `disk_name` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — The content-addressed disk the round ran on.
- `server_root_id` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — Identifies the mount whose GC scheduler ran this round. Distinguishes concurrent mounters of the same shared pool; join on this column when correlating rounds against [`system.cas_mounts`](/operations/system-tables/cas_mounts).
- `gc_id` ([String](/sql-reference/data-types/string)) — The GC scheduler instance id (which mounter ran the round).
- `trigger` ([Enum8](/sql-reference/data-types/enum)) — `Scheduled` (background tick) or `Manual` (`SYSTEM` command).
- `round` ([UInt64](/sql-reference/data-types/int-uint)) — The GC round number (`0` on a `Start` row).
- `outcome` ([Enum8](/sql-reference/data-types/enum)) — `Unknown` (on a `Start` row), `Success` (led, folded, and completed), `NotALeader` (another replica holds the GC lease), `Deferred` (led but took the skip-unchanged fast path — no fold ran, because no changed shard reached the fold threshold and no deletion was due), `Aborted` (the round threw a transient error — backend unavailability, a lost lease, a concurrent leader; the next scheduled round retries it), `Stopped` (the round was cut short on request: the disk began shutting down, `SYSTEM CAS GC STOP` was issued, or the query of a manual round was killed or timed out), or `Error` (the round threw a non-transient error — investigate). A round stopped before its closing compare-and-swap adopted nothing, and the next round re-derives its work. A round stopped after it, for example a manual round killed during its post-commit cleanup, keeps its commit and has `round != 0`. Later rounds pick up most of the cleanup it skipped, but not a generation the hand-off reclaim did not finish: that is left to `cas-fsck`. See [post-commit failures](/antalya/cas/architecture/garbage-collection#post-commit-failures).
- `candidates_marked` ([UInt64](/sql-reference/data-types/int-uint)) — Objects retired (marked) this round.
- `objects_deleted` ([UInt64](/sql-reference/data-types/int-uint)) — Objects physically deleted this round.
- `objects_absent` ([UInt64](/sql-reference/data-types/int-uint)) — Retire candidates found already absent.
- `objects_replaced` ([UInt64](/sql-reference/data-types/int-uint)) — `412`-saves (a resurrection won the race against the delete).
- `objects_spared` ([UInt64](/sql-reference/data-types/int-uint)) — Candidates spared because their in-degree was greater than zero at recheck.
- `manifests_deleted` ([UInt64](/sql-reference/data-types/int-uint)) — Owner-removed manifest bodies deleted or found already absent this round (a batch delete of write-once keys cannot tell the two apart), counted separately from blob deletes.
- `entries_condemned` ([UInt64](/sql-reference/data-types/int-uint)) — Retired entries newly condemned this round (retired-cursor pipeline stage 1).
- `entries_intent_confirmed` ([UInt64](/sql-reference/data-types/int-uint)) — Rows committed `pending` this round: blobs whose deletion intent this round created or found and confirmed. A later round whose cut shows in-degree `0` deletes the body.
- `entries_bodies_deleted` ([UInt64](/sql-reference/data-types/int-uint)) — Exact-token blob body deletes answered this round.
- `entries_body_delete_failed` ([UInt64](/sql-reference/data-types/int-uint)) — Counts each pending row whose `HEAD` failed, every row left unanswered by a conditional blob-delete request that failed for good, and every row not sent because a failure ended the shard's deletes or the pool refused every worker. Some blobs of a failed request may already have been deleted. A failure leaves the round uncommitted.
- `fence_outs` ([UInt64](/sql-reference/data-types/int-uint)) — Expired mounts fenced out by this round's heartbeat floor.
- `anomalies` ([UInt64](/sql-reference/data-types/int-uint)) — Fold clamps surfaced (and survived) this round. A steady non-zero value warrants a look at the round log details.
- `duration_ms` ([UInt64](/sql-reference/data-types/int-uint)) — The round wall-clock duration (on a `Finish` row).
- `error` ([String](/sql-reference/data-types/string)) — The exception text when `outcome = 'Aborted'`, `'Stopped'` or `'Error'`. On a `Stopped` row it is the message of the exception that ended the round: for example `CAS GC round stopped by its scheduler` for `SYSTEM CAS GC STOP`, the query's own message for a killed or timed-out manual round, or an unresolved-write message when the stop landed after a write whose outcome is unknown. After a shutdown it names the request the shutdown refused, not the shutdown itself.
- `error_code` ([Int32](/sql-reference/data-types/int-uint)) — The exception code when `outcome = 'Aborted'`, `'Stopped'` or `'Error'`; `0` otherwise. Key monitoring on this column rather than on the `error` text. On a `Stopped` row it is the code the round ended with. That is usually `ABORTED` for `SYSTEM CAS GC STOP` and `QUERY_WAS_CANCELLED` or `TIMEOUT_EXCEEDED` for a killed or timed-out manual round, but any transient code can appear, such as `NETWORK_ERROR` when the stop landed after a write whose outcome is unknown. After a shutdown it is the refused request's code. On an `Aborted`, `Stopped` or `Error` row the counters still report everything the round completed before it threw, and `round != 0` on such a row means the round's closing compare-and-swap committed and the failure hit only post-commit cleanup.
- `ProfileEvents` ([Map(LowCardinality(String), UInt64)](/sql-reference/data-types/map)) — On a `Start`/`Finish` row, the per-round `ProfileEvents` delta (the `CAS*` counters and S3/disk events for this round). On a `Phase` row, **that phase's** delta, so `GROUP BY phase` over `ProfileEvents['S3ListObjects']` attributes the round's `LIST` budget to the phase that spent it.
- `round_id` ([String](/sql-reference/data-types/string)) — The correlator for every row of one round attempt: its `Start`, each of its `Phase` rows, and its `Finish`. Minted per attempt, so unlike `round` it exists even for a round that never committed and for a round that never led. Group by this column to reconstruct one round.
- `phase` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — The GC phase this row describes; empty on `Start`/`Finish`. See [Per-phase rows](#per-phase-rows) for the phase list.
- `phase_duration_microseconds` ([UInt64](/sql-reference/data-types/int-uint)) — The wall-clock duration of this phase, in microseconds (`Phase` rows only). Microseconds rather than milliseconds because several phases are routinely sub-millisecond and the point of the row is to see when they are not.
- `phase_metrics` ([Map(LowCardinality(String), UInt64)](/sql-reference/data-types/map)) — Phase-specific semantic counts (`Phase` rows only) that a phase computes for itself and no `ProfileEvents` counter can supply. Keys ending in `_us` are durations in microseconds. The verb counts ride the `ProfileEvents` column of the same row.

## Renamed columns {#renamed-columns}

Three columns were renamed to say what they count under the deletion-intent protocol. The old names stay as `ALIAS`
columns, so existing queries keep working. An alias column is not part of `SELECT *`, and a storage that does not
support alias columns does not have it.

| Old name (alias) | Name | What it counts |
|---|---|---|
| `entries_graduated` | `entries_intent_confirmed` | Rows committed `pending`: a deletion intent created or found, and confirmed |
| `entries_redeleted` | `entries_bodies_deleted` | Exact-token deletes of blob bodies of `pending` rows, answered |
| `entries_redelete_failed` | `entries_body_delete_failed` | Pending blob deletes whose `HEAD` or `DELETE` failed |

## Per-phase rows {#per-phase-rows}

Besides the `Start` and `Finish` row of each round, the collector emits one `Phase` row per GC phase.
Every row of one round attempt — `Start`, each `Phase`, and `Finish` — shares a `round_id`. A round
that defers, or that never acquires the GC lease, emits only the phases it actually reached; a round
that throws still emits the row of the phase it died in.

The phases, in execution order:

| `phase` | What it covers | Dominant I/O |
|---|---|---|
| `lease` | Acquire, renew, or observe the GC lease. The only phase a `NotALeader` round emits. | `gc/state` `GET` + compare-and-swap |
| `pre_fold_ref_drain` | Resolve catalog rows whose terminal fold evidence is already adopted, and cancel `Creating` rows whose creator's mount slot proves it cannot finish, before this invocation publishes or defers. `phase_metrics` carries `deleted`, the rows erased, filled for a drain that throws as well, and `cancelled_creating`, the `Creating` rows cancelled. | catalog `GET` + exact compare-and-swap; one mount-slot `GET` per creator and writer epoch of a `Creating` row |
| `heartbeat_floor` | Classify every mount slot and fence out the dead ones. | `LIST` of the mount prefix, one `GET` per mount, one `PUT` per fence |
| `defer_decision` | The skip-unchanged decision: deletion-due check plus the round's one enumeration of the ref prefix. | one full ref-prefix `LIST`, two fold-seal `GET`s |
| `parent_seal_read` | Capture the pre-fold seal's run refs for the hand-off reclaim. | one fold-seal `GET` |
| `fold_ref_group` | Regroup the round's enumeration into per-table listings — what this round will fold. | none |
| `fold_seal_read` | The adopted fold seal, read twice at the same generation and attempt. | two fold-seal `GET`s |
| `fold_ref_intake` | Read and fold every new ref log and the manifest bodies its edges name. `phase_metrics` carries five keys per source family, with the prefix `ckpt_` (namespace checkpoints), `reflog_` (ref logs) or `manifest_` (manifest bodies): `reads_issued` (reads started, ahead of time or at the moment the fold needs the result; a retry is not counted again), `takes` (results the fold consumed, absent ones included), `awaited` (takes whose result was not ready when the fold asked for it: every read made at that moment, and a read started ahead that had not finished; a sample at one instant), `wait_us` (time the GC thread spent in those takes, from that moment to the result, plus the time it spent dropping hinted reads of the family that the walk did not need) and `apply_us` (time from a take's result to the next take, or to the end of the checkpoint reads or of one namespace's walk: decoding, folding, and anything else the thread did meanwhile, except the waits counted in `wait_us`). `cursor_resolves` and `cursor_resolve_us` count and time the namespaces whose next ref log had to be found by reading from the stored fold cursor, because this process does not remember it, for example after a restart. `cursor_resolves` counts calls of the resolver, not reads: a cursor at or above the checkpoint's snapshot reads its own record, one below it in the snapshot's epoch needs no read, and one in an older epoch reads one ref log head per epoch it steps through. Those reads are not made ahead of time and are not in `reflog_reads_issued`; `cursor_resolve_us` is the time of the whole call. | one `GET` per new log, one `GET` per manifest edge |
| `intent_sweep_list` | List one page of `blob-intents/` from the stored cursor to find deletion intents that have no row. Absent from a round whose destruction is suppressed. `phase_metrics` carries `listed`, `nominated`, `unparsed`, `wrapped` (`1` when the listing reached its end) and `list_budget_keys`. | one `LIST` page |
| `fold_reduce` | The per-shard in-degree merge: condemn and create intents, spare, decide deletes, adopt orphan intents. `phase_metrics` carries, among others, these keys. Keys marked (width) depend on `cas_gc_io_concurrency`; the others do not.<br/>`deltas_in`: deltas the round folds<br/>`runs_written`: blob-target runs in the new fold seal, the carried runs of pure-carry shards included<br/>`shards_total`: shards of the state<br/>`shards_pure_carry`: shards carried over with no run I/O<br/>`shards_reduced`: shards the round merged<br/>`unmatched_removes`: removal deltas that matched no existing source edge<br/>`transactions_unapplied`: committed transactions that produced deltas, none of which reached a shard reducer; nonzero fails the round<br/>`condemned`<br/>`intents_confirmed`: rows committed `pending`<br/>`spared`<br/>`body_deletes_decided`: body deletes decided<br/>`adopted`<br/>`nominations_waiting`: nominated intents left for a later fold, see [orphan intents](/antalya/cas/architecture/garbage-collection#orphan-intents)<br/>`read_ahead_blobs` (width): blobs the fold holds in memory to read the `HEAD`s of `pending` and `standing` rows ahead; 0 when no parent row is `pending` or `standing`<br/>`suppress_destructive`: `1` when the round deleted no body or intent, because of an anomaly, a held namespace, an incomplete reference frontier, a stop request seen before the end of the ref intake, or `parent_unconfirmed`<br/>`frontier_complete`: `0` when the round could not prove its reference frontier complete, which suppresses deletes<br/>`parent_unconfirmed`: `1` when the `HEAD` of `gc/state` after the intake did not show the leased version, so the round deleted nothing<br/>`condemned_rows`: rows the round leaves on file (`candidate`, `pending` and `standing`)<br/>`pending_rows`: the `pending` and `standing` rows among them<br/>`candidate_head_takes`: answers the fold consumed for the `HEAD` of each blob that reached zero in this round and has no row yet; the `HEAD` runs in the same job as the blob's intent create<br/>`pending_head_reads_issued` (width): `HEAD`s sent before the body delete of a `pending` row, inline or ahead; equal to `pending_head_takes` at `cas_gc_io_concurrency` 1, and above it when a request was started ahead for a row the merge did not settle with it<br/>`pending_head_takes`: answers the fold consumed for those `HEAD`s<br/>`pending_head_hinted_at_settle` (width): rows whose `HEAD` was started only when the fold reached the row, because the look-ahead had not offered it; `0` at `cas_gc_io_concurrency` 1<br/>`reduce_wait_us` (width): microseconds the GC thread spent waiting for answers from the GC I/O pool, for the create jobs and for the `pending` and spared row `HEAD`s, including requests that ran inline at `cas_gc_io_concurrency` 1, and for dropping hinted `pending` and spared row `HEAD`s that were not needed. It explains a slow round and is not a throughput figure | prior-run streaming `GET`s, one `HEAD` per blob that needs a decision, one intent `PUT` per intent created, run `PUT`s; when the orphan-manifest sweep is planned, its manifest `LIST` page and the `GET`s that decide its nominations |
| `fold_seal_write` | Publish the new fold seal. | one `PUT` |
| `pending_deletes` | Delete blobs whose rows were `pending` in the adopted state, using the token for each key observed in `fold_reduce`. After all body deletes have answered, remove the eligible deletion intents. | conditional blob-delete chunks, separate write-once intent deletes, one outcome-log `PUT` per shard with rows |
| `round_commit` | The generation-retention prune and the round's single `gc/state` compare-and-swap. | prune `LIST`s and deletes, one compare-and-swap |
| `handoff_reclaim` | Wholesale-reclaim generations a moved run ref stranded below the retention cursor. | prefix `LIST`s and deletes |
| `manifest_deletes` | Deletes of owner-removed manifest bodies, after their decrements were adopted. The keys are write-once, so the deletes carry no token. | batch `DELETE` requests of up to `cas_gc_bulk_delete_chunk_keys` keys; one `DELETE` per key on a storage without a batch delete |
| `orphan_sweep` | Deletes the orphan part manifests that `fold_reduce` nominated and the round's commit adopted. | one `HEAD` per nomination, one exact-token `DELETE` per nomination still present at its token |
| `namespace_cleanup` | Run `cas/ns/` pages across the stream and state subtrees for the perpetual dead-life janitor, under a 20 s soft budget; `budget_exhausted` is 1 when the budget stopped the phase, `delete_requests` counts the phase's delete calls, which run on the GC I/O pool and are missing from this row's `ProfileEvents`. This phase is physical reclamation, not a lifecycle gate. | per page: one namespace-root page `LIST`, catalog cut, batch deletes of dead ref logs and snapshots, exact-token deletes of the rest |
| `ref_object_cleanup` | Delete ref logs covered by both the durable fold cursor and a durable snapshot, plus superseded snapshots. | per planned namespace, the `GET`s that validate its recovery base; per chunk, up to one ref catalog and one `gc/state` `GET` and one batch `DELETE` of up to `cas_gc_bulk_delete_chunk_keys` write-once keys (one `DELETE` per key on a storage without a batch delete) |

Which phase dominates a round:

```sql
SELECT phase,
       count() AS rounds,
       quantile(0.5)(phase_duration_microseconds) AS p50_microseconds,
       quantile(0.99)(phase_duration_microseconds) AS p99_microseconds,
       sum(phase_duration_microseconds) AS total_microseconds
FROM system.cas_gc_log
WHERE event_type = 'Phase' AND disk_name = 'ca'
GROUP BY phase
ORDER BY total_microseconds DESC;
```

Where the ref intake spends its time, per source family. A row from an older server, or from an intake that
threw, lacks them, so check for a key before reading its zero:

```sql
SELECT round_id, phase_duration_microseconds,
       phase_metrics['ckpt_wait_us'] AS ckpt_wait_us,
       phase_metrics['reflog_wait_us'] AS reflog_wait_us, phase_metrics['reflog_apply_us'] AS reflog_apply_us,
       phase_metrics['manifest_takes'] AS manifest_takes, phase_metrics['manifest_awaited'] AS manifest_awaited,
       phase_metrics['manifest_wait_us'] AS manifest_wait_us, phase_metrics['manifest_apply_us'] AS manifest_apply_us,
       phase_metrics['cursor_resolve_us'] AS cursor_resolve_us
FROM system.cas_gc_log
WHERE event_type = 'Phase' AND phase = 'fold_ref_intake' AND disk_name = 'ca'
  AND mapContains(phase_metrics, 'manifest_takes')
ORDER BY event_time_microseconds DESC
LIMIT 20;
```

Which phase spends the `LIST` budget:

```sql
SELECT phase, sum(ProfileEvents['S3ListObjects']) AS lists
FROM system.cas_gc_log
WHERE event_type = 'Phase' AND disk_name = 'ca'
GROUP BY phase
ORDER BY lists DESC;
```

One round, in order — including a round that failed, which is why the correlator is `round_id` and
not `round`:

```sql
SELECT phase, phase_duration_microseconds, phase_metrics, ProfileEvents['S3ListObjects'] AS lists
FROM system.cas_gc_log
WHERE round_id = '...' AND event_type = 'Phase'
ORDER BY event_time_microseconds;
```

The `pending_deletes` phase reports body work separately from intent cleanup.

| `phase_metrics` key | Unit |
|---|---|
| `bodies_deleted` | Blob keys whose conditional delete answered `Removed`, `Gone` or `Mismatch`. `deleted` counts the `Deleted` outcomes. |
| `delete_chunks` | Conditional blob-delete requests GC sent in this phase, including those that failed and those whose unanswered keys went back to the queue. A retry of a one-key request belongs to the same request. |
| `delete_blob_attempts_no_response` | Conditional blob delete attempts that returned the AWS SDK error `NETWORK_CONNECTION`: a refused connection or an attempt that timed out in the client, including the last failed attempt. An S3 `RequestTimeout` response contributes zero. |
| `delete_blob_keys_resent` | Keys sent again: every key a failed request put back to the queue, counted when it is sent again, plus the keys of each retry of a one-key request. |
| `delete_blob_keys_per_chunk` | Keys of a regular conditional blob-delete request at the end of the phase. It starts at `cas_gc_blob_delete_initial_chunk_keys`, moves to a tried size that wins a trial round, and drops to the ceiling after a bad answer; see [blob-delete request size](/antalya/cas/configuration#gc-blob-delete-request-size). Zero when GC planned no blob deletes. |
| `delete_blob_keys_ceiling` | The largest conditional blob-delete request size used or tried while a hold lasts, at the end of the phase. A request sent after the last change of the size or the ceiling sets or lowers it when it is slow, partly answered with retryable errors, or failed with a retryable error, a one-key request after its retries included; it goes away when its hold of answered requests ends; see [blob-delete request size](/antalya/cas/configuration#gc-blob-delete-request-size). Zero when there is no ceiling. |
| `delete_blob_throttle_answers` | Conditional blob delete attempts the store answered with `SlowDown`, `ServiceUnavailable` (HTTP 503), HTTP 429 or `Throttling`, for the whole request or for at least one key. |
| `delete_blob_wave_microseconds` | Wall time of the conditional blob deletes, summed over the shards: from the start of a shard's workers to the end of its last one. Measured with microsecond resolution. Zero when GC planned no blob deletes. |
| `jobs_scheduled` | Blob-delete workers enqueued on the I/O pool. One more worker runs on the round thread, so a shard that needs one worker enqueues none. |
| `jobs_failed` | Rows whose body delete failed in this phase: the rows a request that failed for good left unanswered, and the rows not sent because a delete marker, an internal error, a stop or a refused admission ended the shard's deletes, a worker failed, or the pool refused every worker. A request that got no reply counts all its rows, even those the store deleted. |
| `delete_chunk_jobs_failed` | One per request that failed for good. A request whose unanswered keys went back to the queue does not count. |
| `delete_chunk_job_schedule_failures` | One per refusal to enqueue a worker. |
| `intents_deleted` | Intent keys removed by the separate write-once deletes. |

The scheduling and failure counters are recorded even when the phase throws. For the failure rate
among sent requests, divide `delete_chunk_jobs_failed` by `delete_chunks`.
A request whose keys went back to the queue counts in `delete_chunks` only; a refusal to enqueue a worker counts in neither.

Two caveats when reading these rows:

- Requests issued by GC I/O pool workers — the `pending_deletes` fan-out, the intent creates of `fold_reduce` and the fold read-ahead of
  `fold_ref_intake` and `fold_reduce` — also run on other threads and are missing from those phase
  rows' `ProfileEvents`. They still count in `system.events`. With `cas_gc_io_concurrency = 1`,
  the `pending_deletes` row's `DiskS3DeleteObjects` includes S3 requests for both blob deletes and
  intent cleanup, including retries. `DiskS3ConditionalDeleteObjects` counts each signed conditional
  multi-key `DeleteObjects` attempt, even when S3 returns an error. If a retry has only one blob
  left, GC uses `DeleteObject` and the counter stays unchanged. The server-wide value also includes
  conditional `DeleteObjects` attempts made by capability probes. On the phase row,
  `CASBulkDeleteRequests` counts successful write-once requests for intent cleanup, including singletons.
- Phase durations do not sum to the round's `duration_ms`. The round also performs untimed
  bookkeeping between phases, and the `Finish` row's `duration_ms` remains the authority on total
  round time.

## Example {#example}

```sql
SELECT
    event_type,
    disk_name,
    trigger,
    outcome,
    candidates_marked,
    objects_deleted,
    duration_ms
FROM system.cas_gc_log
ORDER BY event_time_microseconds DESC
LIMIT 2
FORMAT Vertical;
```

## See Also {#see-also}

- [`SYSTEM CAS GC RUN`](/sql-reference/statements/system#system-cas-gc-run) — run one GC round synchronously.
- [`system.cas_mounts`](/operations/system-tables/cas_mounts) — live per-`server_root_id` mount and GC-health state.
- [`system.cas_log`](/operations/system-tables/cas_log) — per-decision event log for the CAS garbage collector and writer.
- [`system.part_log`](/operations/system-tables/part_log) — the analogous per-part event log.
