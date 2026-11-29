---
description: 'Symptom-to-action table for common content-addressed storage incidents: mount lease loss, stalled GC, startup failures, fsck timeouts, and read-only pools.'
sidebar_label: 'Troubleshooting'
sidebar_position: 3
slug: /antalya/cas/operations/troubleshooting
title: 'CAS Operations — Troubleshooting'
doc_type: 'guide'
---

# Operations — troubleshooting {#troubleshooting}

Start from the symptom, not the mechanism. Each row below names a concrete diagnostic query or
command and the action it points to; see [monitoring](/antalya/cas/operations/monitoring) for the
system tables referenced and [debugging](/antalya/cas/operations/debugging) for the underlying
tools.

| Symptom | Diagnosis | Action |
|---|---|---|
| A server keeps losing its mount lease and self-remounting | Check `system.cas_mounts` for the server's own `state`/`expires_at`, then correlate `watermark_renew` and `mount_remount` in `system.cas_log`; losing the lease trips a local fence and latches a remount generation | Read the failed renewal's `classification` before changing anything — it alone now says why (see [the decision flow](#mount-renewal-remount-flow)). Look for object-store latency consuming the confirmed lease or BOOTTIME advancement; see [the mount lease](/antalya/cas/architecture/mounts-and-leases#mount-lease) |
| Writes slow down or stall under load, with no exception reaching the client | S3 `SlowDown`/`ServiceUnavailable`/`RequestTimeout`/`InternalError` (5xx) responses are not on the request engine's `isDefinitelyRefusedWrite` definite-failure list (only malformed-request, entity-too-large, and access-denied that no credential refresh can fix are), so they classify as ambiguous and are retried automatically. Confirm with `sum(ProfileEvents['CASConditionalWriteUnresolved'])` rising alongside `sum(ProfileEvents['CASConditionalWriteAttempts'])` over `system.query_log` for the affected window (or `ProfileEvent_CASConditionalWriteUnresolved` in `system.metric_log` for a cumulative view across queries), and check `system.blob_storage_log` for `disk_name = '<cas>'` rows with a nonzero `error_code` around the same window | Nothing to configure per-request: the request engine retries the same `(key, bytes)` with capped-exponential backoff (200ms initial, capped at 5s, full jitter) while attempts keep starting inside the request's window (`cas_request_window_ms`, default 120 s, measured from the start of the request) — for one conditional write there is no separate attempts ceiling, only that window. An update that a busy table keeps refusing is decided at most 100 times, then fails with `NETWORK_ERROR` and a message containing `did not converge after 100 decisions`. A blob body upload is different: it is never resent as is after an ambiguous outcome, and each retry publishes a fresh envelope, up to 8 attempts in total; the request window bounds each `HEAD` and intent `GET`. An attempt already started can run longer: each creating request waits up to the disk's `request_timeout_ms`, and multipart part uploads keep their own retries. `CASBlobPublishAttemptFailed` counts each failed attempt that counts toward the 8, the eighth included, although no attempt follows it; a failure after the query stopped, and a failure that no retry can cure, are not counted. `CASBlobPublishGaveUp` counts uploads with at least one such failed attempt that then ended with an exception, at the attempt cap, or when a `HEAD` or intent `GET` gave up at its own request window. Meanwhile the mount-lease renewer keeps extending the fence across the disruption — this is the "blips, throttling, partial outages" case the write path is built to survive. Confirm the mount lease itself is still renewing (`system.cas_mounts.expires_at` moving forward) — if it is, this is expected and self-resolving. If `SlowDown` responses are sustained rather than transient, check the bucket's request-rate limits against the pool's actual PUT/GET rate (see [bucket requirements](/antalya/cas/bucket-requirements)) and consider lowering `cas_blob_upload_pool_size` to reduce concurrent upload traffic; a write surfaces a client-visible `NETWORK_ERROR` when a request's window passes before the store recovers, after 8 failed blob publication attempts, or when an update has not converged after 100 decisions or 100 catalog submissions, however fast each failure was; the ordinary merge/insert backoff retries that error, it is not silently dropped |
| A write fails with a message containing `CAS ref-log txn`, `is durable but was not acknowledged`, `outcome is unknown`, `nothing is durable` or `CLOSED by a successor's` | The phrase says whether the write can still take effect. A write blocked behind an earlier unresolved transaction (a wedged or needs-recovery lane) was never attempted, and its message names the earlier transaction's outcome with the same phrase. Errors that name no earlier transaction carry no phrase, for example an admission refusal before the write is queued (`the operation is no longer admitted`), a failed ref-table recovery, a lost mount lease, a table superseded by a self-remount, and a lane in a terminal state (`INVALID_STATE`, "terminal lane state") | Read [CAS commit errors](#cas-commit-errors) before retrying: some outcomes can duplicate on retry |
| `GC` never seems to reclaim space after tables are dropped | `SELECT * FROM system.cas_gc_log WHERE event_type='Finish' ORDER BY event_time DESC LIMIT 5` — check `outcome`; also `SELECT is_leader FROM system.cas_mounts` on this node | If `outcome != 'Success'`/`'Deferred'`, see [reading GC health](/antalya/cas/operations/monitoring#gc-health); if this node is not the leader (`is_leader = 0`), it never reclaims for this disk — check the peer holding leadership. Reclamation also needs at least two full rounds past condemnation by design (the grace period is rounds, not acks) — a single manual `SYSTEM CAS GC RUN` will not finish it, and it does nothing on a node that is not the leader |
| A dangling-access exception or `CORRUPTED_DATA` on read | Run `clickhouse-disks cas-fsck --detail` and check `dangling` specifically — it is the one class that means data loss, distinct from `unreachable`/`awaiting-gc`, which are just waiting for the rounds that delete them | A nonzero `dangling` count is a real incident: collect the `--detail` output (see [what to collect before filing a bug](/antalya/cas/operations/debugging#filing-a-bug)) before taking any destructive action |
| `cas-fsck` exits 1 with `are not deletion intents`, or `intent_malformed` is nonzero | An object under `blob-intents/` has a key or bytes that no build writes | Run `cas-fsck --detail` and collect the `intent-malformed` rows; see [reading the intent classes](/antalya/cas/operations/debugging#fsck-intent-classes). Do not delete them by hand while `GC` runs |
| `intent_body_gone`, `intent_replaced` or `intent_current` is nonzero (`cas-fsck --verify-intents` only) | Deletion intents of blobs that `GC` is reclaiming or has reclaimed, and intents of blobs still in use, which stay until no part references the blob | Nothing: these are normal and the report stays clean. See [reading the intent classes](/antalya/cas/operations/debugging#fsck-intent-classes) |
| `intent_unread` is nonzero, and `cas-fsck` exits 1 naming a failed read | A read of an intent or a `HEAD` of its body failed during the scan, or the fold seal `gc/state` names was absent | The scan could not check the intents. Run again; a repeat on the same key points at the store or the credential's rights on `blob-intents/`, and the report is unclean until it passes |
| `pending_without_intent` is nonzero, and `cas-fsck` exits 1 with `have no deletion intent while their body is present` | A `pending` row of `GC` has lost its intent while its body is still there: `GC` would delete the body without warning a writer | Stop `GC` on the pool and report it, with the `cas-fsck --detail` output. Do not recreate the intent by hand |
| `GC` rounds fail with the store's error on a `PUT` or `DELETE` under `blob-intents/` (`Finish` rows with `outcome` `Error` or `Aborted`, or `CASGCIntentUnconfirmedCarry` growing) | The credential lacks `PUT` with `If-None-Match` or `DELETE` on `blob-intents/`, or the store is read-only. A refused create or delete fails the round | Read `error` of the `Finish` row, grant the right it names (see [rights on `blob-intents/`](/antalya/cas/operations/migration#migrate-generation-4-rights)) and wait for the next round |
| `CASGCUndecodableBlobBody` grows and the log reports a blob body `GC` cannot decode | A body at a blob key is shorter than the pool's blob envelope. `GC` carries its row, creates no intent for it and deletes nothing | Find the key in the log line or in the `corrupt_decode` event of `system.cas_log`. `GC` never reclaims the object; it stays until you remove it. See [a body `GC` cannot decode](/antalya/cas/architecture/garbage-collection#undecodable-body) |
| `SYSTEM CAS GC RUN` on a freshly migrated pool does nothing | Another server of the pool holds the lease, or this node is not the leader | A pool that never ran a GC holds a lease that was never held, and a manual run takes it. If `acquired_lease` stays `0`, a live leader holds it: run the command there |
| `legacy_marker` is nonzero on a generation 4 pool | `.meta` marker objects left from an older generation | Harmless. `clickhouse-disks cas-fsck --fix legacy-markers` removes them; on a local object storage, a rerun of `clickhouse-disks cas-migrate-pool` does |
| `SYSTEM CAS FSCK` or `clickhouse-disks cas-fsck` times out on a large pool | The scan is bounded by `--timeout` (default 600s / the `SYSTEM` form has no override); a large `roots/` prefix can make the scan slow | Retry with `--partial` to see the counts accumulated so far instead of aborting empty-handed (the command still exits 1), or `--namespace <prefix>` to scope the scan to a subset of namespaces |
| `SYSTEM CAS DROP POOL MEMBER` returns `member_retired = 0` or a non-empty `warnings` column | The run stopped before its verified mark: a drain step failed, the admin lost its claim, or the farewell could not be confirmed; the owner keeps an unverified tombstone as the resume anchor. Only a claim lost before the drain started rolls the tombstone back, with the warning `the tombstone was rolled back`; nothing was removed then. After `the admin claim was lost during the drain` part of the member's data may be gone: the tombstone stays and the member does not start until a rerun verifies the retirement. A warning `the owner moved on to life N` means the owner was un-retired after this run's tombstone, by a rejoin or by another run's rollback | Rerun the same command only under the [rerun rule](/antalya/cas/operations/migration#rejoin-rerun-rule); it resumes over its own tombstone. A rerun refused as alive or contended waits until GC fences the previous run's slot: about one `cas_mount_lease_ttl_ms` plus 5 % plus one `cas_mount_renew_period_ms` (about 52 s with the defaults), plus up to two GC intervals, with a GC leader running. `namespaces_pending_gc` alone is not a reason to rerun |
| `SYSTEM CAS DROP POOL MEMBER` refuses with `alive or contended` although the member is down | The claim trusts no wall clock: `expired` in `system.cas_mounts` is not a certificate of death; only a terminal slot (`terminated` or `fenced`) is reclaimable | Wait until the member's row shows `state = 'terminated'` (clean stop) or `state = 'fenced'` (the disk's GC leader fences the stale lease at the start of a GC round, once it has seen it unchanged for about one `cas_mount_lease_ttl_ms` plus one `cas_mount_renew_period_ms`, about 52 s with the default 40 s lease (40 s + 2 s for the 5 % term + 10 s for one renewal period, from the formula, not measured), so the wait can be up to two GC intervals longer; `SYSTEM CAS GC RUN` on the leader, `is_leader = 1` in `system.cas_mounts`, can trigger the fence, but the run that fences must come at least that long after the first run that saw the lease), then rerun |
| The log repeats `CAS GC namespace removal is stuck … cleanup evidence is absent because terminal has not folded` and `CASGCStuckRemovals` grows | A removal turned the namespace's catalog row `Removing` and did not write its terminal record. Four operations remove a namespace: `DROP TABLE`, the source side of a table rename that moves the data, `SYSTEM UNFREEZE` and `SYSTEM CAS DROP POOL MEMBER`. While the row is `Removing`, writes to the table are refused and reads see no data after a restart or a remount, after a retried `DROP`, and on the GC leader after its next GC round; until then a server that kept the table open can still serve it. A server that closes such a table logs `its catalog row is Removing, so this server closes it`; that line alone also follows a table dropped on another server or before a restart, until GC erases its row. The data stays on the store, and the namespace's objects are reclaimed only after its removal completes. The warning starts after 10 GC rounds, a built-in value and not a setting, and repeats every GC round | The remedy depends on the operation, and no tool returns the row to `Live`. `DROP TABLE` in an `Atomic` database: the server retries the drop and logs `Cannot drop table … Will retry later.`; a retry that succeeds finishes the removal, and a warning that persists means the retry keeps failing, so read its error. `DROP TABLE` in an `Ordinary` database: the failed drop re-attaches the table under its name, and running `DROP TABLE` again finishes the removal. `SYSTEM CAS DROP POOL MEMBER`: rerunning it under the [rerun rule](/antalya/cas/operations/migration#rejoin-rerun-rule) finishes the removal. A table rename that moved the data (the log has `RENAME TABLE move was only partially applied`): the table stays attached under its old name, its parts are already in the new name's namespace, and no statement finishes the removal and keeps those parts reachable. A retried `RENAME TABLE` is refused with `DIRECTORY_ALREADY_EXISTS`; a retried rename from an `Ordinary` to an `Atomic` database targets a new uuid, completes with an empty table and leaves the moved parts in a namespace no table references. Do not retry the rename or drop the table; [file a bug](/antalya/cas/operations/debugging#filing-a-bug). `SYSTEM UNFREEZE WITH NAME`: a rerun finishes the removal only while another namespace under that backup name still has a part. Once every namespace left under it is `Removing`, the backup directory reads as absent and the rerun does nothing; no statement finishes the removal then, so file a bug |
| Writes to a table fail with `a removal write may still land` after a `DROP TABLE` failed | The `DROP` sent its `Live -> Removing` catalog write and failed before it learned whether that write applied. The write can still land, so the table stays closed for writes until the `DROP` is retried, even while its catalog row reads `Live`. The server logs `the outcome of its Live -> Removing catalog write is unknown` | Retry the `DROP TABLE`; a retry that succeeds finishes the removal. If the retry fails with the same error, restart the server, then retry the `DROP TABLE`. A restart reopens the table for writes but does not cancel the removal write; see [removal](/antalya/cas/architecture/namespaces#removal) |
| `clickhouse-disks cas-migrate-pool` refuses with `changed during the migration` or `moved during the migration` | A server of the pool renewed its mount slot or its GC lease while the tool ran | Stop the server the message names and run the tool again; see [the refusals](/antalya/cas/operations/migration#migrate-generation-4-refusals) |
| `clickhouse-disks cas-migrate-pool` refuses with `identities are not comparable`, `leaves no room for blob intent keys` or `cannot serve as a blob identity` | The disk's token dialect differs from the pool's, the pool prefix is too long, or the store's tokens cannot name a body | See [the refusals](/antalya/cas/operations/migration#migrate-generation-4-refusals) |
| `clickhouse-disks cas-migrate-pool` fails with `could not be confirmed` | An intent create got no usable answer; the tool wrote nothing after the intents | Run the tool again |
| `cas-migrate-pool`, a writable mount or pool creation fails with `CasProbe: ...` and `grant ... on '<pool>/blob-intents/'` | The credential lacks a right under `blob-intents/` that writers or `GC` need | Grant the named right; see [deletion intents](/antalya/cas/bucket-requirements#deletion-intents). The delete check covers an unconditional delete of one object, not the batch-delete call |
| A server or tool refuses a pool with `pool is at reader generation <n>, this build needs 4` or `reads only generation 4` | The pool was not migrated yet | Inspect it with the older build's tools, or migrate it: stop every server, then run the command the message prints, with your configuration file and disk name |
| A server refuses to start with `owned by a different server` | The owner object binds the `server_root_id` to another `server_uuid`: the local uuid file was regenerated, or two servers share one `cas_server_root_id` | Restore the uuid file (keep it on a persistent volume); or start this server under a new `cas_server_root_id`. To reclaim the old id's data once its owning server is permanently gone, decommission it with `SYSTEM CAS DROP POOL MEMBER` from a surviving member, once its slot is `terminated` or `fenced`; the two steps are independent, and in a single-member pool starting under the new id comes first, because a hard-killed old id is fenced only by a running GC leader |
| A `CAS` disk refuses to open with `contains '/'` | Its `cas_server_root_id` contains `/`, directly or through a macro; such ids are refused, including ids that already own their owner object in the pool | Configure a new `cas_server_root_id` without `/` and restart; see [recreating a member whose id contains `/`](/antalya/cas/operations/migration#recreate-id-with-slash) |
| A server fails to start with `decommission is not finished`, `previous life remains`, `still running`, `kept changing`, `no server uuid` or `cannot rejoin` | Its `server_root_id` was decommissioned and the rejoin cannot proceed: the retirement is unverified or not drained, a run still holds the slot, concurrent writers kept changing the owner or slot, the process has no server uuid, or the id cannot be rejoined | See [bringing a member back](/antalya/cas/operations/migration#rejoin) |
| `system.cas_mounts.lifecycle = 'identity_lost'` after a remount, with `the owner moved from life N to life M` in the log | A rejoin or a decommission rollback rewrote the owner while this process was fenced; it cannot resume under a life it did not start under | Restart the server; it starts under the current life |
| `system.cas_mounts.lifecycle = 'identity_lost'` after a remount, with `was decommissioned while this process was fenced` in the log | `SYSTEM CAS DROP POOL MEMBER` retired this `server_root_id` while the process was paused or cut off from the store. The process writes nothing more | Stop the server. A restart refuses with `was decommissioned`; to bring the member back, see that row |
| Writes or `ALTER`s on a `CAS` disk fail with a `READONLY`-class error | The disk's metadata storage rejects every mutating entry point; this is deliberate for a disk opened with `<readonly>true</readonly>`, used by every offline `clickhouse-disks` tool | Confirm whether the disk was intentionally configured read-only (offline inspection, `cas-fsck`, `cas-gc-dryrun`, `cas-gc-rebuild`, `cas-drop-member` all require it); a production disk serving writes must not carry `<readonly>true</readonly>` |
| A table stays unavailable after a transient network error during startup | `AsyncLoader` has no retry/requeue path for a failed table load job: a transient S3 `NETWORK_ERROR` during `CAS` ref-table startup recovery can leave the job permanently `FAILED` | Restart the server, or issue a fresh load for the table; this is a one-shot job design, not a `CAS`-specific bug |
| A mounted pool directory was removed or renamed out of band | Renewal observes an absent, foreign, successor, or otherwise conflicting mount body and terminates the keeper with a typed fail-closed exception; the runtime closes the local write fence and requests remount rather than adopting the body | Never remove or rename a live pool's storage path. To remove a member, use [`SYSTEM CAS DROP POOL MEMBER`](/antalya/cas/operations/migration#decommission) instead of raw filesystem operations; collect the `watermark_renew` classification (`vanished` for an absent body, `conflict` for a foreign, successor, or otherwise conflicting one) and the subsequent `mount_remount` step |
| Stale-looking part metadata after an out-of-band change to the pool | The part-folder view cache may be serving a retained (not re-validated) view | Set the disk-level `cas_part_folder_cache_bytes = 0` to disable view retention and `cas_manifest_decode_cache_bytes = 0` to make every manifest read fetch the body, then run `fsck`; both are diagnostic kill switches, not steady-state settings |
| A wide merge (many thousands of columns) fails with a port-exhaustion error from the network layer | Each column in a wide part can cost a separate object-store operation in one merge, and a very wide part can issue on the order of the column count in requests, exhausting local ephemeral TCP ports under load | Reduce concurrent merge parallelism on that table, or increase the host's ephemeral port range; this is a general high-fan-out-merge limit, not specific to content addressing |

## CAS commit errors and retries {#cas-commit-errors}

A failed ref-log commit of this write names its outcome in its message. The error code, usually
`NETWORK_ERROR` (210), does not tell them apart; the phrase does. The original error is kept inside
the message, and the server log may also show the inner `CAS write could not be committed` line.
Each phrase describes the ref-log transaction that carried this part's change; one transaction can
batch several callers. A write blocked behind an earlier unresolved transaction (a wedged or
needs-recovery lane) was never attempted. Its message names the earlier transaction's outcome with the
same phrase; the phrase then describes that earlier transaction. Errors that name no earlier transaction
(admission refusal before queueing, failed table recovery, lost lease, self-remount supersession, an
`INVALID_STATE` for a terminal lane state) carry no phrase. `INVALID_STATE` with `CLOSED by a successor's` is not one of them: it carries that phrase.

| Message contains | What happened to this transaction | Retrying ("it" is the write the phrase describes) |
|---|---|---|
| `nothing is durable, so a retry cannot duplicate this transaction` | The store refused the write, or it was refused before any request was sent | Cannot duplicate this transaction. See the deduplication note below |
| `CLOSED by a successor's tombstone` | A successor's tombstone occupies the slot this writer epoch needed, so the transaction was conclusively rejected and never acknowledged (`INVALID_STATE`) | Safe: the write cannot take effect later. The append lane resumes only under a later epoch |
| `outcome is unknown` | A request may have been sent and nothing settled its result. The append lane stays wedged until the same key resolves, unless the resolution finds a foreign object, which faults the lane and schedules a remount. | May duplicate: this write may still take effect. For a blocked write, "it" is the earlier write, which may be this client's own earlier attempt; the blocked write itself was not attempted |
| `is durable but was not acknowledged` | It landed (named as `txn <epoch>-<seq>`), then the install was refused: the install admission (which rechecks the mount fence) failed after the create, or the table changed before installation. The next ref-log recovery installs it | May duplicate: the write may still take effect. What a promoted part becomes at a restart before part cleanup drops the ref depends on the engine; see below |
| `is durable but was not acknowledged` together with `the part is never published` | The same failure, at the precommit step of an `INSERT`. Recovery installs the precommit binding, which is later removed; the part never appears | The rows do not appear. Within `non_replicated_deduplication_window` a retry of the same block is skipped as a duplicate (see the deduplication note below), so the rows are lost |

Scope: an `INSERT` that spans several partitions commits one part at a time. Earlier parts stay
committed; a failed statement does not roll them back. None of these phrases proves that re-running
the whole query is duplicate-free.

For an `INSERT` in the last two rows, the part is rolled back in memory, so a `SELECT` right after
the error does not show its rows. If a promotion landed and the server restarts before part
cleanup drops the ref, the engine decides what the part becomes. `MergeTree` loads it as active,
and its rows appear. `ReplicatedMergeTree` makes the part durable before registering it in Keeper
(`MergeTreeData::Transaction::renameParts` runs before the Keeper multi), so the part has no
Keeper entry: at startup it is an unexpected part and is moved to `detached/ignored_<part>`. Its
rows do not appear, and because the block id never reached Keeper a retry is not deduplicated; it
lands a second copy only if the detached part is later attached by hand. A failure at the
precommit step never publishes the part, and its message says so.

`non_replicated_deduplication_window` does not make these retries safe. `MergeTree` writes the
block id to the deduplication log before the CAS commit and does not remove it when the commit
fails. While the matching block ID remains in the deduplication log, a retry of the same block is
reported as success and skipped as a duplicate, so its rows appear only if the original write
takes effect.

## Mount renewal and remount decision flow {#mount-renewal-remount-flow}

Start with the `watermark_renew` timeline described in
[debugging](/antalya/cas/operations/debugging#trace-renewal-remount), then follow the matching case:

1. **Recovered blip.** A single `outcome = 'recovered'` row (there is no separate `retrying` row to
   look for) with `classification` of `committed_by_read` or `committed_after_retry`;
   `CASMountRenewalRecovered` rises while `CASMountLeaseLost` and all remount counters stay flat. No
   intervention is needed unless the rate is sustained; investigate backend throttling/latency before
   the blips consume the lease budget.
2. **External lease-safety exhaustion.** Only a bounded renewal ends this way: the startup re-anchor,
   the remount re-anchor, or the background renewal of a pool opened for decommission. A mount's own
   background renewal keeps retrying; a long outage shows as
   `lifecycle_reason = 'lease_expired'` and resumes under the same `writer_epoch`. The failed row has
   `classification = 'external_lease_deadline'` and `CASMountRenewalDeadlineExceeded` rises. The
   runtime refused to claim authority beyond the last confirmed lease. Check object-store latency and
   BOOTTIME/suspend history. At startup the disk does not start; during a remount the remount loop
   retries. `classification = 'request_deadline'` is the sibling case for the same bounded renewals:
   the configured request window (`cas_request_window_ms`, default 120 s) exhausted first rather than the lease's own safety margin.
3. **Cancellation.** `classification = 'cancelled'` after a request of the current engine call was sent
   is terminal and suppresses a clean farewell because the request may still land; so is cancellation
   while the reads after a refused precondition repeat. Cancellation before any request, or between two
   calls of the background renewal after a refusal, remains `Active` and emits no failed aggregate row;
   during graceful shutdown that is the expected clean-release path while the lease has room for the
   farewell. During a pause it has none: the slot is left for observation.
4. **Confirmed conflict.** `classification = 'conflict'` means exact resolution found another body;
   inspect `server_root_id`, `writer_epoch`, `seq`, and `write_attempt_id`. Same-pair twins, GC-fenced
   bodies, successor epochs, and foreign holders all remain fail closed. Do not delete or rewrite the
   mount key by hand.
5. **Fence or lifecycle loss.** `classification = 'fence_or_lifecycle_lost'` means another local loss,
   remount park request, or terminal lifecycle closed admission while the operation was active. A
   parked result reuses the already-requested recovery generation and must not double-count
   `CASMountLeaseLost`. `classification = 'unresolved'` is a related but distinct case: every attempt
   stayed ambiguous and the operation gave up without ever settling one way or the other.
6. **Whole-chain remount failure.** Read the following `mount_remount` row. Its `attempt_no`, `step`,
   and optional `error` identify the failed owner/catalog/epoch/claim/install/quiescence/fence step.
   The current protocol retries the whole chain with bounded backoff; it does not preserve per-step
   progress. Repeated failure at the same step is the actionable signal.

The default-level log policy is intentionally bounded: one warning on the first transition to retry,
then one recovery info or terminal fence warning, plus one final line per whole-chain remount attempt.
Use `system.cas_log` and counter deltas to reconstruct the incident; `DEBUG` contains individual
physical retries when that extra transport detail is necessary.

## Stopping CAS work {#stopping-cas-work}

A query that is killed with `KILL QUERY` or hits its time limit stops `CAS` work only where stopping leaves the state a storage failure there would leave:

- A retry after a failed request. The retry is not sent. When a read or a blob upload failed before the stop, the query fails with that request's error, or with a retry-later `NETWORK_ERROR` (210) that names a credential refusal, not with the stop's own error. That request's error can itself be `TIMEOUT_EXCEEDED` (159), when the failed attempt timed out. When a metadata write failed before the stop, the query fails with a retry-later `NETWORK_ERROR` (210) that says the write is unresolved and what a read of the key found; it does not carry the store's error. A metadata write that the store refused, with no earlier attempt left unanswered, keeps the store's error. When such a write was refused for its credentials and the stop cancels its resend with fresh credentials, it fails with a retry-later `NETWORK_ERROR` (210) that names the refusal. When the request fails after the stop, the S3 client reports the stop itself (see below). The pause before a retry notices the stop within 200 ms. A pause inside cleanup that the operation owes after a send runs to its end, and the request is sent once more unless the mount fence, the mount lease or a deadline stops it; if that attempt fails after the stop, it is not retried.
- The next step of work that `CAS` can resume later: the catalog cleanup of a manual `SYSTEM CAS GC RUN`, the drain of `SYSTEM CAS DROP POOL MEMBER`, and the upload of a blob body the writer has to publish, because the store does not hold the blob or holds one the writer cannot reuse. The query fails with `QUERY_WAS_CANCELLED` or `TIMEOUT_EXCEEDED`. When an earlier upload attempt of the same blob failed, the check before the next upload fails the query with that attempt's error instead. The drain checks the stop before each of the member's namespaces, before the listing of its manifests and after each page of that listing arrives, before each group of its manifests and before each key it deletes. A `SYSTEM CAS DROP POOL MEMBER` stopped after its drain began leaves the member retired; rerun it to finish. Stopped before that, it can leave the member as it was.

Everywhere else the `CAS` requests of a stopped query run as on a plain S3 disk, except the upload of a part that is being built (see below). This covers the first attempt of every other request, a new decision after another writer won a race before the stop, waits for other callers, cleanup after a failed write, transaction rollback, dropping a table or a temporary table, `SYSTEM CAS FORGET`, and the scan of `SYSTEM CAS FSCK`.

The S3 client reports a stopped query's error in place of any failed answer from the store, as on a plain S3 disk. This includes an expected answer of a healthy store, such as `404` for a key that does not exist. So the query can still fail with `QUERY_WAS_CANCELLED` or `TIMEOUT_EXCEEDED` when the store answers with an error after the stop. A bulk delete that the store answers successfully, with an error for one of its keys, keeps that key's error. Writes of several queries to one table's metadata can be sent together by one of them. When that query is stopped, such a failed answer can fail the other queries' writes in the same request too.

A metadata write that loses a race to another writer after the stop fails the query with `ABORTED` (236) and a message that says "conflict": the S3 client reports the stop in place of the store's refusal, and a read of the key shows the other writer's object. A write that lost its race before the stop reads the key again before its next attempt. When that read fails after the stop, the query fails with the read's error, which the S3 client reports as `QUERY_WAS_CANCELLED` or `TIMEOUT_EXCEEDED`. The exception is a write decided on the server's cached copy of the key: that read settles its refusal, and the query fails with `ABORTED` (236) and "conflict".

Two background owners stop `CAS` work at its next step, with their own error:

- `SYSTEM CAS GC STOP`, for the catalog drain that a scheduled `GC` round runs before its fold.
- Server shutdown, for the namespace removal of an `Atomic` table. The removal is requeued and finishes after the restart.

A `GC` round that `SYSTEM CAS GC STOP` ends is recorded as `Stopped` in `system.cas_gc_log`. A manual round whose query is killed or timed out is recorded as `Stopped` when it ends with `QUERY_WAS_CANCELLED`, or with one of the transient errors `S3_ERROR`, `NETWORK_ERROR`, `SOCKET_TIMEOUT`, `TIMEOUT_EXCEEDED`, `ABORTED` or `MEMORY_LIMIT_EXCEEDED`. It is recorded as `Error` when it ends with any other error, for example `READONLY`. A stop that comes after the round's last check leaves the round's own outcome.

A stop also ends the upload of a part that is being built:

- The `INSERT` ends with `QUERY_WAS_CANCELLED` after `KILL QUERY`, or with `TIMEOUT_EXCEEDED` when it reaches
  `max_execution_time` with `timeout_overflow_mode = 'throw'`. It may be retried unchanged.
- The stop is noticed while a blob body is being sent, usually within a second. A bandwidth limit can add its own
  wait. No time is promised.
- With `cas_staging_backend = s3` the write to the staging object is what is stopped, also for a data file written
  into an existing part.
- A blob body that was cut may still have reached the store. Cleanup is best effort, and the rest is left to GC. The
  next mount start removes a staging object.
- The server aborts the incomplete multipart upload of a cut body. If the abort fails, the upload stays until the
  bucket's lifecycle rule removes it.
- A stopped upload may log an error line for each cancelled request of a multipart upload.
- A fetch or a move that a query runs itself (`ALTER TABLE ... FETCH PARTITION`, `ALTER TABLE ... MOVE PARTITION`)
  is stopped with that query.

The upload of the result of a merge or a mutation, of a fetched part and of a moved part is stopped too. The stop
reaches the body being sent at its next check. On a test stand the upload stopped within seconds. That is a measured
time, not a bound.

| What stops the upload | What does not |
|---|---|
| `SYSTEM STOP MERGES`, `SYSTEM STOP FETCHES`, `SYSTEM STOP MOVES` for the table | `KILL QUERY` on a foreground `OPTIMIZE`: the merge runs under its own task. `OPTIMIZE ... DRY RUN PARTS` runs inside the query and stops with it |
| `KILL MUTATION` | A shutdown while a client connection is still open: it waits for the connection first |
| `DROP TABLE`, `DETACH TABLE` | Another replica that is already uploading the same result |
| Server shutdown | `SYSTEM STOP MERGES ... ON VOLUME`: it changes selection and does not cancel a running merge |
| | A server-side copy: no body is streamed |

What you see after such a stop:

- A cancelled merge or mutation is expected after a stop, not a failure. A `MergeTree` table usually logs an error
  line "Cancelled merging parts" or "Cancelled mutating parts" with code `ABORTED`. A cut that lands at the final
  commit can log it at a lower level. A `ReplicatedMergeTree` table logs the cancellation at information level and
  leaves `last_exception` of the queue entry as it was.
- A cut with local staging may leave no failed row in `system.part_log`.
- The source parts of a merge or mutation stay active, as long as the table exists. `DROP TABLE` removes its data.
- After `SYSTEM STOP MERGES`, `SYSTEM STOP FETCHES` or `SYSTEM STOP MOVES`, work that is still eligible can be
  selected again after the matching `SYSTEM START`. A `MergeTree` table selects afresh, so an insert made while
  merges were stopped can change which parts are merged. After a restart, the work is scheduled again. This holds while the table and the work
  still exist: a killed mutation is gone.
- A running fetch has a row in `system.replicated_fetches`, also a fetch by relink. A running move has a row in
  `system.moves`.

A stop can leave:

- The objects of a cancelled merge or mutation whose result part goes to a plain S3 disk of the same storage policy.
- The objects that a stopped byte fetch onto a plain S3 disk had already written.
- A `tmp-fetch_` directory or a `moving/` directory, when the stop coincides with a failed request. A later byte fetch of the same part removes
  a `tmp-fetch_` directory only when it uses the same disk and the same temporary path; a retry can choose another disk. The startup
  cleanup does not look under `detached/`: there, `ALTER TABLE ... DROP DETACHED PART` removes a named leftover, and it needs the
  setting `allow_drop_detached`. A `moving/` directory is
  removed when the table is loaded again, if removal of stale moving parts is enabled (the default).

Known limits:

- A `SYSTEM STOP` followed by a `SYSTEM START` in quick succession can be missed by an upload that is running.
- Other work can still hold a shutdown, for example a fetch blocked in a read that does not return.
- A running step of an `EXPORT PART` is not cancelled by a shutdown. It is waited for and can hold the shutdown.
- Cleanup after a cut retries its requests. A shutdown with the object store unreachable waits for those retries.

No stop interrupts:

- Any other request already in flight.
- The first attempt of a read, and a read that only waits for another reader's result.
- A recovery walk that is already running. On S3 the walk of a stopped query still fails at the first error answer. A walk that looks for a record after its last one ends with such an answer, the `404` for that key; a walk that ends at the table's final removal record looks for none. The failed read is not retried. When the stop cuts short the read that follows a refused write of the walk, the walk ends with a retry-later `NETWORK_ERROR` (210) instead of starting again.
- Cleanup that the operation owes after a send.

If the stop lands after a metadata write whose outcome is unknown, the error is the retry-later `NETWORK_ERROR` (210), and its message says the write is unresolved or its outcome is unknown. Check the table before you repeat the write.

A stop does not mean that no further request is sent. It ends the retries of a failed request and the scans listed above at their next check. Other work in progress can still send requests up to its own limits, for example another recovery walk up to the limit on walks. When a stop comes together with a lost mount lease or a refused credential, the error can name the less specific of the two causes.

There is no bound on how long the call takes to return after a stop.
