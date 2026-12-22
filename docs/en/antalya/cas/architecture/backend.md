---
description: 'The Cas::Backend storage seam, the request engine above it, the token contract, the per-provider conditional-write dialects, and the mount-time capability probe.'
sidebar_label: 'Backend abstraction'
sidebar_position: 11
slug: /antalya/cas/architecture/backend
title: 'CAS Architecture — Backend Abstraction'
doc_type: 'reference'
---

# Backend abstraction {#backend-abstraction}

:::note
This page is for developers of CAS. To run CAS you do not need it. Start at the [overview](/antalya/cas).
:::

All CAS protocols (blobs, manifests, refs, mounts, GC) reach the object store through two layers in `Backend/`:

| Layer | Class | Owns |
|---|---|---|
| Transport | `Cas::Backend` (`CasBackend.h`) | One request to the store. No retries, no fence, no clock. |
| Request engine | `CasRequests` and `CasOperation` (`CasRequests.h`) | The only caller of `Backend`. Fence checks, deadlines and the retry policy. |

Every present key has one current incarnation, named by an opaque `Token`. A conditional write or delete succeeds only against the token it names, or against absence.

## Backend primitives {#interface}

| Primitive | Contract |
|---|---|
| `read` | Bytes of the object and the token of the incarnation read |
| `head` | Existence, size and token, without the body |
| `list` | One page of keys under a prefix, resumed by the backend's cursor |
| `write` | `expected_value == nullopt`: create if absent. Otherwise replace only the incarnation named by the token. A lost precondition is a returned outcome, not an exception |
| `stream` | Read of a write-once object as a forward-only stream |
| `publish` | Unconditional blob publication, by streaming rewrite or native same-store copy. It makes no lifecycle decision and returns no token |
| `remove` | Delete only the incarnation named by the token. The result is `Removed`, `Gone` or `Mismatch`, and says whether the store created a delete marker |
| `removeManyWriteOnce` | Delete up to 1000 write-once keys in one request |
| `removeManyIfTokensMatch` | Batch delete with one token per key |
| `probeSentinelRaw`, `dialect`, `attemptTimeoutMs`, `attemptEnvelopeMs`, `refreshCredentials`, `supportsListTokens` | Capability and timing queries |
| `checkPoolPreconditions`, `checkSkipAccessCheckSupport`, `checkConditionalWriteSingleAttemptSupport` | Mount gates, see [the capability probe](#capability-probe) |

Blob-body publication has different semantics from the conditional primitives. `PartWriteTxn::ensureBlobPresent` owns the `HEAD`, the read of the deletion intent and the proof; `publish` only moves the selected bytes.

Writer readiness is represented by `BlobDependencyProof`, not by token presence. `Materialized` means the writer saw a present body whose deletion intent is absent, or finished publication. `TrustedManifest` means a durable source manifest proves the blob and needs no blob I/O.

## Request engine {#request-engine}

`CasOperation` verbs:

| Verb | What it does |
|---|---|
| `read`, `head`, `list`, `forEachListedKey` | Reads and paged listing |
| `stream`, `publish` | Write-once stream and blob publication |
| `create`, `replace` | Conditional create and conditional replace |
| `readModifyWrite`, `readModifyWriteOnPresence` | Read, change, write under the token read; repeat on a lost race |
| `remove`, `removeCurrent`, `removeCurrentFound` | Exact-token delete; the `Current` forms read the token first |
| `removeManyWriteOnce`, `removeManyByConditional` | Batch deletes |
| `probeSentinel` | Probe of the mount-time sentinel |

A write ends as one of `Committed`, `Declined`, `Conflict`, `Refused` or `GaveUp` (`CasWriteResult.h`). `GaveUp` carries the reason: deadline, lost fence, unresolved outcome or too many attempts.

### Retries and bounds {#retries}

`SlowDown`, `5xx` and timeouts are ambiguous: the write may have landed. The engine resolves them with a read, then retries. Only a definite refusal (malformed request, entity too large, access denied that no credential refresh fixes) is not retried.

| Rule | Value |
|---|---|
| Retry policies (`CasRetry.h`) | `standard`, `once`, `within`, `untilLeaseSafe`, `untilDefinitive` |
| Backoff after a fault | uniform in `[0, min(5000, 200 << (attempt - 1))]` ms |
| Window of one request | `cas_request_window_ms`, default 120000, counted from the start of that request |
| Budget of one HTTP attempt | `cas_attempt_timeout_ms`, default 5000 |
| Decisions of one conditional update | at most 100; then `NETWORK_ERROR`, message `did not converge after 100 decisions` |
| Recovery walks of a table | at most 8; the eighth failure surfaces its own error |
| Blob publication attempts | at most 8 (`CasPartWriteTxn.cpp`); each retry publishes a fresh envelope |

The window and the attempt envelope are validated against each other and against the lease TTL when a disk opens. The formulas and the refusal messages are on the [configuration](/antalya/cas/configuration) page.

Every request has its own window. A series of requests is bounded only by the deadlines the requests share: the mount lease, and the `--timeout` of an offline tool. A killed query ends a loop at the next failed answer from the store. `SYSTEM CAS GC STOP` stops the catalog updates of GC at their next attempt.

A lost race pauses before the next attempt. The first lost race retries at once. After the n-th lost race in a row the base pause is `min(750, 40 * (n - 1))` ms, plus a random addition of up to a quarter of it: at most 937 ms. 100 lost races cost about 75 s of pauses (67 to 84 s). A race lost on a transport fault is paced as a fault, and the next lost race counts as a first one.

An update may start from a cached value without a read. If the cache is stale, the store refuses the write, and the update reads and writes again at once, without a pause and without counting a lost race. 100 decisions can therefore send 101 conditional writes.

Profile events: `CASRequestReissue` counts every retry the engine admits, including a retry that ends before it sends. `CASBlobPublishAttemptFailed` counts a failed publication attempt that counts toward the 8, the eighth included. `CASBlobPublishGaveUp` counts publications that ended with an exception after at least one failed attempt.

### Hot keys {#hot-keys}

`CasHotKeys` (`CasHotKeys.h`) is a per-pool write lane for a key that many writers of one server update. The ref catalog (`cas/ref_catalog`) uses it. Compare-and-swap is needed only against other servers, so the lane orders the writers inside one server:

- One conditional write per key is in flight at a time. Waiters take a FIFO ticket and re-check their own fence, lease and deadline while they wait.
- The lane caches the last object it saw per key. The cache is a hint: a stale entry costs one `412` and one read to resolve.
- A `Conflict` is a lost race against another server. The caller submits again after `Retry::conflictBackoff`, starting with a read.

GCS limits repeated writes to one object name to about one per second. The catalog is the only name written often enough to meet it: twice at namespace creation and once at `DROP`. A ref-log transaction creates a new key, so it never repeats a name.

## Token contract {#token-contract}

A token must name exactly the bytes it was read with, so that a conditional write or delete replaces or deletes those bytes and nothing else. The capability probe cannot check this. Every backend must provide it:

- A repeated token at a key means unchanged bytes. `S3` ETags are content-derived.
- A blob body token never recurs. The blob header carries a fresh incarnation tag, so a rewrite of equal content still gets a new token. A deletion intent and an exact-token delete each name one incarnation. A store that gave a later body an earlier body's token would let a writer adopt a body that GC is deleting.
- A token must render to the pool's recorded dialect. The probe checks this on its own scratch object.

## Provider dialects {#dialects}

`ObjectStorageBackend` (`Backend/CasObjectStorageBackend.cpp`) wraps one `IObjectStorage`. The pool records the dialect in `_pool_meta`.

| Dialect | Token | How a conditional write is expressed |
|---|---|---|
| `etag` | `ETag` | `If-None-Match: *` and `If-Match: <etag>` as is |
| `generation` | Generation number | The backend rewrites the headers: `If-None-Match: *` becomes `x-goog-if-generation-match: 0`, `If-Match` becomes `x-goog-if-generation-match: <generation>` (`applyGcsConditionalDialectToRequest`, `IO/S3/GCSConditionalDialect.cpp`) |
| `emulated` | File ETag, or `etag#N` after a rewrite with an unchanged ETag | `LocalObjectStorage` only. A token is valid for one process, so this is for tests and single-node use. |

`CasInMemoryBackend` is the in-memory test backend. Its tokens are strictly monotonic.

Do not set `If-Match`, `If-None-Match` or `x-goog-if-generation-match` with `<header>` on a CAS disk. The header goes on every request, so the store can evaluate it instead of the request's own condition: CAS can misread the outcome, and the S3 error counters can be wrong.

### GCS {#dialect-gcs}

The GCS dialect comes from client configuration (`http_client = gcs_hmac` or `gcp_oauth`), not from the endpoint host. It applies only to CAS's own conditional requests. Ordinary reads, writes, copies and blob publications on the same disk keep `ETag` semantics.

- A conditional write is one `PUT`. A conditional `CompleteMultipartUpload` throws `LOGICAL_ERROR` in the rewrite, and the writer throws `NOT_IMPLEMENTED` before it starts a conditional multipart upload. `gcs_max_conditional_put_bytes` (default 1 GiB) bounds the size of a conditional `PUT`. It does not apply to blob publication.
- On `gcs_hmac` every request goes through `prepareGcsRequestForGoog4Authentication`. It drops the AWS signing artifacts and resolves each `x-amz-*` header by a rule table: `x-amz-meta-*`, `storage-class`, `copy-source`, `copy-source-range` and `metadata-directive` map to `x-goog-*` names; `sdk-checksum-algorithm` and `checksum-*` are consumed; `x-amz-trailer` and `x-amz-decoded-content-length` (aws-chunked) are rejected. An `x-amz-*` header without a rule fails with `BAD_ARGUMENTS` naming it. Two configurations reach that refusal: server-side encryption, and a custom header set with `<header>`. Use an AWS-compatible endpoint for such a disk.
- On `gcp_oauth` only a marked request is touched, by `prepareGcsRequestForOAuthAuthentication`. It removes the AWS signing artifacts, so the Bearer token is the only credential. Other `x-amz-*` headers pass unchanged.
- Bucket versioning must be off, see [the capability probe](#capability-probe). `skip_access_check` is refused.

### Azure {#dialect-azure}

Azure Blob Storage has equivalent conditional headers, but `IObjectStorage`'s Azure implementation has no CAS conditional path. Azure is not supported and the probe does not cover it.

## Exact-token delete {#exact-token-delete}

`CasOperation::remove` sends a `DELETE` that names the token: `If-Match` on `etag`, generation match on `generation`. A lost precondition is `Mismatch`, never an exception, and leaves the object untouched. The result also says whether the store created a delete marker instead of removing the object.

A delete marker is unacceptable: on a versioned bucket CAS would "delete" a blob without freeing storage, and GC would stop reclaiming. The probe rejects it, and `CAS_DELETE_MARKER` is thrown after mount if one appears.

A `404` without a body carries no `NoSuchKey` and does not prove the key is absent. The one-key delete retries it. When the retries run out, the row fails and the next GC round tries again.

## Capability probe {#capability-probe}

A writable disk runs a battery of checks on scratch keys at start. The [bucket requirements](/antalya/cas/bucket-requirements) page lists what a store must do. The battery is fail-closed: a check that does not pass throws, usually `NOT_IMPLEMENTED`, naming the failure (a store's own refusal keeps the store's error code). The mount then refuses to become writable.

Order in `Pool::open`, after the zero-write residual check:

| `skip_access_check` | Steps |
|---|---|
| off | 1. `checkPoolPreconditions` and `checkConditionalWriteSingleAttemptSupport`, before any write. 2. `runCapabilityProbe` on `<prefix>/_probe/<128-bit hex>`. 3. `runIntentPrefixProbe` on `blob-intents/`. 4. `pinConditionalBatchDeleteSupport`. |
| on | `checkSkipAccessCheckSupport`, then `checkConditionalWriteSingleAttemptSupport`, then one log line naming what went unverified. |

`openForDecommission` skips the battery and does not call `checkSkipAccessCheckSupport`. Refusing an ordinary mount costs availability and protects data. Refusing a decommission would strand a pool with a dead member in it and leave the operator no way forward.

### Gates {#probe-gates}

- `checkPoolPreconditions`: on the generation dialect, checks that bucket versioning is off. A confirmed `Enabled` throws. A probe that cannot answer (the credential may not read the versioning configuration, the backend cannot report it, or the probe timed out) logs a warning and lets the mount proceed. An unreadable configuration is not evidence of a versioned bucket, and refusing on it would turn a missing grant into an outage. Verifying versioning then falls to the operator, as for soft delete. The probe uses the control-plane single-attempt profile and the `cas_attempt_timeout_ms` budget, and runs once per disk start. A remount after a lost lease does not repeat it.
- `checkSkipAccessCheckSupport`: decides whether the battery may be skipped at all. The generation dialect refuses with `NOT_IMPLEMENTED`, so the exact-token delete check is unskippable on an ordinary writable mount there.
- `checkConditionalWriteSingleAttemptSupport`: runs on every writable start, with or without `skip_access_check`. The mount refuses unless the object storage can send a conditional write as one HTTP attempt. A hidden SDK retry can outlive the writer's lease and hide whether the write committed. Retries on the conditional path must be explicit engine transitions.

### Probe steps {#probe-steps}

`runCapabilityProbe` works on one scratch key and checks, in order:

| Step | Failure it catches |
|---|---|
| Create | Store ignores or refuses `If-None-Match: *` |
| Read after write | A stale read after a write |
| Second create | Create-if-absent does not conflict |
| Replace with the current token | Conditional replace does not work |
| Replace with a stale token | Store ignores `If-Match` |
| Remove with a stale token | Store ignores the delete precondition (`Mismatch` expected) |
| List after write | Listing misses a fresh key |
| `HEAD` token form | Token does not render in the pool's dialect |
| Remove with the current token | Delete is refused, leaves the object readable, or creates a delete marker (`NOT_IMPLEMENTED`, message `CasProbe: remove succeeded but created a versioning delete marker`) |
| List after delete | Listing shows a deleted key |
| Conditional batch delete (optional) | See below |

### Conditional batch delete {#probe-batch-delete}

The optional probe tells GC whether `DeleteObjects` honors per-key tokens. It is skipped on the generation dialect and when `batchDeleteKeyLimit` is below 4 (`kConditionalBatchProbeKeys`): `objects_chunk_size_to_delete` below 4, or `support_batch_delete = false`. A skip logs `Conditional batch delete probe skipped` with the reason.

The probe creates three keys, replaces one so its token is stale, and sends one `removeManyByConditional` under `Retry::once` with four entries: a matching key, the stale key, a matching key, an absent key. It expects `Removed`, `Mismatch`, `Removed`, `Gone`. Then it reads the keys back. Both matching objects must be gone and the replaced one must remain.

| Result | Effect |
|---|---|
| All as expected | Logs `Conditional batch delete probe passed` |
| `LOGICAL_ERROR`, `CAS_DELETE_MARKER`, an access or credentials error on the request, on one key or on a read, or an exception that is neither `DB::Exception` nor `Poco::Exception` | The mount fails |
| Anything else (a rejected request, an unexpected valid outcome, a timeout, a missing key in the response, a refused write of a scratch key, a wrong state on read-back) | Logs `Conditional batch delete disabled for '<prefix>': <reason>`. GC deletes one key per request |

Access errors are `AccessDenied`, `InvalidAccessKeyId`, `SignatureDoesNotMatch`, `InvalidToken`, `ExpiredToken` and `AccountProblem`. A mount that starts leading GC logs `CA GC: this mount leads GC; a conditional blob-delete request carries at most N keys`; `N` is 1 without a passed probe. For a missing key the store must return `NoSuchKey` for GC to record `Gone`. A `404` without an S3 error code triggers a [retry with the original ETag](/antalya/cas/architecture/garbage-collection#phase-12-pending-deletes). GC can still use ordinary `DeleteObjects` to clean up `blob-intents/` on stores that support it.

### Why each request is needed {#probe-why}

| Requirement | Why |
|---|---|
| Read-after-write on a fresh key | Recovery listings and point reads must see what was just written |
| Conditional create | Write-once creation of manifests and control and log objects |
| Conditional overwrite | The one mutual-exclusion primitive: mount leases, `gc/state` |
| Unconditional complete-object publication | An absent or condemned body is replaced atomically |
| Native same-store copy, with `cas_staging_backend = s3` | The first absent staged publication copies its complete object without a client-side fallback |
| Exact-token delete | GC deletes only the incarnation it condemned, never a replacement |
| Ranged same-store copy (`UploadPartCopy`), backups only | A `BACKUP` to an `S3(...)` destination on the pool's own endpoint copies a payload without its header. Optional, see [the copy path](/antalya/cas/operations/backup#copy-path) |
| Ranged `GET` | One column file of a part costs one bounded read |
| `LIST` with a resumable cursor | GC discovery and the orphan-manifest sweep page through the pool without an index |
| No versioning, no delete markers | A delete marker over a live key breaks exact-token semantics |
| `GET` of an absent key answers `404` | Every blob reuse reads the intent of the body it found. `404` means no intent exists now. Any other answer, including `403`, fails the part write |

## Blob publication requests {#blob-publication}

Blob publication is unconditional and does not use the single-attempt conditional profile, but its object-creating request (`PutObject`, `CopyObject`, `CompleteMultipartUpload`) is also sent once. On a store with content-derived ETags, a resent body that lands after GC deleted its incarnation brings that ETag back, and the pending exact-ETag delete then removes a live body.

The request runs on a clone of the disk client (`S3ObjectStorage::objectCreationClient`) with the disk's `request_timeout_ms`, no adaptive first-attempt timeouts, and the connect timeout capped as for the control plane. `CreateMultipartUpload`, `UploadPart` and `UploadPartCopy` keep the disk client's retries.

With `cas_staging_backend = s3` the disk needs `supportsCopyMode(ObjectStorageCopyMode::NativeOnly)`. A writable mount without it throws `NOT_IMPLEMENTED` and does not fall back to local staging.

## Log queues {#log-queues}

`ContentAddressedLog::createLogQueueEarly` creates the queues of the CAS system logs when a CAS disk mounts, before the logs start. The queue is process-wide and takes its settings from the log's config section when first created. They stay until restart.

- Rows emitted before the log starts wait in the queue and enter the normal flush cycle when it starts.
- The queue holds at most `max_size_rows` rows. Rows above that are dropped. The count is written to the server log when the queue is next drained, so never if the log never starts.
- Rows after shutdown are dropped.
- A server whose system logs never start keeps the rows in memory until it exits. `clickhouse-disks` and `clickhouse-local` keep no rows emitted before their logs start.
