---
description: 'How many objects a part makes in a CAS pool, how bucket size relates to data size, when space returns after a delete, what costs requests, and how to measure it.'
sidebar_label: 'Capacity and cost'
sidebar_position: 4
slug: /antalya/cas/operations/capacity
title: 'CAS Capacity and Cost'
doc_type: 'guide'
---

# Capacity and cost {#capacity-and-cost}

Use this page to size a pool and to find what sends requests to its bucket. Each measured number comes with its conditions. The page has no prices: read the bill in your provider's usage report.

## Objects of a part {#objects-of-a-part}

| Object | How many | Key prefix | Size |
|---|---|---|---|
| Blob | One per file that is not stored in the manifest | `blobs/` | File size plus a header of 256 bytes by default (fixed when the pool is created). Shared by content across parts, tables and servers |
| Manifest | One per part | `cas/manifests/` | The file list plus the small files, `zstd`-compressed |
| Ref log record | Three per new part (precommit, promote, rename to the final part name) and one per removal. Concurrent writes to one table can share a record | `cas/ns/stream/` | Small. `GC` deletes records it has folded |
| Deletion intent | One per condemned blob, until a round after the body delete | `blob-intents/` | Small |
| Control and staging objects | A few per pool and server. Staging files exist only with `cas_staging_backend = s3` | `gc/`, `cas/ref_catalog`, `_pool_meta`, `staging/`, `roots/` | Small, except some `GC` objects that grow with the pool. A staging file or a loose file under `roots/` is as large as the file; staging can hold whole uploads |

A file becomes a blob when it is column data (`.bin`), marks (`.mrk`, `.mrk2`, `.mrk3`, `.cmrk`, `.cmrk2`, `.cmrk3`), `primary.idx`, `data.packed`, or any file above 1 MiB. Other files up to 1 MiB, such as `count.txt`, `checksums.txt`, `primary.cidx` and the `data.cmrk4` marks of a `Compact` part, go inside the manifest, up to 16 MiB per manifest.

| Part | Blobs with default settings |
|---|---|
| `Compact` | 1: `data.bin` |
| `Wide` | At least 2 per column (data and marks). A `String` column adds 2 more |
| `Packed` (experimental, off by default) | 1: `data.packed` |

The files of a projection are in the manifest of its part, under the projection directory, and follow the same rules. A projection adds its own blobs, not a manifest.

## Bucket size against data size {#bucket-size}

The bucket holds each unique file once, plus a header per blob, the manifests, the control objects and the garbage that waits for `GC`. It can hold more: staging files, incomplete multipart uploads, and objects that soft delete keeps after `GC` deleted them.

| Figure | Meaning | Source |
|---|---|---|
| `blob_references_payload_bytes` | Bytes of all references to blobs, a shared blob counted per reference. The data as the tables see it | `system.cas_gc`, `SYSTEM CAS FSCK` |
| `blobs_referenced_payload_bytes` | Bytes of the blobs that live parts use, each once, header excluded | `system.cas_gc` |
| `blobs_reachable_stored_bytes` | The same blobs as stored, headers included | `SYSTEM CAS FSCK` |
| `blobs_condemned_stored_bytes` | Blobs in the deletion pipeline that still have a body | `system.cas_gc` |
| `blobs_listed_stored_bytes` | Every blob body in the bucket, used or not | `SYSTEM CAS FSCK` |
| `inline_payload_bytes`, `manifests_owned_stored_bytes` | Small files inside manifests, and the manifests | `system.cas_gc` |

