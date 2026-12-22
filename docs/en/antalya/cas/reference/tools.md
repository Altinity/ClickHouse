---
description: 'Reference of the clickhouse-disks commands for content-addressed storage (CAS): cas-fsck, cas-gc-dryrun, cas-inspect, cas-drop-member and cas-migrate-pool. Flags, output, exit codes, when to use each.'
sidebar_label: 'Offline tools'
sidebar_position: 2
slug: /antalya/cas/reference/tools
title: 'CAS offline tools'
doc_type: 'reference'
---

# Offline tools {#offline-tools}

`clickhouse-disks` has five commands for a [`CAS`](/antalya/cas/how-it-works#glossary) pool. They read the bucket directly, without a running server. Use them when no server can answer, or when you need more than the `SYSTEM CAS` statements give. On a running server, prefer the [`SYSTEM CAS` statements](/antalya/cas/reference/statements).

| Command | Use it to | Writes to the pool | Safe while servers run |
|---|---|---|---|
| [`cas-fsck`](#cas-fsck) | Check the pool; list every object with its class | Nothing. `--fix legacy-markers` deletes `.meta` markers | Yes: no lease, reads only |
| [`cas-gc-dryrun`](#cas-gc-dryrun) | Preview what the next `GC` round may delete | Nothing | Yes: no lease, reads only |
| [`cas-inspect`](#cas-inspect) | Decode one object of the pool to JSON | Nothing | Yes: no lease, reads only |
| [`cas-drop-member`](#cas-drop-member) | Remove a stopped pool member when no server of the pool runs. Not on local object storage | The member's `owner`, `epoch` and `mount` objects. Deletes its tables, staging and `roots/<id>/` objects | Yes, like the SQL statement. It refuses a member whose mount lease is `Live` or `Expired` |
| [`cas-migrate-pool`](#cas-migrate-pool) | Convert a pool for this release during the [upgrade from 26.6](/antalya/cas/operations/upgrade). Not for routine use | Deletion intents, control objects, the pool format. Deletes `.meta` markers | No. Stop every server and tool of the pool first |

On a pool on local object storage, every command needs the servers of that pool stopped: two processes on one local pool are not supported.

## Before you run a tool {#before-you-run}

1. Write a separate configuration file for the tool, `inspect.xml`. `cas-fsck`, `cas-gc-dryrun`, `cas-inspect` and `cas-drop-member` refuse a disk without `<readonly>true</readonly>`. A read-only disk claims no mount lease.

   ```xml
   <clickhouse>
       <!-- change: a directory the tool can write to, not the data directory of a server -->
       <path>/var/lib/clickhouse-cas-tool/</path>
       <storage_configuration>
           <disks>
               <cas>
                   <type>object_storage</type>
                   <object_storage_type>s3</object_storage_type>
                   <metadata_type>cas</metadata_type>
                   <!-- change: the endpoint of the servers' CAS disk, macros expanded -->
                   <endpoint>https://BUCKET.s3.amazonaws.com/POOL_PREFIX/</endpoint>
                   <!-- change: the credentials of the servers' disk -->
                   <access_key_id>KEY_ID</access_key_id>
                   <secret_access_key>SECRET</secret_access_key>
                   <!-- required by every CAS disk; a read-only disk claims nothing under it -->
                   <cas_server_root_id>offline-tool</cas_server_root_id>
                   <readonly>true</readonly>
                   <cas_gc_enabled>0</cas_gc_enabled>
               </cas>
           </disks>
       </storage_configuration>
   </clickhouse>
   ```

   - Copy other keys of the servers' disk that change how the pool is read, for example `cas_blob_hash`.
   - For a pool on local object storage: `<object_storage_type>local</object_storage_type>` and `<path>POOL_DIRECTORY/</path>` inside the disk, instead of `endpoint` and the keys.

2. Run one command per call through `--query`. `-C` and `--config-file` are the same option:

   ```bash
   clickhouse-disks -C inspect.xml --disk cas --query 'cas-fsck'
   ```

- Without `--query`, the program reads commands from its prompt. Commands are not positional arguments.
- The tools refuse a pool of an older format: [convert it](/antalya/cas/operations/upgrade) first.
- `cas-migrate-pool` differs: it needs no read-only disk and must be the only command of `--query`. See [its section](#cas-migrate-pool).

## Exit status {#exit-codes}

| Run | Exit status |
|---|---|
| `--query`, every `cas-*` command succeeded | `0` |
| `--query`, a `cas-*` command threw, or got bad arguments | `1`, also when later commands of the same query succeed |
| Other commands of `clickhouse-disks`, an unknown command | Keep their own exit status |
| Interactive session | `0` |

A command that throws prints `Error: <message>` to stderr.

**`0` does not mean a clean pool.** `cas-fsck` exits `0` when the only finding is stale references (`status=Failed`), and `cas-drop-member` exits `0` with `status=RetirementUnverified`. Automation must check the exit status and the summary: accept a result only when it shows a complete `status=Ok`. Treat missing or partial output as no result.

## Output format {#output-format}

- A summary is `name=value` pairs, with the names and order of the matching SQL output, without `disk_name`.
- A `NULL` value prints no pair. A missing name means "not measured".
- A list prints one pair per element.

## `cas-fsck` {#cas-fsck}

Checks the pool, like [`SYSTEM CAS FSCK`](/antalya/cas/reference/statements#sql-fsck). Only this offline scan has a per-object list, the check of deletion intents and stale references, a time limit, and the removal of legacy markers.

```bash
clickhouse-disks -C inspect.xml --disk cas --query 'cas-fsck [--detail] [--verify-intents] [--namespace PREFIX] [--timeout N] [--partial] [--fix legacy-markers] [--concurrency N]'
```

**`--fix legacy-markers` deletes objects.** Use it only for the markers the [upgrade](/antalya/cas/operations/upgrade) leaves.

| Option | Effect |
|---|---|
| `--detail` | Adds one line per object: class, key, size. Needed for `blobs_with_stale_references` |
| `--verify-intents` | Reads every deletion intent and sends a `HEAD` of its blob: up to two requests per intent. Whole-pool scan only. Raise `--timeout` on a large pool |
| `--namespace PREFIX` | Checks only tables whose namespace starts with `PREFIX`, with a `HEAD` of each blob they name. Skips the pool-wide listing of blobs and intents, so those counts are `NULL` |
| `--timeout N` | Stops the scan after `N` seconds with an error. Default `600`; `0` means no limit |
| `--partial` | On timeout, prints the counts of finished phases with `is_partial=1`. Still exits `1` |
| `--fix legacy-markers` | Deletes `.meta` markers left from an older pool format, and nothing else. Whole-pool scan only. Refused on a local object storage: [`cas-migrate-pool`](#cas-migrate-pool) removes them there |
| `--concurrency N` | Requests in flight during `--fix`. Default `1` |

Output on stdout:

1. One summary line. The names are the columns of [`SYSTEM CAS FSCK`](/antalya/cas/reference/statements#output-fsck), plus the ones marked "Tool only".
2. `note:` lines that explain nonzero classes, for example that `intents_body_gone` is normal.
3. One line per `Creating` catalog row: namespace, creator's server id, writer epoch, state of its mount lease object. An object it cannot read shows as `unreadable` and counts in `checks_failed`. See [`Creating` rows](/antalya/cas/operations/debugging#creating-catalog-rows).
4. With `--detail`: one line per object, `<class>\t<key>\t<size>`, then the refs that reach it.

Progress goes to stderr: a `started` line per phase, count lines with their unit (`refs`, `rows`, `keys`), and a `done` line. A scan that stops early leaves the interrupted phase as the last line.

`--detail` classes:

| Class | Meaning |
|---|---|
| `reachable` | Named by a live ref and present |
| `missing` | Named by a live ref and absent: data loss |
| `manifest-unreferenced` | A manifest no committed ref owns |
| `pending-gc` | Condemned, in the deletion pipeline |
| `awaiting-gc` | Unreferenced, drop not folded yet |
| `unaccounted` | Outside the `GC` view |
| `stale-edge` | Only references to manifests that no longer exist |
| `corrupted-run` | A `GC` run or fold seal a round refuses |
| `chain-broken` | A position of a hole in a ref log |
| `unchecked` | The scan could not decide, with the reason |
| `key-unparsable` | A key no server writes |
| `janitor-pending` | An object of a dropped table, not deleted yet |
| `intent-current`, `intent-replaced`, `intent-body-gone` | Intent classes of `--verify-intents` |
| `intent-malformed` | Not an intent |
| `intent-unread` | An intent that could not be read |
| `pending-without-intent`, `pending-intent-absent`, `pending-token-rejected`, `standing-present` | Classes of condemned rows; see [intent classes](/antalya/cas/reference/statements#fsck-intent-classes) |
| `legacy-marker` | A `.meta` marker |

Exit status `1`, with the message on stderr, when:

- a hard finding is above `0`: `blobs_missing`, `manifests_missing_or_mismatched`, `namespaces_chain_broken`, `gc_runs_corrupted`, `keys_unparsable`, `intents_malformed`, `checks_failed`, `blobs_pending_without_intent`;
- the scan hit `--timeout` (`TIMEOUT_EXCEEDED`), unless a finding failed it first;
- a table could not be checked (`namespaces_unchecked`), with `BAD_ARGUMENTS`. Only the message tells it apart from a finding.

`blobs_with_stale_references` sets `status=Failed` and prints a `note:`, but exits `0`. `blobs_unreferenced` is never a finding.

`--fix legacy-markers` reads each marker with a `HEAD` and deletes it only if it did not change. A changed marker is left and counted in `legacy_markers_changed`: run the fix again. A refused delete stops the run with the count deleted so far. A rerun continues. The fix mounts nothing and takes no lease.

## `cas-gc-dryrun` {#cas-gc-dryrun}

Lists the unreferenced and condemned blobs that the current `GC` state records, with no lease and no write. Use it to see what `GC` is about to delete.

```bash
clickhouse-disks -C inspect.xml --disk cas --query 'cas-gc-dryrun'
```

It is a preview, not a promise:

- It reads the adopted state and does not fold new changes. Under writes it can list more than the next round deletes.
- The next round checks each body again before it deletes, and may skip rows.
- An empty list does not prove that everything was reclaimed.
- Never feed its output into a delete.

A drained pool prints `blobs_previewed=0` and `is_snapshot_adopted=1`, and exits `0`.

Failures:

| Error | Cause |
|---|---|
| `cas-gc-dryrun: a GC round refuses the runs of <n> GC shard(s) as corrupt; their rows are not previewed` (`CORRUPTED_DATA`) | Printed after the rest of the preview. The shard lines show which shards |
| `cas-gc-dryrun: <reason>; run it again` (`ABORTED`) | `gc/state` kept moving or vanished during the read. Nothing is printed |
| `cas-gc-dryrun: ... Details: /antalya/cas/operations/debugging#gc-bookkeeping-corrupt` (`CORRUPTED_DATA`) | `gc/state` names a fold seal that is absent. See [`GC` refuses its bookkeeping](/antalya/cas/operations/debugging#gc-bookkeeping-corrupt) |

### Output {#output-gc-dryrun}

Three kinds of line: two header lines, one line per `GC` shard, one row per previewed blob. With no `gc/state` there are no shard lines.

#### Header lines {#output-gc-dryrun-header}

| Key | Type | Meaning |
|---|---|---|
| `blobs_previewed` | `UInt64` | Rows below: the sum of the shard counts |
| `is_snapshot_adopted` | `UInt8` | `1` when the fold seal named by `gc/state` was read, even if it holds no row. `0`: no baseline yet |

#### Shard lines {#output-gc-dryrun-shard}

One line per `GC` shard, `name=value` pairs:

| Key | Type | Meaning |
|---|---|---|
| `gc_shard` | `UInt64` | The shard |
| `blobs_previewed` | `Nullable(UInt64)` | Rows of this shard. Absent for a refused shard |
| `status` | `Enum8` | `Ok` or `Failed`. `Skipped`, `Conflict` and `Deferred` do not occur |
| `reason_code` | `LowCardinality(String)` | `None` with `Ok`. `GCRunCorrupted` with `Failed` |
| `detail` | `String` | Only for a refused shard: the refusal, which names the run key. Last on the line |

#### Rows {#output-gc-dryrun-row}

One row per blob, tab-separated, no header:

| Column | Type | Meaning |
|---|---|---|
| `blob_state` | `Enum8` | `Unreachable`: no ref and no row names it. `Candidate`: condemned, intent not confirmed. `Pending`: condemned, intent confirmed. `Standing`: condemned, body delete answered |
| `object_key` | `String` | Key of the blob. For `Standing`, the key of its deletion intent |
| `stored_bytes` | `UInt64` | `Unreachable`: size of the body now. `Pending`, `Candidate`: size when the row was written. `Standing`: size of the intent record |

## `cas-inspect` {#cas-inspect}

Decodes one object of the pool to JSON. It reads only. Take the key from `cas-fsck --detail`, `cas-gc-dryrun` or a server message.

```bash
clickhouse-disks -C inspect.xml --disk cas --query "cas-inspect '<raw-object-key>'"
```

- The argument is the full object key in the bucket, not a ClickHouse path.
- A blob prints only its header, but the tool downloads the whole blob. Check its size first.
- A deletion intent under `blob-intents/` prints the blob and the version it names.
- A fold seal prints each table's coverage (`last_folded_ref_id` or `null`, and `never_folded`), and for a `clamped` row the `hold` with its reason.
- A mount lease object (`gc/server-roots/<server id>/mount`) prints its fields.
- Supported keys: `cas/ns/stream`, `cas/ns/state`, `cas/manifests`, `gc/server-roots/*/mount`, `gc/state`, `gc/gen/*/fold_seal`, `gc/gen/*/attempt/*/fold_stats.zst`, `gc/gen/*/attempt/*/blob_target/*/*`, `blob-intents`, `blobs`, `blobs/*.meta`. Another key fails with `cas-inspect: unrecognized key layout`.
- An absent key fails with `cas-inspect: key '<key>' does not exist`.

## `cas-drop-member` {#cas-drop-member}

Removes a stopped pool member, like [`SYSTEM CAS DROP POOL MEMBER`](/antalya/cas/reference/statements#sql-drop-pool-member). Use it when no server of the pool runs. The tool does not fence: it refuses a member whose mount lease is `Live` or `Expired`. **It can claim a member whose `mount` object is absent: first make sure that no server runs under that id, and never delete `mount` yourself.** After a hard kill of the pool's only member, start that server once, stop it cleanly, then run the tool: [dead server](/antalya/cas/operations/servers#remove-dead). The checks before it and the rerun rule are on [add and remove servers](/antalya/cas/operations/servers#remove-checks): they apply to the tool too.

```bash
clickhouse-disks -C inspect.xml --disk cas --query "cas-drop-member '<server_id>'"
```

- The disk must be read-only in the tool's configuration. The tool makes its own claim on the member.
- It cannot work on local object storage: a read-only local disk refuses the claim's writes.
- It refuses a member that is alive, with the same messages as the statement.
- Its claim mounts the pool writable, so it refuses a pool that is not converted: see [upgrade from 26.6](/antalya/cas/operations/upgrade).
- It never admits a new hash algorithm into the pool. Set `cas_blob_hash` in the tool's configuration to the algorithm the pool already records.
- Output: one `name=value` line per column of [the statement's row](/antalya/cas/reference/statements#output-drop-pool-member), without `disk_name`. One `warnings=` line per warning.
- It exits `0` also with `status=RetirementUnverified`. Require `status=Ok` and read every `warnings=` line. `GC` deletes the tables counted in `namespaces_pending_gc` later.

## `cas-migrate-pool` {#cas-migrate-pool}

Converts a pool written by release 26.6 for this release. It is one step of the [upgrade from 26.6](/antalya/cas/operations/upgrade): follow that page, not this section, to run it.

```bash
clickhouse-disks --config-file /etc/clickhouse-server/config.xml --disk cas --query 'cas-migrate-pool [--dry-run] [--grace-seconds N] [--keep-markers] [--concurrency N] [--trust-clean-markers]'
```

- **Stop every server and tool of the pool first.** Once the tool prints that servers may start, the rest (removal of legacy markers) needs no downtime.
- Run it through `--query`, alone. Every `CAS` disk of the process then skips its own pool open, so no other command can run in the same query.
- The disk need not be read-only.
- Every refusal exits non-zero and prints no summary. A rerun on a converted pool only removes markers; servers may run meanwhile.

### Options {#output-migrate-pool-options}

**`--trust-clean-markers` can lose data.** The [upgrade](/antalya/cas/operations/upgrade#convert) procedure never uses it.

| Option | Effect |
|---|---|
| `--dry-run` | Writes and deletes nothing. Reads what the conversion reads and checks that `GET` and `LIST` are allowed under `blob-intents/`. It does not check the rights to create and delete: the real run checks those before it writes anything |
| `--grace-seconds N` | How long no mount lease and no `GC` lease may move before the tool converts anything. Default: `120`, or the disk's `cas_request_window_ms` when longer. Maximum `604800`. A value replaces the default. Rule: at least `120`, and at least half the largest `cas_gc_interval_sec` of the old servers |
| `--keep-markers` | Stops once the pool is converted and leaves the legacy markers. A rerun, or `cas-fsck --fix legacy-markers`, removes them |
| `--concurrency N` | Requests in flight while markers are read, intents created and markers removed. Absent or `0`: the disk's `cas_gc_io_concurrency` (`48` by default) |
| `--trust-clean-markers` | Writes a deletion intent only for a blob that a marker or a `GC` row condemns, not for every blob. Ignored below reader generation `3`. Only for a pool where no `GC` ran before the conversion and `gc/state` was never rebuilt. With a wrong pool, a late delete from an old server can leave a committed part with no blob |

The tool checks the rights on [`blob-intents/`](/antalya/cas/bucket-requirements#deletion-intents) and the token form of the store also when the disk sets `skip_access_check`.

### Output {#output-migrate-pool}

Progress lines first, then one summary line of `name=value` pairs, then `migration complete` or a line that says the markers are left.

| Key | Type | Meaning |
|---|---|---|
| `status` | `Enum8` | `Skipped` for a dry run, else `Ok`. `Conflict`, `Deferred` and `Failed` do not occur: a run that cannot convert the pool throws |
| `reason_code` | `LowCardinality(String)` | `None`: completed. `DryRun`. `MarkersKept`: converted, markers left by `--keep-markers` |
| `min_reader_generation` | `UInt64` | Pool format generation at the start. `4` means an earlier run converted the pool |
| `probes_run` | `UInt64` | `1` when the store capability probe ran; `0` with `skip_access_check`. The `blob-intents/` probe is not counted |
| `slots_read` | `UInt64` | Mount lease objects read to check that no member renews |
| `blobs_condemned_read` | `UInt64` | Condemned rows read from the `GC` state |
| `legacy_markers_read` | `UInt64` | Markers read and recognized. A rerun that only removes markers reports `0`: read `legacy_markers_deleted` |
| `blobs_listed` | `UInt64` | Blobs listed while the markers were read |
| `intents_confirmed` | `UInt64` | Deletion intents written or found present |
| `control_objects_written` | `UInt64` | Control objects written before the generation was raised |
| `slots_reread` | `UInt64` | Mount lease objects read again just before the raise |
| `is_min_reader_generation_raised` | `UInt8` | `1` when this run raised the generation to `4` |
| `legacy_markers_deleted` | `UInt64` | Markers removed |
| `legacy_markers_changed` | `UInt64` | Markers that changed before their delete and were left. A rerun removes them |
| `legacy_markers_absent` | `UInt64` | Markers already gone at the first try |
| `is_migrated` | `UInt8` | `1` when the pool is at generation `4` |
| `is_completed` | `UInt8` | `1` when the pool is converted and marker removal finished. Markers in `legacy_markers_changed` are still left |

### Refusals {#output-migrate-pool-refusals}

The common refusals and their actions are on the upgrade page: [if the tool refuses](/antalya/cas/operations/upgrade#refusals). The others:

| Message | Cause | Action |
|---|---|---|
| `mount slot of server root '<id>' cannot be decoded` | A mount lease object holds bytes this release cannot read | Stop the server that owns it, run the tool again |
| `CAS pool records token dialect '<a>', this disk uses '<b>': identities are not comparable` | The pool was converted through a disk whose store client uses another token form | Use a disk configured like the one the conversion used |
| `cas-migrate-pool must be the only command of --query` | Another command is in the same query | Run the tool in a query of its own |
| `CasProbe: the store refused the create of '<key>': <message>` | The store refuses writes: a read-only local object storage, or no write right | Run the tool on a disk the store lets write |
| `reading the legacy marker ... at M4` | A marker needs a newer reader, or its read failed | Only fences and the intents of earlier pages were written. Find out which server wrote the marker before you go on |

All pages: [overview](/antalya/cas).
