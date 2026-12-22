---
description: 'System table with one row per member (mount lease) in the pool of each CAS disk: who is mounted, with which lease.'
sidebar_label: 'cas_pool_members'
sidebar_position: 31
slug: /operations/system-tables/cas_pool_members
title: 'system.cas_pool_members'
doc_type: 'reference'
---

## Description {#description}

`system.cas_pool_members` has one row per mount lease in the pool of each [CAS](/antalya/cas/how-it-works#glossary) disk, for every server of the pool, not only this one. Use it to check leases, epochs and members of a shared pool.

**Reading this table sends requests to the store.** `system.cas_disks` does not. Each read sends a paginated `LIST`, one `GET` per lease, and one more `GET` of the owner object for a `Terminated` or `Fenced` lease. A disk that is not mounted, or whose pool is gone, has no row. A cache disk over a CAS disk has no rows: its leases show under the CAS disk's name.

- A `WHERE` on `disk_name` (`=` or `IN`) is applied before the listing, so only the disks it keeps are listed.
- A failed listing fails the query, with the disk name in the message. To get answers for the other disks while one pool is unreachable, read one disk per query.
- This server's own state of a disk needs no store request: see [`system.cas_disks`](/operations/system-tables/cas_disks).

`NULL` means the value is not available for this row. Zero counts and false flags are measured values.

## Columns {#columns}

| Column | Type | Meaning |
|---|---|---|
| `disk_name` | `LowCardinality(String)` | The CAS disk whose pool was listed. |
| `pool_id` | `String` | Identity of the pool. Tells pools apart across servers. |
| `server_root_id` | `LowCardinality(String)` | The server id this lease belongs to. |
| `is_local` | `UInt8` | `1` for this server's own server id on the disk. It does not prove that the stored lease belongs to this process: `server_uuid` and `writer_epoch` do. |
| `state` | `Enum8` | State of the lease. See [States](#states). |
| `hostname` | `LowCardinality(String)` | Hostname from the lease body. |
| `process_id` | `UInt64` | Process id from the lease body. |
| `server_uuid` | `UUID` | UUID of the server that holds the lease (the content of its `uuid` file). It stays the same across restarts; `writer_epoch` tells the incarnations apart. Zero UUID when the lease body does not decode. |
| `writer_epoch` | `UInt64` | Writer epoch of the incarnation. |
| `lease_renewal_number` | `UInt64` | Number of the last write of the lease: a claim, a renewal, a farewell or a fence. |
| `lease_renewal_time` | `DateTime64(3)` | Time the writer stamped at its claim, renewal or farewell. A fence write keeps it. |
| `lease_expiration_time` | `DateTime64(3)` | When the lease expires unless renewed. It is the holder's wall-clock value: this server's clock can differ. |
| `build_sequence_watermark` | `Nullable(UInt64)` | Oldest build in flight; with none in flight, the number the next build gets. `NULL` once the holder said farewell. |
| `is_fenced` | `UInt8` | `1` if the lease is fenced. A fence is final for the incarnation, not for the lease: a new incarnation can claim it. |
| `is_retirement_verified` | `UInt8` | `1` if the removal of a retired member verified its retirement. |

A `Corrupt` lease whose mount body does not decode has default values: empty `hostname`, zero UUID, the Unix epoch in both times, and `0` in the numeric columns and flags. `build_sequence_watermark` is `0`, not `NULL`. A `Corrupt` lease whose owner object does not decode shows its lease. An owner without a mount object has no row.

## States {#states}

| `state` | Meaning |
|---|---|
| `Live` | The lease has not expired, or expired less than half a lease time ago (clock margin). |
| `Expired` | The lease is past that. The holder may be dead or only slow: this is clock arithmetic, not proof. |
| `Terminated` | The holder said farewell. |
| `Fenced` | The lease was durably revoked, by GC or by the holder itself. |
| `Retired` | A `Terminated` or `Fenced` lease whose member was removed by `SYSTEM CAS DROP POOL MEMBER`. |
| `Corrupt` | The mount body does not decode, or the owner object of a `Terminated` or `Fenced` lease does not. |

A server started under a retired server id rejoins only from `Retired` with `is_retirement_verified = 1`. `Retired` with `is_retirement_verified = 0` alone does not allow a rerun of `SYSTEM CAS DROP POOL MEMBER`: follow the [rerun rule](/antalya/cas/operations/servers#rerun-rule).

The enum can get new values. A monitor must accept a label it does not know.

## Where the other facts are {#other-tables}

| Fact | Table and column |
|---|---|
| Whether this server's disk serves requests, and why not | [`system.cas_disks`](/operations/system-tables/cas_disks): `state`, `state_detail` |
| Lease renewal in progress, attempts, last error | `system.cas_disks`: `is_lease_renewal_in_progress`, `lease_renewal_attempts`, `last_lease_renewal_error` |
| Tables stuck behind an uncertain write | `system.cas_disks`: `namespaces_wedged` |
| Whether this server leads GC, and when GC last succeeded | [`system.cas_gc`](/operations/system-tables/cas_gc): `is_leader`, `last_success_time` |
| Backlog of blobs waiting for deletion | [`system.cas_gc_log`](/operations/system-tables/cas_gc_log): `blobs_pending_delete` of the last committed `RoundFinish` row |

What to watch every day: [monitoring](/antalya/cas/operations/monitoring#system-tables).

## Examples {#examples}

### Who is in the pool {#who-is-in-the-pool}

```sql
SELECT server_root_id, is_local, state, hostname, process_id, writer_epoch, lease_expiration_time
FROM system.cas_pool_members
WHERE disk_name = 'cas'
ORDER BY server_root_id
```

### Members that are not live {#members-that-are-not-live}

Every row here is a server that is down, stopped or removed. Check `Expired` rows first: the holder may be dead, slow or unreachable. Confirm that it is offline before a removal.

```sql
SELECT server_root_id, state, hostname, lease_expiration_time, is_retirement_verified
FROM system.cas_pool_members
WHERE disk_name = 'cas' AND state != 'Live'
ORDER BY state, server_root_id
```

### Removals to finish {#removals-to-finish}

A `Retired` row with `is_retirement_verified = 0` is a removal that stopped before its verified mark. See the rerun rule above.

```sql
SELECT disk_name, server_root_id, state, is_retirement_verified
FROM system.cas_pool_members
WHERE state = 'Retired' AND NOT is_retirement_verified
```

## See also {#see-also}

- [`system.cas_disks`](/operations/system-tables/cas_disks): this server's state of each CAS disk.
- [`system.cas_gc`](/operations/system-tables/cas_gc): what the garbage collector of each disk does now.
- [`system.cas_gc_log`](/operations/system-tables/cas_gc_log): per-round GC event log.
- [`system.cas_log`](/operations/system-tables/cas_log): per-decision event log of GC and writers.
- [`SYSTEM CAS GC RUN`](/antalya/cas/reference/statements#sql-gc-run) and [`SYSTEM CAS DROP POOL MEMBER`](/antalya/cas/reference/statements#sql-drop-pool-member).
