---
description: 'Content-addressed storage (CAS) stores each large MergeTree part file once in your bucket, named by a fingerprint of its content. What it is, what it solves, what it does not, and where to read next.'
sidebar_label: 'Overview'
sidebar_position: 1
slug: /antalya/cas
title: 'Content-Addressed Storage'
doc_type: 'guide'
---

# Content-addressed storage {#content-addressed-storage}

`CAS` is a disk type for `MergeTree` tables on object storage such as S3.

- It stores each large part file once in the bucket. The object name is a hash of the file content. Small files live inside the manifest of each part.
- Many servers can share one bucket path. Large files with the same hash, in the same pool, are stored once.
- All bookkeeping lives in the bucket. `CAS` keeps no state in `Keeper`.
- A background cleaner (`GC`) deletes files that no table uses any more.
- `CAS` is experimental. It ships in Altinity Antalya builds.

To try it now, go to the [quick start](/antalya/cas/quick-start).

## How it works, explained simply {#explained-simply}

Think of a shared storage room with many boxes.

| In the storage room | In `CAS` |
|---|---|
| Each box has a label. The label is a fingerprint of what is inside the box. | Each part file is one object (a blob). Its name is the hash of its bytes. |
| Two boxes with the same content get the same label. The room keeps only one. | Equal large files are stored once, for all tables and all servers. Small files are stored in each manifest. |
| Each table has a list card. The card says which boxes the table uses. | Each part has a manifest. It lists the blobs of the part. |
| A name board says which card is current for each part. | Refs point part names to manifests. They are appended as immutable log records. Lease and catalog objects also change. |
| A cleaner walks the room. It removes every box that no card mentions. | `GC` deletes blobs and manifests that no ref reaches. |
| Each worker has a key card that expires soon. The worker renews it again and again. | Each server has a mount lease in the bucket. It renews the lease every 10 s. Without a fresh lease, it stops writing. |

The order matters in two places:

- A writer stores the card (manifest) first and records a precommit. Then it publishes or reuses the boxes (blobs). Then it promotes the part on the name board.
- The cleaner never removes a box at once. It marks the box in one round. It removes it in a later round.

So space comes back some time after `DROP`, not at once.

## What it solves and what it does not {#solves}

| Need | Does `CAS` help? | Why |
|---|---|---|
| One copy of the data for all replicas | Yes | Replicas on one bucket path share blobs. A fetch moves the manifest, with its inline small files. It does not upload the large files again when their blobs exist. |
| No shared-storage state in `Keeper` | Yes | Refs, leases and `GC` state are objects in the bucket. `ReplicatedMergeTree` still uses `Keeper` for its replication log. |
| Same data in several tables stored once | Partly | Equal files are stored once when their payload, the hash algorithm and the pool match. Column data (`.bin`), marks in the `.mrk`–`.mrk3` and `.cmrk`–`.cmrk3` formats and an uncompressed `primary.idx` are always objects. Other small files are stored inside each manifest. Equal rows inside different parts are not shared. |
| Lower storage bill | Partly | Duplicate files cost nothing. But `GC`, leases and logs send extra requests. Space returns only after `GC` rounds. |
| Hot data with many small inserts | Partly | It works. But `GC` work grows with the change rate and the number of parts. A cold tier is the better fit. |
| Backup | Partly | `BACKUP` and `RESTORE` work. A backup stores identical files once within itself, not blobs across the pool, so its size follows the logical files. `FREEZE` is not a backup. |
| Any S3-compatible store | Partly | The store must enforce conditional writes. AWS S3 works. Google Cloud Storage support is implemented, and its release gate is pending: the regular `gcs_hmac` live tests passed on an earlier build, the `gcp_oauth` live tests and the held-delete and response-loss scenarios have not run against real GCS, and CI does not supply the credentials required by `test_gcs_live`, so its live cases are skipped. Azure Blob Storage has no `CAS` conditional-write dialect yet. |
| Encryption | No | `CAS` does not encrypt. An `encrypted` disk cannot wrap a `CAS` disk. Use encryption in the bucket. |
| Protection from people with write rights on the bucket | No | Anyone who can write or delete under the path can damage the pool. Guard the bucket credential like an admin password. |
| Replacement for zero-copy replication | No | Both stay available. You turn on `CAS` per disk. |

## When not to use it {#when-not}

Do not use `CAS` in these cases:

