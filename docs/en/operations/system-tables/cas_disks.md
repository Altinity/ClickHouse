---
description: 'System table showing the local state of every content-addressed (CAS) disk of the server: lifecycle state, writer epoch and mount lease renewal.'
sidebar_label: 'cas_disks'
sidebar_position: 28
slug: /operations/system-tables/cas_disks
title: 'system.cas_disks'
doc_type: 'reference'
---

## Description {#description}

`system.cas_disks` shows what this server knows about each [CAS](/antalya/cas/how-it-works#glossary) disk. It has one row per CAS disk, in every state, including a disk that never started. A cache disk over a CAS disk has no row.

The table reads server memory only. It sends no request to the store, so it answers during a store outage. It can wait while a configuration reload creates a new disk.

In `system.disks` a CAS disk has no capacity: `free_space`, `total_space` and `unreserved_space` read `18446744073709551615` (the largest `UInt64`), which means "unknown". Do not alert on them. Use the [pool statistics](/antalya/cas/operations/monitoring#pool-statistics) and the size of the bucket.

Other tables:

- Pool members, including other servers: [`system.cas_pool_members`](/operations/system-tables/cas_pool_members).
- Garbage collection: [`system.cas_gc`](/operations/system-tables/cas_gc).

`NULL` means the value is not available for this row (unmeasured, unknown or not applicable). Zero counts and false flags are measured values.

## Columns {#columns}

| Column | Type | Meaning |
|---|---|---|
| `disk_name` | `LowCardinality(String)` | Name of the CAS disk. |
| `pool_id` | `String` | Identity of the pool the disk is mounted on. Empty before the first successful start. Kept after shutdown. |
| `server_root_id` | `LowCardinality(String)` | The server id of this server in the pool. |
| `state` | `Enum8` | Whether the disk serves requests, and if not, why. See [States](#states). |
| `state_detail` | `String` | Why the disk is not `Live`, and what clears it. Empty in `Live`, `Constructing` and `Shutdown`. |
| `non_live_start_time` | `Nullable(DateTime)` | When the current non-`Live` condition began. `NULL` while `Live`, with no pool mounted, and for `WritesPaused` caused by a lost mount fence. |
| `is_read_only` | `UInt8` | `1` if the disk was opened without a writable incarnation (the `readonly` setting). Such a disk can be `Live` and still refuse writes. |
| `writer_epoch` | `Nullable(UInt64)` | Writer epoch of this server's writable mount. `NULL` on a read-only disk and with no pool mounted. |
| `write_admission_remaining_milliseconds` | `Nullable(UInt64)` | How long this server still admits writes without a committed lease renewal. `0` once writes are paused. `NULL` on a read-only disk, with no pool mounted, and in `IdentityLost`, `PoolReplaced` and `PoolForgotten`. |
| `lease_renewal_state` | `LowCardinality(String)` | State of the mount lease renewal. See [Lease renewal states](#renewal-states). |
| `is_lease_renewal_in_progress` | `UInt8` | `1` while a lease renewal runs. |
| `lease_renewal_attempts` | `UInt64` | Conditional writes sent by the current renewal, or by the last one after it ended. `0` before the first renewal. |
| `last_lease_renewal_error` | `String` | The last failed request of that renewal: `<VERB> <key>: <refused|transport> <code> <message>`. Empty when none failed. The next renewal starts empty. The message holds the address of the failing request; the `endpoint` key of the disk in `storage_configuration` names the store. |
| `namespaces_wedged` | `UInt64` | Tables (namespaces) whose ref-log appends stop until an uncertain write resolves. Counted from the pool state, so a disk with GC disabled has it too. |

`state` and `lease_renewal_state` can get new values. A monitor must accept a value it does not know.

## States {#states}

| `state` | Meaning |
|---|---|
| `Live` | The disk serves requests. |
| `WritesPaused` | Writes fail with code 210 (`NETWORK_ERROR`). `state_detail` names one of three causes, listed below. |
| `IdentityLost` | The pool identity objects are absent, or another incarnation took this server's mount lease. Access fails. **Do not restart yet:** the server can come back with an empty disk. Read [identity errors](/antalya/cas/reference/errors#identity-and-members) first. A restart is refused while the owner is another server or the identity objects are gone over existing data. |
| `PoolReplaced` | The pool prefix now holds another pool. Access fails. |
| `PoolForgotten` | `SYSTEM CAS FORGET` disabled the disk on this server until a restart. Access fails. |
| `Constructing` | The disk never started, or its start failed. |
| `Shutdown` | The disk was started and is torn down. Not only at server shutdown. |

Causes of `WritesPaused`:

| Cause | Ends when |
|---|---|
| The mount lease has too little time left for a write. | A renewal restores it. |
| The mount lease was lost and the server remounts. | The remount succeeds. |
| The mount fence is lost while the pool is still published, as during a forget. | Not by a renewal. A forget ends in `PoolForgotten`. |

Reads that resolve table refs fail the same way, but only from about one attempt envelope plus `cas_lease_safety_margin_ms` before the lease ends (earlier for a read that retries), and after a loss. Some reads, such as `SELECT count()`, can still work.

## Lease renewal states {#renewal-states}

| `lease_renewal_state` | Meaning |
|---|---|
| `Dormant` | No renewal runs or is scheduled: before start, after stop, and on a read-only disk. |
| `StartupCall` | The renewal of the start-up claim. |
| `DirectCall` | A renewal called directly, not by the background worker. |
| `RemountCall` | The renewal that re-anchors the lease during a remount. |
| `WorkerIdle` | The background worker waits for its next renewal. |
| `WorkerCall` | The background worker renews now. Short on a healthy disk. If most samples show it and `lease_renewal_attempts` is above `1`, renewals are slow. |
| `ParkRequested` | A remount asked the worker to stop renewing. A renewal in flight finishes first. |
| `Parked` | Renewal is paused while a remount runs. |
| `Stopping` | The renewal and remount workers are being stopped. |

## Examples {#examples}

### Is the disk writable, and if not, why {#is-the-disk-writable}

```sql
SELECT disk_name, state, state_detail, is_read_only, namespaces_wedged,
    write_admission_remaining_milliseconds
FROM system.cas_disks
```

### Which disks are not live {#which-disks-are-not-live}

```sql
SELECT disk_name, state, state_detail, non_live_start_time,
    dateDiff('second', non_live_start_time, now()) AS seconds_not_live
FROM system.cas_disks
WHERE state != 'Live'
```

### Is a lease renewal stuck {#is-a-lease-renewal-stuck}

A renewal that stays in progress with a growing `lease_renewal_attempts` and a non-empty `last_lease_renewal_error` cannot reach the store. `write_admission_remaining_milliseconds` says how long writes are still admitted.

```sql
SELECT disk_name, lease_renewal_state, is_lease_renewal_in_progress,
    lease_renewal_attempts, last_lease_renewal_error,
    write_admission_remaining_milliseconds
FROM system.cas_disks
WHERE is_lease_renewal_in_progress
```

### Which tables have stopped ref appends {#which-tables-have-stopped-ref-appends}

`namespaces_wedged` counts them. A value above zero that does not fall back means a ref-log write stays uncertain. See [CAS commit errors](/antalya/cas/operations/troubleshooting#cas-commit-errors).

```sql
SELECT disk_name, namespaces_wedged FROM system.cas_disks WHERE namespaces_wedged > 0
```

All CAS pages: [overview](/antalya/cas).
