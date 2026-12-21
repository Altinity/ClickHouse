---
description: 'Symptom-to-action table for common content-addressed storage incidents: mount lease loss, stalled GC, startup failures, fsck timeouts, and read-only pools.'
sidebar_label: 'Troubleshooting'
sidebar_position: 4
slug: /antalya/cas/operations/troubleshooting
title: 'CAS Operations — Troubleshooting'
doc_type: 'guide'
---

# Operations — troubleshooting {#troubleshooting}

Start from the symptom, not the mechanism. For a first pass over a running pool, use [health in five minutes](/antalya/cas/operations/health). Each row below names a concrete diagnostic query or
command and the action it points to; see [monitoring](/antalya/cas/operations/monitoring) for the
system tables referenced and [debugging](/antalya/cas/operations/debugging) for the underlying
tools.

| Symptom | Diagnosis | Action |
|---|---|---|
| A server keeps losing its mount lease and self-remounting | Check `system.cas_disks` for the disk's `state` and `write_admission_remaining_milliseconds` and `system.cas_pool_members` (`WHERE disk_name = '<disk>' AND is_local`) for the slot's `state` and `lease_expiration_time`, then correlate `MountLeaseRenew` and `MountRemount` rows in `system.cas_log`; losing the lease trips a local fence and latches a remount generation | Read the failed renewal's `status` and `reason` before changing anything — they say why (see [the decision flow](#mount-renewal-remount-flow)). Look for object-store latency consuming the confirmed lease or BOOTTIME advancement; see [the mount lease](/antalya/cas/architecture/mounts-and-leases#mount-lease) |
| `SELECT` fails with code 210 (`NETWORK_ERROR`) and a message that contains `refused until the mount lease renewal is confirmed` | The mount lease has too little time left (at most `cas_lease_safety_margin_ms`), so reads of table refs are refused with no store request. `CASAdmissionRefusedReads` rises, except for a read of a table that is not loaded yet. Another text, `lost or re-armed its lease`, means the lease was lost | Retry after a renewal is confirmed. Check `state` and `last_lease_renewal_error` in `system.cas_disks`. See [bad state A](/antalya/cas/operations/health#writes-paused) |
| `INSERT` fails with code 210 (`NETWORK_ERROR`) and a message that contains `was not sent: the mount lease has too little time left` | The part-manifest upload was refused before any request was sent, because writes are paused. `CASRequestGaveUp` and `CASRetryLater` rise, and `CASMountWritePauses` rises once per lease deadline that writes were seen paused under; a pause that ends between two observations is not counted. `CASAdmissionRefusedWrites` does not count this refusal. Code 210 is `NETWORK_ERROR` for every retry-later refusal, so count these inserts with `exception_code = 210 AND exception LIKE '%was not sent: the mount lease has too little time left%'` in `system.query_log` | Retry after the disk is `Live`. Check `state` and `last_lease_renewal_error` in `system.cas_disks`. See [bad state A](/antalya/cas/operations/health#writes-paused) |
| `INSERT` queries fail with code 210 (`NETWORK_ERROR`) in bursts, then work again, and `CasWritesPaused` stays pending | Writes pause for a few seconds each time the mount lease has too little time left, because a lease renewal is slow or fails. A pause shorter than 30 s never fires `CasWritesPaused`. `CasWritesPausedRepeatedly` counts the pauses the server observes; a short one can end unobserved. The object store can answer its own health check meanwhile: the failing calls are the compare-and-swap writes on the server root. `CasServerRootCasErrors` fires on them, and `MountLeaseRenew` rows in `system.cas_log` with `reason = 'AttemptRetried'` show the retried renewals | During a burst, read `last_lease_renewal_error` and `lease_renewal_attempts` in `system.cas_disks`. Afterwards, filter `system.cas_log` on `event_type = 'MountLeaseRenew'`, not on `status != 'Ok'`, and read `cas_requests_total` with `object = 'server_root'`, `request = 'compare_and_swap'` and `outcome = 'error'`. Fix the path to the store for small conditional writes: latency, throttling or timeouts. See [the decision flow](#mount-renewal-remount-flow) |
| Queries fail with code 210 (`NETWORK_ERROR`) right after a hard kill and a quick restart of a server | The restarted server waits until its old slot has stayed unchanged for `L + L / 20 + P / 2`, with `L` the longer of its own lease and the old slot's lease and `P` the renewal period: 47 s with default settings, so the wait ends at about 50 s, plus the start time. A longer old lease or a changing slot makes it longer, and a restart during the wait starts the count again. Startup can block before the server answers any query | Wait, and do not restart. Read `L` from `system.cas_pool_members` and check `state` in `system.cas_disks`; it returns to `Live` by itself. See [the restart wait](/antalya/cas/operations/health#restart-wait) and [lease TTL costs](/antalya/cas/configuration#mount-lease-costs) |
| Writes slow down or stall under load, with no exception reaching the client | S3 `SlowDown`/`ServiceUnavailable`/`RequestTimeout`/`InternalError` (5xx) responses are not on the request engine's `isDefinitelyRefusedWrite` definite-failure list (only malformed-request, entity-too-large, and access-denied that no credential refresh can fix are), so they classify as ambiguous and are retried automatically. Confirm with `sum(ProfileEvents['CASRequestReissue'])` rising over `system.query_log` for the affected window (or the sum of `ProfileEvent_CASRequestReissue` over the window in `system.metric_log`, where each row is the change since the previous sample), and check `system.blob_storage_log` for `disk_name = '<cas>'` rows with a nonzero `error_code` around the same window | Nothing to configure per-request: the request engine retries the same `(key, bytes)` with capped-exponential backoff (200ms initial, capped at 5s, full jitter) while attempts keep starting inside the request's window (`cas_request_window_ms`, default 120 s, measured from the start of the request) — for one conditional write there is no separate attempts ceiling, only that window. An update that a busy table keeps refusing is decided at most 100 times, then fails with `NETWORK_ERROR` and a message containing `did not converge after 100 decisions`. A blob body upload is different: it is never resent as is after an ambiguous outcome, and each retry publishes a fresh envelope, up to 8 attempts in total; the request window bounds each `HEAD` and intent `GET`. An attempt already started can run longer: each creating request waits up to the disk's `request_timeout_ms`, and multipart part uploads keep their own retries. `CASBlobPublishAttemptFailed` counts each failed attempt that counts toward the 8, the eighth included, although no attempt follows it; a failure after the query stopped, and a failure that no retry can cure, are not counted. `CASBlobPublishGaveUp` counts uploads with at least one such failed attempt that then ended with an exception, at the attempt cap, or when a `HEAD` or intent `GET` gave up at its own request window. Meanwhile the mount-lease renewer keeps extending the fence across the disruption — this is the "blips, throttling, partial outages" case the write path is built to survive. Confirm the mount lease itself is still renewing (`system.cas_pool_members.lease_expiration_time` moving forward) — if it is, this is expected and self-resolving. If `SlowDown` responses are sustained rather than transient, check the bucket's request-rate limits against the pool's actual PUT/GET rate (see [bucket requirements](/antalya/cas/bucket-requirements)) and consider lowering `cas_blob_upload_pool_size` to reduce concurrent upload traffic; a write surfaces a client-visible `NETWORK_ERROR` when a request's window passes before the store recovers, after 8 failed blob publication attempts, or when an update has not converged after 100 decisions or 100 catalog submissions, however fast each failure was; the ordinary merge/insert backoff retries that error, it is not silently dropped |
| A write fails with a message containing `CAS ref-log txn`, `is durable but was not acknowledged`, `outcome is unknown`, `nothing is durable` or `CLOSED by a successor's` | The phrase says whether the write can still take effect. A write blocked behind an earlier unresolved transaction (a wedged or needs-recovery lane) was never attempted, and its message names the earlier transaction's outcome with the same phrase. Errors that name no earlier transaction carry no phrase, for example an admission refusal before the write is queued (`the operation is no longer admitted`), a failed ref-table recovery, a lost mount lease, a table superseded by a self-remount, and a lane in a terminal state (`INVALID_STATE`, "terminal lane state") | Read [CAS commit errors](#cas-commit-errors) before retrying: some outcomes can duplicate on retry |
| The bucket grows while the tables stay the same size | Check, in this order: `state` in `system.cas_gc` (`Stopped` means no garbage is collected; see [bad state B](/antalya/cas/operations/health#gc-not-running)). Then inactive parts: after a merge or a mutation, the source parts stay in the bucket until `old_parts_lifetime` (default 8 minutes) has passed and the parts are removed. Removal runs in batches. Their blobs become garbage only after that. A full-table mutation rewrites every part, so frequent ones can hold several times the active size, depending on how much content changes; see [outdated parts](#outdated-parts-hold-bytes). Then table churn: many inserts, merges and drops produce garbage that later rounds collect | Wait for `old_parts_lifetime`, the removal batch and a few `GC` rounds. To measure, run `SYSTEM CAS FSCK` and read `blobs_listed_stored_bytes` (metric `CASFsckBlobsListedStoredBytes`); see [the last `fsck`](/antalya/cas/operations/monitoring#pool-statistics-fsck). If `GC` is stopped, the `CASPoolBlobsCondemned` numbers are frozen: see [check 5](/antalya/cas/operations/health#check-garbage) |
| `GC` rounds get longer and `system.cas_pool_members` lists many members named like replicas that left; `CasMountsFencedByGC` fires for servers that are not yours | Every mount slot of the pool costs `GC` one `GET` per round, `Terminated` and `Fenced` slots included. Each throw-away or renamed replica leaves a slot behind | See [many departed members](#many-departed-members) |
| `namespaces_removing` grows while `namespaces_removing_oldest_age_rounds` stays at 1 to 3 | The backlog is about the tables dropped during the last two rounds, so it grows with the drop rate and with the round length. The age stays small as long as every round erases what the previous one sealed | See [the backlog grows](#dropped-tables-growing). Rule: `CasNamespaceBacklogGrowing` |
| An `INSERT` fails with `TOO_MANY_PARTS` (code 252), or `INSERT` is slow while `DelayedInserts` rises | A limit on parts was reached, and the message names it. The most common one: a partition has more active parts than `parts_to_delay_insert` or `parts_to_throw_insert` allow, because many very small `INSERT`s make one part and one manifest each | See [too many parts](#inserts-too-many-parts). Rule: `CasInsertsRejected` |
| The log shows `Source ... did not prove it still holds the manifest it offered for part ... by relink; the relink is abandoned and the fetch will be retried later` (`NO_REPLICA_HAS_PART`) | A replica tried to fetch a part by relink and the source could not confirm it still holds the manifest, or the confirm did not arrive. It is an ordinary outcome, logged at information level, not a fault | Nothing: the fetch queue retries it later. If it does not stop, read the `CASRelinkConfirmRefused*` events on the source server named in the message (`Source <host> ...`): the one that rises names the cause. If none rises, the source did not answer: check that server and the network |
| `GC` never seems to reclaim space after tables are dropped | `SELECT * FROM system.cas_gc_log WHERE event_type='RoundFinish' ORDER BY event_time DESC LIMIT 5` — check `status`; also `SELECT is_leader FROM system.cas_gc` on this node | If `status` is not `Ok` or `TooFewChanges`, see [reading GC health](/antalya/cas/operations/monitoring#gc-health); if this node is not the leader (`is_leader = 0`), it does not reclaim for this disk unless a manual run acquires a free lease — check the peer holding leadership. A manual run cannot take a lease that another server holds. Reclamation also needs later rounds by design: an intent in one round, the body delete in a later one — a single manual `SYSTEM CAS GC RUN` will not finish it |
| A dangling-access exception or `CORRUPTED_DATA` on read | Run `clickhouse-disks -C <inspection config> --disk <disk> --query 'cas-fsck --detail'` and check `blobs_missing` and `manifests_missing_or_mismatched` specifically — they are the classes that mean data loss, distinct from `blobs_unreferenced` and `blobs_awaiting_fold`. Those two are common classes of blobs that `GC` usually reclaims later. They do not add up to all unreferenced blobs, and they promise no reclamation | A nonzero `blobs_missing` or `manifests_missing_or_mismatched` count (`status = Failed`, `first_failure_reason = BlobMissing` or `ManifestMissingOrMismatched`) is a real incident: collect the `--detail` output (see [what to collect before filing a bug](/antalya/cas/operations/debugging#filing-a-bug)) before taking any destructive action |
| A query fails with an S3 `NoSuchKey` error (`The specified key does not exist`) on a key under `blobs/`: a blob body is missing from the store | List the failed reads: `SELECT event_time, disk_name, namespace, ref_name, files.name, blob_hash, object_key, query_id FROM system.cas_log WHERE event_type = 'BlobRead' AND reason = 'ObjectAbsent' ORDER BY event_time`. `namespace`, `ref_name` and `files.name` name the table, part and file; `object_key` is the missing key. Each mounted pool writes at most 16 such rows per fixed 60-second window (up to 32 within one minute across a window boundary), so a long list is cut: `CASBlobReadAbsent` counts every failed read and `CASBlobReadAbsentRowsSuppressed` the rows left out. Then run `SYSTEM CAS FSCK <disk>` (see [`SYSTEM CAS FSCK`](/antalya/cas/operations/debugging#sql-fsck)): `blobs_missing` counts suspected missing blobs across the whole pool, not this one. Check `is_partial` and `namespaces_unchecked`, then match the exact `object_key` to a `missing` row of `cas-fsck --detail` before you decide what to restore | The part is unreadable until the data is restored. Removing pool objects by hand or with a bucket lifecycle rule is unsupported (see [what must not run on the bucket](/antalya/cas/bucket-requirements#must-not)); if neither happened, collect what [filing a bug](/antalya/cas/operations/debugging#filing-a-bug) lists first. Change nothing on the pool before that. Then restore the affected table or partitions from a [backup](/antalya/cas/operations/backup). `GC` does not repair a missing body |
| `cas-fsck` exits 1 with `are not deletion intents`, or `intents_malformed` is nonzero | An object under `blob-intents/` has a key or bytes that no build writes | Run `cas-fsck --detail --verify-intents` (for bytes that are not an intent record) and collect the `intent-malformed` rows; see [reading the intent classes](/antalya/cas/operations/debugging#fsck-intent-classes). Do not delete them by hand while `GC` runs |
| `intents_body_gone`, `intents_replaced` or `intents_current` is nonzero (`cas-fsck --verify-intents` only) | Deletion intents of blobs that `GC` is reclaiming or has reclaimed, and intents of blobs still in use, which stay until no part references the blob | Nothing: these are normal and the report stays clean. See [reading the intent classes](/antalya/cas/operations/debugging#fsck-intent-classes) |
| `SYSTEM CAS FSCK` takes about two minutes per failed read and ends with `NETWORK_ERROR` naming a memory error | The query hit its memory limit; the scan retries each read until `cas_request_window_ms` ends | Raise `max_memory_usage` for the query and run it again. See [the memory-limit paragraph](/antalya/cas/operations/debugging#sql-fsck) |
| `checks_failed` is nonzero, and `cas-fsck` exits 1 naming a failed read | A read of an intent or a `HEAD` of its body failed during the scan, or the fold seal `gc/state` names was absent | The scan could not check the intents. Run again; a repeat on the same key points at the store or the credential's rights on `blob-intents/`, and the report is unclean until it passes |
| `blobs_pending_without_intent` is nonzero, and `cas-fsck` exits 1 with `have no deletion intent while their body is present` | A `pending` row of `GC` has lost its intent while its body is still there: `GC` would delete the body without warning a writer | Stop `GC` on every server of the pool before you scan again, and report it with the `cas-fsck --detail` output. Do not recreate the intent by hand |
| `GC` rounds fail with the store's error on a `PUT` or `DELETE` under `blob-intents/` (`RoundFinish` rows with `status = 'Failed'`) | The credential lacks `PUT` with `If-None-Match` or `DELETE` on `blob-intents/`, or the store is read-only. A refused create or delete fails the round | Read `error` of the `RoundFinish` row, grant the right it names (see [rights on `blob-intents/`](/antalya/cas/operations/migration#migrate-generation-4-rights)) and wait for the next round |
| `CASGCUndecodableBlobBody` grows and the log reports a blob body `GC` cannot decode | A body at a blob key is shorter than the pool's blob envelope. `GC` carries its row, creates no intent for it and deletes nothing | Find the key in the log line or in the `BlobHeaderValidate` row of `system.cas_log`. `GC` never reclaims the object; it stays until you remove it. See [a body `GC` cannot decode](/antalya/cas/architecture/garbage-collection#undecodable-body) |
| `SYSTEM CAS GC RUN` on a freshly migrated pool does nothing | Another server of the pool holds the lease, or this node is not the leader | A pool that never ran a GC holds a lease that was never held, and a manual run takes it. If `status` stays `NotLeader`, another node holds the lease, possibly a stale incumbent whose lease has not yet expired: run the command on the leader |
| `legacy_markers` is nonzero on a generation 4 pool | `.meta` marker objects left from an older generation | Harmless. `clickhouse-disks --query 'cas-fsck --fix legacy-markers'` removes them; on a local object storage, a rerun of `clickhouse-disks --query 'cas-migrate-pool'` does |
| `SYSTEM CAS FSCK` or `clickhouse-disks --query 'cas-fsck'` times out on a large pool | The offline tool is bounded by `--timeout` (default 600 s). `SYSTEM CAS FSCK` has no `--timeout`; `KILL QUERY` and `max_execution_time` stop it within a few requests, with no report and no failed-run count. While it runs it holds the lifecycle lock, so `GC STOP`, `GC START`, `FORGET` and a second `FSCK` for the disk wait meanwhile and `KILL QUERY` does not wake them (see [how long it runs](/antalya/cas/operations/debugging#fsck-duration)). A large `roots/` prefix can make the scan slow | Retry the offline tool with `--partial` to see the counts of the phases it finished instead of aborting empty-handed (the command still exits 1), or `--namespace <prefix>` to scope the scan to a subset of namespaces. Both options exist only in the offline tool |
| `SYSTEM CAS DROP POOL MEMBER` returns `status = 'RetirementUnverified'` or a non-empty `warnings` column | The run stopped before its verified mark: a drain step failed, the admin lost its claim, or the farewell could not be confirmed; the owner keeps an unverified tombstone as the resume anchor. Only a claim lost before the drain started rolls the tombstone back, with the warning `the tombstone was rolled back`; nothing was removed then. After `the admin claim was lost during the drain` part of the member's data may be gone: the tombstone stays and the member does not start until a rerun verifies the retirement. A warning `the owner moved on to life N` means the owner was un-retired after this run's tombstone, by a rejoin or by another run's rollback | Rerun the same command only under the [rerun rule](/antalya/cas/operations/migration#rejoin-rerun-rule); it resumes over its own tombstone. A rerun refused as alive or contended waits until GC fences the previous run's slot. That takes at least about one `cas_mount_lease_ttl_ms` plus 5 % plus one `cas_mount_renew_period_ms` (52 s with the defaults), and it has no fixed upper bound. `namespaces_pending_gc` alone is not a reason to rerun |
| `SYSTEM CAS DROP POOL MEMBER` refuses with `alive or contended` although the member is down | The claim trusts no wall clock: `Expired` in `system.cas_pool_members` is not a certificate of death. Only a terminal slot (`Terminated` or `Fenced`) can be claimed, or a member whose `mount` object is absent while `owner` and `epoch` exist; do not delete a `mount` object to make the command succeed. The disk's GC leader fences a stale lease at a round start, after it has watched the lease unchanged for the threshold (52 s at the earliest with the default lease) | Do not rerun by reflex. Read the [rerun rule](/antalya/cas/operations/migration#rejoin-rerun-rule): it resumes only a `Retired` row with `is_retirement_verified = 0`. A `Terminated` or `Fenced` row is a possible new removal. Before you start one, check the identity, that the server is shut down, and that no other removal runs. `SYSTEM CAS GC RUN` on the leader can trigger the fence, but the run that fences must come at least the threshold after the first run that saw the lease |
| The log repeats `CAS GC namespace removal is stuck … cleanup evidence is absent because terminal has not folded` and `CASGCStuckRemovals` grows | A removal turned the namespace's catalog row `Removing` and did not write its terminal record. Four operations remove a namespace: `DROP TABLE`, the source side of a table rename that moves the data, `SYSTEM UNFREEZE` and `SYSTEM CAS DROP POOL MEMBER`. While the row is `Removing`, writes to the table are refused and reads see no data after a restart or a remount, after a retried `DROP`, and on the GC leader after its next GC round; until then a server that kept the table open can still serve it. A server that closes such a table logs `its catalog row is Removing, so this server closes it`; that line alone also follows a table dropped on another server or before a restart, until GC erases its row. The data stays on the store, and the namespace's objects are reclaimed only after its removal completes. The warning starts after 10 GC rounds, a built-in value and not a setting, and repeats every GC round | The remedy depends on the operation, and no tool returns the row to `Live`. `DROP TABLE` in an `Atomic` database: the server retries the drop and logs `Cannot drop table … Will retry later.`; a retry that succeeds finishes the removal, and a warning that persists means the retry keeps failing, so read its error. `DROP TABLE` in an `Ordinary` database: the failed drop re-attaches the table under its name, and running `DROP TABLE` again finishes the removal. `SYSTEM CAS DROP POOL MEMBER`: rerunning it under the [rerun rule](/antalya/cas/operations/migration#rejoin-rerun-rule) finishes the removal. A table rename that moved the data (the log has `RENAME TABLE move was only partially applied`): the table stays attached under its old name, its parts are already in the new name's namespace, and no statement finishes the removal and keeps those parts reachable. A retried `RENAME TABLE` is refused with `DIRECTORY_ALREADY_EXISTS`; a retried rename from an `Ordinary` to an `Atomic` database targets a new uuid, completes with an empty table and leaves the moved parts in a namespace no table references. Do not retry the rename or drop the table; [file a bug](/antalya/cas/operations/debugging#filing-a-bug). `SYSTEM UNFREEZE WITH NAME`: a rerun finishes the removal only while another namespace under that backup name still has a part. Once every namespace left under it is `Removing`, the backup directory reads as absent and the rerun does nothing; no statement finishes the removal then, so file a bug |
| Writes to a table fail with `a removal write may still land` after a `DROP TABLE` failed | The `DROP` sent its `Live -> Removing` catalog write and failed before it learned whether that write applied. The write can still land, so the table stays closed for writes until the `DROP` is retried, even while its catalog row reads `Live`. The server logs `the outcome of its Live -> Removing catalog write is unknown` | Retry the `DROP TABLE`; a retry that succeeds finishes the removal. If the retry fails with the same error, restart the server, then retry the `DROP TABLE`. A restart reopens the table for writes but does not cancel the removal write; see [removal](/antalya/cas/architecture/namespaces#removal) |
| `clickhouse-disks --query 'cas-migrate-pool'` refuses with `changed during the migration` or `moved during the migration` | A server of the pool renewed its mount slot or its GC lease while the tool ran | Stop the server the message names and run the tool again; see [the refusals](/antalya/cas/operations/migration#migrate-generation-4-refusals) |
| `clickhouse-disks --query 'cas-migrate-pool'` refuses with `identities are not comparable`, `leaves no room for blob intent keys` or `cannot serve as a blob identity` | The disk's token dialect differs from the pool's, the pool prefix is too long, or the store's tokens cannot name a body | See [the refusals](/antalya/cas/operations/migration#migrate-generation-4-refusals) |
| `clickhouse-disks --query 'cas-migrate-pool'` fails with `could not be confirmed` | An intent create got no usable answer; the tool wrote nothing after the intents | Run the tool again |
| `cas-migrate-pool`, a writable mount or pool creation fails with `CasProbe: ...` and `grant ... on '<pool>/blob-intents/'` | The credential lacks a right under `blob-intents/` that writers or `GC` need | Grant the named right; see [deletion intents](/antalya/cas/bucket-requirements#deletion-intents). The delete check covers an unconditional delete of one object, not the batch-delete call |
| A server or tool refuses a pool with `pool is at reader generation <n>, this build needs 4` or `reads only generation 4` | The pool was not migrated yet | Inspect it with the older build's tools, or migrate it: stop every server, then run the command the message prints, with your configuration file and disk name |
| A server refuses to start with `owned by a different server` | The owner object binds the `server_root_id` to another `server_uuid`: the local uuid file was regenerated, or two servers share one `cas_server_root_id` | Restore the uuid file (keep it on a persistent volume); or start this server under a new `cas_server_root_id`. To reclaim the old id's data once its owning server is permanently gone, decommission it with `SYSTEM CAS DROP POOL MEMBER` from a surviving member, once its slot is `terminated` or `fenced`; the two steps are independent, and in a single-member pool starting under the new id comes first, because a hard-killed old id is fenced only by a running GC leader |
| A `CAS` disk refuses to open with `contains '/'` | Its `cas_server_root_id` contains `/`, directly or through a macro; such ids are refused, including ids that already own their owner object in the pool | Configure a new `cas_server_root_id` without `/` and restart; see [recreating a member whose id contains `/`](/antalya/cas/operations/migration#recreate-id-with-slash) |
| A server fails to start with `decommission is not finished`, `previous life remains`, `still running`, `kept changing`, `no server uuid` or `cannot rejoin` | Its `server_root_id` was decommissioned and the rejoin cannot proceed: the retirement is unverified or not drained, a run still holds the slot, concurrent writers kept changing the owner or slot, the process has no server uuid, or the id cannot be rejoined | See [bringing a member back](/antalya/cas/operations/migration#rejoin) |
| `system.cas_disks.state = 'IdentityLost'` after a remount, with `the owner moved from life N to life M` in the log | A rejoin or a decommission rollback rewrote the owner while this process was fenced; it cannot resume under a life it did not start under | Restart the server; it starts under the current life |
| `system.cas_disks.state = 'IdentityLost'` after a remount, with `was decommissioned while this process was fenced` in the log | `SYSTEM CAS DROP POOL MEMBER` retired this `server_root_id` while the process was paused or cut off from the store. The process writes nothing more | Stop the server. Do not rely on a refusal to keep the identity offline: after a verified retirement, a restart can rejoin the pool empty under the same id. Before you restart, decide whether an empty rejoin is what you want; to bring the member back, see [bringing a member back](/antalya/cas/operations/migration#rejoin) |
| Writes or `ALTER`s on a `CAS` disk fail with a `READONLY`-class error | The disk's metadata storage rejects every mutating entry point; this is deliberate for a disk opened with `<readonly>true</readonly>`, used by every offline `clickhouse-disks` tool | Confirm whether the disk was intentionally configured read-only (the offline inspection tools `cas-fsck`, `cas-gc-dryrun` and `cas-inspect` and `cas-drop-member` use a read-only disk; `cas-migrate-pool` needs writes); a production disk serving writes must not carry `<readonly>true</readonly>` |
| A table stays unavailable after a transient network error during startup | The server has no retry for a failed table load job: a transient S3 `NETWORK_ERROR` during `CAS` ref-table startup recovery can leave the job permanently `FAILED` | Restart the server, or issue a fresh load for the table; this is a one-shot job design, not a `CAS`-specific bug |
| A table that does not use a `CAS` disk fails to load, reporting an underlying `NETWORK_ERROR` with `content-addressed disk '<name>' -- mount lease not held` | The orphaned-parts check probed an extra `CAS` disk that had no mount lease (see [tables with another storage policy](/antalya/cas/configuration#orphaned-parts-search)) | Restart ClickHouse after the `CAS` disk is available again. For future loads, set `search_orphaned_parts_disks = 'local'` on the table if the `CAS` disk is backed by remote object storage, or `'none'` if it is backed by local object storage |
| A mounted pool directory was removed or renamed out of band | Renewal observes an absent, foreign, successor, or otherwise conflicting mount body and terminates the keeper with a typed fail-closed exception; the runtime closes the local write fence and requests remount rather than adopting the body | Never remove or rename a live pool's storage path. To remove a member, use [`SYSTEM CAS DROP POOL MEMBER`](/antalya/cas/operations/migration#decommission) instead of raw filesystem operations; collect the `MountLeaseRenew` row's `reason` (`ObjectAbsent` for an absent body; `HolderForeign`, `HolderEpochNewer`, `SlotFenced` or `SlotStateUncertain` for a conflicting one) and the `MountRemount` rows that follow; the step that failed is the prefix of their `error` |
| Stale-looking part metadata after an out-of-band change to the pool | The part-folder view cache may be serving a retained (not re-validated) view | Set the disk-level `cas_part_folder_cache_bytes = 0` to disable view retention and `cas_manifest_decode_cache_bytes = 0` to make every manifest read fetch the body, then run `fsck`; both are diagnostic kill switches, not steady-state settings |
| A wide merge (many thousands of columns) fails with a port-exhaustion error from the network layer | Each column in a wide part can cost a separate object-store operation in one merge, and a very wide part can issue on the order of the column count in requests, exhausting local ephemeral TCP ports under load | Reduce concurrent merge parallelism on that table, or increase the host's ephemeral port range; this is a general high-fan-out-merge limit, not specific to content addressing |

## Dropped tables waiting for cleanup {#dropped-tables-waiting}

A dropped table stays in state `Removing` until GC dismantles it. Ask for the count and the age:

```sql
SELECT disk_name, statistics_time, namespaces_removing, namespaces_stuck_removing, namespaces_removing_oldest_age_rounds
FROM system.cas_gc;
```

- `namespaces_removing` is how many dropped tables wait.
- `namespaces_removing_oldest_age_rounds` is how many GC rounds the oldest one has waited. It is in rounds, not seconds.
- `namespaces_stuck_removing` is how many of them wait for 10 rounds (a built-in value, not a setting) or more and have no cleanup evidence yet. The GC leader logs `CAS GC namespace removal is stuck` for each, starting one planning pass after the count includes it.
- A value is `NULL` when it is unknown: no statistics yet, no namespace in `Removing`, or a drop whose round is unknown.
- `namespaces_stuck_removing` above 0 with a `NULL` age is possible. A table dropped before the first GC round existed has no drop round, so its age is unknown, but it is still counted as stuck.

The values are those of the last GC round that wrote statistics. They freeze while GC is stopped on every server, so an age that does not grow can mean a stopped GC. Check `state` in `system.cas_gc` first.

Prometheus: `ClickHouseAsyncMetrics_CASPoolNamespacesRemoving_<disk>`, `..._CASPoolNamespacesStuckRemoving_<disk>` and `..._CASPoolNamespacesRemovingOldestAgeRounds_<disk>`. For a row that stays `Removing`, see the stuck removal row in the table above.

### The backlog grows while the age stays small {#dropped-tables-growing}

`namespaces_removing` rises (tile `Drops`, rule `CasNamespaceBacklogGrowing`) while `namespaces_removing_oldest_age_rounds` stays at 1 to 3.

GC erases the catalog row of a dropped table in the round after the one that sealed its cleanup evidence: see [what `GC` does with a `Removing` namespace](/antalya/cas/architecture/namespaces#gc-and-removal). When every round erases what the previous one sealed, the count is about the number of tables dropped during two rounds. It grows with the drop rate and with the round length, and the age does not move. A round is the round length plus `cas_gc_interval_sec`, so an age of 2 can be minutes.

**Will it catch up?** Compare three figures.

Round length and tables erased between good rounds. GC erases finished removals at the start of every attempt, before it decides to fold, so a deferred (`TooFewChanges`) or failed attempt can erase rows too. The query sums `removing_rows_erased` over every `ReconcileNamespaceCatalog` row up to each good folding round, and leaves out `SYSTEM CAS GC REBUILD` rounds, whose length is not that of an ordinary round. The leader writes these rows and the leader can move: on a cluster read `clusterAllReplicas('<cluster>', system.cas_gc_log)` instead of `system.cas_gc_log`.

```sql
SELECT r.finished AS finished,
       r.gc_round_number AS gc_round_number,
       r.round_s AS round_s,
       sum(e.erased) AS tables_erased
FROM
(
    SELECT disk_name, event_time_microseconds AS t, phase_metrics['removing_rows_erased'] AS erased
    FROM system.cas_gc_log
    WHERE disk_name = 'cas' AND event_time > now() - INTERVAL 2 HOUR
      AND event_type = 'PhaseFinish' AND phase = 'ReconcileNamespaceCatalog'
) AS e
ASOF JOIN
(
    SELECT disk_name, event_time_microseconds AS finished, gc_round_number, round(duration_microseconds / 1e6, 1) AS round_s
    FROM system.cas_gc_log
    WHERE disk_name = 'cas' AND event_time > now() - INTERVAL 2 HOUR
      AND event_type = 'RoundFinish' AND status = 'Ok' AND trigger != 'Rebuild'
) AS r
ON e.disk_name = r.disk_name AND e.t <= r.finished
GROUP BY finished, gc_round_number, round_s
ORDER BY finished DESC
LIMIT 20;
```

Tables dropped per minute, an estimate. Run it on every server that receives drops. Each replica's table is its own namespace, so a drop on every replica counts once per replica. The query also counts tables on other disks, and misses the other operations that remove a namespace:

```sql
SELECT toStartOfMinute(event_time) AS minute, count() AS drops
FROM system.query_log
WHERE type = 'QueryFinish' AND query ILIKE 'DROP TABLE%' AND event_time > now() - INTERVAL 2 HOUR
GROUP BY minute
ORDER BY minute;
```

Drops per round is drops per minute times the minutes between two good rounds: the difference of `finished` between consecutive rows. It includes `cas_gc_interval_sec` and any deferred attempts between them, not `round_s` alone. Read the two together:

- `tables_erased` is close to the drops of the previous round: GC keeps up. The backlog is bounded, follows the round length, and falls to 0 about two rounds after the last drop. To shrink it, shorten the rounds: the panel `Phase time and object-store requests over the range` on the SQL GC dashboard shows which phase grew.
- `tables_erased` is lower than the drops of a round, round after round: the backlog grows until the drops slow down.
- `tables_erased` stays 0 for several rounds while the count grows: check `state` in `system.cas_gc` (`CasGcStopped`) and `namespaces_stuck_removing`, then the stuck removal row of the table above.

## Many departed pool members {#many-departed-members}

**What you see:** `GC` rounds get longer without more data, the `CheckMountLeases` phase grows, and `system.cas_pool_members` lists many members that are not your servers now, such as replicas named after pods that no longer exist. `CasMountsFencedByGC` fires each time `GC` fences one of them.

**How to see it.** Count the slots by state. Prometheus cannot: it shows `Live` and `Fenced` only, and a `Terminated` member appears in neither.

```sql
SELECT disk_name, state, count() AS members
FROM system.cas_pool_members
GROUP BY disk_name, state
ORDER BY disk_name, state;
```

The SQL overview dashboard has this as `Pool members by state`. To see what the members cost, read the phase time of `CheckMountLeases` and the slots it classified:

```sql
SELECT toStartOfHour(event_time) AS hour,
       round(avg(duration_microseconds) / 1e6, 2) AS check_mount_leases_s,
       round(avg(phase_metrics['mounts_live'])) AS live,
       round(avg(phase_metrics['mounts_released'])) AS released,
       round(avg(phase_metrics['mounts_already_fenced'])) AS already_fenced
FROM system.cas_gc_log
WHERE event_type = 'PhaseFinish' AND phase = 'CheckMountLeases' AND event_time > now() - INTERVAL 1 DAY
GROUP BY hour
ORDER BY hour;
```

**Why `GC` slows.** Each round reads every slot of the pool: one `GET` per slot, one after another, for `Terminated` and `Fenced` slots too. The phase takes roughly the number of slots times the latency of one `GET`.

**What to do.** Stop adding members. A `cas_server_root_id` macro that changes with every new pod or host adds one slot each time. Use an identity that survives the restart and keep the `uuid` file on a persistent volume, so a restarted server reclaims its own slot.

`SYSTEM CAS DROP POOL MEMBER` does not make the rounds shorter: a retired member keeps its mount slot, and `GC` still reads it every round. The command retires a member for good and discards its data, the tables it owned included. Use it only for that, after the checks in [bad state C](/antalya/cas/operations/health#member-gone).

## `INSERT` fails with `TOO_MANY_PARTS` or is delayed {#inserts-too-many-parts}

**What you see:** clients get code 252 (`TOO_MANY_PARTS`). The event `RejectedInserts` rises; it counts every rejection of every MergeTree table on the server. The panels `Delayed and rejected INSERTs per second` and `Most parts in one partition` show it. The rule is `CasInsertsRejected`.

**How to check.** First read the message: it names the limit.

```sql
SELECT event_time, query_id, exception
FROM system.query_log
WHERE exception_code = 252 AND event_time > now() - INTERVAL 1 HOUR
ORDER BY event_time DESC
LIMIT 10;
```

| Message starts with | Limit |
|---|---|
| `Too many parts (N with average size of ...) in table` | Active parts in the largest partition of the table: `parts_to_throw_insert`. `DelayedInserts` (from `parts_to_delay_insert`) can rise first, but a fast burst can be rejected without a delay. Neither applies while the average part size of that partition is above a nonzero `max_avg_part_size_for_too_many_parts`; zero disables that exemption |
| `Too many parts (N) in all partitions in total` | `max_parts_in_total` |
| `Too many inactive parts` | `inactive_parts_to_throw_insert`: outdated parts are not removed fast enough |
| `Too many dead blobs in queue` | Blobs waiting for cleanup on the disks of the table |
| `Too many partitions for single INSERT block` | `max_partitions_per_insert_block`: one block spans too many partitions |

For the active-parts limit, find the partitions with the most parts. The limit counts the largest partition of the table, whichever partition the `INSERT` writes to:

```sql
SELECT database, table, partition, count() AS parts, round(avg(rows)) AS avg_rows, round(avg(bytes_on_disk)) AS avg_bytes
FROM system.parts
WHERE active
GROUP BY database, table, partition
ORDER BY parts DESC
LIMIT 10;
```

The limits are the table settings `parts_to_delay_insert` and `parts_to_throw_insert`. A non-zero query or profile setting of the same name overrides them. Read the table values from the table: `system.tables.engine_full` or `SHOW CREATE TABLE`. `system.merge_tree_settings` shows the server default, not the table value.

**Why it hits a `CAS` disk.** Every `INSERT` block makes one part per partition it touches (none if `optimize_on_insert` leaves the block empty), and every part has a manifest in the bucket. Small files are stored inside it. Each part also adds ref-log records that a `GC` round folds. With many tiny `INSERT`s the parts, manifests, inline files and ref-log objects grow, merges fall behind, and `GC` work grows with them. See the panels `Manifests: count and mean size`, `Inline stock: bytes and files`, `Ref-log objects` and `Length of last good round (leader)` on the GC dashboard.

**What to do.**

- Make fewer, larger `INSERT`s: batch on the client, or use `async_insert`.
- Cut the object count of a small part: see [one object per small part](/antalya/cas/tuning#one-object-per-part).
- Raising `parts_to_throw_insert` only moves the failure later while merges stay behind.
- A pool with hot data and a high change rate is a poor fit: see the table in the [overview](/antalya/cas).

## Stored bytes stay high after merges or mutations {#outdated-parts-hold-bytes}

**What you see:** `Live data` and the bucket stay several times the active size of the tables for minutes after a merge or a mutation, then drop in steps.

**Why.** The figure counts everything a manifest references, including outdated parts that are not removed yet. A merge or a mutation leaves its source parts until `old_parts_lifetime` (default 8 minutes) has passed, and the server removes them in batches. Their blobs become garbage after that, and a `GC` round reclaims them later. A mutation that rewrites the whole table, run often, can keep another copy referenced each time; files whose content does not change reuse their blobs and add no bytes.

**How to check.** Bytes held by outdated parts, per table. These are logical part sizes, not stored bytes: a blob shared between parts or tables is stored once, and part sizes leave out blob headers. Use them to find the tables, not to compute the bucket size.

```sql
SELECT database, table,
       sumIf(bytes_on_disk, active) AS active_bytes,
       sumIf(bytes_on_disk, NOT active) AS outdated_bytes,
       minIf(remove_time, NOT active) AS oldest_outdated_since
FROM system.parts
GROUP BY database, table
ORDER BY outdated_bytes DESC
LIMIT 10;
```

Mutations still running: `SELECT database, table, mutation_id, command, parts_to_do FROM system.mutations WHERE NOT is_done`.

**What to do.** Wait for `old_parts_lifetime` plus one removal batch and a few `GC` rounds, then measure with `SYSTEM CAS FSCK`. Run full-table mutations less often. Do not read the figure as a leak before that.

## Messages that look like errors but are normal {#normal-noise}

A healthy pool shows the lines below in `system.errors`, `system.cas_log` and the server log. Check the last column before you act.

| You see | Why it is normal | When it is NOT normal |
|---|---|---|
| `system.errors`: `NO_REPLICA_HAS_PART`, `last_error_message` = `Source <host> did not prove it still holds the manifest it offered for part <part> by relink; the relink is abandoned and the fetch will be retried later`. Same text in the log at `Information` level | A replica tried to fetch a part by relink, and the source could not confirm it. The queue retries the fetch later. The row for this case in the table above has the details | The same part keeps failing and never arrives, or `CASRelinkConfirmRefused*` rises on the source on every try |
| `system.cas_log`: `event_type = 'BuildAbort'`, `status = 'Ok'`, empty `reason`, `thread_name = 'Fetch'`, at the same second as the line above | The part write that the abandoned fetch had started ended without publishing. `reason = 'NamespaceRemoved'` means the table was dropped meanwhile | `status` other than `Ok`. Or `BuildAbort` rows from `INSERT` threads that do not stop, while the same inserts fail for the client |
| Log, `Warning`, line starting `CAS gc:`: `slow or failed blob delete requests lowered the request ceiling` | A blob delete request was slow or failed with a retryable error, so `GC` sends smaller requests for a while. See [delete requests](/antalya/cas/configuration#gc-blob-delete-request-size) | `phase_metrics['delete_blob_keys_per_chunk']` in `system.cas_gc_log`, on `PhaseFinish` rows of the `DeleteScheduledBlobs` phase with `phase_metrics['delete_chunks'] > 0` (idle rounds publish `0`), stays at `1` or far below `cas_gc_blob_delete_initial_chunk_keys` round after round, or `blob_delete_failures` in `system.cas_gc_log` is above `0` |
| `last_error_message` of an S3 error ends with `This error is expected for S3 disk.` | The pool asked for a key that may be absent: an `If-Match` write of a deleted key, or a read of a key that is not there yet. The store's `404` is an answer, not a fault | The operation and the S3 error kind before the suffix are not a missing key or a failed precondition that the pool asked about. Inside a delete or a multipart upload the suffix marks the whole call, so a timeout, a `5xx` or `NoSuchBucket` there carries it too and is a real store failure. Also when the error is `404` and the message ends with `This error happened for S3 disk.`: read the error kind. `NoSuchKey` means a key the pool needs is missing. `NoSuchBucket` means a wrong bucket or endpoint. A `404` without an error document, such as the answer to a `HEAD`, does not say which: check the operation and the store logs. A declared missing key covers only a `404` whose parsed code is `NoSuchKey` |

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
| `is UNCERTAIN`, `was not sent` or `was refused` (a part manifest upload, not a ref-log transaction), or no phrase in an error of the `CAS` commit | The manifest upload gave up, or the error came before any ref-log write (lost mount lease, `did not converge after 100 decisions`). No ref-log transaction was acknowledged, so the part cannot appear from this write alone | Does not duplicate this transaction. See the deduplication note below |
| `CLOSED by a successor's tombstone` | A successor's tombstone occupies the slot this writer epoch needed, so the transaction was conclusively rejected and never acknowledged (`INVALID_STATE`) | Safe: the write cannot take effect later. The append lane resumes only under a later epoch |
| `outcome is unknown` | A request may have been sent and nothing settled its result. The append lane stays wedged until the same key resolves, unless the resolution finds a foreign object, which faults the lane and schedules a remount. | May duplicate: this write may still take effect. For a blocked write, "it" is the earlier write, which may be this client's own earlier attempt; the blocked write itself was not attempted |
| `is durable but was not acknowledged` | It landed (named as `txn <epoch>-<seq>`), then the install was refused: the install admission (which rechecks the mount fence) failed after the create, or the table changed before installation. The next ref-log recovery installs it | May duplicate: the write may still take effect. What a promoted part becomes at a restart before part cleanup drops the ref depends on the engine; see below |
| `is durable but was not acknowledged` together with `the part is never published` | The same failure, at the precommit step of an `INSERT`. Recovery installs the precommit binding, which is later removed; the part never appears | The rows do not appear. See the deduplication note below before you resubmit |

Scope: an `INSERT` that writes several parts (several partitions, or more rows than one block) commits one part at a time. Earlier parts stay
committed; a failed statement does not roll them back. None of these phrases proves that re-running
the whole query is duplicate-free. Treat an error that matches no row as an unknown outcome.

For an `INSERT` in the last two rows, the part is rolled back in memory, so a `SELECT` right after
the error does not show its rows. If a promotion landed and the server restarts before part
cleanup drops the ref, the engine decides what the part becomes. `MergeTree` loads it as active,
and its rows appear. `ReplicatedMergeTree` makes the part durable before registering it in Keeper
(the part is renamed before the `Keeper` transaction), so the part has no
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

Start with the `MountLeaseRenew` timeline described in
[debugging](/antalya/cas/operations/debugging#trace-renewal-remount), then follow the matching case:

1. **Recovered blip.** A single `status = 'Ok'` row with `reason` of `OutcomeReadBack` or
   `AttemptRetried`;
   `CASMountLeasesLost` and `CASMountRemountsFailed` stay flat and no `MountRemount` row follows. No
   intervention is needed unless the rate is sustained; investigate backend throttling/latency before
   the blips consume the lease budget.
2. **External lease-safety exhaustion.** Only a bounded renewal ends this way: the startup re-anchor,
   the remount re-anchor, or the background renewal of a pool opened for decommission. A mount's own
   background renewal keeps retrying; a long outage shows as
   `state = 'WritesPaused'` in `system.cas_disks`, with a `state_detail` that says the remaining mount lease is
   too short for a write, and resumes under the same `writer_epoch`. The failed row has
   `reason = 'LeaseDeadlineExceeded'` and `CASMountRenewalDeadlineExceeded` rises. The
   runtime refused to claim authority beyond the last confirmed lease. Check object-store latency and
   BOOTTIME/suspend history. At startup the disk does not start; during a remount the remount loop
   retries. `reason = 'RequestDeadlineExceeded'` is the sibling case for the same bounded renewals:
   the configured request window (`cas_request_window_ms`, default 120 s) exhausted first rather than the lease's own safety margin.
3. **Cancellation.** `reason = 'ServerStopping'` after a request of the current engine call was sent
   is terminal and suppresses a clean farewell because the request may still land; so is cancellation
   while the reads after a refused precondition repeat. Cancellation before any request, or between two
   calls of the background renewal after a refusal, remains `Active` and emits no failed aggregate row;
   during graceful shutdown that is the expected clean-release path while the lease has room for the
   farewell. During a pause it has none: the slot is left for observation.
4. **Confirmed conflict.** `status = 'Conflict'` means exact resolution found another body;
   inspect `reason`, `server_root_id`, `writer_epoch`, `lease_renewal_number` and
   `lease_write_id`. Same-epoch advances, GC-fenced bodies, successor epochs and foreign holders all
   remain fail closed. Do not delete or rewrite the
   mount key by hand.
5. **Fence or lifecycle loss.** `reason = 'FenceLost'` means another local loss,
   remount park request, or terminal lifecycle closed admission while the operation was active. A
   parked result reuses the already-requested recovery generation and must not double-count
   `CASMountLeasesLost`. `reason = 'OutcomeUnresolved'` is a related but distinct case: every attempt
   stayed ambiguous and the operation gave up without ever settling one way or the other.
6. **Whole-chain remount failure.** Read the following `MountRemount` row. Its
   `remount_number` and `error`, which starts with the step, identify the failed owner/catalog/epoch/claim/install/quiescence/fence step.
   The current protocol retries the whole chain with bounded backoff; it does not preserve per-step
   progress. Repeated failure at the same step is the actionable signal.

The default-level log policy is intentionally bounded: one warning on the first transition to retry,
then one recovery info or terminal fence warning, plus one final line per whole-chain remount attempt.
Use `system.cas_log` and counter deltas to reconstruct the incident; `DEBUG` contains individual
physical retries when that extra transport detail is necessary.

## Stopping CAS work {#stopping-cas-work}

A query that is killed with `KILL QUERY` or hits its time limit stops `CAS` work only where stopping leaves the state a storage failure there would leave:

- A retry after a failed request. The retry is not sent. When a read or a blob upload failed before the stop, the query fails with that request's error, or with a retry-later `NETWORK_ERROR` (210) that names a credential refusal, not with the stop's own error. That request's error can itself be `TIMEOUT_EXCEEDED` (159), when the failed attempt timed out. When a metadata write failed before the stop, the query fails with a retry-later `NETWORK_ERROR` (210) that says the write is unresolved and what a read of the key found; it does not carry the store's error. A metadata write that the store refused, with no earlier attempt left unanswered, keeps the store's error. When such a write was refused for its credentials and the stop cancels its resend with fresh credentials, it fails with a retry-later `NETWORK_ERROR` (210) that names the refusal. When the request fails after the stop, the S3 client reports the stop itself (see below). The pause before a retry notices the stop within 200 ms. A pause inside cleanup that the operation owes after a send runs to its end, and the request is sent once more unless the mount fence, the mount lease or a deadline stops it; if that attempt fails after the stop, it is not retried.
- The next step of work that `CAS` can resume later: the catalog cleanup of a manual `SYSTEM CAS GC RUN`, the drain of `SYSTEM CAS DROP POOL MEMBER`, and the upload of a blob body the writer has to publish, because the store does not hold the blob or holds one the writer cannot reuse. The query fails with `QUERY_WAS_CANCELLED` or `TIMEOUT_EXCEEDED`. When an earlier upload attempt of the same blob failed, the check before the next upload fails the query with that attempt's error instead. The drain checks the stop before each of the member's namespaces, before the listing of its manifests and after each page of that listing arrives, before each group of its manifests and before each key it deletes. A `SYSTEM CAS DROP POOL MEMBER` stopped after its drain began leaves the member `Retired` and unverified. Check the [rerun rule](/antalya/cas/operations/migration#rejoin-rerun-rule) before you run it again. Stopped before that, it can leave the member as it was.

Everywhere else the `CAS` requests of a stopped query run as on a plain S3 disk, except the upload of a part that is being built (see below). This covers the first attempt of every other request, a new decision after another writer won a race before the stop, waits for other callers, cleanup after a failed write, transaction rollback, dropping a table or a temporary table, and `SYSTEM CAS FORGET`.

The scan of `SYSTEM CAS FSCK` checks the query between requests, but not inside a catalog read, so `KILL QUERY` and `max_execution_time` end it with `QUERY_WAS_CANCELLED` or `TIMEOUT_EXCEEDED` within a few requests. A stopped scan publishes no report and is not a failed run. Statements waiting for the disk's lifecycle lock behind it cannot be killed.

The S3 client reports a stopped query's error in place of any failed answer from the store, as on a plain S3 disk. This includes an expected answer of a healthy store, such as `404` for a key that does not exist. So the query can still fail with `QUERY_WAS_CANCELLED` or `TIMEOUT_EXCEEDED` when the store answers with an error after the stop. A bulk delete that the store answers successfully, with an error for one of its keys, keeps that key's error. Writes of several queries to one table's metadata can be sent together by one of them. When that query is stopped, such a failed answer can fail the other queries' writes in the same request too.

A metadata write that loses a race to another writer after the stop fails the query with `ABORTED` (236) and a message that says "conflict": the S3 client reports the stop in place of the store's refusal, and a read of the key shows the other writer's object. A write that lost its race before the stop reads the key again before its next attempt. When that read fails after the stop, the query fails with the read's error, which the S3 client reports as `QUERY_WAS_CANCELLED` or `TIMEOUT_EXCEEDED`. The exception is a write decided on the server's cached copy of the key: that read settles its refusal, and the query fails with `ABORTED` (236) and "conflict".

Two background owners stop `CAS` work at its next step, with their own error:

- `SYSTEM CAS GC STOP`, for the catalog drain that a scheduled `GC` round runs before its fold.
- Server shutdown, for the namespace removal of an `Atomic` table. The removal is requeued and finishes after the restart.

A `GC` round that `SYSTEM CAS GC STOP` ends is recorded in `system.cas_gc_log` with `status = 'Cancelled'`. A manual round whose query is killed or timed out is recorded the same way when it ends with `QUERY_WAS_CANCELLED`, or with one of the transient errors `S3_ERROR`, `NETWORK_ERROR`, `SOCKET_TIMEOUT`, `TIMEOUT_EXCEEDED`, `ABORTED` or `MEMORY_LIMIT_EXCEEDED`. It is recorded as `Failed` when it ends with any other error, for example `READONLY`. A stop that comes after the round's last check leaves the round's own status.

A stop also ends the upload of a part that is being built:

- The `INSERT` ends with `QUERY_WAS_CANCELLED` after `KILL QUERY`, or with `TIMEOUT_EXCEEDED` when it reaches
  `max_execution_time` with `timeout_overflow_mode = 'throw'`. Parts committed before the stop stay, and the
  outcome of the part in flight is unknown. Reconcile first, as in
  [what to do with a failed insert](/antalya/cas/operations/health#failed-insert).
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

## Attach a detached part whose name has a prefix {#attach-prefixed-detached-part}

The server detaches a part it does not trust under a prefixed name such as `broken_all_0_0_0_2` or `covered-by-broken_all_0_0_0`.
`ALTER TABLE ... ATTACH PART ... FROM` attaches a part from such a directory while the server runs:

```sql
ALTER TABLE db.t ATTACH PART '<part name>' FROM '<directory in detached>';
```

The first argument is the part name without the prefix, the second is the directory under `detached/`.

This section covers one cause: `CHECK TABLE` reported `file <projection>_<n>.tmp_proj not in manifest` (code 107) for a part whose projection was rebuilt, and on a `ReplicatedMergeTree` table detached it. The rows of such a part are intact. For any other reason a `broken_` part may hold damaged data: do not attach it by this recipe.

Before you attach:

- With several replicas, wait: the replica fetches the part again by itself. Check `system.replication_queue`. Attaching by hand next to a pending fetch duplicates rows.
- List the candidates: `SELECT name, reason FROM system.detached_parts WHERE database = 'db' AND table = 't'`, and the active parts in `system.parts`.
- Attach the `broken_` part. It is the newest version of its block range. A `covered-by-broken_` part is an older version of the same range, or of a part of it: it lacks later mutations, so rows deleted or updated since then come back.
- Do not attach two parts whose block ranges overlap, or a part whose range overlaps an active part: the rows are duplicated.

Then, in this order:

1. Attach the part and check that it is active in `system.parts` and gone from `system.detached_parts`. On a `ReplicatedMergeTree` table a part that duplicates existing data is not attached and stays in `detached/`.
2. Rewrite the part: `OPTIMIZE TABLE db.t FINAL SETTINGS alter_sync = 2`. Attaching does not change the part's manifest, so the attached part still fails the check. Check that the active part has a new name.
3. Only now run `CHECK TABLE`. On a `ReplicatedMergeTree` table an earlier `CHECK TABLE` detaches the part again; with a single replica the lost range is then replaced by an empty part. On a `MergeTree` table `CHECK TABLE` only reports the error.
