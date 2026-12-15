---
description: 'System table showing the local state of every content-addressed (CAS) disk of the server: lifecycle state, writer epoch and mount lease renewal.'
sidebar_label: 'cas_disks'
sidebar_position: 28
slug: /operations/system-tables/cas_disks
title: 'system.cas_disks'
doc_type: 'reference'
---

## Description {#description}

The `system.cas_disks` table has one row per content-addressed (CAS) disk of the server, in every state: never
mounted, failed to start, live, writes paused, identity lost, pool replaced, pool forgotten or shut down. A row is what this server
knows about the disk in memory. Reading the table sends no request to the store and does not wait for a request
that is running, so it answers during a store outage. It can wait while a configuration reload creates a new disk.
A cache disk over a CAS disk has no row of its own: its pool shows under the CAS disk's name.

In `system.disks` a CAS disk has no capacity of its own. `free_space`, `total_space` and `unreserved_space` read `18446744073709551615` (the largest `UInt64`), which means "unknown", not a size. Do not alert on free space of a CAS disk. Use the pool statistics in [monitoring](/antalya/cas/operations/monitoring#pool-statistics) and the bucket's own size.

The mount slots of the pool, including those of other servers, are in
[`system.cas_pool_members`](/operations/system-tables/cas_pool_members). What the garbage collector does is in
[`system.cas_gc`](/operations/system-tables/cas_gc).

Zero counts and false flags are valid measured values. NULL means no value is available for this row, including unmeasured, unknown, or inapplicable values. Non-nullable coordinates may use documented zero or empty sentinels. Partial-scan counts may be lower bounds.

## Columns {#columns}

- `disk_name` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — Content-addressed disk.
- `pool_id` ([String](/sql-reference/data-types/string)) — Identity of the pool the disk is mounted on. Empty before the first successful start. Kept after shutdown.
- `server_root_id` ([LowCardinality(String)](/sql-reference/data-types/lowcardinality)) — This server's root in the pool.
- `state` ([Enum8](/sql-reference/data-types/enum)) — Whether the disk serves requests, and if not, why. See [States](#states).
- `state_detail` ([String](/sql-reference/data-types/string)) — Why the disk is not `Live`, and what clears it. Empty when `state` is `Live`, `Constructing` or `Shutdown`.
- `non_live_start_time` ([Nullable(DateTime)](/sql-reference/data-types/nullable)) — When the current non-`Live` condition began. For `WritesPaused` because the lease has too little time left, when writes paused. `NULL` while `Live`, when no pool is mounted, and for `WritesPaused` because the mount fence is lost.
- `is_read_only` ([UInt8](/sql-reference/data-types/int-uint)) — `1` if the disk was opened without a writable incarnation (the `readonly` setting of the disk). Such a disk can be `Live` and still refuse writes.
- `writer_epoch` ([Nullable(UInt64)](/sql-reference/data-types/nullable)) — Writer epoch of this server's writable incarnation. `NULL` on a read-only disk and when no pool is mounted.
- `write_admission_remaining_milliseconds` ([Nullable(UInt64)](/sql-reference/data-types/nullable)) — How long this server still admits writes without a committed lease renewal. It counts down to the point where the lease has too little time left for one write and the safety margin, and reads `0` from then on. `NULL` on a read-only disk, when no pool is mounted, and in the terminal states `IdentityLost`, `PoolReplaced` and `PoolForgotten`.
- `lease_renewal_state` ([Enum8](/sql-reference/data-types/enum)) — State of the mount lease renewal driver. See [Lease renewal states](#renewal-states).
- `is_lease_renewal_in_progress` ([UInt8](/sql-reference/data-types/int-uint)) — `1` while a lease renewal runs.
- `lease_renewal_attempts` ([UInt64](/sql-reference/data-types/int-uint)) — Conditional writes sent by the current renewal, or by the last one once it ended. `0` before the first renewal.
- `last_lease_renewal_error` ([String](/sql-reference/data-types/string)) — The last failed request of that renewal: `<VERB> <key>: <refused|transport> <code> <message>`. Empty when none failed. The next renewal starts with it empty. The address of the failing request is in the message. The endpoint itself is the `<endpoint>` key of the disk in the `storage_configuration` the server loaded.
- `namespaces_wedged` ([UInt64](/sql-reference/data-types/int-uint)) — Namespaces whose ref appends are stopped until an uncertain write resolves. Counted from the pool's own state, so a disk with GC disabled has it too.

## States {#states}

| `state` | Meaning |
|---|---|
| `Live` | The disk serves requests. |
| `WritesPaused` | One of three causes, named in `state_detail`. The remaining mount lease is too short for a write: writes resume when a renewal restores it. Or the mount lease was lost and the server is remounting: writes resume when the remount succeeds. Or the mount fence is lost while the pool is still published, as during a forget: writes are refused. Writes fail with code 210 (`NETWORK_ERROR`). Reads that resolve table refs fail the same way, but only from about one attempt envelope plus `cas_lease_safety_margin_ms` before the lease ends (earlier for a read that is retrying) and after a loss. Some reads, such as `SELECT count()`, can still work. |
| `IdentityLost` | The pool's identity objects are absent, or another incarnation took this server's slot. Access fails. Run `SYSTEM CAS FORGET` or restart the server; a restart is refused while the owner is another server's or the sentinels are gone over existing data. |
| `PoolReplaced` | The pool's data root was replaced by another pool. Access fails. |
| `PoolForgotten` | The disk was decommissioned with `SYSTEM CAS FORGET`. Access fails. |
| `Constructing` | The disk never started successfully, also after a failed start. |
| `Shutdown` | The disk was started and is torn down now, not only at server shutdown. |

## Lease renewal states {#renewal-states}

| `lease_renewal_state` | Meaning |
|---|---|
| `Dormant` | No renewal runs and none is scheduled: before the start, after the stop, and on a read-only disk. |
| `StartupCall` | The renewal of the start-up claim. |
| `DirectCall` | A renewal called directly, not by the background worker. |
| `RemountCall` | The renewal that re-anchors the lease during a remount. |
| `WorkerIdle` | The background worker waits for its next renewal. |
| `WorkerCall` | The background worker renews now. |
| `ParkRequested` | A remount asked the worker to stop renewing. A renewal in flight finishes first. |
| `Parked` | Renewal is paused while a remount runs. |
| `Stopping` | The renewal and remount workers are being stopped. |

## Compatibility {#compatibility}

`lease_renewal_state` values keep their numbers and only grow. A monitor must accept a `state` or
`lease_renewal_state` value it does not know: during an upgrade, servers of two versions answer.

## Examples {#examples}

### Is the disk writable, and if not, why {#is-the-disk-writable}

```sql
SELECT
    disk_name,
    state,
    state_detail,
    is_read_only,
    namespaces_wedged,
    write_admission_remaining_milliseconds
FROM system.cas_disks
```

### Is a lease renewal stuck {#is-a-lease-renewal-stuck}

A renewal that stays in progress with a growing `lease_renewal_attempts` and a non-empty `last_lease_renewal_error` cannot
reach the store. `write_admission_remaining_milliseconds` says how long writes are still admitted.

```sql
SELECT
    disk_name,
    lease_renewal_state,
    is_lease_renewal_in_progress,
    lease_renewal_attempts,
    last_lease_renewal_error,
    write_admission_remaining_milliseconds
FROM system.cas_disks
WHERE is_lease_renewal_in_progress
```
