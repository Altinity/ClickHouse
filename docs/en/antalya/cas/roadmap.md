---
description: 'CAS status and limits: what CAS does not support and its known limits: refused configurations, statements that behave differently on a CAS disk, and operational hazards, each with what you see and what to do.'
sidebar_label: 'Status and limits'
sidebar_position: 9
slug: /antalya/cas/roadmap
title: 'CAS Status and Limits'
doc_type: 'reference'
---

# Status and limits {#status-and-limits}

This page lists what `CAS` does not support and the limits you can hit. `CAS` is generally available as the cold tier of a storage policy for `ReplicatedMergeTree` tables whose hot tier is on local disks (see the [overview](/antalya/cas#what-it-is-for)). Each row gives what you see and what to do.

## Platforms and configurations {#platforms}

| Limit | What you see | What to do |
|---|---|---|
| Azure Blob Storage | A writable disk does not start: `NOT_IMPLEMENTED`, `Azure does not support single-attempt listing requests` (the word after `single-attempt` can also be `metadata` or `removal`) | Use S3 |
| A store that ignores conditional writes | The capability probe refuses the disk at start | Use a store that qualifies. See [bucket requirements](/antalya/cas/bucket-requirements) |
| Versioning or soft delete on the pool path | Versioning: the probe usually refuses the disk. Soft delete is not detected: `GC` reports space as freed and the bill stays | Turn both off before the first start. See [what must not run on the bucket](/antalya/cas/bucket-requirements#must-not) |
| Google Cloud Storage | Not supported for production yet | See [platform support](/antalya/cas/bucket-requirements#platform-support) before you rely on it |
| `encrypted` disk over a `CAS` disk | `NOT_IMPLEMENTED`: `Encrypted disk cannot wrap a content-addressed disk (<disk>). Use server-side encryption of the object storage instead` | Encrypt in the object store |
| `SYSTEM RELOAD CONFIG` | A changed `CAS` disk setting is not applied | Restart the server. See [set a CAS disk setting](/antalya/cas/configuration#disk-config) |

## Statements and table types {#statements}

| Limit | What you see | What to do |
|---|---|---|
| Persistent `Join` and `Set` tables (`persistent = 1`) | `INSERT` fails with `NOT_IMPLEMENTED`: `Autocommit writes are not supported for content part files on a content-addressed disk`. The rows of the failed `INSERT` stay visible until restart, then the table is empty | Keep the table on another disk. `Log`, `TinyLog` and `StripeLog` work |
| `always_use_copy_instead_of_hardlinks = 1` on a table | A mutation never finishes: `system.mutations` shows `is_done = 0` and a `latest_fail_reason` with `NOT_IMPLEMENTED` | `ALTER TABLE db.t RESET SETTING always_use_copy_instead_of_hardlinks`. The stuck mutation then completes |
| A repeated `FREEZE WITH NAME` | The second freeze succeeds. If a part with that name holds other files by then, the snapshot of the part lists the files of both versions | Use a new name for each freeze |
| `Ordinary` database: table named `detached` or `moving` | `CREATE TABLE` fails with `not a part file path`. In a database named `detached`, the first `INSERT` fails with an exception: `moveDirectory ... has an unsupported shape` | Use an `Atomic` database |
| `Ordinary` database: `CREATE TABLE` right after `DROP TABLE` of the same name | Fails for some minutes with `CAS write could not be committed (CAS namespace ... is Removing in the catalog ...)` | Retry `CREATE TABLE` later |
| `Ordinary` database: `BACKUP` | Fails with `SUPPORT_IS_DISABLED`: `BACKUP via temporary hard links is not supported on a CAS disk yet; use an Atomic database` | Use an `Atomic` database |
| Tables with a projection | The server keeps the small metadata files of every part it wrote since start in memory, about 2.7 KB per column, more with skip indexes. It matters only for wide tables (100 columns or more) with thousands of such parts | Merges release it. `DETACH TABLE` and `ATTACH TABLE`, or a restart, release all of it |
| `use_reader_executor` | The setting has no effect on a `CAS` disk. Results are the same | None needed |

## Backup {#backups}

`BACKUP` and `RESTORE` work, with these limits:

| Limit | What you see | What to do |
|---|---|---|
| A `CAS` disk as a backup destination | The `BACKUP` is rejected | Back up to `S3(...)`, `File` or another disk. See [backup](/antalya/cas/operations/backup#limitations) |
| Sharing between backups and the pool | A backup does not keep pool sharing, so its size follows the logical files | Plan the destination size. See [backup](/antalya/cas/operations/backup) |
| `FREEZE` as a backup | It keeps a snapshot inside the pool, not an independent copy | Use `BACKUP`. See [`FREEZE`](/antalya/cas/operations/backup#freeze) |

## Pool format and upgrades {#pool-format}

A pool written by 26.6 must be converted before a newer server uses it: follow [upgrade from 26.6](/antalya/cas/operations/upgrade). Every later release opens a pool written by 26.8 or later.

## Operational hazards {#hazards}

Each hazard has one page that holds the procedure.

| Hazard | What you see | Where to read |
|---|---|---|
| A wrong prefix | A writable disk pointed at an empty prefix creates a new pool, so tables look empty | Check the prefix before the first start. See [bucket requirements](/antalya/cas/bucket-requirements#must-not) |
| Object store outage | After the mount lease lapses, an `INSERT`, a mutation wait or a replica fetch fails with `NETWORK_ERROR`: `mount lease not held; backing may be temporarily unreachable`. Replicas can differ in `count()` until they converge | [Writes are paused](/antalya/cas/operations/health#writes-paused) |
| A store that loses or damages objects | All replicas share one copy of the data, so another replica does not help. `CAS` cannot repair the loss | [How reliable the store must be](/antalya/cas/bucket-requirements#store-reliability) |
| A restart during a store outage | A server whose `CAS` disk cannot open its pool does not start. Its tables on local disks are not available either | [Bad state D](/antalya/cas/operations/health#store-throttling) |
| A failed `ALTER` on a plain `MergeTree` table | The statement returned an error and can still take effect after a restart, or in part | [What to do with a failed `ALTER`](/antalya/cas/operations/troubleshooting#failed-alter) |
| A failed `INSERT` | The `INSERT` returned an error, but the part may have committed. A blind retry can duplicate rows or skip rows | [What to do with a failed insert](/antalya/cas/operations/health#failed-insert) |
| Delayed space reclamation | `DROP TABLE`, `DROP PARTITION` and merges free space only in later `GC` rounds | [Garbage does not pile up](/antalya/cas/operations/health#check-garbage) |
| More requests than a plain S3 disk | `GC`, leases and logs send extra requests. Unless you set replicas to fetch merged parts, each replica runs each merge and uploads the result | [Merges on replicas](/antalya/cas/deployment#merges), [capacity and cost](/antalya/cas/operations/capacity) |

Back to the [overview](/antalya/cas).
