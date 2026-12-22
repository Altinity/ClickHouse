---
description: 'How a CAS server establishes identity, claims its mount slot, and holds a renewable lease that fences stale writers out of the pool.'
sidebar_label: 'Mounts and leases'
sidebar_position: 4
slug: /antalya/cas/architecture/mounts-and-leases
title: 'CAS Architecture — Mounts and Leases'
doc_type: 'reference'
---

# CAS architecture — mounts and leases {#mounts-and-leases}

:::note
This page is for developers of CAS. To run CAS you do not need it. Start at the [overview](/antalya/cas).
:::

This page covers server identity, the mount lease that fences writers, and the three control objects
of each server. No external coordinator is involved: there is no ZooKeeper or Keeper client in this
protocol. `MountLeaseRenewer` renews a lease object in the pool; it is not a Keeper client.

Names used here and their user terms:

| Code name | User term |
|---|---|
| `server_root_id` | server id (`cas_server_root_id`) |
| mount slot, `mount` object | mount lease (the object `gc/server-roots/<server id>/mount`) |
| owner life, `owner_life` | one tenure of a server id: it starts at the first claim and at each rejoin |
| decommission | member removal (`SYSTEM CAS DROP POOL MEMBER`) |
| `gc_fenced` | fenced |

## `cas_server_root_id` — the identity {#server-root-id}

Every content-addressed disk must be configured with an explicit `cas_server_root_id`. Omitting it is a
startup error. The id is validated and immutable. It is not derived from `ServerUUID`: two replicas can
regenerate the same `ServerUUID` from a wiped local state directory, and that must not silently take over
an existing identity.

`validateServerRootId` (`Pool/CasServerRoot.h`) fails closed with `BAD_ARGUMENTS`, with no sanitizing
fallback. The id must be non-empty, at most 255 bytes, contain no `/`, and be none of `.`, `..`,
`_files`, `_manifests`.

The id roots four subtrees and owns the catalog names at or below `<server_root_id>`:

| Subtree | Contents |
|---|---|
| `gc/server-roots/<server_root_id>/` | `owner`, `epoch`, `mount`: the three control objects below |
| `roots/<server_root_id>/` | loose mountpoint objects, with no namespace or catalog association |
| `cas/manifests/<server_root_id>/` | part manifests |
| `staging/<server_root_id>/` | S3-staging debris. Outside every GC `LIST`; reclaimed by this server's next writable start with `cas_staging_backend = s3` and by `SYSTEM CAS DROP POOL MEMBER` |

`blobs/` is not under the server id. Content is pool-global, which is what makes cross-server
deduplication work. Ref and namespace keys are opaque and do not embed the server id either.

Each replica that shares a pool must use its own `cas_server_root_id`.

