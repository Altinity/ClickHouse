---
description: 'Fetch by relink between two replicas sharing a pool: the gates in order, what actually seals commit-before-release, and detach/attach/drop.'
sidebar_label: 'Replication'
sidebar_position: 7
slug: /antalya/cas/architecture/replication
title: 'CAS Architecture — Replication'
doc_type: 'reference'
---

# CAS architecture — replication {#replication}

:::note
This page is for developers of CAS. To run CAS you do not need it. Start at the [overview](/antalya/cas).
:::

When two `ReplicatedMergeTree` replicas share a `CAS` pool, a relink fetch moves **no blob bytes**: the
receiver already reads the same blobs as the sender. The sender sends the part manifest, which includes the
small inline files, and the receiver sends a confirm request before it promotes. A fetch that does not relink
transfers the blobs as bytes. The code calls the relink fetch "fetch by relink"; it is a three-phase
handshake on top of the ordinary interserver part-fetch protocol (`Storages/MergeTree/DataPartsExchange.cpp`).

This page covers the handshake, the gates that decide whether it fires, what makes it safe against a
concurrent `GC` round, and how detach, attach and drop reduce to the same primitives. The writer owns table
semantics and part publication ([part lifecycle](/antalya/cas/architecture/part-lifecycle)). `GC` owns
ref-log folding and physical cleanup ([garbage collection](/antalya/cas/architecture/garbage-collection)).
Replication traffic never reads `gc/state` and never waits for a `GC` round.

## The handshake {#handshake}

