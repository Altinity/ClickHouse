---
description: 'Content-addressed storage (CAS) stores each large MergeTree part file once in your bucket, named by a hash of its content. What it is for, when not to use it, and a map of the pages.'
sidebar_label: 'Overview'
sidebar_position: 1
slug: /antalya/cas
title: 'Content-Addressed Storage'
doc_type: 'guide'
---

# Content-Addressed Storage {#content-addressed-storage}

`CAS` is a disk type for `MergeTree` tables on object storage such as S3. It stores each large part file once in the bucket, under a name that is the hash of its content. Servers that share one bucket path (a pool) share these files, so replicas hold one copy of the data. All `CAS` metadata is in the bucket. `CAS` stores nothing in `Keeper`.

`CAS` is part of Altinity Antalya builds. Trial on one server: [quick start](/antalya/cas/quick-start). Production: [bucket requirements](/antalya/cas/bucket-requirements), then [two servers](/antalya/cas/two-servers), then [health checks](/antalya/cas/operations/health). Background: [how CAS works](/antalya/cas/how-it-works).

## What it is for {#what-it-is-for}

| Use | Status |
|---|---|
| Cold tier of a storage policy for `ReplicatedMergeTree` tables, on a cluster whose hot tier is on local disks | Generally available |
| The same layout for plain `MergeTree` tables | Possible, not generally available. A failed `DETACH`, `ATTACH` or `INSERT` on the `CAS` volume can take effect later: see [failed `ALTER`](/antalya/cas/operations/troubleshooting#failed-alter) and [failed `INSERT`](/antalya/cas/operations/health#failed-insert) |
| `CAS` as the only storage of a table | Possible, not recommended, not generally available |
| Servers added and removed dynamically on one shared pool | Possible, not recommended, not generally available |

The production examples use the cold tier layout. The quick start uses one `CAS` disk for a trial.

On a cluster with many shards, use one pool per shard: put `{shard}` in the pool prefix. Each pool has one `GC` leader, and its load grows with the writes and the metadata changes of every server on the pool. One pool per shard keeps that load per shard.

## When not to use it {#when-not}

Do not use `CAS` in these cases:

- **Your store can lose or damage objects.** The pool keeps one copy of the data for all replicas. See [how reliable the store must be](/antalya/cas/bucket-requirements#store-reliability).
- **Your store ignores conditional writes.** A writable disk tests this at start and refuses a store that fails. The disk key `skip_access_check` skips part of this test. See [bucket requirements](/antalya/cas/bucket-requirements#capability-table).
- **The pool cannot have its own bucket path.** Lifecycle rules (except `AbortIncompleteMultipartUpload`), sync jobs, versioning, soft delete and Object Lock on that path break the pool. See [what must not run on the bucket](/antalya/cas/bucket-requirements#must-not).
- **ClickHouse must encrypt the data.** An `encrypted` disk cannot wrap a `CAS` disk. Encrypt in the object store.
- **Your only store is Azure Blob Storage.** A writable `CAS` disk does not start on it.
- **You need a table or database type that `CAS` limits.** Persistent `Join` and `Set` tables and `Ordinary` databases are examples. See [status and limits](/antalya/cas/roadmap).
- **The data is hot and changes fast.** It works, but `GC` work grows with the change rate and the number of parts. Test with your own load, or keep that data on a local disk.

## What you get {#what-you-get}

| You get | How |
|---|---|
| One copy of a file for all replicas | Replicas on one pool path share blobs (see the [glossary](/antalya/cas/how-it-works#glossary)). Files with the same bytes, hash algorithm and pool are stored once, across tables too. |
| No file upload on fetch | A replica that fetches a part from another replica of the same pool receives the manifest. It does not copy the large files whose blobs exist. |
| No `CAS` state in `Keeper` | Refs, leases and `GC` state are objects in the bucket (see the [glossary](/antalya/cas/how-it-works#glossary)). `ReplicatedMergeTree` still uses `Keeper` for its replication log. |
| Space freed by `GC` | `GC` (garbage collection, see the [glossary](/antalya/cas/how-it-works#glossary)) deletes files that no table uses in the background. Space returns some time after a `DROP`, not at once. |
| `BACKUP` and `RESTORE` | They work. A backup does not keep pool sharing: its size follows the logical files. See [backup](/antalya/cas/operations/backup). |

What `CAS` does not change:

- The store gets more requests than with a plain S3 disk. `GC`, leases and logs send extra requests, and each replica runs its own merge unless you let one replica merge and the others fetch (`execute_merges_on_single_replica_time_threshold`). See [merges on replicas](/antalya/cas/deployment#merges).
- Equal rows inside different parts are not shared. Only whole files with equal bytes are.
- Anyone who can write or delete under the pool path can damage the pool. Guard the bucket credential like an admin password.

Zero-copy replication also shares bytes. It keeps local metadata for every shared object on every replica and coordinates through `Keeper`. `CAS` replaces both with the bucket. A `CAS` disk does not use zero-copy replication.

## What it needs {#what-it-needs}

- **A bucket that meets the requirements.** The store enforces conditional writes. The pool has its own path, with no versioning and no soft delete. Check the [bucket requirements](/antalya/cas/bucket-requirements) before the first start. The checklist and the access policy are written for AWS S3.
- **`Keeper` for replicated tables,** as for any `ReplicatedMergeTree`.
- **A local disk for the hot tier,** and a storage policy with a `CAS` volume for the cold tier.

## Status {#status}

The limits of the current release are in [status and limits](/antalya/cas/roadmap).

To use a pool that a release 26.6 server wrote, follow [upgrade from 26.6](/antalya/cas/operations/upgrade) before you start a newer server on it.

## Map of the pages {#map}

The tables list every page.

**Something is wrong**

| What happened | Read |
|---|---|
| An alert fired | [Alert rules](/antalya/cas/operations/monitoring#alert-rules): meaning and first action of each rule |
| Writes stopped or fail on one server | [Writes are paused](/antalya/cas/operations/health#writes-paused) |
| An `INSERT` failed with a CAS message: was the data written? | [Failed insert](/antalya/cas/operations/health#failed-insert) |
| The bucket grows while the tables stay the same size | [Bucket grows](/antalya/cas/operations/troubleshooting#bucket-grows) |
| Fix a problem from its symptom or message | [Troubleshooting](/antalya/cas/operations/troubleshooting) |
| Look up an error message: code, meaning, fix | [CAS error messages](/antalya/cas/reference/errors) |
| Investigate a failure with the log tables, and file a bug | [Investigation](/antalya/cas/operations/debugging) |

**Set up**

| I want to | Read |
|---|---|
| Try `CAS` on one server | [Quick start](/antalya/cas/quick-start) |
| Understand the ideas and the terms | [How CAS works](/antalya/cas/how-it-works) |
| Check that my bucket qualifies | [Bucket requirements](/antalya/cas/bucket-requirements) |
| Run two servers on one bucket | [Two servers, one bucket](/antalya/cas/two-servers) |
| Run one server with a `CAS` cold tier on S3 | [One server only](/antalya/cas/two-servers#one-server) |
| Choose a layout, pools, server ids, caches and the settings to decide before production | [Plan a deployment](/antalya/cas/deployment) |
| Choose the lease time | [Choosing the lease](/antalya/cas/configuration#lease-choice) |
| See what is not available | [Status and limits](/antalya/cas/roadmap) |

**Operate and look up**

| I want to | Read |
|---|---|
| Check that a running pool is healthy | [Health checks](/antalya/cas/operations/health) |
| Build dashboards and alerts | [Monitoring](/antalya/cas/operations/monitoring). Ready-made Grafana dashboards and Prometheus rules: `utils/cas-monitoring/` in a checkout of your version; see its `README.md` |
| Estimate bucket size and request cost | [Capacity and cost](/antalya/cas/operations/capacity) |
| Upgrade a 26.6 pool | [Upgrade from 26.6](/antalya/cas/operations/upgrade) |
| Back up and restore a table | [Backup and restore](/antalya/cas/operations/backup) |
| Move data onto or off `CAS`, or add a `CAS` disk to a table | [Move data to and from CAS](/antalya/cas/operations/migration) |
| Add a server or a replica, replace hardware, remove a server | [Add and remove servers](/antalya/cas/operations/servers) |
| Look up a setting: type, default, range | [Settings reference](/antalya/cas/configuration) |
| Change a setting (needs a restart) | [Set a CAS disk setting](/antalya/cas/configuration#disk-config) |
| Look up a `SYSTEM CAS` statement: syntax, privilege, output | [`SYSTEM CAS` statements](/antalya/cas/reference/statements) |
| Look up an offline `clickhouse-disks` command: flags, output, exit codes | [Offline tools](/antalya/cas/reference/tools) |
| Look up a system table | [`cas_disks`](/operations/system-tables/cas_disks) (disk state), [`cas_pool_members`](/operations/system-tables/cas_pool_members) (servers), [`cas_gc`](/operations/system-tables/cas_gc) (`GC` now), [`cas_gc_log`](/operations/system-tables/cas_gc_log) (`GC` rounds), [`cas_log`](/operations/system-tables/cas_log) (part writes, mounts) |
| Look up a metric or an event | Which to watch: [key metrics](/antalya/cas/operations/monitoring#key-metrics). All of them: [events](/antalya/metrics-and-events#cas), [metrics](/antalya/metrics-and-events#cas-metrics) |
| Know which objects are in the bucket | [What is in the bucket](/antalya/cas/bucket-layout) |
| Read the mechanisms | [Architecture, for developers](/antalya/cas/architecture/) |
