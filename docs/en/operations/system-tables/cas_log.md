---
description: 'System table with one row per decision of the CAS writer and garbage collector: part writes, blob uploads, ref changes, mounts and GC deletes.'
sidebar_label: 'cas_log'
sidebar_position: 32
slug: /operations/system-tables/cas_log
title: 'system.cas_log'
doc_type: 'reference'
---

## Description {#description}

`system.cas_log` has one row per decision of the [CAS](/antalya/cas/how-it-works#glossary) storage: part writes, blob uploads and reuse, ref changes, mount claims and lease renewals, and the decisions of garbage collection (GC) on blobs, manifests and tables. [`system.cas_gc_log`](/operations/system-tables/cas_gc_log) complements it with one row per GC round and phase. Reading the table is a plain read of a log table: it sends no request to the store.

Every fact of a row is in a typed column. Select rows with `event_type`, `status` and `reason`. The [sentences](#sentences) say what each combination means.

- The table exists when the server config has a `cas_log` section ([config sections](/antalya/cas/operations/monitoring#enable-logs)). The shipped `config.xml` has it.
- A disk mounts before the server creates its system logs. Rows emitted before the log starts, such as `MountClaim`, are queued and written at the next flush.
- The queue holds at most `max_size_rows` rows. Rows above that are dropped.
- `clickhouse-disks` and `clickhouse-local` keep no rows emitted before their logs start.
- An `INSERT` that gives up at the part-manifest upload or the blob publish writes no row for that failure: `CASRequestGaveUp` and `CASBlobPublishGaveUp` count it, and the failed query is in `system.query_log` and `system.text_log`. A mount renewal that gives up writes a failed `MountLeaseRenew` row.

`NULL` means the value is not available for this row. Zero counts and false flags are measured values.

| I want to know | Go to |
|---|---|
| What a row means | [Event types](#event-types), [Sentences](#sentences) |
| What a `reason` means | [Reasons](#reasons) |
| Why a part write was slow or failed | [Retried blob `HEAD`](#blob-head-retries), [Examples](#examples) |
| A read failed because a blob body is gone | [Missing blob bodies](#missing-blob-bodies) |
| What GC did to a blob | [GC decisions on deletion intents](#gc-intent-events), [Sentences](#sentences) |

## Columns {#columns}

| Column | Type | Meaning |
|---|---|---|
| `hostname` | `LowCardinality(String)` | Host name of the server that made the row. |
| `event_date` | `Date` | Event date. |
| `event_time` | `DateTime` | Time the row was delivered; see `thread_id`. |
| `event_time_microseconds` | `DateTime64(6)` | Delivery time with microseconds precision. |
| `query_id` | `String` | Query of the thread that emitted the row, for correlation with [`system.query_log`](/operations/system-tables/query_log); empty on a background thread such as GC or the lease renewer. A row of work done on another thread, and a row another thread delivered, can carry a different or no query id; use `build_id` and `gc_round_attempt_id`. |
| `thread_id` | `UInt64` | OS thread that delivered the row. When several threads emit at once, one of them delivers the rows of the others. |
| `thread_name` | `String` | Name of the thread that delivered the row; see `thread_id`. |
| `event_type` | `LowCardinality(String)` | What happened; see [event types](#event-types). |
| `status` | `Enum8` | `Ok`, `Skipped`, `Conflict`, `Deferred` or `Failed`; see [statuses](#statuses). |
| `reason` | `LowCardinality(String)` | The condition that gave the event its status; empty when there is none beyond the event itself. See [reasons](#reasons). |
| `error_code` | `Int32` | Exception code of a `Failed` row, or of a `Conflict` row that has one. `0` otherwise, also on a `Failed` row whose `reason` names the failure without an exception. |
| `error` | `String` | Runtime detail of the event, such as an exception message. |
| `disk_name` | `LowCardinality(String)` | Content-addressed disk the event belongs to. |
| `server_root_id` | `LowCardinality(String)` | Server root the event is about: the fenced or removed member on a row about another pool member, otherwise the server that made the row. The server that made the row is `hostname` with `disk_name`. |
| `namespace` | `LowCardinality(String)` | Namespace of the table the event concerns. It starts with the server id of the server that owns the table. For a table in an `Atomic` database it holds the table UUID: `toUUIDOrNull(extract(namespace, '/store/[0-9a-f]{3}/([0-9a-f-]{36})'))`. |
| `namespace_life_id` | `String` | Incarnation of the namespace, 32 lowercase hex characters. |
| `ref_name` | `String` | Part name (ref) the event concerns. On a `RefMove`, the new name. |
| `manifest_id` | `String` | Manifest, as `<writer_epoch>:<build_sequence>:<manifest_ordinal>`. Unique within `namespace`. |
| `build_id` | `String` | Part write the event belongs to, 32 lowercase hex characters. |
| `ref_log_id` | `String` | Ref-log record, as `<writer_epoch>-<ref_sequence>` with 16 lowercase hex digits each. |
| `blob_hash` | `String` | Blob content hash, as `<algorithm>:<hex>`. |
| `object_key` | `String` | Store key of the object involved. |
| `object_version` | `String` | Version of the stored object involved, as `<dialect>:<value>` (for example `etag:"a1b2c3"` on S3-compatible stores, `generation:1234` on GCS). A `BlobWrite` row has none: the upload does not return the version it wrote. |
| `writer_epoch` | `UInt64` | Writer epoch the operation claims or works in. |
| `old_ref_name` | `String` | Previous part name of a `RefMove`. A search by a part's earlier name must match this column. |
| `old_manifest_id` | `String` | Manifest a `RefRepoint` replaced, in the form of `manifest_id`. |
| `old_object_version` | `String` | Earlier version of the object, in the form of `object_version`. |
| `old_writer_epoch` | `UInt64` | Writer epoch that occupied the mount slot, on a mount conflict or reclaim. |
| `gc_round_number` | `UInt64` | GC round; `0` outside GC. |
| `gc_round_attempt_id` | `String` | GC round attempt; joins the round attempt id of [`system.cas_gc_log`](/operations/system-tables/cas_gc_log). |
| `gc_condemn_round_number` | `UInt64` | GC round that condemned the blob. |
| `remount_number` | `UInt64` | Ordinal of the remount the event belongs to. |
| `lease_renewal_number` | `UInt64` | Sequence of the mount lease renewal. |
| `lease_write_id` | `String` | First 12 hex digits of the write attempt id of the mount lease renewal. Correlate with `server_root_id`, `writer_epoch` and `lease_renewal_number`. |
| `payload_bytes` | `Nullable(UInt64)` | Data bytes the object carries. On a manifest row with `is_files_truncated = 0`, `payload_bytes = arraySum(files.payload_bytes)`. |
| `stored_bytes` | `Nullable(UInt64)` | Bytes stored: for a blob `payload_bytes` plus the blob header, for a manifest its encoded body. |
| `duration_microseconds` | `Nullable(UInt64)` | Duration of the operation in microseconds. Some events measure it in whole milliseconds. |
| `attempts` | `Nullable(UInt64)` | Attempts made for the thing the row reports. `NULL` when not counted. A read or `HEAD` counts requests sent, a write counts write attempts (the reads that settle a write are not counted), a `NamespaceFoldHold` row counts hold attempts. See [Attempts by event](#attempts). |
| `transport` | `LowCardinality(String)` | How a `BlobWrite` sent the body: `streaming` or `server_side_copy`. |
| `files_count` | `UInt64` | Files of the manifest. The full count, also when `files` is cut. |
| `is_files_truncated` | `UInt8` | `1` when `files` was cut to [`cas_log_max_manifest_entries`](/antalya/cas/configuration#server-settings). |
| `files` | `Nested` | Files of the manifest, at most `cas_log_max_manifest_entries`. Each subcolumn below is an array, in the same order: `Array(String)`, `Array(Enum8)`, `Array(UInt64)`, `Array(String)`. |
| `files.name` | `String` | Path of the file in the part. |
| `files.storage` | `Enum8` | `inline`: the bytes are in the manifest. `blob`: the bytes are in a blob. |
| `files.payload_bytes` | `UInt64` | Data bytes of the file. |
| `files.blob_hash` | `String` | Blob hash of a `blob` file; empty for an `inline` file. |

### Attempts by event {#attempts}

| `event_type` | `attempts` counts |
|---|---|
| `ManifestWrite` | Write attempts of the manifest `PUT`. |
| `ManifestRead` | `GET` requests sent for the manifest. Rows exist only for reads that failed: a read that needed retries and then succeeded leaves no row. |
| `BlobWrite`, `BlobReuse`, `BlobIntentObserve` | Publications the part write sent for the blob so far: `PUT`, multipart upload or server-side copy. `NULL` when it sent none. `HEAD` requests are not counted here: see `BlobProbe`. `BlobReuse` with `attempts = 1`: an earlier publication of this write failed, and the next `HEAD` found the body. That publication landed, or another writer's did. |
| `BlobProbe` | `HEAD` requests sent. At least `2` on an `Ok` row. |
| `NamespaceFoldHold` | Hold attempts. `1` on the first round of a hold, and two more than the carried retry count while the hold stays at one position. |
| `PrecommitAdd`, `RefPublish`, `RefRepoint`, `RefMove`, `RefDrop`, `PrecommitRemove` | Write attempts of the ref-log append that carried the change. Rows with the same `ref_log_id` share the value: do not sum it over rows. `NULL` on `PrecommitRemove` with `reason` `ObjectAbsent` or `WriterSuperseded`. |
| `MountRelease` | Write attempts of the lease write. |
| `MountLeaseRenew` | Write attempts of the renewal. |
| `MountClaim`, `MountFence` | `NULL`: not counted. |

## Event types {#event-types}

| `event_type` | Meaning |
|---|---|
| `BuildStart` | A part write began. |
| `BlobIntentObserve` | A part write found a body marked for deletion and will not reuse it. |
| `BlobProbe` | A blob `HEAD` before an upload needed retries, or gave up. |
| `BlobRead` | A read of a blob body that a part manifest names failed because the store does not have the body. |
| `BlobReuse` | A part write found the body present and uploaded nothing. |
| `BlobWrite` | A part write uploaded a blob body that was absent. |
| `ManifestWrite` | A part manifest was written. |
| `PrecommitAdd` | An unfinished part was recorded, so GC keeps its blobs. |
| `RefPublish` | A part became visible under its name. |
| `RefRepoint` | A committed part was pointed at a new manifest. |
| `RefMove` | A committed part got a new name. Its manifest is unchanged. |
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
| `BlobIntentDelete` | GC deleted a deletion intent: the body it names is gone, or the blob is referenced again. |
| `BlobHeaderValidate` | GC met a blob body shorter than the blob header. |
| `ManifestDelete` | GC deleted a manifest body whose part is gone. |
| `NamespaceFoldHold` | GC stopped reading the ref changes of a table at one record. |
| `PrecommitSkip` | GC ignored the record of an unfinished part whose writer is proven gone. |
| `MountFence` | The GC leader fenced a mount whose lease expired. |
| `MountClaim` | A server took, or failed to take, its mount lease. |
| `MountLeaseRenew` | A lease renewal that needed a retry, or ended without the lease. |
| `MountRemount` | A server tried to take its mount again after losing the lease. |
| `MountRelease` | A server gave up its mount lease: on clean shutdown, or after its claim was refused by the owner object (it fences the lease so a successor need not wait). |
| `ForeignInterferenceDetect` | The server found an object only another writer in its lease could have made. |
| `PoolMemberRemoveStart` | Removal of a pool member began. |
| `NamespaceRemove` | A table of a removed pool member was marked for removal. |
| `PoolMemberRemove` | Removal of a pool member ended. `Ok` means the member is retired. |

`SYSTEM CAS DROP POOL MEMBER` writes `PoolMemberRemoveStart`, one `NamespaceRemove` per removed table and `PoolMemberRemove`, plus the mount rows of its claim of the member's lease. All of them carry the removed member's `server_root_id`. `hostname` names the server that ran the statement. A failure to write a row is logged and never changes the removal. The offline `cas-drop-member` tool writes no rows.

A failed write statement can leave successful `BlobWrite` and `ManifestWrite` rows: objects are written before the part is published. Follow `build_id` to the publish row, and read the statement result in [`system.query_log`](/operations/system-tables/query_log).

GC rows describe one round attempt. An attempt that does not commit can be followed by another that writes the same rows again. `gc_round_attempt_id` tells the attempts apart.

## Statuses {#statuses}

| `status` | Meaning |
|---|---|
| `Ok` | The operation `event_type` names was done. |
| `Skipped` | The operation was not attempted, for the reason in `reason`. |
| `Conflict` | Another actor's state prevented the operation. |
| `Deferred` | The operation was not done now and is retried without intervention. |
| `Failed` | An error, including every established corruption. |

## Reasons {#reasons}

The set of reasons can grow. A filter must tolerate a reason it does not know. A reason that one row uses is explained in that row of the [sentences](#sentences). These reasons occur in several rows:

| `reason` | Because |
|---|---|
| `AttemptRetried` | the renewal took more than one attempt |
| `BlobReferencedAgain` | the blob is referenced again |
| `HolderEpochNewer` | the lease belongs to a newer writer epoch of this server |
| `HolderForeign` | another server holds the lease |
| `HolderMaybeAlive` | the holder is not proven dead |
| `HolderObservedDead` | the holder stopped renewing for the observation threshold |
| `ObjectAbsent` | the object is not in the store |
| `RequestDeadlineExceeded` | the request deadline passed |
| `ServerStopping` | the server is shutting down |
| `SlotFenced` | the GC leader fenced the mount lease |
| `VersionUnrecognized` | the body's version names no incarnation |

One server start can write several `MountClaim` rows. To count claims, use `status = 'Ok' AND reason NOT IN ('SlotOwnedBySelf', 'MemberRejoined', 'OwnerRetired')`. A `SYSTEM CAS DROP POOL MEMBER` statement also writes a `MountClaim` row under the removed member's `server_root_id`. Exclude it by `hostname` or by the `PoolMemberRemoveStart` row of the same run.

## Retried blob `HEAD` {#blob-head-retries}

Before it uploads a blob, a part write sends a `HEAD`. A `HEAD` answered on its first attempt, found or absent, writes no row.

- A `HEAD` that failed and was retried writes an `Ok` / `AttemptRetried` row with `attempts >= 2`. Any store error that is not a definite refusal is retried: an attempt timeout, throttling, a 5xx or a connection error. A first-attempt timeout that is reissued at once counts too.
- A `HEAD` that failed on every attempt writes a `Failed` / `RequestDeadlineExceeded` row. `attempts` is the number of attempts made, `error_code` and `error` are set, and the part write fails with that error. A lost fence or a stopped query writes no row.
- A blob whose upload is retried can have several rows.

On a healthy store the table has no `BlobProbe` rows. When the upload continues, the next row of the same `(query_id, blob_hash)` is `BlobWrite` (the `HEAD` saw the body absent), `BlobReuse` or `BlobIntentObserve`. An upload that ends after the `HEAD`, for example on a size mismatch, writes none of them.

```sql
SELECT event_time_microseconds, query_id, blob_hash, status, attempts, duration_microseconds, error
FROM system.cas_log
WHERE event_type = 'BlobProbe' AND event_time BETWEEN {from:DateTime} AND {to:DateTime}
ORDER BY event_time_microseconds
```

## Missing blob bodies {#missing-blob-bodies}

A read of a part file whose blob body the store reports as absent writes one `BlobRead` / `Failed` / `ObjectAbsent` row. The reader still gets its original exception. `error` holds the store's message with the bucket and key. `query_id` is empty on background threads such as merges and part checks.

- A mounted pool writes at most 16 rows in each fixed 60-second window, so up to 32 rows can fall within one minute when it straddles a window boundary. A remount starts a new budget.
- `CASBlobReadAbsent` counts every failed read. `CASBlobReadAbsentRowsSuppressed` counts the rows not written. One retried key can use the whole budget; the counter still counts every read.
- A body that the filesystem cache still serves is not a failed read.
- Only S3-compatible stores are covered.
- Not covered: reads inside a write transaction, `BACKUP` to S3 by server-side copy or by its raw-object fallback, manifest and GC reads (they have their own events), Azure, and a prefetch that failed and that nobody consumed (the server logs it at `Error` level).

```sql
SELECT event_time, disk_name, namespace, ref_name, files.name, blob_hash, object_key, error_code, query_id
FROM system.cas_log
WHERE event_type = 'BlobRead' AND reason = 'ObjectAbsent'
ORDER BY event_time
```

## GC decisions on deletion intents {#gc-intent-events}

GC writes `BlobIntentAdopt`, `BlobIntentDelete`, `BlobDelete` (`Skipped` / `ObjectAbsent`) and `BlobHeaderValidate` rows for the [deletion intents](/antalya/cas/architecture/blob-protocol#deletion-intent) of blobs. `blob_hash` is the blob. `gc_round_number` is the round that decided. The [sentences](#sentences) say what each row means.

On a `BlobHeaderValidate` row, `object_version` and `stored_bytes` describe the body that was too short.

## Writer decisions on a present blob {#writer-decisions}

A writer that finds a blob body already in the pool reads the deletion intent of that version. It then writes `BlobReuse` (no intent), `BlobIntentObserve` (an intent exists: GC may be about to delete the body, so the writer does not reuse it) or `BlobWrite` with a `reason` (it uploaded a fresh body because the present one cannot be reused). The [sentences](#sentences) list the reasons.

## Order and time of the condemn chain {#condemn-chain-order}

The events of one blob's condemn chain keep their order, and a chain's events are written together. Above `1` in [`cas_gc_io_concurrency`](/antalya/cas/configuration), events of a later blob can precede the chain of an earlier blob whose job has not answered. The `event_time` of a chain is the time the round thread takes the blob's answer, not the time of the request. A job that failed leaves no event.

## Sentences {#sentences}

What each `event_type`, `status` and `reason` the server writes means. A combination with status `Ok` and no reason is the one in [Event types](#event-types). This table lists the others.

| `event_type` | `status` | `reason` | Meaning |
|---|---|---|---|
| `BlobCondemn` | `Skipped` | `ObjectAbsent` | GC found an unreferenced blob already absent; nothing to condemn. |
| `BlobCondemn` | `Skipped` | `VersionUnrecognized` | GC found an unreferenced blob whose version cannot be condemned; it is never deleted. |
| `BlobDelete` | `Conflict` |  | A writer stored the blob again, so GC deleted nothing. |
| `BlobDelete` | `Ok` | `ObjectAbsent` | GC sent the delete of a condemned blob and the store answered that the body was already absent. |
| `BlobDelete` | `Skipped` | `ObjectAbsent` | The body of the condemned blob was already absent. |
| `BlobHeaderValidate` | `Failed` | `BlobReferencedAgain` | GC found a blob body shorter than the blob header; the blob is referenced again, so GC keeps its deletion intent and deletes nothing. |
| `BlobHeaderValidate` | `Failed` |  | GC found a blob body shorter than the blob header; it neither condemns nor deletes it. |
| `BlobIntentAdopt` | `Ok` | `BodyAbsentOrReplaced` | GC took over a deletion intent whose body is already gone or replaced. |
| `BlobIntentDelete` | `Ok` | `BlobReferencedAgain` | GC deleted a deletion intent because the blob is referenced again. |
| `BlobProbe` | `Failed` | `RequestDeadlineExceeded` | The `HEAD` of a blob failed on every attempt until its request window or lease budget ran out (a lost fence or a stopped query writes no row); the part write fails with the same error. |
| `BlobProbe` | `Ok` | `AttemptRetried` | The `HEAD` of a blob needed more than one attempt; when the upload continues, the next row of the same blob in this query shows what it found. |
| `BlobRead` | `Failed` | `ObjectAbsent` | The store answered that the body of a blob named by a part manifest is absent. One row per failed read; the reader's exception is unchanged. |
| `BlobReuse` | `Ok` | `BlobReferencedByManifest` | A part write reused a blob that a published manifest already references, without a request. |
| `BlobWrite` | `Ok` | `IntentPresent` | A part write uploaded a fresh blob body because the present one is marked for deletion. |
| `BlobWrite` | `Ok` | `VersionUnrecognized` | A part write uploaded a fresh blob body because the present one has a version that cannot be reused. |
| `BuildAbort` | `Ok` | `NamespaceRemoved` | A part write stopped because its table was removed. |
| `ForeignInterferenceDetect` | `Conflict` |  | The server found an object that only another writer in its lease could have made; it fences itself and remounts. |
| `ManifestDelete` | `Failed` |  | A manifest body changed after it was written; manifests are written once, so this is corruption. |
| `ManifestDelete` | `Ok` | `ObjectAbsent` | GC sent the delete of a manifest body and the store answered that it was already absent. |
| `ManifestDelete` | `Skipped` | `ObjectAbsent` | The manifest body was already absent. |
| `ManifestRead` | `Failed` | `ManifestIdMismatch` | A manifest body names another manifest than the reference that led to it. |
| `ManifestRead` | `Failed` | `ManifestInvalid` | A manifest body that a ref names cannot be decoded. |
| `ManifestRead` | `Failed` | `ManifestNamespaceMismatch` | A manifest body belongs to another table than the one that references it. |
| `ManifestRead` | `Failed` | `ObjectAbsent` | A manifest that a ref names is missing from the store. |
| `MountClaim` | `Conflict` | `HolderEpochDiffers` | The mount lease holds another incarnation of this server. |
| `MountClaim` | `Conflict` | `HolderEpochNewer` | The mount lease holds a newer incarnation of this server. |
| `MountClaim` | `Conflict` | `HolderEpochSame` | Another process of this server wrote the mount lease with the same writer epoch. |
| `MountClaim` | `Conflict` | `HolderForeign` | The mount lease is held by another server. |
| `MountClaim` | `Conflict` | `SlotFenced` | The GC leader fenced this mount; the server retries with a new writer epoch. |
| `MountClaim` | `Deferred` | `HolderMaybeAlive` | The mount lease is held by an older incarnation of this server not yet proven dead; the server waits. |
| `MountClaim` | `Ok` | `DelayDisabled` | A server reclaimed its mount lease at once because the operator allowed it; the older incarnation may still be writing. |
| `MountClaim` | `Ok` | `HolderFenced` | A server reclaimed its mount lease from an older incarnation fenced by GC. |
| `MountClaim` | `Ok` | `HolderObservedDead` | A server reclaimed its mount lease after observing the older incarnation stop renewing. |
| `MountClaim` | `Ok` | `HolderRetired` | A server reclaimed the mount lease of a removed member it now owns. |
| `MountClaim` | `Ok` | `HolderShutDown` | A server reclaimed its mount lease after a clean shutdown of the older incarnation. |
| `MountClaim` | `Ok` | `MemberRejoined` | A server rejoined a removed pool member and rewrote its mount lease. |
| `MountClaim` | `Ok` | `OwnerRetired` | A server rejoined a removed pool member and took over its owner object. |
| `MountClaim` | `Ok` | `SlotAbsent` | A server took an empty mount lease. |
| `MountClaim` | `Ok` | `SlotOwnedBySelf` | A server's lease renewer took over the mount lease the server had just claimed. |
| `MountFence` | `Ok` | `HolderObservedDead` | The GC leader fenced a mount whose holder stopped renewing for the observation threshold. |
| `MountLeaseRenew` | `Conflict` | `HolderEpochNewer` | The mount lease holds a newer incarnation of this server. |
| `MountLeaseRenew` | `Conflict` | `HolderForeign` | The mount lease is held by another server. |
| `MountLeaseRenew` | `Conflict` | `ObjectAbsent` | The mount lease disappeared while renewing; the mount is fenced. |
| `MountLeaseRenew` | `Conflict` | `SlotFenced` | The GC leader fenced this mount after its lease expired. |
| `MountLeaseRenew` | `Conflict` | `SlotStateUncertain` | The mount lease advanced under this incarnation; its state is uncertain. |
| `MountLeaseRenew` | `Failed` | `ErrorPermanent` | The mount lease renewal failed with an error a retry cannot fix; the mount is fenced. |
| `MountLeaseRenew` | `Failed` | `FenceLost` | The mount lease renewal stopped because the mount fence was already lost. |
| `MountLeaseRenew` | `Failed` | `LeaseDeadlineExceeded` | The mount lease renewal ran out of lease time; the mount is fenced. |
| `MountLeaseRenew` | `Failed` |  | The mount lease renewal failed; the mount is fenced. |
| `MountLeaseRenew` | `Failed` | `OutcomeUnresolved` | The mount lease renewal outcome could not be established; the mount is fenced. |
| `MountLeaseRenew` | `Failed` | `RequestDeadlineExceeded` | The mount lease renewal ran out of request time; the mount is fenced. |
| `MountLeaseRenew` | `Failed` | `ServerStopping` | The mount lease renewal stopped because the server is shutting down. |
| `MountLeaseRenew` | `Ok` | `AttemptRetried` | The mount lease renewal committed after a retry. The row has `attempts` and `duration_microseconds`, and an empty `error`. Filter on `event_type`, not on `status != 'Ok'`. |
| `MountLeaseRenew` | `Ok` | `OutcomeReadBack` | The mount lease renewal outcome was unknown; a read proved it committed. |
| `MountRelease` | `Ok` | `ServerStopping` | The server released its mount lease on a clean shutdown. |
| `MountRemount` | `Conflict` | `HolderForeign` | The server did not remount because another server holds the mount lease. |
| `MountRemount` | `Conflict` | `OwnerChanged` | The server did not remount because another server or a later start owns this server id. |
| `MountRemount` | `Conflict` | `PoolReplaced` | The server did not remount because another pool replaced this one. |
| `MountRemount` | `Conflict` | `SlotFenced` | The server did not remount because the GC leader fenced its mount lease. |
| `MountRemount` | `Deferred` | `HolderMaybeAlive` | The mount lease is held by an incarnation of this server not yet proven dead; the remount is retried. |
| `MountRemount` | `Deferred` | `PoolStateUnknown` | The pool state could not be established; the remount is retried. |
| `MountRemount` | `Failed` |  | The remount failed with an error; it is retried. |
| `MountRemount` | `Failed` | `PoolIdentityLost` | The pool identity objects are gone, and the disk does not recover on its own. Before you restart, read [identity errors](/antalya/cas/reference/errors#identity-and-members): the server can come back with an empty disk. |
| `MountRemount` | `Failed` | `PoolUnreachable` | The server could not read the pool identity; the remount is retried. |
| `MountRemount` | `Skipped` | `ForgetInProgress` | The server did not remount because the disk is being forgotten. |
| `MountRemount` | `Skipped` | `PoolVanished` | The server did not try to remount because the pool is gone for good. |
| `NamespaceFoldHold` | `Deferred` | `HeldManifestMissing` | GC still holds the ref changes of a table at a record whose manifest body was missing in an earlier round. |
| `NamespaceFoldHold` | `Deferred` | `PrecommitManifestPending` | GC stopped reading the ref changes of a table because the manifest of an unfinished part is missing. Despite the name, the manifest is not still being written: it was written and then lost. See [when the hold ends](/antalya/cas/architecture/garbage-collection#gc-anomalies). |
| `NamespaceFoldHold` | `Deferred` | `RefLogGap` | GC stopped reading the ref changes of a table at a missing record; it deletes nothing of the pool until the record is readable. |
| `NamespaceFoldHold` | `Deferred` | `RefLogSealUnconsumed` | GC stopped reading the ref changes of a table where an older incarnation's records end without a closing record. |
| `NamespaceFoldHold` | `Failed` | `CheckpointInvalid` | GC stopped reading the ref changes of a table because its checkpoint cannot be decoded. |
| `NamespaceFoldHold` | `Failed` | `ManifestMissing` | GC stopped reading the ref changes of a table because a manifest a part uses is missing. |
| `NamespaceFoldHold` | `Failed` | `RefLogInvalid` | GC stopped reading the ref changes of a table at a record that cannot be decoded. |
| `NamespaceFoldHold` | `Failed` | `RefLogWitnessLost` | GC stopped reading the ref changes of a table because a record that proved later records exist disappeared. |
| `NamespaceFoldHold` | `Failed` | `ReleasedManifestMissing` | GC stopped reading the ref changes of a table because the manifest of a removed part is missing. |
| `PoolMemberRemove` | `Failed` |  | The removal of a pool member stopped with an error. |
| `PoolMemberRemove` | `Failed` | `RetirementUnverified` | The retirement is not verified, but the data of the member can already be gone. Follow the [rerun rule](/antalya/cas/operations/servers#rerun-rule). |
| `PrecommitRemove` | `Ok` | `WriterSuperseded` | The record of an unfinished part of an older incarnation of this server was removed. |
| `PrecommitRemove` | `Skipped` | `ObjectAbsent` | The record of the unfinished part was not there, so nothing was removed. |
| `PrecommitSkip` | `Skipped` | `WriterDead` | GC ignored the record of an unfinished part whose writer is proven gone. |

## Examples {#examples}

### One row of a part write {#sample-row}

The `ManifestWrite` row of an `INSERT` of 1000 rows:

```sql
SELECT event_time, event_type, status, disk_name, server_root_id, namespace, manifest_id,
       payload_bytes, stored_bytes, attempts, files_count
FROM system.cas_log
WHERE event_type = 'ManifestWrite'
ORDER BY event_time_microseconds DESC
LIMIT 1
FORMAT Vertical
```

```text
Row 1:
──────
event_time:     2026-12-22 03:53:32
event_type:     ManifestWrite
status:         Ok
disk_name:      cas
server_root_id: server-1
namespace:      server-1/store/f60/f602238c-e783-498a-905c-58a2c85ee8f5@cas@
manifest_id:    8:1:1
payload_bytes:  7218
stored_bytes:   2728
attempts:       1
files_count:    11
```

### Rows that are not `Ok` {#rows-that-are-not-ok}

```sql
SELECT event_time_microseconds, event_type, status, reason, ref_name, manifest_id, blob_hash, error
FROM system.cas_log
WHERE status != 'Ok'
ORDER BY event_time_microseconds DESC
LIMIT 10
FORMAT Vertical
```

### What happened in one part write {#one-part-write}

Take a `build_id` from a row of the part, then follow it.

```sql
SELECT event_time_microseconds, event_type, status, reason, ref_name, blob_hash, attempts, error
FROM system.cas_log
WHERE build_id = '<build_id>'
ORDER BY event_time_microseconds
```

### History of one part name {#history-of-a-part}

A renamed part has two names: search `ref_name` and `old_ref_name`.

```sql
SELECT event_time_microseconds, event_type, status, ref_name, old_ref_name, manifest_id, build_id
FROM system.cas_log
WHERE disk_name = 'cas' AND (ref_name = '<part_name>' OR old_ref_name = '<part_name>')
ORDER BY event_time_microseconds
```

### Mount and lease trouble {#mount-and-lease-trouble}

```sql
SELECT event_time_microseconds, hostname, event_type, status, reason, writer_epoch, old_writer_epoch, attempts, error
FROM system.cas_log
WHERE event_type LIKE 'Mount%' AND (status != 'Ok' OR reason = 'AttemptRetried')
ORDER BY event_time_microseconds DESC
LIMIT 20
```

### What GC did with one blob {#what-gc-did-with-a-blob}

```sql
SELECT event_time_microseconds, event_type, status, reason, gc_round_number, gc_condemn_round_number, gc_round_attempt_id
FROM system.cas_log
WHERE blob_hash = '<algorithm>:<hex>' AND event_type LIKE 'Blob%'
ORDER BY event_time_microseconds
```

## See also {#see-also}

- [`system.cas_gc_log`](/operations/system-tables/cas_gc_log): per-round GC event log.
- [`system.cas_pool_members`](/operations/system-tables/cas_pool_members): mount leases of the pool, one row per server id. Join on `disk_name` and `server_root_id`: two pools can use the same id.
- [`system.query_log`](/operations/system-tables/query_log): correlate via `query_id`.
