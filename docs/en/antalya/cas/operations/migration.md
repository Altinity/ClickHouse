---
description: 'Adding a content-addressed disk to an existing deployment, moving a partition onto it with ALTER TABLE MOVE PARTITION, rolling back, and decommissioning a pool member.'
sidebar_label: 'Migration'
sidebar_position: 2
slug: /antalya/cas/operations/migration
title: 'CAS Operations — Migration'
doc_type: 'guide'
---

# Operations — migration {#migration}

This page walks through moving `MergeTree` data onto a content-addressed (`CAS`) disk from an
existing disk, and the reverse. `metadata_type = cas` is opt-in per disk (see the
[overview](/antalya/cas)), so this is an additive change to a running deployment: the existing
disk and its data are untouched until a partition is moved: by `MOVE PARTITION`, by a move TTL, or
by the free-space rule below.

## Add a CAS disk alongside an existing one {#add-disk}

A storage policy can carry both an ordinary disk and a `CAS` disk as separate volumes. `ALTER TABLE
... MOVE PARTITION ... TO DISK` then moves data between them without an `INSERT`/`DROP` cycle. As on
the [configuration](/antalya/cas/configuration#disk-config) page, the recommended shape layers a
`type=cache` disk over the `CAS` disk, and the policy's volume references the **cached** disk name.
`http_keep_alive_timeout` and `http_keep_alive_max_requests` are set here for the reason explained
under [recommended keep-alive settings](/antalya/cas/configuration#recommended-keep-alive-settings):

```xml
<clickhouse>
    <storage_configuration>
        <disks>
            <local_disk>
                <type>local</type>
                <path>/var/lib/clickhouse/local_disk/</path>
            </local_disk>
            <cas>
                <type>object_storage</type>
                <object_storage_type>s3</object_storage_type>
                <metadata_type>cas</metadata_type>
                <cas_server_root_id>{replica}</cas_server_root_id>
                <endpoint>https://bucket.s3.amazonaws.com/cas/</endpoint>
                <access_key_id>...</access_key_id>
                <secret_access_key>...</secret_access_key>
                <http_keep_alive_timeout>30</http_keep_alive_timeout>
                <http_keep_alive_max_requests>10000</http_keep_alive_max_requests>
            </cas>
            <cas_cache>
                <type>cache</type>
                <disk>cas</disk>
                <path>/var/lib/clickhouse/cas_cache/</path>
                <max_size>10Gi</max_size>
            </cas_cache>
        </disks>
        <policies>
            <tiered>
                <volumes>
                    <hot>
                        <disk>local_disk</disk>
                    </hot>
                    <cas_volume>
                        <disk>cas_cache</disk>
                    </cas_volume>
                </volumes>
                <move_factor>0</move_factor>
            </tiered>
        </policies>
    </storage_configuration>
</clickhouse>
```

A policy with more than one volume defaults to `move_factor` 0.1: when the free space of a disk in a
non-last volume falls below 10 %, `MergeTree` moves parts to the next volume in the background. The
example sets `<move_factor>0</move_factor>` to keep the trial under your control. Check the table's
move TTLs before you widen its policy.

See [configuration](/antalya/cas/configuration) for the full disk-level settings surface and
[bucket requirements](/antalya/cas/bucket-requirements) for what the target bucket needs to
support. A table does not need to be created for the first time on `CAS` to use it — an existing
table just needs its storage policy widened to include a volume backed by a `CAS` disk, which is a
metadata-only change (`ALTER TABLE ... MODIFY SETTING storage_policy = ...`, subject to the usual
constraint that the new policy must still contain every volume and disk of the old one — a storage
policy can only grow, never lose a disk it once had).

## Move a partition onto CAS {#move-partition}

`ALTER TABLE ... MOVE PARTITION ... TO DISK` moves every part of one partition to the named disk in
place — the ordinary `MergeTree` partition-move mechanism, unchanged by `CAS`:

```sql
CREATE TABLE events (event_date Date, event_id UInt64, payload String)
ENGINE = MergeTree ORDER BY event_id PARTITION BY event_date
SETTINGS storage_policy = 'tiered';

INSERT INTO events VALUES ('2026-08-04', 1, 'hello'), ('2026-08-04', 2, 'world');

SELECT name, partition, disk_name FROM system.parts WHERE database = currentDatabase() AND table = 'events' AND active;
```

```text
Row 1:
──────
name:      20260804_1_1_0
partition: 2026-08-04
disk_name: local_disk
```

The partition starts on `local_disk`, the first volume in the policy. Moving it onto `CAS` uploads
each part's files as content-addressed blobs, writes a part manifest, and publishes a ref — the same
write path an `INSERT` directly onto `CAS` takes (see
[what just happened](/antalya/cas/quick-start#what-happened) in the quick start). `TO DISK` names the
disk actually listed in the policy's volume — with a cache layered in front, that is the **cache**
disk's name (`cas_cache`). The raw `CAS` disk's name (`cas`) resolves to the same cache disk:

```sql
ALTER TABLE events MOVE PARTITION '2026-08-04' TO DISK 'cas_cache';

SELECT name, partition, disk_name FROM system.parts WHERE database = currentDatabase() AND table = 'events' AND active;
```

```text
Row 1:
──────
name:      20260804_1_1_0
partition: 2026-08-04
disk_name: cas_cache
```

```sql
SELECT * FROM events ORDER BY event_id;
```

```text
2026-08-04	1	hello
2026-08-04	2	world
```

`system.parts.disk_name` reports the cache disk's name, not the underlying `CAS` disk's — this is
the ordinary `type=cache` disk behavior (the same happens layering a cache over any other disk type)
and is not `CAS`-specific. `system.filesystem_cache` shows the part's files populated into the
`cas_cache` cache on this read-through.

## Roll back {#rollback}

The move is symmetric: `MOVE PARTITION ... TO DISK` back onto the original disk name returns the
partition to its previous location, with the data intact throughout:

```sql
ALTER TABLE events MOVE PARTITION '2026-08-04' TO DISK 'local_disk';

SELECT name, partition, disk_name FROM system.parts WHERE database = currentDatabase() AND table = 'events' AND active;
```

```text
Row 1:
──────
name:      20260804_1_1_0
partition: 2026-08-04
disk_name: local_disk
```

Moving a partition off `CAS` does not itself delete the blobs it stops referencing — dropping the
old ref makes them eligible for reclamation by the next
[GC round](/antalya/cas/architecture/garbage-collection), the same as dropping a part.

`UNKNOWN_DISK` with `All parts of partition '<id>' are already on disk '<disk>'` means no part of the
partition is left to move to that disk. Check `disk_name` in `system.parts`. `TO DISK 'cas'` gives
the same message once the partition is on `cas_cache`.

## Upgrading a pool to the 40 s lease default {#upgrade-lease-default}

The new default lease is 40 s. A server built before the declared-lease rule (before
`v26.6.8.20003`; in the 26.8 line, before the merge of
https://github.com/Altinity/ClickHouse/pull/2805) waits only its own lease, so it can fence or reclaim
a 40 s holder while it can still write. A pool that still has such a server must be upgraded in these
steps:

1. Set `cas_mount_lease_ttl_ms` to `30000` in the disk block of every server you are about to upgrade.
   This pin is required, not optional.
2. Upgrade the servers one at a time.
3. After every server of the pool runs a build with the rule, remove the pin and restart each server.
4. Set `cas_request_window_ms`, if you need it, only now: older builds refuse the key.

What happens without the pin, and the other upgrade notes, are in
[upgrading to the 40 s lease](/antalya/cas/configuration#upgrading-lease-defaults).

## Reader generation 3 {#upgrade-generation-3}

A pool at reader generation 3 or higher uses the one-request ref append. A mount never raises a pool's
`min_reader_generation`. `cas-migrate-pool` raises a pool below 3 to 3 at step M6, and every pool to 4 at step M8
(see [Migrating a pool to generation 4](#migrate-generation-4)). The raises are one-way, and a pool at 3 or higher
cannot be downgraded. Stop every server of the pool that runs an older build before you run the tool.

| Step | What happens |
|---|---|
| Floor raise | At M6 on a pool below 3, the tool logs a WARNING: `min_reader_generation raised 1 -> 3; readers below generation 3 can no longer mount this pool` (`2 -> 3` on a pool at 2) |
| Namespace stamp | The first write into a namespace replaces its `_ckpt` with the generation 3 body, once, before the namespace's first tombstone or append. A namespace nothing writes to stays unstamped. A namespace created by this build is stamped at creation |
| First append of an epoch | One extra `PUT`: the tombstone that links the previous epoch's chain to this one |
| Steady state | A positive append costs 1 request instead of 4, and a ref removal 1 instead of 3 |
| Recovery of a quiet namespace | 6 requests after admission; 7 when the snapshot base carries a backlink to a predecessor's tombstone, which recovery reads too. After an unclean predecessor, recovery also writes one tombstone and, on a namespace not yet stamped, the `_ckpt` stamp before it |

### Counters and tools after the upgrade {#upgrade-generation-3-observability}

Dashboards and scripts that read these names need a look:

| Name | Change |
|---|---|
| `CASRefRecoveryEpochSealed` | Counts tombstones written by recovery, which happens only after an unclean predecessor. Earlier builds counted one seal per closed epoch, unwritten epochs included |
| `CASRefCheckpointFrontierRefused` | Removed |
| `CASRefAppendTombstoneWritten` | New: tombstones written by an append lane before the first record of its epoch |
| `cas-inspect` output | A `_ckpt` body prints `committed_through` and `last_epoch_seal` under `old_format`; both are `null` for a generation 3 body. A ref log prints `next_epoch` |

### What an older build sees {#upgrade-generation-3-older-builds}

Generation 4 is the read ceiling of this build. 26.6.x builds have ceiling 1, and 26.8 builds without deletion
intents have ceiling 2 or 3. The behavior of those builds below follows from their format gates.

- **A server that mounts after step M8** fails to start the disk with `UNKNOWN_FORMAT_VERSION`:
  `CAS pool meta: pool requires reader generation 4 but this build supports at most 1` (`at most 3` or `2` on a 26.8
  build without deletion intents). A 26.6.x server is refused the same way from step M6 on, even if a later step fails. Between M6 and M8 the
  message names reader generation 3; after M8 it names 4.
- **A server that stays up** cannot remount after a lost mount lease or a fence, and stays unmounted until it is
  upgraded.
- **An older GC leader that stays up** holds every stamped namespace and suppresses destructive GC steps; see
  [Upgrading a pool with GC enabled](/antalya/cas/operations/debugging#upgrade-gc). Stop older servers before converting.
- **An older read-only view** keeps serving the table it already recovered.

Mixed versions on one pool are not supported. Fetch-by-relink stays off between versions, as in
[Upgrading a pool from 26.6.x](/antalya/cas/configuration#upgrading-from-26-6).

## Migrating a pool to generation 4 {#migrate-generation-4}

A pool moves to blob deletion intents, generation 4, once, with `clickhouse-disks --query 'cas-migrate-pool'`. Bodies stay
where they are; nothing is copied. Only the conversion is offline; removing the legacy markers is not.

1. Check the pool with the older build, before you stop its servers. Run its `cas-fsck` (`SYSTEM CAS FSCK '<disk>'`
   on a running server, or `clickhouse-disks --query 'cas-fsck'`) and resolve every hard finding first, missing blobs and manifests above all.
   The tool reads no references, and `cas-fsck` of this build refuses a pool below generation 4, so this is the
   last check before the conversion.
2. Grant the rights the servers of this build need under `<pool>/blob-intents/` (see
   [Rights on `blob-intents/`](#migrate-generation-4-rights)). The tool checks them before its first write that
   cannot be undone.
3. Stop every server and every tool of the pool. Stopped means the process ended, not paused.
4. Run the tool with the servers' own configuration. It does not mount the pool, start GC or claim a mount slot,
   whether the disk is writable or read-only. A read-only disk works only where the store does not enforce it (S3);
   a read-only local object storage refuses the tool's writes.

   ```bash
   clickhouse-disks --config-file config.xml --disk cas --query 'cas-migrate-pool'
   ```

5. Start the servers on this build once the tool prints
   `M8: the pool is migrated: servers of this build may start now`. The tool goes on to remove the legacy markers;
   no server of generation 4 reads a marker, so servers may run meanwhile.
6. A server that takes over an old server's data directory on new hardware or in a new container must carry the old
   server's uuid file, `/var/lib/clickhouse/uuid`, and keep the old `cas_server_root_id`. A server root is owned by
   a server uuid, and a different uuid is refused with `owned by a different server`.

The command must run through `--query`, alone: every content-addressed disk of the process then skips its own pool
open, which would refuse the pool, so no other command can run in the same query. It prints one line per step,
progress lines with an estimate of the time left during the long steps, a summary line of counts
(`status=... reason_code=... min_reader_generation=... is_completed=...`; the keys are in [command output](/antalya/cas/operations/debugging#output-migrate-pool)), and `migration complete` at the end. It exits with `0` after
`migration complete`, also when it printed the notice of [a member seen after the floor](#migrate-generation-4-late-member);
every refusal exits non-zero.

| Option | Effect |
|---|---|
| `--grace-seconds N` | How long no mount slot and no GC lease may move before the tool converts anything. Default 120, or the disk's `cas_request_window_ms` in the tool's configuration when that is longer; at most 604800. Set it to at least twice the `gc/hb` cadence of the older servers, `gc_interval_sec / 4`, and to at least their `cas_request_window_ms` |
| `--trust-clean-markers` | An intent only for a body a marker or a GC row condemns, not for every body. By default every body gets an intent, so the first reuse of each old body after the migration publishes it once more. With the option, a body with a `Clean` marker gets no intent, and a writer of this build reuses it without an upload: a delete of that body that an older build sent and the store applies later leaves a committed ref with no body. Pass the option only for a pool known never to have run a 26.6.x GC and never to have had `gc/state` rebuilt: a `Clean` marker on another pool proves nothing. After a `cas-gc-rebuild`, run the tool without it. Ignored on a pool below generation 3 |
| `--keep-markers` | Stop once the pool is migrated (after M8) and leave the legacy markers. A rerun, or `cas-fsck --fix legacy-markers`, removes them later |
| `--concurrency N` | Requests in flight while markers are read (M4), intents are created (M4, M5) and markers are removed (M9). Default: the disk's `cas_gc_io_concurrency` (48 unless configured); `--concurrency` overrides it |
| `--dry-run` | Writes and deletes nothing, on a pool at any generation. On a pool already at generation 4 it reads `_pool_meta` and lists the markers. Below generation 4 it also checks the store's token form and that `GET` and `LIST` are allowed under `blob-intents/`, also with `skip_access_check`, and reads the mount slots, the reference catalog, `gc/state` with the runs of its fold seal, and the markers. It does not check the rights to create and delete, which need a write: the run checks those at M1, before it writes anything |

Every step can be repeated: after a failure or a crash, run the tool again with the same options. A rerun on a pool
that is already migrated runs M9 only.

### Rights on `blob-intents/` {#migrate-generation-4-rights}

Writers read and `GC` writes under `<pool>/blob-intents/`. The credential of every server of the pool needs the
rights listed under [deletion intents](/antalya/cas/bucket-requirements#deletion-intents).

A writable mount and pool creation (unless the disk sets `skip_access_check`) and the tool (at M1) prove these rights before they write anything, with one object
under `<pool>/blob-intents/_probe/<128-bit hex>/intent`: an exact `GET` of the absent key, a `LIST` of one key of
`blob-intents/` itself (the request `GC`'s sweep sends; a store may grant `LIST` by the exact prefix; not sent on local
object storage, which has no such grants), a conditional
`PUT`, a `LIST` of `_probe/`, a `DELETE` with no precondition (as `GC` deletes intents), and a second exact `GET`. Each missing right stops the run with a message that
names the right, and the probe object is removed again. Every reader skips the `_probe/` prefix, so debris from a
stopped probe does no harm. A `--dry-run` sends only the first `GET` and the `LIST`s. A read-only open runs no
probe. The tool runs this probe, and checks the token form with a `HEAD` of `_pool_meta`, also when the disk sets
`skip_access_check`: the servers need both once the pool is at generation 4.

| Message | Missing right |
|---|---|
| `CasProbe: an exact GET of the absent key '<key>' before the create failed (<error>): the credential cannot tell an absent intent from a denied one: grant GET and LIST on '<pool>/blob-intents/'` | `GET` of an absent key, which on S3 needs the list right |
| `CasProbe: the store refused the conditional create of '<key>' (<error>): grant PUT with If-None-Match on '<pool>/blob-intents/'` | Conditional `PUT` |
| `CasProbe: a LIST of '<prefix>' failed (<error>): grant LIST on '<pool>/blob-intents/'` | `LIST` |
| `CasProbe: the delete of '<key>' failed (<error>): grant DELETE on '<pool>/blob-intents/'` | `DELETE` with no precondition |

### What the tool does {#migrate-generation-4-steps}

| Step | What happens |
|---|---|
| M1 | Reads `_pool_meta`, runs the capability probe (not with `skip_access_check`), checks the token form, and proves the rights under `blob-intents/`. A pool already at generation 4 goes to M9 |
| M2 | Reads every mount slot and both GC leases. A slot that is not terminal is watched for the longer of its declared lease and the disk's `cas_mount_lease_ttl_ms`, plus 5 %, plus one poll step of 1 s, then fenced as GC fences a dead mount. Then the grace interval, then everything is read again |
| M3, M4 | Reads the condemned rows of `gc/state` and every `.meta` marker. Without `gc/state`, M3 first lists one key of `gc/gen/` and sends a `HEAD` for `gc/hb` and `gc/maintenance_state`: any of them means GC ran and the state was lost, and the run stops. A `gc/state` at generation 0 names no fold seal: then M3 lists one key of `gc/gen/`, and any key stops the run. M3 also stops on a `gc/state` whose `gc_shards` differs from `_pool_meta`, and on a fold seal or a source-edge run that GC of this build refuses. M4 lists `blobs/` a page at a time and reads the markers of a page concurrently. Without `--trust-clean-markers` it then creates the intent of each body that the page lists or a marker of the page names, unless a marker or row condemns it. A body that no listing returns and no marker or row names cannot be found |
| M5 | Creates an intent for the current token of every body a marker or a row condemns, and for the own token of every pending row. The creates run concurrently, in M4 as in M5. Each create must be confirmed; the first that is not stops the run before M6 |
| M6 | Raises a pool below generation 3 to 3, then rewrites `gc/state` at generation 4 |
| M7 | Reads every mount slot, both GC leases and `gc/state` again |
| M8 | Raises `_pool_meta` to generation 4 and records the token dialect, then reads every slot and both GC leases once more. A member that moved is an error |
| M9 | Deletes every legacy marker, each after a `HEAD` and only at the token that `HEAD` saw, concurrently. The progress line counts markers processed; the final line also counts markers already gone. In the run that raised the floor it then reads every mount slot, `gc/state` and `gc/hb` once more; a run that starts at generation 4 ends after the removal. A member that moved is listed, not an error |

A marker that changed between its `HEAD` and its delete stays; a rerun or `cas-fsck --fix legacy-markers` removes it.

### Points of no return {#migrate-generation-4-no-return}

Up to and including M5 an older build can open and use the pool as before: the tool has added only intents, which
an older build ignores, and fences, which an older GC writes itself for a dead mount. The tool prints a line before
each of the writes below.

| Write | From then on |
|---|---|
| M6, the raise to generation 3, on a pool below 3 | A 26.6.x build is refused at every open |
| M6, `gc/state` at generation 4 | A GC of an older build is refused: an older server still mounts and writes, and nothing is reclaimed |
| M8, `_pool_meta` at generation 4 | An older build is refused at every open |

None of these can be undone. A server whose slot or GC lease moves between M6 and the recheck at M7 stops the run:
stop it and run the tool again. A move between M7 and the recheck after M8 is named with the words
`the pool is already migrated and the tool cannot undo it`: stop that server at once if it runs an older build.

### A member seen after the floor {#migrate-generation-4-late-member}

After M8 an older build cannot open the pool, so a server that starts after the `servers of this build may start now`
line runs this build and is expected. The check after M9 lists what it saw and does not fail the run:

```text
M9: seen since the pool was migrated: server root 'srv-new'; a server of this build may start after the M8 line, so this is expected; if one of them runs an older build, stop it now
```

It lists a mount slot that appeared, changed or vanished, and a GC lease or `gc/state` that moved. Nothing needs to
be done unless a listed server runs an older build.

### Downtime {#migrate-generation-4-downtime}

The pool is down from the stop of the last server to the `servers of this build may start now` line. Before it, the
tool takes the grace interval, plus one mount lease for a slot that did not say farewell, plus its requests:

| Step | Requests |
|---|---|
| M4 | one `GET` per marker, and one `LIST` per 999 keys under `blobs/`; without `--trust-clean-markers` also one `HEAD` per body no marker or row condemns, plus one `PUT` when that `HEAD` returns a token the tool can name, and one `HEAD` per marker whose body is absent |
| M5 | one `HEAD` per condemned body and one `PUT` when it returns a token the tool can name, plus one `PUT` per pending row whose own token differs from the body's current token |
| M9, after the line | one `HEAD` and one `DELETE` per marker |

M5 prints its own estimate from the rate M4 measured, and every long step prints its progress.

### Counters, columns and phases after the migration {#migrate-generation-4-observability}

Dashboards and scripts that read these names need a look.

| Name | Change |
|---|---|
| `system.cas_gc_log` `entries_graduated`, `entries_redeleted`, `entries_redelete_failed` | Now `blobs_scheduled_for_deletion`, `blob_deletes_answered`, `blob_delete_failures`; see [the `system.cas_gc_log` columns](#cas-gc-log-columns) |
| `pending_deletes` phase metrics `jobs_scheduled`, `jobs_failed` | Now `blob_delete_jobs_scheduled` and `blob_delete_errors` on `DeleteScheduledBlobs`. `blob_delete_jobs_scheduled` counts body-delete workers enqueued on the I/O pool; one more worker runs on the round thread, so a shard that needs one worker enqueues none. `blob_delete_errors` counts the rows left unanswered by body-delete requests that failed for good and the rows not sent after a failure or a refused enqueue |
| `DeleteScheduledBlobs` phase metrics `delete_blob_attempts_no_response`, `delete_blob_keys_resent`, `delete_blob_keys_per_chunk`, `delete_blob_keys_ceiling`, `delete_blob_throttle_answers`, `delete_blob_wave_microseconds` | New: see [per-phase rows](/operations/system-tables/cas_gc_log#phase-metrics). Conditional batch blob deletes write nothing new to the store, so servers with and without them can share a pool and upgrade in any order |
| `SYSTEM CAS GC RUN` output, the same three columns | Renamed as above. The old names are gone: no compatibility columns |
| `SYSTEM CAS GC RUN` output, the other columns | Named as in `system.cas_gc_log`: `disk` is `disk_name`, `round` is `gc_round_number`, `acquired_lease` and `deferred` are `status`, `candidates_marked` is `blobs_newly_condemned`, `objects_*` are `blobs_*`, `fence_outs` is `mounts_fenced`. `pending_retired` is `blobs_pending_delete`, `NULL` on a round that did not fold. `pending_candidates` and `pending_condemned` are gone: `blobs_condemned` of `system.cas_gc` after an `Ok` round is the old `pending_condemned`. `gc_round_attempt_id` and `duration_microseconds` are new |
| `SYSTEM CAS GC REBUILD` output | The command queues the rebuild and returns one row: `disk_name`, `gc_id`, `status` (`Queued`), `is_forced`; see [command output](/antalya/cas/operations/debugging#output-gc-rebuild). The counts of the rebuilt baseline are `phase_metrics` of the round's `ReplayOwners` row in `system.cas_gc_log`; see [phase metrics](/operations/system-tables/cas_gc_log#phase-metrics). The rebuild writes no `system.cas_log` row. `clickhouse-disks cas-gc-rebuild` is gone: see [`SYSTEM CAS GC REBUILD`](/antalya/cas/operations/debugging#sql-gc-rebuild) |
| `SYSTEM CAS DROP POOL MEMBER` output | `committed_refs_removed` is `refs_removed`, `manifest_debris_removed` is `manifests_deleted`, `staging_objects_removed` is `staging_objects_deleted`, `mountpoint_objects_removed` is `mount_objects_deleted`. `member_retired` is `status`: `Ok` or `RetirementUnverified`. `warnings` is an `Array(String)` and follows `status`. `cas-drop-member` prints the same names in the same order, one `name=value` line each and one `warnings=` line per warning |
| `SYSTEM CAS FSCK` output and `cas-fsck` summary line, verdict | `disk` is `disk_name`. `status`, `first_failure_reason` and `is_partial` are new and lead the row and the line; `partial=1 reason='<text>'` on the line is `is_partial=1`, and the text stays in the exception of a partial scan. `dedup_ratio` is gone from the line |
| `SYSTEM CAS FSCK` output and `cas-fsck` summary line, blobs | `reachable` is `blobs_reachable`. `unreachable` is `blobs_unreferenced` and `manifests_unreferenced`: their sum is the old value, `pending_gc` is `blobs_unreferenced_scheduled_for_deletion`, `awaiting_gc` is `blobs_awaiting_fold`, `unaccounted` is `blobs_unaccounted`, `stale_edge` is `blobs_with_stale_references`, `stale_edge_superseded` is `blobs_with_stale_references_superseded`, `distinct_blobs` is `blobs_referenced`, `total_blob_refs` is `blob_references`. `dangling` is `blobs_missing` and `manifests_missing_or_mismatched`: their sum is the old value. A count the scan did not measure is `NULL` in SQL and absent from the line, not `0` |
| `SYSTEM CAS FSCK` output and `cas-fsck` summary line, bytes | `physical_bytes` is `blobs_listed_stored_bytes` and `intents_stored_bytes`: their sum is the old value. `referenced_logical_bytes` is `blob_references_payload_bytes`. `blobs_reachable_stored_bytes` is new |
| `SYSTEM CAS FSCK` output and `cas-fsck` summary line, intents | `intent_current`, `intent_replaced`, `intent_body_gone`, `intent_malformed`, `intent_unread` are `intents_current`, `intents_replaced`, `intents_body_gone`, `intents_malformed`, `checks_failed`. `pending_without_intent`, `pending_intent_absent`, `pending_token_rejected`, `standing_present` are `blobs_pending_without_intent`, `blobs_pending_intent_absent`, `blobs_pending_token_rejected`, `blobs_standing_present`; the last three are on the line only. `intents_verified` is `is_intents_verified`, `legacy_marker` is `legacy_markers` |
| `SYSTEM CAS FSCK` output and `cas-fsck` summary line, findings and namespaces | `corrupted_runs` is `gc_runs_corrupted`, `chain_broken` is `namespaces_chain_broken`, `lifeless_keys` is `keys_unparsable`, `unchecked` is `namespaces_unchecked` and now fails the scan as partial, `stalled_creating` is `namespaces_creating_stalled`, `creating_unproven` is `namespaces_creating_unproven`. `janitor_pending` is `namespace_objects_pending_cleanup`, `janitor_pending_bytes` is `namespace_objects_pending_cleanup_stored_bytes`, `janitor_pending_lives` is `namespace_lives_pending_cleanup`. `ref_records_walked` is unchanged |
| `cas-gc-dryrun` output | `preview_deletes` is `blobs_previewed`; `snapshot=none` and `snapshot=adopted` are `is_snapshot_adopted=0` and `is_snapshot_adopted=1`. `gc_shard_deletes=<shard>:<count>` is `gc_shard=<shard> blobs_previewed=<count> status=Ok reason_code=None`; `refused` in place of the count is `status=Failed reason_code=GCRunCorrupted` with no `blobs_previewed`, with the refusal text as `detail`. The trailing `refused_shards=N` line and the `refused` text lines are gone. The row columns `reason`, `key` and `size` are `blob_state`, `object_key` and `stored_bytes`, and the `blob_state` values are `Unreachable`, `Standing`, `Pending` and `Candidate` (were lowercase) |
| `cas-migrate-pool` summary line | `floor_read` is `min_reader_generation`, `floor_raised` is `is_min_reader_generation_raised`, `condemned_rows` is `blobs_condemned_read`, `markers_read` is `legacy_markers_read`, `bodies_listed` is `blobs_listed`. `intents_confirmed` is unchanged. `status` and `reason_code` are new and come first. `is_migrated` and `is_completed` are new on the line; they were only in the closing sentences |
| `phase_metrics` keys `graduated`, `redeleted`, `redelete_pending`, `graduation_due` | `redelete_pending` is now `blob_deletes_decided` on `ReduceBlobReferences`, and `graduation_due` is gone. The other two are the `blobs_scheduled_for_deletion` and `blob_deletes_answered` columns |
| `CASGCCondemnMarkerUnconfirmedCarry`, `CASGCMetaWriteAnomaly`, `CASGCMetaOps`, `CASMetaPut`, `CASMetaCompareSwap`, `CASMetaDelete`, `CASMetaCreateClean`, `CASMetaAbsentRepublish`, `CASMetaResurrectClean` | Removed: nothing writes or reads a marker |
| `meta_pool_wait` phase of `system.cas_gc_log` | Removed |
| `CASGCPendingReclaim_<disk>` asynchronous metric | Removed. It was condemned minus deleted blobs of this process since it started, so it reset at a restart and was wrong after a change of leader. Read `CASPoolBlobsCondemned_<disk>` and `CASPoolBlobsCondemnedStoredBytes_<disk>`: the deletion pipeline of the pool, equal on every server. See [pool statistics](/antalya/cas/operations/monitoring#pool-statistics) |
| `ListDeletionIntents` phase | New: one `LIST` page of `blob-intents/` per round whose destruction is not suppressed |
| `CASGCIntentCreatesUnconfirmed`, `CASGCIntentTokenRejected`, `CASBlobReuseTokenRejected`, `CASBlobPublishDigestMismatch` | New: see [Antalya profile events](/antalya/metrics-and-events#cas-deletion-intents) |
| `CASGCIntentStandingAnomaly`, `CASGCUndecodableBlobBody` | New: a `standing` row whose body is back under its own token, and a body shorter than the blob envelope. Both are logged with the blob's key; see [a body `GC` cannot decode](/antalya/cas/architecture/garbage-collection#undecodable-body) |
| `system.cas_log` event types `BlobIntentAdopt`, `BlobIntentDelete`, `BlobHeaderValidate`, and `BlobDelete` with `status` `Skipped` | New: see [GC decisions on deletion intents](/operations/system-tables/cas_log#gc-intent-events) |

To detect failed body-delete requests, use `phase_metrics['delete_chunk_jobs_failed'] > 0` on
`DeleteScheduledBlobs` `PhaseFinish` rows. Enqueue refusals appear in
`phase_metrics['delete_chunk_job_schedule_failures']`.
For a round-level alert covering failed blob `HEAD` requests, failed delete requests and enqueue refusals,
use `blob_delete_failures > 0` on `RoundFinish` rows.

A server logs a warning at start when `cas_gc_meta_pool_size` or `cas_gc_round_graduation_budget` is set, whatever
the value. The value of `cas_gc_round_graduation_budget` applies to `cas_gc_round_intent_create_budget`
when that is not set. The server also logs one line with the pool's reader generation and token dialect at every open
of a pool (see [protocol version and retired settings](/antalya/cas/configuration#protocol-version)).

### Refusals {#migrate-generation-4-refusals}

| Message | Cause | Action |
|---|---|---|
| `mount slot of server root '<id>' changed during the migration; stop that server and run the tool again` | A server renewed or claimed its slot while the tool ran, or a slot appeared | Stop that server, run the tool again |
| `GC lease of owner <id> moved during the migration; stop that server and run the tool again` | A GC leader renewed its lease or heartbeat, or wrote `gc/state` after M6 | Stop that server, run the tool again |
| `... changed during the migration; the pool is already migrated and the tool cannot undo it ...` | A slot or a GC lease moved between M8 and the recheck right after it | Stop that server if it runs an older build. Nothing else is needed |
| `mount slot of server root '<id>' cannot be decoded` | The slot holds bytes this build cannot read | Stop the server that owns it, run the tool again |
| `CAS pool records token dialect '<a>', this disk uses '<b>': identities are not comparable` | The pool was migrated through a disk whose store client uses another token dialect | Use a disk configured like the one the migration used |
| `pool prefix of <n> bytes leaves no room for blob intent keys; the limit is <m>` | The pool prefix is too long for intent keys | The pool cannot be migrated in place |
| `cas-migrate-pool must be the only command of --query` | The query has another command beside the tool | Run the tool in a query of its own |
| `CasProbe: the store refused the create of '<key>': <message>` | The store refuses writes: a read-only local object storage, or no permission to write | Run the tool on a disk the store lets write |
| `CasProbe: ...` with `grant GET and LIST`, `grant PUT with If-None-Match`, `grant LIST` or `grant DELETE` on `'<pool>/blob-intents/'` | The credential lacks that right under `blob-intents/` | Grant it, run the tool again; see [rights on `blob-intents/`](#migrate-generation-4-rights) |
| `the store returns a token that cannot serve as a blob identity: <token>` | The probe found that the store's tokens cannot name a body | The store cannot host a generation 4 pool |
| `the intent of blob ... could not be confirmed` | An intent create got no usable answer, or the key holds other bytes | Run the tool again; nothing past the intents was written |
| `an intent create failed; ...` | The store refused an intent create | Fix the store's refusal named in the message, then run the tool again |
| `reading the legacy marker ... at M4` | A marker needs a newer reader, or its read failed | Only fences (M2) and the intents of earlier pages were written; find out which build wrote the marker before you go on |
| `gc/state changed under the migration ... times` | `gc/state` kept changing: a GC of an older build still runs | Stop it, run the tool again |
| `M3: gc/state is absent, but GC has run on this pool: ...` | `gc/state` was lost while GC's runs, fold seals, heartbeat or janitor cursor remain. A state created now would name none of GC's runs and holds | See below |
| `M3: gc/state names no fold seal and GC owner ... holds its lease, but ... exists: ...` | `gc/state` is at generation 0 and holds a GC lease while runs or fold seals remain under `gc/gen/`: an interrupted `cas-gc-rebuild`, or a GC round stopped before its commit | Restore a copy of the pool; see below |
| `M3: gc/state names <n> GC shard(s), but _pool_meta names <m>; ...` | `gc/state` and `_pool_meta` disagree on the GC shard count; GC of this build refuses such a state | The floor was not raised to 4. Find out which configuration wrote `gc/state` before you go on |
| `... M3: GC of this build refuses the fold seal ...` | The fold seal `gc/state` adopts fails the checks GC of this build applies, for example a missing shard summary | The floor was not raised to 4: servers of the older build can still open the pool. The tool cannot migrate the pool while `gc/state` adopts that seal |
| `... M3: GC of this build refuses a source-edge run ...` | A run the adopted fold seal names fails the checks GC of this build applies to inherited rows: a row of a blob that belongs to another GC shard, rows out of `(blob, source)` order, a condemned row stamped after the round of `gc/state`, a broken row rule, a checksum that differs from the seal, or condemned rows that differ from the seal's summary of their shard. The message names the run | The floor was not raised to 4: servers of the older build can still use the pool. This build has no repair for the run: to migrate the pool, restore a copy of the pool; see below |
| `M3: gc/state names no fold seal, but ... exists: ...` | `gc/state` is at generation 0 while runs or fold seals remain under `gc/gen/`: an interrupted `cas-gc-rebuild`, or a GC round stopped before its commit. The state names none of them | See below |

To recover from an `M3` refusal whose `gc/state` is absent or holds no lease, run the build that last ran GC on the pool:
`clickhouse-disks --config-file READ_ONLY_CONFIG_FILE --disk DISK_NAME --query 'cas-gc-rebuild'`. The configuration must
open the disk read-only (`<readonly>true</readonly>`), because `cas-gc-rebuild` refuses a writable disk. Then run the
tool again without `--trust-clean-markers`. On local object storage the rebuild cannot complete, because a read-only
local store refuses its writes: restore a copy of the pool.

When the `gc/state` at generation 0 holds a lease, restore a copy of the pool on any store. The older `cas-gc-rebuild`
refuses that state with `another GC leader holds the lease`: it takes a fresh identity each run and does not steal.

A copy of the pool comes from your own bucket tooling (object versioning, replication or a prefix copy), made while
`gc/state` was intact. It must hold every object under the pool prefix, from one point in time: the namespace,
ownership and deletion state is spread over several prefixes, not only `_pool_meta`, `gc/` and the blobs. Restore it on its own,
check it before servers use it, and never lay it over the current objects. A SQL `BACKUP` holds table files only and cannot restore these objects.

Until `gc/state` is recovered, keep the pool offline or serve it read-only. A writable older server with GC enabled
starts folding at generation zero without the lost holds.

### What the migration does not cover {#migrate-generation-4-residuals}

These cases can leave a committed ref with no body. `cas-fsck` reports such a ref.

- **A delete still in flight.** A blob delete that a stopped server sent and the store applies after the tool's grace
  interval can remove a body that a server of this build has just reused. It needs a marker in a state the older
  protocol does not expect and a request held back past the whole offline window. A copy that repeats an old
  incarnation, sent by an older writer and applied after the migration, can do the same without any older delete.
- **A suspended server.** The tool checks renewals, not processes. A server that was paused instead of stopped can
  send requests after the migration, or claim its slot again if it was paused inside its mount.
- **An older reference.** A ref that an older server committed while a delete of its body was outstanding stays
  exposed, and so does a copy of that ref made later without a read of the body. Intents protect reuse of a body,
  not refs that already name it.
- **A server started during the run.** A server that reads `_pool_meta` before M8 and claims its slot after M7 is
  reported by the recheck after M8, once the floor is raised. A claim after that recheck is reported only by the check
  after M9, which `--keep-markers` skips. A recheck sees only what changed when it sampled, so a late start can
  go unreported. Keep older builds stopped during the whole migration and after it.

## `system.cas_gc_log` columns {#cas-gc-log-columns}

`system.cas_gc_log` names its phases and phase metrics by what they do and count. A server with the new structure renames the old table to `cas_gc_log_N`. Queries and
dashboards need these changes.

| Old | New |
|---|---|
| `event_type` `Start`, `Phase`, `Finish` | `RoundStart`, `PhaseFinish`, `RoundFinish` |
| `round_id` | `gc_round_attempt_id`; `system.cas_log` joins on it under the same name |
| `round` | `gc_round_number` |
| `outcome` `Success` | `status = 'Ok'` |
| `outcome` `NotALeader` | `status = 'NotLeader'` |
| `outcome` `Deferred` | `status = 'TooFewChanges'` |
| `outcome` `Aborted` | `status = 'Failed'` |
| `outcome` `Stopped` | `status = 'Cancelled'` |
| `outcome` `Error` | `status = 'Failed'` |
| `duration_ms`, `phase_duration_microseconds` | `duration_microseconds` |
| `fold_reduce` phase metric `reduce_wait_us` | `reduce_wait_microseconds` on `ReduceBlobReferences` |
| `candidates_marked`, `entries_condemned` | `blobs_newly_condemned` |
| `entries_intent_confirmed` | `blobs_scheduled_for_deletion` |
| `objects_deleted`, `objects_absent`, `objects_replaced`, `objects_spared` | `blobs_deleted`, `blobs_already_absent`, `blobs_replaced`, `blobs_spared` |
| `entries_bodies_deleted` | `blob_deletes_answered` |
| `entries_body_delete_failed` | `blob_delete_failures` |
| `fence_outs` | `mounts_fenced` |
| alias columns `entries_graduated`, `entries_redeleted`, `entries_redelete_failed` | Removed |

New columns: `query_id`, `thread_id`, `thread_name`, `phase_number`, `gc_generation`, `is_deletion_suppressed`, `namespaces_held`,
`namespaces_in_frontier`, `namespaces_proven` and `blobs_pending_delete`.

`outcome` was `Enum8`; `status` is `LowCardinality(String)`, like `event_type`, `phase` and `trigger`. A comparison with an
old `outcome` value raises no error: `status = 'Aborted'` matches no row, and `status != 'Aborted'` matches every row.

Phases:

| Old | New |
|---|---|
| `lease` | `AcquireLease` |
| `pre_fold_ref_drain` | `ReconcileNamespaceCatalog` |
| `heartbeat_floor` | `CheckMountLeases` |
| `defer_decision` | `PlanFold` |
| `parent_seal_read` | `LoadParentRuns` |
| `fold_ref_group` | `GroupRefObjects` |
| `fold_seal_read` | `LoadFoldState` |
| `fold_ref_intake` | `ReadRefChanges` |
| `intent_sweep_list` | `ListDeletionIntents` |
| `fold_reduce` | `ReduceBlobReferences` |
| `fold_seal_write` | `WriteFoldSeal` |
| `pending_deletes` | `DeleteScheduledBlobs` |
| `round_commit` | `CommitRound` |
| `handoff_reclaim` | `ReclaimUnusedGenerations` |
| `manifest_deletes` | `DeleteRemovedPartManifests` |
| `orphan_sweep` | `DeleteOrphanManifests` |
| `namespace_cleanup` | `DeleteRemovedNamespaceObjects` |
| `ref_object_cleanup` | `DeleteFoldedRefObjects` |

The [phase metrics](/operations/system-tables/cas_gc_log#phase-metrics) list the keys of every phase. A key that a
query reads and that is not in that list is gone; reading it returns `0`.

## `system.cas_mounts` and the disk tables {#cas-mounts-columns}

In 26.8, `system.cas_mounts` held both the mount slots of the pool and this server's state of each disk. Now there
are three tables:

- `system.cas_pool_members`: one row per mount slot.
- `system.cas_disks`: one row per CAS disk, with this server's state of it.
- `system.cas_gc`: one row per CAS disk, with this server's GC scheduler.

| 26.8 `system.cas_mounts` | Now |
|---|---|
| `disk` | `disk_name` in every table. A cache disk over a CAS disk has no rows of its own: rows name the CAS disk |
| `server_root_id`, `hostname` | `system.cas_pool_members`, as `LowCardinality(String)` |
| `server_uuid`, `process_id`, `writer_epoch` | Unchanged, in `system.cas_pool_members` |
| `renewal_sequence` | `lease_renewal_number` |
| `started_at` | `lease_renewal_time`. The value is the same: the time of the last claim, renewal or farewell, not the start of the lease |
| `expires_at` | `lease_expiration_time` |
| `min_active_build_sequence` | `build_sequence_watermark`. It is `NULL` after a farewell, where 26.8 showed `18446744073709551615` (`UINT64_MAX`) |
| `gc_fenced` | `is_fenced` |
| `state` `live`, `expired`, `terminated`, `fenced`, `retired`, `corrupt` | `Enum8` values `Live`, `Expired`, `Terminated`, `Fenced`, `Retired`, `Corrupt` |
| `retirement_verified` | `is_retirement_verified` |
| `is_leader` | `system.cas_gc.is_leader`, not `Nullable` |
| `last_success_age_seconds` | `now() - system.cas_gc.last_success_time` |
| `pending_reclaim` | Removed, like `CASGCPendingReclaim_<disk>`. Read `blobs_condemned` of `system.cas_gc` |
| `wedged_namespace_count` | `system.cas_disks.namespaces_wedged` |
| `lifecycle` and `lifecycle_reason` | `system.cas_disks.state`: `live` is `Live`, `not_live` is `WritesPaused`, `identity_lost` is `IdentityLost`, `vanished` with `replaced` is `PoolReplaced`, `vanished` with `forgotten` is `PoolForgotten`, `constructing` is `Constructing`, `shutdown` is `Shutdown` |
| `lifecycle_detail` | `system.cas_disks.state_detail` |
| `lifecycle_since` | `system.cas_disks.non_live_start_time` |
| `renewal_in_progress`, `renewal_attempts`, `last_renewal_error` | `system.cas_disks.is_lease_renewal_in_progress`, `lease_renewal_attempts`, `last_lease_renewal_error`. Not `Nullable`: `0` or an empty string where 26.8 showed `NULL` |

In 26.8, a disk had one row with empty slot columns in four cases: it was not mounted, its pool was terminal, the
listing found no slot, or the listing failed. Now `system.cas_pool_members` has no row for a disk that is not mounted
or whose pool is terminal, and an error while listing the slots fails the query. The state of every disk is in
`system.cas_disks`.

## Asynchronous metrics of a disk {#cas-disk-async-metrics}

| 26.8 | Now |
|---|---|
| `CASGCWedgedNamespaces_<disk>` | `CASNamespacesWedged_<disk>`, shown from mount on every disk that holds its pool |
| A series per cache disk over a CAS disk | Gone: the series is under the name of the CAS disk only |

## `system.cas_log` columns {#cas-log-columns}

The profile event `CASEventDroppedContextExpired` is removed, with no replacement. A `system.cas_log` row emitted
before the system logs exist waits in the log's queue; see [`system.cas_log`](/operations/system-tables/cas_log#description).

`system.cas_log` has a new structure. A server with it renames the 26.8 table to `cas_log_N`.

| 26.8 | Now |
|---|---|
| `event_type` in `snake_case`, such as `blob_put` or `gc_fold_begin` | New values in `CamelCase`, the object first and the action second; see [event types](/operations/system-tables/cas_log#event-types) |
| `outcome` | `status`: `Ok`, `Skipped`, `Conflict`, `Deferred` or `Failed` |
| `reason`, free text | `reason` names the condition as a fixed word. Runtime text, such as an exception message, is in `error`, and its code in `error_code` |
| `object_kind` | Removed: `event_type` names the object |
| `object_hash` | `blob_hash`, as `<algorithm>:<hex>`. A manifest is named by `manifest_id` |
| `token` | `object_version`, as `<dialect>:<value>`. On part-write events, `build_id` |
| `round` | `gc_round_number`. `gc_round_attempt_id` joins the row to `system.cas_gc_log` |
| `generation`, `at_version` | Removed |
| `detail` | Removed. Its facts are typed columns, such as `server_root_id`, `writer_epoch`, `payload_bytes`, `stored_bytes`, `attempts` and `files.*` |
| `namespace` | Same name, type `LowCardinality(String)` |

`hostname`, `event_date`, `event_time`, `event_time_microseconds`, `disk_name`, `ref_name`, `thread_id` and `query_id`
keep their names. The other columns are new.

`status` is `Enum8`: compare it only with its values. `!=` with a 26.8 `outcome` value is an exception, and `=` with
one matches no row.

## Removing a pool member {#decommission}

A `CAS` pool can be shared by several servers (see [`server_root_id`](/antalya/cas/architecture/mounts-and-leases#server-root-id)).
Scaling down — removing a server and its data from the pool — is a distinct operation from an ordinary
restart or a temporary outage: it fences the member's current life and reclaims the storage attributable
only to it. The data is gone for good; the `server_root_id` can rejoin later as an empty member
([rejoin](#rejoin)).

`SYSTEM CAS DROP POOL MEMBER` claims the victim's mount slot as an administrative writer (refusing
immediately if the slot is held), tombstones its owner, drops every table namespace the member
owned, drains its debris and marks the retirement verified; the steps are in
[mount, unmount, crash](/antalya/cas/architecture/mounts-and-leases#mount-lifecycle). The member's control
objects (`owner`, `epoch`, `mount`) are kept: the epoch counter keeps epochs from being reused when the
`server_root_id` rejoins. It emits ordinary ref-edge deltas rather than a GC
transition: it does not synchronously reclaim shared blob content, it only makes the now-unreferenced
blobs eligible for an ordinary GC round to reclaim later.

The statement leaves its trace in [`system.cas_log`](/operations/system-tables/cas_log) on the server that ran it: a `PoolMemberRemoveStart` row, one `NamespaceRemove` row per namespace this run removed (a namespace the run resumed in `Removing` or skipped has none) and a `PoolMemberRemove` row with the outcome, all under the removed member's `server_root_id`.

**Preconditions.** Check all of these before you run the command:

- **The member is dead.** The command deletes namespace and drain state that cannot be recovered, and a
  server that comes back under that id after the run starts empty.
- **No other member's id starts with this id followed by `/`.** The command selects the member's data by
  the key prefix `<server_root_id>/`, so removing `a` also deletes the tables, staging and mountpoint
  objects of a member `a/b`. Pools written by earlier builds can hold such ids.
  `system.cas_pool_members` lists only members that have a mount slot, so an empty result there does not prove
  that no such member exists. If the pool could hold ids with `/`, do not remove the id and escalate.
- **Never use `ON CLUSTER`.** Run the command once, on one server of the pool. `ON CLUSTER` runs it on
  every host against that host's own disk of that name: it can remove a member with the same id in another
  pool, a host that was down runs it when it comes back, and you get the distributed DDL status instead
  of the command's row.
- **A rerun follows the [rerun rule](#rejoin-rerun-rule).** Before you run the command again for the
  same id, check that rule's three conditions.

```sql
SYSTEM CAS DROP POOL MEMBER 'server_root_id' FROM DISK 'disk_name'
```

Both `server_root_id` and `disk_name` are required string literals. The offline CLI twin,
`clickhouse-disks --query "cas-drop-member '<server_root_id>'"`, does the same work against a disk opened
read-only — the pool-admin claim happens internally, so the disk it runs against must not be the
live server's own mount. On a local object storage the read-only flag blocks its writes, so use a supported store. The claim mounts the pool writable, so a pool below generation 4 is refused with the
command line of the migration tool (see [Migrating a pool to generation 4](#migrate-generation-4)):

```bash
clickhouse-disks -C config.xml --disk cas --query "cas-drop-member 'replica-2'"
```

The command returns one row (or, offline, one line per field); the columns are in [command output](/antalya/cas/operations/debugging#output-drop-pool-member). It is resumable. A rerun finishes a namespace whose catalog row is already `Removing` and counts it in
`namespaces_already_removed`; `refs_removed`, `precommits_removed` and the `NamespaceRemove` rows cover
only namespaces this run moved to `Removing`. The offline command exits 0 also with
`status = 'RetirementUnverified'`: read `status` and `warnings` after every run. A per-object drain failure is recorded as
a `warning`; the owner keeps an unverified tombstone and the next run resumes over it. So does a run that
loses its claim during the drain; only a claim lost before the drain rolls the tombstone back. `status = 'Ok'`
means the owner carries a verified retirement; rows still listed under `namespaces_pending_gc` are deleted
by GC and need no rerun. See [troubleshooting](/antalya/cas/operations/troubleshooting) for
`status = 'RetirementUnverified'`.

**Slot state.** The command claims the slot without waiting and trusts no wall clock. It accepts a
terminal slot in `system.cas_pool_members`: `state = 'Terminated'` (clean stop) or `state = 'Fenced'`
(the lease was durably revoked, by GC). It also claims a member whose `mount` object is absent while its
`owner` and `epoch` exist. Such a member has no row in `system.cas_pool_members`, and the command cannot
tell it from a dead one: confirm that no server runs under the id. Do not delete a `mount` object to make
the command succeed. A `Live` or `Expired` row is refused with `alive or contended`. A hard-killed member
is `Expired` or `Live` until the disk's GC leader fences it at the start of a GC round. The leader fences
only after it has watched the lease unchanged for the longer of its own `cas_mount_lease_ttl_ms` and the
lease the holder declares, plus 5 % of that, plus its own `cas_mount_renew_period_ms`: 52 s with the
defaults. It checks only at round starts, so the wait has no fixed upper bound. `SYSTEM CAS GC RUN` on the leader
(`is_leader = 1` in `system.cas_gc`) can trigger the fence, but the run that fences must come at
least that long after the first run that saw the lease; two back-to-back runs do not fence.

A `Terminated` or `Fenced` slot says only that the slot is terminal. It means a possible **new** removal, and each new removal needs a fresh check of the identity, the shutdown and the intent. It is never a reason to repeat an earlier removal: for that, use the [rerun rule](#rejoin-rerun-rule).

**Verification.** After `status = 'Ok'`, `system.cas_pool_members` shows the member's
row as `Retired` with `is_retirement_verified = 1` (an unfinished run leaves `is_retirement_verified = 0`); a `SYSTEM CAS GC RUN` no longer waits on its heartbeat. Before running it, check that no one stopped GC on purpose: a manual run bypasses a stop (see [GC does not run](/antalya/cas/operations/health#gc-not-running)). Run it on the GC leader (`is_leader = 1` in `system.cas_gc`); on another node it does nothing. See
[mount, unmount, crash](/antalya/cas/architecture/mounts-and-leases#mount-lifecycle) for how the
claim, drain, and retirement steps fit into the mount-slot lifecycle.

### Bringing a member back {#rejoin}

Before you run `SYSTEM CAS GC RUN` or restart the server, check that no one stopped GC on purpose: both bypass a stop (see [GC does not run](/antalya/cas/operations/health#gc-not-running)).

Restart the server. A server whose `server_root_id` was decommissioned rejoins the pool on its next start,
with the same or a new `server_uuid`. It comes back empty: its local table definitions attach with no data.

The start rejoins only after the decommission finished:

- the last run reported `status = 'Ok'`, and `system.cas_pool_members` shows the member as `Retired` with
  `is_retirement_verified = 1`;
- GC removed the catalog rows and manifests of the old life. First check that no one stopped GC on purpose (`SYSTEM CAS GC RUN` and a restart both bypass a stop; see [GC does not run](/antalya/cas/operations/health#gc-not-running)). Then wait for background rounds, or run `SYSTEM CAS GC RUN '<disk>'` on the GC leader
  (`is_leader = 1` in `system.cas_gc`) after the verified run; it can take several rounds.

| Start fails with | Action |
|---|---|
| `cannot rejoin` | `epoch` or `mount` is missing: the id was retired by 26.6.4 or the object was deleted by hand. Configure a new `cas_server_root_id` |
| `decommission is not finished` | finish the decommission under the [rerun rule](#rejoin-rerun-rule) until it returns `status = 'Ok'`, then restart |
| `previous life remains` | the message names the part left, and for catalog rows the first namespaces and their state. Catalog rows or manifests: first check that no one stopped GC on purpose, then wait for background rounds or run `SYSTEM CAS GC RUN '<disk>'` on the GC leader, `is_leader = 1` (it can take several rounds), and restart after the cleanup. A row that stays `removing` for many rounds is held by GC: the leader counts it in `CASGCStuckRemovals` and its stuck-removal warning names the reason. An object under `roots/<server_root_id>/`: do not delete it by hand: it can belong to a member whose id starts with `<server_root_id>/`. Escalate |
| `still running` | a decommission run, a killed run or an interrupted restart holds the slot: wait for the run to finish, or for the lease to lapse and GC to fence it (at a round start, after it has watched the lease unchanged for the threshold), then restart |
| `kept changing` | other starts or a decommission run kept rewriting the owner or the slot during this start: restart |
| `no server uuid` | the process (for example `clickhouse disks` before a uuid file exists) has no server uuid and never rejoins: start the server that should own the id |

Keep `/var/lib/clickhouse/uuid` (the server uuid file) on a persistent volume. A lost uuid file makes the
server start as a different server: a `server_root_id` that is not decommissioned refuses it as owned by a
different server, and a decommissioned one is rejoined under the new `server_uuid`.

#### Rerun rule {#rejoin-rerun-rule}

This is the one rule for repeating `SYSTEM CAS DROP POOL MEMBER`. Other pages link here.

A first removal starts from a `Terminated` or `Fenced` row, after fresh checks of the identity, the shutdown and the intent. Only the **resume** of an interrupted retirement is restricted. Resume only while all three hold:

- `system.cas_pool_members` shows the id as `Retired` with `is_retirement_verified = 0`;
- no decommission of that id is running;
- no server has used the id since the removal began.

The command acts on the owner the id has when it runs. A `Terminated` or `Fenced` row, on its own, is not an unfinished retirement: it is a new removal, with the checks above.

A run killed after its tombstone leaves the row `Live`, then `Expired`, then `Retired` with
`is_retirement_verified = 0` once GC fences its lease, at a round start after the lease threshold. A run killed
before its tombstone ends `Fenced` with the owner not retired. That run deleted nothing: treat the next run as a new removal, with the checks above. Do not resume on any other state. `Retired` with
`is_retirement_verified = 1` is finished: restart the member to rejoin. A `Live` or `Expired` row belongs to whoever owns the id now, a rejoined member included, and the command refuses it. If a server has used the id since the removal began, a `Terminated` or `Fenced` row is that server's, and a run deletes its data.
A run that warns `the tombstone was rolled back` lost its claim and left the id unretired: running the command
again is a new decommission of the id. A run that warns `the admin claim was lost during the drain` keeps its tombstone and
is finished by a rerun under this rule.

A tombstone can land late: the store may apply it after the run reported an error. If a server of the id ran
after the tombstone time printed in its start error, do not rerun: the rerun deletes what that server wrote.
Keep the pool as it is, do not edit the owner object, and escalate.

### Upgrading and downgrading {#decommission-compatibility}

| Case | Behaviour |
|---|---|
| A `server_root_id` retired by 26.6.4 (its `epoch` and `mount` deleted) | not repaired: a decommission rerun refuses the absent counter and it cannot rejoin; use a new `server_root_id` |
| A 26.6.4 decommission that stopped midway | the same refusal; use a new `server_root_id` |
| Flat 26.6.4 staging keys `staging/<srid>/<name>.tmp` | swept as epoch 0 at the next mount |

A pool this build opens is at reader generation 4, and a 26.6 build refuses it, whether or not a member
rejoined with the same `server_uuid`. Do not plan a downgrade of a migrated pool.

## Recreating a member whose id contains `/` {#recreate-id-with-slash}

A `cas_server_root_id` that contains `/` is refused: the disk fails to open with `BAD_ARGUMENTS` and a
message that contains `contains '/'`. Pools created by earlier builds can hold such an id. To bring the
server back:

1. Set `<cas_server_root_id>` to a new value without `/`, for example `shard-01-replica-a` instead of
   `shard-01/replica-a`. If the id comes from macros, remove the `/` from the template.
2. Restart the server. The disk claims the new id over an empty subtree.

Data stored under the old id is not visible under the new id. The old id's objects stay in the pool
and keep their blobs referenced. `SYSTEM CAS DROP POOL MEMBER` and `clickhouse-disks --query "cas-drop-member '<server_root_id>'"`
refuse an id with `/`, so they cannot reclaim them. Do not remove a member whose id is the part of such an
old id before a `/`, for example `shard-01` for `shard-01/replica-a`: the removal deletes the old id's
data too.