Saving from sharing: `blob_references_payload_bytes - blobs_referenced_payload_bytes`. Unused bytes in `blobs/`: `blobs_listed_stored_bytes - blobs_reachable_stored_bytes`, which includes writes in flight. The scan is not a snapshot, so this is not a promised saving: compare scans of the same scope on a quiet pool. Blobs outside the `GC` view are counted in `blobs_unaccounted`, with no byte figure. See [reading the unreferenced counters](/antalya/cas/reference/statements#fsck-unreferenced).

The cheap figures come from the last `GC` fold and send no request. `NULL` means unknown, not zero:

```sql
SELECT
    disk_name,
    blob_references_payload_bytes,
    blobs_referenced_payload_bytes,
    blobs_condemned_stored_bytes,
    manifests_owned_stored_bytes,
    inline_payload_bytes,
    statistics_time
FROM system.cas_gc
```

The scan measures the bucket. It reads the manifest of every part, so run it off-peak. See [how long it runs](/antalya/cas/reference/statements#fsck-duration):

```bash
clickhouse-client --format Vertical --query "SYSTEM CAS FSCK cas"
```

Replace `cas` with your disk name. While `GC` is stopped everywhere, `system.cas_gc` freezes and `blobs_condemned_stored_bytes` can read `0` with garbage in the bucket. The scan does not have this gap.

## When space returns after a delete {#space-returns}

**Drop a replicated table on every replica, or use `ON CLUSTER`.** The space stays while one replica still has the table. To check, run `SELECT count() FROM system.tables WHERE database = '<database>' AND name = '<table>'` on the others.

Space returns in later `GC` rounds, not at the delete. A blob goes through these steps:

1. The refs go away. `DROP PARTITION` and `DROP PART` remove each part with one ref log record. `DROP TABLE` waits `database_atomic_delay_before_drop_table_sec` (480 s) unless it has `SYNC`. The source parts of a merge wait `old_parts_lifetime` (480 s).
2. A round that sees no reference writes a deletion intent. Nothing is deleted.
3. A later round, in which the blob is still unused, deletes the body. This is when space returns.
4. A further round deletes the intent.

The earliest delete is in the round after the one that saw the blob unused. A round starts `cas_gc_interval_sec` after the previous round ends, so a long round delays the next one. With the defaults, space returns one to two minutes after the unused round plus the time of the rounds, so a few minutes when rounds are short. That figure follows from the round sequence and was not measured. A namespace that `GC` holds, or a dead mount, makes it longer.

| Setting | Default | Effect |
|---|---|---|
| `cas_gc_enabled` | `true` | `false` on every writable server stops reclamation |
| `cas_gc_interval_sec` | `60` | Wait between rounds |
| `cas_gc_round_intent_create_budget` | `0` (no limit) | Caps the deletion intents one round creates |
| `cas_gc_round_redelete_budget` | `0` (no limit) | Caps the condemned rows one round settles |
| `cas_gc_io_concurrency` | `48` | Parallel `GC` requests |
| `cas_gc_blob_delete_max_keys_in_flight` | `3072` | Keys in concurrent delete requests. Lower it when the store answers `SlowDown` |

A changed value needs a restart. See [settings](/antalya/cas/configuration#disk-settings).

Where to see it: `blobs_condemned`, `blobs_condemned_oldest_age_rounds` (a value that keeps growing means the queue is stuck), `last_round_end_time` and `last_round_status` in `system.cas_gc`. See [garbage does not pile up](/antalya/cas/operations/health#check-garbage). Cases in which space never returns are in [garbage collection](/antalya/cas/how-it-works#garbage-collection).

## What sends requests {#request-traffic}

| Source | Requests | Grows with |
|---|---|---|
| Insert | A manifest `PUT`, a precommit, a promote and a rename record (a `PUT` each, shared by concurrent writes to one table), and per blob file a `HEAD`, then a `PUT` (new) or a `GET` of the intent (existing). See [insert](/antalya/cas/how-it-works#insert) | Parts and blob files |
| Merge, mutation | The same for the result. Each replica runs the merge itself unless it fetches | Merges, replicas |
| Move to or from `CAS` (`MOVE PARTITION`, TTL move) | The insert sequence. Every byte is read from the source through the server. Blobs the pool already holds are normally not uploaded again | Bytes moved |
| Replica fetch on one pool | No blob bytes when the relink works. See [replica fetch](/antalya/cas/how-it-works#replica-fetch) | Parts fetched |
| Idle writable disk | One conditional `PUT` per `cas_mount_renew_period_ms` (10,000 ms): 6 a minute | Writable disks |
| `GC` round | The leader sends a `LIST` of `cas/ns/stream/` (one request per 999 keys), a `GET` per mount lease object, and a `GET` of `gc/state`. A fold adds about 2 `GET`s per live table, changed or not, and a `GET` per new record and per manifest. Deletes add a `HEAD` per blob and conditional `DELETE` requests, several keys each where the store allows. A follower reads `gc/state` and `gc/hb` | Rounds, live tables, reference objects, drops |
| First open of a table | A `GET` per ref log object it replays | Log length |
| `SELECT` from `system.remote_data_paths` | A walk of every part of the disk on this server | Parts |
| `SYSTEM CAS FSCK` | A walk of the pool | Pool size |

### Plain `S3` disk against `CAS` {#plain-vs-cas}

Typical requests per operation, for one part, counted from the code. Retries, multipart uploads, a blob that `GC` condemned (one more `PUT`) and ref log records shared by concurrent writes change the count.

| Operation | Plain `S3` disk | `CAS` |
|---|---|---|
| One `INSERT` | A `PUT` per file of the part, small files included | Per blob file a `HEAD`, then a `PUT` (new) or a `GET` of the intent (existing); small files in one manifest `PUT`; 3 ref log `PUT`s |
| One merge | The same as an `INSERT` for the result part, on each replica | The same as an `INSERT` for the result part, on each replica that merges |
| One `SELECT` of a cold part | A `GET` per file range read | The same, on the blob of each file. Files inside the manifest need no extra request |
| One replica fetch | No zero-copy replication by default: all bytes of the part come from the other replica, then a `PUT` per file | Relink fetch on one pool: a manifest `PUT` and ref log `PUT`s, no blob bytes. Without relink: the bytes, then the insert sequence |

On AWS S3, `PUT`, `COPY`, `POST` and `LIST` are billed as `PUT`-class requests; `GET` and `HEAD` as `GET`-class.

### Measured traffic {#measured}

These runs measured bytes at the network interface of the store. They report no request counts. One `Wide` part of 171.7 MiB (20 files), one table with one storage policy, `MOVE PARTITION` of that part, measured on a local S3-compatible store:

| Move | Into the store | Out of the store |
|---|---|---|
| Plain `S3` disk to plain `S3` disk (control) | 0.19 MB | 0.14 MB |
| Plain `S3` disk to `CAS`, `cas_staging_backend = local` | 180.6 MB | 180.4 MB |
| Plain `S3` disk to `CAS`, blobs already in the pool | 0.25 MB | 180.3 MB |
| Plain `S3` disk to `CAS`, `cas_staging_backend = s3`, repeated move | 361.5 MB | 360.9 MB |
| `CAS` to plain `S3` disk | 180.6 MB | 180.5 MB |

A move between two plain `S3` disks sends almost nothing through the server, and a move with `CAS` on either side sends the whole part. Blobs that the pool already holds are normally not uploaded again, but the source part is still read. With `cas_staging_backend = s3` the traffic doubled in this run.

**Creating and dropping tables about 28 times a second, from 16 concurrent loops, made one `GC` round last 1013 s.** Do not run that rate on one pool. Conditions: one server, local object storage, plain `MergeTree`, `cas_gc_interval_sec = 20`, 4 other tables inserting every 0.5 s, 900 s of load:

| Churn | Create and drop cycles per second | Longest round | Dropped tables waiting in the catalog |
|---|---|---|---|
| 2 concurrent loops | 29.8 | 3.3 s | about 650, flat |
| 16 concurrent loops | 28.5 | 1013 s | about 22,800 when that round ended |

No round failed in either run. With 16 loops one round absorbed the whole load, so cleanup lagged. With 2 loops at the same rate, `GC` kept up. After the load stopped and the server was restarted, the catalog drained in 4 rounds (about 6 minutes of rounds). Loads longer than 15 minutes, replicated tables and a shared S3 pool were not measured.

## Pools with many tables {#many-tables}

**Prefer fewer, larger tables.** Two costs grow with the number of tables and not with their size:

- **`GC` reads.** Each round that folds sends about 2 `GET`s per live table of every server, also for tables that did not change. A longer `cas_gc_interval_sec` lowers the request rate, and space returns later.
- **`CREATE` and `DROP`.** The whole pool has one catalog object, and each statement rewrites it. So the pool runs these writes one after another: about four per create and drop cycle of a table that writes to the `CAS` disk. The write latency of the store sets the limit, and more servers do not raise it. In the runs [above](#measured), one server with local object storage reached 28 to 30 cycles per second. A store with slower writes reaches less.

A `CREATE` that waits for its turn is normal under such load. Do not create and drop tables in a loop on a `CAS` disk: keep temporary tables on a local disk.

## Measure on your own server {#measure}

`cas_requests_total` counts attempts of `CAS` calls by object kind, request and outcome. It is not HTTP requests, and it leaves out retries inside the storage client, reads of part data and staging uploads. The limits are in [reading `cas_requests_total`](/antalya/cas/operations/monitoring#reading-cas-requests-total).

Read the counters twice on a quiet pool, some minutes apart, and subtract:

```sql
SELECT labels['object'] AS object, labels['request'] AS request, labels['outcome'] AS outcome, value
FROM system.dimensional_metrics
WHERE metric = 'cas_requests_total' AND value > 0
ORDER BY object, request, outcome
```

On an idle pool, the rows that grow are `server_root` with `compare_and_swap` (lease renewals) and the `gc_state` and `ref` rows (`GC`). For one `INSERT`, use the per-query events described in [requests of one query](/antalya/metrics-and-events#cas-requests-of-one-query). The events that say what work cost requests:

| Event | Counts |
|---|---|
| `CASBlobsWritten`, `CASBlobsReused` | Blobs uploaded and blobs found in the pool |
| `CASManifestsWritten` | Manifests written |
| `CASRefBatchedMutations`, `CASRefBatchFlushes` | Ref log changes, and the `PUT`s that carried them |
| `CASBlobsDeleted` | Blob bodies `GC` deleted |
| `CASRequestReissue` | Retries of the request engine |

## Costs more than expected {#costs-more}

- **Projection memory.** Tables with projections and 100 columns or more keep the small metadata files of the parts written since the start in memory. It matters with thousands of parts. Merges release it. See [status and limits](/antalya/cas/roadmap#statements).
- **Delayed reclamation.** Dropped data stays until later `GC` rounds, and heavy table churn makes rounds longer. See [garbage does not pile up](/antalya/cas/operations/health#check-garbage).
- **Duplicate merge traffic.** Each replica runs each merge and sends the requests for its result. To let one replica merge and the others fetch, set `execute_merges_on_single_replica_time_threshold` (on replicated tables, above your usual merge time) or `always_fetch_merged_part`. Keep at least one replica without `always_fetch_merged_part`. Replicas can still merge, so budget for repeated merges. See [merge and mutation](/antalya/cas/how-it-works#merge).
- **Cold start.** A table with a long ref log opens slowly. `SELECT` from `system.remote_data_paths` can run for minutes on a large pool.

## Next {#next}

- Watch the pool: [monitoring](/antalya/cas/operations/monitoring), [health checks](/antalya/cas/operations/health).
