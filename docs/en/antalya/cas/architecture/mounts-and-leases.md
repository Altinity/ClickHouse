---
description: 'How a CAS server establishes identity, claims its mount slot, and holds a renewable lease that fences stale writers out of the pool.'
sidebar_label: 'Mounts and leases'
sidebar_position: 4
slug: /antalya/cas/architecture/mounts-and-leases
title: 'CAS Architecture — Mounts and Leases'
doc_type: 'reference'
---

Page 4 of 4 in the CAS architecture set. Covers server identity, the mount lease that fences
writers, and the server-scoped control-plane objects. No external coordinator is involved: there
is no ZooKeeper/Keeper client anywhere in this protocol — `MountLeaseRenewer` is a local lease
*renewer*, not a Keeper client.

## `cas_server_root_id` — the identity {#server-root-id}

Every content-addressed disk must be configured with an explicit `cas_server_root_id`. It is
validated and immutable, and deliberately **not** derived from `ServerUUID` — two replicas can
otherwise regenerate the same `ServerUUID` from a wiped local state directory, which must not
silently steal an existing identity.

Validation (`validateServerRootId`, `Pool/CasServerRoot.h`) is fail-closed `BAD_ARGUMENTS`, no
sanitizing fallback: non-empty, at most 255 bytes, no `/`, not `.` or `..`, not `_files` or
`_manifests`.

It roots four subtrees and owns catalog names at or below `<server_root_id>`:

| Subtree | Contents |
|---|---|
| `gc/server-roots/<server_root_id>/` | owner, epoch, mount — the three control-plane objects below |
| `roots/<server_root_id>/` | loose mountpoint objects, no namespace/catalog association |
| `cas/manifests/<server_root_id>/` | part manifests |
| `staging/<server_root_id>/` | S3-staging debris, outside every GC `LIST`, reclaimed only by this server's next mount |

`blobs/` is **not** under the `server_root_id` — content is pool-global, which is what makes cross-server
dedup work. Ref/namespace keys are also deliberately opaque and do not embed the `server_root_id`.

Each replica sharing a backend endpoint must use a distinct `cas_server_root_id`; omitting the setting
is a startup error.