The `/` rule holds also for an id that already owns its owner object. Member removal and the staging sweep
select a member's objects by key prefix, so a member `a/b` would be drained by a removal of `a`. A server
whose id contains `/` refuses to open the disk; the operator procedure is
[fix a server id that contains `/`](/antalya/cas/operations/servers#id-with-slash).

## The owner claim {#owner-claim}

`claimOwnerOrThrow` binds `server_root_id` to one `server_uuid` per owner life. The owner object is never
deleted. Member removal tombstones it in place. A server start over a verified, drained retirement takes it
over at the next life ([rejoin](#rejoin)).

| Observed at `gc/server-roots/<server_root_id>/owner` | Action |
|---|---|
| present, same `server_uuid`, not tombstoned | proceed |
| present, `retired_at_ms` set, `retirement_verified` | a server start rejoins when its preconditions hold ([below](#rejoin)); a self-remount stops in `IdentityLost`; the member-removal admin accepts its victim's tombstone |
| present, `retired_at_ms` set, not verified | `CORRUPTED_DATA` for a server start: the removal is not finished; a self-remount stops in `IdentityLost`; the member-removal admin accepts it |
| present, different `server_uuid`, not tombstoned | `CORRUPTED_DATA`. The message names the regenerated-uuid-file cause and, for a dead owner, `SYSTEM CAS DROP POOL MEMBER` |
| absent, subtree provably empty | conditional create of the owner (the claim) |
| absent, subtree non-empty | `CORRUPTED_DATA`: identity lost over existing data |
| lost the create race | re-read; an equal uuid proceeds, anything else is `CORRUPTED_DATA` |

The owner carries `owner_life`. Every owner write sets it to the read value + 1 with `If-Match`. So two
owner writes never repeat their bytes, and a delayed `If-Match` against an older incarnation cannot land.

A process records the life it started under. After every mount claim (start, self-remount, member removal)
`recheckOwnerAfterClaim` reads the owner once more. It requires its own `server_uuid` and that life.
Otherwise it fences its own mount body and fails, so a successor does not wait out the refused lease.

A self-remount also reads the owner before it claims (`remountOwnerRefusal`). A different `server_uuid`,
a retirement or another life moves the pool to `IdentityLost`, at the latest on the next attempt, instead of
retrying. The retirement is checked on its own: a tombstone without `owner_life`
reads as life 0. `retirement_verified` marks a removal whose claim, tombstone and farewell all held.

"Provably empty" needs two facts: an authoritative decoded catalog names no namespace owned by
`server_root_id`, and a one-key `LIST` probe finds nothing under `cas/manifests/<server_root_id>/` or
`roots/<server_root_id>/` (`serverRootLeftover`, `Pool/CasServerRoot.cpp`).

Two failure modes this closes:

- **A second server with a different `server_uuid`** is refused at this gate, whatever the lease says. It
  takes over only by a rejoin, after the id's removal is verified and drained.
- **A live twin with the same uuid** (two processes that share one uuid file and one server id) is caught
  separately, by the mount claim's token-stability observation. It aborts with an operator-facing message
  instead of corrupting the pool. This is the behaviour with `cas_unsafe_remount_no_delay` off; see
  [reclaim without observation](#unsafe-remount) for the setting.

### Rejoin at start {#rejoin}

A server whose `server_root_id` was removed from the pool rejoins on its next start, with the same or a new
`server_uuid`. There is no command. It comes back empty: the removal deleted the data of the previous life.

`claimOwnerOrThrow` rejoins only from `Pool::open`, never from a self-remount, and only when all hold:

1. The process has a non-zero `server_uuid`. `clickhouse disks` without a uuid file never rejoins and is refused.
2. `epoch` and `mount` exist. This is checked first: a retired id can lack both.
3. The owner carries `retirement_verified`.
4. The slot body is terminal: a clean farewell or `gc_fenced`.
5. The subtree is empty, after the old life's access-probe key `roots/<server_root_id>/clickhouse_access_check_<uuid>` is deleted.

Then a new `server_uuid` first rewrites the terminal `mount` body under its own uuid. The owner becomes
`{server_uuid, owner_life + 1}` by `If-Match`. A lost `If-Match` re-reads the owner and decides again. The
kept counter gives the new life an epoch above every earlier one.

Each of the two writes emits a `MountClaim` row that names the rejoined `server_root_id`: reason
`MemberRejoined` for the mount rewrite, `OwnerRetired` for the owner write. The server log warning names the
retired and new uuids and lives. A process of the old life that still runs stops in `IdentityLost` at its
next remount.

| Refusal, message contains | Code | Cause |
|---|---|---|
| `has no server uuid, so it does not rejoin it` | `CORRUPTED_DATA` | the process has no server uuid |
| `is retired but its epoch object is missing`, `... its mount object is missing` | `CORRUPTED_DATA` | the id was retired without these objects, or the object was deleted by hand |
| `the decommission is not finished` | `CORRUPTED_DATA` | the tombstone is not verified. `system.cas_pool_members` shows the id `Retired` with `is_retirement_verified = 0` once its slot is terminal |
| `is retired and its mount slot is held` | `ABORTED` | a removal run holds the slot, or the lease of a killed run or an interrupted restart has not lapsed and been fenced by GC |
| `is retired but data of its previous life remains` | `ABORTED` | the message names the first part left: catalog rows (the first five namespaces and their state), `cas/manifests/<server_root_id>/`, or an object under `roots/<server_root_id>/` |
| `kept changing during 4 rejoin attempts` | `ABORTED` | the owner or the slot changed under every rejoin attempt of this start |

Catalog rows and manifests of the old life are removed by GC over several rounds. An object under `roots/`
is not reclaimed by GC. What the operator does for each refusal is in the
[errors table of the servers page](/antalya/cas/operations/servers#errors).

## The mount lease {#mount-lease}

One object, `gc/server-roots/<server_root_id>/mount`, carries both the liveness lease and the build
watermark. There is no separate watermark object. `MountLease` fields (`Formats/CasServerRootFormats.h`):

| Field | Meaning |
|---|---|
| `server_uuid`, `writer_epoch` | the incarnation that holds the slot |
| `hostname`, `pid` | diagnostics |
| `started_at_ms`, `expires_at_ms` | writer-stamped wall-clock times; their difference is the lease the body declares |
| `seq` | renewal sequence; every write of the slot, a fence included, adds 1 |
| `min_active_build_sequence` | the build-watermark floor; `UINT64_MAX` marks a farewell |
| `gc_fenced` | set by the GC fence; terminal for this incarnation |
| `write_attempt_id` | identity of one holder-originated body, see below |
| `last_unclean_epoch` | see [the last unclean epoch](#last-unclean-epoch); absent in a body that lacks the field |

Renewal rules:

- **One logical renewal, one body.** Each holder-originated body has a fresh non-zero `write_attempt_id`.
  One logical renewal fixes one immutable tuple `(key, bytes, expected token, write_attempt_id)` before
  any I/O. Every physical retry repeats it byte for byte. A GC fence keeps the observed id; a reclaim or a
  successor body mints a new one.
- **Resolve before retry.** A transient or ambiguous conditional `PUT` is followed by one exact `GET`. One
  exception: an attempt whose transport error names a failed connection is first reissued after a flat
  pause, and is settled by the reissue's own 2xx or by the exact `GET` after its `412`. The renewer adopts
  a result only when the whole body, `write_attempt_id` included, equals its request. If the predecessor
  token is still current, another identical `PUT` follows after a pause. A same-pair twin, a GC-fenced
  body, a successor, a foreign holder or an absent body is never taken as this renewal.
- **Deadline from the start.** Renewal uses `CLOCK_BOOTTIME`, not `CLOCK_MONOTONIC`, so a VM resumed from
  suspend sees itself expired. A confirmed renewal sets the deadline to its own start plus the lease. A
  retry, a `GET`, a response timestamp or a wall-clock step never moves it.
- **Background renewal has no deadline.** It retries one body every 0.8–1.2 s, measured from the start of
  the previous attempt (`Retry::untilDefinitive`). It stops when the store answers about the slot, or on a
  stop, a remount park request, a lost fence, or a pool that leaves `Live`. A store refusal
  (`AccessDenied`, `MalformedXML`, …) sends the same body again one renewal period later.
- **Bounded renewals.** The startup re-anchor, the remount re-anchor and the background renewal of a pool
  opened for member removal end at the last confirmed lease minus the safety margin
  (`Retry::untilLeaseSafe`).
- **Cadence.** The runtime starts a logical renewal every `cas_mount_renew_period_ms` (default 10 s); the
  lease is `cas_mount_lease_ttl_ms` (default 40 s). The next beat is anchored at the committed body's
  pre-I/O `BOOTTIME` start. A slow recovery therefore triggers an immediate catch-up beat once the period
  has passed; it does not wait a full period after the response.
- **Per-write recheck.** Every durable write or delete captures the fence generation at admission. It
  rechecks it just before the object-store call and on every conditional retry. Reads are gated too: an
  ordinary store read starts only while more than one envelope plus the safety margin remain, and a
  streamed body is rechecked at every refill.
- **Request-budget admission.** `refAppendFenceOk` refuses to *start* a ref-log attempt unless
  `2 × envelope + safety_margin` fits inside the remaining lease: a write and its settling read. The
  refusal is `NETWORK_ERROR` (retry later), and nothing is sent. `BAD_ARGUMENTS` is raised only at open,
  when the configuration cannot satisfy the budget.

**Losing the lease is neither read-only mode nor a process abort.** `MountLeaseRenewer` is a synchronous
state machine over the durable slot. A committed result advances its token, sequence, confirmed `BOOTTIME`
deadline and cadence anchor. These end it in `RenewalTerminal`, after which it cannot mint another body or
write a farewell:

- a deterministic local failure;
- a confirmed conflict;
- for a bounded renewal, ambiguity left at its deadline.

Owner cancellation is `NotAttempted` and leaves a clean release possible when it comes before any request, or
between two calls of the background renewal after a refusal or after a read that found the slot unchanged.
Cancellation after a request of the current call was sent, or while the reads after a refused precondition
repeat, is terminal: that request may still land, or the slot may have moved.

**An expired lease is a pause.** While the store does not answer, writes stop being admitted once the
remaining lease cannot cover one write: `2 × envelope + safety_margin` before the deadline. From then on:

- `system.cas_disks` shows `state = 'WritesPaused'`, with a `state_detail` that says the remaining mount
  lease is too short for a write.
- The server logs one `WARNING`, at the next renewal attempt, that ends with the last renewal error:
  `CAS mount lease of '<server_root_id>' under writer_epoch <E> has too little time left for a write`.
- Nothing is remounted.
- Reads pause later, with the same retry-later answer: ordinary store reads one envelope plus the margin
  before the lease ends, reads of resident table refs at the margin.

A confirmed renewal resumes writes under the same `writer_epoch` only if its start plus the lease leaves more
than `2 × envelope + safety_margin`. A renewal confirmed later than that leaves writes paused, and the next
one starts at once. Such a late renewal stores an `expires_at_ms` already in the past. GC still does not fence
the slot for that: GC fences only a token it watched unchanged for its whole threshold. A clean shutdown
during a pause skips the farewell, which has no lease room left, and leaves the slot for GC to observe.

The times of these cutoffs with the defaults are in [lease timing](/antalya/cas/configuration#mount-lease-costs).

After the renewer call returns, `CasMountRuntime` consumes the result. A terminal result trips the local
fence: it latches `lost`, bumps the fence generation, moves the in-process runtime to `TransientNotLive`
and latches one self-remount generation. `system.cas_disks` then shows `WritesPaused`, with a
`state_detail` that says the server is remounting. A confirmed foreign, successor or same-pair conflict
stays a typed fail-closed error; it is never adopted.

A real fence costs only an epoch: the self-remount reclaims with a fresh one. It retries the whole chain
until it succeeds or reaches a terminal state, with a pause of 1 s that doubles up to 30 s
(`CasMountRuntime::remountLoop`). This is the general CAS posture: doubt about the source fails closed,
transport ambiguity is retried until a definitive answer, and writes are admitted only inside the last
confirmed lease.

### Renewal outcomes and the log {#renewal-outcomes}

A renewal that needed a retry, and every terminal renewal, writes one `MountLeaseRenew` row to
`system.cas_log`. A renewal that lands at the first attempt writes none.

| `status`, `reason` | What the renewer saw | Effect |
|---|---|---|
| `Ok`, `OutcomeReadBack` | an exact `GET` proved that an attempt landed | lease kept, same epoch |
| `Ok`, `AttemptRetried` | a later identical `PUT` landed, proven by its own 2xx | lease kept, same epoch |
| `Conflict`, `SlotFenced` | a GC-fenced body of this `server_uuid` | terminal; remount with a fresh epoch |
| `Conflict`, `SlotStateUncertain` | the same `(server_uuid, writer_epoch)` advanced past this renewal | terminal |
| `Conflict`, `HolderEpochNewer` | a newer epoch of this `server_uuid` | terminal |
| `Conflict`, `HolderForeign` | another `server_uuid` | terminal |
| `Conflict`, `ObjectAbsent` | no slot: the pool prefix was removed or renamed outside `CAS` | terminal |
| `Failed`, `LeaseDeadlineExceeded` | a bounded renewal reached the last confirmed lease minus the margin; counts `CASMountRenewalDeadlineExceeded` | terminal |
| `Failed`, `RequestDeadlineExceeded` | a bounded renewal ran out of its request window (`cas_request_window_ms`) first | terminal |
| `Failed`, `OutcomeUnresolved` | every attempt stayed ambiguous, or a refused precondition was read back as nothing | terminal |
| `Failed`, `ServerStopping` | shutdown cancelled the renewal after a request was sent | terminal; no farewell |
| `Failed`, `FenceLost` | another local loss, a remount park request or a terminal lifecycle closed admission | terminal |
| `Failed`, `ErrorPermanent` | a local failure, or for a bounded renewal a store refusal | terminal |

The mapping is `terminalVerdict` in `Pool/CasServerRoot.cpp`. A `Failed` row with an empty `reason` is a
conflict whose slot body does not decode, or a terminal path that assigned no class; its `error` says which.
The server log has the same split: `CAS mount renewal '<id>' recovered after N physical attempts` at `INFO`,
`CAS mount renewal '<id>' fenced after N physical attempts` at `WARNING`.

A lease loss counts `CASMountLeasesLost` once: only the transition out of `Live` counts it
(`CasMountRuntime::noteLeaseLost`). Each whole-chain remount attempt then writes one `MountRemount` row,
numbered by `remount_number`. A failed attempt counts `CASMountRemountsFailed`, and its `error` starts with
the step that failed (`owner_check`, `owner_claim`, `writer_epoch_allocate`, `mount_claim`, …). The chain is
retried from the start: no per-step progress is kept.

Log lines per renewal: each physical retry logs at `DEBUG`. A renewal that recovered after a retry logs one
`INFO` line; a terminal one logs one `WARNING`. A write pause adds its one `WARNING`, and each whole-chain
remount attempt logs one line. The operator view of the same rows is in
[lease renewals and remounts](/antalya/cas/operations/debugging#trace-renewal-remount).

### How others decide a holder is dead {#observation}

GC's view of a dead server is symmetric and immune to clock skew. A slot becomes fence-eligible only after
the leader observes the *same* renewal token unchanged, on its own `CLOCK_BOOTTIME`, for
`L + floor(L/20) + period` (`mountObservationThresholdMs`):

- `L` is the longer of the observer's own `cas_mount_lease_ttl_ms` and the lease the body declares
  (`expires_at_ms − started_at_ms`). A body without stamps, or with a non-positive interval (a farewell),
  declares nothing.
- `floor(L/20)` allows a 5 % clock-rate difference.
- `period` is the observer's own step: `cas_mount_renew_period_ms` for GC, and
  `max(1, floor(cas_mount_renew_period_ms / 2))` for a restarting server that waits out its predecessor.

The two stamps of a body are compared only with each other, never with the observer's clock.
`expires_at_ms` alone is a writer-stamped diagnostic used by `system.cas_pool_members`. Local fencing uses
the confirmed request's pre-I/O `BOOTTIME` anchor plus the lease; wall-clock `now` is for audit only.

GC checks the slots only in `CheckMountLeases`, at the start of a round. A fence therefore lands at a round
start after the threshold, with no fixed upper bound. The observation map lives in the leader's memory: a new
leader starts it empty, which delays a fence by one round and never fences early.

`cas_mount_lease_ttl_ms` is local to each server. Mixed values on one pool are safe, and so is changing the
value one server at a time in any order. A longer lease on one server delays recovery after that server's
crash. The GC leader logs one `WARNING` per slot whose declared lease differs from its own. A value above
600000 ms (10 minutes) is clamped to 600000 with a warning at startup, so no holder declares a longer lease.

The derived quantities are in [lease timing](/antalya/cas/configuration#mount-lease-costs): envelope,
write reserve, the three open rules, and every cutoff and wait with the defaults. At mount, the
`CAS request budget in effect` log line carries the figures this server uses (`Backend/CasRequestBudget.cpp`):

| Field | Value |
|---|---|
| `envelope_ms` | `cas_attempt_timeout_ms + 2 × connect cap`; the cap is `cas_attempt_timeout_ms` when the disk's `connect_timeout_ms` is `0`, else `min(connect_timeout_ms, cas_attempt_timeout_ms)` |
| `write_reserve_ms` | `2 × envelope + cas_lease_safety_margin_ms` |
| `renewal_slack_ms` | `TTL − period − write_reserve_ms`, the scheduling-lateness budget before the first renewal attempt of a period; only when background renewal is on |
| `request_window_ms` | `cas_request_window_ms` |

### Reclaim without observation {#unsafe-remount}

With `cas_unsafe_remount_no_delay` on, a writable open first makes one bare claim. A slot held by this
server's own uuid under an older epoch is then reclaimed at once, guarded by the exact token that read saw
(`MountPriorState::UncleanUnsafe`). Every other outcome falls through to the ordinary observed claim.

This is unsafe whenever two processes can hold the same `server_uuid`: a copied uuid file, or a stalled
predecessor. After such a reclaim the predecessor can still start conditional writes until its own cutoff
(`confirmed deadline − cas_lease_safety_margin_ms − 2 × envelope`), or until its next renewal meets the token
guard. A request it already sent may still land later.

Ref-log appends stay safe: an append conditionally creates the slot `(writer_epoch, sequence)` of its
namespace's stream, and recovery closes an older epoch that may have ended uncleanly with a
[tombstone](#last-unclean-epoch). An overlapping predecessor can still land any conditional write whose token still matches. One
example is moving a catalog entry it observed as `Live` to `Removing`, which can leave a namespace stuck in
`Removing`.

### Cloning a running server is unsupported {#clone-unsupported}

Do not start a second server from a copy of a running server's data directory or volume, or restore one
snapshot of a running VM twice. The copy carries the `uuid` file, so both processes claim one mount slot
under one `server_uuid`.

- A second start that finds the first one's slot is refused as `LiveDoubleStart` (same `server_uuid`, no
  certificate of death).
- A clone of a process that is already running is worse. It inherits the same `server_uuid`, `writer_epoch`
  and lease state, so both processes renew one slot as one incarnation. The lease is not designed to tell
  them apart and cannot be relied on to fence the clone.

To add a server, give it its own `cas_server_root_id` and a fresh `uuid` file.

## The two monotone counters {#counters}

| Counter | Storage | Scope | Protects against |
|---|---|---|---|
| `writer_epoch` | durable, `gc/server-roots/<server_root_id>/epoch` (`ServerEpoch::next_writer_epoch`, bumped by a conditional write in `allocateWriterEpoch`); never deleted: a retired id keeps its counter | across crashes and restarts | a twin with the same `(uuid, epoch)`: a claim that finds the same pair in the slot is refused with `ABORTED` (`LiveDoubleStart`) and the slot is not replaced; a fenced slot of the same pair (`FencedSelf`) makes the claimer allocate a new epoch |
| `build_seq` | in memory only, `CasMountRuntime::next_build_seq`, reset to 1 on every process start | one process incarnation | orders builds *within* an epoch; with `writer_epoch` it gives GC a total order |

Each bump of the `epoch` counter also writes a fresh random 128-bit `allocation_nonce`. When the outcome of a
counter write is unclear and the counter has moved since, the allocator counts the write as landed only if
the stored bytes match its own exactly. Two starts of the same `server_uuid` that bump to the same value write
different nonces, so they never both adopt one `writer_epoch`. An allocator that
writes no nonce can still collide with another such allocator.

The absent-epoch branch of `allocateWriterEpoch` fails closed:

- absent with a non-empty subtree is `CORRUPTED_DATA` (reset hazard);
- absent with an empty subtree decides by an authoritative probe of the `mount` object
  (`probeSentinel`), never by the absence of a plain `get`, because a transport fault must not read as
  "not found". Only an authoritative absence mints epoch 1.

Global build order is the **pair** `(writer_epoch, build_seq)`, compared lexicographically. GC uses exactly
this comparison for eligibility. The durable authority for both is the mount object itself: no mount means no
deletion authority, so nothing is swept. `min_active_build_sequence`, the oldest in-flight `build_seq`,
rides in the same object as the watermark floor. `UINT64_MAX` there is the farewell sentinel, not a real
build.

## Mount claim outcomes {#claim-outcomes}

`claimMount` returns a `MountClaimResult::Kind` together with a `MountPriorState`. The prior state names the
certificate of death, if any, that justified a reclaim. There is no single named enum for the durable slot.

| `Kind` | Meaning |
|---|---|
| `Claimed` | fresh claim (absent slot), or a certified reclaim of an older `writer_epoch` |
| `LiveDoubleStart` | same `server_uuid` with an older `writer_epoch` and no certificate of death yet: a live twin, wait it out. Or the same `(uuid, epoch)` in a slot that is not fenced, clean-stopped included: refused at once |
| `ForeignOwner` | different `server_uuid`: refused. Exception: a terminal body below the claimer's epoch when a fresh owner read shows the claimer's uuid and life (a server start or self-remount after a rejoin) |
| `FencedSelf` | same `(uuid, epoch)`, but `gc_fenced`: terminal for *this* epoch; the caller mints a fresh one |

A claim never installs a `writer_epoch` at or below the one in the slot. When the slot holds a newer
`writer_epoch` of the same `server_uuid`, the claim fails with `ABORTED` and writes nothing: another start or
a member removal of this id allocated after this one.

| `MountPriorState` | Certificate that justified the reclaim |
|---|---|
| `None` | no reclaim needed (fresh claim) |
| `Clean` | the predecessor's own farewell (`min_active_build_sequence == UINT64_MAX`) |
| `Fenced` | the GC leader's fence (`gc_fenced`), itself gated by the observation threshold |
| `UncleanObserved` | this claimer's own token-stability observation held for the full threshold |
| `UncleanUnsafe` | the operator's `cas_unsafe_remount_no_delay` authorization carried the slot's exact token. Not a certificate of death |

`Fenced`, `UncleanObserved` and `UncleanUnsafe` are the reclaims without proof of a clean end. After one, the
server logs that it follows a predecessor whose death was not proven clean. It opens without a grace period:
recovery's tombstone fences a late conditional `PUT` of the predecessor whenever it arrives.

## The last unclean epoch {#last-unclean-epoch}

The mount lease body carries an optional `last_unclean_epoch`: the highest writer epoch below this holder's
`writer_epoch` that may have ended without a farewell. The claim sets it from the predecessor's body, and
every renewal, the farewell and a GC fence copy it (`lastUncleanEpochAfter`).

| Predecessor body | New `last_unclean_epoch` |
|---|---|
| Farewell that carries the field | the predecessor's value |
| Farewell without the field | the predecessor's `writer_epoch` |
| `Fenced`, `UncleanObserved` or `UncleanUnsafe` | the predecessor's `writer_epoch` |
| No slot | the claimer's epoch minus 1 |

Ref-log recovery uses it to decide whether to write the
[epoch tombstone](/antalya/cas/architecture/manifests-and-refs#epoch-tombstone) itself. If the last epoch that
wrote to a namespace is at or below the value, recovery creates the tombstone before it installs the table.
Above it, that epoch ended with a farewell and recovery writes nothing; the new writer's first append creates
the tombstone.

A farewell is written only after the ref lanes have drained and refuse new appends, so no append of the
farewell's epoch is in flight. A forced exit writes no farewell, which makes the successor write the
tombstone eagerly.

## Behavioural mount-slot model {#mount-state-machines}

Two coupled state pictures. The durable slot has no enum in the code: it is derived from the claim outcomes
above and shown here as behaviour.

```mermaid
stateDiagram-v2
    [*] --> Absent
    Absent --> Live: claimMount conditional create, seq=1
    Live --> Live: renewer beat, conditional replace seq+1
    Live --> Fenced: GC observes a stable token past threshold, gc_fenced=1, body preserved
    Live --> Terminated: certified drain, farewell (expires_at=now, min_active_build_sequence=MAX)
    Fenced --> Live: same-uuid claim with a higher writer_epoch, instant reclaim
    Terminated --> Live: same-uuid claim with a higher writer_epoch, instant reclaim
    Live --> Live: same-uuid claim, proven-dead token via UncleanObserved
    Live --> Live: same-uuid claim under cas_unsafe_remount_no_delay, no observation
    Fenced --> Fenced: same uuid and epoch claim, FencedSelf, no write
    Terminated --> Terminated: member removal farewell, owner tombstoned and verified
    Terminated --> Live: rejoin of a verified, drained retirement, any server_uuid
    Fenced --> Live: rejoin of a verified, drained retirement, any server_uuid
    Terminated --> [*]
```

The in-process `PoolLifecycle` runtime is a literal enum (`Pool/CasMountRuntime.h`):

```mermaid
stateDiagram-v2
    [*] --> Live: Pool constructed, fence unarmed
    Live --> Live: mountWritable arms the fence
    Live --> TransientNotLive: renewal failure, tripMountLost, lost=true
    TransientNotLive --> Live: self-remount succeeds with a fresh epoch
    TransientNotLive --> TransientNotLive: probe inconclusive, retry with backoff
    TransientNotLive --> IdentityLost: pool meta and owner both absent, or the owner is foreign, retired or at another life
    TransientNotLive --> VanishedReplaced: foreign pool_id observed
    Live --> VanishedForgotten: SYSTEM CAS FORGET
    IdentityLost --> [*]
    VanishedReplaced --> [*]
    VanishedForgotten --> [*]
```

`IdentityLost`, `VanishedReplaced` and `VanishedForgotten` are terminal and absorbing. The remount and GC
threads exit, and nothing revives the pool on its own: an identity that disappears under a live mount is an
operator-level event. A restart opens the disk afresh.

The remount reaches `IdentityLost` in these cases (`Pool::tryRemountOnce`):

| Cause | Log text contains |
|---|---|
| `_pool_meta` and the owner are both authoritatively absent | `pool sentinels (_pool_meta + owner) authoritatively absent` |
| the owner is another server's | `is owned by a different server since this process started` |
| the owner was tombstoned | `was decommissioned while this process was fenced` |
| the owner is at another life: a rejoin or a removal rollback | `the owner moved from life N to life M` |

A `_pool_meta` probe that is inconclusive, or a body that does not decode, keeps the pool `TransientNotLive`
and counts `CASRemountHeldTransient`. A `_pool_meta` with another `pool_id` is `VanishedReplaced`.

## Mount, unmount, crash {#mount-lifecycle}

**Writable open** runs in a strict order (`Pool::open`, `Pool::mountWritable`):

1. Prove that the prefix holds no residual data without `_pool_meta`.
2. Run the capability probe under a random per-mount prefix.
3. Create or validate `_pool_meta`.
4. `validateServerRootId`, then read the catalog.
5. Claim the owner.
6. `allocateWriterEpoch`.
7. Claim the mount slot.
8. Read the owner again (`recheckOwnerAfterClaim`).
9. Install the renewer and start it synchronously.
10. If one renewal period plus two envelopes no longer fits before the lease deadline minus the safety
    margin, one fresh synchronous renewal re-anchors the deadline. It fails closed if the slot moved.
11. Arm the fence.
12. Create and release the renewal and remount workers, before the writable pool becomes visible.

A fence of the fresh lease during open (`FencedSelf`, or `MountFencedException` from the renewer's start)
allocates a new epoch and claims again, at most three times. Failure to create either worker joins the
partial pair, closes the fence and fails the open. No incident path creates a thread.

The renewal and remount workers are separate and long-lived under one stable `CasMountRuntime`.
`scheduleRemount` increments a requested-generation latch and wakes the remount worker, also while an older
generation is active. Before it replaces the renewer, the remount requests `ParkRequested` and waits for the
renewal driver to report `Parked`, which proves that no renewer call is in flight. A successful remount
handles only its snapshotted generation; a newer request is processed before renewal resumes.

The renewal worker does not fail on the server memory limit. Its allocations still count toward
`max_server_memory_usage`, but a server above that limit keeps renewing its lease. A `std::bad_alloc` still
ends the renewal. Conditional writes upload on the thread that issues them. Their write buffer opens at the
object's size, capped at 1 MiB, and grows for a larger object.

**Clean unmount** (`Pool` teardown):

1. Request stop and join both workers.
2. Drain the ref lanes.
3. Only if the drain *certified* quiescence, call `MountLeaseRenewer::release` on an `Active` renewer. It
   writes the farewell: `expires_at_ms` equal to `started_at_ms`, `min_active_build_sequence = UINT64_MAX`.

The farewell lets a successor reclaim at once. A `RenewalTerminal` renewer, an unresolved ref write, a sent
renewal ambiguity or a withheld farewell writes no farewell: an unearned one would let a successor start
writing while a stale conditional request of the predecessor is still in flight.

**Crash:** no farewell; the renewal token freezes. Recovery is either the same server restarting and waiting
out the token-stability observation, or the GC leader fencing the slot first, after which any reclaim is
instant.

**Member removal** of a dead replica (`Cas::decommissionPoolMember`, `Tools/CasDecommission.cpp`; SQL
`SYSTEM CAS DROP POOL MEMBER '<server_root_id>' FROM DISK '<disk>'`) keeps `owner`, `epoch` and `mount` and
removes only data, in six steps:

1. Claim the victim's slot as an administrative writer, without waiting (`Pool::openForDecommission`). The
   claim needs a terminal slot (`Terminated` or `Fenced`), or an absent `mount` object while `owner` and
   `epoch` exist. An `Expired` slot is refused with `pool member is alive or contended` until the disk's GC
   leader fences it; the claim trusts no wall clock. An absent `mount` object cannot be told from a dead
   member. A member without an epoch counter is refused.
2. Tombstone the owner at the next `owner_life`, on the admin's fenced mount plane. No attempt is sent after
   the admin's lease deadline, but the store may apply a sent one later. When the outcome is unknown and the
   owner does not read back as the tombstone, the run fails without a farewell. The victim then starts only
   after GC fences the admin's slot, or after its own start sees the lease unchanged for the observation
   threshold. A tombstone that the store applies later than that is the case the
   [rerun rule](/antalya/cas/operations/servers#rerun-rule) warns about.
3. Confirm that the slot still holds the admin's claim. A claim lost before the drain rolls the tombstone
   back, unless the owner was already retired before this run. A claim lost during the drain keeps the
   tombstone: the drain may have removed data, and the tombstone keeps the member from mounting over it.
   Every failed exit between steps 2 and 5 runs this confirm; a clean drain is checked by the verify in step 6.
4. Drop every namespace, sweep manifest debris, and drain `staging/` and `roots/`, all on the admin's fenced
   mount plane. Manifest debris goes before the slot changes: the orphan sweep needs the mount body as its
   watermark authority.
5. Write the admin's farewell.
6. Read the farewell and the tombstone back, and set `retirement_verified`.

The removal is a writer operation, not GC. Dropping a namespace emits ordinary ref-edge deltas. Shared blobs
are not reclaimed in the statement; they become eligible for an ordinary GC round.

`status = 'Ok'` only when the owner carries a verified retirement. An owner that moved on to a later,
unretired life after the tombstone (a rejoin, or another run's rollback) reports
`status = 'RetirementUnverified'` with the warning `the owner moved on to life N`. Catalog rows that GC
still has to delete are counted in `namespaces_pending_gc`, not reported as a failure. A rerun resumes over
its own tombstone: the claim accepts a tombstoned owner of the victim's uuid, and the drain deletes what is
left, `roots/<server_root_id>/` included.

What a killed run leaves in `system.cas_pool_members`:

| Killed | Row of the id |
|---|---|
| before its tombstone | `Fenced` after GC fences the admin's slot, owner not retired; nothing was deleted |
| after its tombstone | `Live`, then `Expired`, then `Retired` with `is_retirement_verified = 0` once GC fences the admin's slot |

The run leaves rows in [`system.cas_log`](/operations/system-tables/cas_log) of the server that ran it, all
under the removed member's `server_root_id`: one `PoolMemberRemoveStart`, one `NamespaceRemove` per namespace
this run removed (none for a namespace it resumed in `Removing`), and one `PoolMemberRemove` with the outcome.

The operator procedure, the checks before a run and the rerun rule are on
[add and remove servers](/antalya/cas/operations/servers#remove).

## `system.cas_pool_members` {#mounts-table}

A read-only view of the pool's mount slots (`listMounts`). `Expired` is a wall-clock diagnostic. `GC` does not fence a holder on it: it first observes the renewal token on its own monotonic clock (see [how others decide a holder is dead](#observation)). One `LIST` of `gc/server-roots/`, one
`GET` per slot, and one owner `GET` per terminated or fenced slot; no writes. It fails open per row: an
undecodable body, or an undecodable owner of a terminated or fenced slot, becomes `state = 'Corrupt'`, never
an exception. It shows every server id in the pool, peers included. One row per slot and nothing else: a
disk without a mounted pool has no row. A failed listing fails the query. A `WHERE` on `disk_name` lists only
the disks it keeps.

| Column | Notes |
|---|---|
| `disk_name`, `pool_id`, `server_root_id`, `is_local`, `hostname`, `process_id`, `server_uuid` | identity; `is_local` marks this server's own server id |
| `writer_epoch`, `lease_renewal_number`, `lease_renewal_time`, `lease_expiration_time`, `build_sequence_watermark`, `is_fenced` | lease state (`DateTime64(3)` columns; the millisecond fields exist only in `MountLease` and the stored body); `build_sequence_watermark` is `NULL` after a farewell |
| `state` | `Enum8`: `Live`, `Expired`, `Terminated`, `Fenced`, `Retired`, `Corrupt`. `Expired` is wall-clock arithmetic: expiry plus half of the reading server's lease. `Retired` is terminated or fenced with a tombstoned owner |
| `is_retirement_verified` | `1` on a `Retired` row whose removal verified the retirement, else `0`; a rejoin needs `1`, a rerun is for `0` only |

The state of this server's disk is in [`system.cas_disks`](/operations/system-tables/cas_disks). It is the SQL
surface for the in-process `PoolLifecycle` runtime above (`state`, `state_detail`, `non_live_start_time`),
the write admission of the mount lease, the running or last lease renewal (`is_lease_renewal_in_progress`,
`lease_renewal_attempts`, `last_lease_renewal_error`) and the wedged namespaces. It is read from memory, so a
not-live, never-started or forgotten disk still has a row, and it answers during a store outage. GC
leadership and the last success are in [`system.cas_gc`](/operations/system-tables/cas_gc).