- You need an interface that does not change. `CAS` is experimental: settings, `SYSTEM CAS` statements, system tables and metric names can change between releases. For the pool format, see the [compatibility position](#status).
- Your object store ignores conditional writes. A writable disk checks this at start and refuses a store that fails. The per-disk key `skip_access_check` skips part of that check, so a successful start does not always mean the check ran.
- You cannot give the pool its own bucket path. Lifecycle rules (except `AbortIncompleteMultipartUpload`), sync jobs, versioning and Object Lock on that path break the pool.
- You need ClickHouse to encrypt the data.
- Your only store is Azure Blob Storage.

## Deployment guidance {#deployment-guidance}

`GC` work grows with how much changes in the pool. A pool with very many parts from many servers, or with fast-churning data, has longer `GC` rounds.

- **Put `CAS` on a cold tier.** Keep hot, fast-churning parts on a local or plain S3 tier. `CAS` holds the large, slow-moving tail, where sharing pays most and `GC` traffic is low.
- **Split a large fleet into several pools.** With tens of servers, or thousands of tables and millions of parts, give each shard its own prefix. Shards can share one bucket. Each prefix is an independent pool with its own refs, leases and `GC`.

```xml
<endpoint>https://bucket.s3.amazonaws.com/cas/{shard}</endpoint>
```

Each pool owns its prefix. Its bucket credential is its trust boundary. See [what must not run on the bucket](/antalya/cas/bucket-requirements#must-not) and [the trust boundary](/antalya/cas/bucket-requirements#trust-boundary).

For replicated tables, set [`execute_merges_on_single_replica_time_threshold`](/reference/settings/merge-tree-settings/other#execute_merges_on_single_replica_time_threshold) above your usual merge time. The setting makes the choice best effort: a replica can still merge after it waits, or fetch. Budget for repeated merges.

## Compared with zero-copy replication {#zero-copy}

Zero-copy replication shares part bytes too, but it keeps local metadata for every shared S3 object on every replica. A commit spans local disk, S3 and `Keeper`. `CAS` replaces this with one system: the bucket.

```mermaid
graph LR
    subgraph today["Zero-copy replication"]
        R1["Replica 1<br/>local disk: object refs"] -->|"locks and in-flight ops"| K["Keeper"]
        R2["Replica 2<br/>local disk: object refs"] -->|"locks and in-flight ops"| K
        R1 -.->|"shares bytes"| S1["S3"]
        R2 -.->|"shares bytes"| S1
    end
    subgraph cas["CAS: content-addressed pool"]
        C1["Replica 1"] -->|"publish a ref"| P["S3 pool<br/>(refs, leases, GC: all in-bucket)"]
        C2["Replica 2"] -->|"publish a ref"| P
    end
```

## Status {#status}

`CAS` is experimental. Settings, `SYSTEM CAS` statements, system tables and metric names can change between releases. `metadata_type = cas` is opt-in per disk, so adopting it does not require migrating an existing deployment.

**Compatibility position.** Starting with release 26.8:

- **Later releases read your pool.** A pool written by 26.8 or a later release can be opened by every later release. The format can evolve, but only in steps that keep older objects readable.
- **An offline migration is the exception.** In rare cases an upgrade can require an offline migration of the pool. Such a release documents the migration and ships the tool for it.
- **You can go back.** If a release starts to write a format that an older release cannot read, a setting keeps it writing the older format. The new format is written only after you opt in.

A pool written by a release before 26.8 needs the documented migration: see [Migrating a pool to generation 4](/antalya/cas/operations/migration#migrate-generation-4) and [Upgrading a pool from 26.6.x](/antalya/cas/configuration#upgrading-from-26-6). Across that migration, mixed versions on one pool are not supported and a migrated pool cannot be downgraded. Rolling upgrades inside one pool generation are described next to the settings that need them, for example [enabling `Packed` parts](/antalya/cas/configuration#enabling-packed-parts). Read the migration page before you upgrade a server that mounts a pool. For what the bucket must support, see [bucket requirements](/antalya/cas/bucket-requirements).

## Map of the pages {#map}

| Read this | When you want to |
|---|---|
| [Quick start](/antalya/cas/quick-start) | Install `CAS` and create the first table in copy-paste steps |
| [What is in the bucket](/antalya/cas/bucket-layout) | Know which objects `CAS` writes, who deletes them, and what you must not touch |
| [Tuning](/antalya/cas/tuning) | Choose the hash, pack small parts into one object, set lease and `GC` timing, size caches |
| [Health in five minutes](/antalya/cas/operations/health) | Check that a running pool is healthy, and act on the three common bad states |
| [Bucket requirements](/antalya/cas/bucket-requirements) | Check that your store and bucket qualify |
| [Configuration](/antalya/cas/configuration) | Look up every setting |
| [Monitoring](/antalya/cas/operations/monitoring) | Build alerts and read every metric |
| Dashboards and alert rules | Install ready-made Grafana dashboards and Prometheus rules. The files are in the source repository, in `utils/cas-monitoring/` (path from the repository root). The server packages do not install them: take them from a checkout of the version you run. Its `README.md` explains the installation |
| [Troubleshooting](/antalya/cas/operations/troubleshooting) | Find a fix by symptom or error message |
| [Backup](/antalya/cas/operations/backup) | Back up and restore a table on `CAS` |
| [Migration](/antalya/cas/operations/migration) | Move data onto `CAS`, or remove a server from a pool |
| [Debugging](/antalya/cas/operations/debugging) | Trace a failure, read command output, file a bug |
| [Architecture](/antalya/cas/architecture/) | Read how the protocol works inside |
| [Roadmap](/antalya/cas/roadmap) | See what is shipped, planned, and not pursued |