Only two of the three phases are round trips to the sender — the offer and the confirm. The
publish and the promote are the receiver's own writes to the pool. The receiver adopts the blobs of the
offered manifest by *evidence*: the durable source manifest proves each blob
(`BlobDependencyProof::TrustedManifest`, see [backend primitives](/antalya/cas/architecture/backend#interface)), so it
sends no `HEAD` and reads no bytes.

```mermaid
sequenceDiagram
    autonumber
    participant R as Receiver
    participant Snd as Sender
    participant S3 as Shared pool

    R->>Snd: POST part, cas_pool_uuid = the advertised pools, cas_capabilities = relink_confirm
    Note over R: the capability is a promise to confirm before promoting
    Snd->>Snd: same disk pool uuid? identity, never endpoint plus prefix
    Snd->>S3: resolve the offer once -- manifest bytes and confirm token from the SAME view
    Snd-->>R: cookies cas_relink = part_manifest_v2, cas_source_token = ..., cas_pool_uuid = the matched pool -- body = manifest bytes
    Note over Snd: sender is fire-and-forget -- it releases the part here

    rect rgba(120,160,255,0.12)
    Note over R,S3: T1 -- publish, the plus-one lands first
    R->>S3: adopt entries by evidence, no HEAD, no bytes, stageManifest fresh receiver-local id, precommitAdd
    Note over R: the sender's ManifestRef, namespace and digest are ignored -- only entries are used
    end

    rect rgba(255,190,120,0.15)
    Note over R,Snd: T2 -- confirm
    R->>Snd: POST cas_confirm = token
    Snd->>Snd: confirmExactRef from memory, at most one mount-slot GET, never throws
    Snd-->>R: cookie cas_confirm_answer = yes or unproven
    end

    alt answer is yes
        R->>S3: T3 -- promote, ref published
    else anything else -- unproven, missing cookie, timeout, transport error
        R->>R: throw a locally generated NO_REPLICA_HAS_PART, retry later
        Note over R: never a byte re-request -- that would go back to the very source whose state is in doubt
    end
```

## The gates, in order {#relink-gates}

| # | Gate | What it enforces |
|---|---|---|
| 1 | Pool identity | The receiver advertises `cas_pool_uuid`: the pool uuid of the target disk when the fetch has one, otherwise the distinct pool uuids of the content-addressed disks of its storage policy that are not read-only, as one list. The sender offers relink only if its own disk's pool uuid is **in** it, and names that uuid in a `cas_pool_uuid` response cookie. Endpoint and prefix do not identify a pool; the minted pool uuid does |
| 2 | The `relink_confirm` capability | The receiver sends `cas_capabilities=relink_confirm` with the fetch. The sender offers a relink only to a receiver that promised to run the confirm round trip before promoting. The replication protocol version is upstream's and never selects a relink |
| 3 | One resolution for two outputs | The manifest bytes and the confirm token come from the **same** view. Two separate calls would allow a repoint in between and hand the receiver a token naming a manifest whose entries it never adopted |
| 4 | The receiver trusts nothing from the wire but the entry list | The sender's manifest id, namespace and payload digest are ignored; the target namespace and ref come from the receiver's own router, and manifest path hygiene is validated at decode |
| 5 | The confirm answers from memory and is fail-closed | A cold, evicted, unfenced or terminal mount answers `Unknown`, with no object-store request. `No` and `Unknown` both go on the wire as `unproven`, because the fence check is evaluated last, so a `No` cannot be distinguished from "cannot prove it right now". Before a `Yes`, the sender checks that it still owns its mount slot, and answers `Unknown` unless the check passes (details below the table) |
| 6 | Only the literal `yes` authorizes promotion | Everything else, a timeout included, is one outcome: throw `NO_REPLICA_HAS_PART` (`did not prove it still holds the manifest`) and retry later. The queue logs it at `INFO` without a stack trace and keeps it on the entry in `system.replication_queue` |
| 7 | Promote outcomes are three-way | `Committed` proceeds. A **proven** not-committed state (the build was cancelled, or its mount was superseded before the append) falls back to a byte fetch. `Unresolved` **throws** `NO_REPLICA_HAS_PART`, because a fallback there could publish the part twice. A lost precommit owner or a ref conflict is detected inside the append, so it is `Unresolved` |

The slot check in gate 5 works like this:

- It reads the mount slot once, through mount admission, which uses the lease budget. It makes one CAS-engine attempt and the confirm never repeats it.
- A successor's claim, a GC fence-out or a release rewrites the slot first, so the read catches a takeover that the local fence has not seen yet.
- The answer is `Yes` only if the slot still holds a body this mount's own renewer wrote.
- A renewal that commits between the read and the check gives `Unknown` (`CASRelinkConfirmRefusedSlotMoved`), as does an absent slot or a pool with no renewer. A renewal that commits before the read gives `Yes`.
- A failed read counts `CASRelinkConfirmRefusedSlotUnreadable` and answers `Unknown`, so a confirm never throws at its caller.

Each cause of an `Unknown` answer has its own profile event (`src/Common/ProfileEvents.cpp`):

| Event | The sender answered `Unknown` because |
|---|---|
| `CASRelinkConfirmRefusedRefMutationInFlight` | a queued or in-flight ref-lane mutation names the asked-about ref or the whole namespace. Expected under write load |
| `CASRelinkConfirmRefusedLaneWedged` | the namespace's ref lane holds an unresolved append, until the next flush or a remount resolves it |
| `CASRelinkConfirmRefusedLaneBroken` | the ref lane is `NeedsRecovery`, `Closed` or `Faulted`, or `Writing` with nothing carved. Outside induced faults, a lane defect |
| `CASRelinkConfirmRefusedStateLockBusy` | the ref table's state lock was held; the confirm never waits for it |
| `CASRelinkConfirmRefusedMountCannotSpeak` | the mount cannot speak for the namespace: its ref table is unrecovered, its catalog life was invalidated, a remount superseded its runtime, or its fence is lost |
| `CASRelinkConfirmRefusedSlotMoved` | the ref ledger said yes, but the slot check above failed: absent, another holder, fenced, released, a renewal between read and check, a renewer replaced by a remount, or no renewer (a read-only mount) |
| `CASRelinkConfirmRefusedSlotUnreadable` | the ref ledger said yes, but the slot read failed: a request error, a refused admission, or an undecodable body |

The byte-fetch fallback is bounded. It re-invokes the fetch with relink disabled
(`allow_ca_relink = false`). The receiver then does not advertise its pool uuid, so the sender cannot offer a
relink, and the relink path cannot be entered twice for one fetch. Byte-fetched files are content-addressed
and deduplicated on arrival, so a fallback loses only the zero-byte move for that one fetch, not
deduplication.

## Where a relinked part lands {#relink-placement}

The offer decides the disk. Once the sender has named the pool, the receiver places the part on the
first disk of its storage policy that belongs to that pool, and reserves space there directly — ahead
of everything the policy would otherwise consult: volume order, JBOD balancing,
`max_data_part_size_bytes`, and `TTL ... TO DISK|VOLUME` move rules. A part that is already in the
pool never travels as bytes merely because the policy would have put it somewhere else.

A TTL rule is not ignored, it is deferred: the background mover sees a part that is not in its TTL
destination and moves it there afterwards. The bytes then travel once, as a read from the pool on the
receiver, and the sender is never loaded.

Two things do not bend to the offer. A disk the caller supplied (zero-copy `MOVE` re-fetching a shared
part onto the move's destination) is never overridden — a content-addressed disk cannot reach that path
at all, since it does not support zero-copy replication. And a read-only disk is never a candidate: its
pool is advertised only if some other disk of that pool in the policy is writable, and when none is, the
sender streams bytes and the ordinary placement applies.

A pool disk that is not live — its mount lease lost, its identity lost, or the storage shut down — is
still the target. The relink's own write gate refuses it and the fetch fails. The queue retries a
replication-queue fetch; a manual `FETCH PART` or `FETCH PARTITION` reports the error to the user. The part is
never quietly placed on another disk instead, with one content-addressed disk in the policy or several.

The byte-fetch fallback after a relink that failed for a mechanism reason re-requests the bytes on the same
pool disk, where they are content-addressed and deduplicated against the pool: the placement outlives the
relink. Mechanism reasons are a manifest that does not decode (`CORRUPTED_DATA`), an unrecognized
`cas_relink` cookie value, and a retryable refusal while staging (`ABORTED`, `NETWORK_ERROR`). A manifest of a
newer format version fails decode with `UNKNOWN_FORMAT_VERSION`; that error propagates and fails the fetch
instead of falling back (`ContentAddressedMetadataStorage.cpp`, the relink prepare).

The receiver takes the pool of a relink offer from the `cas_pool_uuid` response cookie
(`resolveOfferedCasPool`, `DataPartsExchangeCasRouting.cpp`):

| Cookie | Pool the receiver relinks onto |
|---|---|
| names one of the advertised pools | that pool |
| names a pool the receiver did not advertise | none: byte fetch |
| absent, one pool advertised | the single advertised pool |
| absent, several pools advertised | none: byte fetch |

## What actually seals "commit before release" {#relink-seal}

The receiver's `+1`, its precommit, is durable **before** the sender is asked anything. Any removal of the
sender's own ref is appended strictly after that `+1` is in the ref log. That order, T1 then T2 then T3, is
the whole seal.

A confirmed relink proves only that the source holds exactly this manifest at that moment. A relink also
races `GC` like any writer: between the sender's offer and the receiver's promote, `GC` may condemn a blob
that was live only through the sender's ref. The
[writer-versus-GC race](/antalya/cas/architecture/blob-protocol#writer-gc-race) makes that interleaving
safe: revival is by re-upload only, and the receiver's evidence-adopt is protected by its own durable
precommit, like any other writer's adopt.

When the source part is still a live, held `DataPartPtr` on the sender's own replica (a local,
same-process relink), ordinary part-lifetime rules also keep it pinned through the destination's commit.

## Detach, attach, drop {#detach-attach-drop}

A detached part is **not** a separate namespace. It is a ref in the table's own namespace with a `detached/`
prefix, and so is `moving/`. Only `FREEZE` uses a separate shadow namespace, still under the server id that
created it: `<server_root_id>/shadow/<backup>/…`. The ownership check therefore attributes it to exactly that
server id, under the same strict prefix rule as live content, and that server can confirm its exact refs.

`DETACH`, `ATTACH`, and merge-result renames transfer any staged files to the
destination name. A merge can discard a ref containing only temporary text-index
segments under the [part publication rules](/antalya/cas/architecture/part-lifecycle#protocol).
A committed base that must be kept is renamed within one table namespace by one ref-log `Move` record
(`moveRefExact`), when the destination name is free. The committed ref changes its name and keeps its
manifest, conditional on the manifest the caller resolved. Any other current binding is
`CAS_OWNERSHIP_CONFLICT`; a retried rename that finds the move already done is a no-op. For example, a move
to a free `detached/<part>` name keeps the original manifest and its blob references.

Across namespaces (`MOVE PARTITION TO TABLE`), or when the destination already exists from an earlier
attempt, `republishRef` publishes a manifest with equivalent entries under the destination ref: a **new**
manifest id, with the blobs untouched and adopted by evidence. Then it drops the source ref while that still
names the republished manifest. An existing destination is not overwritten: identical entries are reused,
and different entries throw.