The id may not contain `/`, and this holds for an id that already owns its owner object too: decommission
and the staging sweep select a member's objects by key prefix, so a member `a/b` would be drained by a
decommission of `a`. A server whose id contains `/` refuses to open the disk; see
[recreating a member whose id contains `/`](/antalya/cas/operations/migration#recreate-id-with-slash).

## The owner claim {#owner-claim}

`claimOwnerOrThrow` binds `server_root_id` to one `server_uuid` per owner life. The owner object is never
deleted. Decommission tombstones it in place; a server start over a verified, drained retirement takes it over
at the next life ([rejoin](#rejoin)).

| Observed at `gc/server-roots/<server_root_id>/owner` | Action |
|---|---|
| present, same `server_uuid`, not tombstoned | proceed |
| present, `retired_at_ms` set, `retirement_verified` | a server start rejoins when its preconditions hold ([below](#rejoin)); a self-remount stops in `IdentityLost`; the decommission admin accepts its victim's tombstone |
| present, `retired_at_ms` set, not verified | `CORRUPTED_DATA` for a server start: the decommission is not finished; a self-remount stops in `IdentityLost`; the decommission admin accepts it |
| present, different `server_uuid`, not tombstoned | `CORRUPTED_DATA` — names the regenerated-uuid-file cause and, for a dead owner, `SYSTEM CAS DROP POOL MEMBER` |
| absent, subtree provably empty | `putIfAbsent` the owner (claim) |
| absent, subtree non-empty | `CORRUPTED_DATA` — identity lost over existing data |
| lost the `putIfAbsent` race | re-read; equal uuid proceeds, else `CORRUPTED_DATA` |

The owner carries `owner_life`, a counter every owner write sets to the read value + 1 by `If-Match`, so
two owner writes never repeat their bytes and a delayed `If-Match` against an older incarnation cannot
land. A process records the life it started under; after every mount claim (start, self-remount,
decommission) it reads the owner once more and requires its own `server_uuid` and that life
(`recheckOwnerAfterClaim`); otherwise it fences its own mount body and fails, so a successor does not wait
the refused lease out. A self-remount also reads the owner before it claims: a different `server_uuid`, a
retirement or another life moves the pool to `IdentityLost`, at the latest on the next attempt, instead of
retrying. The retirement counts on its own: a tombstone written by 26.6.4 drops `owner_life`.
`retirement_verified` marks a decommission whose claim, tombstone and farewell all held.

"Provably empty" requires both an authoritative decoded catalog naming no life owned by `server_root_id` and
a 1-key `LIST` probe finding nothing under `cas/manifests/<server_root_id>/` or `roots/<server_root_id>/`.

Two failure modes this closes:

- A **second server with a different `server_uuid`** is refused at this gate, regardless of lease expiry,
  and takes over only by a rejoin after the id's decommission is verified and drained.
- A **same-uuid live twin** (two processes sharing one uuid file and `server_root_id`) is caught separately, by
  the mount claim's token-stability observation, and aborts with an operator-facing message rather
  than corrupting the pool — this is the default behavior, with `cas_unsafe_remount_no_delay` off.
  With it on, a same-uuid claim over such a slot reclaims at once instead of observing (see
  `cas_unsafe_remount_no_delay` in the configuration reference).

### Rejoin at start {#rejoin}

A server whose `server_root_id` was decommissioned rejoins on its next start, with the same or a new
`server_uuid`. There is no command. It comes back empty: the decommission deleted the data of the
previous life.

`claimOwnerOrThrow` rejoins only from `Pool::open`, never from a self-remount, and only when:

- the process has a non-zero `server_uuid` (`clickhouse disks` without a uuid file never rejoins and is refused);
- `epoch` and `mount` exist (checked first: an id retired by 26.6.4 has neither);
- the owner carries `retirement_verified`;
- the slot body is terminal (clean farewell or `gc_fenced`);
- the subtree is empty, after deleting the old life's access-probe key `roots/<server_root_id>/clickhouse_access_check_<uuid>`.

Then a new `server_uuid` first rewrites the terminal `mount` body under its own uuid, and the owner becomes
`{server_uuid, owner_life + 1}` by `If-Match`. A lost `If-Match` re-reads the owner and decides again. The
kept counter gives the new life an epoch above every earlier one. Each of the two writes emits a `MountClaim`
row: reason `MemberRejoined` for the mount rewrite and `OwnerRetired` for the owner write. The row names the rejoined `server_root_id`. The retired and new ids and lives are in the server log warning. A process
of the old life that is still running stops in `IdentityLost` at its next remount.

| Refusal | Code | Cause |
|---|---|---|
| `no server uuid` | `CORRUPTED_DATA` | the process has no server uuid |
| `cannot rejoin` | `CORRUPTED_DATA` | `epoch` or `mount` is missing: the id was retired by 26.6.4, or the object was deleted by hand |
| `decommission is not finished` | `CORRUPTED_DATA` | the tombstone is not verified; `system.cas_pool_members` shows the id as `Retired` with `is_retirement_verified = 0` once its slot is terminal |
| `still running` | `ABORTED` | a decommission run holds the slot, or the lease of a killed run or an interrupted restart has not lapsed and been fenced by GC (at a round start, after the lease threshold) |
| `previous life remains` | `ABORTED` | the message names the first part left: catalog rows (with the first namespaces and their state), `cas/manifests/<server_root_id>/` or `roots/<server_root_id>/` |
| `kept changing` | `ABORTED` | the owner or the slot changed under every rejoin attempt of this start; restart |

For `previous life remains`, catalog rows and manifests are removed by GC over several rounds. First check that no one stopped GC on purpose (a manual run and a restart bypass a stop; see [GC does not run](/antalya/cas/operations/health#gc-not-running)). Then wait for background cleanup, or run `SYSTEM CAS GC RUN '<disk>'` on the GC leader
(`is_leader = 1` in `system.cas_gc`), and restart after the cleanup. A late object under `roots/<server_root_id>/` is not reclaimed by GC and blocks the rejoin. Do not delete it by hand: it can belong to another member. Escalate.
The operator rule for rerunning a decommission is in [bringing a member back](/antalya/cas/operations/migration#rejoin-rerun-rule).

## The mount lease {#mount-lease}

One object, `gc/server-roots/<server_root_id>/mount`, carries **both** the liveness lease and the build
watermark — there is no separate watermark object. `MountLease` fields: `server_uuid`,
`writer_epoch`, `write_attempt_id`, `hostname`, `pid`, `started_at_ms`, renewal `seq`,
`expires_at_ms`, `min_active_build_sequence` (the build-watermark floor), and `gc_fenced`.

- **Logical renewal identity.** Each holder-originated body has a fresh nonzero
  `write_attempt_id`. One logical renewal fixes one immutable `(key, bytes, expected token,
  write_attempt_id)` tuple before I/O. Every physical retry repeats it byte-for-byte; a later GC
  fence preserves the observed ID, while reclaim and successor bodies mint new IDs.
- **Resolve before retry.** A transient or ambiguous conditional `PUT` is followed by one exact
  `GET`, except that an attempt whose transport error names a failed connection is reissued first
  after a flat pause and settled by the reissue's own answer (a 2xx) or by the exact `GET` that
  follows its `412`. The renewer adopts the result only when the complete body, including `write_attempt_id`,
  equals its immutable request. If the predecessor token is still current, another identical `PUT`
  follows after a pause. A same-pair twin, GC-fenced body, successor, foreign holder, or absent
  body is never treated as this renewal.
- **Deadline from the start.** Renewal uses `CLOCK_BOOTTIME`, not `CLOCK_MONOTONIC`, so a VM resumed
  from suspend correctly observes itself expired. A confirmed renewal sets the deadline to its own
  start plus the lease; a retry, `GET`, response timestamp, or wall-clock step never moves it. The
  background renewal has no deadline of its own: it retries one body every 0.8–1.2 s (measured from
  the start of the previous attempt) until the store answers about the slot, or until a stop, a
  remount park request, a lost fence or a pool leaving `Live` ends it. A
  refusal (`AccessDenied`, `MalformedXML`, …) sends the same body again one renewal period later.
  The bounded renewals — the startup re-anchor, the remount re-anchor, and the background renewal of a
  pool opened for decommission — stay bounded by the last confirmed lease minus the safety margin.
- **Cadence.** The runtime normally starts a logical renewal every `cas_mount_renew_period_ms` (default
  10 s), with TTL `cas_mount_lease_ttl_ms` (default 40 s). The next beat is anchored
  at the committed body's pre-I/O BOOTTIME start. A slow recovery therefore causes an immediate
  catch-up beat when the nominal cadence has elapsed; it does not wait a fresh full period after the
  response.
- **Per-write recheck.** Every durable write or delete captures the fence generation at admission
  and rechecks it immediately before the object-store call and on every conditional retry. Reads
  are gated too: an ordinary store read starts only while more than one envelope plus the safety margin
  remain, and a streamed body is rechecked at every refill.
- **Request-budget admission.** `refAppendFenceOk` refuses to *start* a ref-log attempt unless
  `2 × envelope + safety_margin` fits inside the remaining lease (a write and its settlement read).
  The refusal is `NETWORK_ERROR` (retry later) and nothing is sent. `BAD_ARGUMENTS` is raised only when
  the configuration cannot satisfy the budget at open.

**Losing the lease is neither read-only mode nor a process abort.** `MountLeaseRenewer` is a
synchronous durable-slot state machine. A committed result advances its token, sequence, confirmed
BOOTTIME deadline, and cadence anchor. A deterministic failure, a confirmed conflict, or, for a
bounded renewal, ambiguity left at its deadline moves it to `RenewalTerminal`; it cannot mint another
body or publish a clean farewell. Owner cancellation before any request, or between two calls of the
background renewal after a refusal or after a read that found the slot unchanged, is `NotAttempted` and
leaves clean release possible. Cancellation after a request of the current call was sent, or while the
reads after a refused precondition repeat, is terminal: that request may still land, or the slot may
have moved.

**An expired lease is a pause.** While the store does not answer, writes stop being admitted once the
remaining lease cannot cover one write: `2 × envelope + safety_margin` before the deadline. From that
moment `system.cas_disks` shows `state = 'WritesPaused'`, with a `state_detail` that says the remaining mount
lease is too short for a write, and the server logs one `WARNING`, at the next renewal attempt, that ends with the
last renewal error: `CAS mount lease of '<server_root_id>' under writer_epoch <E> has too little time left for a write`.
Nothing is remounted. Reads pause later than writes, with the same retry-later answer: ordinary store reads one envelope and the margin before the lease ends (31 s after the last renewal started, with the defaults on S3), and reads of resident table refs at the margin (38 s). A confirmed renewal resumes writes under the same `writer_epoch` only if its start
plus the lease leaves more than `2 × envelope + safety_margin`; a renewal confirmed later than that
leaves writes paused, and the next one starts at once. A clean shutdown during a pause skips the
farewell, which has no lease room left, and leaves the slot for GC to observe. Such a late renewal stores an `expires_at_ms` already in the past, and GC still does
not fence the slot for it: GC fences only a token it watched unchanged for its whole threshold.

After the renewer call returns, `CasMountRuntime` consumes the result. A terminal result trips the
local fence (latches `lost`, bumps the fence generation, moves the in-process runtime to
`TransientNotLive`) and latches one self-remount generation. `system.cas_disks` then shows `WritesPaused`, with a
`state_detail` that says the server is remounting. A confirmed foreign/successor or
same-pair conflict remains a typed fail-closed error; it is never adopted. A real fence still costs
only an epoch: recovery reclaims with a fresh one, bounded at three whole-chain attempts. This is the
general CAS posture: doubt about the source fails closed, while transport ambiguity is retried until a
definitive answer and writes are admitted only inside the last confirmed lease.

GC's own view of a dead server is symmetric and clock-skew-immune: a slot becomes fence-eligible
only after the leader observes the *same* renewal token hold stable, on its own monotonic clock,
for `L + floor(L/20) + period`. `L` is the longer of the leader's own `cas_mount_lease_ttl_ms` and the
lease the slot's body declares (`expires_at_ms − started_at_ms`). A body without stamps, or with a
non-positive interval (a farewell), declares nothing. A re-mounting server waits out a predecessor the
same way with the step `max(1, floor(period/2))`. `period` is always the observer's own. The two stamps
are compared only with each other, never with the observer's clock. `expires_at_ms` alone is a
writer-stamped diagnostic used by `system.cas_pool_members`. Local fencing is derived from the confirmed request's pre-I/O `BOOTTIME`
anchor plus the TTL, and wall-clock `now` stays audit-only.

`cas_mount_lease_ttl_ms` is local to each server. It is the lease length. A server admits a write only while
more than two attempt envelopes plus `cas_lease_safety_margin_ms` remain (24 s after the last renewal with
defaults); every other server waits at least the TTL before fencing or reclaiming its slot. A configured value above 10 minutes (600000 ms) is clamped to 10 minutes with a warning at startup, so no holder declares a longer lease. When every server of the pool runs a build with this rule, mixed
values are safe, and so is changing the value one server at a time in any order. A longer
lease on one server delays recovery after that server's crash, and the GC leader logs one `WARNING` per
slot whose declared lease differs from its own. A server built without the rule waits only its own
lease and can fence a longer-lease holder that can still write; such a pool must pin equal values, see
[upgrading to the 40 s lease](/antalya/cas/configuration#upgrading-lease-defaults).

With the defaults (TTL 40 s, period 10 s, margin 2 s), `TTL − margin − period − 2 × envelope = 14 s` is the scheduling-lateness budget before
the first renewal attempt of a period can begin, where `envelope = attempt_timeout + 2 × cap` and
`cap` is `attempt_timeout` when the disk's `connect_timeout_ms` is `0`, else
`min(connect_timeout_ms, attempt_timeout)` (7 s with defaults).

The `CAS request budget in effect` line logged at mount carries both figures. `write_reserve_ms` is
`2 × envelope + cas_lease_safety_margin_ms` (16000 with defaults). `renewal_slack_ms` appears only when background renewal is on and is
`TTL − period − write_reserve_ms` (14000 with defaults), the lateness budget above. The line also
carries `request_window_ms`, the retry window of `cas_request_window_ms`.

### Cloning a running server is unsupported {#clone-unsupported}

Do not start a second server from a copy of a running server's data directory or volume, or restore one
snapshot of a running VM twice. The copy carries the `uuid` file, so both processes claim one mount slot
under one `server_uuid`.

- A second start that finds the first one's slot is refused as `LiveDoubleStart` (same `server_uuid`, no
  certificate of death).
- A clone of a process that is already running is worse. It inherits the same `server_uuid`, `writer_epoch`
  and lease state, so both processes renew one slot as one incarnation. The lease is not designed to tell them
  apart and cannot be relied on to fence the clone.

To add a server, give it its own `cas_server_root_id` and a fresh `uuid` file.

## The two monotone counters {#counters}

| Counter | Storage | Scope | Protects against |
|---|---|---|---|
| `writer_epoch` | durable, `gc/server-roots/<server_root_id>/epoch` (`ServerEpoch::next_writer_epoch`, CAS-bumped by `allocateWriterEpoch`); never deleted: a retired `server_root_id` keeps its counter | across crashes and restarts | a same-`(uuid, epoch)` twin: a claim that finds the same pair in the slot is refused with `ABORTED` (`LiveDoubleStart`) and the slot is not replaced; a fenced slot of the same pair (`FencedSelf`) makes the claimer allocate a new epoch |
| `build_seq` | in-memory only, `CasMountRuntime::next_build_seq`, reset to 1 on every process start | one process incarnation | orders builds *within* an epoch; combined with `writer_epoch` it gives GC a total order |

Each bump of the `epoch` counter also writes a fresh random 128-bit `allocation_nonce`. When a
counter write's outcome is unclear and the counter has since moved, the allocator counts the write
as landed only if the stored bytes match its own exactly. Two starts of the same `server_uuid` running this allocator that bump
to the same value write different nonces, so they never both adopt one `writer_epoch`. Allocators
of 26.6.4 write no nonce, so two of them can still collide. 26.6.4 readers skip the field.

The absent-epoch branch of `allocateWriterEpoch` is deliberately paranoid: absent with a
non-empty subtree is `CORRUPTED_DATA` (reset hazard); absent with an empty subtree decides by an
authoritative probe, never by plain-`get` absence, because a transport fault must not be flattened
into "not found".

Global build ordering is the **pair** `(writer_epoch, build_seq)` compared lexicographically — the
exact comparison GC uses for eligibility. The durable authority for both is the mount object
itself: no mount means no deletion authority means nothing is swept. `min_active_build_sequence`, the oldest
in-flight `build_seq`, rides in the same mount object as the watermark floor; `UINT64_MAX` in
`min_active_build_sequence` is the farewell/retired sentinel, not a real build.

## Mount claim outcomes {#claim-outcomes}

The implementation does not expose a single named durable-slot enum; `claimMount` instead returns
a `MountClaimResult::Kind` together with a `MountPriorState` describing which certificate of death
(if any) justified a reclaim:

| `Kind` | Meaning |
|---|---|
| `Claimed` | fresh claim (absent slot), or a certified reclaim of an older `writer_epoch` |
| `LiveDoubleStart` | same `server_uuid` with an older `writer_epoch` and no certificate of death yet — a live twin, wait it out; or the same `(uuid, epoch)` in a slot that is not fenced, clean-stopped included — refused at once |
| `ForeignOwner` | different `server_uuid` — refused, except a terminal body below the claimer's epoch when a fresh owner read shows the claimer's uuid and life (a server start or self-remount after a rejoin) |
| `FencedSelf` | same `(uuid, epoch)`, but `gc_fenced` — terminal for *this* epoch; the caller must mint a fresh one |

A claim never installs a `writer_epoch` at or below the one in the slot. When the slot holds a newer
`writer_epoch` of the same `server_uuid`, the claim fails with `ABORTED` and writes nothing: another
start or a decommission of this `server_root_id` allocated after this one.

| `MountPriorState` | Certificate that justified the reclaim |
|---|---|
| `None` | no reclaim needed (fresh claim) |
| `Clean` | the predecessor's own graceful farewell (`min_active_build_sequence == UINT64_MAX`) |
| `Fenced` | GC's own threshold-gated fence-out (`gc_fenced`) |
| `UncleanObserved` | this claimant's own token-stability observation held for the full observation threshold (the longer of the two leases, plus drift and step) |
| `UncleanUnsafe` | the operator's explicit `cas_unsafe_remount_no_delay` authorization carried the slot's exact token — not a certificate of death |

## The last unclean epoch {#last-unclean-epoch}

The mount lease body carries an optional `last_unclean_epoch`: the highest writer epoch below this
holder's `writer_epoch` that may have ended without a clean farewell. The claim sets it from the
predecessor's body, and every renewal, the farewell and a GC fence copy it.

| Predecessor body | New `last_unclean_epoch` |
|---|---|
| Clean farewell that carries the field | the predecessor's value |
| Clean farewell without the field (an older build) | the predecessor's `writer_epoch` |
| `Fenced`, `UncleanObserved` or `UncleanUnsafe` | the predecessor's `writer_epoch` |
| No slot | the claimer's epoch minus 1 |

Ref-log recovery uses it to decide whether to write the [epoch tombstone](/antalya/cas/architecture/manifests-and-refs#epoch-tombstone)
itself. If the last epoch that wrote to a namespace is at or below the value, recovery creates the
tombstone before it installs the table. Above it, that epoch ended with a clean farewell and recovery
writes nothing; the new writer's first append creates the tombstone.

A clean farewell is written only after the ref lanes have drained and refuse new appends, so no append
of the farewell's epoch is in flight. A forced exit writes no farewell, which is what makes the successor
write the tombstone eagerly.

## Behavioral mount-slot model {#mount-state-machines}

Two coupled state pictures. Neither is a literal source enum — the durable slot is derived from
the claim outcomes above and is shown here as behavior, not as a type in the code:

```mermaid
stateDiagram-v2
    [*] --> Absent
    Absent --> Live: claimMount putIfAbsent, seq=1
    Live --> Live: renewer beat, putOverwrite seq+1
    Live --> Fenced: GC observes a stable token past threshold, gc_fenced=1, body preserved
    Live --> Terminated: certified drain, terminal farewell (expires_at=now, min_active_build_sequence=MAX)
    Fenced --> Live: same-uuid claim with a higher writer_epoch, instant reclaim
    Terminated --> Live: same-uuid claim with a higher writer_epoch, instant reclaim
    Live --> Live: same-uuid claim, proven-dead token via UncleanObserved
    Live --> Live: same-uuid claim under cas_unsafe_remount_no_delay, no observation
    Fenced --> Fenced: same uuid and epoch claim, FencedSelf, no write
    Terminated --> Terminated: decommission farewell, owner tombstoned and verified
    Terminated --> Live: rejoin of a verified, drained retirement, any server_uuid
    Fenced --> Live: rejoin of a verified, drained retirement, any server_uuid
    Terminated --> [*]
```

The in-process `PoolLifecycle` runtime, by contrast, is a literal enum (`CasMountRuntime.h`):

```mermaid
stateDiagram-v2
    [*] --> Live: Pool constructed, fence unarmed
    Live --> Live: mountWritable arms the fence
    Live --> TransientNotLive: renewal failure, tripMountLost, lost=true
    TransientNotLive --> Live: self-remount succeeds with a fresh epoch
    TransientNotLive --> TransientNotLive: probe inconclusive, retry with backoff
    TransientNotLive --> IdentityLost: pool meta and owner both absent, or the owner at another life
    TransientNotLive --> VanishedReplaced: foreign pool_id observed
    Live --> VanishedForgotten: SYSTEM CAS FORGET
    IdentityLost --> [*]
    VanishedReplaced --> [*]
    VanishedForgotten --> [*]
```

`IdentityLost`, `VanishedReplaced` and `VanishedForgotten` are terminal and absorbing: the remount
and GC threads self-exit, and there is deliberately no auto-revive — an identity disappearing
under a live mount is an operator-level event.

## Mount, unmount, crash {#mount-lifecycle}

**Writable open** runs in a strict order: bootstrap-residual proof, capability probe under a
random per-mount prefix, pool-meta create-or-validate, `validateServerRootId`, owner claim,
`allocateWriterEpoch`, mount claim and synchronous renewer start, arm the fence, then create and
release the runtime-owned renewal and remount workers before the writable pool becomes externally
visible. If the claim consumed the TTL, one fresh synchronous renewal re-anchors the deadline
before the fence is armed.
Failure to construct either worker joins the partial pair, closes the fence, and fails the writable
open. No incident path constructs a thread.

The renewal and remount workers are separate and long-lived under one stable `CasMountRuntime`.
`scheduleRemount` increments a requested-generation latch and wakes the persistent remount worker,
including while an older generation is active. Before renewer replacement, remount requests
`ParkRequested` and waits for the renewal driver to report `Parked`, which proves that no renewer call
is in flight. A successful remount handles only its snapshotted generation; a newer request is
processed before renewal resumes.

The renewal worker does not fail on the server memory limit. Its allocations still count toward
`max_server_memory_usage`, but a server above that limit keeps renewing its mount lease. A
`std::bad_alloc` still ends the renewal. Conditional writes upload on the thread that issues them. Their
write buffer opens at the object's size, capped at 1 MiB, and grows for a larger object.

**Clean unmount:** request stop and join both persistent workers, drain the ref lanes, and only if
the drain *certified* quiescence call `MountLeaseRenewer::release` on an `Active` renewer to write the
terminal farewell (`expires_at_ms` already expired, `min_active_build_sequence = UINT64_MAX`). That sentinel is what
lets a successor reclaim instantly. A `RenewalTerminal` renewer, an unresolved ref write, or a sent
renewal ambiguity writes no farewell — an unearned farewell would let a successor start mutating
while a stale conditional request from the predecessor is still in flight.

**Crash:** no farewell; the renewal token freezes. Recovery is either the same server restarting
and waiting out the token-stability observation, or the GC leader fencing the slot first, after
which any reclaim is instant.

**Removal** of a dead replica (`Cas::decommissionPoolMember`, `SYSTEM CAS DROP POOL MEMBER '<server_root_id>' FROM DISK '<disk>'`)
keeps `owner`, `epoch` and `mount` and removes only data, in six steps:

1. Claim the victim's slot as an administrative writer with a no-wait policy. The claim needs a terminal
   slot (`terminated` or `fenced`) or an absent `mount` object; an `expired` slot is refused until the disk's
   GC leader fences it. An absent `mount` object cannot be told from a dead member: confirm that no server
   runs under the id. A
   member without an epoch counter is refused.
2. Tombstone the owner at the next `owner_life`, on the admin's fenced mount plane: no attempt is sent
   after the admin's lease deadline, but the store may apply a sent one later. When the outcome is unknown and
   the owner does not read back as the tombstone, the run fails without a farewell: the victim restarts only
   after GC fences the admin's slot or its own start sees the lease hold still for the observation threshold.
   A tombstone applied later than that is the case in which the
   [rerun rule](/antalya/cas/operations/migration#rejoin-rerun-rule) forbids a rerun.
3. Confirm the slot still holds the admin's claim. A claim lost before the drain rolls the tombstone back,
   unless the owner was already retired before this run. A claim lost during the drain keeps the tombstone:
   the drain may have removed data, and the tombstone keeps the member from mounting over it. Every failed
   exit between (2) and (5) runs this confirm; a clean drain is checked by the verify in (6).
4. Drop every namespace, sweep manifest debris, drain `staging/` and `roots/`, all on the admin's fenced
   mount plane.
5. Write the admin's clean farewell.
6. Read the farewell and the tombstone back and set `retirement_verified`.

`status = 'Ok'` only when the owner carries a verified retirement. An owner that moved on to a later,
unretired life after the tombstone (a rejoin, or another run's rollback) reports `status = 'RetirementUnverified'` with
the warning `the owner moved on to life N`. Catalog rows GC still has to delete are reported as
`namespaces_pending_gc`, not as a failure. The operator reruns only after `status = 'RetirementUnverified'`, under the
[rerun rule](/antalya/cas/operations/migration#rejoin-rerun-rule); a rerun refused as alive or contended
waits until GC fences the previous run's slot: at least about one mount lease TTL plus 5 % plus one renewal period, with no fixed upper bound (a GC leader must be running). A later start under that `server_root_id` rejoins it as an empty member once the retirement is
verified and drained ([rejoin](#rejoin)).

## `system.cas_pool_members` {#mounts-table}

A read-only view of the same heartbeat-floor computation GC uses: one `LIST` of
`gc/server-roots/` plus one `GET` per slot, plus one owner `GET` per terminated or fenced slot, zero writes, per-row fail-open (an undecodable body, or an undecodable owner of a terminated or fenced slot,
becomes `state = 'Corrupt'`, never an exception). Shows every `server_root_id` in the pool, including peers. One row per slot and nothing else: a disk without a mounted pool has no row.
A failed listing fails the query. A `WHERE` on `disk_name` lists only the disks it keeps.

| Column | Notes |
|---|---|
| `disk_name`, `pool_id`, `server_root_id`, `is_local`, `hostname`, `process_id`, `server_uuid` | identity; `is_local` marks this server's own root id |
| `writer_epoch`, `lease_renewal_number`, `lease_renewal_time`, `lease_expiration_time`, `build_sequence_watermark`, `is_fenced` | lease state (`DateTime64(3)` columns; the millisecond-integer field names live only in the internal `MountLease` struct and the on-disk body); `build_sequence_watermark` is `NULL` after a farewell |
| `state` | `Enum8`: `Live`, `Expired`, `Terminated`, `Fenced`, `Retired`, `Corrupt`; `Retired` = terminated or fenced with a tombstoned owner (one more `GET` per terminated or fenced row) |
| `is_retirement_verified` | `1` on a `Retired` row whose decommission verified the retirement, else `0`; a rejoin needs `1`, a rerun is for `0` only |

The state of this server's disk is in [`system.cas_disks`](/operations/system-tables/cas_disks): the SQL surface for the
in-process `PoolLifecycle` runtime above (`state`, `state_detail`, `non_live_start_time`), the write admission
of the mount lease, the running or last lease renewal (`is_lease_renewal_in_progress`, `lease_renewal_attempts`, `last_lease_renewal_error`)
and the wedged namespaces. It is read from memory, so a not-live, never-started or forgotten disk still has a row, and it
answers during a store outage. GC leadership and the last success are in [`system.cas_gc`](/operations/system-tables/cas_gc).
