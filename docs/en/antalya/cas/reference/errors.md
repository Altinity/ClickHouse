---
description: 'Error and log messages of content-addressed storage (CAS), as the server prints them, with the error code, the meaning in one line, and a link to the fix.'
sidebar_label: 'Error messages'
sidebar_position: 3
slug: /antalya/cas/reference/errors
title: 'CAS error messages'
doc_type: 'reference'
---

# CAS error messages {#cas-error-messages}

Paste a distinctive phrase of the message into the page search: most rows give a phrase from the middle of the message, because the start names a pool, a table or a number. Every row gives the text as the server prints it, the error code, what it means and where the fix is. Symptoms without a message are in [troubleshooting](/antalya/cas/operations/troubleshooting#symptom-index).

`...` stands for text that changes (names, numbers, a cause). Terms are in the [glossary](/antalya/cas/how-it-works#glossary).

| Messages about | Section |
|---|---|
| The mount lease: reads or writes refused | [Lease and admission](#lease-and-admission) |
| A write whose outcome may be unknown | [Commit outcome](#commit-outcome) |
| A table being dropped or renamed | [Table removal](#table-removal) |
| A server that does not start, or a member that left | [Server identity and members](#identity-and-members) |
| Pool format | [Pool format](#pool-format) |
| A disk setting that stops the server or the disk at start | [Disk settings](#disk-settings) |
| Fetch between replicas | [Replication](#replication) |
| `cas-fsck` and `GC` | [Check tool and GC](#fsck-and-gc) |
| `MergeTree` limits that `CAS` workloads hit | [Limits](#limits) |
| Bucket probe, pool conversion | [Messages with their own page](#own-page) |

## Lease and admission {#lease-and-admission}

Code 210 `NETWORK_ERROR` unless stated. The refusal is a state, not damage: the server refuses until the lease is confirmed again. See [bad state A](/antalya/cas/operations/health#writes-paused).

**If the message also holds a phrase of [commit outcome](#commit-outcome)** (`is durable but was not acknowledged`, `outcome is unknown`, `this write was not attempted`), that phrase decides, and the rows below do not apply.

The advice about rows is for a plain `MergeTree` table. `ReplicatedMergeTree`: [the replicated case](/antalya/cas/operations/health#failed-insert-replicated).

| Message contains | Meaning | Fix |
|---|---|---|
| `refused until the mount lease renewal is confirmed` | The lease has too little time left, so reads and writes of the disk are refused. Refused before a request was sent, unless the message also has a commit phrase | A failed `INSERT`: rows: no. Retry when `state` is `Live`; deduplicating table: Reconcile. [Failed insert](/antalya/cas/operations/health#failed-insert-mergetree). [Writes paused](/antalya/cas/operations/health#writes-paused) |
| `lost or re-armed its lease` | The mount lost its lease or restarted its mount, or the table was reopened. Refusals continue while the disk is not `Live` | Wait for `Live` in `system.cas_disks`. [Writes paused](/antalya/cas/operations/health#writes-paused) |
| `this table's runtime was detached` | The table was closed on this server while the statement ran | Retry the statement or reopen the table |
| `was not sent: the mount lease has too little time left, so writes are paused` | The upload of a part manifest was refused before any request | Rows: no. Retry. [Failed insert](/antalya/cas/operations/health#failed-insert-mergetree) |
| `was not sent: the request window ran out before the first attempt` | The same, but `cas_request_window_ms` ended first | Rows: no. Retry. [Failed insert](/antalya/cas/operations/health#failed-insert-mergetree) |
| `no lease budget` | A read of a pool object was refused for lack of lease time | Retry after the renewal |
| `mount fence tripped` | The server lost its write right during the request | Wait for `Live`. [Writes paused](/antalya/cas/operations/health#writes-paused) |
| `TRANSIENT unavailability, not damage` | Suffix of the refusals above | None |
| `mount lease not held; backing may be temporarily unreachable` | `content-addressed disk '...'` is not `Live`. It is admitted again once the disk recovers | Wait for `Live`. A failed `INSERT`: rows: maybe, after the next restart. Reconcile. [Failed insert](/antalya/cas/operations/health#failed-insert-mergetree). For a table on another disk: [startup errors](/antalya/cas/operations/troubleshooting#other-startup) |
| `the mount lease was lost and the server is remounting` | `state_detail` of `system.cas_disks` while the server remounts | [Mount renewal and remount](/antalya/cas/operations/troubleshooting#mount-renewal-remount-flow) |

## Commit outcome {#commit-outcome}

These messages say whether the rows of a failed write can still appear. The code, usually 210 `NETWORK_ERROR`, does not tell the cases apart.

**`ReplicatedMergeTree`: the verdicts below do not apply.** See [the replicated case](/antalya/cas/operations/health#failed-insert-replicated).

Plain `MergeTree`: the full table, its order and the reconcile steps are on [Failed insert](/antalya/cas/operations/health#failed-insert-mergetree). The first phrase of that table that the message contains decides. The verdict words below are the same.

| Message contains | Code | Verdict |
|---|---|---|
| `CAS write could not be committed (...); retrying later` | `NETWORK_ERROR` | Wrapper: the phrase in the brackets decides |
| `CAS request did not complete (...); retrying later` | `NETWORK_ERROR` | A read or request gave up. The cause is in the brackets |
| `this write was not attempted` | usually `NETWORK_ERROR` | An earlier write is not settled. Rows: no. Retry when `state` is `Live`; deduplicating table: Reconcile. [Failed insert](/antalya/cas/operations/health#failed-insert-mergetree) |
| `the part is never published` | usually `NETWORK_ERROR` | Rows: no. Retry. [Failed insert](/antalya/cas/operations/health#failed-insert-mergetree) |
| `is durable but was not acknowledged` | usually `NETWORK_ERROR` | Rows: maybe, after the next restart. Reconcile. [Failed insert](/antalya/cas/operations/health#failed-insert-mergetree) |
| `outcome is unknown` | usually `NETWORK_ERROR` | Rows: maybe, after the next restart. Reconcile. [Failed insert](/antalya/cas/operations/health#failed-insert-mergetree) |
| `nothing is durable, so a retry cannot duplicate this transaction` | `INVALID_STATE` or `NETWORK_ERROR` | Rows: no. Retry when `state` is `Live`; deduplicating table: Reconcile. [Failed insert](/antalya/cas/operations/health#failed-insert-mergetree) |
| `CLOSED by a successor's tombstone` | `INVALID_STATE` | Rows: no. Retry when `state` is `Live`; deduplicating table: Reconcile. [Failed insert](/antalya/cas/operations/health#failed-insert-mergetree) |
| `this item was not attempted and can be retried` | `NETWORK_ERROR` | Rows: no. Retry when `state` is `Live`; deduplicating table: Reconcile. [Failed insert](/antalya/cas/operations/health#failed-insert-mergetree) |
| `CAS mount lost / lease expired`, `superseded by a self-remount`, `nothing was appended`, `CAS store is shutting down` | `NETWORK_ERROR` | Rows: no. Retry when `state` is `Live`; deduplicating table: Reconcile. [Failed insert](/antalya/cas/operations/health#failed-insert-mergetree) |
| `nothing was named` | `NETWORK_ERROR` | A part manifest upload failed. Rows: no. Retry. [Failed insert](/antalya/cas/operations/health#failed-insert-mergetree) |
| `is UNCERTAIN: ... attempt(s) sent` | `NETWORK_ERROR` | A part manifest upload gave up. Rows: no. Retry. [Failed insert](/antalya/cas/operations/health#failed-insert-mergetree) |
| `was refused: this server no longer holds the mount it was admitted under` | `NETWORK_ERROR` | A manifest upload was refused. Rows: no. Retry. [Failed insert](/antalya/cas/operations/health#failed-insert-mergetree) |
| `remained ambiguous after` | `NETWORK_ERROR` | A blob upload used all its attempts. Rows: no. Retry. [Failed insert](/antalya/cas/operations/health#failed-insert-mergetree) |
| `impossible foreign interference` | `CORRUPTED_DATA` | Another writer's object at this table's key. The server remounts. [Wedged table](/antalya/cas/operations/troubleshooting#cas-commit-errors) |
| `did not converge after ... decisions` | `NETWORK_ERROR` | A conditional write lost too many races with other writers: see [slow writes](/antalya/cas/operations/troubleshooting#slow-writes) |
| `did not converge after ... walks` | `NETWORK_ERROR` | Recovery of a table's ref log kept restarting. The next touch retries |
| `the operation is no longer admitted` | `NETWORK_ERROR` | Unless the message also has a phrase above: rows: no. Retry when `state` is `Live`; deduplicating table: Reconcile. [Failed insert](/antalya/cas/operations/health#failed-insert-mergetree) |

## Table removal {#table-removal}

| Message contains | Code | Meaning | Fix |
|---|---|---|---|
| `is Removing in the catalog: writes are refused and reads see no data` | `NETWORK_ERROR` | The table was dropped, and `GC` has not erased its catalog row yet | Retry later. If it stays: [stuck removal](/antalya/cas/operations/troubleshooting#stuck-removal) |
| `a removal write may still land` | `NETWORK_ERROR` | A `DROP` failed before it learned if its catalog write applied. The table stays closed for writes | Retry the `DROP TABLE`. [Stuck removal](/antalya/cas/operations/troubleshooting#stuck-removal) |
| `the outcome of its Live -> Removing catalog write is unknown` | log, warning | The log line for the case above | The same |
| `CAS GC namespace removal is stuck ... because terminal has not folded` | log, warning | A removal waited 10 `GC` rounds without cleanup evidence. Repeats every round | [Stuck removal](/antalya/cas/operations/troubleshooting#stuck-removal) |
| `CAS GC namespace removal is stuck ... because ref-log body '...' is unreadable` | log, warning | A ref log object is lost or damaged: data loss | Drop nothing. [Stuck removal](/antalya/cas/operations/troubleshooting#stuck-removal) |
| `its catalog row is Removing, so this server closes it` | log, warning | This server closed a table whose row is `Removing`. Normal after a `DROP` on another server | None, unless the row stays: [stuck removal](/antalya/cas/operations/troubleshooting#stuck-removal) |
| `RENAME TABLE move was only partially applied` | log, error | A rename that moves data failed halfway; the table is split across two namespaces | Do not repeat the rename. [Split table](/antalya/cas/operations/troubleshooting#rename-split) |

## Server identity and members {#identity-and-members}

The server does not start, or `system.cas_disks.state` is `IdentityLost`. Procedures are on [add and remove servers](/antalya/cas/operations/servers).

**Before you use a new `cas_server_root_id`:** the server then starts empty and does not see the cold parts of the old id. Do the checks in [start under a new server id](/antalya/cas/operations/servers#new-id) first.

| Message contains | Code | Meaning | Fix |
|---|---|---|---|
| `CAS server-root '...' is owned by a different server` | `CORRUPTED_DATA` | The server id belongs to another `uuid`: the `uuid` file was regenerated, or two servers share the id | Restore the `uuid` file, or use a new `cas_server_root_id`. [Two servers: mistakes](/antalya/cas/two-servers#mistakes) |
| `has no owner anchor but its data subtree is non-empty` | `CORRUPTED_DATA` | The id has data but no owner record. Restoring the `uuid` file does not help | Use a new `cas_server_root_id` |
| `contains '/'` | `BAD_ARGUMENTS` | The server id has a `/`. Such ids are refused | Use an id without `/`. [Add and remove servers](/antalya/cas/operations/servers#id-with-slash) |
| `identity lost — the pool sentinels are absent, or the owner moved to another life; access fails loud` | `INVALID_STATE` | Reads and writes on the disk fail; `system.cas_disks.state` is `IdentityLost`. The log line `entered IdentityLost` gives the cause (next two rows) | Decide first if an empty rejoin is wanted. Then restart the server, or run `SYSTEM CAS FORGET` |
| `was decommissioned while this process was fenced` | log line `entered IdentityLost` | `SYSTEM CAS DROP POOL MEMBER` removed this id while the process was paused or cut off. It writes nothing more. A restart rejoins the id only if the removal finished and left no old data | Stop the server. [Add and remove servers](/antalya/cas/operations/servers) |
| `the owner moved from life ... to life ...` | log line `entered IdentityLost` | A rejoin or a rolled back removal changed the owner while this process was fenced | Restart the server |
| `data root replaced by a foreign pool (pool_id mismatch)` | `INVALID_STATE` | The pool prefix now holds another pool | Check `endpoint`: [different `pool_id`](/antalya/cas/operations/troubleshooting#pool-id-differs). A restart registers the name again |
| `decommission is not finished` | `CORRUPTED_DATA` | The id was removed, and the removal is not verified | Finish it under the rerun rule. [Add and remove servers](/antalya/cas/operations/servers#rerun-rule) |
| `was decommissioned (owner tombstoned at` | `CORRUPTED_DATA` | The removal finished. A restart rejoins the id as an empty member | Decide if an empty rejoin is wanted. [Add and remove servers](/antalya/cas/operations/servers#rejoin) |
| `is retired but data of its previous life remains` | `ABORTED` | The id cannot rejoin yet: `GC` has not removed the old data | Run `SYSTEM CAS GC RUN` on the `GC` leader, then restart. If the message names an object under `roots/<id>/`, `GC` does not remove it: see [errors of removal](/antalya/cas/operations/servers#errors) |
| `is retired and its mount slot is held` | `ABORTED` | A removal run is still running, or its lease is not fenced yet | Restart this server later |
| `has no server uuid, so it does not rejoin it` | `CORRUPTED_DATA` | The process has no `uuid`, so it cannot rejoin a removed id | Start the server that owns the id, or use a new id |
| `kept changing during ... rejoin attempts` | `ABORTED` | The owner or the lease changed under every attempt | Restart to try again |
| `is retired but its mount object is missing` or `... its epoch object is missing` | `CORRUPTED_DATA` | The id cannot rejoin | Use a new `cas_server_root_id` |
| `pool member is alive or contended` | `ABORTED` | `SYSTEM CAS DROP POOL MEMBER` refused: the member's lease is not terminal. No force variant | Wait for `Terminated` or `Fenced`. [Remove a dead server](/antalya/cas/operations/servers#remove-dead) |
| `the tombstone was rolled back` | warning of `DROP POOL MEMBER` | The claim was lost before the drain. Nothing was removed | A rerun is a new removal: do the checks. See the rerun rule on [add and remove servers](/antalya/cas/operations/servers#rerun-rule) |
| `the admin claim was lost during the drain` | warning of `DROP POOL MEMBER` | Part of the member's data may be gone. The member must not start | Check that the row is `Retired`, then follow the [rerun rule](/antalya/cas/operations/servers#rerun-rule) |
| `the owner moved on to life` | warning of `DROP POOL MEMBER` | A rejoin or another run changed the owner after this run's tombstone | Do not rerun before you follow the [rerun rule](/antalya/cas/operations/servers#rerun-rule) |
| `the admin claim was lost after the tombstone` | warning of `DROP POOL MEMBER` | The claim was lost after the tombstone. The rest of the text says whether the tombstone was rolled back | Read `system.cas_pool_members`, then the [rerun rule](/antalya/cas/operations/servers#rerun-rule) |

`status = 'RetirementUnverified'` in the result of `SYSTEM CAS DROP POOL MEMBER` is not an error text. See [statements](/antalya/cas/reference/statements) and [troubleshooting](/antalya/cas/operations/troubleshooting#server-died).

## Pool format {#pool-format}

| Message contains | Code | Meaning | Fix |
|---|---|---|---|
| `pool is at reader generation ..., this build needs ...` | `UNKNOWN_FORMAT_VERSION` | The pool is not converted to the format of this release. The server exits | [Upgrade from 26.6](/antalya/cas/operations/upgrade) |
| `this build reads only generation` | `UNKNOWN_FORMAT_VERSION` | The same, for a read-only disk or a tool | [Upgrade from 26.6](/antalya/cas/operations/upgrade) |
| `Encrypted disk cannot wrap a content-addressed disk` | `NOT_IMPLEMENTED` | An `encrypted` disk over a `CAS` disk is not supported | Encrypt on the store side |

## Disk settings {#disk-settings}

The server or the disk stops at start with one of these. Each fix is next to the key in the [settings reference](/antalya/cas/configuration). A setting is written with the `cas_` prefix in the config; some messages print it without.

| Message contains | Code | Cause and fix |
|---|---|---|
| `Expected `cas_server_root_id` in config for a content-addressed disk` | `NO_ELEMENTS_IN_CONFIG` | The key is missing. Add it |
| `both ... and cas_... are set; remove the unprefixed one` | `BAD_ARGUMENTS` | One key in two spellings. Keep the `cas_` one |
| `is set more than once` | `BAD_ARGUMENTS` | A key repeated in the disk block |
| `Unknown setting '...'` | `UNKNOWN_SETTING` | A misspelt key, or a key this release does not have |
| `cas_gc_interval_sec, cas_gc_shards and cas_gc_io_concurrency must be >= 1` | `BAD_ARGUMENTS` | A zero in one of the three |
| `cas_gc_snapshot_generations_to_keep = 0 (keep every generation) is no longer accepted` | `BAD_ARGUMENTS` | Set a large number. `1` loads as `2` with a warning |
| `gc_bulk_delete_chunk_keys must be between`, the same for `gc_blob_delete_initial_chunk_keys`; `gc_blob_delete_max_keys_in_flight must be at least 1`; `cas_intent_sweep_list_budget_keys must be between` | `BAD_ARGUMENTS` | A value outside its range |
| `cas_attempt_timeout_ms must be >= 1`, `cas_mount_lease_ttl_ms must be >= 1`, `cas_mount_renew_period_ms must be >= 1` | `BAD_ARGUMENTS` | A zero |
| `cas_blob_upload_pool_size must not be 0` | `BAD_ARGUMENTS` | A zero |
| `cas_mount_lease_ttl_ms=... exceeds the maximum of` | warning | The lease is cut to 10 minutes |
| `CAS request budget rejected: request_window_ms (...) must be larger than ...` | `BAD_ARGUMENTS` | Raise `cas_request_window_ms` above twice the attempt envelope (once for a read-only disk), or lower `cas_attempt_timeout_ms` or the disk `connect_timeout_ms` |
| `CAS request budget rejected: the attempt envelope ... plus lease_safety_margin_ms ... must be strictly less than the mount lease TTL` | `BAD_ARGUMENTS` | A writable disk refuses to open. Lower the timeouts or raise the lease |
| `CAS mount renewal cadence rejected: mount_renew_period_ms ...` | `BAD_ARGUMENTS` | Lower the renewal period or the timeouts, or raise the lease |
| `CAS request budget rejected: attempt_timeout_ms must be at least 1` | `BAD_ARGUMENTS` | A zero attempt timeout |
| `server_root_id '...' is too long`, `uses a relative segment ('.' or '..')`, `uses the reserved segment '_files'` or `'_manifests'`, `server_root_id must be non-empty` | `BAD_ARGUMENTS` | An invalid server id: 1 to 255 bytes. A `/` is in [identity](#identity-and-members) |
| `CAS pool blob_hash mismatch: pool has ...; config requests ...` | `BAD_ARGUMENTS` | The pool has not admitted the configured hash. Set `cas_blob_hash` to a hash the pool has (the names in `pool has {...}`). Set `cas_blob_hash_allow_new` only to add a second hash on purpose; the pool then keeps both for good: [one-way](/antalya/cas/configuration#settings-identity) |
| `unknown cas_blob_hash config value` | `BAD_ARGUMENTS` | Use `cityhash128`, `xxh3-128` or `sha256` |
| `cas_staging_backend=s3 requires native-only same-store copy` | `NOT_IMPLEMENTED` | The store has no native same-store copy. Use `local` staging |
| `pool prefix of N bytes leaves no room for blob intent keys` | `BAD_ARGUMENTS` | Shorten the pool prefix. The message gives the limit |

## Replication {#replication}

| Message contains | Code | Meaning | Fix |
|---|---|---|---|
| `Source ... did not prove it still holds the manifest it offered for part ... by relink; the relink is abandoned and the fetch will be retried later` | `NO_REPLICA_HAS_PART` | A relink fetch was not confirmed by the source. Logged at information level | None. Normal when it stops: [normal messages](/antalya/cas/operations/troubleshooting#normal-noise) |
| `CAS_OWNERSHIP_CONFLICT` | code name | A part name is bound to other content, or the expected binding was moved or dropped meanwhile | [Investigation](/antalya/cas/operations/debugging#ownership-conflict) |

## Check tool and GC {#fsck-and-gc}

Messages of `cas-fsck` and `SYSTEM CAS FSCK`. Exit codes and options are in [tools](/antalya/cas/reference/tools). What to do: [FSCK findings](/antalya/cas/operations/troubleshooting#fsck-findings).

| Message contains | Code | Meaning |
|---|---|---|
| `reachable object(s) MISSING` | `BAD_ARGUMENTS` | Data loss: blobs or manifests that parts reference are absent |
| `have a HOLE in their ref-log stream` | `BAD_ARGUMENTS` | A table's ref log lost a record. Later records are unreachable |
| `are refused as corrupt by a GC round` | `BAD_ARGUMENTS` | `GC` cannot advance past a corrupt run or seal |
| `are malformed or unresolvable` | `BAD_ARGUMENTS` | Keys no writer produces under the pool prefix |
| `are not deletion intents` | `BAD_ARGUMENTS` | Objects under `blob-intents/` that are no intent |
| `check(s) could not be completed` | `BAD_ARGUMENTS` | The scan could not read an intent, a body, a mount lease object or the `GC` state. Not clean |
| `have no deletion intent while their body is present` | `BAD_ARGUMENTS` | `GC` would delete the body without warning a writer. Stop `GC` on every server of the pool ([hold `GC`](/antalya/cas/operations/debugging#hold-gc)) and [file a bug](/antalya/cas/operations/debugging#filing-a-bug) |
| `the scan was cut short by its deadline` | `TIMEOUT_EXCEEDED` | `--partial` after `--timeout`. Not a clean result |
| `could not be checked and the scan is NOT a clean result` | `BAD_ARGUMENTS` | Some namespaces were skipped. The reasons are `unchecked` rows with `--detail` |
| `CAS gc: ... slow or failed blob delete requests lowered the request ceiling` | log, warning | `GC` sends smaller delete requests for a while. Normal if rare: [normal messages](/antalya/cas/operations/troubleshooting#normal-noise) |

## Limits {#limits}

| Message starts with | Code | Limit |
|---|---|---|
| `Too many parts (N with average size of ...) in table` | `TOO_MANY_PARTS` | `parts_to_throw_insert` |
| `Too many parts (N) in all partitions in total` | `TOO_MANY_PARTS` | `max_parts_in_total` |
| `Too many inactive parts` | `TOO_MANY_PARTS` | `inactive_parts_to_throw_insert` |
| `Too many partitions for single INSERT block` | `TOO_MANY_PARTS` | `max_partitions_per_insert_block` |
| `Too many dead blobs in queue` | `TOO_MANY_PARTS` | `dead_blobs_to_throw_insert`. The `CAS` disk adds nothing to this queue: another object storage disk of the policy fills it |

Fixes: [too many parts](/antalya/cas/operations/troubleshooting#inserts-too-many-parts).

## Messages with their own page {#own-page}

| Message contains | Where |
|---|---|
| `CasProbe:` (bucket check at mount or pool creation) | [Bucket requirements](/antalya/cas/bucket-requirements#capability-table), [rights](/antalya/cas/bucket-requirements#rights) |
| Refusals of `cas-migrate-pool` (`changed during the migration`, `could not be confirmed`, `leaves no room for blob intent keys`, ...) | [Upgrade: if the tool refuses](/antalya/cas/operations/upgrade#refusals) |
| Startup of a server on a pool that is not converted | [Upgrade: if you skip the conversion](/antalya/cas/operations/upgrade#skipped) |
| Mistakes in a two-server setup (`No macro 'replica'`, `All connection tries failed`, ...) | [Two servers: common mistakes](/antalya/cas/two-servers#mistakes) |
| `GC bookkeeping is corrupt`, `CAS GC ...` refusals of a round | [Investigation: `GC` refuses its bookkeeping](/antalya/cas/operations/debugging#gc-bookkeeping-corrupt) |
| Errors every `SYSTEM CAS` statement can return (`is not a content-addressed disk`, `Unknown disk`, `opened read-only`, `Garbage collection is not enabled`) | [Rules for every statement](/antalya/cas/reference/statements#common-rules) |
| `CAS GC rebuild refused` | [Rebuild refusals](/antalya/cas/reference/statements#rebuild-refusals) |
| Errors of a rebuild round (`names a missing or invalid part manifest`, `gc/state changed under the rebuild`, ...) | [Errors of the rebuild round](/antalya/cas/reference/statements#rebuild-errors) |
| Refusals of `SYSTEM CAS DROP POOL MEMBER` (`CAS decommission '...'`) | [`SYSTEM CAS DROP POOL MEMBER`](/antalya/cas/reference/statements#sql-drop-pool-member) |
| `decommissioned by SYSTEM CAS FORGET` | [`SYSTEM CAS FORGET`](/antalya/cas/reference/statements#sql-forget) |
| `cas-gc-dryrun: ...` | [`cas-gc-dryrun`](/antalya/cas/reference/tools#cas-gc-dryrun) |
| Other refusals of `cas-migrate-pool` | [Offline tools: refusals](/antalya/cas/reference/tools#output-migrate-pool-refusals) |
| `Autocommit writes are not supported for content part files`, `BACKUP via temporary hard links is not supported on a CAS disk yet`, `not a part file path` | [Status and limits](/antalya/cas/roadmap#statements) |

All pages: [overview](/antalya/cas).
