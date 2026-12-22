---
description: 'How content-addressed storage (CAS) works, in plain words: blobs, manifests, refs, the pool and its members, what happens on insert, merge, drop, fetch and restart, and how garbage collection returns space. Ends with the glossary.'
sidebar_label: 'How CAS works'
sidebar_position: 3
slug: /antalya/cas/how-it-works
title: 'How CAS Works'
doc_type: 'guide'
---

# How CAS works {#how-cas-works}

This page explains the main ideas of `CAS` well enough to run it. Read it after the [overview](/antalya/cas). Every term is in the [glossary](#glossary) at the end.

## Where the data of a part goes {#where-data-goes}

A `MergeTree` part is a folder of files. On a `CAS` disk, the files of a part become three kinds of objects in the bucket:

- **Blob.** One part file stored as one object: column data (`.bin`), marks, `primary.idx`, or any file above 1 MiB. The object name is the hash of the file content. Equal files get the same name, so the pool stores them once.
- **Manifest.** The file list of one part. It names the blob of each blob file. Other files (up to 1 MiB each, 16 MiB per part) are stored inside the manifest itself.
- **Ref.** A pointer from a part name, such as `all_1_1_0`, to its manifest. Each table on each server has its own refs. Refs are stored as records in a log, the **ref log**.

```mermaid
graph LR
    subgraph s1["Server replica-1, table events"]
        R1["Ref all_1_1_0"]
        R2["Ref all_2_2_0"]
    end
    subgraph s2["Server replica-2, table events"]
        R3["Ref all_1_1_0"]
    end
    R1 --> M1["Manifest A<br/>file list and small files"]
    R2 --> M2["Manifest B"]
    R3 --> M3["Manifest C"]
    M1 --> B1["Blob 7fdb...<br/>id.bin"]
    M1 --> B2["Blob a1b2...<br/>id.cmrk2"]
    M3 --> B1
    M3 --> B2
    M2 --> B3["Blob 3c4d...<br/>id.bin"]
```

In this picture, two servers hold the same part. Each has its own ref and its own manifest. Both manifests name the same blobs, so the bytes are stored once.

The same idea as a storage room:

| In a shared storage room | In `CAS` |
|---|---|
| Each box has a label: a fingerprint of what is inside. Two boxes with the same content get the same label, and the room keeps one. | A blob is named by the hash of its bytes. Equal files are stored once, for all tables and all servers of the pool. |
| A list card says which boxes make up one item. | A manifest lists the blobs of one part. |
| A name board says which card is current for each item. | Refs point part names to manifests. |
| A cleaner removes boxes that no card mentions. It marks a box first and removes it in a later pass. | `GC` deletes blobs that no manifest names. It marks a blob in one round and deletes it in a later round. |
| Each worker has a key card that expires. The worker renews it all the time. | Each server holds a mount lease in the bucket and renews it every 10 s. |

Two facts follow from this model:

- Only identical files are shared. Equal rows inside different files are not.
- Space returns some time after a `DROP`, not at once. See [garbage collection](#garbage-collection).

Which files become blobs is on [what is in the bucket](/antalya/cas/bucket-layout#which-files). How many objects a part has is on [objects of a part](/antalya/cas/operations/capacity#objects-of-a-part).

For developers: [object model](/antalya/cas/architecture/#object-model), [manifests and refs](/antalya/cas/architecture/manifests-and-refs).

## The pool and its members {#pool-and-members}

A **pool** is all `CAS` objects under one **pool prefix**: a path in a bucket, given in the disk's `endpoint`. A bucket can hold several pools, each under its own prefix. The first server that starts on an empty prefix creates the pool. It writes `_pool_meta`, which holds the pool id and the hash algorithm.

A **pool member** is a server that uses the pool. Each member has a **server id**, set in the disk setting `cas_server_root_id`. The id must be different on every server of the pool, and must never change. The server also keeps its local `uuid` file. A server with the same id and a new `uuid` file is refused. The pool cannot tell it from a second server that took the id.

When a server opens the pool for writing, it **mounts** it:

1. It checks that the store supports the conditional writes `CAS` needs. The disk key `skip_access_check` skips the startup probe on most stores (see [bucket requirements](/antalya/cas/bucket-requirements#checklist)).
2. It claims its mount lease: the object `gc/server-roots/<server id>/mount`.
3. It starts the **mount lease**. The server renews it every 10 s (`cas_mount_renew_period_ms`). One renewal makes the lease valid for 40 s (`cas_mount_lease_ttl_ms`).

A server writes to the pool only while its lease is valid. If renewals fail, for example during a network outage, the server pauses writes before the lease ends. `system.cas_disks` then shows `state = 'WritesPaused'`. Writes resume after a renewal that leaves enough lease time. See [writes are paused](/antalya/cas/operations/health#writes-paused).

A disk with `<readonly>true</readonly>` opens the pool without a mount. It claims no mount lease, writes nothing and runs no `GC`.

### Why several servers can share one pool {#why-sharing-works}

- **Blobs never conflict.** Two servers that write the same content use the same key. A blob that already exists is reused.
- **Each server writes only its own metadata.** A server writes its manifests and its lease under its server id, and refs only for its own tables. Only the `GC` leader, when it fences a dead server, and member removal change another server's objects.
- **Shared objects change only by conditional writes.** The catalog and the `GC` state are shared. A conditional write succeeds only if the object is still in the state the writer read. So two servers can never overwrite each other's change.
- **One server deletes.** Only the `GC` leader deletes blobs, and a pool has one leader at a time.

### What stays in Keeper {#keeper}

`CAS` itself does not use `Keeper`. Refs, leases, the table catalog and the `GC` state are objects in the bucket.

`ReplicatedMergeTree` still uses `Keeper`, exactly as on any other disk: for its replication log and the set of parts of each replica. A replicated table on `CAS` needs the same `Keeper` setup as anywhere else.

For developers: [mounts and leases](/antalya/cas/architecture/mounts-and-leases), [storage layout](/antalya/cas/architecture/storage-layout).

## What happens on each operation {#operations}

### Insert {#insert}

```mermaid
sequenceDiagram
    participant S as Server
    participant P as Pool prefix in the bucket
    S->>S: Write the part files to local scratch and hash the blob files
    S->>P: PUT the manifest
    S->>P: PUT a ref log record, the precommit
    loop each blob file
        S->>P: HEAD the blob
        alt blob is absent
            S->>P: PUT the blob
        else blob exists
            S->>P: GET the deletion intent key
            alt intent found, GC marked the blob
                S->>P: PUT the blob again
            else no intent
                S->>S: Reuse the blob, send no bytes
            end
        end
    end
    S->>P: PUT a ref log record, the promote
    S->>P: PUT a ref log record, the rename to the final part name
```

1. The server builds the part as usual. Blob files go to local scratch space first (`cas_scratch_path`). The server hashes each blob file.
2. It writes the manifest (one `PUT`).
3. It writes a **precommit** record to the ref log (one `PUT`). The precommit tells `GC` that the blobs of this manifest are in use, even before the part is visible.
4. For each blob file, it sends a `HEAD` for the blob.
   - Blob absent: one `PUT`.
   - Blob exists: one `GET` of its deletion intent. With no intent, the server reuses the blob and sends no bytes. If the intent exists, `GC` marked the blob, so the server uploads it again (one more `PUT`).
5. It writes the **promote** record (one `PUT`). Now the part exists.
6. It renames the part from its temporary name to its final name: one more ref log record.

So an insert of a part with `n` blob files sends about `4 + 2n` requests, whether its blobs are new or reused. A reused blob sends no file bytes. A very large blob may take several requests (multipart upload).

If the server cannot tell whether step 5 reached the store, the insert fails with `outcome is unknown`. The part may still appear. See [`CAS` commit errors](/antalya/cas/operations/troubleshooting#cas-commit-errors).

### Merge and mutation {#merge}

1. A merge reads the source parts from the pool, or from a [`cache` disk](/antalya/cas/deployment#caches) if the table has one.
2. It writes the new part like an insert. Merged files usually differ from the source files, so they become new blobs.
3. The source parts stay until `old_parts_lifetime` (8 min, 480 s, by default) has passed. Then the server removes each one with one ref log record.
4. A later `GC` round deletes the blobs that no part uses any more.

A mutation that changes some columns writes new blobs only for the changed files. Unchanged files reuse the blobs of the source part. The server does not read or upload them.

On `ReplicatedMergeTree`, each replica that runs a merge itself writes its own merged part. Its byte-equal files reuse existing blobs. To let one replica merge and the others fetch, set [`execute_merges_on_single_replica_time_threshold`](/reference/settings/merge-tree-settings/other#execute_merges_on_single_replica_time_threshold).

### `DROP`, `DETACH` and TTL delete {#drop-detach}

| Operation | What happens in the pool | When space returns |
|---|---|---|
| `DROP TABLE` | After the drop delay (or at once with `SYNC`), all refs are removed in one ref log record. Nothing is deleted yet | After later `GC` rounds |
| `DROP PARTITION`, `DROP PART` | Each part is removed with one ref log record | After later `GC` rounds |
| `DETACH PART` | The ref moves to the name `detached/<part>`. Blobs stay in use | Only after `DROP DETACHED PART` and later `GC` rounds |
| `DETACH TABLE` | Nothing changes in the pool. The refs stay | Never, while the table is detached |
| TTL delete | A TTL merge writes a new part without the expired rows. A part whose rows have all expired is removed like an outdated part | After the old part is removed and later `GC` rounds |

The drop delay of an `Atomic` database is `database_atomic_delay_before_drop_table_sec`, 8 min (480 s) by default. After it, the server marks the table `Removing` in the catalog, and `GC` deletes the table's objects. A blob that another part, table or server still uses is never deleted.

### Replica fetch {#replica-fetch}

When two replicas of a `ReplicatedMergeTree` table use disks on the same pool, a fetch normally moves no blob bytes. This is a **relink fetch**:

1. The receiver asks the sender for the part and says which pools it uses.
2. The sender sees that both are on the same pool. It sends the manifest, with its small files, instead of the file bytes.
3. The receiver writes its own manifest and a precommit. It reuses the blobs that the manifest names.
4. The receiver asks the sender to confirm that the part still exists, and then writes the promote record.

If the confirm fails, the fetch fails and the replication queue retries it. If a relink is not possible, the receiver fetches the bytes as usual. On arrival the files are hashed, so existing blobs are still reused.

Replicas on different pools fetch bytes, as on any other disk.

### Server restart {#restart}

Start the server with the same `cas_server_root_id` and the same `uuid` file as before.

1. **Clean shutdown.** The server writes a farewell into its mount lease object. At the next start, it claims the mount lease at once.
2. **Hard kill.** No farewell is written. At the next start, the server waits until its old lease has ended. With the defaults, this is under a minute. If the `GC` leader has already fenced the mount lease (see [a server that dies](#server-dies)), there is no wait. Details: [restart wait](/antalya/cas/operations/health#restart-wait).
3. **After the claim.** The server starts a new lease. It reads the refs of each table from the ref log when the table is first used. No data is copied.

### A server that dies {#server-dies}

1. Its lease stops renewing. About 60 s after its last renewal (with the defaults), `system.cas_pool_members` shows its row as `Expired`.
2. The `GC` leader checks the lease in each round. When the lease has stayed unchanged for the lease time plus 5 % plus one renewal period (52 s with the defaults), the leader **fences** it. With 60 s rounds, this is usually one to two minutes after the server died; a long round delays it. The row then shows `Fenced`, sometimes without `Expired` before it. A fenced server can never write again under its old lease.
3. The other servers keep working. The dead server's refs stay, so its data stays in the pool.
4. If the server comes back with its id and `uuid` file, it claims its mount lease again and continues.
5. If it never comes back, remove it with `SYSTEM CAS DROP POOL MEMBER`. This drops its tables from the pool. Blobs that other servers use stay. Until then, the dead server's data keeps using space. Signs: [a server is gone](/antalya/cas/operations/health#member-gone). Procedure: [remove a dead server](/antalya/cas/operations/servers#remove-dead).

For developers: [part lifecycle](/antalya/cas/architecture/part-lifecycle), [replication](/antalya/cas/architecture/replication), [mounts and leases](/antalya/cas/architecture/mounts-and-leases#mount-lifecycle).

## Garbage collection {#garbage-collection}

**`GC`** (garbage collection) deletes the blobs and manifests that no ref reaches. It is the only part of `CAS` that deletes blobs.

**Who runs it.** Every writable server with `cas_gc_enabled` on (the default) runs a `GC` round every 60 s (`cas_gc_interval_sec`). Only one server, the **`GC` leader**, does the work. The others check the leader and stop. The leader holds a lease inside `gc/state`. If the leader stops, another server takes over when the leader's lease and heartbeat stay unchanged between two of its own rounds.

**What a round does.** In rough order:

1. It takes or renews the `GC` lease, and fences the mount leases of dead servers.
2. It reads the new ref log records of every table: which parts were added and removed. This step is the **fold**. A round that finds too few changes and no delete that is due skips the fold, and its status is `TooFewChanges`.
3. It finds blobs that no manifest names any more, and marks them **condemned**: it writes a **deletion intent** for each.
4. It deletes the blobs that were condemned in an earlier round and are still unused.
5. It deletes manifests of removed parts, old ref log records, and tables in `Removing` state.

**Why space does not return at once.** A blob is deleted at least one round after it was condemned. This gives a writer that is reusing the blob time to show it is in use. Space returns after the sum of these waits:

- the delay before the part or table is removed (`old_parts_lifetime` for merges, the `Atomic` drop delay for `DROP TABLE`);
- one round that condemns the blob;
- at least one more round that deletes it.

With the defaults, expect the 8 min (480 s) delay plus a few minutes of rounds. See [when space returns](/antalya/cas/operations/capacity#space-returns).

**What "condemned" means for you.** A condemned blob is on its way out. If a new insert writes the same content, the server sees the deletion intent and uploads the blob again. It never brings a condemned blob back by copying it. `system.cas_gc` shows the deletion queue in `blobs_condemned` and `blobs_condemned_stored_bytes`. A value that only grows means the queue is stuck.

**When space never returns:**

- `GC` is stopped on every server that can lead. Fix: `SYSTEM CAS GC START <disk>`, or set `cas_gc_enabled` back to `true` and restart.
- A `FREEZE` snapshot still uses the blobs. Fix: `SYSTEM UNFREEZE`.
- A dead server was never removed from the pool. Fix: `SYSTEM CAS DROP POOL MEMBER`.
- The bucket has soft delete: `GC` deletes the object, but the store keeps it until its retention ends. Fix: turn soft delete off for the prefix.

Checks: [one server leads `GC`](/antalya/cas/operations/health#check-gc-leader), [garbage does not pile up](/antalya/cas/operations/health#check-garbage), [`GC` does not run](/antalya/cas/operations/health#gc-not-running).

For developers: [garbage collection](/antalya/cas/architecture/garbage-collection), [condemnation and deletion](/antalya/cas/architecture/garbage-collection#condemn-delete).

## Rules for the pool prefix {#assumptions}

`CAS` assumes that it alone controls the pool prefix. It cannot detect or repair a change made outside it.

- **Nobody else writes or deletes under the pool prefix.** No script, sync job, second pool or person. Pool prefixes must not overlap. Do not copy the prefix object by object as a backup: use `BACKUP`.
- **No lifecycle rule** on the prefix, except `AbortIncompleteMultipartUpload`. **No versioning, Object Lock, retention or soft delete.**
- **No second server with the same server id**, and no clone of a running server's data directory.

The full list, with the store settings to check, is on [bucket requirements](/antalya/cas/bucket-requirements#must-not).

What `CAS` does not do:

- It does not encrypt. Use encryption in the bucket.
- It does not use zero-copy replication on a `CAS` disk. Relink fetch does that job. Other disks can still use zero-copy.
- It does not share equal rows, only equal files.

## Next {#next}

- Prepare the bucket: [bucket requirements](/antalya/cas/bucket-requirements).
- Build a working tier with two servers: [two servers, one bucket](/antalya/cas/two-servers).
- Size the pool and its cost: [capacity and cost](/antalya/cas/operations/capacity).

## Glossary {#glossary}

Terms are in alphabetical order. "See also" names terms that are often confused with this one.

| Term | Meaning | See also |
|---|---|---|
| Blob | One part file stored as one object. Its name is the hash of the content. Stored once per pool and hash algorithm | Manifest names blobs. A blob is shared by every part that has the same file |
| Blob header | 256 bytes in front of the file bytes in every blob | Blob |
| Bucket | An object store bucket. It can hold several pools | Pool prefix. A bucket can hold several pool prefixes; one prefix is one pool |
| Candidate, pending, standing | The states of a condemned blob inside `GC`: intent not yet confirmed, intent written and body still there, body deleted and intent still there | Condemned. Deletion intent |
| Catalog | The list of tables in the pool, with the state of each: `Creating`, `Live`, `Removing`. Object `cas/ref_catalog` | Namespace: one catalog row per namespace |
| Condemned | A blob that no part uses and that `GC` marked for deletion with a deletion intent. Deleted in a later round | Deletion intent. Garbage |
| Conditional write | A write that succeeds only if the object is absent, or is still in the state the writer read. `CAS` needs it from the store | Not "compare-and-swap": `CAS` is the product name only |
| Deletion intent | A small object under `blob-intents/` that `GC` writes before it deletes a blob | Condemned. A writer that sees it uploads the blob again |
| Farewell | What a server writes into its mount lease object at a clean shutdown. A new start can then claim the mount lease at once | Mount lease. `Terminated` state |
| Fence, fenced | The `GC` leader marks the lease of a dead server as revoked. That server can never write under the old lease | Mount lease. `Fenced` state in `system.cas_pool_members` |
| Fold | The step of a `GC` round that reads new ref log records and updates which blobs are in use | `GC` round: a round may skip the fold (`TooFewChanges`) |
| Garbage | Blobs and manifests that no ref reaches, before `GC` deletes them | Condemned: garbage that `GC` already found |
| `GC` | Garbage collection: the process that deletes unused blobs, manifests and old ref log records | `GC` leader, `GC` round |
| `GC` leader | The one server of a pool that does the `GC` work. It holds the `GC` lease in `gc/state` | Mount lease: a different lease. `is_leader` in `system.cas_gc` |
| `GC` round | One run of `GC`, every `cas_gc_interval_sec` seconds on each server. Only the leader's round does work | Fold: one step of a round |
| Hash algorithm | The hash that names blobs, set by `cas_blob_hash` when the pool is created: `cityhash128` (default), `xxh3-128` or `sha256`. In object keys these are `ch128`, `xxh3` and `sha256` | Blob. A pool can admit more than one: see [choosing the hash](/antalya/cas/configuration#choosing-blob-hash) |
| Inline file | A small file (up to 1 MiB) stored inside the manifest, not as a blob | Manifest |
| Manifest | The file list of one part version. It names a blob for each blob file and holds the other files | Ref points to a manifest. Blob |
| Member removal | Dropping a server's tables from the pool with `SYSTEM CAS DROP POOL MEMBER`. The member then shows `Retired` | Pool member. Other pages say "decommission" |
| Mount | A server opening the pool for writing: it claims and starts its mount lease | Server id: the name of the mount lease object. A read-only disk does not mount |
| Mount lease | A time-limited right of one server to write to the pool. Renewed every 10 s, valid 40 s. Object `gc/server-roots/<server id>/mount`, the mount lease object | `GC` lease: a different lease. Fence |
| Namespace | The refs of one table on one server. Its name starts with the server id. Two replicas of one table have two namespaces | Catalog. Ref log |
| Orphan manifest | A manifest that no ref log record names, left by a write that stopped early. `GC` deletes it later | Manifest |
| `Packed` part | A part stored as one archive file, `data.packed`, which becomes one blob. Off by default (`cas_allow_packed_parts`) | Blob |
| Pool | All `CAS` objects under one pool prefix. Servers that share a pool share blobs | Pool prefix: where the pool lives. Pool member |
| Pool format generation | The version of the object formats of a pool | An upgrade can require a conversion of the pool: see [upgrade](/antalya/cas/operations/upgrade) |
| Pool id | The unique id of a pool, in `_pool_meta`. A relink fetch needs the same pool id on both replicas | Pool |
| Pool member | A server id that has a mount lease object in the pool. Listed in `system.cas_pool_members` | Server id. Removed with `SYSTEM CAS DROP POOL MEMBER` |
| Pool prefix | The path in the bucket where a pool lives: the path of the disk's `endpoint` | Bucket. Prefixes of two pools must not overlap |
| Precommit | A ref log record that reserves a part name for a manifest before its blobs are written. It keeps the blobs safe from `GC` | Promote |
| Promote | The ref log record that makes a part visible. Written after all blobs exist | Precommit |
| Ref | A pointer from a part name to its manifest | Ref log. Manifest |
| Ref log | The log of ref changes of one namespace. Each record is a new object, never changed | Ref. Namespace |
| Rejoin | A server starts again under a server id that was removed from the pool. It comes back empty | Member removal |
| Relink fetch | A replica fetch between two servers on the same pool. The manifest moves, the blob bytes do not | Pool id |
| Scratch path | Local folder (`cas_scratch_path`) for part files before upload | Staging: with `cas_staging_backend = s3`, upload scratch in the bucket |
| Server id | The name of a server in the pool, set by `cas_server_root_id`. Unique per pool, never changed | Mount. Pool member. Column `server_root_id` in `system.cas_pool_members`. Also called "server root" in developer pages |
| Token dialect | How the store marks object versions for conditional writes: `etag`, `generation` or `emulated`. One per pool | Conditional write |
| Tombstone | A record that closes the writes of an earlier writer epoch in a ref log. A removed member's `owner` object has one too | Ref log. Member removal |
| Wedged namespace | A table whose last ref log write has an unknown result. Its writes fail with a retryable error until the server resolves it. Developer pages call its ref log a "lane" | Ref log. Shown in `system.cas_disks` |
| Write reserve | The lease time a server must have left to start a write: two [attempt envelopes](/antalya/cas/configuration#lease-quantities) plus `cas_lease_safety_margin_ms`. An envelope is `cas_attempt_timeout_ms` plus twice the connect cap. Shown as `write_reserve_ms` in the server log | Mount lease. Below it, writes pause |
| Writer epoch | A counter that grows each time a server mounts. It orders the writes of one server id | Mount |
