---
description: 'What a bucket must provide for content-addressed storage (CAS): a checklist, supported object stores, the AWS IAM policy, and what must not run on the bucket.'
sidebar_label: 'Bucket requirements'
sidebar_position: 4
slug: /antalya/cas/bucket-requirements
title: 'CAS Bucket Requirements'
doc_type: 'reference'
---

# Bucket requirements {#bucket-requirements}

A `CAS` pool needs a bucket that enforces conditional writes, never had versioning, and has nothing but the pool's servers writing or deleting under the pool prefix. The checklist below gives each requirement, how to check it, and what breaks. It is written for AWS S3.

## Checklist {#checklist}

Quick checks: the first command must print nothing; the second must show no rule for the pool prefix except the [abort rule](#multipart-rule). Then start the disk writable: its probe tests the rows about conditional writes and consistency.

```bash
aws s3api get-bucket-versioning --bucket BUCKET            # change: BUCKET
aws s3api get-bucket-lifecycle-configuration --bucket BUCKET
```

The writable mount runs a capability probe (see [capability table](#capability-table)). A store that does not meet a probed requirement is refused.

| Requirement | How to check | What breaks if it is not met |
|---|---|---|
| The store does not lose or damage objects: see [how reliable the store must be](#store-reliability) | Read the durability guarantee of the provider. The probe cannot test it | Data loss that no replica can repair |
| Conditional writes: `PUT` with `If-None-Match: *` or `If-Match`, `DELETE` with `If-Match` | Start the disk writable. The probe tests each | The disk does not mount. The error starts with `CasProbe:`, for example `backend does not enforce conditional create` |
| Strong consistency: a new key is readable and listed at once, and a `GET` of an absent key answers `404` | The same probe | The disk does not mount. Without the right to list the bucket, S3 answers `403` for an absent key and every reuse of an existing blob fails |
| Versioning never enabled | `aws s3api get-bucket-versioning --bucket <bucket>` prints nothing. `Suspended` is not enough | A delete leaves a delete marker, so `GC` archives objects instead of freeing space. The probe refuses the mount: `CasProbe: remove succeeded but created a versioning delete marker`. If versioning is enabled later, `GC` rounds fail with `CAS_DELETE_MARKER` |
| Soft delete and object retention off | Read the bucket policy in the provider console. The mount cannot see it | `GC` reports space as freed while the bill stays. A retention rule makes `GC` rounds fail |
| No expiration or storage-class transition rule on the pool prefix | `aws s3api get-bucket-lifecycle-configuration --bucket <bucket>` shows no other rule for the prefix than the abort rule | Objects disappear. Reads fail with `FILE_DOESNT_EXIST` and `live ref names manifest at <key> but its object is missing` |
| Nobody else writes or deletes under the prefix | List who holds write rights and what syncs into the prefix | Foreign objects are reused or fail inserts with `CORRUPTED_DATA`. Deleting pool objects is [unsupported](#must-not) |
| One pool prefix per shard, and no prefix inside another | `{shard}` is in the `endpoint` | One `GC` leader serves each pool, and its load grows with every server on it. Nested prefixes are not detected |
| The object version marker (the `ETag` on S3) changes whenever the bytes change | Not probed. True for AWS S3. Check it before you use any other store | Stale manifests are served: wrong query results |
| A version marker never recurs at a key | Not probed. True for AWS S3. Check it before you use any other store | A writer can adopt a blob that `GC` is deleting, and a part loses data |
| A delete of a missing key answers the error code `NoSuchKey` | Not probed. Check it on any S3-compatible store | A bare `404` without the code is retried, and `GC` cannot record the blob as gone |
| All servers of a pool use the same kind of store | Compare the disk configurations | The open is refused: `CAS pool records token dialect '...', this disk uses '...': identities are not comparable` |
| An [abort rule](#multipart-rule) for incomplete multipart uploads on the pool prefix | `aws s3api get-bucket-lifecycle-configuration --bucket <bucket>` shows it | Unfinished uploads stay in the bucket and are billed |

`skip_access_check = true` skips the probe on most stores. Do not use it to hide a failure. A writable Google Cloud Storage disk refuses it.

## How reliable the store must be {#store-reliability}

**`CAS` needs a very reliable store: one that does not lose objects and does not damage them.** The pool stores each file once, and all replicas use that one copy. This is how `CAS` saves space, and it means that a second replica does not protect you: it reads the same objects. `CAS` cannot restore an object that the store lost.

- If your store does not give this guarantee, do not use `CAS`. The risk is too high.
- On a store that you run yourself, the guarantee is your job: redundancy across disks and hosts, checksums, regular scrubbing, and fast replacement of failed nodes.
- Keep a [backup](/antalya/cas/operations/backup) outside the pool, on another store.

## Supported stores {#platform-support}

| Store | Status | Notes |
|---|---|---|
| AWS S3 | ✓ | The reference. Mutable objects use `ETag` conditions. Blob publication is unconditional |
| Google Cloud Storage | not generally available | Needs `http_client = gcs_hmac` or `gcp_oauth`. See [GCS](#gcs) |
| Other S3-compatible stores | only with enforced conditional operations | A store that ignores `If-None-Match` or `If-Match` fails the probe (Garage does) |
| Azure Blob Storage | unsupported | A writable mount fails with `NOT_IMPLEMENTED` |
| Local object storage | tests and development | Not for production |

## What the probe checks {#capability-table}

| Requirement | Request | Probed |
|---|---|---|
| Read-after-write, list-after-write | `GET`, `HEAD`, `ListObjectsV2` | Yes |
| Conditional create | `PUT` with `If-None-Match: *` | Yes |
| Conditional overwrite | `PUT` with `If-Match: <token>` | Yes |
| Exact-token delete, and no delete marker | `DELETE` with `If-Match` | Yes |
| `GET` of an absent key answers `404` | `GET` under `blob-intents/` | Yes |
| A token is canonical: no weak, wildcard or list form | `HEAD` | Yes |
| Conditional batch delete | `DeleteObjects` with a per-key `ETag` | Yes. A store that lacks it makes `GC` send one key per request |
| Ranged `GET`, `UploadPartCopy`, multipart publication | | No. Check them on a new store yourself |
| Same token means same bytes; a token never recurs | | No |

The batch-delete check in the log:

- A mount that leads `GC` logs `a conditional blob-delete request carries at most N keys`. `N` is 1 when the batch check did not pass.
- Passed: `Conditional batch delete probe passed`.
- Failed: `Conditional batch delete disabled for ...` with the reason. The mount goes on with one key per delete request.
- Skipped, with the same one-key effect: on GCS, or when the store cannot delete 4 keys in one request (`support_batch_delete = false`, or `objects_chunk_size_to_delete` below 4). The log says `Conditional batch delete probe skipped`.

## Rights {#rights}

**Do not add an `s3:prefix` condition to the `s3:ListBucket` statement.** S3 then answers `403` instead of `404` for an absent key, and every reuse of an existing blob fails.

**This policy is untested against AWS IAM.** It is derived from the requests the server sends. The mount probe tests rights on scratch keys only, so a missing right elsewhere shows up later. A missing right on a scratch key fails the mount with the store's error, for example `AccessDenied`.

Replace `BUCKET` and `PREFIX`. `PREFIX` is the pool prefix without the slash. For `https://bucket.s3.amazonaws.com/cas/` it is `cas`.

```json
{
  "Version": "2012-10-17",
  "Statement": [
    {
      "Sid": "CasBucketLevel",
      "Effect": "Allow",
      "Action": ["s3:ListBucket"],
      "Resource": "arn:aws:s3:::BUCKET"
    },
    {
      "Sid": "CasObjectLevel",
      "Effect": "Allow",
      "Action": [
        "s3:GetObject",
        "s3:PutObject",
        "s3:DeleteObject",
        "s3:AbortMultipartUpload"
      ],
      "Resource": "arn:aws:s3:::BUCKET/PREFIX/*"
    }
  ]
}
```

| Permission | Requests the server sends |
|---|---|
| `s3:ListBucket` | `ListObjectsV2` of the pool prefix, and the `HeadBucket` region lookup |
| `s3:GetObject` | `GetObject` (ranged for column files) and `HeadObject` |
| `s3:PutObject` | `PutObject` with `If-None-Match` or `If-Match`; `CreateMultipartUpload`, `UploadPart`, `CompleteMultipartUpload`; `CopyObject` and `UploadPartCopy` inside the bucket |
| `s3:DeleteObject` | `DeleteObject` with `If-Match`; `DeleteObjects` with per-key `ETag`; plain deletes of write-once objects |
| `s3:AbortMultipartUpload` | `AbortMultipartUpload` after a failed upload |

Who needs what:

- **Writable server.** The whole policy. Any writable server with `cas_gc_enabled` on (the default) can lead `GC`, and the leader deletes objects that other servers wrote. A server that passes the mount but may not delete fails every round it leads.
- **Read-only server and the `cas-fsck`, `cas-inspect` and `cas-gc-dryrun` tools.** `s3:ListBucket` and `s3:GetObject`. These tools need a disk with `<readonly>true</readonly>` and send no writes. `cas-fsck --fix legacy-markers` is the exception: it deletes objects and needs `s3:DeleteObject`.
- **`cas-migrate-pool` and `cas-drop-member`.** The writable policy.
- **`BACKUP` to an `S3(...)` destination on the same endpoint.** `s3:GetObject` on the pool prefix. On the destination prefix: `s3:GetObject`, `s3:PutObject`, `s3:DeleteObject` and `s3:AbortMultipartUpload`. A destination must lie outside the pool prefix. The copy inside S3 sends its upload requests with the pool credential, so that credential also needs `s3:PutObject` on the destination; without it the copy goes through the server.

### Deletion intents {#deletion-intents}

`blob-intents/` holds one small object per blob that `GC` condemned. The [conversion of a 26.6 pool](/antalya/cas/operations/upgrade) writes one for each blob. These rights apply on that prefix:

| Request | Permission | Who | Notes |
|---|---|---|---|
| `GET` of a key that does not exist must answer `404` | `s3:GetObject` and `s3:ListBucket` | every writer | Without the list right S3 answers `403`, and every reuse of an existing blob fails |
| `PUT` with `If-None-Match: *` | `s3:PutObject` | the `GC` leader, `cas-migrate-pool` | Creates the intent |
| `LIST` | `s3:ListBucket` | the `GC` leader, `cas-fsck` | |
| `DELETE` without a condition, single and batch | `s3:DeleteObject` | the `GC` leader | A policy that allows only a delete with `If-Match` refuses it, and every round that must delete an intent fails |

A writable mount and pool creation check these rights before they write, unless the disk sets `skip_access_check`. A read-only open runs no probe. The check uses one scratch object under `<pool prefix>/blob-intents/_probe/<128-bit hex>/intent`:

1. An exact `GET` of the absent key.
2. A `LIST` of one key of `blob-intents/` itself (the request the `GC` sweep sends). Local object storage has no such grants, so this step is not sent there.
3. A conditional `PUT`.
4. A `LIST` of `_probe/`.
5. A single `DELETE` with no precondition, as `GC` deletes intents.
6. A second exact `GET`.

Each missing right stops the mount with a message that names the right. The scratch object is removed again, and every reader skips `_probe/`, so debris from a stopped probe does no harm. `cas-migrate-pool` runs the same probe at its start. The probe sends no batch delete: a policy that refuses `DeleteObjects` passes the mount and fails the `GC` rounds.

| Message | Missing right |
|---|---|
| `CasProbe: an exact GET of the absent key '<key>' before the create failed (<error>): the credential cannot tell an absent intent from a denied one: grant GET and LIST on '<pool prefix>/blob-intents/'` | `GET` of an absent key, which on S3 needs the list right |
| `CasProbe: the store refused the conditional create of '<key>' (<error>): grant PUT with If-None-Match on '<pool prefix>/blob-intents/'` | Conditional `PUT` |
| `CasProbe: a LIST of '<prefix>' failed (<error>): grant LIST on '<pool prefix>/blob-intents/'` | `LIST` |
| `CasProbe: the delete of '<key>' failed (<error>): grant DELETE on '<pool prefix>/blob-intents/'` | `DELETE` with no precondition |

## Google Cloud Storage {#gcs}

Status is in [supported stores](#platform-support). What you must do:

1. Set `http_client` to `gcs_hmac` or `gcp_oauth` in the S3 settings of the disk. Do not add a `<header>` entry named `If-Match`, `If-None-Match` or `x-goog-if-generation-match` to a `CAS` disk: it goes on every request and `CAS` can misread the outcome.
2. Disable versioning. The mount refuses a bucket that reports versioning. If the credential cannot read the bucket configuration (`storage.buckets.get`), the mount warns and goes on, and you must confirm versioning is off.
3. Disable object soft delete. The mount cannot see it, because it uses the XML API and soft delete shows only in the JSON API. With soft delete on, `GC` reports space as freed and the bill stays until retention ends.
4. Leave `skip_access_check` unset. A writable GCS disk refuses it.

Limits to plan for:

- GCS limits writes to one object name to about one per second (Google does not publish the value). The pool catalog `cas/ref_catalog` is one name.
- Creating a table's namespace writes the catalog twice, at `CREATE TABLE` or at the first write to the table. `DROP TABLE` writes it once, and `GC` writes it once more when it erases the row. Plan for about one catalog write per second per pool. Inserts, merges and mutations do not write it.
- Raise the write rate gradually: Google advises no faster than doubling in 20 minutes. `429`, `408` and `5xx` answers are retried.
- GCS has no `UploadPartCopy`. A `BACKUP` to an `S3(...)` destination on the same endpoint then copies through the server, which is slower but correct. See [backup](/antalya/cas/operations/backup).
- When the bucket is far from the server, put a `cache` disk in front of the `CAS` disk. A `CAS` disk with no `cache` disk in front pays one round trip per column file.

## Trust boundary {#trust-boundary}

The credential that can write the prefix is as strong as a cluster administrator. `CAS` cannot tell it from a pool member.

- Control objects (owner, epoch, mount lease, `gc/state`) have no writer identity. A credential that can write them can remove a member, fence its writes or claim its mount lease.
- A principal that can delete under the prefix can remove blobs, manifests and refs of tables it does not own. Grant write and delete rights separately.
- `CAS` adds no encryption. Use encryption at rest of the store. A principal that can read the prefix can read the table data.
- **For untrusted users, set `s3_allow_server_credentials_in_user_queries = 0` in their profile and mark it `readonly` in the constraints.** SQL users do not hold the bucket credential, but they can still use it through an `s3` table function, an `S3` table, a named collection or another disk that uses the same credential. Keep the pool's write credential out of those. The setting is off by default, but a user can enable it, and `compatibility` with an older version enables it. Static keys in a named collection are not covered.

## What must not run on the bucket {#must-not}

The probe reads no lifecycle, retention, replication or access policy. You provision these and check them again after every policy change.

- **Expiration and storage-class transition rules** on the pool prefix. The only rule you may add is the [abort rule](#multipart-rule).
- **Object Lock, retention and legal holds** on pool objects. A refused delete fails the `GC` round with `CAS gc: delete chunk job failed`, and the log repeats `CA GC round failed (will retry next tick)`.
- **Replication or sync into or out of the prefix, object by object, while a server of the pool runs.** A copy follows no write order, so it can hold a part whose blob is missing. The [upgrade](/antalya/cas/operations/upgrade#recovery-copy) copies the pool with every server stopped. For a second copy of the data, use `BACKUP` to a destination outside the pool prefix. Replication between servers of one pool is not affected.
- **Another writer** under the prefix: a second pool, a sync script, a tool. A foreign body under a blob key can be reused unread when its size matches. A body of another size fails the insert with `CORRUPTED_DATA`.
- **Versioning and soft delete** on the prefix. Deletes leave markers or copies, and `GC` frees no space.
- **Deleting pool objects by hand or by rule.** This is unsupported. `CAS` does not detect it as the cause of a loss and does not repair it.

A writable disk refuses to create a pool at a prefix that already holds other objects: `INVALID_STATE`, `missing _pool_meta over a non-empty pool prefix`. The check lists only keys below the new prefix. Creating a pool at `p/x` when one exists at `p` is not refused. Creating a pool at `p` when one exists at `p/x` is refused. Never nest pool prefixes.

### Abort rule for incomplete uploads {#multipart-rule}

A server that stops during a multipart upload can leave unfinished parts under `<pool-prefix>/blobs/` and, with S3 staging, under `<pool-prefix>/staging/<server id>/<writer_epoch>/`. Listings omit them and S3 bills for them. Add this rule for AWS S3. Change the two marked values.

```xml
<LifecycleConfiguration xmlns="http://s3.amazonaws.com/doc/2006-03-01/">
  <Rule>
    <ID>cas-abort-incomplete-multipart</ID>
    <Filter><Prefix>cas/</Prefix></Filter> <!-- change: pool prefix followed by / -->
    <Status>Enabled</Status>
    <AbortIncompleteMultipartUpload><DaysAfterInitiation>1</DaysAfterInitiation></AbortIncompleteMultipartUpload> <!-- change: more days than your longest upload takes -->
  </Rule>
</LifecycleConfiguration>
```

The same rule with the `aws` CLI. The command replaces every lifecycle rule of the bucket: add the rules you already have to the JSON first.

```bash
# change: BUCKET, the prefix, the days. A new bucket (aws s3api create-bucket) has versioning off.
aws s3api put-bucket-lifecycle-configuration --bucket BUCKET --lifecycle-configuration '{"Rules":[{"ID":"cas-abort-incomplete-multipart","Filter":{"Prefix":"cas/"},"Status":"Enabled","AbortIncompleteMultipartUpload":{"DaysAfterInitiation":1}}]}'
aws s3api get-bucket-lifecycle-configuration --bucket BUCKET
```

If the disk sets `key_compatibility_prefix`, use its expanded value as the prefix instead of the endpoint key.

## Next {#next}

- Set up a pool: [quick start](/antalya/cas/quick-start), [two servers](/antalya/cas/two-servers).
- A mount fails or `GC` fails: [troubleshooting](/antalya/cas/operations/troubleshooting).
