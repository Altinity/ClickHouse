---
description: 'System table containing a per-decision event log for the content-addressed (CAS) MergeTree writer and garbage collector.'
sidebar_label: 'cas_log'
sidebar_position: 32
slug: /operations/system-tables/cas_log
title: 'system.cas_log'
doc_type: 'reference'
---

## Description {#description}

The `system.cas_log` table has one row per decision of the content-addressed (CAS) MergeTree storage:
part writes, blob uploads and reuse, ref changes, mount claims and lease renewals, and the garbage
collector's decisions on blobs, manifests and namespaces. It complements
[`system.cas_gc_log`](/operations/system-tables/cas_gc_log), which has one row per GC round and phase.

Every fact of a row is in a typed column. Select rows with `event_type`, `status` and `reason`;
[sentences](#sentences) explains each combination.

The table is created only if the `cas_log` server setting is specified (it is enabled by default in the
shipped `config.xml`).

An `INSERT` that gives up at the part-manifest upload or the blob publish writes no row of its own: `CASRequestGaveUp` and `CASBlobPublishGaveUp` count it, and the failed query is in `system.query_log` and `system.text_log`. A mount renewal that gives up writes a failed `MountLeaseRenew` row.

Zero counts and false flags are valid measured values. NULL means no value is available for this row, including unmeasured, unknown, or inapplicable values. Non-nullable coordinates may use documented zero or empty sentinels. Partial-scan counts may be lower bounds.

A disk mounts before the server creates its system logs. Rows emitted before the log starts, such as
`MountClaim`, wait in the log's queue. When the log starts, they enter its normal flush cycle and are written at
the next flush: after `flush_interval_milliseconds`, at the size threshold, or on `SYSTEM FLUSH LOGS`. The queue takes
its settings from the `cas_log` section as read when it is first created, and keeps them until restart. A CAS disk
mount creates it, or the log itself if no mount did. It holds at most
`max_size_rows` rows. Rows above that are dropped. The number of dropped rows is written to the server log when
the queue is next drained, so not at all if the log never starts. A server whose system logs never start keeps
the rows in memory until it exits and never writes them. `clickhouse-disks` and `clickhouse-local` keep no rows
emitted before their logs start. Rows emitted after the log has shut down, while the server stops, are dropped and
not counted.

## Columns {#columns}

- `hostname` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — Host name of the server that made the row.
- `event_date` ([Date](/sql-reference/data-types/date)) — Event date.
- `event_time` ([DateTime](/sql-reference/data-types/datetime)) — Time the row was delivered; see `thread_id`.
- `event_time_microseconds` ([DateTime64(6)](/sql-reference/data-types/datetime64)) — Delivery time with microseconds precision.
- `query_id` ([String](/sql-reference/data-types/string)) — Query of the thread that emitted the row, for correlation with [`system.query_log`](/operations/system-tables/query_log); empty on a background thread such as GC or the lease renewer. A row of work done on another thread, and a row another thread delivered, can carry a different or no query id; use `build_id` and `gc_round_attempt_id`.
- `thread_id` ([UInt64](/sql-reference/data-types/int-uint)) — OS thread that delivered the row. When several threads emit at once, one of them delivers the rows of the others.
- `thread_name` ([String](/sql-reference/data-types/string)) — Name of the thread that delivered the row; see `thread_id`.
- `event_type` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — What happened; see [event types](#event-types).
- `status` ([Enum8](/sql-reference/data-types/enum)) — `Ok`, `Skipped`, `Conflict`, `Deferred` or `Failed`; see [statuses](#statuses).
- `reason` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — The condition that gave the event its status; empty when there is none beyond the event itself. See [reasons](#reasons).
- `error_code` ([Int32](/sql-reference/data-types/int-uint)) — Exception code of a `Failed` row, or of a `Conflict` row that has one. `0` otherwise, also on a `Failed` row whose `reason` names the failure without an exception.
- `error` ([String](/sql-reference/data-types/string)) — Runtime detail of the event, such as an exception message.
- `disk_name` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — Content-addressed disk the event belongs to.
- `server_root_id` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — Server root the event is about: the fenced or removed member on a row about another pool member, otherwise the server that made the row. The server that made the row is `hostname` with `disk_name`.
- `namespace` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — Namespace of the table the event concerns. For a table in an `Atomic` database it holds the table UUID: `toUUIDOrNull(extract(namespace, '/store/[0-9a-f]{3}/([0-9a-f-]{36})'))`.
- `namespace_life_id` ([String](/sql-reference/data-types/string)) — Incarnation of the namespace, 32 lowercase hex characters.
- `ref_name` ([String](/sql-reference/data-types/string)) — Part name (ref) the event concerns. On a `RefMove`, the new name.
- `manifest_id` ([String](/sql-reference/data-types/string)) — Manifest, as `<writer_epoch>:<build_sequence>:<manifest_ordinal>`. Unique within `namespace`.
- `build_id` ([String](/sql-reference/data-types/string)) — Part write the event belongs to, 32 lowercase hex characters.
- `ref_log_id` ([String](/sql-reference/data-types/string)) — Ref-log record, as `<writer_epoch>-<ref_sequence>` with 16 lowercase hex digits each.
- `blob_hash` ([String](/sql-reference/data-types/string)) — Blob content hash, as `<algorithm>:<hex>`.
- `object_key` ([String](/sql-reference/data-types/string)) — Store key of the object involved.
- `object_version` ([String](/sql-reference/data-types/string)) — Version of the stored object involved, as `<dialect>:<value>` (for example `etag:"a1b2c3"` on S3-compatible stores, `generation:1234` on GCS). A `BlobWrite` row has none: the upload does not return the version it wrote.
- `writer_epoch` ([UInt64](/sql-reference/data-types/int-uint)) — Writer epoch the operation claims or works in.
- `old_ref_name` ([String](/sql-reference/data-types/string)) — Previous part name of a `RefMove`. A search by a part's earlier name must match this column.
- `old_manifest_id` ([String](/sql-reference/data-types/string)) — Manifest a `RefRepoint` replaced, in the form of `manifest_id`.
- `old_object_version` ([String](/sql-reference/data-types/string)) — Earlier version of the object, in the form of `object_version`.
- `old_writer_epoch` ([UInt64](/sql-reference/data-types/int-uint)) — Writer epoch that occupied the mount slot, on a mount conflict or reclaim.
- `gc_round_number` ([UInt64](/sql-reference/data-types/int-uint)) — GC round; `0` outside GC.
- `gc_round_attempt_id` ([String](/sql-reference/data-types/string)) — GC round attempt; joins the round attempt id of [`system.cas_gc_log`](/operations/system-tables/cas_gc_log).
- `gc_condemn_round_number` ([UInt64](/sql-reference/data-types/int-uint)) — GC round that condemned the blob.
- `remount_number` ([UInt64](/sql-reference/data-types/int-uint)) — Ordinal of the remount the event belongs to.
- `lease_renewal_number` ([UInt64](/sql-reference/data-types/int-uint)) — Sequence of the mount lease renewal.
- `lease_write_id` ([String](/sql-reference/data-types/string)) — Write attempt of the mount lease renewal.
- `payload_bytes` ([Nullable(UInt64)](/sql-reference/data-types/nullable)) — Data bytes the object carries. On a manifest row with `is_files_truncated = 0`, `payload_bytes = arraySum(files.payload_bytes)`.
- `stored_bytes` ([Nullable(UInt64)](/sql-reference/data-types/nullable)) — Bytes stored: for a blob `payload_bytes` plus the blob header, for a manifest its encoded body.
- `duration_microseconds` ([Nullable(UInt64)](/sql-reference/data-types/nullable)) — Duration of the operation, measured with millisecond precision.
- `attempts` ([Nullable(UInt64)](/sql-reference/data-types/nullable)) — Attempts made for the thing the row reports; `NULL` when not counted. A read or `HEAD` counts requests sent, a write counts write attempts (the reads that settle a write are not counted), and a `NamespaceFoldHold` row counts hold attempts. By event:
    - `ManifestWrite`: write attempts of the manifest `PUT`.
    - `ManifestRead`: `GET` requests sent for the manifest. Rows exist only for reads that failed; a read that needed retries and then succeeded leaves no row.
    - `BlobWrite`, `BlobReuse`, `BlobIntentObserve`: publications (`PUT`, multipart upload or server-side copy) the part write sent for the blob so far. `NULL` when it sent none. A `BlobReuse` with `attempts = 1` means an earlier publication of this write failed and the next `HEAD` found the body: that publication landed, or another writer's did. `HEAD` requests are not counted here; see `BlobProbe`.
    - `BlobProbe`: `HEAD` requests sent. At least `2` on an `Ok` row.
    - `NamespaceFoldHold`: hold attempts. `1` on the first round of a hold, and two more than the carried retry count while the hold stays at one position.
    - `PrecommitAdd`, `RefPublish`, `RefRepoint`, `RefMove`, `RefDrop`, `PrecommitRemove`: write attempts of the ref-log append that carried the change. Rows with the same `ref_log_id` share the value; do not sum it over rows. `NULL` on `PrecommitRemove` with `reason` `ObjectAbsent` or `WriterSuperseded`.
    - `MountRelease`: write attempts of the slot write.
    - `MountLeaseRenew`: write attempts of the renewal.
    - `MountClaim`, `MountFence`: `NULL`; not counted.
- `transport` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — How a `BlobWrite` sent the body: `streaming` or `server_side_copy`.
- `files_count` ([UInt64](/sql-reference/data-types/int-uint)) — Files of the manifest. The full count, also when `files` is cut.
- `is_files_truncated` ([UInt8](/sql-reference/data-types/int-uint)) — `1` when `files` was cut to [`cas_log_max_manifest_entries`](/antalya/cas/configuration#server-settings).
- `files` ([Nested](/sql-reference/data-types/nested-data-structures/nested)) — Files of the manifest, at most `cas_log_max_manifest_entries`:
    - `files.name` ([String](/sql-reference/data-types/string)) — Path of the file in the part.
    - `files.storage` ([Enum8](/sql-reference/data-types/enum)) — `inline`: the bytes are in the manifest. `blob`: the bytes are in a blob.
    - `files.payload_bytes` ([UInt64](/sql-reference/data-types/int-uint)) — Data bytes of the file.
    - `files.blob_hash` ([String](/sql-reference/data-types/string)) — Blob hash of a `blob` file; empty for an `inline` file.

## Event types {#event-types}

| `event_type` | Meaning |
|---|---|
| `BuildStart` | A part write began. |
| `BlobIntentObserve` | A part write found a body marked for deletion and will not reuse it. |
| `BlobProbe` | A blob `HEAD` before an upload needed retries, or gave up. |
| `BlobRead` | A read of a blob body that a part manifest names failed because the store does not have the body. |
| `BlobReuse` | A part write found the body present and uploaded nothing. |
| `BlobWrite` | A part write uploaded a blob body. |
| `ManifestWrite` | A part manifest was written. |
| `PrecommitAdd` | An unfinished part was recorded, so GC keeps its blobs. |
| `RefPublish` | A part became visible under its name. |
| `RefRepoint` | A committed part was pointed at a new manifest. |
| `RefMove` | A committed part was renamed. |
| `RefDrop` | A committed part was removed. |
| `BuildAbort` | A part write ended without a confirmed publish. After a lost promote reply the part may have been published anyway; read the ref to tell. |
| `PrecommitRemove` | The record of an unfinished part was removed. |
| `ManifestRead` | A read could not use a manifest. |
| `ManifestActivate` | GC accepted, in this attempt, a record that makes a part use the manifest. |
| `ManifestRelease` | GC accepted, in this attempt, a record after which nothing uses the manifest. |
| `BlobCondemn` | GC found a blob unreferenced and marked it for deletion. |
| `BlobDeleteSchedule` | GC confirmed a deletion; a later round deletes the body. |
| `BlobSpare` | A condemned blob was referenced again and GC left it alone. |
| `BlobDelete` | GC deleted the body of a condemned blob. |
| `BlobIntentAdopt` | GC took over a deletion intent it had no record of. |
| `BlobIntentDelete` | GC deleted a deletion intent. |
| `BlobHeaderValidate` | GC met a blob body shorter than the blob header. |
| `ManifestDelete` | GC deleted a manifest body. |
| `NamespaceFoldHold` | GC stopped reading the reference changes of a namespace at one record. |
| `PrecommitSkip` | GC ignored the record of an unfinished part whose writer is proven gone. |
| `MountFence` | The GC leader fenced a mount whose lease expired. |
| `GCStateRebuild` | `SYSTEM CAS GC REBUILD` rebuilt the GC state, or refused or failed to. |
| `MountClaim` | A server took, or failed to take, its mount slot. |
| `MountLeaseRenew` | A lease renewal that needed a retry, or ended without the lease. |
| `MountRemount` | A server tried to take its mount again after losing the lease. |
| `MountRelease` | A server gave up its mount. |
| `ForeignInterferenceDetect` | The server found an object only another writer in its slot could have made. |
| `PoolMemberRemoveStart` | Removal of a pool member began. |
| `NamespaceRemove` | A namespace of a removed pool member was marked for removal. |
| `PoolMemberRemove` | Removal of a pool member ended. |

`SYSTEM CAS DROP POOL MEMBER` writes `PoolMemberRemoveStart`, one `NamespaceRemove` per removed namespace and `PoolMemberRemove`, plus the mount rows of its claim of the member's slot. All of them carry the removed member's `server_root_id`; `hostname` names the server that ran the statement. A failure to write a row is logged and never changes the removal. The offline `cas-drop-member` tool writes no rows.

A failed write statement can leave successful `BlobWrite` and `ManifestWrite` rows: objects are written before the
part is published. Follow `build_id` to the publish row, and read the statement result in
[`system.query_log`](/operations/system-tables/query_log).

GC rows describe one round attempt. An attempt that does not commit can be followed by another that
writes the same rows again; `gc_round_attempt_id` tells the attempts apart.

## Statuses {#statuses}

| `status` | Meaning |
|---|---|
| `Ok` | The operation `event_type` names was done. |
| `Skipped` | The operation was not attempted, for the reason in `reason`. |
| `Conflict` | Another actor's state prevented the operation. |
| `Deferred` | The operation was not done now and is retried without intervention. |
| `Failed` | An error, including every established corruption. |

## Reasons {#reasons}

| `reason` | Because |
|---|---|
| empty | no condition beyond the event itself |
| `AttemptRetried` | the renewal took more than one attempt |
| `BlobReferencedAgain` | the blob is referenced again |
| `BlobReferencedByManifest` | a published manifest already references the blob |
| `BodyAbsentOrReplaced` | the intent's body is gone or has another version |
| `CheckpointInvalid` | the ref-log checkpoint cannot be decoded |
| `DelayDisabled` | the operator disabled the reclaim delay |
| `ErrorPermanent` | a retry cannot fix the error |
| `FenceLost` | the mount fence was already lost |
| `ForgetInProgress` | the disk is being forgotten |
| `GcLeaseHeld` | another GC leader holds the GC lease |
| `GcStateHealthy` | the GC state is healthy and `FORCE` was not given |
| `GcStateInvalid` | the GC state cannot be decoded |
| `HeldManifestMissing` | a carried hold names a manifest body missing in an earlier round |
| `HolderEpochDiffers` | the slot holds another writer epoch of this server |
| `HolderEpochNewer` | the slot holds a newer writer epoch of this server |
| `HolderEpochSame` | another process wrote the slot with this writer epoch |
| `HolderFenced` | the older holder was fenced by GC |
| `HolderForeign` | another server holds the slot |
| `HolderMaybeAlive` | the holder is not proven dead |
| `HolderObservedDead` | the holder stopped renewing for the observation threshold |
| `HolderRetired` | the holder is a retired member this server now owns |
| `HolderShutDown` | the older holder released the slot cleanly |
| `IntentPresent` | the present body has a deletion intent |
| `LeaseDeadlineExceeded` | the lease deadline passed |
| `ManifestIdMismatch` | the body names another manifest |
| `ManifestInvalid` | the manifest body cannot be decoded |
| `ManifestMissing` | a manifest a committed part uses is missing |
| `ManifestNamespaceMismatch` | the body belongs to another namespace |
| `MemberRejoined` | a server rejoined a removed member under a new UUID |
| `NamespaceRemoved` | the owning namespace was removed |
| `ObjectAbsent` | the object is not in the store |
| `OutcomeReadBack` | the outcome was unknown and a read proved it |
| `OutcomeUnresolved` | neither the write nor the read established the outcome |
| `OwnerChanged` | another server or a later start owns the server root |
| `OwnerRetired` | the owner object belongs to a retired member |
| `PoolIdentityLost` | the pool identity objects are gone |
| `PoolReplaced` | another pool lives at the prefix |
| `PoolStateUnknown` | the pool state could not be established |
| `PoolUnreachable` | the pool identity could not be read |
| `PoolVanished` | the pool is gone for good |
| `PrecommitManifestPending` | the manifest of an unfinished part is missing. Despite the name, it is not still being written: it was written and then lost |
| `RefLogGap` | a ref-log record is missing below a witness |
| `RefLogInvalid` | a ref-log record cannot be decoded |
| `RefLogSealUnconsumed` | an older incarnation's records end without a closing record |
| `RefLogWitnessLost` | a record proving later records exist disappeared |
| `ReleasedManifestMissing` | the manifest of a removed part is missing |
| `RequestDeadlineExceeded` | the request deadline passed |
| `RetirementUnverified` | the removal could not confirm the member retired |
| `ServerStopping` | the server is shutting down |
| `SlotAbsent` | the mount slot was empty |
| `SlotFenced` | the GC leader fenced the mount slot |
| `SlotOwnedBySelf` | the slot holds this server's own fresh claim |
| `SlotStateUncertain` | the slot advanced past this incarnation's sequence |
| `VersionUnrecognized` | the body's version names no incarnation |
| `WriterDead` | the writer is proven gone |
| `WriterSuperseded` | a newer writer epoch replaced the writer |

One server start can write several `MountClaim` rows. To count claims, use
`status = 'Ok' AND reason NOT IN ('SlotOwnedBySelf', 'MemberRejoined', 'OwnerRetired')`.
A `SYSTEM CAS DROP POOL MEMBER` statement also writes a `MountClaim` row under the removed member's `server_root_id`; exclude it by `hostname` or by the `PoolMemberRemoveStart` row of the same run.

## Writer decisions on a present blob {#writer-decisions}

A writer that finds a blob body already in the pool reads the [deletion intent](/antalya/cas/architecture/blob-protocol#deletion-intent)
of that version and writes one of these rows:

| `event_type` | `reason` | Meaning |
|---|---|---|
| `BlobReuse` | | No intent exists for the body's version: the writer reused the body and uploaded nothing |
| `BlobReuse` | `BlobReferencedByManifest` | A published manifest already references the blob: the writer reused it and uploaded nothing |
| `BlobIntentObserve` | | An intent exists: `GC` may be about to delete the body, so the writer does not reuse it |
| `BlobWrite` | | The writer uploaded a body that was absent |
| `BlobWrite` | `IntentPresent` | The writer uploaded a fresh body because the present one has a deletion intent |
| `BlobWrite` | `VersionUnrecognized` | The writer uploaded a fresh body because the present one's version names no incarnation, so it can never be reused |

## Retried blob `HEAD` {#blob-head-retries}

Before it uploads a blob, a part write sends a `HEAD`. A `HEAD` answered on its first attempt, found or absent, writes no row.

- A `HEAD` that failed and was retried writes an `Ok` / `AttemptRetried` row with `attempts >= 2`. Any store error that is not a definite refusal is retried: an attempt timeout, throttling, a 5xx or a connection error. A first-attempt timeout that is reissued at once counts too.
- A `HEAD` that failed on every attempt and gave up writes a `Failed` / `RequestDeadlineExceeded` row. `attempts` is the number of attempts made, `error_code` and `error` are set, and the part write then fails with that error. A lost fence or a stopped query writes no row.
- A blob whose upload is retried can have several rows.

```sql
SELECT event_time_microseconds, query_id, blob_hash, status, attempts, duration_microseconds, error
FROM system.cas_log
WHERE event_type = 'BlobProbe' AND event_time BETWEEN {from:DateTime} AND {to:DateTime}
ORDER BY event_time_microseconds
```

On a healthy store the table has no `BlobProbe` rows. When the upload continues, the next row of the same `(query_id, blob_hash)` is `BlobWrite` (the `HEAD` saw the body absent) or `BlobReuse` / `BlobIntentObserve`. An upload that ends after the `HEAD`, for example on a size mismatch, writes none of them.

## Missing blob bodies {#missing-blob-bodies}

A read of a part file whose blob body the store reports as absent writes one `BlobRead` / `Failed` / `ObjectAbsent` row, and the reader still gets its original exception. `error` holds the store's message with the bucket and key. `query_id` is empty on background threads such as merges and part checks.

- A mounted pool writes at most 16 rows in each fixed 60-second window, so up to 32 rows can fall within one minute when it straddles a window boundary. A remount starts a new budget. `CASBlobReadAbsent` counts every failed read; `CASBlobReadAbsentRowsSuppressed` counts the rows not written. One key that is retried can use the whole minute's budget; the counter still counts every read.
- A body that the filesystem cache still serves is not a failed read.
- Only S3-compatible stores are covered.
- Not covered: reads inside a write transaction, `BACKUP` to S3 by server-side copy or by its raw-object fallback, manifest and GC reads (they have their own events), Azure, and a prefetch that failed and that nobody consumed (the server logs it at `Error` level).

```sql
SELECT event_time, disk_name, namespace, ref_name, files.name, blob_hash, object_key, error_code, query_id
FROM system.cas_log WHERE event_type = 'BlobRead' AND reason = 'ObjectAbsent' ORDER BY event_time
```

## Order and time of the condemn chain {#condemn-chain-order}

The events of one blob's condemn chain keep their order. A chain's events are written together. Above `1` in `cas_gc_io_concurrency`, events of a later blob can precede the chain of an earlier blob whose job has not answered. The `event_time` of a chain is the time the round thread takes the blob's answer, not the time of the request. A job that failed leaves no event. See [`cas_gc_io_concurrency`](/antalya/cas/configuration).

## GC decisions on deletion intents {#gc-intent-events}

`GC` writes these rows for the [deletion intents](/antalya/cas/architecture/blob-protocol#deletion-intent) of
blobs. `blob_hash` is the blob and `gc_round_number` is the round that decided.

| `event_type` | `status` | `reason` | Meaning |
|---|---|---|---|
| `BlobIntentDelete` | `Ok` | | An intent was removed after the version it names was gone |
| `BlobIntentDelete` | `Ok` | `BlobReferencedAgain` | An intent was removed because the blob is referenced again |
| `BlobIntentAdopt` | `Ok` | | `GC` took over an intent it had no record of; the body shows the intent's version |
| `BlobIntentAdopt` | `Ok` | `BodyAbsentOrReplaced` | `GC` took over an intent whose body is absent or has another version |
| `BlobDelete` | `Skipped` | `ObjectAbsent` | The body of a condemned blob was already absent, so no delete was sent |
| `BlobHeaderValidate` | `Failed` | empty or `BlobReferencedAgain` | `GC` met a blob body shorter than the blob header and deletes nothing. `BlobReferencedAgain`: the blob is referenced again, so its row was dropped and its intent kept. `object_version` and `stored_bytes` describe the body |

## Sentences {#sentences}

One sentence for each (`event_type`, `status`, `reason`) the server writes.

| `event_type` | `status` | `reason` | Sentence |
|---|---|---|---|
| `BlobCondemn` | `Ok` |  | GC found a blob unreferenced and marked it for deletion. |
| `BlobCondemn` | `Skipped` | `ObjectAbsent` | GC found an unreferenced blob already absent; nothing to condemn. |
| `BlobCondemn` | `Skipped` | `VersionUnrecognized` | GC found an unreferenced blob whose version cannot be condemned; it is never deleted. |
| `BlobDelete` | `Conflict` |  | A writer stored the blob again, so GC deleted nothing. |
| `BlobDelete` | `Ok` |  | GC deleted the body of a condemned blob. |
| `BlobDelete` | `Ok` | `ObjectAbsent` | GC sent the delete of a condemned blob and the store answered that the body was already absent. |
| `BlobDelete` | `Skipped` | `ObjectAbsent` | The body of the condemned blob was already absent. |
| `BlobDeleteSchedule` | `Ok` |  | GC confirmed the deletion of a condemned blob; a later round deletes the body. |
| `BlobHeaderValidate` | `Failed` | `BlobReferencedAgain` | GC found a blob body shorter than the blob header; the blob is referenced again, so GC keeps its deletion intent and deletes nothing. |
| `BlobHeaderValidate` | `Failed` |  | GC found a blob body shorter than the blob header; it neither condemns nor deletes it. |
| `BlobIntentAdopt` | `Ok` | `BodyAbsentOrReplaced` | GC took over a deletion intent whose body is already gone or replaced. |
| `BlobIntentAdopt` | `Ok` |  | GC found a deletion intent it had no record of and took it over. |
| `BlobIntentDelete` | `Ok` | `BlobReferencedAgain` | GC deleted a deletion intent because the blob is referenced again. |
| `BlobIntentDelete` | `Ok` |  | GC deleted a deletion intent whose body is gone. |
| `BlobIntentObserve` | `Ok` |  | A part write found a body marked for deletion and will not reuse it. |
| `BlobProbe` | `Failed` | `RequestDeadlineExceeded` | The `HEAD` of a blob failed on every attempt until its request window or lease budget ran out (a lost fence or a stopped query writes no row); the part write fails with the same error. |
| `BlobProbe` | `Ok` | `AttemptRetried` | The `HEAD` of a blob needed more than one attempt; when the upload continues, the next row of the same blob in this query shows what it found. |
| `BlobRead` | `Failed` | `ObjectAbsent` | The store answered that the body of a blob named by a part manifest is absent. One row per failed read; the reader's exception is unchanged. |
| `BlobReuse` | `Ok` | `BlobReferencedByManifest` | A part write reused a blob that a published manifest already references, without a request. |
| `BlobReuse` | `Ok` |  | A part write found the body present and uploaded nothing. |
| `BlobSpare` | `Ok` |  | A condemned blob was referenced again and GC left it alone. |
| `BlobWrite` | `Ok` | `IntentPresent` | A part write uploaded a fresh blob body because the present one is marked for deletion. |
| `BlobWrite` | `Ok` |  | A part write uploaded a blob body that was absent. |
| `BlobWrite` | `Ok` | `VersionUnrecognized` | A part write uploaded a fresh blob body because the present one has a version that cannot be reused. |
| `BuildAbort` | `Ok` | `NamespaceRemoved` | A part write stopped because its table was removed. |
| `BuildAbort` | `Ok` |  | A part write ended without a confirmed publish. After a lost promote reply the part may have been published anyway; read the ref to tell. |
| `BuildStart` | `Ok` |  | A part write began. |
| `ForeignInterferenceDetect` | `Conflict` |  | The server found an object that only another writer in its slot could have made; it fences itself and remounts. |
| `GCStateRebuild` | `Conflict` | `GcLeaseHeld` | The GC state was not rebuilt because another GC leader holds the lease. |
| `GCStateRebuild` | `Conflict` |  | The GC state was not rebuilt because another writer changed it during the rebuild. |
| `GCStateRebuild` | `Failed` | `GcStateInvalid` | The GC state rebuild stopped with an error; the GC state it found cannot be decoded. |
| `GCStateRebuild` | `Failed` |  | The GC state rebuild stopped with an error or a refusal; no installed state was confirmed. After an `unresolved` error, read [`system.cas_gc`](/operations/system-tables/cas_gc) to see what is installed. |
| `GCStateRebuild` | `Ok` |  | The GC state was rebuilt from the refs. |
| `GCStateRebuild` | `Skipped` | `GcStateHealthy` | The GC state was not rebuilt because it is healthy and `FORCE` was not given. |
| `ManifestActivate` | `Ok` |  | GC accepted, in this attempt, a record that makes a part use the manifest. |
| `ManifestDelete` | `Failed` |  | A manifest body changed after it was written; manifests are written once, so this is corruption. |
| `ManifestDelete` | `Ok` |  | GC deleted a manifest body whose part is gone. |
| `ManifestDelete` | `Ok` | `ObjectAbsent` | GC sent the delete of a manifest body and the store answered that it was already absent. |
| `ManifestDelete` | `Skipped` | `ObjectAbsent` | The manifest body was already absent. |
| `ManifestRead` | `Failed` | `ManifestIdMismatch` | A manifest body names another manifest than the reference that led to it. |
| `ManifestRead` | `Failed` | `ManifestInvalid` | A manifest body that a ref names cannot be decoded. |
| `ManifestRead` | `Failed` | `ManifestNamespaceMismatch` | A manifest body belongs to another namespace than the one that references it. |
| `ManifestRead` | `Failed` | `ObjectAbsent` | A manifest that a ref names is missing from the store. |
| `ManifestRelease` | `Ok` |  | GC accepted, in this attempt, a record after which nothing uses the manifest. |
| `ManifestWrite` | `Ok` |  | A part manifest was written. |
| `MountClaim` | `Conflict` | `HolderEpochDiffers` | The mount slot holds another incarnation of this server. |
| `MountClaim` | `Conflict` | `HolderEpochNewer` | The mount slot holds a newer incarnation of this server. |
| `MountClaim` | `Conflict` | `HolderEpochSame` | Another process of this server wrote the mount slot with the same writer epoch. |
| `MountClaim` | `Conflict` | `HolderForeign` | The mount slot is held by another server. |
| `MountClaim` | `Conflict` | `SlotFenced` | The GC leader fenced this mount; the server retries with a new writer epoch. |
| `MountClaim` | `Deferred` | `HolderMaybeAlive` | The mount slot is held by an older incarnation of this server not yet proven dead; the server waits. |
| `MountClaim` | `Ok` | `DelayDisabled` | A server reclaimed its mount slot at once because the operator allowed it; the older incarnation may still be writing. |
| `MountClaim` | `Ok` | `HolderFenced` | A server reclaimed its mount slot from an older incarnation fenced by GC. |
| `MountClaim` | `Ok` | `HolderObservedDead` | A server reclaimed its mount slot after observing the older incarnation stop renewing. |
| `MountClaim` | `Ok` | `HolderRetired` | A server reclaimed the mount slot of a removed member it now owns. |
| `MountClaim` | `Ok` | `HolderShutDown` | A server reclaimed its mount slot after a clean shutdown of the older incarnation. |
| `MountClaim` | `Ok` | `MemberRejoined` | A server rejoined a removed pool member and rewrote its mount slot. |
| `MountClaim` | `Ok` | `OwnerRetired` | A server rejoined a removed pool member and took over its owner object. |
| `MountClaim` | `Ok` | `SlotAbsent` | A server took an empty mount slot. |
| `MountClaim` | `Ok` | `SlotOwnedBySelf` | A server's lease renewer took over the mount slot the server had just claimed. |
| `MountFence` | `Ok` | `HolderObservedDead` | The GC leader fenced a mount whose holder stopped renewing for the observation threshold. |
| `MountLeaseRenew` | `Conflict` | `HolderEpochNewer` | The mount slot holds a newer incarnation of this server. |
| `MountLeaseRenew` | `Conflict` | `HolderForeign` | The mount slot is held by another server. |
| `MountLeaseRenew` | `Conflict` | `ObjectAbsent` | The mount slot disappeared while renewing; the mount is fenced. |
| `MountLeaseRenew` | `Conflict` | `SlotFenced` | The GC leader fenced this mount after its lease expired. |
| `MountLeaseRenew` | `Conflict` | `SlotStateUncertain` | The mount slot advanced under this incarnation; its state is uncertain. |
| `MountLeaseRenew` | `Failed` | `ErrorPermanent` | The mount lease renewal failed with an error a retry cannot fix; the mount is fenced. |
| `MountLeaseRenew` | `Failed` | `FenceLost` | The mount lease renewal stopped because the mount fence was already lost. |
| `MountLeaseRenew` | `Failed` | `LeaseDeadlineExceeded` | The mount lease renewal ran out of lease time; the mount is fenced. |
| `MountLeaseRenew` | `Failed` |  | The mount lease renewal failed; the mount is fenced. |
| `MountLeaseRenew` | `Failed` | `OutcomeUnresolved` | The mount lease renewal outcome could not be established; the mount is fenced. |
| `MountLeaseRenew` | `Failed` | `RequestDeadlineExceeded` | The mount lease renewal ran out of request time; the mount is fenced. |
| `MountLeaseRenew` | `Failed` | `ServerStopping` | The mount lease renewal stopped because the server is shutting down. |
| `MountLeaseRenew` | `Ok` | `AttemptRetried` | The mount lease renewal committed after a retry. The row has `attempts` and `duration_microseconds`, and an empty `error`. Filter on `event_type`, not on `status != 'Ok'`. |
| `MountLeaseRenew` | `Ok` | `OutcomeReadBack` | The mount lease renewal outcome was unknown; a read proved it committed. |
| `MountRelease` | `Ok` |  | The server gave up a mount claim refused by its owner object and fenced it, so a successor need not wait. |
| `MountRelease` | `Ok` | `ServerStopping` | The server released its mount slot on a clean shutdown. |
| `MountRemount` | `Conflict` | `HolderForeign` | The server did not remount because another server holds the mount slot. |
| `MountRemount` | `Conflict` | `OwnerChanged` | The server did not remount because another server or a later start owns this server root. |
| `MountRemount` | `Conflict` | `PoolReplaced` | The server did not remount because another pool replaced this one. |
| `MountRemount` | `Conflict` | `SlotFenced` | The server did not remount because the GC leader fenced its mount slot. |
| `MountRemount` | `Deferred` | `HolderMaybeAlive` | The mount slot is held by an incarnation of this server not yet proven dead; the remount is retried. |
| `MountRemount` | `Deferred` | `PoolStateUnknown` | The pool state could not be established; the remount is retried. |
| `MountRemount` | `Failed` |  | The remount failed with an error; it is retried. |
| `MountRemount` | `Failed` | `PoolIdentityLost` | The pool identity objects are gone; only a restart can recover. |
| `MountRemount` | `Failed` | `PoolUnreachable` | The server could not read the pool identity; the remount is retried. |
| `MountRemount` | `Ok` |  | The server took its mount again after losing the lease. |
| `MountRemount` | `Skipped` | `ForgetInProgress` | The server did not remount because the disk is being forgotten. |
| `MountRemount` | `Skipped` | `PoolVanished` | The server did not try to remount because the pool is gone for good. |
| `NamespaceFoldHold` | `Deferred` | `HeldManifestMissing` | GC still holds the reference changes of a namespace at a record whose manifest body was missing in an earlier round. |
| `NamespaceFoldHold` | `Deferred` | `PrecommitManifestPending` | GC stopped reading the reference changes of a namespace because the manifest of an unfinished part is missing; see [when the hold ends](/antalya/cas/architecture/garbage-collection#gc-anomalies). |
| `NamespaceFoldHold` | `Deferred` | `RefLogGap` | GC stopped reading the reference changes of a namespace at a missing record; it deletes nothing of the pool until the record is readable. |
| `NamespaceFoldHold` | `Deferred` | `RefLogSealUnconsumed` | GC stopped reading the reference changes of a namespace where an older incarnation's records end without a closing record. |
| `NamespaceFoldHold` | `Failed` | `CheckpointInvalid` | GC stopped reading the reference changes of a namespace because its checkpoint cannot be decoded. |
| `NamespaceFoldHold` | `Failed` | `ManifestMissing` | GC stopped reading the reference changes of a namespace because a manifest a part uses is missing. |
| `NamespaceFoldHold` | `Failed` | `RefLogInvalid` | GC stopped reading the reference changes of a namespace at a record that cannot be decoded. |
| `NamespaceFoldHold` | `Failed` | `RefLogWitnessLost` | GC stopped reading the reference changes of a namespace because a record that proved later records exist disappeared. |
| `NamespaceFoldHold` | `Failed` | `ReleasedManifestMissing` | GC stopped reading the reference changes of a namespace because the manifest of a removed part is missing. |
| `NamespaceRemove` | `Ok` |  | A namespace of a removed pool member was marked for removal. |
| `PoolMemberRemove` | `Failed` |  | The removal of a pool member stopped with an error. |
| `PoolMemberRemove` | `Failed` | `RetirementUnverified` | The pool member is not retired. Read the warnings. |
| `PoolMemberRemove` | `Ok` |  | The pool member is retired. |
| `PoolMemberRemoveStart` | `Ok` |  | Removal of a pool member began. |
| `PrecommitAdd` | `Ok` |  | An unfinished part was recorded, so GC keeps its blobs. |
| `PrecommitRemove` | `Ok` |  | A part write removed the record of its unfinished part. |
| `PrecommitRemove` | `Ok` | `WriterSuperseded` | The record of an unfinished part of an older incarnation of this server was removed. |
| `PrecommitRemove` | `Skipped` | `ObjectAbsent` | The record of the unfinished part was not there, so nothing was removed. |
| `PrecommitSkip` | `Skipped` | `WriterDead` | GC ignored the record of an unfinished part whose writer is proven gone. |
| `RefDrop` | `Ok` |  | A committed part was removed. |
| `RefMove` | `Ok` |  | A committed part was renamed; its manifest is unchanged. |
| `RefPublish` | `Ok` |  | A part became visible under its name. |
| `RefRepoint` | `Ok` |  | A committed part was pointed at a new manifest. |

## Example {#example}

```sql
SELECT
    event_time_microseconds,
    event_type,
    status,
    reason,
    ref_name,
    manifest_id,
    blob_hash,
    error
FROM system.cas_log
WHERE status != 'Ok'
ORDER BY event_time_microseconds DESC
LIMIT 10
FORMAT Vertical;
```

## See Also {#see-also}

- [`system.cas_gc_log`](/operations/system-tables/cas_gc_log) — per-round GC event log.
- [`system.cas_pool_members`](/operations/system-tables/cas_pool_members) — mount slots of the pool, one row per `server_root_id`. Join on `disk_name` and `server_root_id`: two pools can use the same root id.
- [`system.query_log`](/operations/system-tables/query_log) — correlate via `query_id`.
