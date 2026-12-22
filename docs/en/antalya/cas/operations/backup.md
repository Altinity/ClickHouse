---
description: 'Back up and restore a table on a content-addressed disk with BACKUP and RESTORE: destinations, how the bytes move, how to verify a backup, FREEZE and UNFREEZE, and the limits.'
sidebar_label: 'Backup'
sidebar_position: 3
slug: /antalya/cas/operations/backup
title: 'CAS Operations: Backup and Restore'
doc_type: 'guide'
---

# Backup and restore {#backup}

`BACKUP` and `RESTORE` work for a table on a content-addressed (`CAS`) disk. A backup is a copy of the table's files. It holds no pool objects, and it restores onto a disk of any type. [`FREEZE`](#freeze) keeps a snapshot on the same disks, so it is not a backup.

| I want to | Go to |
|---|---|
| Take a backup | [Take a backup](#take) |
| Know how the bytes move, and what it costs | [Where the bytes go](#copy-path) |
| Restore a table | [Restore](#restore) |
| Prove that a backup is good | [Verify a backup](#verify) |
| Snapshot with `FREEZE` (not a backup) | [`FREEZE`](#freeze) |
| A statement is rejected | [Limitations](#limitations) |

## Take a backup {#take}

**Replicated table: run `SYSTEM SYNC REPLICA <table>` first, on the server where you run `BACKUP`.**

```sql
BACKUP TABLE t TO S3('https://bucket.s3.amazonaws.com/backups/b1', 'key', 'secret'); -- change: URL, key, secret
```

Check with the `id` that `BACKUP` returned: `status` must be `BACKUP_CREATED`.

```sql
SELECT name, status, error FROM system.backups WHERE id = '<returned id>';
```

- **Destination:** `S3`, `Disk`, `File` or an archive. A `CAS` disk is rejected ([limitations](#limitations)).
- **Database:** `Atomic`. The `Ordinary` engine fails with `SUPPORT_IS_DISABLED`: its backup pins files with hard links, which object storage lacks.
- **Replicated table:** `BACKUP` without `ON CLUSTER` reads the parts of the replica where it runs.
- **Size:** the backup holds the logical files, not the pool objects. Within one backup, files with the same size and checksum are stored once (`deduplicate_files`, on by default). An incremental backup (`base_backup`) takes unchanged files from its base. Plan the destination for the full table size.
- **Restart:** a server restart ends a running backup. It leaves nothing in the pool. Start it again.

## Where the bytes go {#copy-path}

| Destination | How the files are copied |
|---|---|
| `S3(...)` on another endpoint, `File`, an archive | Read through the `CAS` read path, written by the server. Pool sharing is lost |
| `S3(...)` on the same endpoint as the pool (the bucket can differ) | A blob larger than 5 MiB is copied inside `S3` with `UploadPartCopy`, with no bytes through the server. Smaller blobs and the files inside manifests go through the server |
| `Disk(...)`, also an `s3` disk on the same endpoint | Always through the server. `allow_s3_native_copy` and `s3_allow_multipart_copy` have no effect |

A blob object has a header and a payload. The copy reads only the payload range. `S3` accepts a byte range in `UploadPartCopy` only from a source object larger than 5 MiB, and answers `InvalidRequest` otherwise. The limit counts the whole blob object, header included, and no setting lowers it. In a table with small parts most blobs are below the limit.

The copy inside `S3` runs with the credentials of the pool disk: they must read the pool and write the backup destination (multipart upload). The server copies through itself instead, and takes the full transfer, in four cases:

- the blob is 5 MiB or smaller;
- the query sets `s3_allow_multipart_copy = 0`;
- the store is recognized as `GCS`, which has no `UploadPartCopy`;
- the store answers `AccessDenied`.

A store that refuses `UploadPartCopy` with another error fails the `BACKUP`: see [limitations](#limitations). To turn the copy inside `S3` off:

```sql
BACKUP TABLE t TO S3('https://bucket.s3.amazonaws.com/backups/b1', 'key', 'secret') SETTINGS allow_s3_native_copy = 0;
```

## Restore {#restore}

**A replicated table restored under a new name fails with `REPLICA_ALREADY_EXISTS` when its Keeper path and replica name are still in use, usually by the original.**

```sql
RESTORE TABLE t AS t_restored FROM S3('https://bucket.s3.amazonaws.com/backups/b1', 'key', 'secret'); -- change: URL, key, secret
```

To bring back a dropped table under its own name, drop it with `SYNC` on every replica (or wait until the drops finish), then restore without `AS`:

```sql
RESTORE TABLE t FROM S3('https://bucket.s3.amazonaws.com/backups/b1', 'key', 'secret'); -- change: URL, key, secret
```

- **One part, one commit.** Each part is published as one manifest and one ref, or not at all. A half-restored part never shows in the pool.
- **The policy comes from the backup.** The restored table has the storage policy of the backed-up definition. Parts land on the volume that policy picks for a new part, usually the first. Move them with `MOVE PARTITION`: [move data](/antalya/cas/operations/migration#move-partition).
- **Restore onto `CAS` never copies inside `S3`.** Only the `CAS` write path builds the manifest and the blobs. Files are read from the backup and written by the server. Content that the pool already holds is normally not uploaded again: it hashes to the existing blob.
- **A replicated table under a new name** fails when its Keeper path and replica name resolve to those of an existing table. Compare with `zookeeper_path` and `replica_name` of the original in `system.replicas`.

## Verify a backup {#verify}

A backup is good when a restore returns the same data.

**Replicated table:** do this check on a server with its own Keeper, else the restore can fail with `REPLICA_ALREADY_EXISTS` ([restore](#restore)).

**Use a table that does not change during the check.** An insert, a mutation, a TTL delete or a merge that removes rows changes the numbers.

1. Take the check numbers of the table:

   ```sql
   SELECT count(), sum(cityHash64(*)) AS checksum FROM bk;
   ```

   ```text
      ┌─count()─┬─────────────checksum─┐
   1. │   30000 │ 17668479062343566982 │
      └─────────┴──────────────────────┘
   ```

2. Take the backup:

   ```sql
   BACKUP TABLE bk TO S3('https://bucket.s3.amazonaws.com/backups/b2', 'key', 'secret'); -- change: URL, key, secret
   ```

   ```text
      ┌─id───────────────────────────────────┬─status─────────┐
   1. │ 3f4cbdf7-7841-4efe-b411-09aca6d97f7a │ BACKUP_CREATED │
      └──────────────────────────────────────┴────────────────┘
   ```

3. Check that the backup ended. `status` must be `BACKUP_CREATED`; otherwise `error` says why:

   ```sql
   SELECT name, status, error FROM system.backups WHERE id = '3f4cbdf7-7841-4efe-b411-09aca6d97f7a'; -- change: the id of step 2
   ```

4. Restore under a new name. `status` must be `RESTORED`:

   ```sql
   RESTORE TABLE bk AS bk_restored FROM S3('https://bucket.s3.amazonaws.com/backups/b2', 'key', 'secret'); -- change: URL, key, secret
   ```

   ```text
      ┌─id───────────────────────────────────┬─status───┐
   1. │ 26d938d6-ddd5-456a-9ec5-25c3fda3217a │ RESTORED │
      └──────────────────────────────────────┴──────────┘
   ```

5. Take the check numbers of the restored table. They must equal those of step 1:

   ```sql
   SELECT count(), sum(cityHash64(*)) AS checksum FROM bk_restored;
   ```

   ```text
      ┌─count()─┬─────────────checksum─┐
   1. │   30000 │ 17668479062343566982 │
      └─────────┴──────────────────────┘
   ```

6. Drop the scratch table: `DROP TABLE bk_restored`.

## `FREEZE` {#freeze}

`ALTER TABLE ... FREEZE WITH NAME '<name>'` snapshots each part on its own disk. A part on a local disk stays on that disk. The parts on `CAS` go to a shadow namespace of the pool. `GC` treats it as a root, so `DROP PARTITION` and `DROP TABLE` leave the blobs in the bucket until the snapshot is gone. `FREEZE` is not a backup: it has no SQL metadata, no commit marker and no restore statement, and it lives until you remove it.

```sql
ALTER TABLE fz FREEZE WITH NAME 'f1'; -- change: table, a name not used before
```

- **Use a new name for each `FREEZE`.** A repeated name succeeds on `CAS`. A part with the same name that holds other files at the second `FREEZE` then lists the files of both versions. Keep a list of your names.
- **Remove a snapshot with `SYSTEM UNFREEZE`, on every server where you ran `FREEZE`.** It removes the snapshots of all tables under that name, on every writable disk of that server. It needs `enable_system_unfreeze` set to `true` in the server configuration. Without it the statement fails with `SUPPORT_IS_DISABLED`.

```sql
SYSTEM UNFREEZE WITH NAME 'f1';
```

- **Space returns after `UNFREEZE` and later `GC` rounds.** The blobs of a dropped table stay in the bucket while its snapshot exists. See [when space returns](/antalya/cas/operations/capacity#space-returns).

## Limitations {#limitations}

| Limit | What you see | Do |
|---|---|---|
| A `CAS` disk as destination, or any disk-level write of a part file outside a part transaction | `NOT_IMPLEMENTED`: `Autocommit writes are not supported for content part files on a content-addressed disk`. A backup mirrors a table's data directory, so its files count as part files. Small files in the manifest, such as `checksums.txt`, are accepted | Back up to `S3`, `File` or another disk |
| `Ordinary` database | `SUPPORT_IS_DISABLED` | Use `Atomic` |
| Pool sharing in the backup | Its size follows the logical files, less `deduplicate_files` and the incremental base | Size the destination |
| `FREEZE` as a backup | A snapshot inside the pool, not an independent copy | Use `BACKUP` |
| A blob of 5 MiB or smaller, `GCS`, `s3_allow_multipart_copy = 0`, `AccessDenied` | The copy goes through the server | Plan for the full transfer |
| The store refuses `UploadPartCopy` with an error other than `AccessDenied` | The `BACKUP` fails | Add `SETTINGS s3_allow_multipart_copy = 0` to the `BACKUP` |

Next: [health checks](/antalya/cas/operations/health). All pages: [overview](/antalya/cas).
