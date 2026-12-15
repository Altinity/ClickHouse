---
description: 'System table with one row per member (mount slot) of the pool of each content-addressed (CAS) disk: who is mounted, with which lease.'
sidebar_label: 'cas_pool_members'
sidebar_position: 31
slug: /operations/system-tables/cas_pool_members
title: 'system.cas_pool_members'
doc_type: 'reference'
---

## Description {#description}

The `system.cas_pool_members` table has one row per mount slot in the pool of each content-addressed (CAS) disk of the
server. A pool can be shared by several servers, and the table lists every slot in it, not only this server's.
It is for diagnosing leases, epochs and members of a shared pool.
A cache disk over a CAS disk has no rows of its own: its slots show under the CAS disk's name.

A read lists the pool in the store: a paginated `LIST`, one `GET` per slot, and one more `GET` of the owner object
for a `Terminated` or `Fenced` slot. There is no log behind the table. A disk that is not mounted, or whose pool
is gone, has no slots and no row.

A `WHERE` on `disk_name` (`=` or `IN`) is applied before any listing, so only the disks it keeps are listed.
A failed listing fails the query, with the disk name in the message. Read one disk per query when you need the
other disks to answer while one pool is unreachable. This server's own state of a disk, which needs no store
request, is in [`system.cas_disks`](/operations/system-tables/cas_disks).

Zero counts and false flags are valid measured values. NULL means no value is available for this row, including unmeasured, unknown, or inapplicable values. Non-nullable coordinates may use documented zero or empty sentinels. Partial-scan counts may be lower bounds.

## Columns {#columns}

- `disk_name` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — The content-addressed disk whose pool was listed.
- `pool_id` ([String](/sql-reference/data-types/string)) — Identity of the pool the slot belongs to. Tells pools apart across servers.
- `server_root_id` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — The slot: a server root in the pool.
- `is_local` ([UInt8](/sql-reference/data-types/int-uint)) — `1` for the slot whose root id is this server's for the disk. It does not prove that the stored lease belongs to this process: `server_uuid` and `writer_epoch` do.
- `state` ([Enum8](/sql-reference/data-types/enum)) — State of the slot. See [States](#states).
- `hostname` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — Hostname from the lease body.
- `process_id` ([UInt64](/sql-reference/data-types/int-uint)) — Process id from the lease body.
- `server_uuid` ([UUID](/sql-reference/data-types/uuid)) — UUID of the server that holds the lease, the content of its `uuid` file. It stays the same across restarts; `writer_epoch` tells the incarnations apart. The zero UUID when the lease body does not decode.
- `writer_epoch` ([UInt64](/sql-reference/data-types/int-uint)) — Writer epoch of the incarnation.
- `lease_renewal_number` ([UInt64](/sql-reference/data-types/int-uint)) — Number of the last write of the lease: a claim, a renewal, a farewell or a fence.
- `lease_renewal_time` ([DateTime64(3)](/sql-reference/data-types/datetime64)) — Time the writer stamped at its claim, renewal or farewell. A fence write keeps it.
- `lease_expiration_time` ([DateTime64(3)](/sql-reference/data-types/datetime64)) — When the lease expires unless renewed. The stored wall-clock value: this server's clock can differ from the holder's.
- `build_sequence_watermark` ([Nullable(UInt64)](/sql-reference/data-types/nullable)) — Oldest build in flight. With none in flight, the number the next build gets. `NULL` once the holder said farewell.
- `is_fenced` ([UInt8](/sql-reference/data-types/int-uint)) — `1` if the slot is fenced. A fence is final for the incarnation, not for the slot: a new incarnation can claim it.
- `is_retirement_verified` ([UInt8](/sql-reference/data-types/int-uint)) — `1` if the removal of a retired member verified its retirement.

A `Corrupt` slot whose mount body does not decode has no lease, and its lease columns hold defaults: an empty
`hostname`, the zero UUID, the zero time (the Unix epoch) in both times, and `0` in `process_id`, `writer_epoch`,
`lease_renewal_number`, `build_sequence_watermark`, `is_fenced` and `is_retirement_verified`. A `Corrupt` slot whose
owner object does not decode shows its lease. An owner without a mount object has no row.

## States {#states}

| `state` | Meaning |
|---|---|
| `Live` | The lease is within its expiry plus half the lease time as clock margin. |
| `Expired` | The lease is past that. The holder may be dead, or may only be slow: this is clock arithmetic, not proof. |
| `Terminated` | The holder said farewell. |
| `Fenced` | The lease was durably revoked, by GC or by the holder itself. |
| `Retired` | A terminated or fenced slot whose member was removed from the pool by `SYSTEM CAS DROP POOL MEMBER`. |
| `Corrupt` | The mount body does not decode, or the owner object of a terminated or fenced slot does not. |

A server started under a `server_root_id` rejoins only from `Retired` with `is_retirement_verified = 1`. Rerun
`SYSTEM CAS DROP POOL MEMBER` only on `Retired` with `is_retirement_verified = 0`; see the
[rerun rule](/antalya/cas/operations/migration#rejoin-rerun-rule).

Enum values keep their numbers and only grow. A monitor must accept a label it does not know: during an upgrade,
servers of two versions answer.

## Where the other facts are {#other-tables}

| Fact | Table and column |
|---|---|
| Whether this server's disk serves requests, and why not | [`system.cas_disks`](/operations/system-tables/cas_disks): `state`, `state_detail` |
| Lease renewal in progress, attempts, last error | `system.cas_disks`: `is_lease_renewal_in_progress`, `lease_renewal_attempts`, `last_lease_renewal_error` |
| Namespaces stuck behind an uncertain write | `system.cas_disks`: `namespaces_wedged` |
| Whether this server leads GC, and when GC last succeeded | [`system.cas_gc`](/operations/system-tables/cas_gc): `is_leader`, `last_success_time` |
| Backlog of blobs waiting for deletion | [`system.cas_gc_log`](/operations/system-tables/cas_gc_log): `blobs_pending_delete` of the last committed `RoundFinish` row |

The operator questions and the monitoring recipe are on the
[monitoring page](/antalya/cas/operations/monitoring#operator-questions).

## Example {#example}

```sql
SELECT
    server_root_id,
    is_local,
    state,
    hostname,
    process_id,
    writer_epoch,
    lease_expiration_time
FROM system.cas_pool_members
WHERE disk_name = 'cas'
ORDER BY server_root_id;
```

## See Also {#see-also}

- [`system.cas_disks`](/operations/system-tables/cas_disks) — this server's state of each CAS disk.
- [`system.cas_gc`](/operations/system-tables/cas_gc) — what the garbage collector of each disk does now.
- [`system.cas_gc_log`](/operations/system-tables/cas_gc_log) — per-round GC event log.
- [`system.cas_log`](/operations/system-tables/cas_log) — per-decision event log for the CAS garbage collector and writer.
- [`SYSTEM CAS GC RUN`](/sql-reference/statements/system#system-cas-gc-run) — run one GC round synchronously.
- [`SYSTEM CAS DROP POOL MEMBER`](/sql-reference/statements/system#system-cas-drop-pool-member) — decommission a dead pool member's `server_root_id`.
