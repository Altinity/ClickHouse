---
description: 'Reference of the SYSTEM CAS statements of content-addressed storage (CAS): syntax, privileges, where to run each one, what it does, output columns, refusals and errors.'
sidebar_label: 'SYSTEM CAS statements'
sidebar_position: 1
slug: /antalya/cas/reference/statements
title: 'SYSTEM CAS statements'
doc_type: 'reference'
---

# `SYSTEM CAS` statements {#system-cas-statements}

This page lists every `SYSTEM CAS` statement of a [`CAS`](/antalya/cas/how-it-works#glossary) disk: syntax, privilege, effect, output and errors. How to use them in an incident is on [investigation](/antalya/cas/operations/debugging).

| Statement | What it does | Run it on | Returns |
|---|---|---|---|
| [`SYSTEM CAS FSCK`](#sql-fsck) | Checks that every part's blobs and manifests exist | Any server with the disk mounted | One row |
| [`SYSTEM CAS GC RUN`](#sql-gc-run) | Runs one `GC` round now and waits for it | The `GC` leader | One row per disk |
| [`SYSTEM CAS GC STOP`](#sql-gc-stop-start) | Stops the background `GC` scheduler of this server | Each server to stop | Nothing |
| [`SYSTEM CAS GC START`](#sql-gc-stop-start) | Starts it again | Each server you stopped | Nothing |
| [`SYSTEM CAS GC REBUILD`](#sql-gc-rebuild) | Queues a rebuild of the `GC` state from the ref logs | The server that holds the `GC` lease | One row |
| [`SYSTEM CAS FORGET`](#sql-forget) | Takes a stuck disk out of service on this server | The server with the stuck disk | Nothing |
| [`SYSTEM CAS DROP POOL MEMBER`](#sql-drop-pool-member) | Removes a stopped [pool member](/antalya/cas/how-it-works#glossary) and its tables | One live server of the pool | One row |

## Rules for every statement {#common-rules}

- **Privilege.** Each statement has its own global privilege with the same name, in the `SYSTEM` group: `GRANT SYSTEM CAS FSCK ON *.* TO <user>`. See [privileges](#privileges).
- **Disk name.** Required, except for `GC RUN`. A missing disk name is a syntax error.
- **`ON CLUSTER`.** Runs the statement on every host, against that host's disk of the same name. It returns the distributed DDL status, not the statement's own row.
- **Output.** `clickhouse-client` prints a row without column names. For named columns, set the format in the client: `clickhouse-client --format Vertical --query "SYSTEM CAS FSCK cas"`.
- **No `FORMAT` clause.** A `FORMAT` clause after a `SYSTEM` statement is a syntax error.
- **Disk state.** Before `FSCK`, `GC RUN`, `GC REBUILD` and `GC START`, wait until the disk is `Live` in `system.cas_disks`. They fail while the mount lease is lost. `GC STOP` and `FORGET` work in any state.

Errors that any statement can return:

| Message | Code | Cause |
|---|---|---|
| `Disk '<disk>' is not a content-addressed disk` | `BAD_ARGUMENTS` | The disk exists but is not a `CAS` disk |
| `Unknown disk <disk>` | `UNKNOWN_DISK` | No disk of that name |
| `Content-addressed disk is opened read-only: <what> is rejected` | `READONLY` | The disk has `<readonly>true</readonly>`. Applies to `GC RUN`, `GC REBUILD`, `GC START`, `DROP POOL MEMBER` |
| `Garbage collection is not enabled on this content-addressed disk` | `BAD_ARGUMENTS` | `cas_gc_enabled` is off. Applies to `GC RUN`, `GC REBUILD`, `GC START` |
| `content-addressed disk '<disk>' -- mount lease not held; ... TRANSIENT unavailability, not damage` | `NETWORK_ERROR` | The disk is not `Live` now (a lease blip). Wait for `Live`, then run the statement again. A disk in `IdentityLost` or forgotten by `SYSTEM CAS FORGET` refuses with its own message: restart the server |

### Privileges {#privileges}

Grant the privileges one by one. Their effects differ:

| Privilege | Effect of the statement |
|---|---|
| `SYSTEM CAS FSCK` | Lists the whole pool and reads the manifest of every committed part |
| `SYSTEM CAS GC RUN` | Runs a round that can delete data |
| `SYSTEM CAS GC REBUILD` | Replaces the `GC` state; pending deletions start over |
| `SYSTEM CAS GC STOP`, `SYSTEM CAS GC START` | Pause and resume `GC` on one server |
| `SYSTEM CAS FORGET` | Fences this server's mount and disables the disk on this server |
| `SYSTEM CAS DROP POOL MEMBER` | Removes a member's tables. Cannot be undone |

### Output conventions {#command-output}

- A row starts with `disk_name`. `status` is the verdict.
- Counts are `UInt64`. A flag is a `UInt8` named `is_...`. A byte count ends in `_bytes` and says `stored` (as stored, header included) or `payload`. A duration ends in `_microseconds`.
- `0` and false are measured values. `NULL` means no value: not measured, unknown or not applicable.
- A column has the name of the same fact in `system.cas_gc_log` and `system.cas_log` where one exists.
- A statement that throws returns no row.
- The offline tools print the same names as `name=value` pairs: see [offline tools](/antalya/cas/reference/tools#output-format).

## `SYSTEM CAS FSCK` {#sql-fsck}

Checks the pool of a running disk: every live part's manifest and every blob it names must exist. It reads only. It needs no pause in traffic: it reads a missing object again before it reports it.

```sql
SYSTEM CAS FSCK cas
```

- **Privilege:** `SYSTEM CAS FSCK`.
- **Run it on:** any server with the disk `Live`. Off-peak, or on a spare replica.
- **Returns:** one [row](#output-fsck), whatever the verdict. It does not throw on a finding.
- **Repeat:** safe. A second scan on the same server waits for the first.
- **Per-object list, intent checks, stale references:** only the offline [`cas-fsck`](/antalya/cas/reference/tools#cas-fsck) has them.

### How long it runs and what it blocks {#fsck-duration}

The scan runs in one thread and sends one request after another. It lists the pool, reads the ref logs, and makes one `GET` per committed part. A lower bound of its duration: the number of parts times the `GET` latency of your store, plus the `LIST` pages. Measure it on your pool before you rely on it.

It has no progress column and no partial mode. The server log gets a line starting with `cas-fsck:` at most every 30 seconds, and `cas-fsck: scan finished in <seconds> s` at the end, from the logger `ContentAddressedMetadataStorage`.

While the scan runs, it holds the disk's lifecycle lock on this server:

| Action on the same disk | During the scan |
|---|---|
| A second `SYSTEM CAS FSCK` | Waits, then runs a full scan |
| `SYSTEM CAS GC STOP`, `GC START`, `FORGET` | Wait until the scan ends |
| `KILL QUERY` on a waiting statement | No effect. It keeps waiting |
| Inserts, merges, selects, background `GC` rounds, `GC RUN`, `GC REBUILD`, lease renewal | Not blocked |

To stop a scan, use `KILL QUERY` on it, or set `max_execution_time` on the statement. It ends within a few requests and fails with `QUERY_WAS_CANCELLED` or `TIMEOUT_EXCEEDED`. A stopped scan stores no result: the last result and the `CASFsck*` metrics stay as they were, and `CASFsckRunsFailed` does not count it.

- Do not start a scan during an incident where you may need `GC STOP`: `STOP` would wait for the scan. `KILL QUERY` on the scan releases it.
- Raise `receive_timeout` in `clickhouse-client`, or run the scan in the background of a shell.

A read that hits the query's memory limit is retried until `cas_request_window_ms` (default 120 s) ends. It then fails with a retryable `NETWORK_ERROR` that names the memory error, and counts as a failed check or an unchecked table. Raise `max_memory_usage` for the query and run it again.

The last result is kept in memory on the server that ran it, and a restart clears it: see [the last `fsck`](/antalya/cas/operations/monitoring#pool-statistics-fsck).

### Hard findings {#fsck-hard-findings}

A hard finding above `0` means the pool is damaged or the scan could not check it. `status` is then `Failed`. What to do for each: [read the result](/antalya/cas/operations/debugging#output-fsck).

| Column, in `first_failure_reason` order | Means |
|---|---|
| `blobs_missing`, `manifests_missing_or_mismatched` | Data loss |
| `namespaces_chain_broken` | A table's ref log has a hole |
| `gc_runs_corrupted` | `GC` refuses its own bookkeeping |
| `keys_unparsable`, `intents_malformed` | Objects that no server writes |
| `checks_failed` | Reads failed: parts of the pool are not checked |
| `blobs_pending_without_intent` | `GC` would delete bodies without warning writers |
| `blobs_with_stale_references` | Blobs no round reclaims. Only `cas-fsck --detail` measures it; `NULL` in SQL. `cas-fsck` exits `0` on it |

**`blobs_pending_without_intent` above `0`: run `SYSTEM CAS GC STOP` on every server of the pool, then scan again.**

### Output {#output-fsck}

One row. `cas-fsck` prints the same names as one line; names marked "Tool only" are not in the SQL row.

- `status` is `Failed` when a [hard finding](#fsck-hard-findings) is above `0` or the scan is partial, else `Ok`.
- `first_failure_reason` names the first hard finding in table order.
- `blobs_missing` and `manifests_missing_or_mismatched` mean data loss. The scan finds a missing object. It cannot tell who removed it, and it does not restore it.
- Counters come from different moments of the scan. Under writes they are not one snapshot.
- A count is `NULL` when the scan did not finish the phase that measures it. A nonzero finding from an unfinished phase is shown, as a lower bound.

| Column | Type | Meaning |
|---|---|---|
| `disk_name` | `String` | SQL result only. The disk |
| `status` | `LowCardinality(String)` | `Ok` or `Failed`. `Ok` does not mean that payloads were read. With `--namespace`, a prefix that matches nothing also gives `Ok` |
| `first_failure_reason` | `LowCardinality(String)` | Empty on `Ok`. Else `BlobMissing`, `ManifestMissingOrMismatched`, `ChainBroken`, `GCRunCorrupted`, `KeyUnparsable`, `IntentMalformed`, `CheckFailed`, `PendingWithoutIntent`, `StaleReferences`, or `ScanPartial` for a partial scan with no finding |
| `is_partial` | `UInt8` | `1` when the scan did not cover the pool: `--partial` hit its deadline, or `namespaces_unchecked` is above `0` |
| `blobs_missing` | `Nullable(UInt64)` | **Hard finding.** Blobs a live ref names that the pool does not hold, after a recheck |
| `manifests_missing_or_mismatched` | `Nullable(UInt64)` | **Hard finding.** Committed refs whose manifest is absent or not their own |
| `namespaces_chain_broken` | `Nullable(UInt64)` | **Hard finding.** Tables whose ref log has a proven hole |
| `gc_runs_corrupted` | `Nullable(UInt64)` | **Hard finding.** `GC` runs and fold seals that a `GC` round refuses as corrupt |
| `keys_unparsable` | `Nullable(UInt64)` | **Hard finding.** Keys no server writes, and ambiguous catalog entries. For a `<hash>.publish-<uuid>.tmp` key under `blobs/`, follow [upgrade from 26.6](/antalya/cas/operations/upgrade) |
| `intents_malformed` | `Nullable(UInt64)` | **Hard finding.** Keys under `blob-intents/` that are no intent key; with `--verify-intents` also intents with wrong bytes |
| `checks_failed` | `UInt64` | **Hard finding.** Reads that failed: an intent or its body, a manifest for the stale-reference check, the `GC` state, a creator's mount lease object |
| `blobs_pending_without_intent` | `Nullable(UInt64)` | **Hard finding.** `pending` rows whose intent is absent while the body is present: `GC` would delete it without warning writers. Stop `GC` on every server |
| `blobs_with_stale_references` | `Nullable(UInt64)` | **Hard finding.** Blobs whose every remaining reference names a manifest that no longer exists: no round reclaims them. `NULL` in SQL; needs `cas-fsck --detail` |
| `blobs_with_stale_references_superseded` | `Nullable(UInt64)` | Tool line only. Candidates of the previous column that a later read no longer shows. Not a finding |
| `namespaces_unchecked` | `Nullable(UInt64)` | Tables the scan could prove neither way. Not a finding, but the scan is partial. Rerun; treat a repeat as a finding |
| `ref_records_walked` | `Nullable(UInt64)` | Ref log records read above the checkpoints. Does not show coverage |
| `intents_listed` | `Nullable(UInt64)` | Keys under `blob-intents/` that parse |
| `intents_stored_bytes` | `Nullable(UInt64)` | Stored bytes of those intents |
| `intents_current` | `Nullable(UInt64)` | Tool line only. With `--verify-intents`: Intents whose body is the one they name |
| `intents_replaced` | `Nullable(UInt64)` | Tool line only. With `--verify-intents`: Intents whose body is another version |
| `intents_body_gone` | `Nullable(UInt64)` | Tool line only. With `--verify-intents`: Intents with no body: normal for a deleted blob |
| `is_intents_verified` | `UInt8` | Tool line only. `1` when `--verify-intents` ran to its end |
| `blobs_listed_stored_bytes` | `Nullable(UInt64)` | Stored bytes of all blob bodies found, unreferenced ones included |
| `blobs_reachable` | `Nullable(UInt64)` | Distinct blobs a live ref names and the pool holds |
| `blobs_reachable_stored_bytes` | `Nullable(UInt64)` | Stored bytes of those blobs, each counted once |
| `blobs_referenced` | `Nullable(UInt64)` | Distinct blobs the refs name, missing ones included |
| `blob_references` | `Nullable(UInt64)` | Blob entries over all manifests read, one per reference |
| `blob_references_payload_bytes` | `Nullable(UInt64)` | Payload bytes summed once per reference |
| `blobs_unreferenced` | `Nullable(UInt64)` | Present blobs no ref names. See [below](#fsck-unreferenced) |
| `blobs_unreferenced_scheduled_for_deletion` | `Nullable(UInt64)` | Unreferenced blobs already [condemned](/antalya/cas/how-it-works#glossary) |
| `blobs_pending_intent_absent` | `Nullable(UInt64)` | Tool line only. `pending` rows without an intent whose body is gone or replaced. Not a finding |
| `blobs_pending_token_rejected` | `Nullable(UInt64)` | Tool line only. `pending` rows that can have no intent key. `GC` never deletes such a body. Not a finding |
| `blobs_standing_present` | `Nullable(UInt64)` | Tool line only. `standing` rows whose body is back. Not a finding |
| `blobs_awaiting_fold` | `Nullable(UInt64)` | Unreferenced blobs whose last drop `GC` has not folded yet |
| `blobs_unaccounted` | `Nullable(UInt64)` | Blobs outside the `GC` view |
| `manifests_unreferenced` | `Nullable(UInt64)` | Manifests no committed ref owns: builds that never committed, or still in flight |
| `legacy_markers` | `Nullable(UInt64)` | `.meta` markers left from an older pool format. Nothing reads them |
| `legacy_markers_deleted` | `Nullable(UInt64)` | Tool line only. Markers `--fix legacy-markers` deleted |
| `legacy_markers_changed` | `Nullable(UInt64)` | Tool line only. Markers that changed before their delete and were left |
| `namespace_objects_pending_cleanup` | `Nullable(UInt64)` | Objects of dropped tables whose catalog row is gone, not deleted yet. Not a finding |
| `namespace_objects_pending_cleanup_stored_bytes` | `Nullable(UInt64)` | Stored bytes of those objects |
| `namespace_lives_pending_cleanup` | `Nullable(UInt64)` | Dropped table namespaces behind those objects |
| `namespaces_creating_stalled` | `Nullable(UInt64)` | Tool line only. `Creating` catalog rows the next `GC` round cancels |
| `namespaces_creating_unproven` | `Nullable(UInt64)` | Tool line only. The other `Creating` rows. See [`Creating` rows](/antalya/cas/operations/debugging#creating-catalog-rows) |

### Reading the unreferenced counters {#fsck-unreferenced}

`blobs_unreferenced` counts present blobs that no ref names. It is an estimate of garbage, valid only for a complete scan with `status = 'Ok'`. Some of it belongs to writes in flight. It promises no reclamation.

Three columns count classes of it. A blob counts in at most one of them. They do not add up to the total: the scan has other classes too.

| Column | Meaning | Reclaimed? |
|---|---|---|
| `blobs_unreferenced_scheduled_for_deletion` | Condemned, in the deletion pipeline | Normally. A blob can still be spared or delayed |
| `blobs_awaiting_fold` | `GC` has not folded the drop of the last reference, or no round ran yet. Grows while `GC` is stopped | Normally |
| `blobs_unaccounted` | Outside the `GC` view. Normal for a blob created and dropped between two rounds | Not promised. Investigate if it persists across rounds |

No column gives the bytes of one class. All unreferenced bytes: `blobs_listed_stored_bytes - blobs_reachable_stored_bytes`.

### Intent classes {#fsck-intent-classes}

A [deletion intent](/antalya/cas/how-it-works#glossary) outlives its blob until a later `GC` round. The scan classifies intents from their keys and deletes nothing. `SYSTEM CAS FSCK` reads an intent only to check that a `pending` row has one; `cas-fsck --verify-intents` checks the bytes of every intent.

Findings among the intent classes, and what to do:

| Class | State | Action |
|---|---|---|
| `intents_malformed` | Not an intent key, or (with `--verify-intents`) wrong bytes | No server writes such an object. Keep the key from `--detail`, file a bug, do not delete it by hand |
| `checks_failed` | A read of an intent, its body, the `GC` state or a creator's lease object failed | A denied `GET` or `HEAD` lands here. Fix the store or the rights and run again. A denied `LIST` of `blob-intents/` fails the whole scan |
| `blobs_pending_without_intent` | A `pending` row, intent absent, body present | See [hard findings](#fsck-hard-findings). Report it with `--detail` |

Not findings, no action. Their meaning is in the [column table](#output-fsck).

| Column | Note |
|---|---|
| `intents_listed`, `intents_current` | Counts only |
| `intents_replaced` | `GC` removes the intent once no part references the blob |
| `intents_body_gone` | Normal after a delete |
| `blobs_pending_intent_absent` | Counts only |
| `blobs_pending_token_rejected` | `GC` never deletes such a body |
| `blobs_standing_present` | Investigate only if it persists |
| `legacy_markers` | [`cas-fsck --fix legacy-markers`](/antalya/cas/reference/tools#cas-fsck) removes them |

For developers: [condemnation and deletion](/antalya/cas/architecture/garbage-collection#condemn-delete).

## `SYSTEM CAS GC RUN` {#sql-gc-run}

Runs one `GC` round now and returns its result.

```sql
SYSTEM CAS GC RUN [ON CLUSTER cluster_name] [cas]
```

- **Privilege:** `SYSTEM CAS GC RUN`.
- **Run it on:** the `GC` leader (`is_leader = 1` in `system.cas_gc`). If another server holds the `GC` lease, the run returns `status = 'NotLeader'`, zero counts and no error. **If the lease is free, the run takes it on any server, and can delete.**
- **Returns:** one [row](#output-gc-run) per disk. A failed round throws its exception and returns no row.
- **Without a disk name:** one round on each `CAS` disk of the server, in turn. A read-only or `GC`-disabled disk throws, possibly after earlier disks already ran. Name the disk. On a server with no `CAS` disk it fails with `No content-addressed disks are configured on this node`.
- **Repeat:** safe, but read the log of the last round first.

What it does:

- It runs also while `GC` is stopped with `SYSTEM CAS GC STOP`. `STOP` pauses only the background scheduler. Avoid manual runs while `GC` is held for an investigation.
- It never takes a `GC` lease that another server holds.
- It creates an absent `gc/state` only on a pool with no `GC` history (`gc/gen/` empty) and only if this server's scheduler has not seen one before; otherwise it fails with `CORRUPTED_DATA`. Avoid manual runs after `gc/state` was lost: use [`GC REBUILD`](#sql-gc-rebuild).
- On a large backlog a round can take over 30 minutes. If the client's `receive_timeout` (300 s by default) expires first, the client disconnects, but the round goes on and may delete. Raise `receive_timeout`.
- To see a deletion backlog drain, wait for an `Ok` round after which `blobs_condemned` in `system.cas_gc` is `0`.

### Output {#output-gc-run}

| Column | Type | Meaning |
|---|---|---|
| `disk_name` | `String` | The disk |
| `gc_round_attempt_id` | `String` | Links the row to the round's rows in `system.cas_gc_log` and `system.cas_log` |
| `gc_round_number` | `Nullable(UInt64)` | Round the attempt tried. `NULL` when `NotLeader` |
| `status` | `LowCardinality(String)` | `Ok`: the round folded. `NotLeader`: another server leads. `TooFewChanges`: the round did not fold |
| `duration_microseconds` | `UInt64` | Duration of the round |
| `blobs_newly_condemned` | `UInt64` | Blobs this round condemned |
| `blobs_scheduled_for_deletion` | `UInt64` | Condemned blobs whose deletion intent this round confirmed |
| `blobs_deleted` | `UInt64` | Blob deletes answered as removed or already absent |
| `blobs_already_absent` | `UInt64` | The part of `blobs_deleted` that was already absent |
| `blobs_replaced` | `UInt64` | Deletes refused because the body is newer than the condemned one |
| `blobs_spared` | `UInt64` | Condemned blobs taken out of the pipeline because a ref names them again |
| `blob_delete_failures` | `UInt64` | Failed `HEAD` requests, failed deletes, refused delete jobs |
| `blob_deletes_answered` | `UInt64` | Blob deletes that got any answer |
| `manifests_deleted` | `UInt64` | Manifests of removed parts whose delete request returned |
| `mounts_fenced` | `UInt64` | Members with an expired mount lease that the round fenced |
| `anomalies` | `UInt64` | Fold anomalies the round recorded |
| `blobs_pending_delete` | `Nullable(UInt64)` | Blobs with a confirmed deletion intent after the round, `standing` rows included. `NULL` unless `status = 'Ok'` |

## `SYSTEM CAS GC STOP` and `START` {#sql-gc-stop-start}

`STOP` pauses the background `GC` scheduler of this server. `START` resumes it. Reads and writes go on.

```sql
SYSTEM CAS GC STOP [ON CLUSTER cluster_name] cas
SYSTEM CAS GC START [ON CLUSTER cluster_name] cas
```

- **Privilege:** `SYSTEM CAS GC STOP`, `SYSTEM CAS GC START`.
- **Returns:** nothing.
- **Repeat:** safe. Both are idempotent.
- **Scope:** this server only. Another server can take over `GC`, a manual `GC RUN` still runs, and a restart starts the scheduler again. To protect an object, follow [hold `GC`](/antalya/cas/operations/debugging#hold-gc).

`STOP`:

- Works on a disk in any state. On a disk with no scheduler (`GC` disabled, read-only) it does nothing and succeeds.
- Keeps the scheduler: `START` resumes the same one, with the same `gc_id`.
- Signals the round in flight, then waits for it to end. A round already past its last intake check finishes, deletes included.
- Waits for other lifecycle statements on the disk: `FSCK`, `START`, a manual `GC RUN`. It does not interrupt a manual `GC RUN`.
- Drops a queued rebuild, with a warning in the server log.
- The next round goes on from where the stopped one got to.

`START`:

- Does not take back `GC` leadership. The next round competes for the lease as usual.
- Refuses a read-only disk, a disk with `GC` disabled, and a disk whose mount lease is lost.

How to confirm: while a stopped round ends, `system.cas_gc` shows `state = 'Running'` and `gc_stopped_since` `NULL`, and `is_leader` can read `0` or `1`. After it, `state = 'Stopped'`.

**Known limit:** two `START` statements, a rebuild and a manual round issued during one `STOP` can admit a round after the first signal of `STOP`. `STOP` then waits for that round, and a rebuild has no time limit. Any other lifecycle statement between that `START` and the `STOP`, `FSCK` included, delays the second signal of `STOP` the same way. Run `STOP` again to cancel it. A manual round that waits behind a rebuild is not cancelled: it runs once the rebuild ends.

For developers: [the operational surface of `GC`](/antalya/cas/architecture/garbage-collection#operational-surface).

## `SYSTEM CAS GC REBUILD` {#sql-gc-rebuild}

Queues a rebuild of the `GC` state from the ref logs, the ref snapshots and the manifests they name. Use `FORCE` to restore [unknown pool statistics](/antalya/cas/operations/monitoring#pool-statistics-unknown-sums). Otherwise use it only when regular rounds fail on their own bookkeeping:

- `gc/state` does not decode;
- `gc/state is absent on a pool with GC history; run SYSTEM CAS GC REBUILD`;
- a refusal from [`GC` refuses its bookkeeping](/antalya/cas/operations/debugging#gc-bookkeeping-corrupt).

```sql
SYSTEM CAS GC REBUILD [FORCE] [ON CLUSTER cluster_name] cas
```

- **Privilege:** `SYSTEM CAS GC REBUILD`.
- **Run it on:** the server that holds the `GC` lease: its `gc_id` equals `leader_gc_id` in `system.cas_gc`. `leader_gc_id` can be empty or stale. When `gc/state` is absent or does not decode, no server holds the lease: run it on any one server. Its scheduler must run: run `SYSTEM CAS GC START` there first.
- **`ON CLUSTER`:** do not. Run it once, on one server. Two servers that rebuild a lost state at once write the same generation, and the slower one can fail with `CORRUPTED_DATA`.
- **Returns:** one [row](#output-gc-rebuild) with `status = 'Queued'`. It does not wait.
- **The pool stays in service.** Reads, inserts and merges go on. The scheduler of this server runs the rebuild instead of its next regular round.
- **Progress:** `system.cas_gc` shows `trigger = 'Rebuild'` and the running `phase`. The outcome is the `RoundFinish` row with `trigger = 'Rebuild'` in `system.cas_gc_log`. See [after a stop or a rebuild](/antalya/cas/operations/debugging#gc-stop-rebuild-outcome).

### When `FORCE` is needed {#rebuild-force}

| `gc/state` | Without `FORCE` | With `FORCE` |
|---|---|---|
| Absent | Queued | Queued |
| Does not decode | Queued | Queued |
| Readable, lease never held or held by this server | Refused | Queued |
| Readable, lease held by another server | Refused | Refused |
| Written by a newer server, or of an older pool format ([upgrade](/antalya/cas/operations/upgrade)) | Refused | Refused |

### The queue {#rebuild-queue}

- The request waits in memory until the scheduler's next tick takes it. The scheduler runs it as its next round, with `trigger = 'Rebuild'`.
- A second command joins the queued request. The `FORCE` flags are combined: the answer shows the result in `is_forced`. The server log line of the command says when it joined.
- A queued request is one attempt. `SYSTEM CAS GC STOP`, `SYSTEM CAS FORGET`, a pool that turned terminal, a shutdown, or a scheduler that failed to start drop it, with one warning in the server log. A request taken and then refused is logged when the round ends. Only a crash of the process loses it without a line. Run the command again.
- A rebuild has no time limit. `SYSTEM CAS GC STOP` stops it.
- A rebuild stopped before its commit leaves the old baseline in use. Once the commit was sent, the new baseline may be in use although the round reports `Cancelled`.

### What it changes {#rebuild-effect}

- It deletes no blob and no manifest, and condemns nothing. If `gc/state` is readable, it also erases the catalog rows of finished table removals, like every round.
- It drops every condemned row. Pending deletions of the pool start over. Deletion intents stay.
- It does not reclaim a blob that no reference names after it, unless the blob still has a deletion intent: a later intent sweep picks that one up. `cas-fsck` counts the others in `blobs_unaccounted`.
- Parts removed after a table's last regular round can stay as `manifests_unreferenced` and `blobs_unaccounted` for tables it counts at the end of their ref log. The server log names each such table: ``CAS GC rebuild: namespace '<ns>' is rebuilt at the end of its ref chain``, with the reason.
- It does not free a blob counted in `blobs_with_stale_references`. The bytes stay.
- After it commits, rounds work again, on any server that opens the pool.

While `gc/state` does not parse, every regular round fails with `CORRUPTED_DATA`, `CANNOT_PARSE_ESCAPE_SEQUENCE` or `TOO_DEEP_RECURSION`, and the removal of a `Live` table fails too. In an `Atomic` database `DROP TABLE` returns, and the server retries the removal in the background. The rebuild replaces such a state. Do not use `DROP TABLE` to test for this damage: a drop that resumes a `Removing` table reads no `gc/state`.

For developers: what the rebuild counts and where, in [garbage collection](/antalya/cas/architecture/garbage-collection#rebuild).

### Refusals {#rebuild-refusals}

The command throws and returns no row:

| Message | Cause |
|---|---|
| `Garbage collection is not enabled on this content-addressed disk` | `cas_gc_enabled` is off on this server |
| `Content-addressed disk is opened read-only: GC rebuild is rejected` | The disk has `<readonly>true</readonly>` |
| `CAS GC rebuild refused: GC is stopped on this server; run SYSTEM CAS GC START first` | `SYSTEM CAS GC STOP` ran on this server |
| `CAS GC rebuild refused: gc/state is readable; FORCE replaces a readable baseline` | `FORCE` was not given |
| `CAS GC rebuild refused: the GC lease is held by <gc_id> on server root '<root>'; ...` | Another server holds the lease, or this server restarted and another one won it. The server root is named only when known. See the steps below |
| An `UNKNOWN_FORMAT_VERSION` error | `gc/state` was written by a newer server, or has an older pool format. It is never replaced |

When the lease is held elsewhere:

1. Find the holder: `leader_gc_id` and `leader_server_root_id` in `system.cas_gc`, and the server whose `gc_id` equals `leader_gc_id`.
2. On that server, run `SYSTEM CAS GC START`, then the rebuild.
3. If no server has that `gc_id`, the holder restarted. Keep a scheduler running, wait until it takes the lease, then run the command there.

### Errors of the rebuild round {#rebuild-errors}

The round fails, and its `RoundFinish` row has the error:

| Error starts with | Cause | What to do |
|---|---|---|
| `committed ref '<ns>/<ref>' names a missing or invalid part manifest` | A committed part has no readable manifest: data loss | Run `SYSTEM CAS FSCK` and [collect the evidence](/antalya/cas/operations/debugging#filing-a-bug) |
| `live precommit '<ns>/<ref>' names part manifest <key>, which cannot be read` | The manifest of an unfinished part write is lost | Run again after the writer abandons the part, or after its server mounts again and removes the precommit. If that server never returns and all its data may go: [remove the member](#sql-drop-pool-member). If the writer commits the part instead, the next run reports data loss for that ref |
| `CAS GC rebuild: the prior fold seal` ... `this pool must be recreated` | The fold seal `gc/state` adopts is `MISSING`, or `UNDECODABLE (<error>)` | Keep `GC` stopped, change nothing, [file a bug](/antalya/cas/operations/debugging#filing-a-bug). `FORCE` does not help |
| `CAS GC rebuild: gc/state names no adopted baseline and the newest fold seal` ... `this pool must be recreated` | The newest fold seal does not decode, or vanished | As above |
| `gc/state changed under the rebuild (a competing writer) — re-run` | Another writer replaced `gc/state` first | Run the command again |
| `CAS request did not complete (CAS GC rebuild: a GC round committed after the rebuild read the adopted fold seal` | A regular round committed meanwhile | Run the command again |

A failed read of a fold seal (access denied, timeout, `SlowDown`) or a seal in a newer format does not give "must be recreated". It fails with the store's error or `UNKNOWN_FORMAT_VERSION`: fix store access or upgrade the server, and run again.

Figures of a rebuild: `ReplayOwners` keys in [phase metrics](/operations/system-tables/cas_gc_log#phase-metrics).

### Output {#output-gc-rebuild}

| Column | Type | Meaning |
|---|---|---|
| `disk_name` | `String` | The disk |
| `gc_id` | `String` | `GC` id of this server's scheduler, which runs the round |
| `status` | `LowCardinality(String)` | `Queued`: accepted, not done |
| `is_forced` | `UInt8` | `1` when the queued request is forced: this command or one it joined had `FORCE` |

## `SYSTEM CAS FORGET` {#sql-forget}

Takes a stuck disk out of service on this server, for example a disk whose pool identity is lost. It works on a disk that is not `Live`.

```sql
SYSTEM CAS FORGET [ON CLUSTER cluster_name] cas
```

- **Privilege:** `SYSTEM CAS FORGET`.
- **Returns:** nothing.
- **Scope:** this server's view of one disk. It deletes nothing in the bucket and does not remove the member from the pool: that is [`DROP POOL MEMBER`](#sql-drop-pool-member).
- **After it:** the disk stays registered. Every access fails with `decommissioned by SYSTEM CAS FORGET at <time> — erasure was NOT verified; if this was a mistake the data may be intact (restart re-registers the name)`. A server restart brings the disk back.
- It stops `GC` on the disk and drops a queued rebuild.

## `SYSTEM CAS DROP POOL MEMBER` {#sql-drop-pool-member}

Removes a stopped pool member: its tables, its staging objects and its loose objects under `roots/<id>/`. The `owner`, `epoch` and `mount` objects under `gc/server-roots/<id>/` stay. Destructive: the tables it removes cannot be restored. The procedure, the wait after a hard kill and the rejoin rules are on [add and remove servers](/antalya/cas/operations/servers).

```sql
SYSTEM CAS DROP POOL MEMBER '<server_id>' FROM DISK 'cas'
```

- **Privilege:** `SYSTEM CAS DROP POOL MEMBER`.
- **Arguments:** both are quoted string literals.
- **Run it on:** one live server of the pool, once. Never with `ON CLUSTER`: every host would run it against its own disk of that name, possibly in another pool.
- **The member:** must be `Terminated` or `Fenced` in `system.cas_pool_members`. A hard-killed member shows `Live` or `Expired` until the `GC` leader fences it. A member whose mount lease object (`mount`) is absent, while its `owner` and `epoch` exist, is also claimed.
- **Before you run it:** do [the checks](/antalya/cas/operations/servers#remove-checks). Removing `a` also removes a member `a/b`.
- **Space:** it removes references only. `GC` deletes the blobs in later rounds.
- **Returns:** one [row](#output-drop-pool-member), with some failures as `warnings`. An exception can stop the run after part of the work: then there is no row.
- **Repeat:** a rerun finishes tables already `Removing`. Rerun only under the rules on [add and remove servers](/antalya/cas/operations/servers#rerun-rule).

Refusals:

| Message starts with | Code | Cause |
|---|---|---|
| `SYSTEM CAS DROP POOL MEMBER: disk '<disk>' is not a content-addressed disk` | `BAD_ARGUMENTS` | Wrong disk |
| `Content-addressed disk is opened read-only: SYSTEM CAS DROP POOL MEMBER is rejected` | `READONLY` | The disk is read-only |
| `server_root_id '<id>' contains '/'` | `BAD_ARGUMENTS` | Ids with `/` cannot be removed |
| `CAS decommission '<id>': pool member is alive or contended` | `ABORTED` | The member is not terminal yet. The message names the holder. Wait for the fence, then run again |
| `CAS decommission '<id>': the owner is now server_uuid=...` | `ABORTED` | Another server took the id meanwhile. Nothing was removed |
| `CAS decommission '<id>': the owner was rewritten between the claim and the tombstone` | `ABORTED` | A rerun or a rejoin raced. Nothing was removed. Read the row of the id and follow the [rerun rule](/antalya/cas/operations/servers#rerun-rule) |

The offline twin is [`cas-drop-member`](/antalya/cas/reference/tools#cas-drop-member).

### Output {#output-drop-pool-member}

The counts describe the work of this run, whatever `status` is.

| Column | Type | Meaning |
|---|---|---|
| `disk_name` | `String` | SQL result only. The disk |
| `server_root_id` | `String` | The member removed |
| `status` | `LowCardinality(String)` | `Ok`: removal verified. `RetirementUnverified`: the run stopped before that; `warnings` say why |
| `warnings` | `Array(String)` | Per-object failures and notes |
| `namespaces_removed` | `UInt64` | Tables this run dropped. A `Creating` row goes at once; the others stay `Removing` until `GC` deletes them |
| `namespaces_already_removed` | `UInt64` | Catalog rows already `Removing`. Their refs are not in the counts below |
| `namespaces_pending_gc` | `UInt64` | Catalog rows `GC` still has to delete. They need no rerun |
| `refs_removed` | `UInt64` | Committed refs of the member removed |
| `precommits_removed` | `UInt64` | Precommits of the member removed |
| `manifests_deleted` | `UInt64` | Leftover manifests of the member deleted |
| `staging_objects_deleted` | `UInt64` | Staging objects of the member deleted |
| `mount_objects_deleted` | `UInt64` | Loose objects of the member under `roots/<id>/` deleted. Never the mount lease object |

All pages: [overview](/antalya/cas).
